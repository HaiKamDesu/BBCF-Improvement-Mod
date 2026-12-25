#pragma once
#include <cstdint>

// Test automation support: lets a script drive the game as fast as it can safely go.
// Off for players. On only when the automation tool (bbcfctl) asked for it, by writing
// BBCF_IM\automation.flag in the game folder with an expiry time, or by the environment
// variable BBCF_IM_AUTOMATION=1. A flag left behind expires on its own, so a forgotten file can
// never change a normal session.
//
// While on:
// - the boot sequence jumps from its first state straight to the title (no ESRB, logos or
//   opening movie; see docs/Decompilation/Menus.md "Boot");
// - every rendered frame publishes the state below through the shared memory block
//   "Local\BBCF_IM_Automation", so the script knows exactly where the game is and can press on
//   the first frame a screen will act on it.
namespace Automation
{
	bool Enabled();

	// Byte-checked game patches, applied once at hook time. Nothing is patched when off.
	void InstallGamePatches();

	// Once per rendered frame (D3D EndScene, main thread), before the overlay draws.
	void OnFrame();

	// Shared memory layout, version 1. Little-endian int32 fields at fixed offsets; readers
	// check magic and version and must ignore fields past what they know. -1 = unknown.
#pragma pack(push, 4)
	struct SharedState
	{
		uint32_t magic;          // 0x00 'BBAU' = 0x55414242
		uint32_t version;        // 0x04 1
		uint32_t size;           // 0x08 sizeof(SharedState)
		uint32_t writerPid;      // 0x0C
		uint32_t frame;          // 0x10 rendered frames since the DLL loaded (EndScene count)
		uint32_t tickMs;         // 0x14 GetTickCount() when this frame was published
		int32_t gameMode;        // 0x18 scene object +0x108
		int32_t gameState;       // 0x1C scene object +0x10C (scene id)
		int32_t bootState;       // 0x20 boot state machine state (0 ESRB, 1/2 logos, 3 title,
		                         //      4 movie, 7 attract), -1 when the boot scene is not running
		int32_t bootFrames;      // 0x24 frames the boot machine has spent in bootState
		int32_t matchTimer;      // 0x28 match timer while in a match, else -1
		int32_t screen;          // 0x2C menu screen id (Automation::Screen), 0 = not mapped
		int32_t inputReady;      // 0x30 1 = a press read this frame is acted on, 0 = not, -1 unknown
		int32_t cursor[4];       // 0x34 screen-specific cursor fields (see Screen)
		// Raw inputs to inputReady, published so a script (and a person) can see why a screen is
		// not ready. Offsets are docs/Decompilation/Menus.md "Automation contract".
		int32_t engineStep;      // 0x44 engine+0x2600 scene step (9 = running)
		int32_t sub;             // 0x48 screen sub-state (main menu +0x64; CSS phase, see Screen)
		int32_t delay;           // 0x4C the countdown that gates input on this screen (<= 0 acts)
		int32_t gate;            // 0x50 common gate: step 9, focus "", engine+0x106 bit 0 clear
		int32_t cssColourPhase;  // 0x54 css+0x980[p]
		int32_t cssButtonStep;   // 0x58 css+0x9B0[p]
		int32_t cssPanelIsCpu;   // 0x5C css+0xD80[p]
		int32_t cssAllDecided;   // 0x60 css+0xB28
		int32_t cssTicks;        // 0x64 css+0xB64 (input from 63)
		int32_t netUiArmed;      // 0x68 network task +0x1C
		int32_t netScreen;       // 0x6C network task +0xD8 (0 = offline main menu)
		int32_t cssCursorX10;    // 0x70 css cursor X of the driven panel, x10
		int32_t cssCursorY10;    // 0x74 css cursor Y, x10
		int32_t matchState;      // 0x78 battle match state (3 = fight), -1 outside a match
		int32_t focusEmpty;      // 0x7C input-focus name stack top is "" (no message window)
		// 0x80: command channel. The tool writes cmd and cmdArgs, then bumps cmdSeq; the mod runs
		// it on the game thread between frames (retrying while the screen is not ready) and
		// answers with ackResult, then ackSeq = cmdSeq. See Command.
		uint32_t cmdSeq;         // 0x80
		int32_t cmd;             // 0x84
		int32_t cmdArgs[6];      // 0x88
		uint32_t ackSeq;         // 0xA0 = cmdSeq once the command ran
		int32_t ackResult;       // 0xA4 1 done, -1 bad arguments, -2 wrong screen, -3 not found,
		                         //      -4 not allowed (character not selectable), -5 fault
		int32_t activeId;        // 0xA8 engine+0x25F0, the controller id the menus listen to
		int32_t hurry;           // 0xAC 1 while hurry mode is on (see Cmd_SetHurry)
		int32_t matchSub;        // 0xB0 battle match sub-phase (ms+0x34), -1 outside a match
		int32_t reserved2[19];   // 0xB4 .. 0xFF
	};
#pragma pack(pop)
	static_assert(sizeof(SharedState) == 0x100, "automation shared state is 256 bytes");

	// SharedState::screen. cursor[] and sub per screen:
	//   Title       cursor unused
	//   MainMenu*   cursor0 category index, cursor1 category id, cursor2 item index, cursor3 item id;
	//               sub = mm+0x64 (0 categories, 1 items, 2 pad assign, 0x13 leaving);
	//               on pad assign cursor2/cursor3 = controller id given to P1/P2 (-1 none)
	//   CharSelect  cursor0 controller mode (1 char/colour, 2 stage, 3 music, 6 done), cursor1
	//               panel it drives, cursor2 character id on that panel, cursor3 colour;
	//               sub = CssPhase
	//   Versus      cursor0 skip pressed, cursor1 done. The skip is dropped until the battle has
	//               loaded (no fixed address to test), so press until cursor0 == 1.
	enum Screen
	{
		Screen_None = 0,
		Screen_Title = 1,
		Screen_MainMenuCategories = 2,
		Screen_MainMenuItems = 3,
		Screen_MainMenuPadAssign = 4,
		Screen_MainMenuLeaving = 5,
		Screen_MainMenuOther = 6,
		Screen_CharSelect = 10,
		Screen_Versus = 11,
		Screen_Match = 12,
	};
	// SharedState::cmd
	enum Command
	{
		// args: itemId (2 training, 3 versus), P1 controller id, P2 id (-1 none). P1 = -2 means
		// "default": the active id, and for versus the other of 0/1 when connected. Runs when the
		// main menu is ready; same fields the menu's own pad-assign confirm leaves behind.
		Cmd_StartMode = 1,
		// args: panel (0/1), character id (CharIndex). Puts that panel's cursor on the portrait;
		// the game's hit-test picks it (verify cursor2). Character phase of the driven panel only.
		Cmd_CssPointAt = 2,
		// args: panel, colour 0..23. Colour phase of the driven panel only; confirm with a press.
		Cmd_CssSetColour = 3,
		// args: 1 on / 0 off. Hurry: menus keep every phase and still need every press, but the
		// waits between presses (settle delays, input cooldowns, decide animations, the CSS
		// start gate and finish pause) are cut, and the versus character intros are skipped the
		// way Start skips them (without the fade). Also "hurry=1" in automation.flag.
		Cmd_SetHurry = 4,
		// args: TeleportTarget, then for the match targets: P1 spec, P2 spec (character | colour << 8
		// | button profile << 16, profile 0 default / 1 A / 2 B), stage (-1 = the pair's random
		// stage), flags (1 = skip the VS screen), pads (-1 default, else P1 id | P2 id << 8, 0xFF
		// none). Only from a running offline scene (not online, ladders or Abyss).
		// docs/Decompilation/Scenes.md "Teleport design".
		Cmd_Teleport = 5,
		// args: timer frames, P1 HP, P2 HP (-1 = keep). Live round only. Test helper: a timer of
		// 1 ends the round by time-out, won by the side with more HP.
		Cmd_SetRound = 6,
		// args: game VA (as in BBCF.exe, rebased by the mod), int32 value. Test helper: writes one
		// committed, writable game dword (e.g. 0x00A5A5DC = 0 hides the game's FPS counter for a
		// clean screenshot). -3 when the address is not writable game memory.
		Cmd_Poke = 7,
		// args: milliseconds per frame for extra replay ticks (0 off), trace (1 on, 0 off, -1 keep),
		// phases (1 every match phase, 0 fight only, -1 keep).
		// Experimental replay simulation turbo, src/Game/ReplayAi/ReplaySim.h. Also "replaysim=MS"
		// and "replaytrace=1" in automation.flag.
		Cmd_ReplaySim = 8,
		// no args. Starts a replay-AI bot build (BotBuilder::Start) from BBCF_IM\replayai_build.txt:
		// "<steamid> <character> <replay count> <player name>". 1 started, -2 refused (reason logged).
		Cmd_ReplayAiBuild = 9,
		Cmd_ReplayAiPackage = 10,  // dev: BBCF_IM\replayai_package.txt "export <steamid> <char> <path>" or "import <path>" (BotPackage)
		Cmd_OpenWindow = 12,       // dev: args WindowType_ index, 1 open / 0 close (UI screenshots without clicking through the menu)
		Cmd_ReplayAiEval = 11,     // dev: plays the evaluation plan BBCF_IM\replayai_eval.txt (BotEval), log in replayai_eval.txt.out.csv
		// args: 1 opens the game's own text box (GAMESTEAM_VirtualKeyboard, the one lobby chat and
		// names use) through its open function, the way room chat opens it; 0 logs its state (open,
		// step, input focus, text). Test helper for keyboard input while the box is open: -4 when
		// it is already open, -2 when the box does not exist yet.
		Cmd_TextBox = 13,
		// dev: arg sample index (-1 = all) - measures sample names with a '^' byte through the game's
		// own text layout (CaretTextGuard), result in DEBUG.txt. Unfixed, a bad sample asserts.
		Cmd_TextWidth = 14,
		// dev: args sample index (-1 = all), vanilla (1 = the game's own strncpy_s: a long sample
		// fast-fails the game, the bug). Runs sample Steam names through the lobby name copy at
		// 0x0046B8D4 (LongNameCopyGuard), result in DEBUG.txt.
		Cmd_LongNameCopy = 15,
	};

	enum TeleportTarget
	{
		Tp_MainMenu = 1,        // scene request 2
		Tp_TrainingCss = 2,     // training mode setup + request 3
		Tp_VersusCss = 3,       // versus mode setup + request 3
		Tp_TrainingMatch = 4,   // no character select: CSS_FinishToMatch on the static CSS object,
		Tp_VersusMatch = 5,     //   teardown request, then the VS scene (or the battle with flag 1)
		Tp_ReplayTheater = 6,   // request 7
		Tp_Tutorial = 7,        // request 8
		Tp_StorySelect = 8,     // request 4
	};

	enum CssPhase
	{
		CssPhase_Unknown = 0,
		CssPhase_Character = 1,
		CssPhase_Colour = 2,
		CssPhase_ButtonSettings = 3,
		CssPhase_CpuFinish = 4,
		CssPhase_Stage = 5,
		CssPhase_Music = 6,
		CssPhase_Finishing = 7,
	};
}
