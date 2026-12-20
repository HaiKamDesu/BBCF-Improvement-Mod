#include "RankedLeaderboardWindow.h"

#include "RankLeaderboardCodes.h"

#include "RankedProgressWindow.h" // FormatVisibleRankLabel / GetVisibleRankColor / ComputeTotalLpFromPackedScore

#include "Core/interfaces.h"      // g_interfaces + (transitively) the Steamworks headers
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Game/characters.h"      // getCharacterNameByIndexA

#include "Overlay/CharacterIcon.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"

#include <imgui.h>
#include <imgui_internal.h> // RenderArrow

#include <algorithm>
#include <cfloat>

#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
	// Both mirror the shared table in RankLeaderboardCodes.h - see that header before
	// touching any code, the names come out of BBCF.exe and several are unintuitive.
	constexpr uint32_t kAllCharacterId = RankLeaderboard::kAllCharacterId;
	constexpr int kNumRankedCharacters = RankLeaderboard::kNumCharacters;

	std::string LeaderboardName(uint32_t characterId)
	{
		const char* code = RankLeaderboard::Code(characterId);
		return code ? (std::string("RANK_") + code) : std::string();
	}

	std::string CharacterLabel(uint32_t characterId)
	{
		if (characterId == kAllCharacterId)
			return L("All characters");
		if (characterId < static_cast<uint32_t>(kNumRankedCharacters))
			return getCharacterNameByIndexA(static_cast<int>(characterId));
		return "?";
	}

	struct LeaderboardRow
	{
		uint64_t steamId = 0;
		int32_t  globalRank = 0;
		int32_t  score = 0;
		uint16_t internalRank = 0; // (score >> 16)
		uint16_t packedSubscore = 0; // (score & 0xFFFF), within-tier raw LP, NOT the total
		uint32_t totalLp = 0;      // decoded total LP, same number the ranked progress overlay shows
		bool     hasTotalLp = false;
		uint8_t  characterId = 0xFF;
		std::string name;
		int      personaState = 0; // EPersonaState; 0 = offline/unknown
	};

	// Owns all Steam async state for the leaderboard window. A single instance
	// backs the (singleton) window; CCallResult members stay valid because the
	// instance lives for the whole process.
	class LeaderboardModel
	{
	public:
		enum class Scope { Global, Friends };

		// --- user-controlled view state ---
		uint32_t selectedCharacterId = kAllCharacterId;
		Scope    scope = Scope::Global;
		int      pageSize = 50;
		int      pageStart = 1; // 1-based global rank of the first row on the page

		// --- exposed status ---
		int         totalEntries = 0;
		bool        downloadPending = false;
		bool        findPending = false;
		bool        selfRankPending = false;
		std::string statusError;
		std::vector<LeaderboardRow> rows;

		void MarkNeedsDownload() { m_dirty = true; }

		void RequestJumpToMe() { m_jumpRequested = true; }

		// True once the selected character's leaderboard has been found on Steam.
		bool HasBoard() const { return m_currentHandle != 0; }

		// Called every frame while the window is visible.
		void Tick()
		{
			statusError.clear();

			SteamUserStatsWrapper* stats = g_interfaces.pSteamUserStatsWrapper;
			SteamUserWrapper* user = g_interfaces.pSteamUserWrapper;
			if (!stats || !user)
			{
				statusError = L("Steam is not available.");
				return;
			}

			const double now = ImGui::GetTime();

			// Resolve the leaderboard handle for the current character selection.
			auto it = m_handles.find(selectedCharacterId);
			if (it != m_handles.end() && it->second)
			{
				if (m_currentHandle != it->second)
				{
					m_currentHandle = it->second;
					totalEntries = stats->GetLeaderboardEntryCount(m_currentHandle);
					m_dirty = true;
				}
			}
			else
			{
				m_currentHandle = 0;
				if (!findPending && now > m_lastFindAttempt + 5.0)
				{
					const std::string name = LeaderboardName(selectedCharacterId);
					SteamAPICall_t call = name.empty() ? 0 : stats->FindLeaderboard(name.c_str());
					if (call)
					{
						findPending = true;
						m_lastFindAttempt = now;
						m_findCharacterId = selectedCharacterId;
						m_findResult.Set(call, this, &LeaderboardModel::OnLeaderboardFound);
					}
				}
				statusError = L("Loading leaderboard...");
				return;
			}

			// Refresh the total count (cheap, cached client-side by Steam).
			if (m_currentHandle)
			{
				const int c = stats->GetLeaderboardEntryCount(m_currentHandle);
				if (c > 0)
					totalEntries = c;
			}

			// Jump-to-me: look up the local player's position, then page to it.
			if (m_jumpRequested && !selfRankPending && m_currentHandle)
			{
				CSteamID localId = user->GetSteamID();
				SteamAPICall_t call = stats->DownloadLeaderboardEntriesForUsers(m_currentHandle, &localId, 1);
				if (call)
				{
					selfRankPending = true;
					m_jumpRequested = false;
					m_selfRankResult.Set(call, this, &LeaderboardModel::OnSelfRankDownloaded);
				}
			}

			// Download the current page / friends set.
			if (m_dirty && m_currentHandle && !downloadPending)
			{
				ClampPage();
				ELeaderboardDataRequest req = (scope == Scope::Friends)
					? k_ELeaderboardDataRequestFriends
					: k_ELeaderboardDataRequestGlobal;
				const int start = (scope == Scope::Friends) ? 0 : pageStart;
				const int end = (scope == Scope::Friends) ? 0 : (pageStart + pageSize - 1);

				SteamAPICall_t call = stats->DownloadLeaderboardEntries(m_currentHandle, req, start, end);
				if (call)
				{
					downloadPending = true;
					m_dirty = false;
					m_downloadResult.Set(call, this, &LeaderboardModel::OnEntriesDownloaded);
				}
			}

			ResolvePersonaInfo();
		}

		int PageCount() const
		{
			if (pageSize <= 0 || totalEntries <= 0)
				return 1;
			return (totalEntries + pageSize - 1) / pageSize;
		}

		uint64_t LocalSteamId() const
		{
			return g_interfaces.pSteamUserWrapper
				? g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64()
				: 0ull;
		}

	private:
		void ClampPage()
		{
			if (pageStart < 1)
				pageStart = 1;
			if (totalEntries > 0 && pageStart > totalEntries)
				pageStart = ((totalEntries - 1) / pageSize) * pageSize + 1;
		}

		void OnLeaderboardFound(LeaderboardFindResult_t* cb, bool ioFailure)
		{
			findPending = false;
			if (ioFailure || !cb || !cb->m_bLeaderboardFound)
			{
				statusError = L("Leaderboard not found.");
				LOG(1, "[RANK][LeaderboardWin] find failed char=%u ioFailure=%d\n",
					static_cast<unsigned int>(m_findCharacterId), ioFailure ? 1 : 0);
				return;
			}
			m_handles[m_findCharacterId] = cb->m_hSteamLeaderboard;
			m_dirty = true;
		}

		void OnEntriesDownloaded(LeaderboardScoresDownloaded_t* cb, bool ioFailure)
		{
			downloadPending = false;
			rows.clear();
			if (ioFailure || !cb)
			{
				statusError = L("Failed to download leaderboard entries.");
				return;
			}

			SteamUserStatsWrapper* stats = g_interfaces.pSteamUserStatsWrapper;
			if (!stats)
				return;

			for (int i = 0; i < cb->m_cEntryCount; ++i)
			{
				LeaderboardEntry_t entry{};
				int32 details[4] = {};
				if (!stats->GetDownloadedLeaderboardEntryQuiet(cb->m_hSteamLeaderboardEntries, i, &entry, details, 4))
					continue;

				LeaderboardRow row;
				row.steamId = entry.m_steamIDUser.ConvertToUint64();
				row.globalRank = entry.m_nGlobalRank;
				row.score = entry.m_nScore;
				row.internalRank = static_cast<uint16_t>((static_cast<uint32_t>(entry.m_nScore) >> 16) & 0xFFFFu);
				row.packedSubscore = static_cast<uint16_t>(static_cast<uint32_t>(entry.m_nScore) & 0xFFFFu);
				row.hasTotalLp = ComputeTotalLpFromPackedScore(row.internalRank, row.packedSubscore, &row.totalLp);

				// details[0] only carries a meaningful character id on RANK_ALL (the
				// board covers every character, so the game tags each entry with the
				// character last used). On a per-character board every entry already
				// belongs to that character - details[0] there is unrelated/stale and
				// reading it here is what caused every row to show as Ragna (index 0).
				if (selectedCharacterId != kAllCharacterId)
					row.characterId = static_cast<uint8_t>(selectedCharacterId);
				else
					row.characterId = (details[0] >= 0 && details[0] < 64) ? static_cast<uint8_t>(details[0]) : 0xFFu;

				rows.push_back(std::move(row));
			}

			LOG(2, "[RANK][LeaderboardWin] downloaded %d entries (char=%u scope=%d page=%d)\n",
				static_cast<int>(rows.size()), static_cast<unsigned int>(selectedCharacterId),
				scope == Scope::Friends ? 1 : 0, pageStart);

			ResolvePersonaInfo();
		}

		void OnSelfRankDownloaded(LeaderboardScoresDownloaded_t* cb, bool ioFailure)
		{
			selfRankPending = false;
			if (ioFailure || !cb || cb->m_cEntryCount <= 0)
			{
				statusError = L("You have no entry on this leaderboard yet.");
				return;
			}
			SteamUserStatsWrapper* stats = g_interfaces.pSteamUserStatsWrapper;
			if (!stats)
				return;

			LeaderboardEntry_t entry{};
			int32 details[4] = {};
			if (stats->GetDownloadedLeaderboardEntryQuiet(cb->m_hSteamLeaderboardEntries, 0, &entry, details, 4)
				&& entry.m_nGlobalRank > 0)
			{
				scope = Scope::Global;
				pageStart = ((entry.m_nGlobalRank - 1) / pageSize) * pageSize + 1;
				m_dirty = true;
			}
		}

		// Fill in persona name / Steam level / online state for the visible rows.
		// Values are cached lazily by the Steam client; we re-poll each frame and
		// ask for missing info once, so names fill in over the next few frames.
		void ResolvePersonaInfo()
		{
			SteamFriendsWrapper* friends = g_interfaces.pSteamFriendsWrapper;
			if (!friends)
				return;

			for (LeaderboardRow& row : rows)
			{
				CSteamID id(static_cast<uint64>(row.steamId));

				const char* name = friends->GetFriendPersonaName(id);
				if (name && name[0] != '\0' && std::string(name) != "[unknown]")
					row.name = name;

				row.personaState = static_cast<int>(friends->GetFriendPersonaState(id));

				if (row.name.empty() && m_infoRequested.find(row.steamId) == m_infoRequested.end())
				{
					friends->RequestUserInformation(id, true);
					m_infoRequested.insert(row.steamId);
				}
			}
		}

		SteamLeaderboard_t m_currentHandle = 0;
		uint32_t m_findCharacterId = kAllCharacterId;
		bool m_dirty = true;
		bool m_jumpRequested = false;
		double m_lastFindAttempt = -5.0;

		std::unordered_map<uint32_t, SteamLeaderboard_t> m_handles;
		std::unordered_set<uint64_t> m_infoRequested;

		CCallResult<LeaderboardModel, LeaderboardFindResult_t> m_findResult;
		CCallResult<LeaderboardModel, LeaderboardScoresDownloaded_t> m_downloadResult;
		CCallResult<LeaderboardModel, LeaderboardScoresDownloaded_t> m_selfRankResult;
	};

	LeaderboardModel& Model()
	{
		static LeaderboardModel model;
		return model;
	}

	// "Jump to me" pages to the local player; once that page is in, the list also scrolls to them.
	int g_scrollToMeFrame = -1; // the frame Jump to me was clicked; -1 = nothing to do


	// ---- Drawing (the 2026-12-15 restyle: the mod's card look, a row per player with their
	// Steam picture, online state on the picture, the character they play, a rank chip and the
	// LP; the pager is a footer; the long explanations are hover tips) ----

	std::string Thousands(long long value)
	{
		const bool negative = value < 0;
		std::string digits = std::to_string(negative ? -value : value);
		for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3)
			digits.insert(static_cast<size_t>(i), ",");
		return negative ? "-" + digits : digits;
	}

	ImU32 OnlineStateColor(int personaState)
	{
		// EPersonaState: 0 offline, 1 online, 2 busy, 3 away, 4 snooze, ...
		switch (personaState)
		{
		case 1: return IM_COL32(87, 200, 77, 255);   // online - green
		case 2: return IM_COL32(220, 90, 70, 255);   // busy   - red
		case 3:
		case 4: return IM_COL32(220, 190, 70, 255);  // away/snooze - yellow
		case 0: return IM_COL32(110, 110, 118, 255); // offline - gray
		default: return IM_COL32(70, 150, 220, 255); // otherwise (looking to play/trade) - blue
		}
	}

	const char* OnlineStateName(int personaState)
	{
		switch (personaState)
		{
		case 0: return "Offline";
		case 2: return "Busy";
		case 3:
		case 4: return "Away";
		default: return "Online";
		}
	}

	// A rank in a small rounded tag of its colour (the ranked progress bar's colours). Returns its width.
	float RankChip(ImDrawList* draw, const ImVec2& at, uint32_t visibleRank, bool unranked)
	{
		const float em = LabUi::Em();
		const std::string label = FormatVisibleRankLabel(visibleRank, unranked);
		const ImVec4 c = GetVisibleRankColor(visibleRank, unranked);
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const ImVec2 b(at.x + ts.x + 14.0f * em, at.y + ts.y + 4.0f * em);
		draw->AddRectFilled(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.16f)), 5.0f * em);
		draw->AddRect(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.70f)), 5.0f * em, 0, 1.0f);
		draw->AddText(ImVec2(at.x + 7.0f * em, at.y + 2.0f * em), ImGui::ColorConvertFloat4ToU32(c), label.c_str());
		return b.x - at.x;
	}

	// The character filter: the chosen character's picture and name; a grid of every character
	// (and "All characters") when clicked.
	bool CharacterPicker(const char* id, uint32_t* character, float width)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const bool all = *character == kAllCharacterId;
		const std::string label = CharacterLabel(*character);
		bool changed = false;

		ImGui::PushID(id);
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton("##pick", ImVec2(width, h));
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(at, ImVec2(at.x + width, at.y + h), hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
		const float icon = h - 4.0f * em;
		float x = at.x + 6.0f * em;
		if (all)
			LabUi::DrawIcon(draw, LabUi::Icon_People, ImVec2(x + icon * 0.5f, at.y + h * 0.5f), icon * 0.7f, LabUi::Soft());
		else
			CharacterIcon::Draw(draw, static_cast<int>(*character), ImVec2(x, at.y + 2.0f * em), ImVec2(x + icon, at.y + 2.0f * em + icon));
		x += icon + 6.0f * em;
		const float textY = at.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
		LabUi::TextEllipsis(draw, ImVec2(x, textY), at.x + width - 20.0f * em, label.c_str(), LabUi::Text());
		ImGui::RenderArrow(draw, ImVec2(at.x + width - 16.0f * em, textY + 1.0f * em), LabUi::Soft(), ImGuiDir_Down, 0.65f);
		if (hovered)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		LabUi::ItemTip(L("Which leaderboard: every character together, or one character's own.").c_str());

		if (pressed)
			ImGui::OpenPopup("##grid");
		ImGui::SetNextWindowPos(ImVec2(at.x, at.y + h + 4.0f * em));
		ImGui::SetNextWindowBgAlpha(0.98f);
		if (ImGui::BeginPopup("##grid"))
		{
			const int columns = 9;
			const float cell = 44.0f * em;
			const float gap = 4.0f * em;
			const float gridW = columns * cell + (columns - 1) * gap;
			{
				const ImVec2 p = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##all", all, 0, ImVec2(gridW, 26.0f * em)))
				{
					*character = kAllCharacterId;
					changed = true;
				}
				ImDrawList* pd = ImGui::GetWindowDrawList();
				LabUi::DrawIcon(pd, LabUi::Icon_People, ImVec2(p.x + 14.0f * em, p.y + 13.0f * em), 16.0f * em, LabUi::Soft());
				pd->AddText(ImVec2(p.x + 28.0f * em, p.y + (26.0f * em - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Text(),
					CharacterLabel(kAllCharacterId).c_str());
			}
			ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
			for (int c = 0; c < kNumRankedCharacters; ++c)
			{
				if (c % columns)
					ImGui::SameLine(0.0f, gap);
				ImGui::PushID(c);
				const ImVec2 p = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##c", *character == static_cast<uint32_t>(c), 0, ImVec2(cell, cell)))
				{
					*character = static_cast<uint32_t>(c);
					changed = true;
				}
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", getCharacterNameByIndexA(c).c_str());
				CharacterIcon::Draw(ImGui::GetWindowDrawList(), c, ImVec2(p.x + 3.0f * em, p.y + 3.0f * em), ImVec2(p.x + cell - 3.0f * em, p.y + cell - 3.0f * em));
				ImGui::PopID();
			}
			ImGui::EndPopup();
		}
		ImGui::PopID();
		return changed;
	}

	// The columns of a row, for the rows and for the titles above them.
	struct Columns
	{
		float rankRight;  // the position, right-aligned
		float avatar;
		float rank;       // rank chip
		float lpRight;    // total LP, right-aligned
		float profile;    // Steam profile button
	};

	Columns ColumnsFor(float x, float width)
	{
		const float em = LabUi::Em();
		Columns c;
		c.rankRight = x + 58.0f * em;
		c.avatar = x + 68.0f * em;
		c.profile = x + width - 38.0f * em;
		c.lpRight = c.profile - 14.0f * em;
		c.rank = c.lpRight - 100.0f * em - 110.0f * em;
		return c;
	}

	void DrawHeader()
	{
		LeaderboardModel& m = Model();
		const float em = LabUi::Em();

		LabUi::BeginCard("##lb_head", 0.0f, 0.0f, -1.0f, false);

		const uint32_t before = m.selectedCharacterId;
		if (CharacterPicker("##lb_char", &m.selectedCharacterId, 200.0f * em) && m.selectedCharacterId != before)
			m.pageStart = 1;

		ImGui::SameLine(0.0f, 10.0f * em);
		const std::string everyone = L("Everyone"), friends = L("Friends");
		const char* scopes[] = { everyone.c_str(), friends.c_str() };
		int scopeIndex = m.scope == LeaderboardModel::Scope::Friends ? 1 : 0;
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 0.5f * em);
		if (LabUi::Segment("##lb_scope", scopes, 2, &scopeIndex))
		{
			m.scope = scopeIndex == 1 ? LeaderboardModel::Scope::Friends : LeaderboardModel::Scope::Global;
			m.MarkNeedsDownload();
		}
		LabUi::ItemTip(L("Everyone: the whole ladder, a page at a time. Friends: only your Steam friends on this leaderboard.").c_str());

		const std::string jump = L("Jump to me");
		const float jumpW = 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(jump.c_str()).x + 10.0f * em;
		LabUi::SameLineRight(jumpW);
		if (LabUi::IconTextButton("##lb_jump", LabUi::Icon_Person, jump.c_str(), false, m.selfRankPending))
		{
			m.RequestJumpToMe();
			g_scrollToMeFrame = ImGui::GetFrameCount();
		}
		LabUi::ItemTip(L("Scrolls the list to your own position on this leaderboard.").c_str());

		LabUi::EndCard();
	}

	void DrawColumnTitles(float width)
	{
		const float em = LabUi::Em();
		const ImVec2 o = ImGui::GetCursorScreenPos();
		const Columns c = ColumnsFor(o.x, width);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const std::string hash = L("#"), player = L("Player"), rank = L("Rank"), lp = L("Total LP");
		draw->AddText(ImVec2(c.rankRight - ImGui::CalcTextSize(hash.c_str()).x, o.y), LabUi::Faint(), hash.c_str());
		draw->AddText(ImVec2(c.avatar, o.y), LabUi::Faint(), player.c_str());
		draw->AddText(ImVec2(c.rank, o.y), LabUi::Faint(), rank.c_str());
		draw->AddText(ImVec2(c.lpRight - ImGui::CalcTextSize(lp.c_str()).x, o.y), LabUi::Faint(), lp.c_str());
		ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight() + 2.0f * em));
	}

	// A message in the middle of the list's area (loading, nothing here, an error).
	void DrawCentred(LabUi::Icon icon, ImU32 iconColour, const std::string& title, const std::string& hint)
	{
		const float em = LabUi::Em();
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const ImVec2 at = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float midY = at.y + (std::max)(60.0f * em, avail.y * 0.4f);
		LabUi::DrawIcon(draw, icon, ImVec2(at.x + avail.x * 0.5f, midY - 26.0f * em), 30.0f * em, iconColour);
		const ImVec2 ts = ImGui::CalcTextSize(title.c_str());
		draw->AddText(ImVec2(at.x + (avail.x - ts.x) * 0.5f, midY), LabUi::Text(), title.c_str());
		if (!hint.empty())
		{
			const float wrap = (std::min)(avail.x - 40.0f * em, 420.0f * em);
			const ImVec2 hs = ImGui::CalcTextSize(hint.c_str(), nullptr, false, wrap);
			draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + (avail.x - hs.x) * 0.5f, midY + ts.y + 6.0f * em),
				LabUi::Faint(), hint.c_str(), nullptr, wrap);
		}
		ImGui::Dummy(ImVec2(avail.x, (std::max)(1.0f, avail.y)));
	}

	void DrawRows(float height)
	{
		LeaderboardModel& m = Model();
		const float em = LabUi::Em();
		const uint64_t localId = m.LocalSteamId();
		const bool allBoard = m.selectedCharacterId == kAllCharacterId;

		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.0f));
		ImGui::BeginChild("##lb_rows", ImVec2(0.0f, height), ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float rowH = 46.0f * em;
		const float gap = 4.0f * em;
		const float lineH = ImGui::GetTextLineHeight();

		// After Jump to me: the request is taken on the next frame's Tick, and the page download
		// starts on the frame its answer comes in, so "nothing pending" two frames on means the
		// page with the local player (if they have an entry) is the one shown.
		if (g_scrollToMeFrame >= 0 && ImGui::GetFrameCount() > g_scrollToMeFrame + 1 && !m.selfRankPending && !m.downloadPending)
		{
			for (size_t i = 0; i < m.rows.size(); ++i)
				if (m.rows[i].steamId == localId && localId != 0)
					ImGui::SetScrollY((std::max)(0.0f, rowH * static_cast<float>(i) - (ImGui::GetWindowHeight() - rowH) * 0.5f));
			g_scrollToMeFrame = -1;
		}

		ImGuiListClipper clip; // a friends list can be long: only the rows in view are drawn
		clip.Begin(static_cast<int>(m.rows.size()), rowH);
		while (clip.Step())
		{
			for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
			{
				const LeaderboardRow& row = m.rows[static_cast<size_t>(i)];
				const bool isLocal = row.steamId == localId && localId != 0;
				ImGui::PushID(i);

				const ImVec2 start = ImGui::GetCursorScreenPos();
				const float w = ImGui::GetContentRegionAvail().x;
				const Columns c = ColumnsFor(start.x, w);
				ImGui::SetNextItemAllowOverlap(); // the profile button sits on the row
				ImGui::InvisibleButton("##row", ImVec2(w, rowH));
				const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
				SteamUserMenu::Attach(row.steamId, row.name,
					row.characterId < static_cast<uint8_t>(kNumRankedCharacters) ? (int)row.characterId : -1);
				const ImVec2 end(start.x + w, start.y + rowH - gap);
				const float mid = start.y + (rowH - gap) * 0.5f;
				draw->AddRectFilled(start, end, hovered ? LabUi::RowHover() : LabUi::Row(), 7.0f * em);
				if (isLocal)
				{
					draw->AddRectFilled(start, end, LabUi::Accent(0.10f), 7.0f * em);
					draw->AddRect(start, end, LabUi::Accent(0.75f), 7.0f * em, 0, 1.5f);
				}

				// Position on the ladder: a little bigger, gold for the top three.
				{
					char text[24];
					std::snprintf(text, sizeof(text), "%s", Thousands(row.globalRank).c_str());
					const float size = ImGui::GetFontSize() * 1.15f;
					const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
					const ImU32 col = row.globalRank >= 1 && row.globalRank <= 3 ? LabUi::Gold() : LabUi::Soft();
					draw->AddText(ImGui::GetFont(), size, ImVec2(c.rankRight - ts.x, mid - ts.y * 0.5f), col, text);
				}

				// Steam picture, with the online state as a dot on its corner.
				const float pic = rowH - gap - 10.0f * em;
				const ImVec2 picMin(c.avatar, mid - pic * 0.5f);
				SteamAvatars::Draw(draw, row.steamId, picMin, ImVec2(picMin.x + pic, picMin.y + pic));
				{
					const float r = 5.0f * em;
					const ImVec2 dot(picMin.x + pic - r * 0.6f, picMin.y + pic - r * 0.6f);
					draw->AddCircleFilled(dot, r + 2.0f * em, hovered ? LabUi::RowHover() : LabUi::Row());
					draw->AddCircleFilled(dot, r, OnlineStateColor(row.personaState));
					if (ImGui::IsMouseHoveringRect(ImVec2(dot.x - r * 2.0f, dot.y - r * 2.0f), ImVec2(dot.x + r * 2.0f, dot.y + r * 2.0f)) && ImGui::IsWindowHovered())
						ImGui::SetTooltip("%s", L(OnlineStateName(row.personaState)).c_str());
				}

				// Name, then (on the all-characters board) the character they last played.
				const float tx = picMin.x + pic + 10.0f * em;
				const float nameMax = c.rank - 12.0f * em;
				const bool hasChar = allBoard && row.characterId < static_cast<uint8_t>(kNumRankedCharacters);
				const float nameY = hasChar ? mid - lineH - 1.0f * em : mid - lineH * 0.5f;
				if (row.name.empty())
					LabUi::TextEllipsis(draw, ImVec2(tx, nameY), nameMax, L("(loading...)").c_str(), LabUi::Faint());
				else
				{
					const std::string name = isLocal ? row.name + "  (" + L("you") + ")" : row.name;
					LabUi::TextEllipsis(draw, ImVec2(tx, nameY), nameMax, name.c_str(), isLocal ? LabUi::Accent() : LabUi::Text());
				}
				if (hasChar)
				{
					const float icon = lineH + 2.0f * em;
					const float y = mid + 1.0f * em;
					CharacterIcon::Draw(draw, row.characterId, ImVec2(tx, y), ImVec2(tx + icon, y + icon));
					LabUi::TextEllipsis(draw, ImVec2(tx + icon + 5.0f * em, y + 1.0f * em), nameMax,
						getCharacterNameByIndexA(row.characterId).c_str(), LabUi::Soft());
				}

				// Rank, decoded from the packed score, and the total LP.
				RankChip(draw, ImVec2(c.rank, mid - (lineH + 4.0f * em) * 0.5f), static_cast<uint32_t>(row.internalRank) + 1u, false);
				{
					const std::string lp = row.hasTotalLp ? Thousands(row.totalLp) : std::string("-");
					const std::string unit = row.hasTotalLp ? std::string(" LP") : std::string();
					const float uw = ImGui::CalcTextSize(unit.c_str()).x;
					const float lw = ImGui::CalcTextSize(lp.c_str()).x;
					draw->AddText(ImVec2(c.lpRight - uw - lw, mid - lineH * 0.5f), row.hasTotalLp ? LabUi::Text() : LabUi::Faint(), lp.c_str());
					if (!unit.empty())
						draw->AddText(ImVec2(c.lpRight - uw, mid - lineH * 0.5f), LabUi::Faint(), unit.c_str());
				}

				// Their Steam profile.
				const float side = 28.0f * em;
				ImGui::SetCursorScreenPos(ImVec2(c.profile, mid - side * 0.5f));
				if (LabUi::BrandButton("##profile", LabUi::Brand_Steam, side, L("Click to open Steam profile").c_str()))
				{
					if (g_interfaces.pSteamFriendsWrapper)
						g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("steamid", CSteamID(static_cast<uint64>(row.steamId)));
				}

				ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rowH));
				ImGui::PopID();
			}
		}
		ImGui::Dummy(ImVec2(0.0f, 0.0f));

		// A new page or board on its way: the rows still shown are the old ones, so veil them
		// (on the list's own draw list: the window's would be under it).
		if (m.downloadPending || !m.HasBoard())
		{
			const ImVec2 a = ImGui::GetWindowPos();
			const ImVec2 b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
			draw->AddRectFilled(a, b, ImGui::GetColorU32(ImGuiCol_WindowBg, 0.75f));
			const std::string loading = L("Loading...");
			const ImVec2 ts = ImGui::CalcTextSize(loading.c_str());
			const ImVec2 c((a.x + b.x - ts.x) * 0.5f, a.y + (b.y - a.y) * 0.4f);
			LabUi::DrawIcon(draw, LabUi::Icon_Refresh, ImVec2((a.x + b.x) * 0.5f, c.y - 18.0f * em), 24.0f * em, LabUi::Accent());
			draw->AddText(c, LabUi::Text(), loading.c_str());
		}
		ImGui::EndChild();
		ImGui::PopStyleVar();
	}

	void DrawFooter()
	{
		LeaderboardModel& m = Model();
		ImDrawList* draw = ImGui::GetWindowDrawList();

		if (m.scope == LeaderboardModel::Scope::Friends)
		{
			char text[96];
			std::snprintf(text, sizeof(text), L("%d friends on this leaderboard").c_str(), static_cast<int>(m.rows.size()));
			ImGui::AlignTextToFramePadding();
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextUnformatted(text);
			ImGui::PopStyleColor();
			return;
		}

		const int last = m.totalEntries > 0
			? (m.pageStart + m.pageSize - 1 < m.totalEntries ? m.pageStart + m.pageSize - 1 : m.totalEntries)
			: m.pageStart + m.pageSize - 1;
		const bool atStart = m.pageStart <= 1;
		const bool atEnd = m.totalEntries > 0 && m.pageStart + m.pageSize > m.totalEntries;

		if (LabUi::Button(L("<< First").c_str(), false, atStart))
		{
			m.pageStart = 1;
			m.MarkNeedsDownload();
		}
		ImGui::SameLine();
		if (LabUi::Button(L("< Prev").c_str(), false, atStart))
		{
			m.pageStart -= m.pageSize;
			if (m.pageStart < 1)
				m.pageStart = 1;
			m.MarkNeedsDownload();
		}

		// "Ranks 1 - 50 of 12,345" in the middle, the page's numbers brighter than the words.
		char range[128];
		std::snprintf(range, sizeof(range), L("Ranks %d - %d of %d").c_str(), m.pageStart, last, m.totalEntries);
		const std::string next = L("Next >"), lastLabel = L("Last >>");
		const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
		const float rightW = ImGui::CalcTextSize(next.c_str()).x + ImGui::CalcTextSize(lastLabel.c_str()).x + pad * 2.0f + ImGui::GetStyle().ItemSpacing.x;
		ImGui::SameLine();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float freeW = ImGui::GetContentRegionAvail().x - rightW;
		const ImVec2 ts = ImGui::CalcTextSize(range);
		draw->AddText(ImVec2(p.x + (freeW - ts.x) * 0.5f, p.y + (ImGui::GetFrameHeight() - ts.y) * 0.5f),
			m.downloadPending ? LabUi::Faint() : LabUi::Soft(), range);
		ImGui::Dummy(ImVec2((std::max)(1.0f, freeW - ImGui::GetStyle().ItemSpacing.x), ImGui::GetFrameHeight()));

		LabUi::SameLineRight(rightW);
		if (LabUi::Button(next.c_str(), false, atEnd))
		{
			if (m.totalEntries <= 0 || m.pageStart + m.pageSize <= m.totalEntries)
			{
				m.pageStart += m.pageSize;
				m.MarkNeedsDownload();
			}
		}
		ImGui::SameLine();
		if (LabUi::Button(lastLabel.c_str(), false, m.totalEntries <= 0 || atEnd))
		{
			if (m.totalEntries > 0)
			{
				m.pageStart = ((m.totalEntries - 1) / m.pageSize) * m.pageSize + 1;
				m.MarkNeedsDownload();
			}
		}
	}
}

void RankedLeaderboardWindow::BeforeDraw()
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(780.0f, display.x * 0.85f), (std::min)(640.0f, display.y * 0.85f));
	ImGui::SetNextWindowSize(size, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 340.0f), ImVec2(4000.0f, 4000.0f));
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void RankedLeaderboardWindow::Draw()
{
	LabUi::Scope look;
	const float em = LabUi::Em();
	LeaderboardModel& m = Model();
	m.Tick();

	DrawHeader();
	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));

	const float footerH = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y + 4.0f * em;

	// What the list area shows when there are no rows to show.
	if (m.rows.empty())
	{
		ImGui::BeginChild("##lb_state", ImVec2(0.0f, -footerH), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
		if (!g_interfaces.pSteamUserStatsWrapper || !g_interfaces.pSteamUserWrapper)
			DrawCentred(LabUi::Icon_Block, LabUi::Bad(), m.statusError, std::string());
		else if (!m.HasBoard() || m.downloadPending || m.findPending)
			DrawCentred(LabUi::Icon_Refresh, LabUi::Accent(), L("Loading leaderboard..."), L("The leaderboard comes from Steam; it takes a few seconds."));
		else if (!m.statusError.empty())
			DrawCentred(LabUi::Icon_Cup, LabUi::Faint(), m.statusError, std::string());
		else if (m.scope == LeaderboardModel::Scope::Friends)
			DrawCentred(LabUi::Icon_People, LabUi::Faint(), L("None of your friends are on this leaderboard."), std::string());
		else
			DrawCentred(LabUi::Icon_Cup, LabUi::Faint(), L("Nobody on this page."), std::string());
		ImGui::EndChild();
	}
	else
	{
		// A message that comes while rows are shown (for example "no entry yet" after Jump to me).
		if (!m.statusError.empty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
			ImGui::TextUnformatted(m.statusError.c_str());
			ImGui::PopStyleColor();
		}
		DrawColumnTitles(ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize);
		DrawRows(-footerH);
	}

	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
	DrawFooter();
}
