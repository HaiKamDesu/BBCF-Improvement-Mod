#include "RankedListFilterWindow.h"

#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Network/RankedListConnectionFilter.h"
#include "Network/TestLink.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/Window/NetworkSquareColorWindow.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace
{
	// 0-4 Delay/connection tag color, as specified for this list: worst (0) to
	// best (4). Distinct from the native netcolor square (0-8), which already
	// has its own palette in NetworkSquareColorWindow.
	ImVec4 GetConnectionTagColor(int delayDigit)
	{
		switch (delayDigit)
		{
		case 0: return ImVec4(0.90f, 0.20f, 0.20f, 1.0f); // red
		case 1: return ImVec4(0.62f, 0.32f, 0.90f, 1.0f); // purple
		case 2: return ImVec4(0.95f, 0.55f, 0.10f, 1.0f); // orange
		case 3: return ImVec4(0.30f, 0.85f, 0.30f, 1.0f); // green
		case 4: return ImVec4(0.92f, 0.92f, 0.92f, 1.0f); // white
		default: return ImVec4(0.55f, 0.55f, 0.55f, 1.0f); // unresolved
		}
	}

	// Developer preview (TestLink "dev.listfilter <0|1|2>", dev builds only): 1 keeps the ranked
	// list's window open off the list, 2 the player room list's, both with made-up hidden rows,
	// so their look can be checked without searching online.
	int g_devPreview = 0;

	void RegisterDevCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
			return;
		s_done = true;
		TestLink::RegisterCommand("dev.listfilter", [](const std::string& a) { g_devPreview = atoi(a.c_str()); });
	}

	void FakeHiddenPeers(bool rooms, std::vector<RankedListConnectionFilter::HiddenPeerInfo>* out)
	{
		using R = RankedListConnectionFilter::HiddenReason;
		struct Row { const char* name; R reason; uint8_t color; int rank; int delay; int rtt; int members; };
		const Row ranked[] = {
			{ "Kamuy", R::Unreachable, 3, 23, 2, 96, -1 },
			{ "night_owl", R::NetworkFilter, 6, 8, 1, 141, -1 },
			{ "Ragna Main 2009", R::Requirement, 1, 33, 3, 61, -1 },
			{ "zz", R::ConnectionFailed, 0xFF, -1, -1, -1, -1 },
		};
		const Row room[] = {
			{ "Casuals, all welcome", R::RoomFull, 4, -1, 3, 58, 6 },
			{ "Tager-only lobby", R::RoomStuck, 2, -1, 2, 102, 3 },
			{ "EU late night", R::NetworkFilter, 7, -1, 0, 260, 2 },
		};
		const Row* rows = rooms ? room : ranked;
		const int count = rooms ? 3 : 4;
		for (int i = 0; i < count; ++i)
		{
			RankedListConnectionFilter::HiddenPeerInfo p;
			p.steamId = 76561190000000000ull + i;
			p.name = rows[i].name;
			p.reason = rows[i].reason;
			p.netColor = rows[i].color;
			p.rank = rows[i].rank;
			p.delayDigit = rows[i].delay;
			p.rttMs = rows[i].rtt;
			p.members = rows[i].members;
			p.memberMax = rows[i].members >= 0 ? 8 : -1;
			out->push_back(p);
		}
	}
}

bool& RankedListFilterWindow::ShowWindowSetting() const
{
	return IsPlayerRooms() ? Settings::settingsIni.showPlayerRoomListFilterWindow : Settings::settingsIni.showRankedListFilterWindow;
}

bool& RankedListFilterWindow::ShowHiddenPopupSetting() const
{
	return IsPlayerRooms() ? Settings::settingsIni.showPlayerRoomListHiddenPopup : Settings::settingsIni.showRankedListHiddenPopup;
}

int& RankedListFilterWindow::SortModeSetting() const
{
	return IsPlayerRooms() ? Settings::settingsIni.playerRoomListSortMode : Settings::settingsIni.rankedListSortMode;
}

int& RankedListFilterWindow::NetworkFilterSetting() const
{
	return IsPlayerRooms() ? Settings::settingsIni.playerRoomListNetworkFilter : Settings::settingsIni.rankedListNetworkFilter;
}

bool& RankedListFilterWindow::HideUnmetSetting() const
{
	return IsPlayerRooms() ? Settings::settingsIni.playerRoomListHideUnmetRequirement : Settings::settingsIni.hideUnmetRequirementRooms;
}

void RankedListFilterWindow::UpdateAutoVisibility()
{
	// The window hosts the filter's own enable toggle, so it must be available
	// whenever the ranked list is open regardless of whether the filter is
	// currently on - otherwise a user who disabled the filter inside it could
	// never bring it back from here.
	RegisterDevCommands();
	const bool shouldShow =
		ShowWindowSetting() &&
		(RankedListConnectionFilter::GetInstance().IsListOpen(m_kind) || g_devPreview == (IsPlayerRooms() ? 2 : 1));

	if (shouldShow && !IsOpen())
	{
		LOG(1, "[RankedListFilter] %s config window opening (showSetting=%d)\n",
			IsPlayerRooms() ? "player room" : "ranked", ShowWindowSetting() ? 1 : 0);
		Open();
	}
	else if (!shouldShow && IsOpen())
	{
		LOG(1, "[RankedListFilter] %s config window closing (showSetting=%d)\n",
			IsPlayerRooms() ? "player room" : "ranked", ShowWindowSetting() ? 1 : 0);
		Close();
	}
}

void RankedListFilterWindow::DrawSortCombo()
{
	std::vector<std::string> labels;
	if (IsPlayerRooms())
	{
		// Same order as PlayerRoomListSortMode_.
		labels = {
			L("Default"),
			L("Best to Worst Connection"),
			L("Worst to Best Connection"),
			L("Most to Fewest Players"),
			L("Fewest to Most Players"),
			L("Largest to Smallest Room"),
			L("Smallest to Largest Room"),
			L("Names in A-Z Order"),
			L("Names in Z-A Order"),
		};
	}
	else
	{
		// Same order as RankedListSortMode_.
		labels = {
			L("Default"),
			L("Best to Worst Connection"),
			L("Worst to Best Connection"),
			L("Closest to Furthest from my Level"),
			L("Furthest to Closest from my Level"),
			L("Highest to Lowest Level"),
			L("Lowest to Highest Level"),
			L("Names in A-Z Order"),
			L("Names in Z-A Order"),
		};
	}
	std::vector<const char*> items;
	for (const std::string& label : labels)
	{
		items.push_back(label.c_str());
	}
	const int count = static_cast<int>(items.size());

	int& setting = SortModeSetting();
	int sortMode = setting;
	if (sortMode < 0 || sortMode >= count)
	{
		sortMode = 0;
	}
	ImGui::SetNextItemWidth(-FLT_MIN);
	if (ImGui::Combo("##sort", &sortMode, items.data(), count))
	{
		setting = sortMode;
		Settings::changeSetting(IniKey("RankedListSortMode", "PlayerRoomListSortMode"), std::to_string(sortMode));
	}
	LabUi::ItemTip(IsPlayerRooms()
		? L("Reorders the player room list itself. Connection order matches the list's own Delay rating (0-4) once the game has measured it for a room, updating as it changes. Player counts are the ones the list itself shows, as of the last search.").c_str()
		: L("Reorders the ranked search list itself. Connection order matches the list's own Delay rating (0-4) once the game has measured it for a player, updating as it changes; falls back to the mod's own reachability check timing as a rough estimate until then. Level order uses each player's advertised rank.").c_str());
}

void RankedListFilterWindow::BeforeDraw()
{
	// Fits its content the first time; then the player can resize it, down to the width its
	// rows need and the height of the one-row sort card plus the hide card's title (the rest
	// scrolls).
	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2(360.0f * em, 0.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(330.0f * em, 100.0f * em), ImVec2(FLT_MAX, FLT_MAX));
	ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void RankedListFilterWindow::Draw()
{
	RankedListConnectionFilter& filter = RankedListConnectionFilter::GetInstance();
	LabUi::Scope look;
	const float em = LabUi::Em();

	// ---- The order of the list (independent of the filters): one row, the label and its choice ----
	LabUi::BeginCard("##lf_sort");
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(L("Sort").c_str());
	ImGui::SameLine(0.0f, 10.0f * em);
	DrawSortCombo();
	LabUi::EndCard();

	// ---- What to hide ----
	LabUi::BeginCard("##lf_hide");
	LabUi::CardTitle(L("Hide from the list").c_str());

	// Connection filter, in the units the lists show (Kam 2026-12-18): with the game's 0-4 tags
	// the minimum tag a row must show; with ms (ConnectionBadgeShowsMs) the highest ping, typed.
	const RoomListKind kind = IsPlayerRooms() ? RoomListKind::PlayerRooms : RoomListKind::Ranked;
	if (Settings::settingsIni.connectionBadgeShowsMs)
	{
		int& limitSetting = IsPlayerRooms() ? Settings::settingsIni.playerRoomListMaxPingMs : Settings::settingsIni.rankedListMaxPingMs;
		int limit = (std::max)(0, limitSetting);
		const std::string pingTip = IsPlayerRooms()
			? L("Hides rooms whose ping to you is above this many milliseconds. 0 shows every room. Rooms whose ping hasn't been measured yet stay visible until it is; rows are hidden and restored live as the ping changes.")
			: L("Hides players whose ping to you is above this many milliseconds. 0 shows everyone. Players whose ping hasn't been measured yet stay visible until it is; rows are hidden and restored live as the ping changes.");
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Ping at most").c_str());
		LabUi::ItemTip(pingTip.c_str());
		const std::string unit = limit > 0 ? std::string("ms") : L("ms (no limit)");
		const float boxW = 56.0f * em;
		LabUi::SameLineRight(boxW + ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(L("ms (no limit)").c_str()).x);
		ImGui::SetNextItemWidth(boxW);
		// Live while typing; written to settings.ini once the box is left.
		if (ImGui::InputInt("##lf_ping", &limit, 0, 0))
			limitSetting = (std::max)(0, (std::min)(limit, 999));
		if (ImGui::IsItemDeactivatedAfterEdit())
			Settings::changeSetting(IniKey("RankedListMaxPingMs", "PlayerRoomListMaxPingMs"), std::to_string(limitSetting));
		LabUi::ItemTip(pingTip.c_str());
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", unit.c_str());
	}
	else
	{
		// Minimum Delay rating a row must show to stay listed.
		int networkFilter = NetworkFilterSetting();
		if (networkFilter < 0 || networkFilter > 4)
		{
			networkFilter = 0;
		}
		const std::string allLabel = L("All");
		const char* networkFilterItems[5] = { allLabel.c_str(), "1+", "2+", "3+", "4" };
		const char* networkTip = IsPlayerRooms()
			? "Hides rooms whose Delay rating (0-4) is below the selected level. Rooms whose rating hasn't been measured yet stay visible until it resolves; rows are hidden and restored live as ratings change."
			: "Hides players whose Delay rating (0-4) is below the selected level. Players whose rating hasn't been measured yet stay visible until it resolves; rows are hidden and restored live as ratings change.";
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Connection at least").c_str());
		LabUi::ItemTip(L(networkTip).c_str());
		float segmentWidth = 4.0f * em;
		for (const char* label : networkFilterItems)
			segmentWidth += ImGui::CalcTextSize(label).x + 18.0f * em + 2.0f * em;
		LabUi::SameLineRight(segmentWidth);
		if (LabUi::Segment("##lf_network", networkFilterItems, 5, &networkFilter))
		{
			NetworkFilterSetting() = networkFilter;
			Settings::changeSetting(IniKey("RankedListNetworkFilter", "PlayerRoomListNetworkFilter"), std::to_string(networkFilter));
		}
		LabUi::ItemTip(L(networkTip).c_str());
	}
	const bool connectionFilterOn = RankedListConnectionFilter::ConnectionFilterOn(kind);
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	// Reachability probing is ranked-only (it opens P2P sessions to the hosts),
	// so the player room list has no "hide unreachable" switch.
	bool enableFilter = !IsPlayerRooms() && Settings::settingsIni.enableRankedListConnectionFilter;
	if (!IsPlayerRooms())
	{
		if (LabUi::OptionSwitch("##lf_unreachable", &enableFilter, L("Unreachable players").c_str(), L("checked again every 15 s").c_str(),
				L("Checks in the background whether listed players are actually reachable and hides confirmed-unreachable ones from the ranked search list. Everyone (hidden players included) is re-checked every 15 seconds, so players whose connection recovers reappear on their own. Click the hidden counter below to see and restore hidden players manually.").c_str()))
		{
			Settings::settingsIni.enableRankedListConnectionFilter = enableFilter;
			Settings::changeSetting("EnableRankedListConnectionFilter", enableFilter ? "1" : "0");
		}
	}

	bool hideUnmet = HideUnmetSetting();
	if (LabUi::OptionSwitch("##lf_unmet", &hideUnmet, L("Rooms you can't enter").c_str(), L("their connection requirement").c_str(),
			L("Some rooms require a minimum connection quality and show \"The room's connectivity requirements are not met\" when you try to enter. This hides those rooms once your Delay rating to them is measured, so everything left in the list is actually joinable.").c_str()))
	{
		HideUnmetSetting() = hideUnmet;
		Settings::changeSetting(IniKey("HideUnmetRequirementRooms", "PlayerRoomListHideUnmetRequirement"), hideUnmet ? "1" : "0");
	}
	LabUi::EndCard();

	if (g_devPreview)
		m_showHiddenPopup = true;
	// ---- What the last search hid (any filtering feature can hide rows) ----
	if (!enableFilter && !connectionFilterOn && !hideUnmet && !g_devPreview)
	{
		if (m_showHiddenPopup)
		{
			m_showHiddenPopup = false;
		}
		return;
	}

	size_t shownCount = 0;
	size_t hiddenCount = 0;
	filter.GetLastListCounts(&shownCount, &hiddenCount);

	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", FormatText(L("Last search: %d shown").c_str(), static_cast<int>(shownCount)).c_str());
	const std::string hiddenLabel = FormatText(L("Hidden (%d)").c_str(), static_cast<int>(hiddenCount));
	LabUi::SameLineRight(ImGui::CalcTextSize(hiddenLabel.c_str()).x + 40.0f * em);
	if (LabUi::IconTextButton("##lf_hidden", LabUi::Icon_Eye, hiddenLabel.c_str(), m_showHiddenPopup))
	{
		m_showHiddenPopup = !m_showHiddenPopup;
		ShowHiddenPopupSetting() = m_showHiddenPopup;
		Settings::changeSetting(IniKey("ShowRankedListHiddenPopup", "ShowPlayerRoomListHiddenPopup"), m_showHiddenPopup ? "1" : "0");
	}
	else if (!m_showHiddenPopup && ShowHiddenPopupSetting())
	{
		// Reopen automatically - the setting says the user wants this
		// visible whenever there are hidden players to show.
		m_showHiddenPopup = true;
	}
	LabUi::ItemTip(IsPlayerRooms() ? L("The rooms the filters took out of the list, and why. Restore any of them from there.").c_str()
		: L("The players the filters took out of the list, and why. Restore any of them from there.").c_str());

	if (m_showHiddenPopup)
	{
		DrawHiddenPlayersPopup();
		if (!m_showHiddenPopup && ShowHiddenPopupSetting())
		{
			// Closed via the popup's own X - persist so it stays closed
			// until manually reopened.
			ShowHiddenPopupSetting() = false;
			Settings::changeSetting(IniKey("ShowRankedListHiddenPopup", "ShowPlayerRoomListHiddenPopup"), "0");
		}
	}
}

void RankedListFilterWindow::DrawHiddenPlayersPopup()
{
	RankedListConnectionFilter& filter = RankedListConnectionFilter::GetInstance();
	const float em = LabUi::Em();

	std::vector<RankedListConnectionFilter::HiddenPeerInfo> hiddenPeers;
	if (g_devPreview)
		FakeHiddenPeers(IsPlayerRooms(), &hiddenPeers);
	else
		filter.GetHiddenPeers(&hiddenPeers);

	// Resizable (Kam 2026-12-17: to show more of the list and make it wider). The first time it
	// opens it is as tall as its rows, up to about eight of them; past the window's height the
	// list scrolls.
	const float rowH = 44.0f * em;
	const float firstListH = (std::max)(1.0f, (std::min)(8.0f, static_cast<float>(hiddenPeers.size()))) * rowH + 2.0f * em;
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, ImGui::GetFrameHeight() + 96.0f * em + firstListH), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f * em, 150.0f * em), ImVec2(FLT_MAX, FLT_MAX));
	ImGui::SetNextWindowBgAlpha(0.97f);
	// Separate ImGui ids so the two lists' popups keep their own position/size.
	const std::string popupTitle = IsPlayerRooms()
		? L("Hidden rooms") + "###PlayerRoomListHidden"
		: L("Hidden players") + "###RankedListHidden";
	if (!ImGui::Begin(popupTitle.c_str(), &m_showHiddenPopup, ImGuiWindowFlags_NoCollapse))
	{
		ImGui::End();
		return;
	}
	Seasonal::WindowBack();   // no-ops unless a seasonal look is on
	std::unique_ptr<LabUi::Scope> look;   // popped before ImGui::End
	look.reset(new LabUi::Scope());

	if (hiddenPeers.empty())
	{
		LabUi::BeginCard("##hidden_empty");
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float s = 30.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddCircleFilled(ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.5f, LabUi::Field(), 32);
		LabUi::DrawIcon(draw, LabUi::Icon_Eye, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), 15.0f * em, LabUi::Soft());
		ImGui::Dummy(ImVec2(s, s));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::BeginGroup();
		ImGui::TextUnformatted(IsPlayerRooms() ? L("No rooms are currently hidden.").c_str() : L("No players are currently hidden.").c_str());
		LabUi::Hint(L("Rows the filters take out of the list show here, with the reason.").c_str());
		ImGui::EndGroup();
		LabUi::EndCard();
		look.reset();
		Seasonal::WindowFront();
		ImGui::End();
		return;
	}

	// Head: how many, what brings them back, and Restore all.
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(FormatText(L("%d hidden").c_str(), static_cast<int>(hiddenPeers.size())).c_str());
	if (hiddenPeers.size() > 1)
	{
		const std::string restoreAll = L("Restore all");
		LabUi::SameLineRight(ImGui::CalcTextSize(restoreAll.c_str()).x + 40.0f * em);
		if (LabUi::IconTextButton("##restore_all", LabUi::Icon_Reset, restoreAll.c_str()))
		{
			filter.RestoreAllPeers();
		}
	}
	LabUi::Hint(L("They come back on their own when the reason goes away. Restore brings one back now.").c_str());
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	// The rest of the window, scrolling when the rows don't fit.
	ImGui::BeginChild("hidden_players_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	for (const RankedListConnectionFilter::HiddenPeerInfo& peer : hiddenPeers)
	{
		const char* reason = "unreachable";
		switch (peer.reason)
		{
		case RankedListConnectionFilter::HiddenReason::ConnectionFailed: reason = "connection failed"; break;
		case RankedListConnectionFilter::HiddenReason::NetworkFilter:
			reason = Settings::settingsIni.connectionBadgeShowsMs ? "ping above your limit" : "below network filter";
			break;
		case RankedListConnectionFilter::HiddenReason::Requirement:      reason = "network requirements not met"; break;
		case RankedListConnectionFilter::HiddenReason::RoomClosed:       reason = "room closed"; break;
		case RankedListConnectionFilter::HiddenReason::RoomFull:         reason = "room full"; break;
		case RankedListConnectionFilter::HiddenReason::RoomBroken:       reason = "room broken (host stuck)"; break;
		case RankedListConnectionFilter::HiddenReason::RoomStuck:        reason = "stuck room (says full, lobby has a free slot)"; break;
		default: break;
		}

		ImGui::PushID(static_cast<int>(peer.steamId & 0xFFFFFFFFu));
		const ImVec2 start = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = rowH - 4.0f * em;
		ImDrawList* const draw = ImGui::GetWindowDrawList();
		const bool hovered = ImGui::IsMouseHoveringRect(start, ImVec2(start.x + w, start.y + h)) && ImGui::IsWindowHovered();
		draw->AddRectFilled(start, ImVec2(start.x + w, start.y + h), hovered ? LabUi::RowHover() : LabUi::Row(), 7.0f * em);

		// The row's own square (as the game's list draws it), then name and the details.
		const float square = 14.0f * em;
		const float lineH = ImGui::GetTextLineHeight();
		const float line1 = start.y + 5.0f * em;
		const float line2 = line1 + lineH + 3.0f * em;
		const ImVec2 sq(start.x + 9.0f * em, line1 + (lineH - square) * 0.5f);
		draw->AddRectFilled(sq, ImVec2(sq.x + square, sq.y + square), ImGui::GetColorU32(GetNetColorVec4(peer.netColor)), 3.0f * em);
		draw->AddRect(sq, ImVec2(sq.x + square, sq.y + square), LabUi::Line(), 3.0f * em);

		const std::string restore = L("Restore");
		const float buttonW = ImGui::CalcTextSize(restore.c_str()).x + 16.0f * em;
		const float textRight = start.x + w - buttonW - 14.0f * em;
		float x = sq.x + square + 8.0f * em;
		const std::string name = peer.name.empty() ? "???" : peer.name;
		LabUi::TextEllipsis(draw, ImVec2(x, line1), textRight, name.c_str(), LabUi::Text());
		x += (std::min)(ImGui::CalcTextSize(name.c_str()).x, textRight - x) + 8.0f * em;

		// Rank, coloured the same way as the ranked progress overlay.
		if (peer.rank >= 0 && x < textRight)
		{
			const uint32_t visibleRank = InternalRankToVisibleRank(static_cast<uint32_t>(peer.rank), false);
			const std::string rankLabel = FormatVisibleRankLabel(visibleRank, false);
			draw->AddText(ImVec2(x, line1), ImGui::GetColorU32(GetVisibleRankColor(visibleRank, false)), rankLabel.c_str());
			x += ImGui::CalcTextSize(rankLabel.c_str()).x + 8.0f * em;
		}
		// Room occupancy (player rooms only).
		if (peer.members >= 0 && peer.memberMax > 0 && x < textRight)
		{
			const std::string members = FormatText("%d/%d", peer.members, peer.memberMax);
			LabUi::DrawIcon(draw, LabUi::Icon_People, ImVec2(x + 6.0f * em, line1 + lineH * 0.5f), 12.0f * em, LabUi::Faint());
			draw->AddText(ImVec2(x + 14.0f * em, line1), LabUi::Soft(), members.c_str());
			x += 14.0f * em + ImGui::CalcTextSize(members.c_str()).x + 8.0f * em;
		}
		// Connection tag (0-4 Delay digit), coloured per spec. Shown as the ping instead when
		// ConnectionBadgeShowsMs is on, matching what the game's list draws then.
		if (peer.delayDigit >= 0 && x < textRight)
		{
			char connLabel[16];
			if (Settings::settingsIni.connectionBadgeShowsMs && peer.rttMs >= 0)
				snprintf(connLabel, sizeof(connLabel), "%dms", peer.rttMs);
			else
				snprintf(connLabel, sizeof(connLabel), "%d", peer.delayDigit);
			draw->AddText(ImVec2(x, line1), ImGui::GetColorU32(GetConnectionTagColor(peer.delayDigit)), connLabel);
		}
		LabUi::TextEllipsis(draw, ImVec2(sq.x + square + 8.0f * em, line2), textRight, L(reason).c_str(), LabUi::Faint());
		SteamUserMenu::AttachWhen(hovered, peer.steamId, peer.name);

		ImGui::SetCursorScreenPos(ImVec2(start.x + w - buttonW - 6.0f * em, start.y + (h - ImGui::GetFrameHeight()) * 0.5f));
		if (LabUi::Button(restore.c_str()))
		{
			filter.RestorePeer(peer.steamId);
		}
		// The next row starts rowH below this one (the dummy adds the item spacing).
		ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rowH - ImGui::GetStyle().ItemSpacing.y));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		ImGui::PopID();
	}
	ImGui::EndChild();

	look.reset();
	Seasonal::WindowFront();
	ImGui::End();
}

void RankedListFilterWindow::AfterDraw()
{
	// AfterDraw only runs on frames where the window was open going into
	// Update(); m_windowOpen turning false here means the user clicked the X.
	// Per design, that is equivalent to unchecking the "show window" setting.
	if (!m_windowOpen && ShowWindowSetting())
	{
		ShowWindowSetting() = false;
		Settings::changeSetting(IniKey("ShowRankedListFilterWindow", "ShowPlayerRoomListFilterWindow"), "0");
	}
}
