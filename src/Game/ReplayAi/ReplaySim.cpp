#include <intrin.h>
#include "ReplaySim.h"
#include "BotRuntime.h"
#include "TickProfiler.h"
#include "Game/FrameStallWatchdog.h"

#include "Core/interfaces.h"
#include "Core/Settings.h"
#include "Hooks/hooks_battle_input.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/CharData.h"
#include "Game/GhidraDefs.h"
#include "Game/gamestates.h"

#include <Windows.h>
#include <detours.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>

namespace ReplaySim
{
namespace
{
	// Battle_FrameTick 0x0056B1F0: thiscall(scene, int present), ret 4. present = 0 is the
	// game's own fast-forward tick (no presentation side work).
	using FrameTickFn = void(__thiscall*)(void* scene, int present);

	FrameTickFn g_frameTick = nullptr;

	volatile bool g_allPhases = true;
	int g_introPhase = -1;      // the match phase LogIntro last saw
	unsigned g_phaseTicks[8] = {};   // ticks of this replay by match phase (7 = other), for Report
	bool g_noSound = false;     // no sound cues but voices during a build (see CuePlayRedirect)
	bool g_noMatrix = false;    // no sprite node matrices in extra ticks (see MatrixRedirect)
	int g_introCameraLength = -1;   // SetIntroCameraLength: the stage intro's length to run
	bool g_introTicks = false;  // extra ticks in the character intros too (see CanRunExtraTick)
	char* g_base = nullptr;
	volatile int g_budgetMs = 0;
	volatile int g_liveTurboMs = 0;   // SetLiveTurboMs: bot against bot at more than real speed (dev)
	unsigned g_liveExtraTicks = 0;
	volatile bool g_trace = false;
	void (*g_tickObserver)() = nullptr;
	void (*g_startObserver)() = nullptr;   // a replay battle is about to run its first tick
	void (*g_preTick)() = nullptr;         // after every tick of a replay battle, observer included
	// Round in which the simulation stopped following the recording (0 = in sync). Rounds
	// before it were verified at their end (see CheckDesync).
	int g_desyncRound = 0;
	// Offline bot-match playback (ReplayReadRedirect): the playback frame of round 1 that reads the file's frame 0 (-1: not
	// reached yet), and whether the replay playing is a marked offline bot match (its round 1 runs that much longer)
	int g_pbOffset = -1;
	bool g_pbMarked = false;
	int g_checkRound = 0;        // round the checks below are tracking
	bool g_odChecked = false;    // its round-start Overdrive check ran
	bool g_wasFighting = false;
	int g_lastFightRound = 0;    // round of the last fight-phase tick
	int g_lastRoundWinner = -1;  // 0 P1, 1 P2: who was ahead when the last fight ended
	bool g_ignoreBattle = false; // the builder left this battle: it is not a replay any more
	// The sprite-matrix guard (MatrixRedirect) stays on until the replay's battle scene is torn
	// down, not just until the replay ends: a node left with no animation frames is still drawn on
	// the frames after the builder leaves the battle (12-06: one replay crashed every time).
	bool g_matrixGuard = false;

	// Statistics, reset when a replay starts.
	bool g_inReplay = false;
	unsigned g_totalTicks = 0;
	unsigned g_extraTicks = 0;
	double g_extraSeconds = 0.0;
	unsigned g_frames = 0;
	ULONGLONG g_startMs = 0;
	ULONGLONG g_lastReportMs = 0;
	int g_lastRound = -1;

	FILE* g_traceFile = nullptr;
	int g_traceIndex = 0;

	LARGE_INTEGER g_qpf = {};

	// The replay manager singleton (FUN_0069D2E0) and its fields.
	char* ReplayManager() { return g_base + ADDR_ReplayManagerSingleton; }
	int* IntroCamera() { return (int*)(g_base + 0x0123A9D8 - 0x00400000); }   // the static battle camera
	int PlaybackState() { return *(int*)(ReplayManager() + OFFSET_ReplayManager_PlaybackState); }
	int PlaybackFrame() { return *(int*)(ReplayManager() + OFFSET_ReplayManager_PlaybackFrame); }
	int Round() { return *(int*)(g_base + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber); }

	// Length in frames of the current round, from the replay data (FUN_0069D2D0 = manager + 8).
	int RoundLength(int round)
	{
		if (round < 1 || round > 5)
			return -1;
		return *(int*)(ReplayManager() + 8 + OFFSET_ReplayData_RoundLength + (round - 1) * REPLAY_ROUND_RECORD_SIZE);
	}

	// Replay theater with the battle scene up (game state 15).
	bool InReplayBattle()
	{
		return g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater &&
			g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch;
	}

	// The game's own fast-forward guard (0x0056B0AC..0x0056B0F2), plus "this is replay theater".
	bool CanRunExtraTick()
	{
		if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_ReplayTheater)
			return false;
		// Transport mode: 0 playing, 1 paused, 2 the game's own fast forward, 3 other.
		const int transport = PlaybackState();
		if (transport != 0 && transport != 2)
			return false;
		// Never in phases 0/1 (character intros, story event). MatchPhase_Intro sub 1 asks whether
		// the intro animation (0x0055C910) still runs; that animation advances only in the present
		// pass extra ticks skip, so ticking through it took the skip branch (sub 3) and shifted
		// the round-1 fight start by 8 frames (2026-11-12 phase trace). Every later phase (round
		// call, fight, round end, next round) matched normal playback tick for tick. Extra ticks
		// with present = 1 instead crashed the draw path (BBCF+0x4170A, null+0x260 write).
		// In a replay phase 0 lasts 2 ticks, so this costs nothing.
		const int phase = g_gameVals.pMatchState ? *g_gameVals.pMatchState : -1;
		// Nor once the match is over (phase 7): only the scene's exit is left.
		// The character intros (phase 0) too (BBCF_IM\ReplayAI\slowintros.txt: not). The
		// 2026-11-12 trace above ran while the control tool still cut every intro (its "hurry"
		// wrote sub 1 -> 3 on rendered frames, removed 2026-11-13), and the game's own fast
		// forward (FUN_0056AFF0) ticks with present = 0 in any phase.
		if ((phase < 2 && !(phase == 0 && g_introTicks)) || phase >= 7)
			return false;
		if (!g_allPhases && phase != MatchState_Fight)
			return false;
		// The game's own guard: stop 10 frames before the round's recorded input runs out. In
		// versus replays the round end and round result phases (4, 5) run past the recorded
		// length with no inputs to read (round 2 of a 2026-11-12 test: length 2549, round over at
		// 3214), so the guard only applies up to the end of the fight.
		if (phase >= 4 || g_desyncRound)
			return true;   // a desynced replay is worthless: get it over with
		const int length = RoundLength(Round());
		return length > 0 && PlaybackFrame() < length - 10;
	}

	void CloseTrace()
	{
		if (g_traceFile)
		{
			fclose(g_traceFile);
			g_traceFile = nullptr;
		}
	}

	void OpenTrace()
	{
		CloseTrace();
		wchar_t name[96];
		swprintf_s(name, L"BBCF_IM\\ReplaySimTrace_%d_%s.csv", ++g_traceIndex, g_budgetMs > 0 ? L"turbo" : L"normal");
		const std::wstring path = GamePathW(name);
		if (_wfopen_s(&g_traceFile, path.c_str(), L"wb") != 0)
			g_traceFile = nullptr;
		if (g_traceFile)
			fputs("round,frame,phase,sub,p1x,p1y,p1hp,p1action,p2x,p2y,p2hp,p2action\n", g_traceFile);
	}

	void TraceTick()
	{
		if (!g_traceFile)
			return;
		const CharData* p1 = g_interfaces.player1.IsCharDataNullPtr() ? nullptr : g_interfaces.player1.GetData();
		const CharData* p2 = g_interfaces.player2.IsCharDataNullPtr() ? nullptr : g_interfaces.player2.GetData();
		if (!p1 || !p2)
			return;
		const int* phase = (const int*)(g_base + ADDR_MatchPhase);
		fprintf(g_traceFile, "%d,%d,%d,%d,%d,%d,%d,%.32s,%d,%d,%d,%.32s\n", Round(), PlaybackFrame(), phase[0], phase[1],
			p1->position_x, p1->position_y, p1->currentHP, p1->currentAction,
			p2->position_x, p2->position_y, p2->currentHP, p2->currentAction);
	}

	void Report(const char* why)
	{
		const ULONGLONG elapsed = GetTickCount64() - g_startMs;
		const double gameSeconds = g_totalTicks / 60.0;
		LOG(1, "[ReplaySim] %s: budget %d ms, %u ticks (%u extra) in %u frames, %.1f s wall, %.1f s game = %.1fx, "
			"extra tick avg %.3f ms, round %d frame %d; ticks by phase 0:%u 2:%u 3:%u 4:%u 5:%u 6:%u other:%u\n",
			why, g_budgetMs, g_totalTicks, g_extraTicks, g_frames, elapsed / 1000.0, gameSeconds,
			elapsed ? gameSeconds / (elapsed / 1000.0) : 0.0,
			g_extraTicks ? g_extraSeconds * 1000.0 / g_extraTicks : 0.0, Round(), PlaybackFrame(),
			g_phaseTicks[0], g_phaseTicks[2], g_phaseTicks[3], g_phaseTicks[4], g_phaseTicks[5], g_phaseTicks[6], g_phaseTicks[1] + g_phaseTicks[7]);
	}

	int g_skipMask = 0;   // bit 0 the task pass, bit 1 the node pass (see PatchPass)
	bool g_poolFullLogged = false;   // once per session: a tick filled the matrix pool (see FrameTickRedirect)
	bool g_commandsFullLogged = false;   // the same for the render command queue
	volatile long g_extraTick = 0;
	bool g_leanTicks = false;   // SetLeanTicks: a bot build is running

	void OnReplayStart()
	{
		// What a bot build leaves out of its fast-forward (the Ghost Bots development notes "Recording speed, pushed
		// further"), each byte-identical on 1,200 bench replays; a file in BBCF_IM\ReplayAI turns
		// one back on, to compare: allsound.txt, matrices.txt, slowintros.txt.
		auto off = [](const wchar_t* name) {
			return GetFileAttributesW(GamePathW(std::wstring(L"BBCF_IM\\ReplayAI\\") + name).c_str()) != INVALID_FILE_ATTRIBUTES;
		};
		g_noSound = g_leanTicks && !off(L"allsound.txt");
		g_noMatrix = g_leanTicks && !off(L"matrices.txt");
		g_inReplay = true;
		g_matrixGuard = true;
		g_introPhase = -1;
		TickProfiler::StartIfAsked(&g_extraTick);
		g_introTicks = g_leanTicks && !off(L"slowintros.txt");
		g_skipMask = g_leanTicks && GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\noskip.txt").c_str()) == INVALID_FILE_ATTRIBUTES ? 3 : 0;
		g_totalTicks = g_extraTicks = g_frames = 0;
		memset(g_phaseTicks, 0, sizeof(g_phaseTicks));
		g_extraSeconds = 0.0;
		g_startMs = g_lastReportMs = GetTickCount64();
		g_lastRound = -1;
		g_desyncRound = 0;
		g_checkRound = 0;
		g_odChecked = false;
		g_wasFighting = false;
		g_lastFightRound = 0;
		g_lastRoundWinner = -1;
		if (g_trace)
			OpenTrace();
		LOG(1, "[ReplaySim] replay started, budget %d ms, trace %s\n", g_budgetMs, g_traceFile ? "on" : "off");
	}

	void OnReplayEnd()
	{
		Report("replay ended");
		g_inReplay = false;
		CloseTrace();
	}

	// Per-round record of the replay header (manager + 8 + 0x480 + (round - 1) * 0xA0): +8 is the
	// round length in frames (intro to the round change), +0x20 / +0x24 are P1's and P2's
	// Overdrive meter at the round's start, which carries over from the round before.
	const int* RoundRecord(int round)
	{
		if (round < 1 || round > 5)
			return nullptr;
		return (const int*)(ReplayManager() + 8 + OFFSET_ReplayData_RoundLength - 8 + (round - 1) * REPLAY_ROUND_RECORD_SIZE);
	}

	void MarkDesync(int round, const char* why, int a, int b)
	{
		if (g_desyncRound)
			return;
		g_desyncRound = round > 0 ? round : 1;
		LOG(1, "[ReplaySim] DESYNC in round %d: %s (%d vs %d)\n", g_desyncRound, why, a, b);
	}

	// Checks the simulation against the recording at the points the file pins down:
	// - the fight cannot run past the recorded round (the inputs end there);
	// - from round 2 on, both Overdrive meters at the start of the fight equal the recorded
	//   ones (the meter carries over, so this verifies how the round before went).
	// What follows a KO (win pose, HUD, an online match's sync between rounds) is not
	// simulated the same way, so the frame a round ends on is not checked. The last round
	// has no next round to verify it: the builder compares the match result instead
	// (LastRoundWinner).
	// The intro's length (diagnostic for a battle reused across stages): the stage's intro camera
	// path is the static battle camera at 0x0123A9D8, its +0x100 the path's last key (frames) and
	// +0xFC the frames played; an unskipped intro ends at max(path, the character intros).
	void LogIntro()
	{
		const int phase = g_gameVals.pMatchState ? *g_gameVals.pMatchState : -1;
		if (phase == g_introPhase)
			return;
		if (Round() == 1 && g_introPhase == 0 && phase >= 2)
		{
			const int* cam = IntroCamera();
			const int stage = *(const int*)(ReplayManager() + OFFSET_ReplayManager_ReplayBuffer + 0x3A0);
			LOG(1, "[ReplaySim] intro over: stage %d, frame %d, camera path %d, played %d, flags %08X\n", stage, PlaybackFrame(), cam[0x100 / 4], cam[0xFC / 4], cam[0xD4 / 4]);
		}
		g_introPhase = phase;
	}

	void CheckDesync()
	{
		LogIntro();
		if (g_desyncRound)
			return;
		const int round = Round();
		if (round != g_checkRound)
		{
			g_checkRound = round;
			g_odChecked = false;
		}
		const bool fighting = g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_Fight;
		const bool sides = !g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
		if (g_wasFighting && !fighting && sides)
		{
			const int hp1 = g_interfaces.player1.GetData()->currentHP;
			const int hp2 = g_interfaces.player2.GetData()->currentHP;
			g_lastRoundWinner = hp1 == hp2 ? -1 : (hp1 > hp2 ? 0 : 1);
		}
		g_wasFighting = fighting;
		if (!fighting)
			return;
		g_lastFightRound = round;

		const int frame = PlaybackFrame();
		int length = RoundLength(round);
		if (round == 1 && g_pbMarked && g_pbOffset > 0 && length > 0)
			length += g_pbOffset;   // an offline bot match: round 1 is read from g_pbOffset on
		if (length <= 0 || frame > length)
		{
			MarkDesync(round, "the fight outlived the recorded round", frame, length);
			return;
		}
		if (!g_odChecked && round >= 2 && sides)
		{
			g_odChecked = true;
			const int* rec = RoundRecord(round);
			const int od1 = g_interfaces.player1.GetData()->overdriveMeter;
			const int od2 = g_interfaces.player2.GetData()->overdriveMeter;
			if (rec && rec[8] != od1)
				MarkDesync(round - 1, "P1 Overdrive at the next round's start differs from the recording", od1, rec[8]);
			else if (rec && rec[9] != od2)
				MarkDesync(round - 1, "P2 Overdrive at the next round's start differs from the recording", od2, rec[9]);
		}
	}

	void RunTick(void* scene, int present)
	{
		// A battle loaded on another stage (BotBuilder::PlayStage) runs the real stage's intro camera path
		// length, which is what ends an intro nobody skipped (the camera's +0x100, set from the
		// stage at the battle's setup; bit 0x10 of +0xD4 while the path plays).
		if (g_introCameraLength > 0 && Round() == 1 && g_gameVals.pMatchState && *g_gameVals.pMatchState == 0)
		{
			int* cam = IntroCamera();
			if (cam[0xD4 / 4] & 0x10)
				cam[0x100 / 4] = g_introCameraLength;
		}
		g_frameTick(scene, present);
		++g_totalTicks;
		{
			const int phase = g_gameVals.pMatchState ? *g_gameVals.pMatchState : 7;
			++g_phaseTicks[phase >= 0 && phase < 7 ? phase : 7];
		}
		CheckDesync();
		if (g_traceFile)
			TraceTick();
		if (g_tickObserver)
			g_tickObserver();
		if (g_preTick)
			g_preTick();
	}

	// Replaces the call at 0x0056B155. fastcall(ecx, edx, stack) with callee cleanup matches the
	// original thiscall(scene, present), ret 4.
	unsigned g_battleTicks = 0;   // every battle tick, live or replay (RecTrace)
	unsigned g_renderedFrames = 0;   // every rendered frame (OnRenderedFrame, RecTrace)
	// The saved-match fix (RecordBotMatches): armed by the game's save call after a recorded bot match, done in
	// OnRenderedFrame once the new replay file is written
	bool g_botMatchRecorded = false;   // the recorder sampled round 1 of a bot match in this battle
	FILETIME g_botMatchStart = {};     // when it did: the saved file is the first one written after this
	int g_botMatchPad = -1;            // the round 1 pad measured live; -1 = unknown (the file is then left as it is)
	bool g_fixPending = false;
	ULONGLONG g_fixSince = 0, g_fixLastScan = 0;
	ULONGLONG g_lastTickMs = 0;
	void __fastcall FrameTickRedirect(void* scene, void* /*edx*/, int present)
	{
		++g_battleTicks;
		if (Settings::settingsIni.recordBotMatches)
		{
			const ULONGLONG now = GetTickCount64();
			if (now - g_lastTickMs > 500)
				LOG(1, "[RecTrace] battle ticks resume at tick %u\n", g_battleTicks);
			g_lastTickMs = now;
		}
		const bool replay = InReplayBattle() && !g_ignoreBattle;
		if (replay && !g_inReplay)
		{
			OnReplayStart();
			if (g_startObserver)
				g_startObserver();
		}
		else if (!replay && g_inReplay)
			OnReplayEnd();

		// Every tick of this frame starts from the matrix pool cursor the frame started with,
		// as the one tick of a normal frame does (ADDR_MatrixPool): without it the extra ticks
		// kept taking slots until the pool ran out and the game wrote in front of it
		// (BBCF+0x1091A, the rare crash in builds and tests).
		int* const pool = (int*)(g_base + ADDR_MatrixPool);
		const bool poolReady = (*(unsigned*)(g_base + ADDR_MatrixPoolGuard) & 1) != 0 && pool[0] != 0;
		const int cursor0 = poolReady ? pool[2] : 0;
		// The same for the render command queue (0x00A135D4: base, capacity, used; written by
		// FUN_0040C4A0, which drops a command that does not fit, replayed by FUN_0043EF40 when the
		// frame is drawn). Every tick queues commands, the four render-state ones of
		// Battle_FrameTick's prelude among them; hundreds of extra ticks in one frame filled it,
		// the drawn tick's own set-up commands were dropped and its draw commands ran without a
		// render context: BBCF+0x3F4B9 (write at 0x18) and +0x46786 (write at 0x32C), App+0x10
		// null (2026-11-20, with cheaper extra ticks). Extra ticks are never drawn, so what they
		// queue is never needed.
		int* const commands = (int*)(g_base + 0x006135D4);
		const bool commandsReady = (*(const unsigned*)(g_base + 0x006135E4) & 1) != 0 && commands[0] != 0;
		const int commandCursor0 = commandsReady ? commands[2] : 0;
		auto resetPool = [&]() {
			if (commandsReady)
			{
				if (commands[2] >= commands[1] - commands[1] / 10 && !g_commandsFullLogged)
				{
					g_commandsFullLogged = true;
					LOG(1, "[ReplaySim] the render command queue was nearly full after a fast-forward tick (%d of %d bytes): it is reset between ticks now\n", commands[2], commands[1]);
				}
				commands[2] = commandCursor0;
			}
			if (!poolReady)
				return;
			if (pool[2] >= pool[1] - pool[1] / 10 && !g_poolFullLogged)
			{
				g_poolFullLogged = true;
				LOG(1, "[ReplaySim] the matrix pool was nearly full after a fast-forward tick (%d of %d used): it is reset between ticks now\n", pool[2], pool[1]);
			}
			pool[2] = cursor0;
		};

		if (!replay)
		{
			// Bot against bot at more than real speed (dev tests, SetLiveTurboMs): extra ticks
			// that draw nothing, each followed by the bots' decisions as a normal tick is - only
			// while bots drive both sides of an offline match, from the round call to the round
			// result (never the intro phases, as for replays).
			const int live = g_liveTurboMs;
			const int phase = g_gameVals.pMatchState ? *g_gameVals.pMatchState : -1;
			const int mode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;
			if (live > 0 && phase >= 2 && phase < 7 && (mode == GameMode_Versus || mode == GameMode_Training) &&
				BotRuntime::GetStatus(0).state == BotRuntime::State_Playing && BotRuntime::GetStatus(1).state == BotRuntime::State_Playing)
			{
				LARGE_INTEGER start, now;
				QueryPerformanceCounter(&start);
				const LONGLONG limit = g_qpf.QuadPart * live / 1000;
				for (int i = 0; i < 200; ++i)
				{
					g_frameTick(scene, 0);
					BotRuntime::AfterTick();
					resetPool();
					++g_liveExtraTicks;
					const int p = g_gameVals.pMatchState ? *g_gameVals.pMatchState : -1;
					QueryPerformanceCounter(&now);
					if (p < 2 || p >= 7 || now.QuadPart - start.QuadPart >= limit)
						break;
				}
			}
			g_frameTick(scene, present);
			BotRuntime::AfterTick();   // a replay-trained bot driving the training dummy
			return;
		}

		++g_frames;
		const int budget = g_budgetMs;
		if (budget > 0)
		{
			LARGE_INTEGER start, now;
			QueryPerformanceCounter(&start);
			const LONGLONG limit = g_qpf.QuadPart * budget / 1000;
			for (int i = 0; i < 2000 && CanRunExtraTick(); ++i)
			{
				g_extraTick = 1;
				RunTick(scene, 0);
				g_extraTick = 0;
				resetPool();
				++g_extraTicks;
				QueryPerformanceCounter(&now);
				if (now.QuadPart - start.QuadPart >= limit)
					break;
			}
			QueryPerformanceCounter(&now);
			g_extraSeconds += (double)(now.QuadPart - start.QuadPart) / g_qpf.QuadPart;
		}
		RunTick(scene, present);

		const int round = Round();
		if (round != g_lastRound)
		{
			if (g_lastRound != -1)
				Report("round change");
			g_lastRound = round;
		}
		const ULONGLONG nowMs = GetTickCount64();
		if (nowMs - g_lastReportMs >= 5000)
		{
			g_lastReportMs = nowMs;
			Report("progress");
		}
	}

	// ---- the two presentation passes at the end of a battle tick --------------------------
	// Battle_FrameTick ends its simulation part with
	//   0056B539  call 006424A0   thiscall(holder, 0), ret 4: the task list every scene runs
	//                             (HUD widget tree with its matrices, sound objects)
	//   0056B53E  call 004B2DA0   cdecl(): the 3D node list (world matrices)
	// 28.5% and 15.7% of a fast-forward tick, and nothing the simulation reads: a bot build
	// (SetLeanTicks) leaves them out of the fast-forward ticks of the fight phase. The
	// frame's last tick, the one that is drawn, always runs them. 700 of 700 recordings
	// byte-identical with every copy running, the tick 0.47 -> 0.29 ms (the Ghost Bots development notes).
	// BBCF_IM\ReplayAI\noskip.txt turns it off.
	using TaskPassFn = void(__thiscall*)(void* holder, int arg);
	using NodePassFn = void(__cdecl*)();
	TaskPassFn g_taskPass = nullptr;
	NodePassFn g_nodePass = nullptr;
	bool SkipPassNow(int bit)
	{
		// Only the fight: outside it the task pass also drives the match's phases (with it left out
		// of the intro and the round call, every intro ran until the desync check gave up,
		// 2026-11-20); the crashes seen there first were the render command queue overflow.
		return (g_skipMask & bit) && g_extraTick && g_inReplay &&
			g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_Fight;
	}
	void __fastcall TaskPassRedirect(void* holder, void* /*edx*/, int arg)
	{
		if (!SkipPassNow(1))
			g_taskPass(holder, arg);
	}
	void __cdecl NodePassRedirect()
	{
		if (!SkipPassNow(2))
			g_nodePass();
	}
	bool PatchPass(uintptr_t siteRva, uintptr_t targetRva, void* redirect)
	{
		unsigned char* const call = (unsigned char*)(g_base + siteRva);
		if (IsBadReadPtr(call, 5) || call[0] != 0xE8)
			return false;
		int32_t rel = 0;
		memcpy(&rel, call + 1, 4);
		if ((uintptr_t)call + 5 + rel != (uintptr_t)g_base + targetRva)
			return false;
		const int32_t newRel = (int32_t)((uintptr_t)redirect - ((uintptr_t)call + 5));
		DWORD oldProtect = 0;
		if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		memcpy(call + 1, &newRel, 4);
		VirtualProtect(call + 1, 4, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), call, 5);
		return true;
	}

	// RecordBotMatches (2026-12-09, Kam: offline notes against a bot had no replay to check them in). The game's replay
	// recorder - arm (0x69C150), per-frame sample (0x69DB60), "recording versus" test (0x69DA40, also used by the input
	// write: same packed word, zero on frame 0), round handling (0x69D3E0 x2) and the save at match end (Battle_FrameTick)
	// - runs only when Engine_BothSidesHuman (0x47F5D0) says both seats are human. Those six calls only come here:
	// with one human seat and a Ghost Bot playing, the recorder runs; the bot's word is the one the input hook left in
	// the side's input object, so the replay plays the bot's inputs. Every other caller of 0x47F5D0 is untouched.
	typedef bool(__fastcall* BothSidesHumanFn)(int engine);
	BothSidesHumanFn g_bothSidesHuman = nullptr;
	int g_recCpuSide = -1;   // the seat that is not human while a bot match is being recorded (-1 = none)
	// Trace (2026-12-12): each redirected call site's answer, logged when it changes - the saved bot matches start ~838
	// frames into the round (a played-back file needs those frames padded in front), so something refuses the arm early on
	int __fastcall RecorderBothSidesHumanInner(int engine);
	struct RecTraceSite { uintptr_t ret = 0; int last = -2; };
	RecTraceSite g_recTrace[8];
	void RecTrace(uintptr_t ret, int result, int s0, int s1, bool a0, bool a1, int h0, int h1)
	{
		if (!Settings::settingsIni.recordBotMatches)
			return;
		RecTraceSite* site = nullptr;
		for (RecTraceSite& t : g_recTrace)
			if (t.ret == ret || t.ret == 0) { site = &t; break; }
		if (!site || site->last == result)
			return;
		site->ret = ret;
		site->last = result;
		LOG(1, "[RecTrace] site %08X -> %d (driven %d / %d, active %d / %d, seats %d / %d, recorder frame %d round %d, tick %u)\n",
			(unsigned)(ret - (uintptr_t)g_base), result, s0, s1, (int)a0, (int)a1, h0, h1,
			g_base ? *(int*)(g_base + 0x011C0348) : -1, g_base ? *(int*)(g_base + 0x011C034C) : -1, g_battleTicks);
	}
	int __fastcall RecorderBothSidesHuman(int engine)
	{
		const uintptr_t ret = (uintptr_t)_ReturnAddress();
		const int result = RecorderBothSidesHumanInner(engine);
		// the game's save at match end (Battle_FrameTick 0x56B5F6, the call returning to 0x56B5FB): fix the file it writes
		if (result && g_botMatchRecorded && ret - (uintptr_t)g_base == 0x16B5FB && !g_fixPending)
		{
			g_fixPending = true;
			g_fixSince = GetTickCount64();
			LOG(1, "[ReplaySim] bot match saved: fixing the replay once it is written (pad %d)\n", g_botMatchPad);
		}
		if (engine)
			RecTrace(ret, result, BotRuntime::DrivenSide(0), BotRuntime::DrivenSide(1), BotRuntime::Active(0), BotRuntime::Active(1),
				*(int*)(engine + 0x118), *(int*)(engine + 0x828));
		return result;
	}
	int __fastcall RecorderBothSidesHumanInner(int engine)
	{
		if (Settings::settingsIni.recordBotMatches && engine)
		{
			// one bot driving one side, the other seat a human (two bots = a test: not recorded)
			const int s0 = BotRuntime::DrivenSide(0), s1 = BotRuntime::DrivenSide(1);
			const bool h0 = *(int*)(engine + 0x118) == 1, h1 = *(int*)(engine + 0x828) == 1;
			// before it plays (the recorder arms at the match start) the bot's side is the seat that is not human
			const int side = (s0 >= 0) != (s1 >= 0) ? (s0 >= 0 ? s0 : s1)
				: (s0 < 0 && s1 < 0 && (BotRuntime::Active(0) != BotRuntime::Active(1)) && h0 != h1) ? (h0 ? 1 : 0) : -1;
			if (side >= 0 && h0 != h1)
			{
				if (g_recCpuSide != side)
					LOG(1, "[ReplaySim] bot match recorder on: the bot drives P%d (seat blocks %d / %d human)\n", side + 1, *(int*)(engine + 0x118), *(int*)(engine + 0x828));
				g_recCpuSide = side;
				return 1;
			}
		}
		if (g_recCpuSide >= 0)
			LOG(1, "[ReplaySim] bot match recorder off: bots driving %d / %d, active %d / %d, recorder frame %d round %d\n",
				BotRuntime::DrivenSide(0), BotRuntime::DrivenSide(1), (int)BotRuntime::Active(0), (int)BotRuntime::Active(1),
				g_base ? *(int*)(g_base + 0x011C0348) : -1, g_base ? *(int*)(g_base + 0x011C034C) : -1);
		g_recCpuSide = -1;
		return g_bothSidesHuman(engine) ? 1 : 0;
	}
	// The sampler (0x69DB60, called at 0x56B4D1 with ECX = the recorder) copies each side's input object word, but the
	// CPU seat's word is not the one the bot played (measured: a saved bot match played back with the bot standing
	// still). After it runs, the CPU seat's slot gets the word the input hook applied on the last tick - the same
	// tick the game's own sample of a human seat comes from (the sample runs before this tick's input write).
	typedef void(__fastcall* SampleFn)(int rec);
	SampleFn g_sample = nullptr;
	void __fastcall RecorderSampleInput(int rec)
	{
		g_sample(rec);
		if (g_recCpuSide < 0 || !rec || !Settings::settingsIni.recordBotMatches)
			return;
		const int round = *(int*)(rec + 0x64EDC);
		const unsigned frame = *(unsigned*)(rec + 0x64ED8);
		if (frame == 1)
		{
			LOG(1, "[RecTrace] first sample of round %d (recorder frame 1) at tick %u, rendered frame %u\n", round, g_battleTicks, g_renderedFrames);
			if (round == 0)
			{
				g_botMatchRecorded = true;
				GetSystemTimeAsFileTime(&g_botMatchStart);
			}
		}
		// frame - 1 == 0 is the chunk's zero word, which the save writes as the separator in front of the side's chunk:
		// overwriting it with the bot's word (round 2 on, where the bot is mid-action on frame 1) merged both sides' round
		// into one chunk (2026-12-12: replay_botmatch11's round 2, 5537 frames, the phantom round 3 at match end)
		if (frame <= 1 || frame - 1 >= 0x3840u || round < 0 || round >= 6)
			return;
		*(uint16_t*)(rec + 0x8D4 + ((g_recCpuSide + round * 2) * 0x3840 + (frame - 1)) * 2) = GetLastAppliedBattleInputPacked((uint32_t)g_recCpuSide);
	}

	// Offline bot-match replays (2026-12-12). The recorder only starts at the round call (match phase 2, ~310 frames before
	// the fight): live, the character intros run outside the battle tick. Playback reads its inputs from the first intro
	// frame, so everything came out early. For a listed offline match (see below), round 1 is read from the playback frame
	// where the match phase first reaches the round call: neutral before it. Rounds 2+ line up already.
	// The saved file is not changed (the game checksums a replay over its whole decoded form, and Replay Theater checks it): a
	// recorded match is listed instead, by its header date (file 0x20, six uint32: unique per match, kept by every copy of it),
	// in ReplayAI\OfflineBotMatches.txt.
	constexpr int kRecHeader = 8;                       // the recorder object holds the file header 8 bytes in
	std::wstring OfflineListPath() { return GamePathW(L"BBCF_IM\\ReplayAI\\OfflineBotMatches.txt"); }
	std::string DateKey(const uint32_t* d)
	{
		char buf[96];
		sprintf_s(buf, "%u %u %u %u %u %u", d[0], d[1], d[2], d[3], d[4], d[5]);
		return buf;
	}
	bool IsListedOfflineMatch(const uint32_t* date)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, OfflineListPath().c_str(), L"r") != 0 || !f)
			return false;
		const std::string key = DateKey(date);
		char line[256];
		bool found = false;
		while (!found && fgets(line, sizeof(line), f))
		{
			std::string l(line);
			while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
			found = l.compare(0, key.size(), key) == 0 && (l.size() == key.size() || l[key.size()] == '\t');
		}
		fclose(f);
		return found;
	}
	typedef uint16_t(__fastcall* ReplayReadFn)(int rec, int edx, int side);
	ReplayReadFn g_replayRead = nullptr;
	uint32_t g_pbKey[6] = {};    // the loaded replay (its header date), to know when the offset is a new file's
	uint16_t __fastcall ReplayReadRedirect(int rec, int edx, int side)
	{
		const uint16_t original = g_replayRead(rec, edx, side);   // keeps its per-side bookkeeping
		if (!rec)
			return original;
		// a new replay: is it a listed offline bot match? (read once per replay, by its header date)
		if (memcmp(g_pbKey, (void*)(rec + kRecHeader + 0x20), sizeof(g_pbKey)) != 0)
		{
			memcpy(g_pbKey, (void*)(rec + kRecHeader + 0x20), sizeof(g_pbKey));
			g_pbOffset = -1;
			g_pbMarked = IsListedOfflineMatch(g_pbKey);
			if (g_pbMarked)
				LOG(1, "[ReplaySim] offline bot-match replay (listed): round 1 will be lined up at the round call\n");
		}
		if (!g_pbMarked || *(int*)(rec + 0x64EDC) != 0)
			return original;
		const int frame = *(int*)(rec + 0x64ED8);
		if (g_pbOffset < 0)
		{
			if (*(int*)(g_base + ADDR_MatchPhase) < 2)
				return 5;   // still in the intro: the recorder was not running yet
			g_pbOffset = frame;
			LOG(1, "[ReplaySim] offline bot-match replay: round 1 starts reading at playback frame %d\n", frame);
		}
		const int at = frame - g_pbOffset;
		const int length = *(int*)(rec + 0x490);   // round 1's recorded frames (the header's round length)
		if (at < 0 || at >= length || at >= 0x3840)
			return 5;
		return *(uint16_t*)(rec + 0x8D4 + (side * 0x3840 + at) * 2);
	}

	bool PatchCall()
	{
		unsigned char* const call = (unsigned char*)(g_base + ADDR_BattleUpdate_FrameTickCall);
		// cmp dword ptr ds:[A5BD08h],0 / mov ecx,edi / je / call 004E55E0 / jmp / push 1, then the call.
		if (IsBadReadPtr(call - 2, 7) || call[-2] != 0x6A || call[-1] != 0x01 || call[0] != 0xE8)
			return false;
		int32_t rel = 0;
		memcpy(&rel, call + 1, 4);
		if ((uintptr_t)call + 5 + rel != (uintptr_t)g_frameTick)
			return false;
		const int32_t newRel = (int32_t)((uintptr_t)&FrameTickRedirect - ((uintptr_t)call + 5));
		DWORD oldProtect = 0;
		if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		memcpy(call + 1, &newRel, 4);
		VirtualProtect(call + 1, 4, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), call, 5);
		return true;
	}
}

namespace
{
	// The game's draw pass (0x00447860, case 0 of the draw-list walker 0x004492B0) looks a
	// resource up by the index a draw command carries (0x00409910) and calls through the
	// object in that slot without checking it is there:
	//   004481C4 call 0x409910 / 004481C9 mov ecx,[eax+4] / 004481CC push [esi+28h] / 004481CF mov edx,[ecx]
	// At the game's own pace the object always exists by the time something draws it. With
	// frames run back to back during a replay's intro (a build's unpaced intro frames) a
	// command can come a frame early: [eax+4] is still null, and the game dies at 0x004481CF
	// (seen three times, 2026-11-13). The patch skips that one draw command, as the function
	// itself does for commands without the 0x20000 flag (the branch to 0x004482FE).
	constexpr uintptr_t kDrawLookupSite = 0x000481C9;      // mov ecx,[eax+4] / push [esi+28h]: 6 bytes
	constexpr uintptr_t kDrawLookupResume = 0x000481CF;
	constexpr uintptr_t kDrawLookupSkip = 0x000482FE;
	uintptr_t g_drawResume = 0, g_drawSkip = 0;
	volatile long g_drawSkipped = 0;

	void __declspec(naked) DrawLookupGuard()
	{
		__asm
		{
			test eax, eax
			jz skip
			mov ecx, [eax + 4]
			test ecx, ecx
			jz skip
			push dword ptr [esi + 0x28]
			jmp [g_drawResume]
		skip:
			lock inc dword ptr [g_drawSkipped]
			jmp [g_drawSkip]
		}
	}

	bool PatchDrawLookup()
	{
		unsigned char* const site = (unsigned char*)(g_base + kDrawLookupSite);
		static const unsigned char expected[8] = { 0x8B, 0x48, 0x04, 0xFF, 0x76, 0x28, 0x8B, 0x11 };
		if (IsBadReadPtr(site, 8) || memcmp(site, expected, 8) != 0)
			return false;
		g_drawResume = (uintptr_t)g_base + kDrawLookupResume;
		g_drawSkip = (uintptr_t)g_base + kDrawLookupSkip;
		DWORD oldProtect = 0;
		if (!VirtualProtect(site, 6, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		const int32_t rel = (int32_t)((uintptr_t)&DrawLookupGuard - ((uintptr_t)site + 5));
		site[0] = 0xE9;
		memcpy(site + 1, &rel, 4);
		site[5] = 0x90;
		VirtualProtect(site, 6, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), site, 6);
		return true;
	}
}

long DrawCommandsSkipped() { return g_drawSkipped; }

bool BotMatchFixPending() { return g_fixPending; }
bool RecordingBotMatch() { return g_recCpuSide >= 0 || g_botMatchRecorded; }

bool PadBotMatchReplay(const std::wstring& path, int pad)
{
	constexpr size_t kSize = 0x10000, kInputs = 0x8D0, kRound1Length = 0x488;
	if (pad <= 0 || pad > 0xFFFF)
		return false;
	std::vector<unsigned char> in(kSize), out(kSize, 0);
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		return false;
	const size_t got = fread(in.data(), 1, kSize, f);
	fclose(f);
	if (got != kSize || memcmp(in.data() + 0x10, "\x01\0\0\0", 4) != 0)
		return false;
	memcpy(out.data(), in.data(), kInputs);
	size_t o = kInputs;
	auto put = [&](uint16_t word, uint16_t count) {
		if (o + 4 > kSize) return false;
		memcpy(&out[o], &word, 2); memcpy(&out[o + 2], &count, 2); o += 4; return true;
	};
	// (word, count) runs; a (0, 1|2) run ends a chunk; (0, 0) ends the data. Chunks 0 and 1 are round 1's two sides.
	int chunk = 0;
	bool padded[2] = {};
	for (size_t i = kInputs; i + 4 <= kSize; i += 4)
	{
		uint16_t word, count;
		memcpy(&word, &in[i], 2); memcpy(&count, &in[i + 2], 2);
		if (word == 0 && count == 0)
			break;
		const bool sep = word == 0 && (count == 1 || count == 2);
		if (!sep && chunk < 2 && !padded[chunk])
		{
			if (!put(5, (uint16_t)pad)) return false;
			padded[chunk] = true;
		}
		if (!put(word, count)) return false;
		if (sep) ++chunk;
	}
	if (!padded[0] || !padded[1])
		return false;
	uint32_t len1 = 0;
	memcpy(&len1, &out[kRound1Length], 4);
	len1 += (uint32_t)pad;
	memcpy(&out[kRound1Length], &len1, 4);
	if (_wfopen_s(&f, path.c_str(), L"r+b") != 0 || !f)
		return false;
	const bool ok = fwrite(out.data(), 1, kSize, f) == kSize;
	fclose(f);
	return ok;
}

void OnRenderedFrame(int gameState)
{
	++g_renderedFrames;
	if (g_fixPending && GetTickCount64() - g_fixLastScan >= 500)
	{
		g_fixLastScan = GetTickCount64();
		// the first replayNN.dat written after the recorded match started, once it has been still for a second
		WIN32_FIND_DATAW fd;
		const std::wstring dir = GamePathW(L"Save\\Replay\\");
		HANDLE h = FindFirstFileW((dir + L"replay*.dat").c_str(), &fd);
		std::wstring newest;
		FILETIME newestTime = g_botMatchStart;
		if (h != INVALID_HANDLE_VALUE)
		{
			do
				if (CompareFileTime(&fd.ftLastWriteTime, &newestTime) > 0) { newestTime = fd.ftLastWriteTime; newest = fd.cFileName; }
			while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		FILETIME now;
		GetSystemTimeAsFileTime(&now);
		const ULONGLONG age = (((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime) - (((ULONGLONG)newestTime.dwHighDateTime << 32) | newestTime.dwLowDateTime);
		if (!newest.empty() && age >= 10000000ULL)   // 1 s in 100 ns units
		{
			{
				// list it (the file stays as the game saved it): playback lines its round 1 up (ReplayReadRedirect)
				bool ok = false;
				uint32_t date[6] = {};
				FILE* f = nullptr;
				if (_wfopen_s(&f, (dir + newest).c_str(), L"rb") == 0 && f)
				{
					ok = fseek(f, 0x20, SEEK_SET) == 0 && fread(date, sizeof(date), 1, f) == 1;
					fclose(f);
				}
				FILE* list = nullptr;
				if (ok && !IsListedOfflineMatch(date))
				{
					ok = _wfopen_s(&list, OfflineListPath().c_str(), L"a") == 0 && list;
					if (ok)
					{
						fprintf(list, "%s\t%ls\n", DateKey(date).c_str(), newest.c_str());
						fclose(list);
					}
				}
				LOG(1, "[ReplaySim] bot match replay %ls: listed as an offline bot match: %s\n", newest.c_str(), ok ? "done" : "FAILED");
			}
			g_fixPending = false;
			g_botMatchRecorded = false;
		}
		else if (GetTickCount64() - g_fixSince > 20000)
		{
			LOG(1, "[ReplaySim] bot match saved, but no new replay file appeared within 20 s - nothing fixed\n");
			g_fixPending = false;
			g_botMatchRecorded = false;
		}
	}
	static int s_state = -1;
	if (gameState != s_state && Settings::settingsIni.recordBotMatches)
		LOG(1, "[RecTrace] rendered frame %u: game state %d -> %d\n", g_renderedFrames, s_state, gameState);
	s_state = gameState;
}

namespace
{
	// Bot builds (allsound.txt: not): the sound bank's cue play (FUN_004515B0, thiscall(bank, int* cue,
	// const char* name, int), reached only through the vtable slot at 0x0089DF50) answers as it
	// does when the sound system is not up: no cue (-1). 15% of a fast-forward tick was cue creation
	// in XACT (FUN_004BF730 -> here), in copies whose sound is muted anyway.
	// Not voices: a voice that does not play skips the length its resolver writes into the
	// character's voice countdown (+0x1E9E4, counted down by the per-object tick: fight timing),
	// so all-cues-off changed 12 recordings in 600 and desynced 2. Voices are the cues played on
	// a forced channel (play parameters [3] = 0..2, voice banks 3-5); every other cue's result
	// only sets its pan and volume.
	// It returns the cue it was given (FUN_004BF730 reads the cue id through the returned pointer):
	// declared void, the redirect left whatever the compiler had in eax there, a valid pointer in
	// the Release build by luck and 0xC in a Debug build (every copy crashed at BBCF+0xBFAFB on its
	// first replay, 2026-11-20).
	using CuePlayFn = int*(__thiscall*)(void* bank, int* cue, const char* name, const int* params);
	CuePlayFn g_cuePlay = nullptr;
	int* __fastcall CuePlayRedirect(void* bank, void* /*edx*/, int* cue, const char* name, const int* params)
	{
		if (g_noSound && g_inReplay && params && params[3] < 0)
		{
			*cue = -1;
			return cue;
		}
		return g_cuePlay(bank, cue, name, params);
	}

	// Bot builds (matrices.txt: not): the scene graph's matrix update (FUN_00410940, recursive,
	// thiscall with six arguments) left out of the extra ticks, as the node pass is: 10% of a tick.
	using MatrixFn = void(__thiscall*)(void* node, int a, int b, unsigned c, int d, int e, float f);
	MatrixFn g_matrix = nullptr;
	// A node whose animation has a frame count of 0 (+0x54 of its entry) divides by it (BBCF+0x10AC2,
	// `divl 0x54(%ecx)`): seen once in ~50 exams, on the first drawn tick after a rewind's snapshot load
	// (2026-11-21, Nine's exam). During replays that node's matrices are left for this frame instead of
	// ending the copy: they only place sprites, nothing the fight or a recording reads. Logged, so the
	// real cause (what the load leaves in that entry) can be found when it comes back.
	// 2026-12-09 (a step-edges test, 3552 rewinds): the same node pass read through a bad pointer from that entry
	// (BBCF+0x10AE5, read at 0x1FE4): an access violation inside FUN_00410940 itself is left out the same way.
	long g_matrixFaults = 0;
	int MatrixFaultFilter(EXCEPTION_POINTERS* ep)
	{
		const DWORD code = ep->ExceptionRecord->ExceptionCode;
		if (code == EXCEPTION_INT_DIVIDE_BY_ZERO)
			return EXCEPTION_EXECUTE_HANDLER;
		const uintptr_t at = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
		if (code == EXCEPTION_ACCESS_VIOLATION && at >= (uintptr_t)(g_base + 0x00010940) && at < (uintptr_t)(g_base + 0x00010940 + 1337))
			return EXCEPTION_EXECUTE_HANDLER;
		return EXCEPTION_CONTINUE_SEARCH;
	}
	bool GuardedMatrix(void* node, int a, int b, unsigned c, int d, int e, float f)
	{
		__try
		{
			g_matrix(node, a, b, c, d, e, f);
			return true;
		}
		__except (MatrixFaultFilter(GetExceptionInformation()))
		{
			return false;
		}
	}
	void __fastcall MatrixRedirect(void* node, void* /*edx*/, int a, int b, unsigned c, int d, int e, float f)
	{
		if (g_noMatrix && g_extraTick && g_inReplay)
			return;
		if (!g_inReplay && !g_matrixGuard)
		{
			g_matrix(node, a, b, c, d, e, f);
			return;
		}
		if (!GuardedMatrix(node, a, b, c, d, e, f) && ++g_matrixFaults <= 20)
			LOG(1, "[ReplaySim] sprite matrices: a node with a bad animation entry (divide by zero / bad pointer) left out this frame (node %p, %ld so far, %u ticks into the replay)\n",
				node, g_matrixFaults, g_totalTicks);
	}

	void InstallBuildHooks()
	{
		void** slot = (void**)(g_base + 0x0049DF50);
		if (*slot == (void*)(g_base + 0x000515B0))
		{
			g_cuePlay = (CuePlayFn)*slot;
			DWORD old = 0;
			VirtualProtect(slot, 4, PAGE_READWRITE, &old);
			*slot = (void*)&CuePlayRedirect;
			VirtualProtect(slot, 4, old, &old);
		}
		const unsigned char* matrix = (const unsigned char*)(g_base + 0x00010940);
		if (matrix[0] == 0x55 && matrix[1] == 0x8B && matrix[2] == 0xEC && matrix[3] == 0x81)
			g_matrix = (MatrixFn)DetourFunction((PBYTE)matrix, (PBYTE)&MatrixRedirect);
		LOG(1, "[ReplaySim] build hooks: cue play %s, matrices %s\n", g_cuePlay ? "redirected" : "NOT redirected", g_matrix ? "redirected" : "NOT redirected");
	}
}

void InstallGamePatches()
{
	g_base = GetBbcfBaseAdress();
	if (!g_base)
		return;
	QueryPerformanceFrequency(&g_qpf);
	g_frameTick = (FrameTickFn)(g_base + ADDR_Battle_FrameTick);
	// The patches run outside LOG: LOG skips its arguments when debug logs are off.
	const bool tickPatched = PatchCall();
	const bool drawPatched = PatchDrawLookup();
	LOG(1, "[ReplaySim] frame tick redirect %s\n",
		tickPatched ? "installed" : "NOT installed (call site does not match this build)");
	LOG(1, "[ReplaySim] draw lookup guard %s\n", drawPatched ? "installed" : "NOT installed (the code there does not match this build)");
	g_taskPass = (TaskPassFn)(g_base + 0x002424A0);
	g_nodePass = (NodePassFn)(g_base + 0x000B2DA0);
	InstallBuildHooks();
	const bool taskOk = PatchPass(0x0016B539, 0x002424A0, &TaskPassRedirect);
	const bool nodeOk = PatchPass(0x0016B53E, 0x000B2DA0, &NodePassRedirect);
	LOG(1, "[ReplaySim] presentation pass redirects: task %s, node %s\n", taskOk ? "installed" : "NOT installed", nodeOk ? "installed" : "NOT installed");
	g_bothSidesHuman = (BothSidesHumanFn)(g_base + 0x0007F5D0);
	int recOk = 0;
	for (uintptr_t site : { 0x0029C21Eu, 0x0029D4FCu, 0x0029D779u, 0x0029DA5Bu, 0x0029DBAAu, 0x0016B5F6u })
		recOk += PatchPass(site, 0x0007F5D0, &RecorderBothSidesHuman) ? 1 : 0;
	g_sample = (SampleFn)(g_base + 0x0029DB60);
	const bool sampleOk = PatchPass(0x0016B4D1, 0x0029DB60, &RecorderSampleInput);
	LOG(1, "[ReplaySim] bot match recorder: %d of 6 recorder calls redirected, sampler %s\n", recOk, sampleOk ? "wrapped" : "NOT wrapped");
	g_replayRead = (ReplayReadFn)(g_base + 0x0029DA80);
	int readOk = 0;
	for (uintptr_t site : { 0x0015A1A5u, 0x0015A52Fu })
		readOk += PatchPass(site, 0x0029DA80, &ReplayReadRedirect) ? 1 : 0;
	LOG(1, "[ReplaySim] offline bot-match playback: %d of 2 replay input reads redirected\n", readOk);
}

void OnFrame()
{
	// The left battle is gone once its scene stops running (teardown). A chained replay builds
	// the next battle without ever leaving game state 15, so the scene step is the signal.
	if (g_ignoreBattle && g_base &&
		(*(int*)(g_base + ADDR_EngineSingleton + OFFSET_Engine_SceneStep) != 9 ||
		 !(g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch)))
		g_ignoreBattle = false;
	if (g_matrixGuard && !g_inReplay && g_base &&
		(*(int*)(g_base + ADDR_EngineSingleton + OFFSET_Engine_SceneStep) != 9 ||
		 !(g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch)))
		g_matrixGuard = false;
	if (!g_inReplay || !g_base)
		return;
	if (!InReplayBattle())
		OnReplayEnd();
}

void SetBudgetMs(int ms)
{
	if (ms < 0) ms = 0;
	if (ms > 200) ms = 200;
	g_budgetMs = ms;
	LOG(1, "[ReplaySim] budget set to %d ms per frame\n", ms);
}

int GetBudgetMs() { return g_budgetMs; }

void SetLiveTurboMs(int ms)
{
	if (!g_qpf.QuadPart)
		QueryPerformanceFrequency(&g_qpf);
	g_liveTurboMs = ms;
	LOG(1, "[ReplaySim] bot against bot turbo: %d ms of extra ticks per frame (%u extra ticks so far)\n", ms, g_liveExtraTicks);
}

bool InReplay() { return g_inReplay; }

bool Desynced() { return g_desyncRound != 0; }

int DesyncRound() { return g_desyncRound; }

int LastFightRound() { return g_lastFightRound; }

int LastRoundWinner() { return g_lastRoundWinner; }

void EndReplayNow()
{
	if (g_inReplay)
		OnReplayEnd();
	g_ignoreBattle = true;
}

float ReplayProgress()
{
	if (!g_inReplay)
		return 0.f;
	int total = 0, done = 0;
	const int round = Round();
	for (int r = 1; r <= 5; ++r)
	{
		const int length = RoundLength(r);
		if (length <= 0)
			break;
		total += length;
		if (r < round)
			done += length;
		else if (r == round)
			done += (std::min)(PlaybackFrame(), length);
	}
	return total > 0 ? (float)done / total : 0.f;
}

void SetTickObserver(void (*observer)()) { g_tickObserver = observer; }
void SetStartObserver(void (*observer)()) { g_startObserver = observer; }
bool InExtraTick()
{
	return g_extraTick != 0;
}

void SetLeanTicks(bool on)
{
	g_leanTicks = on;
	FrameStallWatchdog::SetQuiet(on);   // a bot build: long frames are the work itself
}
void SetIntroCameraLength(int frames) { g_introCameraLength = frames; }

bool FinalFightOver()
{
	if (!g_inReplay || !g_gameVals.pMatchState)
		return false;
	const int phase = *g_gameVals.pMatchState;
	const int round = Round();
	if (phase < 4 || round < 1 || g_lastFightRound != round)
		return false;
	return round >= 5 || RoundLength(round + 1) <= 0;
}
void SetPreTick(void (*hook)()) { g_preTick = hook; }

void RestartReplay()
{
	if (g_inReplay)
		OnReplayEnd();
	g_ignoreBattle = false;
	OnReplayStart();
}

void SetAllPhases(bool on)
{
	g_allPhases = on;
	LOG(1, "[ReplaySim] extra ticks in %s\n", on ? "every match phase" : "the fight phase only");
}

void SetTrace(bool on)
{
	g_trace = on;
	LOG(1, "[ReplaySim] trace %s (applies from the next replay)\n", on ? "on" : "off");
}
}
