#include "WindowContainer.h"

#include "Overlay/Window/DebugWindow.h"
#include "Overlay/Window/HitboxOverlay.h"
#include "Overlay/Window/LogWindow.h"
#include "Overlay/Window/MainWindow.h"
#include "Overlay/Window/PaletteEditorWindow.h"
#include "Overlay/Window/RoomWindow.h"
#include "Overlay/Window/PerfStatsWindow.h"
#include "Overlay/Window/ReplayAiWindow.h"
#include "Overlay/Window/ReplayBrowserWindow.h"
#include "Overlay/Window/UpdateNotifierWindow.h"
#include "Overlay/Window/ScrWindow.h"
#include "Overlay/Window/InputBufferWindow.h"
#include "Overlay/Window/ComboDataWindow.h"
#include "Overlay/Window/ReplayDBPopupWindow.h"
#include "Overlay/Window/MusicSharePopupWindow.h" 
#include "Overlay/Window/SetupWizardWindow.h"
#include "Overlay/Window/PaletteSharePopupWindow.h"
#include "Overlay/Window/LargeAddressPopupWindow.h"
#include "Overlay/Window/FrameHistory/FrameHistoryWindow.h"
#include "Overlay/Window/FrameAdvantage/FrameAdvantageWindow.h"
#include "Overlay/Window/ReplayExtrasWindow.h"
#include "Overlay/Window/JukeboxWindow.h"
#include "Overlay/Window/JukeboxToastWindow.h"
#include "Overlay/Window/ListeningPartyWindow.h"
#include "Overlay/Window/BgmReplacementWindow.h"
#include "Overlay/Window/WinePopupWindow.h"
#include "Overlay/Window/BugReportWindow.h"
#include "Overlay/Window/UnlimitedPlaybackWindow.h"
#include "Overlay/Window/NetworkSquareColorWindow.h"
#include "Overlay/Window/Ranked/RankedListFilterWindow.h"
#include "Overlay/Window/Ranked/RankedLeaderboardWindow.h"
#include "Overlay/Window/Ranked/RankHistoryWindow.h"
#include "Overlay/Window/ReleaseCheckerWindow.h"
#include "Overlay/Window/TasWindow.h"
#include "Overlay/Window/TasInputListWindow.h"
#ifdef BBCF_DEV_TOOLS
#include "Overlay/Window/HatEditor/HatEditorWindow.h"
#endif
#include "Game/ReplayTakeover/ReplayTakeoverFeatureFlags.h"
#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
#include "Overlay/Window/UnlimitedReplayTakeoverWindow.h"
#endif

#include "Core/info.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/Localization.h"

WindowContainer::WindowContainer()
{
	// No AlwaysAutoResize: the menu is a fixed two-pane layout that scrolls, not a stack of
	// headers whose height depends on which ones happen to be open.
	AddWindow(WindowType_Main,
		new MainWindow(MOD_WINDOW_TITLE, false, *this));

	AddWindow(WindowType_Log,
		new LogWindow("Log", true, *(ImGuiLogger*)g_imGuiLogger,
			ImGuiWindowFlags_NoCollapse));

	AddWindow(WindowType_Debug,
		new DebugWindow("DEBUG", true));

	AddWindow(WindowType_UpdateNotifier,
		new UpdateNotifierWindow("Update available", true,
			ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_PaletteEditor,
                new PaletteEditorWindow("Palette Editor", true));

	AddWindow(WindowType_HitboxOverlay,
		new HitboxOverlay("##HitboxOverlay", false, ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_Room,
                new RoomWindow("In-game###Room", true, ImGuiWindowFlags_NoCollapse));

	AddWindow(WindowType_Scr,
		new ScrWindow("States", true, *this));

	AddWindow(WindowType_InputBufferP1,
		new InputBufferWindow("Input Buffer P1", true, 1));

	AddWindow(WindowType_InputBufferP2,
		new InputBufferWindow("Input Buffer P2", true, 2));

	AddWindow(WindowType_ComboData,
		new ComboDataWindow(L("Combo data") + "###ComboData", true, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize));

	AddWindow(WindowType_MusicSharePopup,
		new MusicSharePopupWindow("Music Share Popup", true, *this, ImGuiWindowFlags_NoTitleBar));

	AddWindow(WindowType_SetupWizard,
		new SetupWizardWindow("Setup Wizard", true, *this, ImGuiWindowFlags_NoTitleBar));

	AddWindow(WindowType_ReplayDBPopup,
		new ReplayDBPopupWindow("Replay DB Popup", true, *this, ImGuiWindowFlags_NoTitleBar));

        AddWindow(WindowType_FrameHistory,
                new FrameHistoryWindow("Frame History", true));

        AddWindow(WindowType_FrameAdvantage,
                new FrameAdvantageWindow("Frame Advantage", true, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize));
	
        // A real title bar now: it has a name worth showing and a close button the user is
        // allowed to press (which asks first, see ReplayExtrasWindow::DrawCloseConfirm).
        AddWindow(WindowType_ReplayExtras,
                new ReplayExtrasWindow((L("Replay Extras") + "###ReplayExtras").c_str(), true, *this,
                        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));

        AddWindow(WindowType_WinePopup,
                new WinePopupWindow("Wine Popup", true, *this, ImGuiWindowFlags_NoTitleBar));

        AddWindow(WindowType_BugReport,
                new BugReportWindow("Bug Report", true, *this, ImGuiWindowFlags_NoTitleBar));

        AddWindow(WindowType_PaletteSharePopup,
                new PaletteSharePopupWindow("Palette Share Popup", true, *this, ImGuiWindowFlags_NoTitleBar));
        AddWindow(WindowType_LargeAddressPopup,
                new LargeAddressPopupWindow("4 GB Mode Popup", true, *this, ImGuiWindowFlags_NoTitleBar));

        AddWindow(WindowType_Jukebox,
        	new JukeboxWindow(L("Jukebox") + "###JukeboxV2", true,
        		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_ListeningParty,
        	new ListeningPartyWindow(L("Listening party") + "###ListeningParty", true, ImGuiWindowFlags_NoCollapse));
        AddWindow(WindowType_JukeboxToast,
        	new JukeboxToastWindow("##JukeboxToast", false));

        AddWindow(WindowType_BgmReplacement,
        	new BgmReplacementWindow(L("Music Replacement"), true,
        		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_UnlimitedPlayback,
                new UnlimitedPlaybackWindow(L("Playback Library").c_str(), true, *this));

        AddWindow(WindowType_NetworkSquareColor,
                new NetworkSquareColorWindow((L("Network Square Color") + "###NetworkSquareColor").c_str(), true,
                        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse));

#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
        {
                AddWindow(WindowType_UnlimitedReplayTakeover,
                        new UnlimitedReplayTakeoverWindow("Unlimited Replay Takeover (BETA)", true, *this));
        }
#endif

        AddWindow(WindowType_Tas,
                new TasWindow((L("TAS combo editor") + "###Tas").c_str(), true, *this,
                        ImGuiWindowFlags_AlwaysVerticalScrollbar));

        AddWindow(WindowType_TasInputList,
                new TasInputListWindow((L("TAS input list") + "###TasInputList").c_str(), true, *this));

        AddWindow(WindowType_ReleaseChecker,
                new ReleaseCheckerWindow("Releases##checker", true, ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_RankedListFilter,
                new RankedListFilterWindow(RoomListKind::Ranked, (L("Ranked List Config") + "###RankedListFilter").c_str(), true,
                        ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_PlayerRoomListFilter,
                new RankedListFilterWindow(RoomListKind::PlayerRooms, (L("Player Room List Config") + "###PlayerRoomListFilter").c_str(), true,
                        ImGuiWindowFlags_NoCollapse));

        AddWindow(WindowType_RankedLeaderboard,
                new RankedLeaderboardWindow((L("Ranked Leaderboard") + "###RankedLeaderboard").c_str(), true,
                        ImGuiWindowFlags_NoCollapse));

        // Fits its content (fixed width, see PerfStatsWindow::BeforeDraw); position saved in menus.ini.
        AddWindow(WindowType_PerfStats,
                new PerfStatsWindow((L("PC & connection stats") + "###PerfStats").c_str(), true,
                        ImGuiWindowFlags_AlwaysAutoResize));

        AddWindow(WindowType_ReplayAi,
                new ReplayAiWindow((L("Ghost Bots") + "###ReplayAi").c_str(), true,
                        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar));

        // Covers the screen as a modal (ReplayBrowserWindow::Update).
        AddWindow(WindowType_ReplayBrowser,
                new ReplayBrowserWindow((L("Replays") + "###ReplayBrowser").c_str(), true,
                        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings));

        AddWindow(WindowType_RankHistory,
                new RankHistoryWindow((L("Rank History") + "###RankHistory").c_str(), true,
                        ImGuiWindowFlags_NoCollapse));

#ifdef BBCF_DEV_TOOLS
        // The Santa hat trial (opened from the DEBUG window).
        AddWindow(WindowType_HatEditor,
                new HatEditorWindow("Santa hat editor (dev)###HatEditor", true,
                        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse));
#endif
}

