#include "MainMenuPages.h"

#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/OnlineInputDelay.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"
#include "Overlay/Window/PerfStatsWindow.h"
#include "Overlay/Window/ScrWindow.h"
#include "Overlay/Window/Ranked/RankedMainMenuSection.h"
#include "Overlay/WindowManager.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/LobbyAvatarMaker.h"

#include "imgui.h"

namespace MainMenu
{
	namespace
	{
		float ValueColumn() { return ImGui::GetStyle().WindowPadding.x + 144.0f * LabUi::Em(); }

		// The one netcode number the game exposes, and the one place it is safe to expose it.
		//
		// It only goes down to 2 because below-stock delay is not a setting that affects the
		// person changing it - it shifts rollback onto the opponent and onto spectators. The
		// reasoning, and the byte this writes, are in src/Game/OnlineInputDelay.h; do not widen
		// the range here without reading it.
		void DrawOnlineInputDelay()
		{
			const float em = LabUi::Em();
			Anchor(Online_InputDelay);
			const bool available = OnlineInputDelay::IsAvailable();
			const bool belowStock = OnlineInputDelay::BelowStockAllowed();
			const int minimum = belowStock ? 0 : OnlineInputDelay::kStockDelay;
			const std::string tip = L("How many frames your inputs are held back in an online match. The game always uses 2. More delay means less rollback for both players and more lag for you - the trade worth making on a bad connection. It takes effect on your next online match, not this one.")
				+ (belowStock ? std::string() : "\n\n" + L("2 is the lowest this goes. Lower values are a testing knob and need in-development features turned on."));

			const ImVec2 rowStart = ImGui::GetCursorScreenPos();
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(L("Input delay").c_str());
			ImGui::SameLine(ValueColumn());
			if (!available)
			{
				ImGui::TextDisabled("%s", L("not found in this build - see DEBUG.txt").c_str());
				LabUi::RowTip("##delay_row", rowStart, ImGui::GetFrameHeight(),
					L("This build cannot find the place in the game where the delay is set, so this does nothing. Check DEBUG.txt.").c_str());
				return;
			}

			int delay = Settings::settingsIni.onlineInputDelay;
			if (delay < minimum) { delay = minimum; }
			if (delay > OnlineInputDelay::kMaxDelay) { delay = OnlineInputDelay::kMaxDelay; }
			if (LabUi::Stepper("##online_delay", &delay, minimum, OnlineInputDelay::kMaxDelay, "%df"))
			{
				Settings::settingsIni.onlineInputDelay = delay;
				Settings::changeSetting("OnlineInputDelay", std::to_string(delay));
			}
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::AlignTextToFramePadding();
			// What it costs, in the direction they are actually moving it.
			if (delay > OnlineInputDelay::kStockDelay)
				ImGui::TextDisabled("%s", FormatText(L("%d more lag for you, less rollback for both").c_str(), delay - OnlineInputDelay::kStockDelay).c_str());
			else if (delay == OnlineInputDelay::kStockDelay)
				ImGui::TextDisabled("%s", L("the game's own").c_str());
			else
				ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s", L("below the game's own: testing only").c_str());
			LabUi::RowTip("##delay_row", rowStart, ImGui::GetFrameHeight(), tip.c_str());
			if (delay < OnlineInputDelay::kStockDelay)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
				ImGui::TextWrapped("%s", L("Below the game's own delay. This does not make you faster - it makes your inputs reach your opponent later, so they and anyone spectating get the extra rollback. For testing only.").c_str());
				ImGui::PopStyleColor();
			}
		}

		void DrawWindowTiles(const PageContext& ctx)
		{
			const float em = LabUi::Em();
			const float gap = 6.0f * em;
			const float w = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
			const float h = 64.0f * em;
			auto key = [](HotkeyManager::Action a) { return HotkeyManager::DisplayString(HotkeyManager::GetBinding(a)); };
			IWindow* room = ctx.container->GetWindow(WindowType_Room);
			PerfStatsWindow* stats = ctx.container->GetWindow<PerfStatsWindow>(WindowType_PerfStats);
			IWindow* board = ctx.container->GetWindow(WindowType_RankedLeaderboard);
			IWindow* history = ctx.container->GetWindow(WindowType_RankHistory);

			Anchor(Online_Window);
			if (LabUi::Tile("##online_window", LabUi::Icon_People, L("In-game window").c_str(),
					L("players, palettes, music").c_str(),
					L("One window for everything during a match: both players with their palettes and connection icons, the stage, the music (change it mid-match, only you hear it), who is in the room, whose side any lag is on, and the game mode.").c_str(),
					room && room->IsOpen(), w, h, key(HotkeyManager::Hotkey_ToggleOnlineWindow).c_str()) && room)
				room->ToggleOpen();
			ImGui::SameLine(0.0f, gap);
			Anchor(Online_Performance);
			if (LabUi::Tile("##perf_stats", LabUi::Icon_Monitor, L("PC & connection").c_str(),
					L("who is lagging").c_str(),
					L("How fast each PC runs the game, the ping, and who is causing any lag - for players and spectators. The other side's numbers need them to run this mod too.").c_str(),
					stats && stats->IsOpen(), w, h, key(HotkeyManager::Hotkey_ToggleOnlinePerformance).c_str()) && stats)
				stats->ToggleFromHotkey();   // a toggle, like the in-game window's tile
			ImGui::SameLine(0.0f, gap);
			Anchor(Online_Ranked);
			if (LabUi::Tile("##ranked_ladder", LabUi::Icon_Chart, L("Ranked ladder").c_str(), L("LP and population").c_str(),
					L("Opens the ranked ladder window, including known LP thresholds and population estimates.").c_str(),
					IsRankedLadderWindowOpen(), w, h))
			{
				if (IsRankedLadderWindowOpen()) CloseRankedLadderWindow();   // every tile here is a toggle
				else OpenRankedFromMainMenu(RankedUi::RankedMainMenuAction_OpenLadder);
			}

			if (LabUi::Tile("##ranked_board", LabUi::Icon_Cup, L("Leaderboard").c_str(), L("per character too").c_str(),
					L("Opens a detailed, paged leaderboard browser (all players or per character) with exact scores, rank + LP, last-used character, Steam level, online status, and a profile shortcut.").c_str(),
					board && board->IsOpen(), w, h) && board)
				board->ToggleOpen();
			ImGui::SameLine(0.0f, gap);
			if (LabUi::Tile("##rank_history", LabUi::Icon_Calendar, L("Rank history").c_str(), L("your ranked matches").c_str(),
					L("Every ranked match you have played with the mod, day by day: who you played, whether you won, how much LP it was worth, and when you ranked up or down.").c_str(),
					history && history->IsOpen(), w, h) && history)
				history->ToggleOpen();
			ImGui::SameLine(0.0f, gap);
			if (LabUi::Tile("##ranked_rules", LabUi::Icon_Question, L("Ranked rules").c_str(), L("rules per rank").c_str(),
					L("Choose any rank and open an explanation of its LP, promotion, and demotion rules.").c_str(), IsRankedRulesPickerOpen(), w, h))
				OpenRankedFromMainMenu(RankedUi::RankedMainMenuAction_OpenRulesSelector);
		}

		void DrawConnectionCard()
		{
			const float nameW = 100.0f * LabUi::Em();
			LabUi::BeginCard("##connection");
			LabUi::CardTitle(L("Connection").c_str());
			DrawOnlineInputDelay();

			Anchor(Online_ConnectionMs);
			static bool connectionMs = Settings::settingsIni.connectionBadgeShowsMs;
			if (LabUi::OptionSwitch("##ping_ms", &connectionMs, L("Ping in ms").c_str(), L("like 45ms, instead of the 0-4 bars").c_str(),
					L("Replaces the game's 0-4 connection badges (ranked list, player rooms, lobby, match found) with the measured ping, like 45ms, in the same colours. Only changes what you see; matchmaking and room requirements still use the 0-4 ratings.").c_str(), nameW))
			{
				Settings::settingsIni.connectionBadgeShowsMs = connectionMs;
				Settings::changeSetting("ConnectionBadgeShowsMs", connectionMs ? "1" : "0");
			}

			// A netplay crash workaround. One switch, so it stays one switch.
			Anchor(Online_ForeignPalettes);
			static bool loadForeignPalettes = g_modVals.enableForeignPalettes;
			if (LabUi::OptionSwitch("##foreign_palettes", &loadForeignPalettes, L("Their palettes").c_str(), L("load other players' custom colours").c_str(),
					L("Turn this off if your game crashes when you search for a ranked match from training mode. It only stops other players' custom colours from loading; yours are unaffected. This is a stopgap, not the real fix.").c_str(), nameW))
			{
				g_modVals.enableForeignPalettes = loadForeignPalettes;
			}
			LabUi::EndCard();
		}

		void DrawRoomsCard()
		{
			Anchor(Online_PlayerRooms);
			LabUi::BeginCard("##player_rooms");
			LabUi::CardTitle(L("Player rooms").c_str());
			bool show = Settings::settingsIni.showPlayerRoomListFilterWindow;
			if (LabUi::OptionSwitch("##room_list_tools", &show, L("List tools").c_str(), L("sort and filter the room list").c_str(),
					L("Automatically opens a window while the player room list is on screen, with sorting (connection, player count, room size, name) and filters for that list. It keeps its own settings, separate from the ranked list's. Closing that window is the same as unchecking this.").c_str(),
					100.0f * LabUi::Em()))
			{
				Settings::settingsIni.showPlayerRoomListFilterWindow = show;
				Settings::changeSetting("ShowPlayerRoomListFilterWindow", show ? "1" : "0");
			}
			Anchor(Online_RoomSettings);
			bool remember = Settings::settingsIni.rememberRoomSettings;
			if (LabUi::OptionSwitch("##remember_room_settings", &remember, L("Remember room settings").c_str(), L("new rooms start like your last one").c_str(),
					L("Create room starts with the options of the last room you created (rematches, slots, private slots, rounds, timer and the rest) instead of the game's defaults, even after a restart. It only fills in the menu; you still confirm it, so other players see nothing you could not have picked yourself.").c_str(),
					100.0f * LabUi::Em()))
			{
				Settings::settingsIni.rememberRoomSettings = remember;
				Settings::changeSetting("RememberRoomSettings", remember ? "1" : "0");
			}
			if (ScrWindow* scr = WindowManager::GetInstance().GetWindowContainer()->GetWindow<ScrWindow>(WindowType_Scr))
				scr->DrawRoomSettingsBody();
			LabUi::EndCard();
		}

		// The live avatar and the character-maker picker: Overlay/Widget/LobbyAvatarMaker.h.
		void DrawAvatarCard()
		{
			Anchor(Online_Avatar);
			LobbyAvatarMaker::DrawCard();
		}
	}

	void DrawOnlinePage(const PageContext& ctx)
	{
		LabUi::Scope look;
		DrawWindowTiles(ctx);
		DrawConnectionCard();

		LabUi::BeginCard("##ranked");
		LabUi::CardTitle(L("Ranked").c_str());
		RankedUi::DrawMainMenuToggles();
		LabUi::EndCard();

		DrawRoomsCard();
		DrawAvatarCard();
	}
}
