#pragma once

// Steam-free test copies (2026-12-28, developer builds only).
//
// A TestLink copy (docs/TestLink.md) whose BBCF_IM\testlink.ini has SteamFree=1 runs with no
// connection to Steam at all: the real SteamAPI_Init is never called, steam_api.dll's entry points
// the game and the mod use answer from offline fakes (a fixed fake Steam ID and name per copy, not
// logged on, no friends, no lobbies, no overlay, no cloud), the Steam client's DLLs cannot load into
// the process, and every connection off this PC is refused (127.0.0.1 still works, so TestLink
// does). So the copy never logs in as the PC's Steam account, Steam does not see the game running,
// and the person at the PC can play online on the real install while copies run.
//
// Release builds compile all of this out: Active() is false and there is no code path that runs
// the game without Steam.
#ifdef BBCF_DEV_TOOLS
class CCallbackBase;

namespace SteamFree
{
	// True when this copy opted in (read once). Safe before the logger is open.
	bool Active();

	// From DllMain, before the game's WinMain: routes steam_api.dll's entry points to the fakes,
	// except the ones listed here, which go to the mod's own hooks (whose "original" must then be
	// the fake: Init / RunCallbacks / RegisterCallResult / UnregisterCallResult below).
	struct Route { const char* exportName; void* target; };
	bool Install(const Route* routes, int count);

	// Logs what Install did (DllMain runs before DEBUG.txt is open).
	void LogStatus();

	// Fakes the mod's own hooks chain into.
	bool __cdecl Init();
	void __cdecl RunCallbacks();
	void __cdecl RegisterCallResult(CCallbackBase* callback, unsigned long long apiCall);
	void __cdecl UnregisterCallResult(CCallbackBase* callback, unsigned long long apiCall);

	// A call into a fake that nothing was expected to make (logged once per method).
	void Unexpected(const char* what);
}
#else
namespace SteamFree
{
	inline bool Active() { return false; }
	inline void LogStatus() {}
}
#endif
