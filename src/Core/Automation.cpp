#include "Hooks/hooks_detours.h"
#include "Automation.h"
#include "Network/TestLink.h"
#include "Core/utils.h"
#include "Overlay/WindowManager.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Window/ReplayAiWindow.h"
#include "Game/gamestates.h"
#include "Game/ReplayAi/BotFarm.h"
#include "OfflineMode.h"

#include "interfaces.h"
#include "Settings.h"
#include "logger.h"
#include "utils.h"

#include "Game/GhidraDefs.h"
#include "Game/CaretTextGuard.h"
#include "Game/LongNameCopyGuard.h"
#include "Audio/MusicManager.h"
#include "Game/ReplayAi/ReplaySim.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotPipeline.h"
#include "Game/ReplayAi/BotPackage.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/ReplayAi/BotNotes.h"
#include "Game/ReplayAi/BotTrainer.h"
#include <thread>
#include <deque>
#include "Game/ReplayAi/ReplayDb.h"
#include "Palette/CharSelectPalettes.h"
#include "Palette/PaletteSlots.h"
#include "Palette/PaletteManager.h"

#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace Automation
{
namespace
{
	// Boot state machine object (FUN_005F9810's ecx, held at [DCodeDlcHolder()+0x298C]):
	// +0x00 state, +0x04 "came from the movie/attract" flag, +0x0C current logo/movie resource,
	// +0x10 frames in the state, +0x14 attract fade pending, +0x18 start fade pending (title).
	struct BootSequence
	{
		int32_t state;
		int32_t cameFromMovie;
		int32_t logoVariant;
		int32_t resource;
		int32_t frames;
		int32_t fadingOut;
		int32_t startPressed;
	};

	// Where the game should open (setting BootInto, or "boot=N" in automation.flag): 0 title as
	// in vanilla, 1 main menu, 2 training character select, 3 versus character select.
	int g_bootInto = 0;
	bool g_bootIntoMenuDone = false;
	// BootInto 2/3 route: direct (default) = from the title, run the menu's own mode setup and
	// request the character select (scene request 3), never loading the main menu; "via=menu" in
	// the flag file = leave through the main menu instead (slower by about 2.8 s, the menu load).
	bool g_bootDirect = true;

	// Hurry (automation only, "hurry=1" in the flag file or Cmd_SetHurry): the menus keep all of
	// their logic and still need every press, but the waits between presses are cut to nothing.
	bool g_hurry = false;
	// Test only (2026-12-12): BBCF_IM\test_vsrounds.txt holding N keeps Versus at N rounds to win (option data +0x1C = N - 1,
	// what MatchState_SetupForMode reads through FUN_00478660), so a recorded Ghost Bot match runs to a third round. Read at
	// startup; the test deletes the file after.
	int g_testVsRounds = 0;

	typedef bool(__fastcall* BootTickFn)(BootSequence* boot);
	BootTickFn g_bootTick = nullptr;

	int g_enabled = -1;
	HANDLE g_mapping = nullptr;
	SharedState* g_shared = nullptr;
	uint32_t g_frame = 0;

	// Last boot tick, published with the frame it was seen on (the boot scene stops calling
	// it once the main menu starts, so a stale value means "not in the boot scene").
	int32_t g_bootState = -1;
	int32_t g_bootFrames = -1;
	uint32_t g_bootSeenFrame = 0;
	bool g_bootSkipDone = false;

	bool ReadFlagFile()
	{
		const std::wstring path = GamePathW(L"BBCF_IM\\automation.flag");
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return false;
		char text[64] = {};
		fread(text, 1, sizeof(text) - 1, f);
		fclose(f);
		// The Unix time after which the flag no longer counts, then optional "boot=N".
		const long long expires = _atoi64(text);
		if (const char* boot = strstr(text, "boot="))
			g_bootInto = atoi(boot + 5);
		if (strstr(text, "via=menu"))
			g_bootDirect = false;
		if (const char* hurry = strstr(text, "hurry="))
			g_hurry = atoi(hurry + 6) != 0;
		if (const char* sim = strstr(text, "replaysim="))
			ReplaySim::SetBudgetMs(atoi(sim + 10));
		if (const char* trace = strstr(text, "replaytrace="))
			ReplaySim::SetTrace(atoi(trace + 12) != 0);
		{
			FILE* vr = nullptr;
			if (_wfopen_s(&vr, GamePathW(L"BBCF_IM\\test_vsrounds.txt").c_str(), L"r") == 0 && vr)
			{
				int n = 0;
				if (fscanf_s(vr, "%d", &n) == 1 && n >= 1 && n <= 5)
					g_testVsRounds = n;
				fclose(vr);
				LOG(1, "[Automation] test: Versus kept at %d rounds to win\n", g_testVsRounds);
			}
		}
		const long long now = (long long)time(nullptr);
		if (expires <= now)
		{
			LOG(1, "[Automation] automation.flag expired %lld s ago; ignoring it\n", now - expires);
			return false;
		}
		LOG(1, "[Automation] automation.flag valid for %lld more seconds\n", expires - now);
		return true;
	}

	bool __fastcall BootTickAutomated(BootSequence* boot)
	{
		// First tick of the first boot state: go straight to the title. Nothing has been created
		// yet (each state builds its logo or movie on its own first tick), so there is nothing to
		// release, and the title state builds everything it needs on its first tick. The first
		// state is not always 0: on the dev install the ESRB state never runs and the first tick
		// is already the corporate logo (state 1, frame 0).
		const bool preTitle = boot && (boot->state == 0 || boot->state == 1 || boot->state == 2 || boot->state == 4);
		if (!g_bootSkipDone && preTitle && boot->frames == 0)
		{
			g_bootSkipDone = true;
			boot->state = 3;
			boot->cameFromMovie = 0;
			LOG(1, "[Automation] boot: skipped ESRB, logos and opening movie\n");
		}
		else if (!g_bootSkipDone && boot)
		{
			g_bootSkipDone = true;
			LOG(1, "[Automation] boot: too late to skip the intro (state %d, frame %d)\n",
				boot->state, boot->frames);
		}
		// Boot past the title: once the title has built itself (its first tick), take the same
		// exit a start press takes. With the start flag set and no fade running, the title's next
		// tick releases its resources and moves to state 6 (main menu). The active controller id
		// (engine+0x25F0) keeps its default instead of "whoever pressed".
		// Once per launch: going back to the title from the main menu runs this same sequence
		// again, and "boot into" means the boot - a player who goes back on purpose stays there.
		static bool s_titleSkipDone = false;
		if (!s_titleSkipDone && (g_bootInto == 1 || (g_bootInto >= 2 && !g_bootDirect)) && boot && boot->state == 3 && boot->frames >= 1 &&
			!boot->startPressed && !boot->fadingOut)
		{
			s_titleSkipDone = true;
			boot->startPressed = 1;
			LOG(1, "[Automation] boot: title skipped (boot into %d)\n", g_bootInto);
		}
		const bool done = g_bootTick(boot);
		if (boot)
		{
			g_bootState = boot->state;
			g_bootFrames = boot->frames;
			g_bootSeenFrame = g_frame;
		}
		return done;
	}

	bool PatchBootCall(char* base)
	{
		unsigned char* const call = (unsigned char*)(base + ADDR_BootSequenceTickCall);
		// mov ecx,[edi+298Ch] right before the call.
		const unsigned char guard[] = { 0x8B, 0x8F, 0x8C, 0x29, 0x00, 0x00 };
		if (IsBadReadPtr(call - sizeof(guard), sizeof(guard) + 5) ||
			memcmp(call - sizeof(guard), guard, sizeof(guard)) != 0 || call[0] != 0xE8)
			return false;
		int32_t rel = 0;
		memcpy(&rel, call + 1, 4);
		if ((uintptr_t)call + 5 + rel != (uintptr_t)g_bootTick)
			return false;
		const int32_t newRel = (int32_t)((uintptr_t)&BootTickAutomated - ((uintptr_t)call + 5));
		DWORD oldProtect = 0;
		if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		memcpy(call + 1, &newRel, 4);
		VirtualProtect(call + 1, 4, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), call, 5);
		return true;
	}

	void OpenSharedMemory()
	{
		// A test instance (TestLink) has a name of its own, so a tool can drive two copies.
		const std::string instance = TestLink::InstanceName();
		const std::wstring name = L"Local\\BBCF_IM_Automation" + (instance.empty() ? std::wstring() : L"_" + utf8_to_utf16(instance));
		g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
			sizeof(SharedState), name.c_str());
		if (!g_mapping)
		{
			LOG(1, "[Automation] CreateFileMapping failed (%lu); no live state\n", GetLastError());
			return;
		}
		g_shared = (SharedState*)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState));
		if (!g_shared)
		{
			LOG(1, "[Automation] MapViewOfFile failed (%lu); no live state\n", GetLastError());
			return;
		}
		memset(g_shared, 0, sizeof(SharedState));
		g_shared->version = 1;
		g_shared->size = sizeof(SharedState);
		g_shared->writerPid = GetCurrentProcessId();
		g_shared->bootState = -1;
		g_shared->inputReady = -1;
		MemoryBarrier();
		g_shared->magic = 0x55414242;
	}
}

bool Enabled()
{
#ifndef BBCF_DEV_TOOLS
	return false;   // dev builds only (Debug / DebugDeploy define BBCF_DEV_TOOLS)
#endif
	if (g_enabled < 0)
	{
		wchar_t value[4] = {};
		const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_AUTOMATION", value, 4);
		const bool env = len > 0 && len < 4 && value[0] == L'1';
		g_enabled = (env || ReadFlagFile()) ? 1 : 0;
		if (env)
			LOG(1, "[Automation] on (BBCF_IM_AUTOMATION=1)\n");
	}
	return g_enabled == 1;
}

void InstallGamePatches()
{
	const bool automation = Enabled();
	// The setting is the player-facing half: open straight on the main menu or a character select
	// (offline setups). Automation can ask for the same through "boot=N" in its flag file.
	if (Settings::settingsIni.bootInto > g_bootInto)
		g_bootInto = Settings::settingsIni.bootInto;
	// A Replay AI worker copy (BBCF_IM_WORKER=<n>, see BotBuilder::WorkerOnFrame) drives itself
	// from the main menu and takes no commands: the shared block belongs to the main copy.
	// It tells the copy that started it that it exists right away (BotFarm).
	if (GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) > 0)
	{
		g_bootInto = 1;
		BotFarm::AttachWorker();
	}
#ifdef BBCF_DEV_TOOLS
	if (g_bootInto < 0 || g_bootInto > 3)
		g_bootInto = 0;
#else
	// Player builds: only the main menu (1), which is the boot patch alone - skip the logos,
	// the movie and the title. The character-select boots drive menus from OnFrame and stay
	// dev-only with the rest of automation.
	if (g_bootInto != 1)
		g_bootInto = 0;
#endif
	if (!automation && g_bootInto == 0)
		return;
	if (automation && GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) == 0)
		OpenSharedMemory();
	char* const base = GetBbcfBaseAdress();
	if (!base)
		return;
	g_bootTick = (BootTickFn)(base + ADDR_BootSequenceTick);
	const bool bootPatched = PatchBootCall(base);   // outside LOG: LOG skips its arguments when debug logs are off
	LOG(1, "[Automation] %s: boot skip %s, boot into %d, hurry %d, shared memory %s\n",
		automation ? "on" : "off (BootInto setting only)",
		bootPatched ? "installed" : "NOT installed (call site does not match this build)",
		g_bootInto, g_hurry ? 1 : 0, g_shared ? "Local\\BBCF_IM_Automation" : "none");
}

namespace
{
	// Static game objects, as VAs (image base 0x400000); read through the real module base.
	// docs/Decompilation/Menus.md "Data".
	constexpr uintptr_t kEngine = 0x00C903B0;          // GetCharSelectStruct()
	constexpr uintptr_t kTitle = 0x012419E0;           // boot state machine object
	constexpr uintptr_t kMainMenu = 0x0128C044;
	constexpr uintptr_t kCss = 0x0123EF70;
	constexpr uintptr_t kVersus = 0x01242558;
	constexpr uintptr_t kNetTask = 0x00CF7958;
	constexpr uintptr_t kFocusOverride = 0x013874BC;   // != 0: focus name is the string at 0x01463DDC
	constexpr uintptr_t kFocusDepth = 0x013874B8;      // else 0x01415A28 + depth * 0x20
	constexpr uintptr_t kMatchState = 0x0121968C;

	uintptr_t g_rebase = 0;
	template <typename T> T At(uintptr_t va, uintptr_t off = 0) { return *(const T*)(va + g_rebase + off); }

	// Everything below reads fixed addresses inside the game image; the SEH guard is only there
	// so a wrong offset can never take the game down, it is not expected to fire.
	void PublishScreens(SharedState& s)
	{
		__try
		{
			s.engineStep = At<int32_t>(kEngine, 0x2600);
			const uint8_t engineFlags = At<uint8_t>(kEngine, 0x106);
			const char* focus = At<int32_t>(kFocusOverride) != 0
				? (const char*)(0x01463DDC + g_rebase)
				: (const char*)(0x01415A28 + g_rebase + (uintptr_t)(At<int32_t>(kFocusDepth) & 0xFF) * 0x20);
			s.focusEmpty = focus[0] == 0 ? 1 : 0;
			s.gate = (s.engineStep == 9 && s.focusEmpty && (engineFlags & 1) == 0) ? 1 : 0;
			s.netUiArmed = At<int32_t>(kNetTask, 0x1C);
			s.netScreen = At<int32_t>(kNetTask, 0xD8);
			s.screen = Screen_None;
			s.inputReady = -1;
			s.sub = s.delay = -1;
			s.cursor[0] = s.cursor[1] = s.cursor[2] = s.cursor[3] = -1;
			s.cssColourPhase = s.cssButtonStep = s.cssPanelIsCpu = s.cssAllDecided = s.cssTicks = -1;
			s.cssCursorX10 = s.cssCursorY10 = -1;
			s.matchState = -1;
			s.matchSub = -1;

			const int scene = s.gameState;
			if (scene == 4)
			{
				s.screen = Screen_Title;
				const bool ready = At<int32_t>(kTitle, 0) == 3 && At<int32_t>(kTitle, 0x14) == 0 && At<int32_t>(kTitle, 0x18) == 0;
				s.inputReady = (s.gate && ready) ? 1 : 0;
			}
			else if (scene == 0x1B)
			{
				const int sub = At<int32_t>(kMainMenu, 0x64);
				s.sub = sub;
				s.delay = At<int32_t>(kMainMenu, 0x10);
				s.screen = sub == 0 ? Screen_MainMenuCategories : sub == 1 ? Screen_MainMenuItems
					: sub == 2 ? Screen_MainMenuPadAssign : sub == 0x13 ? Screen_MainMenuLeaving : Screen_MainMenuOther;
				const int cat = At<int32_t>(kMainMenu, 0x6B74);
				s.cursor[0] = cat;
				if (cat >= 0 && cat < 16)
				{
					const uintptr_t c = kMainMenu + (uintptr_t)cat * 0x6B0;
					s.cursor[1] = At<int32_t>(c, 0x74);
					const int item = At<int32_t>(c, 0xBC);
					s.cursor[2] = item;
					if (item >= 0 && item < At<int32_t>(c, 0xB8) && item < 64)
						s.cursor[3] = At<int32_t>(c, 0xC0 + (uintptr_t)item * 0x44);
				}
				const bool common = s.gate && s.netUiArmed != 0 && s.netScreen == 0 &&
					At<int32_t>(kMainMenu, 0x08) == 0 && At<int32_t>(kMainMenu, 0x38) <= 0;
				if (sub == 0 || sub == 1)
					s.inputReady = (common && s.delay <= 0 && At<int32_t>(kMainMenu, 0x6B9C) == 1) ? 1 : 0;
				else if (sub == 2)
				{
					s.inputReady = common ? 1 : 0;
					// Pad assign: which controller id each side got (-1 none).
					s.cursor[2] = At<int32_t>(kMainMenu, 0x6C00);
					s.cursor[3] = At<int32_t>(kMainMenu, 0x6C04);
				}
				else
					s.inputReady = 0;
			}
			else if (scene == 6)
			{
				s.screen = Screen_CharSelect;
				int c = At<int32_t>(kEngine, 0x1688);
				if (c < 0 || c > 1)
					c = 0;
				const int mode = At<int32_t>(kCss, 0xAA8 + c * 4);
				const int p = At<int32_t>(kCss, 0xAB0 + c * 4);
				s.cursor[0] = mode;
				s.cursor[1] = p;
				s.cssAllDecided = At<int32_t>(kCss, 0xB28);
				s.cssTicks = At<int32_t>(kCss, 0xB64);
				const bool cssGate = s.gate && s.cssTicks >= 63 && s.cssAllDecided == 0 &&
					At<int32_t>(kCss, 0xB2C) == 0 && At<int32_t>(kCss, 0xD74) < 0 && (At<int32_t>(kCss, 0x954) & 2) == 0;
				bool ready = false;
				int phase = CssPhase_Unknown;
				if (s.cssAllDecided != 0)
					phase = CssPhase_Finishing;
				else if (p == 0 || p == 1)
				{
					s.cursor[2] = At<int32_t>(kCss, 0xA0C + p * 4);
					s.cursor[3] = At<int32_t>(kCss, 0xA14 + p * 4);
					s.cssColourPhase = At<int32_t>(kCss, 0x980 + p * 4);
					s.cssButtonStep = At<int32_t>(kCss, 0x9B0 + p * 4);
					s.cssPanelIsCpu = At<int32_t>(kCss, 0xD80 + p * 4);
					s.cssCursorX10 = (int32_t)(At<float>(kCss, 0x960 + p * 8) * 10.0f);
					s.cssCursorY10 = (int32_t)(At<float>(kCss, 0x964 + p * 8) * 10.0f);
					const int cooldown = At<int32_t>(kCss, 0xB3C + p * 4);
					s.delay = cooldown;
					if (mode == 1 && s.cssButtonStep == 0 && s.cssColourPhase == 0)
					{
						phase = CssPhase_Character;
						ready = cooldown <= 0 && At<int32_t>(kCss, 0x9A8 + p * 4) == 0;
					}
					else if (mode == 1 && s.cssColourPhase == 1)
					{
						phase = CssPhase_Colour;
						ready = cooldown <= 0 && At<int32_t>(kCss, 0x990 + p * 4) <= 0;
					}
					else if (mode == 1 && s.cssButtonStep == 1 && s.cssPanelIsCpu == 0)
					{
						phase = CssPhase_ButtonSettings;
						ready = cooldown <= 0 && At<int32_t>(kCss, 0xB44 + p * 4) == 0;
					}
					else if (mode == 1 && s.cssButtonStep == 1 && s.cssPanelIsCpu == 1)
						phase = CssPhase_CpuFinish;
				}
				if (mode == 2 || mode == 3)
				{
					phase = mode == 2 ? CssPhase_Stage : CssPhase_Music;
					const int cooldown = At<int32_t>(kCss, 0xB3C + c * 4);
					s.delay = cooldown;
					ready = cooldown <= 0;
				}
				s.sub = phase;
				s.inputReady = (cssGate && ready) ? 1 : 0;
			}
			else if (scene == 0xE)
			{
				s.screen = Screen_Versus;
				// The skip also needs the battle task loaded, which has no fixed address
				// (Menus.md Open questions); a press before that is dropped, so verify it.
				s.cursor[0] = At<int32_t>(kVersus, 8);    // skip pressed
				s.cursor[1] = At<int32_t>(kVersus, 0xC);  // done
				s.inputReady = (s.gate && s.cursor[0] == 0 && s.cursor[1] == 0) ? 1 : 0;
			}
			else if (scene == 0xF)
			{
				s.screen = Screen_Match;
				s.matchState = At<int32_t>(kMatchState);
				s.matchSub = At<int32_t>(kMatchState, 4);
				s.inputReady = (s.engineStep == 9 && s.matchState == 3) ? 1 : 0;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			s.screen = Screen_None;
			s.inputReady = -1;
		}
	}
}

namespace
{
	// Leave the main menu into the mode behind item `itemId` (2 training, 3 versus), the way the
	// menu itself does after the pad-assign confirm: category and item cursors, pad picks, then
	// sub-screen 0x13. Everything after that is the game's own leave path (MainMenu_StartMode).
	// Only while the menu is ready for input. Returns 1 done, 0 not ready yet, <0 error.
	int StartModeFromMenu(const SharedState& s, int itemId, int p1, int p2)
	{
		if (s.gameState != 0x1B)
			return -2;
		if (!(s.screen == Screen_MainMenuCategories || s.screen == Screen_MainMenuItems) || s.inputReady != 1)
			return 0;
		const int count = At<int32_t>(kMainMenu, 0x6B70);
		for (int k = 0; k < count && k < 16; ++k)
		{
			const uintptr_t cat = kMainMenu + (uintptr_t)k * 0x6B0;
			if (At<int32_t>(cat, 0x70) == 0)
				continue;
			const int items = At<int32_t>(cat, 0xB8);
			for (int i = 0; i < items && i < 64; ++i)
			{
				if (At<int32_t>(cat, 0xC0 + (uintptr_t)i * 0x44) != itemId)
					continue;
				int32_t* const mm = (int32_t*)(kMainMenu + g_rebase);
				*(int32_t*)(cat + g_rebase + 0xBC) = i;
				mm[0x6B74 / 4] = k;
				mm[0x6C08 / 4] = itemId == 3 ? 2 : 1;
				mm[0x6C00 / 4] = p1;
				mm[0x6C04 / 4] = p2;
				mm[0x6C0C / 4] = (p1 >= 0 ? 1 : 0) + (p2 >= 0 ? 1 : 0);
				mm[0x64 / 4] = 0x13;
				LOG(1, "[Automation] main menu -> item %d (category %d, P1 id %d, P2 id %d)\n", itemId, k, p1, p2);
				return 1;
			}
		}
		return -3;
	}

	typedef int(__stdcall* IsControllerConnectedFn)(int id);

	// P1 = the active controller id; for versus P2 = the other of ids 0/1 when it is connected
	// (the pad-assign screen only offers ids 0 and 1).
	void DefaultPads(int itemId, int* p1, int* p2)
	{
		*p1 = At<int32_t>(kEngine, 0x25F0);
		if (*p1 < 0 || *p1 > 1)
			*p1 = 0;
		*p2 = -1;
		if (itemId == 3)
		{
			const auto connected = (IsControllerConnectedFn)(0x0047F480 + g_rebase);
			const int other = *p1 == 0 ? 1 : 0;
			if (connected(other))
				*p2 = other;
		}
	}

	// Character select: put panel p's cursor on character `charId` (the point the game itself
	// recentres to, ((x+16)*2/3, (y+24)*2/3) from the portrait table); the game's hit-test then
	// picks the character. Only on the driven panel's character phase.
	int CssPointAt(const SharedState& s, int p, int charId)
	{
		if (s.screen != Screen_CharSelect)
			return -2;
		if (p < 0 || p > 1 || charId < 0 || charId > 40)
			return -1;
		if (s.cursor[1] != p || s.sub != CssPhase_Character)
			return 0;
		if (At<int32_t>(kCss, 0x20C + (uintptr_t)charId * 4) == 0)
			return -4;   // not selectable
		const float x = At<float>(kCss, 0xC + (uintptr_t)charId * 8);
		const float y = At<float>(kCss, 0x10 + (uintptr_t)charId * 8);
		*(float*)(kCss + g_rebase + 0x960 + p * 8) = (x + 16.0f) * 2.0f / 3.0f;
		*(float*)(kCss + g_rebase + 0x964 + p * 8) = (y + 24.0f) * 2.0f / 3.0f;
		return 1;
	}

	int CssSetColour(const SharedState& s, int p, int colour)
	{
		if (s.screen != Screen_CharSelect)
			return -2;
		if (p < 0 || p > 1 || colour < 0 || colour >= PaletteSlots::Count())
			return -1;
		if (s.cursor[1] != p || s.sub != CssPhase_Colour)
			return 0;
		*(int32_t*)(kCss + g_rebase + 0xA14 + p * 4) = colour;
		return 1;
	}


	typedef void(__cdecl* ModeSetupFn)();

	// BootInto direct: from the title (scene running, ready for input) straight to the character
	// select. The same three things the main menu does on its way out, minus loading the menu:
	// the pad picks it would leave in mm+0x6C00/+0x6C04, its mode setup (MainMenu_StartTraining
	// 0x0072CA20 or the versus one 0x0072CD00: mode, sides, players, training init), and scene
	// request 3 (Menus.md Teleport: builds the character select and keeps the mode).
	int DirectToCharSelect(int itemId)
	{
		int p1 = 0, p2 = -1;
		DefaultPads(itemId, &p1, &p2);
		int32_t* mm = (int32_t*)(kMainMenu + g_rebase);
		mm[0x6C00 / 4] = p1;
		mm[0x6C04 / 4] = p2;
		const auto setup = (ModeSetupFn)((itemId == 3 ? 0x0072CD00 : 0x0072CA20) + g_rebase);
		setup();
		*(int32_t*)(kEngine + g_rebase + 0x2558) = 3;
		LOG(1, "[Automation] title -> character select directly (item %d, P1 id %d, P2 id %d)\n", itemId, p1, p2);
		return 1;
	}

	// ---- Teleports (docs/Decompilation/Scenes.md "Teleport design") -------------------------
	// Every write and call below is what the game's own path does; the teleport only skips the
	// screens in between. Main thread, between ticks, from a running offline scene.

	typedef void(__fastcall* CssFinishToMatchFn)(void* scene);      // 0x00612530, ret
	typedef void(__stdcall* ResumeSaveKind3Fn)(int nextScene);      // 0x004A2BF0, ret 4
	typedef int(__thiscall* CharSelectableFn)(void* roster, int ch, int variant);  // 0x004769C0, ret 8

	enum TeleportState { Tp_Idle, Tp_WaitTeardown };
	TeleportState g_tpState = Tp_Idle;
	int g_tpScene = -1;
	uint32_t g_tpStartFrame = 0;

	bool RunningOffline(const SharedState& s)
	{
		// Running scene, no transition lock, not online (mode 0xF) and not in a ladder (mode 1)
		// or Abyss (0x10), whose scene choice lives in their own code.
		return s.engineStep == 9 && At<int32_t>(kEngine, 0x255C) == 0 &&
			s.gameMode != 0xF && s.gameMode != 1 && s.gameMode != 0x10;
	}

	// The mode setup the main menu runs on its way out (pad picks + MainMenu_StartTraining or
	// MainMenu_StartVersus): mode, controller ids, local side, human flags, cleared blocks/slots.
	void ModeSetup(int itemId, int p1, int p2)
	{
		int32_t* mm = (int32_t*)(kMainMenu + g_rebase);
		mm[0x6C00 / 4] = p1;
		mm[0x6C04 / 4] = p2;
		((ModeSetupFn)((itemId == 3 ? 0x0072CD00 : 0x0072CA20) + g_rebase))();
	}

	void ResolvePads(int itemId, int packed, int* p1, int* p2)
	{
		// packed: -1 = default (DefaultPads), else p1 | p2 << 8 with 0xFF = none.
		if (packed == -1)
		{
			DefaultPads(itemId, p1, p2);
			return;
		}
		*p1 = packed & 0xFF;
		*p2 = (packed >> 8) & 0xFF;
		if (*p1 == 0xFF) *p1 = -1;
		if (*p2 == 0xFF) *p2 = -1;
	}

	// The mod's own work that the character select's Init hooks would have done
	// (hooks_palette.cpp GetGameStateCharacterSelect / OnEnterCharSelectFuncEntry): reset the
	// palette index toggle, drop the Jukebox's scratch BGM. C++ objects, so outside the SEH frames.
	void ModSideCharSelectEntry()
	{
		GetMusicManager().ClearBgmForSceneExit();
		if (g_interfaces.pPaletteManager != nullptr)
			g_interfaces.pPaletteManager->OnCharacterSelect(g_interfaces.player1.GetPalHandle(), g_interfaces.player2.GetPalHandle());
		GetMusicManager().UnloadCustomBgm();
		CharSelectPalettes::OnLeaveCharacterSelect();
	}

	// Fills the static character-select object as the character select leaves it, then runs its
	// own Leave (CSS_FinishToMatch): player blocks, key config, slots, variant / stage / BGM roll,
	// play count, +0x110 = 0xE. Returns <0 when a pick is not allowed.
	int FillCssAndFinish(int p1Spec, int p2Spec, int stage)
	{
		const int specs[2] = { p1Spec, p2Spec };
		const auto selectable = (CharSelectableFn)(0x004769C0 + g_rebase);
		void* const roster = (void*)(0x00A651A0 + g_rebase);   // 0x00475300() returns it
		uint8_t* const css = (uint8_t*)(kCss + g_rebase);
		for (int side = 0; side < 2; ++side)
		{
			const int ch = specs[side] & 0xFF;
			const int colour = (specs[side] >> 8) & 0xFF;
			const int variant = At<int32_t>(kEngine, 0x118 + side * 0x710 + 4);
			if (ch > 40 || colour >= PaletteSlots::Count() || !selectable(roster, ch, variant))
				return -4;
		}
		uint32_t& flags = *(uint32_t*)(css + 0x954);
		flags = (flags & ~(0x20000u | 0x10000u | 0x40u)) | 0x8u;
		for (int side = 0; side < 2; ++side)
		{
			const int ch = specs[side] & 0xFF;
			const int colour = (specs[side] >> 8) & 0xFF;
			const int profile = (specs[side] >> 16) & 0xFF;   // 0 = default (1), 1/2 = A/B
			*(int32_t*)(css + 0xA0C + side * 4) = ch;
			*(int32_t*)(css + 0xA14 + side * 4) = colour;
			*(int32_t*)(css + 0xA2C + side * 4) = 0;
			*(int32_t*)(css + 0x1090 + (ch + side * 0x40) * 4) = 0;
			*(int32_t*)(css + 0x9B0 + side * 4) = 2;
			*(int32_t*)(css + 0xA1C + side * 4) = profile == 2 ? 2 : 1;
			*(int32_t*)(css + 0xA24 + side * 4) = 0;
		}
		// Stage and music panels "skipped": their tables only exist with the CSS scene up, and an
		// unopened music list reads -1. The pair defaults (random stage, pair BGM) apply instead.
		*(int32_t*)(css + 0x9C0) = 4;
		uint8_t dummyScene[0x40] = {};
		((CssFinishToMatchFn)(0x00612530 + g_rebase))(dummyScene);
		if (stage >= 0)
			*(int32_t*)(kEngine + g_rebase + 0x168C) = stage;
		return 1;
	}

	int TeleportToMatch(const SharedState& s, int itemId, int p1Spec, int p2Spec, int stage, int flags, int pads)
	{
		int p1 = 0, p2 = -1;
		ResolvePads(itemId, pads, &p1, &p2);
		ModeSetup(itemId, p1, p2);
		const int r = FillCssAndFinish(p1Spec, p2Spec, stage);
		if (r < 0)
			return r;
		const bool skipVs = (flags & 1) != 0;
		// Skipping the VS screen also skips its Init's resume save, which is what fires the mod's
		// palette-index hook; run it as the VS Init would (modes 5/6).
		if (skipVs)
			((ResumeSaveKind3Fn)(0x004A2BF0 + g_rebase))(0xE);
		*(int32_t*)(kEngine + g_rebase + 0x2558) = 0x10;   // teardown only (Scenes.md primitive A)
		g_tpScene = skipVs ? 0xF : 0xE;
		return 1;
	}

	// Returns 1 done (request issued / scene chosen), 0 still working, <0 error.
	int Teleport(const SharedState& s, const int32_t* args)
	{
		const int target = args[0];
		if (g_tpState == Tp_WaitTeardown)
		{
			if (At<int32_t>(kEngine, 0x2558) != 0)
				return g_frame - g_tpStartFrame > 900 ? -6 : 0;
			*(int32_t*)(kEngine + g_rebase + 0x110) = g_tpScene;
			g_tpState = Tp_Idle;
			LOG(1, "[Automation] teleport: scene 0x%X chosen after the teardown\n", g_tpScene);
			return 1;
		}
		if (!RunningOffline(s))
			return 0;
		int32_t& request = *(int32_t*)(kEngine + g_rebase + 0x2558);
		switch (target)
		{
		case Tp_MainMenu: request = 2; break;
		case Tp_TrainingCss:
		case Tp_VersusCss:
		{
			const int item = target == Tp_TrainingCss ? 2 : 3;
			int p1 = 0, p2 = -1;
			ResolvePads(item, args[5], &p1, &p2);
			ModeSetup(item, p1, p2);
			request = 3;
			break;
		}
		case Tp_ReplayTheater: request = 7; break;
		case Tp_Tutorial: request = 8; break;
		case Tp_StorySelect: request = 4; break;
		case Tp_TrainingMatch:
		case Tp_VersusMatch:
		{
			const int r = TeleportToMatch(s, target == Tp_TrainingMatch ? 2 : 3, args[1], args[2], args[3], args[4], args[5]);
			if (r < 0)
				return r;
			g_tpState = Tp_WaitTeardown;
			g_tpStartFrame = g_frame;
			LOG(1, "[Automation] teleport %d: P1 0x%X P2 0x%X stage %d flags %d, tearing down scene %d\n",
				target, args[1], args[2], args[3], args[4], s.gameState);
			return 0;
		}
		default: return -1;
		}
		LOG(1, "[Automation] teleport %d: scene request %d from scene %d\n", target, request, s.gameState);
		return 1;
	}

	// Test helper: round timer and HP, so a round ends by time-out with a chosen winner.
	int SetRound(const SharedState& s, const int32_t* args)
	{
		if (s.gameState != 0xF || s.engineStep != 9 || s.matchState != 3 || !g_gameVals.pMatchTimer)
			return 0;
		if (args[0] >= 0)
			*g_gameVals.pMatchTimer = args[0];
		Player* players[2] = { &g_interfaces.player1, &g_interfaces.player2 };
		for (int side = 0; side < 2; ++side)
		{
			CharData* data = players[side]->GetData();
			if (args[1 + side] >= 0 && data)
				data->currentHP = args[1 + side];
		}
		return 1;
	}

	int Poke(const int32_t* args)
	{
		const uintptr_t va = (uintptr_t)(uint32_t)args[0];
		if (va < 0x00400000 || va >= 0x02000000)
			return -1;
		void* p = (void*)(va + g_rebase);
		MEMORY_BASIC_INFORMATION mbi = {};
		if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
			!(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY)))
			return -3;
		*(int32_t*)p = args[1];
		LOG(1, "[Automation] poke 0x%08X = %d\n", (unsigned)va, args[1]);
		return 1;
	}

	// GAMESTEAM_VirtualKeyboard singleton (VA 0x00A64DB8, vtable 0x0089E09C): +4 open, +0x220 step
	// (0 waiting to show, 1 typing, 2 closing, 3 waiting for its input focus to come back), +0x14
	// the text (UTF-16). vtbl+4 opens it from a narrow initial string, as room chat does
	// (Task9_InLobby 0x004AB841: controller id, out buffer, max 0x1F, "", 0, 1).
	wchar_t g_textBoxOut[64];   // what the box hands back when it closes (its out buffer)
	int TextBox(const int32_t* args)
	{
		uint8_t* const vk = (uint8_t*)(0x00A64DB8 + g_rebase);
		if (*(uintptr_t*)vk != 0x0089E09C + g_rebase)
			return -2;
		const int32_t open = *(int32_t*)(vk + 4);
		if (args[0] == 1)
		{
			if (open)
				return -4;
			g_textBoxOut[0] = 0;
			using OpenFn = void(__thiscall*)(void*, int, wchar_t*, int, const char*, int, int);
			const OpenFn openFn = (*(OpenFn**)vk)[1];
			const int controller = At<int32_t>(0x00C929A0);
			openFn(vk, controller, g_textBoxOut, 0x1F, "", 0, 1);
			LOG(1, "[Automation] text box opened (controller id %d)\n", controller);
			return 1;
		}
		const char* focus = At<int32_t>(kFocusOverride) != 0
			? (const char*)(0x01463DDC + g_rebase)
			: (const char*)(0x01415A28 + g_rebase + (uintptr_t)(At<int32_t>(kFocusDepth) & 0xFF) * 0x20);
		char out[64] = {};
		for (int i = 0; i < 63 && g_textBoxOut[i]; ++i)
			out[i] = g_textBoxOut[i] < 0x80 ? (char)g_textBoxOut[i] : '?';
		LOG(1, "[Automation] text box: open %d, step %d, input focus \"%.31s\" (depth %d), sent text \"%s\"\n",
			open, *(int32_t*)(vk + 0x220), focus, At<int32_t>(kFocusDepth), out);
		return 1;
	}

	// "rescore" / "rescoreall" (replayai_package.txt): bots waiting for their Rescore, started one at a time
	// whenever the bot steps are idle (OnFrame -> TickRescoreQueue). Dev: every scorecard on the current rules.
	std::deque<std::pair<uint64_t, int>> g_rescoreQueue;
	void TickRescoreQueue()
	{
		if (g_rescoreQueue.empty() || BotPipeline::GetStatus().active)
			return;
		static unsigned long long s_lastTry = 0;
		if (GetTickCount64() - s_lastTry < 3000)
			return;   // let the last one's steps start (or finish writing) first
		s_lastTry = GetTickCount64();
		const auto next = g_rescoreQueue.front();
		g_rescoreQueue.pop_front();
		std::string why;
		const bool ok = BotPipeline::Rescore(next.first, next.second, why);
		LOG(1, "[Automation] rescore %llu_%d: %s%s (%zu left)\n", (unsigned long long)next.first, next.second, ok ? "started" : "not started: ",
			ok ? "" : why.c_str(), g_rescoreQueue.size());
	}

	// Cmd_ReplayAiBuild (kept out of RunCommand, whose __try cannot hold C++ objects).
	// Dev test of bot export / import without the file picker. The result is in the log.
	int RunReplayAiPackage()
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\replayai_package.txt").c_str(), L"rb") != 0 || !f)
			return -2;
		char line[600] = {};
		fgets(line, sizeof(line) - 1, f);
		fclose(f);
		std::string text(line);
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
			text.pop_back();
		std::string error;
		if (text.compare(0, 7, "export ") == 0)
		{
			unsigned long long steam = 0;
			int ch = -1, used = 0;
			if (sscanf_s(text.c_str() + 7, "%llu %d %n", &steam, &ch, &used) < 2)
				return -3;
			const bool ok = BotPackage::Export(steam, ch, text.substr(7 + used), error);
			LOG(1, "[Automation] bot export %s %s\n", ok ? "OK" : "FAILED:", error.c_str());
			return ok ? 1 : -4;
		}
		if (text == "rescoreall")
		{
			// every bot folder ReplayAI\Bots\<steamid>_<char> with a frames.bin
			WIN32_FIND_DATAW fd;
			const std::wstring root = GamePathW(L"BBCF_IM\\ReplayAI\\Bots\\");
			HANDLE h = FindFirstFileW((root + L"*").c_str(), &fd);
			if (h != INVALID_HANDLE_VALUE)
			{
				do
				{
					unsigned long long steam = 0;
					int ch = -1;
					if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && swscanf_s(fd.cFileName, L"%llu_%d", &steam, &ch) == 2 &&
						wcschr(fd.cFileName + wcslen(fd.cFileName) - 3, L'v') == nullptr &&
						GetFileAttributesW((root + fd.cFileName + L"\\frames.bin").c_str()) != INVALID_FILE_ATTRIBUTES)
						g_rescoreQueue.emplace_back(steam, ch);
				} while (FindNextFileW(h, &fd));
				FindClose(h);
			}
			LOG(1, "[Automation] rescore all: %zu bots queued\n", g_rescoreQueue.size());
			return 1;
		}
		if (text.compare(0, 8, "rescore ") == 0)
		{
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 8, "%llu %d", &steam, &ch) < 2)
				return -3;
			g_rescoreQueue.emplace_back(steam, ch);
			return 1;
		}
		if (text.compare(0, 6, "fight ") == 0)
		{
			// "fight <steamid> <char>": what the Fight button of the bot's card does.
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 6, "%llu %d", &steam, &ch) < 2)
				return -3;
			// A third field 1 loads it as the second bot (bot against bot).
			int bot = 0;
			sscanf_s(text.c_str() + 6, "%*llu %*d %d", &bot);
			BotRuntime::Use(steam, ch, 0, 0, false, bot == 1 ? 1 : 0);
			return 1;
		}
		if (text.compare(0, 6, "train ") == 0)
		{
			// "train <steamid> <char> gpu|cpu": the Train button; the tools are downloaded first
			// (that build) when they are not there. "train remove" deletes the tools.
			if (text.compare(6, 6, "cancel") == 0)
			{
				BotTrainer::Cancel();
				return 1;
			}
			if (text.compare(6, 6, "remove") == 0)
			{
				BotTrainer::Remove();
				return 1;
			}
			unsigned long long steam = 0;
			int ch = -1;
			char build[8] = {};
			if (sscanf_s(text.c_str() + 6, "%llu %d %7s", &steam, &ch, build, (unsigned)sizeof(build)) < 2)
				return -3;
			if (BotTrainer::GetStatus().installed)
				BotTrainer::Train(steam, ch);
			else
				BotTrainer::Install(strcmp(build, "cpu") != 0, steam, ch);
			return 1;
		}
		if (text.compare(0, 6, "build ") == 0)
		{
			// "build <bot key> <char> <replays> <date from> <date to> <opponent>": a player build
			// as the wizard starts it (dates yyyymmdd, 0 = open; opponent -1 = any), for experiments.
			unsigned long long steam = 0;
			int ch = -1, count = 0, from = 0, to = 0, opp = -1;
			if (sscanf_s(text.c_str() + 6, "%llu %d %d %d %d %d", &steam, &ch, &count, &from, &to, &opp) < 3)
				return -3;
			BotBuilder::Request request;
			request.steamId = steam;
			request.playerName = "experiment";
			request.character = ch;
			request.opponent = opp;
			request.replayCount = count;
			request.dateFrom = from;
			request.dateTo = to;
			const bool ok = BotBuilder::Start(request, error);
			LOG(1, "[Automation] bot build %llu_%d (%d replays, %d..%d, opponent %d): %s\n", steam, ch, count, from, to, opp, ok ? "started" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 5, "note ") == 0)
			return BotNotes::SaveNoteNow(text.c_str() + 5) ? 1 : -4;   // a bot-fight note, as Ctrl+C + Enter saves it
		if (text.compare(0, 6, "turbo ") == 0)
		{
			// "turbo <ms>": bot against bot faster than real time (ReplaySim::SetLiveTurboMs).
			ReplaySim::SetLiveTurboMs(atoi(text.c_str() + 6));
			return 1;
		}
		if (text.compare(0, 9, "rerecord ") == 0)
		{
			// "rerecord <bot key> <char>": the bot's replays recorded again at the current version,
			// then trained and tested (as its menu's "Record again" does).
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 9, "%llu %d", &steam, &ch) < 2)
				return -3;
			const bool ok = BotBuilder::StartRerecord(steam, ch, error);
			if (ok)
				BotPipeline::FollowBuild(steam, ch);
			LOG(1, "[Automation] record again %llu_%d: %s\n", steam, ch, ok ? "started" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 8, "makebot ") == 0)
		{
			// "makebot <steamid> <char> <folder> <opp:count,...>" (or opp=count): a new bot as the
			// wizard makes one with "every matchup" (BotBuilder::Request::perOpponent: count new
			// replays against each opponent), filed in <folder> ("-" = none), then trained, tested
			// and scored. Named after the player's usual name in the replays.
			unsigned long long steam = 0;
			int ch = -1;
			char folder[128] = {}, opps[1024] = {};
			if (sscanf_s(text.c_str() + 8, "%llu %d %127s %1023s", &steam, &ch, folder, (unsigned)sizeof(folder), opps, (unsigned)sizeof(opps)) < 4)
				return -3;
			BotBuilder::Request request;
			request.steamId = steam;
			request.character = ch;
			request.perOpponent.assign(40, 0);
			int total = 0;
			for (char* q = opps; *q; ++q)
				if (*q == '=')
					*q = ':';   // "opp=count" too: the control tool's steps are split on ':'
			for (const char* p = opps; *p; )
			{
				int c = -1, n = 0, used = 0;
				if (sscanf_s(p, "%d:%d%n", &c, &n, &used) < 2)
					break;
				if (c >= 0 && c < 40 && n > 0)
				{
					request.perOpponent[c] = n;
					total += n;
				}
				p += used;
				if (*p == ',')
					++p;
			}
			request.replayCount = total;
			const bool ok = total > 0 && BotBuilder::Start(request, error);
			if (ok)
			{
				if (strcmp(folder, "-") != 0)
					BotData::WriteCustom(steam, ch, L"Folder", utf8_to_utf16(folder));
				BotPipeline::FollowBuild(steam, ch);
			}
			LOG(1, "[Automation] make bot %llu_%d (%d replays, every matchup, folder %s): %s\n", steam, ch, total, folder,
				ok ? "started" : total <= 0 ? "no replays asked for" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 6, "retry ") == 0)
		{
			// "retry <bot key> <char>": the build window's "Try again" on a job that stopped.
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 6, "%llu %d", &steam, &ch) < 2)
				return -3;
			const bool ok = BotPipeline::Retry(steam, ch, error);
			LOG(1, "[Automation] try again %llu_%d: %s\n", steam, ch, ok ? "started" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 8, "rescore ") == 0)
		{
			// "rescore <bot key> <char>": the bot menu's "Rescore" (a new test and scorecard).
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 8, "%llu %d", &steam, &ch) < 2)
				return -3;
			const bool ok = BotPipeline::Rescore(steam, ch, error);
			LOG(1, "[Automation] rescore %llu_%d: %s\n", steam, ch, ok ? "started" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 8, "retrain ") == 0)
		{
			// "retrain <bot key> <char>": the bot menu's "Retrain and rescore" (a bot recorded
			// with an older version is recorded again first: BotPipeline::Retrain).
			unsigned long long steam = 0;
			int ch = -1;
			if (sscanf_s(text.c_str() + 8, "%llu %d", &steam, &ch) < 2)
				return -3;
			const bool ok = BotPipeline::Retrain(steam, ch, error);
			LOG(1, "[Automation] retrain %llu_%d: %s\n", steam, ch, ok ? "started" : error.c_str());
			return ok ? 1 : -4;
		}
		if (text.compare(0, 7, "import ") == 0)
		{
			BotPackage::Info info;
			const bool ok = BotPackage::Import(text.substr(7), info, error);
			LOG(1, "[Automation] bot import %s %s (%s, %llu_%d, %d replays)\n", ok ? "OK" : "FAILED:", error.c_str(),
				info.name.c_str(), (unsigned long long)info.steamId, info.character, info.replays);
			return ok ? 1 : -4;
		}
		return -3;
	}

	int OpenOverlayWindow(int type, int open)
	{
		WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
		IWindow* window = container ? container->GetWindow((WindowType_)type) : nullptr;
		if (!window)
			return -2;
#ifdef BBCF_DEV_TOOLS
		if (type == WindowType_ReplayAi && open == 8)
		{
			// Dev: bundle downloads of the names in BBCF_IM\replaydb_bundle_test.txt (ReplayDb::DownloadMany).
			std::thread([]() {
				std::vector<std::string> names;
				FILE* f = nullptr;
				if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\replaydb_bundle_test.txt").c_str(), L"rb") == 0 && f)
				{
					char line[128];
					while (fgets(line, sizeof(line), f))
					{
						std::string n = line;
						while (!n.empty() && (n.back() == '\n' || n.back() == '\r'))
							n.pop_back();
						if (!n.empty())
							names.push_back(n);
					}
					fclose(f);
				}
				const ULONGLONG t0 = GetTickCount64();
				std::vector<bool> done;
				const int have = ReplayDb::DownloadMany(names, done);
				LOG(1, "[ReplayAi] bundle test: %d of %zu in the cache, %llu ms\n", have, names.size(), GetTickCount64() - t0);
			}).detach();
			return 1;
		}
#endif
		if (type == WindowType_ReplayAi && open >= 6)
			static_cast<ReplayAiWindow*>(window)->DevShowBots(open == 7);   // 6 = the bot list, 7 = + the training question
		else if (type == WindowType_ReplayAi && open >= 2)
			// 2..5 = wizard step 1..4 with the test player chosen (and Ragna from step 3 on)
			static_cast<ReplayAiWindow*>(window)->DevOpenAt(76561198083330827ull, "Heythan", open >= 4 ? 0 : -1, open - 2);
		else if (open)
			window->Open();
		else
			window->Close();
		return 1;
	}

	int StartReplayAiEval()
	{
		std::string why;
		if (BotBuilder::StartEval(GamePathW(L"BBCF_IM\\replayai_eval.txt"), why))
			return 1;
		LOG(1, "[Automation] replay AI evaluation refused: %s\n", why.c_str());
		return -2;
	}

	// budgetMs < 0 keeps the builder's own turbo budget (args: budget, 1 = budget given).
	int StartReplayAiBuild(int budgetMs, int workers)
	{
		int result = -2;
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\replayai_build.txt").c_str(), L"rb") == 0 && f)
		{
			char line[256] = {};
			fgets(line, sizeof(line) - 1, f);
			fclose(f);
			unsigned long long steam = 0;
			int ch = -1, count = 0, used = 0;
			if (sscanf_s(line, "%llu %d %d %n", &steam, &ch, &count, &used) >= 3)
			{
				BotBuilder::Request req;
				req.steamId = steam;
				req.character = ch;
				req.replayCount = count;
				req.playerName = line + used;
				req.workers = workers;   // -1 = as many as the builder picks
				// "@<char> " in front of the name: only replays against that character.
				if (!req.playerName.empty() && req.playerName[0] == '@')
				{
					req.opponent = atoi(req.playerName.c_str() + 1);
					const size_t space = req.playerName.find(' ');
					req.playerName = space == std::string::npos ? "" : req.playerName.substr(space + 1);
				}
				while (!req.playerName.empty() && (req.playerName.back() == '\n' || req.playerName.back() == '\r'))
					req.playerName.pop_back();
				std::string why;
				const int keepBudget = BotBuilder::GetBudgetMs();
				if (budgetMs >= 0)
					BotBuilder::SetBudgetMs(budgetMs);
				const bool started = BotBuilder::Start(req, why);
				BotBuilder::SetBudgetMs(keepBudget);
				if (started)
					result = 1;
				else
					LOG(1, "[Automation] replay AI build refused: %s\n", why.c_str());
			}
		}
		return result;
	}

	void RunCommand(SharedState& s)
	{
		if (s.cmdSeq == s.ackSeq)
			return;
		int result = -1;
		__try
		{
			switch (s.cmd)
			{
			case Cmd_StartMode:
			{
				int p1 = s.cmdArgs[1], p2 = s.cmdArgs[2];
				if (p1 == -2)
					DefaultPads(s.cmdArgs[0], &p1, &p2);
				result = StartModeFromMenu(s, s.cmdArgs[0], p1, p2);
				break;
			}
			case Cmd_CssPointAt: result = CssPointAt(s, s.cmdArgs[0], s.cmdArgs[1]); break;
			case Cmd_CssSetColour: result = CssSetColour(s, s.cmdArgs[0], s.cmdArgs[1]); break;
			case Cmd_SetHurry: g_hurry = s.cmdArgs[0] != 0; result = 1; break;
			case Cmd_SetRound: result = SetRound(s, s.cmdArgs); break;
			case Cmd_Poke: result = Poke(s.cmdArgs); break;
			case Cmd_TextBox: result = TextBox(s.cmdArgs); break;
			case Cmd_TextWidth: result = CaretTextGuard_MeasureSample(s.cmdArgs[0]); break;
			case Cmd_LongNameCopy: result = LongNameCopyGuard_RunSample(s.cmdArgs[0], s.cmdArgs[1] == 1); break;
			case Cmd_ReplayAiPackage: result = RunReplayAiPackage(); break;
			case Cmd_ReplayAiEval: result = StartReplayAiEval(); break;
			case Cmd_OpenWindow: result = OpenOverlayWindow(s.cmdArgs[0], s.cmdArgs[1]); break;
			case Cmd_ReplayAiBuild:
				// args: budget ms, 1 = budget given, worker copies (0 = the builder's choice)
				result = StartReplayAiBuild(s.cmdArgs[1] == 1 ? s.cmdArgs[0] : -1, s.cmdArgs[2] > 0 ? s.cmdArgs[2] : -1);
				break;
			case Cmd_ReplaySim:
				ReplaySim::SetBudgetMs(s.cmdArgs[0]);
				if (s.cmdArgs[1] >= 0)
					ReplaySim::SetTrace(s.cmdArgs[1] != 0);
				if (s.cmdArgs[2] >= 0)
					ReplaySim::SetAllPhases(s.cmdArgs[2] != 0);
				result = 1;
				break;
			case Cmd_Teleport:
				if (s.cmdArgs[0] == Tp_TrainingMatch || s.cmdArgs[0] == Tp_VersusMatch)
				{
					if (g_tpState == Tp_Idle && RunningOffline(s))
					{
						// The mod's own character-select entry work (palette index, Jukebox BGM),
						// once, before the game-side teleport starts.
						ModSideCharSelectEntry();
					}
				}
				result = Teleport(s, s.cmdArgs);
				break;
			default: result = -1; break;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			result = -5;
		}
		if (result == 0)
			return;   // not ready yet: retried next frame
		s.ackResult = result;
		MemoryBarrier();
		s.ackSeq = s.cmdSeq;
	}

	SharedState g_localState;   // the same computation for BootInto when automation is off

	// Hurry: zero the countdowns that only make the player wait, between two game ticks (main
	// thread, from EndScene), never the ones that carry state. docs/Decompilation/Menus.md:
	// - main menu: +0x10 settle delay, +0x38 leave countdown (the scene leaves when it runs out);
	// - CSS: +0xB64 ticks-since-start gate (input from 63), +0xB3C[0..1] input cooldowns,
	//   +0x990[0..1] colour decide animation (the colour is committed when it reaches 0, so it is
	//   cut to 1, not 0), +0xB30 frames since all decided (fade starts at 70).
	void Hurry(int scene)
	{
		// Never online: both games run the same menus and intros frame by frame, and one side
		// cutting them alone desynced every match from its first check (frame 90, mid-intro).
		if (g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Online)
			return;
		__try
		{
			if (scene == 0x1B)
			{
				int32_t* mm = (int32_t*)(kMainMenu + g_rebase);
				if (mm[0x10 / 4] > 0) mm[0x10 / 4] = 0;
				if (mm[0x38 / 4] > 1) mm[0x38 / 4] = 1;
			}
			else if (scene == 6)
			{
				uint8_t* css = (uint8_t*)(kCss + g_rebase);
				int32_t& ticks = *(int32_t*)(css + 0xB64);
				if (ticks < 63) ticks = 63;
				for (int i = 0; i < 2; ++i)
				{
					int32_t& cooldown = *(int32_t*)(css + 0xB3C + i * 4);
					if (cooldown > 0) cooldown = 0;
					int32_t& decide = *(int32_t*)(css + 0x990 + i * 4);
					if (decide > 1) decide = 1;
				}
				if (*(int32_t*)(css + 0xB28) != 0)
				{
					int32_t& since = *(int32_t*)(css + 0xB30);
					if (since < 69) since = 69;
				}
			}
			else if (scene == 0xF && !(g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater))
			{
				// Versus character intros, the game's own Start-skip without its fade
				// (Scenes.md "Target 3"; shared with the OfflineSkipIntros setting). Never in a
				// replay: there the intros run for as long as they did in the real match, and
				// cutting them makes the inputs pressed during them count (Replay AI builds
				// lost a quarter of their replays to this, the Ghost Bots development notes).
				OfflineMode::SkipVersusIntros(g_rebase);
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}
}

void OnFrame()
{
#ifndef BBCF_DEV_TOOLS
	return;
#endif
	TestCopyHiddenTick();      // TestLink copy: stays hidden (the game shows its window again by itself)
	if (!g_shared && (g_bootInto < 2 || g_bootIntoMenuDone))
		return;
	if (!g_rebase)
	{
		const uintptr_t base = (uintptr_t)GetBbcfBaseAdress();
		if (!base)
			return;
		g_rebase = base - 0x400000;
	}
	++g_frame;
	TickRescoreQueue();
	BotFarm::HeadlessTick();   // automation.flag headless=1: keep the window hidden (the game shows it again by itself)
	SharedState& s = g_shared ? *g_shared : g_localState;
	s.gameMode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;
	s.gameState = g_gameVals.pGameState ? *g_gameVals.pGameState : -1;
	const bool bootFresh = g_bootState >= 0 && g_frame - g_bootSeenFrame <= 2;
	s.bootState = bootFresh ? g_bootState : -1;
	s.bootFrames = bootFresh ? g_bootFrames : -1;
	s.matchTimer = (s.gameState == 15 && g_gameVals.pMatchTimer) ? *g_gameVals.pMatchTimer : -1;
	PublishScreens(s);
	s.activeId = -1;
	__try { s.activeId = At<int32_t>(kEngine, 0x25F0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
	// BootInto 2/3, direct: from the title's first ready frame.
	if (g_bootInto >= 2 && g_bootDirect && !g_bootIntoMenuDone && s.screen == Screen_Title && s.inputReady == 1)
	{
		g_bootIntoMenuDone = true;
		__try { DirectToCharSelect(g_bootInto == 2 ? 2 : 3); }
		__except (EXCEPTION_EXECUTE_HANDLER) { LOG(1, "[Automation] direct boot faulted\n"); }
	}
	// BootInto 2/3 via the main menu: leave it into the character select the first time it is ready.
	if (g_bootInto >= 2 && !g_bootDirect && !g_bootIntoMenuDone && s.gameState == 0x1B)
	{
		const int item = g_bootInto == 2 ? 2 : 3;
		int p1 = 0, p2 = -1;
		int result = -5;
		__try
		{
			DefaultPads(item, &p1, &p2);
			result = StartModeFromMenu(s, item, p1, p2);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {}
		if (result != 0)
		{
			g_bootIntoMenuDone = true;
			if (result < 0)
				LOG(1, "[Automation] boot into %d: could not leave the main menu (%d)\n", g_bootInto, result);
		}
	}
	// Timeline for profiling runs: every scene, step and screen change, with the frame number.
	if (g_shared)
	{
		static int lastPhase = -2, lastMatchSub = -2;
		if (s.matchState != lastPhase || s.matchSub != lastMatchSub)
		{
			LOG(1, "[Automation] frame %u: match phase %d sub %d\n", g_frame, s.matchState, s.matchSub);
			lastPhase = s.matchState; lastMatchSub = s.matchSub;
		}
		static int lastScene = -2, lastStep = -2, lastScreen = -2, lastSub = -2, lastReady = -2;
		if (s.gameState != lastScene || s.engineStep != lastStep || s.screen != lastScreen || s.sub != lastSub ||
			s.inputReady != lastReady)
		{
			LOG(1, "[Automation] frame %u: scene %d step %d screen %d sub %d ready %d\n", g_frame, s.gameState,
				s.engineStep, s.screen, s.sub, s.inputReady);
			lastScene = s.gameState; lastStep = s.engineStep; lastScreen = s.screen; lastSub = s.sub;
			lastReady = s.inputReady;
		}
	}
	if (g_shared)
		RunCommand(s);
	if (g_shared && g_hurry)
		Hurry(s.gameState);
	if (g_testVsRounds > 0)
	{
		typedef char* (__cdecl* GetOptionDataFn)();
		if (char* opt = ((GetOptionDataFn)(GetBbcfBaseAdress() + ADDR_GetOptionData))())
			*(int*)(opt + 0x1C) = g_testVsRounds - 1;
	}
	s.hurry = g_hurry ? 1 : 0;
	s.tickMs = GetTickCount();
	// Frame last, after a barrier: a reader that sees the new frame number sees this frame's
	// fields.
	MemoryBarrier();
	s.frame = g_frame;
}
}
