#include "Core/BugReport.h"
#include "Core/SaveDataSafety.h"
#include "Input/LocalInputManager.h"
#include "Audio/BgmReplacementManager.h"
#include "Audio/AudioDeviceLossFix.h"
#include "Audio/AudioTimingDiag.h"
#include "crashdump.h"
#include "info.h"
#include "BuildInfo.autogen.h"
#include "interfaces.h"
#include "logger.h"
#include "Settings.h"
#include "dllmain.h"
#include "ControllerOverrideManager.h"
#include "DirectInputWrapper.h"
#include "ExitDiagnostics.h"
#include "GameBuildGuard.h"
#include "HighMemoryReserve.h"
#include "LaaExe.h"
#include "LaaStress.h"
#include "LargeAddressAware.h"
#include "Localization.h"
#include "RuntimePlatform.h"
#include "WineCheck.h"
#include "Game/ReplayTakeover/ReplayTakeoverFeatureFlags.h"
#include "Game/FrameStallWatchdog.h"

#include "Hooks/hooks_detours.h"
#include "SteamApiWrapper/SteamFree.h"
#include "Hooks/hooks_battle_input.h"
#include "Hooks/hooks_bbcf.h"
#include "Hooks/hooks_system_input.h"
#include "Overlay/WindowManager.h"

#include <exception>
#include <mutex>
#include <Windows.h>


HMODULE hOriginalDinput = nullptr;
DirectInput8Create_t orig_DirectInput8Create = nullptr;
bool LoadOriginalDinputDll();

// Ensures the original dinput8.dll is loaded before the game calls our export.
static std::once_flag g_dinputInitOnce;
static bool g_cleanShutdown = false;

static bool EnsureOriginalDinputLoaded()
{
	std::call_once(g_dinputInitOnce, []() {
		// This must be safe to call even if our init thread hasn't run yet.
		LoadOriginalDinputDll();
		});

	return orig_DirectInput8Create != nullptr;
}

HRESULT WINAPI DirectInput8Create(HINSTANCE hinstHandle, DWORD version, const IID& r_iid, LPVOID* outWrapper, LPUNKNOWN pUnk)
{
	ForceLog("[Init] Entered DirectInput8Create export");
	// Build identity: MOD_VERSION_NUM only changes when someone remembers to bump it.
	// BuildInfo.autogen.h is regenerated unconditionally on every build (BeforeBuild target,
	// not gated on which source files changed -- see tools/generate_build_info.ps1), so this
	// always reflects the exact commit/build that produced this binary, never a stale one
	// left over from an unrelated file's last recompile.
	ForceLog("[Init] BBCF_IM build %s, commit %s%s, built %s",
		MOD_VERSION_NUM, BUILD_GIT_HASH, BUILD_GIT_DIRTY ? "-dirty" : "", BUILD_TIMESTAMP);

	// Avoid relying on logging here: this can be called before settings/logger init.
	if (!EnsureOriginalDinputLoaded())
{
	MessageBoxA(nullptr, "BBCF_IM: Failed to load original dinput8.dll (orig_DirectInput8Create is null).", "BBCFIM", MB_OK);
	return E_FAIL;
}

	ForceLog("[Init] Calling orig_DirectInput8Create...");

	HRESULT ret = orig_DirectInput8Create(hinstHandle, version, r_iid, outWrapper, pUnk);

	ForceLog("[Init] Returned from orig_DirectInput8Create (hr=0x%08X)", ret);

	// Unknown game build: a plain forwarder (GameBuildGuard.h).
	if (!GameBuildGuard::IsSupported())
	{
		return ret;
	}
	GameBuildGuard::LogOverrideOnce();

	if (IsControllerHooksRuntimeAllowed() && SUCCEEDED(ret) && outWrapper && *outWrapper)
	{
		if (r_iid == IID_IDirectInput8A)
		{
			*outWrapper = new DirectInput8AWrapper(static_cast<IDirectInput8A*>(*outWrapper));
		}
		else if (r_iid == IID_IDirectInput8W)
		{
			*outWrapper = new DirectInput8WWrapper(static_cast<IDirectInput8W*>(*outWrapper));
		}
	}

	return ret;
}

void CreateCustomDirectories()
{
	LOG(1, "CreateCustomDirectories\n");

	CreateDirectory(L"BBCF_IM", NULL);
}

void BBCF_IM_Shutdown()
{
        g_cleanShutdown = true;
        LOG(1, "BBCF_IM_Shutdown\n");
		RankedProbeDumpSummary("BBCF_IM_Shutdown");

        WindowManager::GetInstance().Shutdown();
        CleanupInterfaces();
        closeLogger();
}

bool LoadOriginalDinputDll()
{
	if (Settings::settingsIni.dinputDllWrapper == "none" || Settings::settingsIni.dinputDllWrapper == "")
	{
		char dllPath[MAX_PATH];
		GetSystemDirectoryA(dllPath, MAX_PATH);
		strcat_s(dllPath, "\\dinput8.dll");

		hOriginalDinput = LoadLibraryA(dllPath);
	}
	else
	{
		LOG(2, "Loading dinput wrapper: %s\n", Settings::settingsIni.dinputDllWrapper.c_str());
		hOriginalDinput = LoadLibraryA(Settings::settingsIni.dinputDllWrapper.c_str());
	}

	if (!hOriginalDinput)
	{
		return false;
	}

	orig_DirectInput8Create = (DirectInput8Create_t)GetProcAddress(hOriginalDinput, "DirectInput8Create");

	if (!orig_DirectInput8Create)
	{
		return false;
	}

	LOG(1, "orig_DirectInput8Create: 0x%p\n", orig_DirectInput8Create);

	return true;
}

namespace
{
	// Manual reset: set once by BBCF_IM_Start, never cleared.
	HANDLE ModCoreInitEvent()
	{
		static const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		return event;
	}
}

bool WaitForModCoreInit(DWORD timeoutMs)
{
	const HANDLE event = ModCoreInitEvent();
	return event != nullptr && WaitForSingleObject(event, timeoutMs) == WAIT_OBJECT_0;
}

// Boot timing, for the start-up race (the game creating its D3D device and calling SteamAPI_Init
// before this thread ran, 2026-12-28..30): when the process started, when DllMain ran and when
// this thread got going. DllMain logs before DEBUG.txt is open; openLogger writes those lines.
static ULONGLONG MsSinceProcessStart()
{
	FILETIME created = {}, exited = {}, kernel = {}, user = {}, now = {};
	if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
		return 0;
	GetSystemTimeAsFileTime(&now);
	ULARGE_INTEGER c, n;
	c.LowPart = created.dwLowDateTime; c.HighPart = created.dwHighDateTime;
	n.LowPart = now.dwLowDateTime; n.HighPart = now.dwHighDateTime;
	return n.QuadPart > c.QuadPart ? (n.QuadPart - c.QuadPart) / 10000 : 0;
}
static ULONGLONG g_dllMainSpawnedThreadAtMs = 0;   // MsSinceProcessStart() when DllMain created the init thread
static bool g_dllMainD3D9Hooks = false;             // the D3D9 factory hooks went in from DllMain
static bool g_dllMainSteamHook = false;             // the SteamAPI_Init hook went in from DllMain

DWORD WINAPI BBCF_IM_Start(HMODULE hModule)
{
	const ULONGLONG threadStartedAtMs = MsSinceProcessStart();
#ifdef BBCF_DEV_TOOLS
	// Test aid (dev builds): BBCF_IM_TEST_INIT_THREAD_DELAY_MS holds this thread back before it does
	// anything, the way a slow thread start did on the boots that lost the start-up race, so the
	// game creates its device and calls SteamAPI_Init before this thread runs.
	DWORD testThreadDelayMs = 0;
	{
		char delay[16] = {};
		if (GetEnvironmentVariableA("BBCF_IM_TEST_INIT_THREAD_DELAY_MS", delay, sizeof(delay)) > 0 && atoi(delay) > 0)
		{
			testThreadDelayMs = (DWORD)atoi(delay);
			Sleep(testThreadDelayMs);
		}
	}
#endif
	// Open the log FIRST, before settings decide whether it should exist.
	//
	// Everything from here to SetLoggingEnabled used to go to OutputDebugStringA,
	// because ForceLog falls back to that while the file is closed - invisible
	// without a debugger attached. So a launch that failed anywhere in this window
	// left no trace at all, which is exactly what two failed cold boots on
	// 2026-09-06 produced: no DEBUG.txt, nothing in WER, nothing to work from.
	//
	// That window is not small on a cold boot. It contains settings.ini being read
	// off a cold disk and the Wine check, and it is the one stretch of startup
	// whose duration has never once been measured, because measuring it required
	// the log that was not open yet.
	//
	// If settings then turn logging off, SetLoggingEnabled closes it and the file
	// is removed below, so an install with GenerateDebugLogs=0 still ends up with
	// no DEBUG.txt. The one case where the file survives against that setting is a
	// launch that dies before reaching the setting - which is precisely the case
	// worth keeping evidence for.
	openLogger();

	ForceLog("[Init] BBCF_IM_Start thread entered (process started %llu ms ago; DllMain created this thread at +%llu ms, it started at +%llu ms)",
		MsSinceProcessStart(), g_dllMainSpawnedThreadAtMs, threadStartedAtMs);
#ifdef BBCF_DEV_TOOLS
	if (testThreadDelayMs)
		ForceLog("[Init] Test: the init thread was held back %lu ms before it started (BBCF_IM_TEST_INIT_THREAD_DELAY_MS)\n", testThreadDelayMs);
#endif

	// The D3D9 factory and SteamAPI_Init hooks went in from DllMain (see there); these calls
	// only cover a start where they could not (d3d9.dll or steam_api.dll not loaded then) and
	// report how it went. Logging is switched on for these lines and settings switch it off
	// again below when the install asked for no log.
	SetLoggingEnabled(true);
	const bool earlyD3D9Hooks = placeD3D9FactoryHooks_detours();
	const bool earlySteamHook = placeSteamInitHook_detours();
	ForceLog("[Init] D3D9 factory hooks %s, SteamAPI_Init hook %s\n",
		g_dllMainD3D9Hooks ? "placed in DllMain" : earlyD3D9Hooks ? "placed by the init thread (NOT in DllMain)" : "deferred (d3d9.dll not loaded)",
		g_dllMainSteamHook ? "placed in DllMain" : earlySteamHook ? "placed by the init thread (NOT in DllMain)" : "deferred (steam_api.dll not loaded)");
	LogStartupEnvironment();
	SteamFree::LogStatus();

	try
	{
	ForceLog("[Init] About to load settings.ini");
	if (!Settings::loadSettingsFile())
	{
	ExitProcess(0);
}
	ForceLog("[Init] settings.ini loaded OK");
	ForceLog("[Init] Wine check starting");
	const bool wineLikely = WineCheck();
	ForceLog("[Init] Wine check finished");
	// Builds before 9.0 rewrote EnableControllerHooks to 0 on every Wine launch, so under Wine a 0
	// there is not the player's choice unless they answered the old controller prompt ("Keep
	// disabled"). Now that the gate is lifted, turn it back on once for everyone else - here, before
	// anything reads it, so it takes effect this launch.
	if (wineLikely && !Settings::settingsIni.wineControllerPromptAnswered)
	{
		if (!Settings::settingsIni.EnableControllerHooks)
		{
			ForceLog("[Init] Wine/Proton: EnableControllerHooks was forced off by an older build; turning the controller features back on.\n");
			Settings::changeSetting("EnableControllerHooks", "1");
			Settings::settingsIni.EnableControllerHooks = 1;
		}
		Settings::changeSetting("WineControllerPromptAnswered", "1");
		Settings::settingsIni.wineControllerPromptAnswered = 1;
	}
	if (const char* overrideResult = EnsureWineDinput8Override())
	{
		ForceLog("[Init] Wine dinput8 override for BBCF.exe (AppDefaults): %s; WINEDLLOVERRIDES=%s\n", overrideResult,
			[] { static char v[512]; return GetEnvironmentVariableA("WINEDLLOVERRIDES", v, sizeof(v)) && strstr(v, "dinput8") ? "has dinput8" : "no dinput8"; }());
	}
	const bool controllerSettingEnabled = Settings::settingsIni.EnableControllerHooks;
	const bool controllerForceEnabled = Settings::settingsIni.ForceEnableControllerSettingHooks;
	const bool controllerPlatformSafe = IsSafeToUseControllerHooks();
	const bool controllerRuntimeAllowed = IsControllerHooksRuntimeAllowed();
	// The reason has to agree with `allowed`. It previously reported "blocked: Wine/Proton
	// detected" purely because the platform was Wine, even when the force flag had allowed
	// the hooks through - so the one line a Linux bug report is read for contradicted
	// itself, saying blocked and allowed=1 side by side.
	const char* controllerGateReason;
	if (controllerForceEnabled)
		controllerGateReason = controllerPlatformSafe
			? "allowed: forced on (already a supported platform)"
			: "allowed: FORCED ON over the Wine/Proton block - unsupported, expect problems";
	else if (!controllerPlatformSafe)
		controllerGateReason = "blocked: Wine/Proton detected (set ForceEnableControllerSettingHooks=1 to override)";
	else if (controllerRuntimeAllowed)
		controllerGateReason = "allowed: setting enabled";
	else
		controllerGateReason = "blocked: EnableControllerHooks is 0";
	ForceLog("[Init] Controller gate: wineOrProton=%d EnableControllerHooks=%d ForceEnableControllerSettingHooks=%d allowed=%d reason=%s\n",
		wineLikely ? 1 : 0,
		controllerSettingEnabled ? 1 : 0,
		controllerForceEnabled ? 1 : 0,
		controllerRuntimeAllowed ? 1 : 0,
		controllerGateReason);
	// Honour the force flag here too. Without it this rewrote EnableControllerHooks to 0
	// in settings.ini on every single launch under Wine, so a user who set the force flag
	// watched their setting revert each time they started the game.
	if (!IsSafeToUseControllerHooks() &&
		!Settings::settingsIni.ForceEnableControllerSettingHooks &&
		Settings::settingsIni.EnableControllerHooks)
	{
	LOG(1, "Wine/Proton detected; disabling controller hooks before initialization.\n");
	Settings::changeSetting("EnableControllerHooks", "0");
	Settings::settingsIni.EnableControllerHooks = 0;
}

	ForceLog("[Init] Configuring logging");
	if (Settings::settingsIni.generateDebugLogs)
	{
		SetLoggingEnabled(true);
	}
	else
	{
		// Already open from the top of this function, so closing is not enough:
		// the early-startup lines are on disk and this install asked for no log.
		DeleteDebugLogFile();
	}
	LogCaptureSettled();
	const bool urtReTraceEnabled = BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER &&
		Settings::settingsIni.urtReTraceEnabled;
	ConfigureReTraceLogging(
		urtReTraceEnabled,
		Settings::settingsIni.urtReTraceLevel,
		Settings::settingsIni.urtReTraceMaxFileMB,
		Settings::settingsIni.urtReTraceMaxBackups);
	ForceLog("[Init] Set logging OK");
	// Reports that could not be sent last time (on its own thread, a minute in).
	BugReport::OnStartup();
	LargeAddressAware::LogStatus();
	LaaStress::LogSummary();
	HighMemoryReserve::LogSummary();
	LaaExe::LogSummary();
	ForceLog("[Init] Logging configured (generateDebugLogs=%d, urtReTrace=%d level=%d maxMB=%d backups=%d).\n",
		Settings::settingsIni.generateDebugLogs,
		urtReTraceEnabled ? 1 : 0,
		Settings::settingsIni.urtReTraceLevel,
		Settings::settingsIni.urtReTraceMaxFileMB,
		Settings::settingsIni.urtReTraceMaxBackups);

	// The D3D9 factory hooks go in before the BGM work below, not after it.
	//
	// Both race the game's startup, but against deadlines half a second apart. The game
	// builds its D3D device within roughly 500 ms of here; it does not touch audio for
	// another five seconds. Reading and verifying saved BGM replacements off a cold disk
	// took 506 ms on the launch that had no overlay at all, which pushed the Ex detour to
	// 530 ms and let the game create its device unhooked - the NVIDIA D3D user-mode driver
	// was already loaded before we hooked anything. The warm relaunch spent 2 ms there and
	// was fine.
	//
	// So the tight deadline is served first. This costs the BGM step a few milliseconds
	// against a five-second margin, and it does not move that step later relative to the
	// game's audio init, which is the thing that must not regress. Cheap and idempotent;
	// placeHooks_detours calls it again where these hooks always used to be installed.
	// Normally already placed at the top of this function (no-ops then); repeated here in
	// case d3d9.dll or steam_api.dll was not loaded yet at that point.
	placeD3D9FactoryHooks_detours();
	applyD3D9IatFallbackPolicy_detours();
	// Same reasoning, same deadline problem: the game calls SteamAPI_Init once and
	// early, and missing it leaves the overlay unable to draw for the whole session.
	placeSteamInitHook_detours();
	ForceLog("[Init] D3D9 and SteamAPI_Init hooks placed before BGM work.\n");

	// Saved BGM replacements must be in the filename table BEFORE the game's boot audio
	// init, not when the overlay comes up at the title screen.
	//
	// Most tracks load per match, so a late patch still worked for them. Character Select
	// does not: 201_charaselect.pac is loaded once during boot, in the same function as
	// InitParticle / InitFade / InitSystemFont / InitGameSystem, and stays registered in a
	// fixed audio slot for the rest of the process. A pointer written at the title screen is
	// permanently too late - which is why replacing that track reported success and always
	// played the original, while overwriting the shipped .pac on disk worked and proved the
	// file and cue were fine.
	//
	// This is as early as this thread can act: the game's own startup runs concurrently, so
	// the placement is a race and every step before this one shortens the lead. It sits
	// straight after logging so the applied entries are still recorded. Initialize() guards
	// itself, so WindowManager::Initialize's later call is a no-op and interactive changes
	// keep going through the same path.
	BgmReplacementManager::GetInstance().Initialize();
	ForceLog("[Init] BGM replacements applied before game audio init.\n");

	if (Settings::WasDebugLoggingSettingMissing())
	{
	LOG(2, "GenerateDebugLogs setting missing in settings.ini; defaulting to enabled and adding it automatically.\n");
	Settings::changeSetting("GenerateDebugLogs", Settings::settingsIni.generateDebugLogs ? "1" : "0");
}

	LOG(1, "Starting BBCF_IM_Start thread\n");
	ForceLog("[Init] Starting initialization thread.\n");

        CreateCustomDirectories();
        ForceLog("[Init] Custom directories ensured.\n");
        InstallCrashHandlers();
        ForceLog("[Init] Crash handlers installed.\n");

	SaveDataSafety::FlushAttachLog();

	logSettingsIni();
	Settings::initSavedSettings();
	ForceLog("[Init] Settings initialized and saved settings loaded.\n");

	Localization::Initialize(Settings::settingsIni.language);
	ForceLog("[Init] Localization initialized for language %s.\n", Settings::settingsIni.language.c_str());

	if (!LoadOriginalDinputDll())
	{
	MessageBoxA(nullptr, "Could not load original dinput8.dll!", "BBCFIM", MB_OK);
	ForceLog("[Init] Failed to load original dinput8.dll; aborting.\n");
	ExitProcess(0);
}

	// Before any hook is placed: the game thread reaches palette code through those hooks (and the
	// overlay through the D3D device), and on a slow cold boot the end of this function came
	// seconds after the first frames - a palette call then ran on a null PaletteManager
	// (AV reading 0x34). The constructor only creates the palette folders; the load itself
	// still starts later (StartAsyncPaletteLoad).
	// Not enough on its own: the game thread places the game hooks itself (DirectInput8Create ->
	// placeHooks_bbcf), so the title hook can still fire before this line when the BGM step above
	// is slow. WindowManager::Initialize waits for the event set below.
#ifdef _DEBUG
	// Test aid (Debug builds only): BBCF_IM_TEST_INIT_DELAY_MS holds this thread back here, the
	// way a slow BGM replacement check on a cold disk does, so the game reaches the title screen
	// before the PaletteManager exists.
	{
		char delay[16] = {};
		if (GetEnvironmentVariableA("BBCF_IM_TEST_INIT_DELAY_MS", delay, sizeof(delay)) > 0 && atoi(delay) > 0)
		{
			ForceLog("[Init] Test: holding the init thread back %d ms (BBCF_IM_TEST_INIT_DELAY_MS)\n", atoi(delay));
			Sleep((DWORD)atoi(delay));
		}
	}
#endif
	g_interfaces.pPaletteManager = new PaletteManager();
	ForceLog("[Init] PaletteManager constructed.\n");
	// Everything WindowManager::Initialize reads from this thread exists from here on.
	SetEvent(ModCoreInitEvent());

	ForceLog("[Init] About to place Detours hooks");
	if (!placeHooks_detours())
	{
	MessageBoxA(nullptr, "Failed IAT hook", "BBCFIM", MB_OK);
	ForceLog("[Init] Detours hook placement failed; aborting.\n");
	ExitProcess(0);
}

	ForceLog("[Init] Detours hooks placed OK");

	// Before the game creates its XACT engine (seconds from now): the game otherwise crashes
	// a few seconds after its audio device is lost. Needs settings (FixAudioDeviceLossCrash).
	AudioDeviceLossFix::Install();
	// Same moment: notes which XAudio2 engine is the game's, for LogAudioTiming (records pointers only).
	// Only when LogAudioTiming is on: it patches XAudio2_7.dll, a Windows system DLL, and nothing but
	// that diagnostic uses it, so players who never turn it on get no system-DLL hook at all.
	if (Settings::settingsIni.logAudioTiming)
		AudioTimingDiag::Install();

	// How the process ends: PostQuitMessage/DestroyWindow/MessageBox/ExitProcess/BBCF's
	// exit(). A crash that happens while the game is already closing is otherwise
	// indistinguishable from one that closed it. The lifecycle window hooks are installed
	// from the main thread itself (CreateWindowExW / AdoptGameWindow / Present).
	ExitDiagnostics::InstallApiHooks();

	// Before the first frame rather than in WindowManager::Initialize, so the game's own boot
	// frames are covered. The watchdog thread waits for the first Heartbeat() to learn which
	// thread to sample, so starting it this early costs nothing and just widens the window it
	// can report on. No-op unless LogFrameStalls is enabled in settings.ini.
	FrameStallWatchdog::Start();

	// Install battle input hook (P1/P2 input write site)
	if (IsControllerHooksRuntimeAllowed() && !Hook_BattleInput())
	{
	// For now, don't hard-fail the entire mod - just log it.
	// If you prefer, you can pop a MessageBox+ExitProcess instead.
	LOG(2, "BBCF_IM_Start: Hook_BattleInput failed; P2 input PoC disabled.\n");
	ForceLog("[Init] Hook_BattleInput failed; continuing without P2 input hook.\n");
}

	if (IsControllerHooksRuntimeAllowed() && !InstallSystemInputHook())
	{
	LOG(2, "BBCF_IM_Start: InstallSystemInputHook failed; system input override disabled.\n");
	ForceLog("[Init] InstallSystemInputHook failed; continuing without system input override.\n");
}

	// Every keyboard and pad assigned to a player, with hot-plug. While it is active the older
	// override layer gets neither window messages nor its refresh tick (see
	// HandleControllerWndProcMessage), so the two never fight; its saved settings are left as
	// they are for when NewControllerSystem is turned off.
	LocalInput::Manager::Get().Start();

	// The F1 menu's first pictures (the stage card, the CDs) are read when the game first reaches
	// the title or main menu (InitManagers), not here: here they competed with the game's own
	// boot loading on a hard drive.

	// Not behind the controller-tools gate: it reads the held direction through the game's own
	// controller wrapper (FUN_0047E7B0 / FUN_00464170), none of the mod's controller hooks.
	// Gated, Up+reset (swap sides) and the per-direction reset actions silently did nothing for
	// anyone with "Controller tools" (EnableControllerHooks) off (hacker0k2k 2026-12-23).
	if (!InstallTrainingResetDirectionHook())
	{
	LOG(2, "BBCF_IM_Start: InstallTrainingResetDirectionHook failed; reset-direction remap disabled.\n");
	ForceLog("[Init] InstallTrainingResetDirectionHook failed; Up/Down reset remap unavailable.\n");
}

	LOG(1, "GetBbcfBaseAdress() = 0x%p\n", reinterpret_cast<void*>(GetBbcfBaseAdress()));
	ForceLog("[Init] Hooks installed; base address resolved to 0x%p.\n", reinterpret_cast<void*>(GetBbcfBaseAdress()));


}
	catch (const std::exception& ex)
	{
	ForceLog("[Crash] Unhandled C++ exception: %s\n", ex.what());
}
	catch (...)
	{
	ForceLog("[Crash] Unhandled non-standard exception in BBCF_IM_Start.\n");
}

	return 0;
}

BOOL WINAPI DllMain(HMODULE hinstDLL, DWORD ul_reason_for_call, LPVOID lpReserved)
{
	switch (ul_reason_for_call)
	{
	case DLL_PROCESS_ATTACH:
	{
	ForceLog("[Init] DllMain PROCESS_ATTACH begin (process started %llu ms ago)", MsSinceProcessStart());

        DisableThreadLibraryCalls(hinstDLL);
        ForceLog("[Init] DisableThreadLibraryCalls done");

        // Before anything that touches the game. Every address the mod patches belongs to one
        // BBCF.exe build; on any other, stay a plain dinput8 forwarder (GameBuildGuard.h).
        GameBuildGuard::Evaluate();
        if (!GameBuildGuard::IsSupported())
        {
                ForceLog("[Init] Unsupported BBCF.exe build; mod stays inert");
                GameBuildGuard::StartUnsupportedBuildFlow();
                break;
        }

        // 4 GB mode (LaaExe.h): when BBCF.exe was just switched to or from the 4 GB flag, this
        // start ends at once and the game starts again, so none of the mod's init runs here.
        if (LaaExe::OnProcessAttach())
        {
                ForceLog("[Init] BBCF.exe switched for 4 GB mode; restarting the game");
                break;
        }

        // On a large-address-aware exe, before the game creates its first D3DX effect.
        LargeAddressAware::InstallD3DXEffectFlag();

        // Test only (BBCF_IM_LAA_STRESS=1 on a large-address-aware exe): before the game's CRT
        // creates its heaps, so they start above 2 GB.
        LaaStress::OnProcessAttach();

        // The crash dump's own room (16 MB at the very top), before the hold below takes the rest.
        ReserveCrashDumpHeadroom();

        // On a large-address-aware exe: hold everything above 2 GB until the game would run out
        // below it, so the memory layout stays the stock one until then (HighMemoryReserve.h).
        HighMemoryReserve::OnProcessAttach();

        // Static import of BBCF.exe: this is the thread that goes on to run WinMain.
        ExitDiagnostics::RecordMainThread();

        InstallCrashHandlers();
        ForceLog("[Init] Crash handlers installed in DllMain");

        // Before the game's WinMain runs, so a scheduled restore of the local save lands
        // before the game reads it, and this version's snapshot is taken before anything.
        SaveDataSafety::OnProcessAttach();

#ifdef BBCF_DEV_TOOLS
        // A Steam-free test copy (SteamFree=1 in BBCF_IM\testlink.ini): the fakes go in here,
        // before the game's WinMain can call SteamAPI_Init. If they cannot all go in, the copy must
        // not go on, or it would log in to Steam as the PC's account after all.
        if (SteamFree::Active() && !placeSteamFreeHooks_detours())
        {
                ForceLog("[SteamFree] could not cut this copy off from Steam; closing it instead of running it on Steam");
                ExitProcess(1);
        }
#endif

        // The D3D9 factory and SteamAPI_Init hooks, here and not on the init thread. The game creates
        // its D3D device (Direct3DCreate9Ex, once) and calls SteamAPI_Init (once) a few hundred ms
        // into its WinMain, and the init thread below only starts once the loader lets go of this
        // DllMain - then races WinMain with nothing ordering the two. 4 of the 9 logged 9.1 test boots
        // on the dev machine (2026-12-28..30) lost: the thread logged its first line after the game
        // had already created its device (63 D3DX effects in), or ~200 ms after it had called
        // SteamAPI_Init, and the session ran on the late attach with the Steam interfaces only
        // recovered (no ranked/lobby interception). Here they are in place before WinMain can run.
        //
        // Loader-lock safe: d3d9.dll and steam_api.dll are static imports of BBCF.exe, already mapped
        // (GetModuleHandle, no LoadLibrary); patching their code needs no initialisation of theirs;
        // no thread is waited on (the eviction watch and the test-copy watch are created, and start
        // once the loader is done). The Steam-free fakes above went in the same way. Logged lines
        // reach DEBUG.txt when the init thread opens it.
        //
        // NVIDIA Optimus (nvd3d9wrap re-patches the export without chaining back to us): unchanged -
        // the IAT fallback policy still runs once settings are read, and the early eviction watch
        // still starts the moment the detour lands, which is now earlier than before.
        g_dllMainD3D9Hooks = placeD3D9FactoryHooks_detours();
        g_dllMainSteamHook = placeSteamInitHook_detours();
        ForceLog("[Init] DllMain: D3D9 factory hooks %s, SteamAPI_Init hook %s",
                g_dllMainD3D9Hooks ? "placed" : "NOT placed (d3d9.dll not loaded)",
                g_dllMainSteamHook ? "placed" : "NOT placed (steam_api.dll not loaded)");

	g_dllMainSpawnedThreadAtMs = MsSinceProcessStart();
	HANDLE hThread = CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)BBCF_IM_Start, hinstDLL, 0, nullptr);
	if (!hThread)
	{
	ForceLog("[Init] CreateThread FAILED");
}
	else
	{
	ForceLog("[Init] CreateThread OK");
	CloseHandle(hThread);
	ForceLog("[Init] CloseHandle(thread) OK");
}

	ForceLog("[Init] DllMain PROCESS_ATTACH end");
	break;
}

                case DLL_PROCESS_DETACH:
                        if (!GameBuildGuard::IsSupported() || LaaExe::IsRestartingProcess())
                        {
                                break;
                        }
                        if (lpReserved == nullptr && !g_cleanShutdown)
                        {
                                WriteCrashBundle("DLL unloaded unexpectedly (lpReserved == nullptr)", nullptr, false);
                        }
                        BBCF_IM_Shutdown();
                        // Do NOT FreeLibrary(hOriginalDinput) here; the game may still be using it during shutdown.
                        break;
        }
	return TRUE;
}
