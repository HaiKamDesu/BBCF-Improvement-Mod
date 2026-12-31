#include "RoomWindow.h"

#include "Audio/MusicCatalog.h"
#include "Audio/RebellionIII.h"
#include "Core/info.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/utils.h"
#include "Game/PerformanceMonitor.h"
#include "Game/gamestates.h"
#include "Game/Room/RoomMemberEntry.h"
#include "Network/RoomManager.h"
#include "Network/TestLink.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowManager.h"
#include "Overlay/Widget/GameModeSelectWidget.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Widget/MusicSelectWidget.h"
#include "Overlay/Widget/StageSelectWidget.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/Window/ConnectionIcons.h"
#include "Overlay/Window/PaletteEditorWindow.h"
#include "Overlay/Window/PerfStatsWindow.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

// The In-game window (F2, 2026-12-14; it was the Online window): everything you touch during a
// match in one place, built from the parts the mod menu already has - the Look & Sound palette
// view for the two sides (with each side's name, mod version and connection icons on top), the
// Game page's stage and music widgets, and folded below it the room's players, the "whose side
// is the lag on" verdict and the game mode. Works offline too (no room or connection there).
namespace
{
	using namespace PerformanceMonitor;

	// ---- remembered layout (menus.ini) ---------------------------------------------------

	enum Section
	{
		Section_Room,
		Section_Connection,
		Section_Mode,
		Section_Count
	};

	const char* const kSectionIniNames[Section_Count] = { "Room", "Connection", "Mode" };
	bool g_sectionOpen[Section_Count] = { false, false, false };

	void* Layout_ReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name)
	{
		return strcmp(name, "Layout") == 0 ? (void*)1 : nullptr;
	}

	void Layout_ReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line)
	{
		// Unknown keys are ignored: the Online window's "Players=", "Match=" and "Palettes=".
		int value = 0;
		for (int i = 0; i < Section_Count; ++i)
		{
			char key[32];
			sprintf_s(key, "%s=%%d", kSectionIniNames[i]);
			if (sscanf_s(line, key, &value) == 1) { g_sectionOpen[i] = value != 0; return; }
		}
	}

	void Layout_WriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
	{
		buf->appendf("[%s][Layout]\n", handler->TypeName);
		for (int i = 0; i < Section_Count; ++i)
			buf->appendf("%s=%d\n", kSectionIniNames[i], g_sectionOpen[i] ? 1 : 0);
		buf->append("\n");
	}

	// ---- dev preview -------------------------------------------------------------------
	// Debug builds with EnableInDevelopmentFeatures: a switch at the bottom of the window fakes the online
	// parts (room, players, mod versions, who decides; in a match the stats window's fake
	// players give the icons and the lag verdict), so every state can be seen without a
	// second player. Nothing is sent anywhere; the game is untouched.
	enum Preview
	{
		Preview_Off,
		Preview_YouDecide,     // online, this player is P1 and decides the stage and song
		Preview_TheyDecide,    // online, this player is P2; the other side decides
		Preview_Spectating,
		Preview_Count
	};
	int g_preview = Preview_Off;

#ifdef _DEBUG
	bool Previewing() { return g_preview != Preview_Off && Settings::settingsIni.enableInDevelopmentFeatures; }
#else
	bool Previewing() { return false; }   // Debug builds only: players never see it
#endif

	// ---- the room, real or previewed -----------------------------------------------------

	struct Member
	{
		std::string name;
		uint64_t steamId = 0;     // made-up ones in the preview (for the player menu)
		int role = -1;            // 0/1 = that side of this match, 2 = watching it, -1 = in the room, -2 = another match, 3 = playing (FFA)
		enum { NoMod, Version, OlderMod } mod = NoMod;
		std::string version;
	};

	bool Online()
	{
		return Previewing() || (g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional());
	}

	bool Spectator()
	{
		if (Previewing())
			return g_preview == Preview_Spectating;
		return Online() && g_interfaces.pRoomManager->GetThisPlayerRoomMemberEntry() &&
			g_interfaces.pRoomManager->IsThisPlayerSpectator();
	}

	std::string RoomTypeName()
	{
		return Previewing() ? std::string("Player Match") : g_interfaces.pRoomManager->GetRoomTypeName();
	}

	bool ThisSideDecides()
	{
		return Previewing() ? g_preview == Preview_YouDecide : RebellionIII::ThisSideDecides();
	}

	std::vector<Member> Members()
	{
		std::vector<Member> out;
		if (Previewing())
		{
			// Steam IDs too, for the player menu: this PC's own for "Kam", made-up ones for the rest.
			auto add = [&](const char* name, int role, int mod, const char* version) {
				Member m; m.name = name; m.role = role; m.mod = (decltype(m.mod))mod; m.version = version;
				m.steamId = strcmp(name, "Kam") == 0 && SteamUserMenu::SelfId() ? SteamUserMenu::SelfId() : 76561197960265728ull + (uint64_t)out.size() + 1;
				out.push_back(m);
			};
			if (g_preview == Preview_Spectating)
			{
				add("Heythan", 0, Member::Version, "v9.0");
				add("Tornillo", 1, Member::Version, "v8.9.3");
				add("Kam", 2, Member::Version, MOD_VERSION);
				add("Molu", -1, Member::NoMod, "");
			}
			else
			{
				const int me = g_preview == Preview_YouDecide ? 0 : 1;
				add("Kam", me, Member::Version, MOD_VERSION);
				add("Heythan", 1 - me, Member::Version, "v9.0");
				add("Molu", 2, Member::NoMod, "");
				add("Tornillo", -1, Member::OlderMod, "");
			}
			return out;
		}

		RoomManager* const room = g_interfaces.pRoomManager;
		const RoomMemberEntry* const self = room->GetThisPlayerRoomMemberEntry();
		RoomType roomType = RoomType_Lobby;
		const bool ffa = room->TryGetRoomType(&roomType) && roomType == RoomType_FFA;
		for (uint16_t i = 0; i < MAX_PLAYERS_IN_ROOM; ++i)
		{
			const RoomMemberEntry* entry = room->GetRoomMemberEntryByIndex(i);
			if (!entry)
				continue;
			Member m;
			m.steamId = entry->steamId;
			const char* name = g_interfaces.pSteamFriendsWrapper ? g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(entry->steamId)) : nullptr;
			m.name = name && name[0] ? name : "?";
			const bool sameMatch = self && self->matchId != 0 && entry->matchId == self->matchId;
			if (entry->matchId == 0)
				m.role = -1;
			else if (!sameMatch)
				m.role = -2;
			else if (ffa)
				m.role = 3;   // FFA slots do not map to P1/P2 here
			else
				m.role = entry->matchPlayerIndex <= 1 ? entry->matchPlayerIndex : 2;
			IMPlayer imPlayer;
			if (self && entry->steamId == self->steamId)
			{
				m.mod = Member::Version;
				m.version = MOD_VERSION;
			}
			else if (room->FindIMPlayer(entry->steamId, &imPlayer))
			{
				m.mod = imPlayer.versionKnown ? Member::Version : Member::OlderMod;
				m.version = imPlayer.modVersion;
			}
			out.push_back(m);
		}
		return out;
	}

	// The mod version a room member runs, in its colour; the tooltip says what it means.
	void ModVersion(const Member& m)
	{
		if (m.mod == Member::Version)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "%s", m.version.c_str());
		}
		else if (m.mod == Member::OlderMod)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", L("Older mod").c_str());
			LabUi::ItemTip(L("Runs a version of the mod older than 8.9.2, which does not say which version it is.").c_str());
		}
		else
		{
			ImGui::TextDisabled("%s", L("No mod").c_str());
			LabUi::ItemTip(L("No reply to the mod's room handshake: this player runs the plain game. Someone who has only just joined can show this for a moment.").c_str());
		}
	}

	// "P1" / "P2" in a small coloured box.
	void SideTag(int side)
	{
		const float em = LabUi::Em();
		const char* text = side == 0 ? "P1" : "P2";
		const ImVec2 ts = ImGui::CalcTextSize(text);
		const ImVec2 size(ts.x + 8.0f * em, ImGui::GetTextLineHeight() + 2.0f * em);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::Dummy(size);
		const ImU32 colour = side == 0 ? IM_COL32(200, 64, 72, 255) : IM_COL32(64, 118, 214, 255);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), colour, 3.0f * em);
		draw->AddText(ImVec2(pos.x + 4.0f * em, pos.y + 1.0f * em), IM_COL32(255, 255, 255, 255), text);
	}

	float IconSize() { return 16.0f * LabUi::Em(); }
	bool IconsShown() { return IsOnlineMatchAsPlayer() || IsSpectating(); }

	// The top of one side's card online: P1/P2, the player's name and mod version, and on the
	// right that side's PC and connection icons (in a match).
	void SideHeader(int side)
	{
		if (!Online())
			return;
		const float em = LabUi::Em();
		const std::vector<Member> members = Members();
		const Member* m = nullptr;
		for (const Member& candidate : members)
			if (candidate.role == side)
				m = &candidate;
		SideTag(side);
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::AlignTextToFramePadding();
		if (m)
		{
			ImGui::TextUnformatted(m->name.c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
			ModVersion(*m);
		}
		else
		{
			ImGui::TextDisabled("%s", side == 0 ? Messages.Player_1() : Messages.Player_2());
		}
		if (IconsShown())
		{
			LabUi::SameLineRight(IconSize() * 2.3f);
			DrawConnectionIconsInline(side, IconSize());
		}
		ImGui::Spacing();
	}

	// A card whose title row opens and closes it. The summary stays on the title row, so a
	// closed card still says something. Returns true when open: draw the body, then EndFold.
	bool BeginFold(Section section, const char* title, const std::string& summary, ImU32 summaryColour)
	{
		const float em = LabUi::Em();
		ImGui::PushID(section);
		LabUi::BeginCard("##fold");
		const ImVec2 start = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = ImGui::GetFrameHeight();
		if (ImGui::InvisibleButton("##fold_head", ImVec2(w, h)))
		{
			g_sectionOpen[section] = !g_sectionOpen[section];
			ImGui::MarkIniSettingsDirty();
		}
		const bool open = g_sectionOpen[section];
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float cy = start.y + h * 0.5f;
		const float c = 4.0f * em;
		const ImVec2 cc(start.x + 5.0f * em, cy);
		if (open)
			draw->AddTriangleFilled(ImVec2(cc.x - c, cc.y - c * 0.5f), ImVec2(cc.x + c, cc.y - c * 0.5f), ImVec2(cc.x, cc.y + c * 0.7f), LabUi::Faint());
		else
			draw->AddTriangleFilled(ImVec2(cc.x - c * 0.5f, cc.y - c), ImVec2(cc.x - c * 0.5f, cc.y + c), ImVec2(cc.x + c * 0.7f, cc.y), LabUi::Faint());
		const float textY = cy - ImGui::GetFontSize() * 0.5f;
		const ImVec2 titlePos(start.x + 16.0f * em, textY);
		draw->AddText(titlePos, ImGui::IsItemHovered() ? LabUi::Text() : LabUi::Text(0.92f), title);
		const float titleEnd = titlePos.x + ImGui::CalcTextSize(title).x + 14.0f * em;
		const float sumW = ImGui::CalcTextSize(summary.c_str()).x;
		const float sumX = (std::max)(titleEnd, start.x + w - sumW);
		LabUi::TextEllipsis(draw, ImVec2(sumX, textY), start.x + w, summary.c_str(), summaryColour);
		if (!open)
		{
			LabUi::EndCard();
			ImGui::PopID();
			return false;
		}
		ImGui::Spacing();
		return true;
	}

	void EndFold()
	{
		LabUi::EndCard();
		ImGui::PopID();
	}
}

void RoomWindow::RegisterLayoutSettings()
{
	// AddSettingsHandler asserts on a duplicate type, and init can run again after a device loss.
	if (ImGui::FindSettingsHandler("BBCFIMOnlineWindow"))
		return;

	ImGuiSettingsHandler handler;
	handler.TypeName = "BBCFIMOnlineWindow";
	handler.TypeHash = ImHashStr("BBCFIMOnlineWindow");
	handler.ReadOpenFn = Layout_ReadOpen;
	handler.ReadLineFn = Layout_ReadLine;
	handler.WriteAllFn = Layout_WriteAll;
	ImGui::AddSettingsHandler(&handler);
}

void RoomWindow::BeforeDraw()
{
	ImGui::SetNextWindowPos(ImVec2(200, 200), ImGuiCond_FirstUseEver);
	// Resizable, so its size is the user's and is saved with its position.
	ImGui::SetNextWindowSize(ImVec2(560, 620), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(360, 160), ImVec2(1600, 1400));
}

void RoomWindow::Draw()
{
	// Everything scrolls above Now playing, which is pinned to the bottom like the F1 menu's
	// (Kam 2026-12-17), without the pin button: here it is always there. Its height is
	// measured from the previous frame, like the F1 menu's footer.
	ImGui::BeginChild("##ig_content", ImVec2(0.0f, -m_lastFooterHeight), ImGuiChildFlags_None,
		m_contentScrollbar ? ImGuiWindowFlags_AlwaysVerticalScrollbar : ImGuiWindowFlags_None);
	DrawContent();

	// The vertical scrollbar is decided with some slack instead of every frame. Text in here
	// wraps to the window's width, so a scrollbar appearing makes the content taller and one
	// going away makes it shorter: with ImGui deciding per frame, content near the window's
	// height flipped between the two forever and the whole window jittered. Now the scrollbar
	// stays once needed, and goes only when the content would fit with room to spare.
	ImGuiWindow* window = ImGui::GetCurrentWindow();
	const float slack = 24.0f * LabUi::Em();
	const float room = window->InnerRect.GetHeight();
	const float content = window->ContentSize.y + window->WindowPadding.y * 2.0f;
	if (!m_contentScrollbar && window->ScrollMax.y > 0.0f)
		m_contentScrollbar = true;
	else if (m_contentScrollbar && content + slack < room)
		m_contentScrollbar = false;
	ImGui::EndChild();

	DrawNowPlayingFooter();
}

void RoomWindow::DrawNowPlayingFooter()
{
	const float top = ImGui::GetCursorPosY();
	LabUi::Scope look;
	LabUi::BeginCard("##ig_now_card");
	JukeboxUi::NowPlaying("ig_now", true);
	LabUi::EndCard();
	m_lastFooterHeight = ImGui::GetCursorPosY() - top;
}

void RoomWindow::DrawContent()
{
	const bool online = Online();
	m_windowTitle = online
		? FormatText(L("In-game - %s").c_str(), RoomTypeName().c_str()) + "###Room"
		: L("In-game") + "###Room";

	LabUi::Scope look;
	const bool matchFlow = isOnCharacterSelectionScreen() || isOnVersusScreen() || isInMatch();
	if (!matchFlow && !online)
	{
		LabUi::Hint(L("From character select on, this window has both players and their palettes, the stage, the music and the game mode; online also the room and the connection.").c_str());
		DrawPreviewSwitch();
		return;
	}

	DrawSides();
	DrawStageAndMusic();
	if (online)
		DrawRoom();
	// Offline too: the on-screen connection icons are arranged from here.
	DrawConnection();
	DrawGameMode();
	DrawPreviewSwitch();
}

void RoomWindow::DrawPreviewSwitch()
{
#ifndef _DEBUG
	return;   // Debug builds only
#else
	if (!Settings::settingsIni.enableInDevelopmentFeatures)
		return;
	// "room.preview <0-3>" (TestLink copies): the same switch, for tests that drive the window.
	static bool s_command = false;
	if (!s_command && TestLink::TestCopy())
	{
		s_command = true;
		TestLink::RegisterCommand("room.preview", [](const std::string& a) { g_preview = (std::max)(0, (std::min)(Preview_Count - 1, atoi(a.c_str()))); });
	}
	static const char* const kLabels[Preview_Count] = { "Off", "You decide", "They decide", "Spectating" };
	LabUi::BeginCard("##ig_preview");
	LabUi::CardTitle("Dev preview");
	LabUi::ItemTip("In-development features only: fakes the room, the players and who decides, and in a match turns on the stats window's fake players for the icons and the verdict, so every state of this window can be checked without a second player.");
	int choice = g_preview;
	if (LabUi::Segment("##ig_preview_seg", kLabels, Preview_Count, &choice))
		g_preview = choice;
	LabUi::EndCard();

	// The stats window's fake players (icons and verdict) only exist in a match and never online;
	// they cycle through ten connection scenarios, six seconds each. Kept in step with the
	// preview, and only switched off here if the preview switched them on.
	static bool s_started = false;
	const bool want = g_preview != Preview_Off && isInMatch();
	if (want && !IsSpectatorTestMode())
	{
		SetSpectatorTestMode(true);
		s_started = IsSpectatorTestMode();
	}
	else if (!want && s_started)
	{
		SetSpectatorTestMode(false);
		s_started = false;
	}
#endif
}

void RoomWindow::DrawSides()
{
	const bool online = Online();
	if (isInMatch())
	{
		// The Look & Sound palette view, each side's card topped with who it is.
		PaletteEditorWindow* editor = WindowManager::GetInstance().GetWindowContainer()->
			GetWindow<PaletteEditorWindow>(WindowType_PaletteEditor);
		if (!editor)
			return;
		LabUi::BeginCard("##ig_sides");
		editor->SetMenuLook(true);
		editor->SetSideHeader(SideHeader);
		if (Previewing())
			editor->SetPreviewOnlineSide(g_preview == Preview_Spectating ? 2 : g_preview == Preview_YouDecide ? 0 : 1);
		editor->ShowAllPaletteSelections("InGame");
		editor->SetPreviewOnlineSide(-1);
		editor->SetSideHeader(nullptr);
		editor->SetMenuLook(false);
		LabUi::EndCard();
		return;
	}
	if (!online)
		return;
	// Before the match (no palettes yet): the two players, side by side.
	const float em = LabUi::Em();
	const float gap = 6.0f * em;
	const float half = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
	LabUi::BeginCard("##ig_p1", half);
	SideHeader(0);
	LabUi::EndCard();
	ImGui::SameLine(0.0f, gap);
	LabUi::BeginCard("##ig_p2", half);
	SideHeader(1);
	LabUi::EndCard();
}

void RoomWindow::DrawStageAndMusic()
{
	const float em = LabUi::Em();
	LabUi::BeginCard("##ig_stage_music");
	LabUi::CardTitle(isInMatch() ? L("Stage").c_str() : L("Stage and music").c_str());

	// Online the game takes the stage and song from one side only (the other side's cursor is
	// overwritten with that side's picks). Only that side gets the pickers; the other player and
	// spectators see the picks. In the match itself everyone can change the music they hear.
	const bool picking = isOnCharacterSelectionScreen() || isOnVersusScreen();
	// A local match played while a ranked entry waits keeps the room up: still this PC's pick.
	const bool online = Online() && (Previewing() || RebellionIII::OnlineNow());
	const bool spectator = online && Spectator();
	const bool mine = !online || (!spectator && ThisSideDecides());
	if (online && picking && !spectator)
	{
		const std::string badge = mine ? L("you decide") : L("the other player decides");
		LabUi::SameLineRight(ImGui::CalcTextSize(badge.c_str()).x);
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(mine ? LabUi::Gold() : LabUi::Faint()), "%s", badge.c_str());
		LabUi::ItemTip(mine
			? L("Online the game takes the stage and song from one side only, and this match it is yours.").c_str()
			: L("Online the game takes the stage and song from one side only, and this match it is the other player's. You can change the music you hear once the match starts.").c_str());
	}
	const std::string pickedBy = spectator ? L("Picked by the players.") : L("Picked by the other player.");

	const bool stageReady = isStageSelectorEnabledInCurrentState()
		&& g_gameVals.stageSelect_X != nullptr && g_gameVals.stageSelect_Y != nullptr;
	if (isInMatch())
		StageShownWidget(true, L("this match's stage").c_str());
	else if (stageReady && mine)
		StageSelectWidget();
	else if (stageReady)
		StageShownWidget(false, pickedBy.c_str());
	else
		StageBrowseWidget();   // the default stage; the stages to look through (picked at character select)

	// The music part is character select's song (Kam 2026-12-17: the merged Now playing control
	// went back to only showing what is heard, pinned at the bottom of this window). In the match
	// itself that footer is the music, so this card is only the stage then.
	if (!isInMatch())
	{
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
		const ImVec2 a = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), LabUi::Line());
		ImGui::Dummy(ImVec2(1.0f, 4.0f * em));

		if (MusicPickReady() && mine)
			MusicSelectWidget();
		else if (MusicCatalog::MenuReady() && picking)
			MusicShownWidget(isOnCharacterSelectionScreen() ? pickedBy.c_str() : L("this match's song").c_str());
		else
			LabUi::Hint(L("The song can be picked at character select.").c_str());
	}
	LabUi::EndCard();
}

void RoomWindow::DrawRoom()
{
	const std::vector<Member> members = Members();
	int watching = 0;
	for (const Member& m : members)
		watching += m.role == 2 ? 1 : 0;
	std::string summary = FormatText(L("%s - %d in the room").c_str(), RoomTypeName().c_str(), (int)members.size());
	if (watching > 0)
		summary += FormatText(L(", %d watching").c_str(), watching);
	if (!BeginFold(Section_Room, L("Room").c_str(), summary, LabUi::Faint()))
		return;

	const ImGuiTableFlags flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerH;
	if (ImGui::BeginTable("##ig_players", 4, flags))
	{
		ImGui::TableSetupColumn(L("Player").c_str(), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn(L("Role").c_str(), ImGuiTableColumnFlags_WidthFixed);
		ImGui::TableSetupColumn(L("Mod").c_str(), ImGuiTableColumnFlags_WidthFixed);
		ImGui::TableSetupColumn("##icons", ImGuiTableColumnFlags_WidthFixed, IconSize() * 2.3f);
		ImGui::TableHeadersRow();

		int row = 0;
		for (const Member& m : members)
		{
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0);
			ImGui::PushID(row++);
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(m.name.c_str());
			if (m.steamId)
			{
				LabUi::ItemTip(L("Click: Steam profile. Right-click: more (replays, Ghost Bot, palettes).").c_str());
				if (ImGui::IsItemClicked() && g_interfaces.pSteamFriendsWrapper)
					g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("steamid", CSteamID(m.steamId));
				SteamUserMenu::Attach(m.steamId, m.name);
			}

			ImGui::TableSetColumnIndex(1);
			ImGui::AlignTextToFramePadding();
			switch (m.role)
			{
			case 0: ImGui::TextUnformatted(Messages.Player_1()); break;
			case 1: ImGui::TextUnformatted(Messages.Player_2()); break;
			case 2: ImGui::TextUnformatted(Messages.Spectator()); break;
			case 3: ImGui::TextUnformatted(L("Playing").c_str()); break;
			case -2: ImGui::TextDisabled("%s", L("Another match").c_str()); break;
			default: ImGui::TextDisabled("%s", L("In room").c_str()); break;
			}

			ImGui::TableSetColumnIndex(2);
			ImGui::AlignTextToFramePadding();
			ModVersion(m);

			ImGui::TableSetColumnIndex(3);
			if ((m.role == 0 || m.role == 1) && IconsShown())
				DrawConnectionIconsInline(m.role, IconSize());
			ImGui::PopID();
		}
		ImGui::EndTable();
	}
	EndFold();
}

void RoomWindow::DrawConnection()
{
	std::string headline, advice;
	ImVec4 colour(1, 1, 1, 1);
	const bool answer = PerfStatsWindow::GetLagVerdict(&headline, &advice, &colour);
	if (!BeginFold(Section_Connection, L("Connection").c_str(),
			answer ? headline : (Settings::settingsIni.connectionIcons ? L("on-screen icons on") : L("on-screen icons off")), answer ? ImGui::ColorConvertFloat4ToU32(colour) : LabUi::Faint()))
		return;

	if (answer)
	{
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(colour, "%s", headline.c_str());
		if (!advice.empty() && advice != " ")
			LabUi::Hint(advice.c_str());
		ImGui::PopTextWrapPos();
	}
	else
	{
		LabUi::Hint(L("During an online match: whether each PC keeps up, how good each connection is, and whose side any lag is on. Hover a player's icons for theirs.").c_str());
	}

	PerfStatsWindow* const stats = WindowManager::GetInstance().GetWindowContainer()->
		GetWindow<PerfStatsWindow>(WindowType_PerfStats);
	if (stats)
	{
		ImGui::Spacing();
		const bool open = stats->IsOpen();
		if (LabUi::IconTextButton("##ig_stats", LabUi::Icon_Chart, open ? L("Close full stats").c_str() : L("Full stats").c_str()))
		{
			if (open)
				stats->Close();
			else
				stats->OpenFocused();
		}
		LabUi::ItemTip(L("The PC & connection stats window: how fast each PC runs the game, the connection between the players, and who is causing any lag. Also Ctrl+F2.").c_str());
		ImGui::SameLine();
		LabUi::KeyTag("Ctrl+F2");
	}

	// The on-screen icons' own settings (shown, locked, moved), the same controls the stats
	// window has.
	ImGui::Dummy(ImVec2(1.0f, 2.0f * LabUi::Em()));
	const ImVec2 a = ImGui::GetCursorScreenPos();
	ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), LabUi::Line());
	ImGui::Dummy(ImVec2(1.0f, 4.0f * LabUi::Em()));
	DrawConnectionIconsControls();
	EndFold();
}

void RoomWindow::DrawGameMode()
{
	if (!BeginFold(Section_Mode, L("Game mode").c_str(), ActiveGameModeName(), LabUi::Faint()))
		return;
	GameModeChipsWidget();
	EndFold();
}
