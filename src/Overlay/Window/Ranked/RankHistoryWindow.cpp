#include "RankHistoryWindow.h"

#include "RankHistory.h"
#include "RankedProgressWindow.h"

#include "Core/Localization.h"
#include "Core/utils.h"           // FormatText
#include "Game/characters.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <ctime>
#include <set>
#include <string>
#include <vector>

namespace
{
	std::string FormatThousands(long long value)
	{
		const bool negative = value < 0;
		unsigned long long magnitude = negative ? static_cast<unsigned long long>(-value) : static_cast<unsigned long long>(value);
		std::string digits = std::to_string(magnitude);
		std::string out;
		int count = 0;
		for (auto it = digits.rbegin(); it != digits.rend(); ++it)
		{
			if (count != 0 && count % 3 == 0)
			{
				out.insert(out.begin(), ',');
			}
			out.insert(out.begin(), *it);
			++count;
		}
		if (negative)
		{
			out.insert(out.begin(), '-');
		}
		return out;
	}

	std::string FormatSigned(long long value)
	{
		std::string text = FormatThousands(value);
		return value > 0 ? "+" + text : text;
	}

	ImU32 DeltaColor(long long delta)
	{
		return delta > 0 ? LabUi::Good() : (delta < 0 ? LabUi::Bad() : LabUi::Soft());
	}

	struct Totals
	{
		int matches = 0;
		int wins = 0;
		int losses = 0;
		long long net = 0;

		void Add(const RankHistory::Entry& entry)
		{
			++matches;
			if (entry.result == 'W') ++wins;
			if (entry.result == 'L') ++losses;
			net += entry.LpDelta();
		}

		std::string Record() const
		{
			char buffer[96];
			const int decided = wins + losses;
			if (decided > 0)
			{
				std::snprintf(buffer, sizeof(buffer), "%dW %dL  \xC2\xB7  %d%%", wins, losses, (wins * 100 + decided / 2) / decided);
			}
			else
			{
				std::snprintf(buffer, sizeof(buffer), "%dW %dL", wins, losses);
			}
			return buffer;
		}
	};

	struct DayGroup
	{
		int key = 0;                 // yyyymmdd, local time
		std::string label;
		std::vector<const RankHistory::Entry*> entries; // newest first
		Totals totals;
	};

	// Rebuilt only when the history or the filter changes.
	struct ViewCache
	{
		unsigned revision = ~0u;
		int characterFilter = -2;
		std::vector<DayGroup> days;
		Totals today;
		Totals week;
		Totals allTime;
		std::vector<int> charactersPlayed;
	};
	ViewCache g_view;
	int g_characterFilter = -1; // -1 = all characters
	std::set<int> g_openDays;
	bool g_openDaysSeeded = false;

	int LocalDayKey(int64_t unixTime, std::tm* outTm = nullptr)
	{
		std::tm tm = {};
		const time_t t = static_cast<time_t>(unixTime);
		localtime_s(&tm, &t);
		if (outTm)
		{
			*outTm = tm;
		}
		return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
	}

	std::string DayLabel(const std::tm& tm, int key, int todayKey, int yesterdayKey)
	{
		char date[64];
		std::strftime(date, sizeof(date), "%A %d %B %Y", &tm);
		if (key == todayKey)
		{
			return L("Today") + "  \xC2\xB7  " + date;
		}
		if (key == yesterdayKey)
		{
			return L("Yesterday") + "  \xC2\xB7  " + date;
		}
		return date;
	}

	void RebuildView()
	{
		const std::vector<RankHistory::Entry>& entries = RankHistory::GetEntries();
		const unsigned revision = RankHistory::GetRevision();
		if (g_view.revision == revision && g_view.characterFilter == g_characterFilter)
		{
			return;
		}

		g_view = ViewCache();
		g_view.revision = revision;
		g_view.characterFilter = g_characterFilter;

		const uint64_t localSteamId = RankHistory::GetLocalSteamId();
		const time_t now = std::time(nullptr);
		const int todayKey = LocalDayKey(static_cast<int64_t>(now));
		const int yesterdayKey = LocalDayKey(static_cast<int64_t>(now) - 24 * 60 * 60);
		const int64_t weekStart = static_cast<int64_t>(now) - 7 * 24 * 60 * 60;

		std::set<int> characters;
		for (auto it = entries.rbegin(); it != entries.rend(); ++it)
		{
			const RankHistory::Entry& entry = *it;
			// Other Steam accounts on this PC keep their own history in the same file.
			if (localSteamId != 0 && entry.localSteamId != 0 && entry.localSteamId != localSteamId)
			{
				continue;
			}
			characters.insert(static_cast<int>(entry.characterId));
			if (g_characterFilter >= 0 && static_cast<int>(entry.characterId) != g_characterFilter)
			{
				continue;
			}

			std::tm tm = {};
			const int key = LocalDayKey(entry.unixTime, &tm);
			if (g_view.days.empty() || g_view.days.back().key != key)
			{
				DayGroup group;
				group.key = key;
				group.label = DayLabel(tm, key, todayKey, yesterdayKey);
				g_view.days.push_back(group);
			}
			g_view.days.back().entries.push_back(&entry);
			g_view.days.back().totals.Add(entry);

			g_view.allTime.Add(entry);
			if (key == todayKey)
			{
				g_view.today.Add(entry);
			}
			if (entry.unixTime >= weekStart)
			{
				g_view.week.Add(entry);
			}
		}
		g_view.charactersPlayed.assign(characters.begin(), characters.end());

		if (!g_openDaysSeeded && !g_view.days.empty())
		{
			// The most recent day starts open; everything older is one click away.
			g_openDays.insert(g_view.days.front().key);
			g_openDaysSeeded = true;
		}
	}

	// ---- Drawing (the 2026-12-15 restyle: the mod's card look; three summary tiles, then one
	// list of day headers and match rows, clipped so only what is in view is drawn) ----

	// A rank in a small rounded tag of its colour (the ranked progress bar's colours). Returns its width.
	float RankChip(ImDrawList* draw, const ImVec2& at, uint32_t visibleRank, bool unranked, bool measureOnly = false)
	{
		const float em = LabUi::Em();
		const std::string label = FormatVisibleRankLabel(visibleRank, unranked);
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const ImVec2 b(at.x + ts.x + 14.0f * em, at.y + ts.y + 4.0f * em);
		if (!measureOnly)
		{
			const ImVec4 c = GetVisibleRankColor(visibleRank, unranked);
			draw->AddRectFilled(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.16f)), 5.0f * em);
			draw->AddRect(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.70f)), 5.0f * em, 0, 1.0f);
			draw->AddText(ImVec2(at.x + 7.0f * em, at.y + 2.0f * em), ImGui::ColorConvertFloat4ToU32(c), label.c_str());
		}
		return b.x - at.x;
	}

	// A filled pill with dark text (the result, a rank change). Returns its width.
	float Pill(ImDrawList* draw, const ImVec2& at, const char* text, ImU32 colour, float minWidth = 0.0f, bool measureOnly = false)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(text);
		const float w = (std::max)(minWidth, ts.x + 16.0f * em);
		const float h = ts.y + 4.0f * em;
		if (!measureOnly)
		{
			draw->AddRectFilled(at, ImVec2(at.x + w, at.y + h), colour, h * 0.5f);
			draw->AddText(ImVec2(at.x + (w - ts.x) * 0.5f, at.y + 2.0f * em), IM_COL32(16, 18, 22, 255), text);
		}
		return w;
	}

	// "12W 4L 75%" drawn right-aligned so it ends at `right`; wins green, losses red. Returns its left edge.
	float RecordRightAligned(ImDrawList* draw, float right, float y, const Totals& totals)
	{
		const float em = LabUi::Em();
		char wins[24], losses[24], rate[16] = "";
		std::snprintf(wins, sizeof(wins), "%dW", totals.wins);
		std::snprintf(losses, sizeof(losses), "%dL", totals.losses);
		const int decided = totals.wins + totals.losses;
		if (decided > 0)
			std::snprintf(rate, sizeof(rate), "%d%%", (totals.wins * 100 + decided / 2) / decided);
		float x = right;
		if (rate[0])
		{
			x -= ImGui::CalcTextSize(rate).x;
			draw->AddText(ImVec2(x, y), LabUi::Soft(), rate);
			x -= 8.0f * em;
		}
		x -= ImGui::CalcTextSize(losses).x;
		draw->AddText(ImVec2(x, y), totals.losses > 0 ? LabUi::Bad() : LabUi::Faint(), losses);
		x -= 5.0f * em + ImGui::CalcTextSize(wins).x;
		draw->AddText(ImVec2(x, y), totals.wins > 0 ? LabUi::Good() : LabUi::Faint(), wins);
		return x;
	}

	// One of the three totals at the top: the period, its net LP big, the record and a win bar.
	void DrawSummaryTile(const char* id, const std::string& title, const Totals& totals, float width)
	{
		const float em = LabUi::Em();
		const float height = 84.0f * em;
		LabUi::BeginCard(id, width, height, 0.0f, false);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 o = ImGui::GetWindowPos();
		const float pad = 12.0f * em;
		const float right = o.x + width - pad;

		draw->AddText(ImVec2(o.x + pad, o.y + 9.0f * em), LabUi::Faint(), title.c_str());
		if (totals.matches > 0)
		{
			const std::string matches = FormatText("%d %s", totals.matches, L(totals.matches == 1 ? "match" : "matches").c_str());
			draw->AddText(ImVec2(right - ImGui::CalcTextSize(matches.c_str()).x, o.y + 9.0f * em), LabUi::Faint(), matches.c_str());
		}

		const float big = ImGui::GetFontSize() * 1.75f;
		const std::string net = totals.matches > 0 ? FormatSigned(totals.net) : std::string("\xE2\x80\x94");
		const ImVec2 ns = ImGui::GetFont()->CalcTextSizeA(big, FLT_MAX, 0.0f, net.c_str());
		const float netY = o.y + 27.0f * em;
		draw->AddText(ImGui::GetFont(), big, ImVec2(o.x + pad, netY), totals.matches > 0 ? DeltaColor(totals.net) : LabUi::Faint(), net.c_str());
		if (totals.matches > 0)
			draw->AddText(ImVec2(o.x + pad + ns.x + 5.0f * em, netY + ns.y - ImGui::GetTextLineHeight() - 2.0f * em), LabUi::Faint(), "LP");

		const float barY = o.y + height - 14.0f * em;
		if (totals.matches > 0)
		{
			RecordRightAligned(draw, right, netY + ns.y - ImGui::GetTextLineHeight() - 2.0f * em, totals);
			// Wins against losses as one thin bar.
			const int decided = totals.wins + totals.losses;
			const float barW = width - pad * 2.0f;
			draw->AddRectFilled(ImVec2(o.x + pad, barY), ImVec2(o.x + pad + barW, barY + 4.0f * em), LabUi::Field(), 2.0f * em);
			if (decided > 0)
			{
				const float split = barW * static_cast<float>(totals.wins) / static_cast<float>(decided);
				if (totals.losses > 0)
					draw->AddRectFilled(ImVec2(o.x + pad, barY), ImVec2(o.x + pad + barW, barY + 4.0f * em), LabUi::Bad(0.75f), 2.0f * em);
				if (totals.wins > 0)
					draw->AddRectFilled(ImVec2(o.x + pad, barY), ImVec2(o.x + pad + split, barY + 4.0f * em), LabUi::Good(0.85f), 2.0f * em,
						totals.losses > 0 ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersAll);
			}
		}
		else
		{
			draw->AddText(ImVec2(o.x + pad, barY - 6.0f * em), LabUi::Faint(), L("No matches").c_str());
		}
		LabUi::EndCard();
	}

	// The character filter: the chosen character's picture and name; a grid of the characters
	// this account has history with (and "All characters") when clicked.
	void CharacterFilter(float width)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const bool all = g_characterFilter < 0;
		const std::string label = all ? L("All characters") : getCharacterNameByIndexA(g_characterFilter);

		const ImVec2 at = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton("##rank_history_character", ImVec2(width, h));
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(at, ImVec2(at.x + width, at.y + h), hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
		const float icon = h - 4.0f * em;
		float x = at.x + 6.0f * em;
		if (all)
			LabUi::DrawIcon(draw, LabUi::Icon_People, ImVec2(x + icon * 0.5f, at.y + h * 0.5f), icon * 0.7f, LabUi::Soft());
		else
			CharacterIcon::Draw(draw, g_characterFilter, ImVec2(x, at.y + 2.0f * em), ImVec2(x + icon, at.y + 2.0f * em + icon));
		x += icon + 6.0f * em;
		const float textY = at.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
		LabUi::TextEllipsis(draw, ImVec2(x, textY), at.x + width - 20.0f * em, label.c_str(), LabUi::Text());
		ImGui::RenderArrow(draw, ImVec2(at.x + width - 16.0f * em, textY + 1.0f * em), LabUi::Soft(), ImGuiDir_Down, 0.65f);
		if (hovered)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		LabUi::ItemTip(L("Show the matches of one character, or of all of them. Only characters you have played ranked with are listed.").c_str());

		if (pressed)
			ImGui::OpenPopup("##rank_history_character_grid");
		ImGui::SetNextWindowPos(ImVec2(at.x, at.y + h + 4.0f * em));
		ImGui::SetNextWindowBgAlpha(0.98f);
		if (ImGui::BeginPopup("##rank_history_character_grid"))
		{
			const int count = static_cast<int>(g_view.charactersPlayed.size());
			const int columns = (std::max)(4, (std::min)(9, count));
			const float cell = 44.0f * em;
			const float gap = 4.0f * em;
			const float gridW = columns * cell + (columns - 1) * gap;
			{
				const ImVec2 p = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##all", all, 0, ImVec2(gridW, 26.0f * em)))
					g_characterFilter = -1;
				ImDrawList* pd = ImGui::GetWindowDrawList();
				LabUi::DrawIcon(pd, LabUi::Icon_People, ImVec2(p.x + 14.0f * em, p.y + 13.0f * em), 16.0f * em, LabUi::Soft());
				pd->AddText(ImVec2(p.x + 28.0f * em, p.y + (26.0f * em - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Text(), L("All characters").c_str());
			}
			ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
			for (int i = 0; i < count; ++i)
			{
				const int c = g_view.charactersPlayed[static_cast<size_t>(i)];
				if (i % columns)
					ImGui::SameLine(0.0f, gap);
				ImGui::PushID(c);
				const ImVec2 p = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##c", g_characterFilter == c, 0, ImVec2(cell, cell)))
					g_characterFilter = c;
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", getCharacterNameByIndexA(c).c_str());
				CharacterIcon::Draw(ImGui::GetWindowDrawList(), c, ImVec2(p.x + 3.0f * em, p.y + 3.0f * em), ImVec2(p.x + cell - 3.0f * em, p.y + cell - 3.0f * em));
				ImGui::PopID();
			}
			ImGui::EndPopup();
		}
	}

	void DrawClearPopup()
	{
		const float em = LabUi::Em();
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowBgAlpha(0.98f);
		if (ImGui::BeginPopupModal(L("Clear rank history?###ClearRankHistory").c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			const size_t count = RankHistory::CountForLocalAccount();
			ImGui::Text(L("This deletes all %zu ranked matches recorded for this Steam account.").c_str(), count);
			LabUi::Hint(L("Your rank and LP are not affected. This cannot be undone.").c_str());
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			// The answers in the pages' look: the deleting one filled with the "bad" colour, with
			// a bin, and a plain Cancel beside it.
			ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.80f)));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.95f)));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
			ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
			if (LabUi::Button(L("Clear history").c_str()))
			{
				RankHistory::ClearLocalAccount();
				g_openDays.clear();
				g_openDaysSeeded = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::PopStyleColor(4);
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(L("Cancel").c_str()))
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}

	// The day's header: opens and closes the day; the day's matches, record and net LP on the right.
	bool DrawDayHeader(const DayGroup& day, bool open, const ImVec2& start, float w, float h)
	{
		const float em = LabUi::Em();
		ImGui::PushID(day.key);
		const bool clicked = ImGui::InvisibleButton("##day", ImVec2(w, h));
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		if (hovered)
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 a(start.x, start.y + 8.0f * em);
		const ImVec2 b(start.x + w, start.y + h - 4.0f * em);
		draw->AddRectFilled(a, b, hovered ? LabUi::FieldHover() : LabUi::Field(), 7.0f * em);
		const float textY = (a.y + b.y - ImGui::GetTextLineHeight()) * 0.5f;
		ImGui::RenderArrow(draw, ImVec2(a.x + 10.0f * em, textY + 1.0f * em), LabUi::Soft(), open ? ImGuiDir_Down : ImGuiDir_Right, 0.7f);

		// Right to left: net LP, record, number of matches.
		float x = b.x - 12.0f * em;
		const std::string net = FormatSigned(day.totals.net) + " LP";
		x -= ImGui::CalcTextSize(net.c_str()).x;
		draw->AddText(ImVec2(x, textY), DeltaColor(day.totals.net), net.c_str());
		x = RecordRightAligned(draw, x - 18.0f * em, textY, day.totals);
		const std::string matches = FormatText("%d %s", day.totals.matches, L(day.totals.matches == 1 ? "match" : "matches").c_str());
		x -= 14.0f * em + ImGui::CalcTextSize(matches.c_str()).x;
		draw->AddText(ImVec2(x, textY), LabUi::Faint(), matches.c_str());

		LabUi::TextEllipsis(draw, ImVec2(a.x + 28.0f * em, textY), x - 16.0f * em, day.label.c_str(), LabUi::Text());
		return clicked;
	}

	void DrawMatchRow(const RankHistory::Entry& entry, const ImVec2& start, float w, float h)
	{
		const float em = LabUi::Em();
		const float lineH = ImGui::GetTextLineHeight();
		ImGui::PushID(&entry);
		ImGui::InvisibleButton("##match", ImVec2(w, h));
		const bool rowHovered = ImGui::IsItemHovered();
		SteamUserMenu::Attach(entry.opponentSteamId, entry.opponentName, entry.opponentCharacterId);
		ImGui::PopID();

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 end(start.x + w, start.y + h - 4.0f * em);
		const float mid = (start.y + end.y) * 0.5f;
		draw->AddRectFilled(start, end, rowHovered ? LabUi::RowHover() : LabUi::Row(), 7.0f * em);
		const ImU32 resultColour = entry.result == 'W' ? LabUi::Good() : entry.result == 'L' ? LabUi::Bad() : LabUi::Faint();
		draw->AddRectFilled(start, ImVec2(start.x + 4.0f * em, end.y), resultColour, 7.0f * em, ImDrawFlags_RoundCornersLeft);

		bool subTip = false; // a part of the row showed its own tooltip
		auto tipOver = [&](const ImVec2& a, const ImVec2& b, const std::string& text) {
			if (rowHovered && ImGui::IsMouseHoveringRect(a, b))
			{
				ImGui::SetTooltip("%s", text.c_str());
				subTip = true;
			}
		};

		// Time, then the result.
		std::tm tm = {};
		LocalDayKey(entry.unixTime, &tm);
		char timeText[16];
		std::strftime(timeText, sizeof(timeText), "%H:%M", &tm);
		float x = start.x + 14.0f * em;
		draw->AddText(ImVec2(x, mid - lineH * 0.5f), LabUi::Soft(), timeText);
		x += ImGui::CalcTextSize("00:00").x + 12.0f * em;
		const std::string result = entry.result == 'W' ? L("WIN") : entry.result == 'L' ? L("LOSE") : std::string("?");
		x += Pill(draw, ImVec2(x, mid - (lineH + 4.0f * em) * 0.5f), result.c_str(), resultColour, 50.0f * em) + 14.0f * em;

		// The matchup: your character against theirs.
		const float icon = 30.0f * em;
		const std::string mine = getCharacterNameByIndexA(static_cast<int>(entry.characterId));
		CharacterIcon::Draw(draw, static_cast<int>(entry.characterId), ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f), true);
		tipOver(ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f), FormatText(L("You: %s").c_str(), mine.c_str()));
		x += icon + 6.0f * em;
		const std::string vs = L("vs");
		draw->AddText(ImVec2(x, mid - lineH * 0.5f), LabUi::Faint(), vs.c_str());
		x += ImGui::CalcTextSize(vs.c_str()).x + 6.0f * em;
		const bool knownOpponentCharacter = entry.opponentCharacterId >= 0;
		const std::string theirs = knownOpponentCharacter ? getCharacterNameByIndexA(entry.opponentCharacterId) : std::string("?");
		if (knownOpponentCharacter)
		{
			CharacterIcon::Draw(draw, entry.opponentCharacterId, ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f));
			tipOver(ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f), theirs);
		}
		else
		{
			draw->AddRectFilled(ImVec2(x + 4.0f * em, mid - icon * 0.5f + 4.0f * em), ImVec2(x + icon - 4.0f * em, mid + icon * 0.5f - 4.0f * em), LabUi::Field(), 4.0f * em);
			draw->AddText(ImVec2(x + (icon - ImGui::CalcTextSize("?").x) * 0.5f, mid - lineH * 0.5f), LabUi::Faint(), "?");
		}
		x += icon + 14.0f * em;

		// Right side first, so the opponent's name knows where to stop: the LP, then the rank.
		const float lpRight = end.x - 12.0f * em;
		const float lpW = 86.0f * em;
		{
			const int32_t delta = entry.LpDelta();
			const std::string d = FormatSigned(delta);
			const float big = ImGui::GetFontSize() * 1.15f;
			const ImVec2 ds = ImGui::GetFont()->CalcTextSizeA(big, FLT_MAX, 0.0f, d.c_str());
			draw->AddText(ImGui::GetFont(), big, ImVec2(lpRight - ds.x, mid - ds.y + 1.0f * em), DeltaColor(delta), d.c_str());
			const std::string after = FormatThousands(entry.lpAfter) + " LP";
			draw->AddText(ImVec2(lpRight - ImGui::CalcTextSize(after.c_str()).x, mid + 2.0f * em), LabUi::Faint(), after.c_str());
		}
		const float rankRight = lpRight - lpW - 10.0f * em;
		float rankLeft = rankRight;
		{
			const float chipY = mid - (lineH + 4.0f * em) * 0.5f;
			const float chipW = RankChip(draw, ImVec2(0, 0), entry.rankAfter, entry.unrankedAfter, true);
			rankLeft = rankRight - chipW;
			RankChip(draw, ImVec2(rankLeft, chipY), entry.rankAfter, entry.unrankedAfter);
			if (entry.RankedUp() || entry.RankedDown())
			{
				const bool up = entry.RankedUp();
				const std::string label = up ? L("RANK UP") : L("RANK DOWN");
				const float pw = Pill(draw, ImVec2(0, 0), label.c_str(), 0, 0.0f, true);
				rankLeft -= pw + 6.0f * em;
				Pill(draw, ImVec2(rankLeft, chipY), label.c_str(), up ? LabUi::Gold() : LabUi::Bad());
			}
		}

		// The opponent: picture, name, and their character and rank under it.
		const float nameMax = rankLeft - 14.0f * em;
		const float pic = 28.0f * em;
		if (x + pic < nameMax)
		{
			const ImVec2 picMin(x, mid - pic * 0.5f);
			SteamAvatars::Draw(draw, entry.opponentSteamId, picMin, ImVec2(picMin.x + pic, picMin.y + pic));
			x += pic + 9.0f * em;
		}
		const char* name = entry.opponentName.empty() ? "?" : entry.opponentName.c_str();
		LabUi::TextEllipsis(draw, ImVec2(x, mid - lineH - 1.0f * em), nameMax, name, LabUi::Text());
		float x2 = x;
		if (knownOpponentCharacter)
		{
			LabUi::TextEllipsis(draw, ImVec2(x2, mid + 2.0f * em), nameMax, theirs.c_str(), LabUi::Soft());
			x2 += ImGui::CalcTextSize(theirs.c_str()).x + 8.0f * em;
		}
		if (entry.opponentVisibleRank >= 0)
		{
			const uint32_t rank = static_cast<uint32_t>(entry.opponentVisibleRank);
			const bool unranked = entry.opponentVisibleRank == 0;
			const float cw = RankChip(draw, ImVec2(0, 0), rank, unranked, true);
			if (x2 + cw <= nameMax)
			{
				RankChip(draw, ImVec2(x2, mid), rank, unranked);
			}
		}

		// The whole match on hover: what the row says plus the LP and rank before it.
		if (rowHovered && !subTip)
		{
			std::string tip = FormatText(L("%s vs %s (%s)").c_str(), mine.c_str(), name, theirs.c_str());
			tip += "\n" + FormatText(L("LP: %s -> %s (%s)").c_str(), FormatThousands(entry.lpBefore).c_str(),
				FormatThousands(entry.lpAfter).c_str(), FormatSigned(entry.LpDelta()).c_str());
			tip += "\n" + FormatText(L("Rank: %s -> %s").c_str(), FormatVisibleRankLabel(entry.rankBefore, entry.unrankedBefore).c_str(),
				FormatVisibleRankLabel(entry.rankAfter, entry.unrankedAfter).c_str());
			if (entry.opponentVisibleRank >= 0)
				tip += "\n" + FormatText(L("Their rank: %s").c_str(),
					FormatVisibleRankLabel(static_cast<uint32_t>(entry.opponentVisibleRank), entry.opponentVisibleRank == 0).c_str());
			ImGui::SetTooltip("%s", tip.c_str());
		}
	}

	// The list: a day header, then (if the day is open) its matches, for every day. All items
	// are the same height so ImGuiListClipper can skip what is out of view.
	struct ListItem
	{
		const DayGroup* day;
		const RankHistory::Entry* entry; // null = the day's header
	};
}

void RankHistoryWindow::BeforeDraw()
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(880.0f, display.x * 0.85f), (std::min)(640.0f, display.y * 0.85f));
	ImGui::SetNextWindowSize(size, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(600.0f, 340.0f), ImVec2(4000.0f, 4000.0f));
	// Solid, unlike the overlay's usual see-through windows: this one is read like a page.
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void RankHistoryWindow::Draw()
{
	LabUi::Scope look;
	const float em = LabUi::Em();
	RebuildView();

	// Filter, how many matches it shows, and clear.
	LabUi::BeginCard("##rank_history_head", 0.0f, 0.0f, -1.0f, false);
	{
		CharacterFilter(210.0f * em);
		RebuildView();

		ImGui::SameLine(0.0f, 12.0f * em);
		ImGui::AlignTextToFramePadding();
		const std::string shown = FormatText("%d %s", g_view.allTime.matches, L(g_view.allTime.matches == 1 ? "match" : "matches").c_str());
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(shown.c_str());
		ImGui::PopStyleColor();

		const float side = ImGui::GetFrameHeight();
		LabUi::SameLineRight(side);
		const bool nothing = RankHistory::CountForLocalAccount() == 0;
		if (LabUi::IconButton("##clear_history", LabUi::Icon_Trash, side, LabUi::Soft(), L("Clear history...").c_str(), true, nothing))
			ImGui::OpenPopup(L("Clear rank history?###ClearRankHistory").c_str());
		DrawClearPopup();
		RebuildView();
	}
	LabUi::EndCard();

	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));

	// Totals.
	{
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		const float tileWidth = (ImGui::GetContentRegionAvail().x - spacing * 2.0f) / 3.0f;
		DrawSummaryTile("##today", L("Today"), g_view.today, tileWidth);
		ImGui::SameLine();
		DrawSummaryTile("##week", L("Last 7 days"), g_view.week, tileWidth);
		ImGui::SameLine();
		DrawSummaryTile("##all", L("All time"), g_view.allTime, tileWidth);
	}

	if (g_view.days.empty())
	{
		const std::string line1 = L("No ranked matches recorded yet.");
		const std::string line2 = L("Every ranked match you play from now on shows up here, with how it moved your LP.");
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const ImVec2 at = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float midY = at.y + (std::max)(70.0f * em, avail.y * 0.4f);
		LabUi::DrawIcon(draw, LabUi::Icon_Calendar, ImVec2(at.x + avail.x * 0.5f, midY - 28.0f * em), 32.0f * em, LabUi::Faint());
		const ImVec2 s1 = ImGui::CalcTextSize(line1.c_str());
		draw->AddText(ImVec2(at.x + (avail.x - s1.x) * 0.5f, midY), LabUi::Text(), line1.c_str());
		const float wrap = (std::min)(avail.x - 40.0f * em, 440.0f * em);
		const ImVec2 s2 = ImGui::CalcTextSize(line2.c_str(), nullptr, false, wrap);
		draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + (avail.x - s2.x) * 0.5f, midY + s1.y + 6.0f * em),
			LabUi::Faint(), line2.c_str(), nullptr, wrap);
		ImGui::Dummy(ImVec2(avail.x, (std::max)(1.0f, avail.y)));
		return;
	}

	ImGui::Dummy(ImVec2(0.0f, 0.0f));

	std::vector<ListItem> items;
	items.reserve(g_view.days.size() * 2);
	for (const DayGroup& day : g_view.days)
	{
		items.push_back({ &day, nullptr });
		if (g_openDays.count(day.key) != 0)
			for (const RankHistory::Entry* entry : day.entries)
				items.push_back({ &day, entry });
	}

	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.0f));
	ImGui::BeginChild("##rank_history_days", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	const float itemH = 46.0f * em;
	int toggleDay = -1;
	ImGuiListClipper clip;
	clip.Begin(static_cast<int>(items.size()), itemH);
	while (clip.Step())
	{
		for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
		{
			const ListItem& item = items[static_cast<size_t>(i)];
			const ImVec2 start = ImGui::GetCursorScreenPos();
			const float w = ImGui::GetContentRegionAvail().x;
			if (!item.entry)
			{
				if (DrawDayHeader(*item.day, g_openDays.count(item.day->key) != 0, start, w, itemH))
					toggleDay = item.day->key;
			}
			else
			{
				DrawMatchRow(*item.entry, start, w, itemH);
			}
			ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + itemH));
		}
	}
	ImGui::Dummy(ImVec2(0.0f, 0.0f));
	ImGui::EndChild();
	ImGui::PopStyleVar();

	if (toggleDay >= 0)
	{
		if (g_openDays.count(toggleDay))
			g_openDays.erase(toggleDay);
		else
			g_openDays.insert(toggleDay);
	}
}
