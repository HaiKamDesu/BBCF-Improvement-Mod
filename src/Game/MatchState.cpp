#include "MatchState.h"
#include "Palette/PaletteSlots.h"
#include "Network/ResultUpload.h"
#include "Game/ReplayAi/BotBuilder.h"

#include "Audio/MusicManager.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Game/DesyncDiagnostics.h"
#include "Game/gamestates.h"
#include "Game/NetworkStallDiagnostics.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/ReplayFiles/ReplayFileManager.h"
#include "Network/RankedListConnectionFilter.h"
#include "Overlay/Window/PaletteEditorWindow.h"
#include "Overlay/Window/Ranked/RankHistory.h"
#include "Overlay/Window/Ranked/RankedListFilterWindow.h"
#include "Overlay/Window/ReplayExtrasWindow.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"

namespace
{
	// Every g_interfaces manager is built on the mod's own init thread, which runs
	// concurrently with the game's startup. The ones below the Steam wrappers in
	// InitManagers are built only once SteamAPI_Init has run and those wrappers
	// exist, so on a cold boot - Steam still starting while the game is already
	// walking scene transitions - any of them can legitimately still be null when a
	// transition hook fires.
	//
	// Measured on 2026-09-06: the game reached the menu screen 17 seconds in with no
	// SteamAPI_Init on record at all. InitManagers ran twice and created nothing
	// below pNetworkManager, because every guard in its cascade needs the wrappers.
	// OnMatchEnd then dereferenced a null pOnlinePaletteManager and took an access
	// violation reading 0x10, inside the deque assignment in
	// ClearSavedPalettePacketQueues. The relaunch had Steam up and was fine, which is
	// what makes this look like "crashes once on the first launch of the day".
	//
	// Deliberately NOT fixed by initializing anything earlier, or by making a
	// transition wait for init. The mod's earliest init is load-bearing: saved BGM
	// replacements must reach the filename table before the game's boot audio init or
	// Character Select's track can never be replaced at all (see the comment in
	// dllmain.cpp and commit f98a2a4). And blocking a game thread on a Steam
	// handshake would trade a crash for a hang. So the transitions skip only the
	// parts whose manager does not exist yet - exactly what MatchState::OnUpdate
	// already does on the per-frame path - and everything else still runs.
	bool g_loggedMissingPaletteManager = false;
	bool g_loggedMissingGameModeManager = false;
	bool g_loggedMissingRoomManager = false;
	bool g_loggedMissingOnlinePaletteManager = false;
	bool g_loggedMissingOnlineGameModeManager = false;
	bool g_loggedMissingReplayUploadManager = false;

	// One line per manager per process. A silent skip would hide a real ordering
	// regression; a line per transition would repeat for the life of the session.
	bool ManagerReady(const void* manager, const char* name, bool& alreadyLogged)
	{
		if (manager != nullptr)
		{
			return true;
		}

		if (!alreadyLogged)
		{
			alreadyLogged = true;
			LOG(1, "[MatchState] %s does not exist yet; skipping its part of this transition. "
			       "InitManagers builds it only once its dependencies are up.\n", name);
		}

		return false;
	}
}

void MatchState::OnMatchInit()
{
	LOG(2, "MatchState::OnMatchInit\n");

	// Palettes run before the overlay check below. They do not need the overlay, and returning
	// early used to skip palettes.ini and the online send for the whole session whenever the
	// overlay failed to come up (no-GUI boots), which looked like "my palette doesn't load" to
	// both players. See docs/Decompilation/Palettes.md.
	const bool paletteManagerReady = ManagerReady(
		g_interfaces.pPaletteManager, "pPaletteManager", g_loggedMissingPaletteManager);

	// No room manager means there is no online session to reconcile against, which
	// is the same answer IsRoomFunctional would give offline.
	const bool roomFunctional =
		ManagerReady(g_interfaces.pRoomManager, "pRoomManager", g_loggedMissingRoomManager) &&
		g_interfaces.pRoomManager->IsRoomFunctional();

	if (paletteManagerReady)
	{
		// palettes.ini is ours: offline it applies to both sides, online only to our own side
		// (the opponent sends theirs) and to nobody when spectating.
		bool applyIniP1 = true;
		bool applyIniP2 = true;
		if (roomFunctional)
		{
			const bool spectator = g_interfaces.pRoomManager->IsThisPlayerSpectator();
			const uint16_t thisPlayerMatchPlayerIndex = g_interfaces.pRoomManager->GetThisPlayerMatchPlayerIndex();
			applyIniP1 = !spectator && thisPlayerMatchPlayerIndex == 0;
			applyIniP2 = !spectator && thisPlayerMatchPlayerIndex == 1;
			DesyncDiagnostics::NoteMatchInitRole(spectator, spectator ? -1 : (int)thisPlayerMatchPlayerIndex);
		}

		// Online, an extra colour slot reaches the battle clamped to colour 1; only then may
		// palettes.ini use the colour the player picked before that clamp.
		PaletteSlots::BeginMatch(roomFunctional);
		g_interfaces.pPaletteManager->LoadPaletteSettingsFile();
		g_interfaces.pPaletteManager->OnMatchInit(g_interfaces.player1, g_interfaces.player2, applyIniP1, applyIniP2);
	}

	// Send our custom palette and show the ones already received. Still checked separately from
	// the room: this one additionally needs pPaletteManager, so an InitManagers pass that ran
	// before dllmain finished builds the room manager without it.
	if (roomFunctional)
	{
		// An opponent not yet known as a mod user gets an announce now; if they answer after our
		// palettes went out, OnLateIMPlayer sends them again.
		g_interfaces.pRoomManager->ReannounceToUnknownOpponents();
	}
	if (roomFunctional && ManagerReady(g_interfaces.pOnlinePaletteManager, "pOnlinePaletteManager",
		g_loggedMissingOnlinePaletteManager))
	{
		g_interfaces.pOnlinePaletteManager->OnMatchInit();
	}

	// Recording does not need the overlay either; only viewing the history does.
	RankHistory::OnMatchInit();

	if (!WindowManager::GetInstance().IsInitialized())
	{
		return;
	}

	RankedListConnectionFilter::GetInstance().OnMatchStarted();

	GetMusicManager().OnMatchInit();

	if (roomFunctional)
	{
		// Activate settled game mode
		if (ManagerReady(g_interfaces.pOnlineGameModeManager, "pOnlineGameModeManager",
			g_loggedMissingOnlineGameModeManager))
		{
			g_interfaces.pOnlineGameModeManager->OnMatchInit();
		}

		// Add players to steam's "recent games" list. pSteamFriendsWrapper is a
		// precondition of pRoomManager existing, so reaching here means it is up.
		for (const RoomMemberEntry* player : g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch())
		{
			g_interfaces.pSteamFriendsWrapper->SetPlayedWith(CSteamID(player->steamId));
		}

		// Send the broadcast to other players regarding telling if you have replay upload disabled or not.
		if (ManagerReady(g_interfaces.pReplayUploadManager, "pReplayUploadManager",
			g_loggedMissingReplayUploadManager))
		{
			g_interfaces.pReplayUploadManager->OnMatchInit();
		}


	}

	g_gameVals.isFrameFrozen = false;
	UnlimitedPlaybackManager::Instance().OnMatchInit();

	WindowManager::GetInstance().GetWindowContainer()->GetWindow<PaletteEditorWindow>(WindowType_PaletteEditor)->OnMatchInit();
}

void MatchState::OnMatchRematch()
{
	LOG(2, "MatchState::OnMatchRematch\n");

	// Backup BGM cleanup for flows that reach the rematch/summary screen without
	// hitting the primary one (UpdateMusicState clears on MatchState -> VictoryScreen,
	// while the audio engine is still alive). By here the engine is usually already
	// tearing down, so the bank ops no-op and only the game-facing state restore
	// applies. No-op unless the Jukebox took over BGM.
	GetMusicManager().RestoreNativeBgmForMatchEnd();

	if (ManagerReady(g_interfaces.pPaletteManager, "pPaletteManager", g_loggedMissingPaletteManager))
	{
		g_interfaces.pPaletteManager->OnMatchRematch(
			g_interfaces.player1,
			g_interfaces.player2
		);
	}

	if (ManagerReady(g_interfaces.pOnlinePaletteManager, "pOnlinePaletteManager",
		g_loggedMissingOnlinePaletteManager))
	{
		g_interfaces.pOnlinePaletteManager->ClearSavedPalettePacketQueues();
	}
}

void MatchState::OnMatchEnd()
{
	LOG(2, "MatchState::OnMatchEnd\n");

	// Clear the mod's custom BGM footprint at match end so the game's native
	// post-match transition (summary / Character Select / Main Menu) doesn't stall
	// on our direct-XACT state. Idempotent with the Character Select hook.
	if (GetMusicManager().IsControllingBgm())
		GetMusicManager().ClearBgmForSceneExit();

	if (ManagerReady(g_interfaces.pGameModeManager, "pGameModeManager", g_loggedMissingGameModeManager))
	{
		g_interfaces.pGameModeManager->EndGameMode();
	}

	if (ManagerReady(g_interfaces.pPaletteManager, "pPaletteManager", g_loggedMissingPaletteManager))
	{
		g_interfaces.pPaletteManager->OnMatchEnd(
			g_interfaces.player1.GetPalHandle(),
			g_interfaces.player2.GetPalHandle()
		);
	}

	// The crash of 2026-09-06 was this exact call with a null manager.
	if (ManagerReady(g_interfaces.pOnlinePaletteManager, "pOnlinePaletteManager",
		g_loggedMissingOnlinePaletteManager))
	{
		g_interfaces.pOnlinePaletteManager->ClearSavedPalettePacketQueues();
	}

	if (ManagerReady(g_interfaces.pOnlineGameModeManager, "pOnlineGameModeManager",
		g_loggedMissingOnlineGameModeManager))
	{
		g_interfaces.pOnlineGameModeManager->ClearPlayerGameModeChoices();
	}

	//resets the upload veto
	if (ManagerReady(g_interfaces.pReplayUploadManager, "pReplayUploadManager",
		g_loggedMissingReplayUploadManager))
	{
		g_interfaces.pReplayUploadManager->OnMatchEnd();
	}

}




void MatchState::OnUpdate()
{
	LOG(7, "MatchState::OnUpdate\n");

	NetworkStallDiagnostics::OnUpdate();
	ResultUpload::Tick();

	if (WindowManager::GetInstance().IsInitialized())
	{
		for (const WindowType_ type : { WindowType_RankedListFilter, WindowType_PlayerRoomListFilter })
		{
			RankedListFilterWindow* const filterWindow = WindowManager::GetInstance().GetWindowContainer()
				->GetWindow<RankedListFilterWindow>(type);
			if (filterWindow != nullptr)
			{
				filterWindow->UpdateAutoVisibility();
			}
		}
	}

	// The render hook can run during teardown or while managers are still being
	// assembled. Keep the per-frame path inert until its owned managers exist.
	if (g_interfaces.pPaletteManager != nullptr)
	{
		g_interfaces.pPaletteManager->OnUpdate(
			g_interfaces.player1.GetPalHandle(),
			g_interfaces.player2.GetPalHandle()
		);
		g_interfaces.pPaletteManager->UpdatePlatinumItemPalettes(
			g_interfaces.player1,
			g_interfaces.player2
		);
	}
	if (g_interfaces.pRoomManager != nullptr)
	{
		g_interfaces.pRoomManager->OnUpdate();   // re-announces to members we have no mod reply from
	}
	if (g_interfaces.pOnlinePaletteManager != nullptr)
	{
		g_interfaces.pOnlinePaletteManager->OnUpdate();
	}
	// Not during a Replay AI build: those replays run at ~60x through chained battles, nobody
	// rewinds them, and a snapshot every few frames is wasted work on memory the next battle
	// is about to reuse.
	if (g_interfaces.pReplayRewindManager != nullptr && !BotBuilder::Busy())
	{
		g_interfaces.pReplayRewindManager->OnUpdate();
	}
	RankHistory::OnUpdate();
	g_rep_manager.check_and_load_replay_steam();
}

void MatchState::OnIntroPlaying() 
{
	LOG(7, "MatchState::OnIntroPlaying\n");

	// Nothing to do here any more: ReplayExtrasWindow::Update decides for itself whether it
	// applies, from the game mode and the user's own show/hide choice. Opening it from here
	// used to override a user who had closed it.
}
