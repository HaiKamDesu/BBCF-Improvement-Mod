#include "interfaces.h"

#include "ExitDiagnostics.h"
#include "GameFocus.h"
#include "logger.h"
#include "utils.h"
#include "Hooks/hooks_detours.h"
#include "Audio/CdArt.h"
#include "Audio/MusicCatalog.h"
#include "Game/StageCatalog.h"

interfaces_t g_interfaces = {};
gameProc_t g_gameProc = {};
temps_t g_tempVals = {};
gameVals_t g_gameVals = {};
modValues_t g_modVals = {};

namespace
{
	bool g_gameWindowFromDevice = false;
}

void AdoptGameWindow(HWND hwnd, bool fromDevice, const char* source)
{
	if (hwnd == nullptr)
	{
		return;
	}

	// No-op unless this is the main thread; see ExitDiagnostics::InstallWindowHooks.
	ExitDiagnostics::InstallWindowHooks();

	// A guess never overrides an answer.
	if (!fromDevice && g_gameWindowFromDevice)
	{
		if (hwnd != g_gameProc.hWndGameWindow)
		{
			LOG(1, "[GameWindow] ignoring %s guess 0x%p; keeping the D3D device window 0x%p\n",
				source, hwnd, g_gameProc.hWndGameWindow);
		}
		return;
	}

	const HWND previous = g_gameProc.hWndGameWindow;

	if (fromDevice)
	{
		// Say so once, even when the guess already had it right. Otherwise a healthy log is
		// indistinguishable from one where this path never ran, and telling those apart is
		// the whole reason the window is no longer guessed. Once only: Reset fires on every
		// resolution change and alt-tab.
		if (!g_gameWindowFromDevice)
		{
			LOG(1, "[GameWindow] D3D reports 0x%p (source: %s)%s\n", hwnd, source,
				previous == hwnd ? "; the earlier guess already agreed" : "");
		}

		if (!g_gameWindowFromDevice)
			NoFocusOnGameWindow(hwnd);
		g_gameWindowFromDevice = true;
	}

	if (previous == hwnd)
	{
		return;
	}

	g_gameProc.hWndGameWindow = hwnd;
	// The first window adopted is nearly always final (the exact class match in
	// hook_CreateWindowExW); a later correction is logged above and below.
	GameFocus::Start(hwnd);

	if (previous != nullptr)
	{
		// The interesting case. If this ever fires it means something downstream was pointed
		// at the wrong window until now.
		LOG(1, "[GameWindow] corrected from 0x%p to 0x%p (source: %s)\n", previous, hwnd, source);
	}
	else
	{
		LOG(1, "[GameWindow] set to 0x%p (source: %s)\n", hwnd, source);
	}
}

bool IsGameWindowFromDevice()
{
	return g_gameWindowFromDevice;
}

void InitManagers()
{
	LOG(1, "InitManagers\n");

	// The F1 menu's first pictures (the stage card, the CDs): their caches read once the game
	// first reaches the title or main menu (the overlay comes up there too), on the background
	// I/O thread, the cache read itself at normal disk priority (GameArchive::LoadImageCache) so
	// it does not wait behind the game's reads (at background priority they were 2-3 s late
	// after the title on a cold disk). Not at DLL start: there they competed with the game's own
	// boot loading on a hard drive. Pixels only; the textures are made when drawn.
	static bool s_picturesAsked = false;
	if (!s_picturesAsked)
	{
		s_picturesAsked = true;
		StageCatalog::Preload();   // first: the F1 Game page's stage card is the first picture on screen
		MusicCatalog::Preload();
		CdArt::PreloadCache();
	}
	
	if (g_interfaces.pSteamNetworkingWrapper &&
		g_interfaces.pSteamUserWrapper &&
		!g_interfaces.pNetworkManager)
	{
		g_interfaces.pNetworkManager = new NetworkManager(
			g_interfaces.pSteamNetworkingWrapper,
			g_interfaces.pSteamUserWrapper->GetSteamID()
		);
	}

	if (g_interfaces.pNetworkManager &&
		g_interfaces.pSteamUserWrapper &&
		g_interfaces.pSteamFriendsWrapper &&
		!g_interfaces.pRoomManager)
	{
		g_interfaces.pRoomManager = new RoomManager(
			g_interfaces.pNetworkManager,
			g_interfaces.pSteamFriendsWrapper,
			g_interfaces.pSteamUserWrapper->GetSteamID()
		);
	}

	if (g_interfaces.pPaletteManager &&
		g_interfaces.pRoomManager &&
		!g_interfaces.pOnlinePaletteManager)
	{
		g_interfaces.pOnlinePaletteManager = new OnlinePaletteManager(
			g_interfaces.pPaletteManager,
			&g_interfaces.player1.GetPalHandle(),
			&g_interfaces.player2.GetPalHandle(),
			g_interfaces.pRoomManager
		);
	}

	if (!g_interfaces.pGameModeManager)
	{
		g_interfaces.pGameModeManager = new GameModeManager();
	}

	if (g_interfaces.pGameModeManager &&
		g_interfaces.pRoomManager &&
		!g_interfaces.pOnlineGameModeManager)
	{
		g_interfaces.pOnlineGameModeManager = new OnlineGameModeManager(
			g_interfaces.pGameModeManager,
			g_interfaces.pRoomManager
		);
	}
	if (g_interfaces.pRoomManager &&
		!g_interfaces.pReplayUploadManager)
	{
		g_interfaces.pReplayUploadManager = new ReplayUploadManager(g_interfaces.pRoomManager);
	}
	if (!g_interfaces.pReplayRewindManager)
	{
		g_interfaces.pReplayRewindManager =  new ReplayRewind();

	}
}

void CleanupInterfaces()
{
	LOG(1, "CleanupInterfaces\n");

	SAFE_DELETE(g_interfaces.pNetworkManager);
	SAFE_DELETE(g_interfaces.pPaletteManager);
	SAFE_DELETE(g_interfaces.pRoomManager);
	SAFE_DELETE(g_interfaces.pOnlinePaletteManager);
	SAFE_DELETE(g_interfaces.pOnlineGameModeManager);
	SAFE_DELETE(g_interfaces.pGameModeManager);

	SAFE_DELETE(g_interfaces.pD3D9ExWrapper);

	SAFE_DELETE(g_interfaces.pSteamFriendsWrapper);
	SAFE_DELETE(g_interfaces.pSteamMatchmakingWrapper);
	SAFE_DELETE(g_interfaces.pSteamNetworkingWrapper);
	SAFE_DELETE(g_interfaces.pSteamUserStatsWrapper);
	SAFE_DELETE(g_interfaces.pSteamUserWrapper);
	SAFE_DELETE(g_interfaces.pSteamUtilsWrapper);
	SAFE_DELETE(g_interfaces.pSteamApiHelper);
}

int GetGameSceneStatus() {
	auto base = GetBbcfBaseAdress();
	int* pGameSceneStatus = (int*)(base + 0x8903b0 + 0x2600);
	return SafeDereferencePtr(pGameSceneStatus);
}