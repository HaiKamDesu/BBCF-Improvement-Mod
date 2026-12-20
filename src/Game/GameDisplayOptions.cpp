#include "GameDisplayOptions.h"

#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"

#include <Windows.h>

namespace GameDisplayOptions
{
namespace
{
	// RVAs in BBCF.exe (docs/Decompilation/Display.md).
	const uintptr_t kGetOptionData = 0x000B9700;
	const uintptr_t kGetOptionManager = 0x000B9770;
	const uintptr_t kAppGet = 0x0003BAF0;
	const uintptr_t kAppApplyDisplayOptions = 0x0003DBE0;   // what Screen Option calls
	const uintptr_t kRequestSave = 0x000BB460;              // OptionMgr_RequestSave(copyNow, arg)
	const uintptr_t kSaveResult = 0x000BA850;
	const uintptr_t kModeWidths = 0x0065A1F0;
	const uintptr_t kModeHeights = 0x0065A2F0;
	const uintptr_t kModeCount = 0x0065A4F0;
	const uintptr_t kModeGuard = 0x0065A4FC;
	const uintptr_t kModesBuild = 0x0037C410;

	// Option data offsets (Screen Option).
	const size_t kOptScreenMode = 0x34, kOptVsync = 0x38, kOptAntiAlias = 0x48;
	const size_t kOptKeepAspect = 0x57E84, kOptResolution = 0x57E78, kOptResW = 0x57E7C, kOptResH = 0x57E80;
	const size_t kOptRenderingMode = 0x57E88;
	const size_t kOptDisplayFps = 0x44, kOptBloomOff = 0xBB90, kOptBlur = 0x54A54;   // bloom: stored inverted; blur: a byte
	// Option manager save state.
	const size_t kMgrBusy = 0x1B11F0;

	typedef unsigned char* (__cdecl* GetPtr_t)();
	typedef void (__fastcall* AppApply_t)(void* app);
	typedef int (__thiscall* RequestSave_t)(void* mgr, int copyNow, int arg);
	typedef int (__thiscall* SaveResult_t)(void* mgr);
	typedef void (__cdecl* ModesBuild_t)();

	char* Base() { return GetBbcfBaseAdress(); }
	unsigned char* OptionData() { return Base() ? reinterpret_cast<GetPtr_t>(Base() + kGetOptionData)() : nullptr; }
	unsigned char* OptionManager() { return Base() ? reinterpret_cast<GetPtr_t>(Base() + kGetOptionManager)() : nullptr; }
	void* App() { return Base() ? reinterpret_cast<GetPtr_t>(Base() + kAppGet)() : nullptr; }

	template <typename T> T& Field(unsigned char* p, size_t off) { return *reinterpret_cast<T*>(p + off); }

	void EnsureModes()
	{
		if (!Base())
			return;
		if ((*reinterpret_cast<unsigned char*>(Base() + kModeGuard) & 1) == 0)
		{
			*reinterpret_cast<unsigned char*>(Base() + kModeGuard) |= 1;   // what the game does first
			reinterpret_cast<ModesBuild_t>(Base() + kModesBuild)();
		}
	}

	// The game's save copies the live profile (FUN_004783C0()+0x2128, 0x61D8 bytes: P$, unlocks...)
	// into the file. Until the game has loaded the profile - it has once the main menu is up - that
	// is all defaults, and a save then wipes the player's progress (2026-12-05: a save at boot reset
	// 4,258,061 P$ to 25,000). The game's own Screen Option save only ever happens in the menus.
	bool g_mainMenuSeen = false;
	bool SafeToSave()
	{
		if (g_gameVals.pGameState && *g_gameVals.pGameState == GameState_MainMenu)
			g_mainMenuSeen = true;
		return g_mainMenuSeen;
	}

	// Pending work, done on the game thread.
	bool g_applyPending = false;
	bool g_applySaves = true;
	bool g_forceReset = false;
	Values g_pending;
	enum SaveState { Save_None, Save_Wanted, Save_Running };
	SaveState g_save = Save_None;
	ULONGLONG g_saveSince = 0;

	bool InBattle()
	{
		if (!g_gameVals.pGameState)
			return false;
		const int s = *g_gameVals.pGameState;
		return s == GameState_InMatch || s == GameState_VersusScreen || (s >= GameState_VictoryScreen && s <= GameState_VictoryScreen2);
	}
	bool InOnlineBattle()
	{
		return InBattle() && g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Online;
	}

	// The legacy mod V-sync / AntiAliasing settings overrode the game's own options on the device
	// (Settings::applySettingsIni). Moved into the game's options once, so nothing looks different.
	bool g_migrationChecked = false;
	void MigrateLegacyOverrides()
	{
		if (g_migrationChecked || Settings::settingsIni.displayOptionsMigrated)
			return;
		// Only once the main menu has been up: by then the game has certainly loaded its options
		// from the save. Read earlier, they could still be defaults, and writing those back would
		// change the player's resolution and the rest.
		if (!g_mainMenuSeen)
			return;
		Values v;
		if (!Read(v))
			return;
		g_migrationChecked = true;
		Values want = v;
		want.vsync = Settings::settingsIni.vsync ? 1 : 0;   // the old override was always applied
		if (Settings::settingsIni.antialiasing == 0)
			want.antiAlias = 0;
		else if (Settings::settingsIni.antialiasing == 4)
			want.antiAlias = 2;                             // the game's 4x
		LOG(1, "[GameDisplay] moving the old mod overrides into the game's options: V-sync %d -> %d, anti-alias %d -> %d\n",
			v.vsync, want.vsync, v.antiAlias, want.antiAlias);
		if (want != v)
			RequestApply(want);   // saved once it is safe to (SafeToSave)
		else
		{
			// Nothing to move: the game's options already say the same. No save needed.
			Settings::settingsIni.displayOptionsMigrated = true;
			Settings::changeSetting("DisplayOptionsMigrated", "1");
		}
	}
}

bool Values::operator==(const Values& o) const
{
	return resolutionIndex == o.resolutionIndex && renderingMode == o.renderingMode && screenMode == o.screenMode
		&& keepAspect == o.keepAspect && vsync == o.vsync && antiAlias == o.antiAlias
		&& displayFps == o.displayFps && bloom == o.bloom && blur == o.blur;
}

bool Read(Values& out)
{
	unsigned char* opt = OptionData();
	if (!opt)
		return false;
	out.resolutionIndex = Field<int>(opt, kOptResolution);
	out.width = Field<int>(opt, kOptResW);
	out.height = Field<int>(opt, kOptResH);
	out.renderingMode = Field<int>(opt, kOptRenderingMode);
	out.screenMode = Field<int>(opt, kOptScreenMode);
	out.keepAspect = Field<int>(opt, kOptKeepAspect);
	out.vsync = Field<int>(opt, kOptVsync);
	out.antiAlias = Field<int>(opt, kOptAntiAlias);
	out.displayFps = Field<int>(opt, kOptDisplayFps);
	out.bloom = Field<int>(opt, kOptBloomOff) == 0 ? 1 : 0;
	out.blur = Field<unsigned char>(opt, kOptBlur) ? 1 : 0;
	return out.width > 0 && out.height > 0;
}

int ModeCount()
{
	EnsureModes();
	return Base() ? *reinterpret_cast<int*>(Base() + kModeCount) : 0;
}

bool Mode(int index, int& width, int& height)
{
	if (index < 0 || index >= ModeCount() || index >= 64)
		return false;
	width = reinterpret_cast<int*>(Base() + kModeWidths)[index];
	height = reinterpret_cast<int*>(Base() + kModeHeights)[index];
	return width > 0 && height > 0;
}

int FindMode(int width, int height)
{
	for (int i = 0; i < ModeCount(); ++i)
	{
		int w = 0, h = 0;
		if (Mode(i, w, h) && w == width && h == height)
			return i;
	}
	return -1;
}

void RequestApply(const Values& values, bool forceReset)
{
	Values current;
	const bool changed = !Read(current) || current != values;
	g_pending = values;
	g_applyPending = true;
	g_applySaves = changed;
	g_forceReset = forceReset || g_forceReset;
}

bool ApplyPending()
{
	return g_applyPending || g_save != Save_None;
}

void Tick()
{
	SafeToSave();   // notes the main menu the first time it is up
	MigrateLegacyOverrides();

	if (g_applyPending && !InOnlineBattle())
	{
		unsigned char* opt = OptionData();
		void* app = App();
		if (opt && app)
		{
			g_applyPending = false;
			const Values v = g_pending;
			int w = 0, h = 0;
			if (Mode(v.resolutionIndex, w, h))
			{
				Field<int>(opt, kOptResolution) = v.resolutionIndex;
				Field<int>(opt, kOptResW) = w;
				Field<int>(opt, kOptResH) = h;
			}
			Field<int>(opt, kOptRenderingMode) = v.renderingMode;
			Field<int>(opt, kOptScreenMode) = v.screenMode;
			Field<int>(opt, kOptKeepAspect) = v.keepAspect;
			Field<int>(opt, kOptVsync) = v.vsync;
			Field<int>(opt, kOptAntiAlias) = v.antiAlias;
			Field<int>(opt, kOptDisplayFps) = v.displayFps;
			Field<int>(opt, kOptBloomOff) = v.bloom ? 0 : 1;
			Field<unsigned char>(opt, kOptBlur) = v.blur ? 1 : 0;
			// App_ApplyDisplayOptions returns early when resolution, rendering mode, fullscreen and
			// Keep Aspect Ratio all match what it last applied (its cached copies in the app). When
			// only the mod's fit or filter changed, its cached Keep Aspect value is marked stale:
			// the same path the game takes when Keep Aspect Ratio itself is toggled (device reset).
			if (g_forceReset)
				Field<int>(static_cast<unsigned char*>(app), 0xE4) = v.keepAspect ? 0 : 1;
			g_forceReset = false;
			LOG(1, "[GameDisplay] applying: mode %d (%dx%d), rendering %d, screen %d, keep aspect %d, vsync %d, aa %d, fps %d, bloom %d, blur %d%s\n",
				v.resolutionIndex, w, h, v.renderingMode, v.screenMode, v.keepAspect, v.vsync, v.antiAlias,
				v.displayFps, v.bloom, v.blur, g_applySaves ? "" : " (no option changed: not saved)");
			reinterpret_cast<AppApply_t>(Base() + kAppApplyDisplayOptions)(app);
			if (g_applySaves)
				g_save = Save_Wanted;
		}
	}

	// The background save Screen Option does on leaving: kind 0, (0, -1), when the manager is idle.
	// Not in a battle, where the game itself does not save options.
	if (g_save == Save_Wanted && !InBattle() && SafeToSave())
	{
		unsigned char* mgr = OptionManager();
		if (mgr && Field<int>(mgr, kMgrBusy) == 0)
		{
			if (reinterpret_cast<RequestSave_t>(Base() + kRequestSave)(mgr, 0, -1))
			{
				g_save = Save_Running;
				g_saveSince = GetTickCount64();
			}
		}
	}
	else if (g_save == Save_Running)
	{
		unsigned char* mgr = OptionManager();
		if (mgr && Field<int>(mgr, kMgrBusy) == 0)
		{
			const int result = reinterpret_cast<SaveResult_t>(Base() + kSaveResult)(mgr);
			LOG(1, "[GameDisplay] saved (result %d, %llu ms)\n", result, GetTickCount64() - g_saveSince);
			g_save = Save_None;
			if (result == 0 && !Settings::settingsIni.displayOptionsMigrated && g_migrationChecked)
			{
				Settings::settingsIni.displayOptionsMigrated = true;
				Settings::changeSetting("DisplayOptionsMigrated", "1");
			}
		}
		else if (GetTickCount64() - g_saveSince > 30000)
		{
			LOG(1, "[GameDisplay] save still running after 30 s; leaving it to the game\n");
			g_save = Save_None;
		}
	}
}
}
