#pragma once
#include <string>

// Replay simulation turbo: runs extra battle ticks per displayed frame while a replay plays, so a
// replay's game state can be harvested much faster than real time (the replay-trained AI needs
// the full per-frame state, and replay files only hold inputs).
//
// Built on the game's own replay fast-forward: SCENE_CBattle_Update (0x0056AFF0) already calls
// Battle_FrameTick(scene, 0) as an extra, non-presenting tick while the replay frame counter is
// more than 10 frames before the end of the round. We redirect the normal per-frame call
// (0x0056B155, Battle_FrameTick(scene, 1)) and run more of those extra ticks in front of it,
// under the same guard.
//
// Experimental (feature/replay-ai). Off unless switched on by automation (Cmd_ReplaySim or
// "replaysim=MS" in automation.flag).
namespace ReplaySim
{
	void InstallGamePatches();
	// Draw commands the draw-lookup guard skipped because their resource was not there yet.
	long DrawCommandsSkipped();
	// Called once per rendered frame with the game state: counts rendered frames for the bot match recorder
	// (the character intros run outside the battle tick, so the recorder misses them - see RecordBotMatches)
	void OnRenderedFrame(int gameState);
	// A recorded Ghost Bot match (RecordBotMatches) is being fixed after its save: the note replay copy waits for it.
	bool BotMatchFixPending();
	// A Ghost Bot match is being recorded (RecordBotMatches): its replay is half a bot's inputs and must not go to the
	// replay database (the upload at the game's replay save checks this).
	bool RecordingBotMatch();
	// Rewrites a saved Ghost Bot match so it plays back like the live match: `pad` neutral frames in front of both sides'
	// round 1 and the header's round 1 length grown by it (the recorder misses the character intros; the Ghost Bots development notes,
	// "Offline bot-match replays play back exactly"). False, and the file untouched, when it does not fit or parse.
	bool PadBotMatchReplay(const std::wstring& path, int pad);

	// Every rendered frame: notices a replay that ended (the tick redirect stops being called).
	void OnFrame();

	// Milliseconds per displayed frame spent on extra ticks; 0 = off.
	void SetBudgetMs(int ms);
	int GetBudgetMs();
	// Dev: bot against bot faster than real time. Extra non-drawing ticks (each followed by the
	// bots' decisions) for up to `ms` per displayed frame, only while bots drive BOTH sides of
	// an offline versus or training match. 0 = off.
	void SetLiveTurboMs(int ms);

	// Extra ticks from the round call on (default) or in the fight phase only (slower; kept for
	// comparison). Never during the intro phases, see CanRunExtraTick.
	void SetAllPhases(bool on);

	// True between "replay started" and "replay ended" (a replay battle is up).
	bool InReplay();

	// The current (or just finished) replay stopped following its recording. Once set, the
	// rest of the replay runs at full turbo, ignoring the round-length guard.
	bool Desynced();
	// Round in which it stopped following the recording, 0 when it did not. Earlier rounds
	// were verified against the file and their frames can be kept.
	int DesyncRound();
	// Round of the last fight-phase tick, and who was ahead when that fight ended (0 P1, 1 P2,
	// -1 unknown/draw): the match winner, to compare with the recorded one.
	int LastFightRound();
	int LastRoundWinner();
	// The builder is leaving this battle (teardown): report the replay as over now and ignore
	// the battle's remaining ticks.
	void EndReplayNow();
	// How far through the current replay's recorded frames (0..1).
	float ReplayProgress();

	// Called after every battle tick of a replay (normal and extra), on the game thread.
	void SetTickObserver(void (*observer)());
	// Called once per replay battle, before its first tick.
	void SetStartObserver(void (*observer)());
	// A bot build: the fast-forward ticks of the fight phase leave out the game's two
	// presentation passes (HUD and sound objects, 3D node matrices). Takes effect from the
	// next replay; never for an evaluation or a replay somebody watches.
	void SetLeanTicks(bool on);
	// The game is running one of the extra (fast-forward) ticks of a frame, not the drawn one.
	bool InExtraTick();
	// BotBuilder::PlayStage: the stage intro's camera path length round 1 runs, in
	// frames (-1 = the loaded stage's own).
	void SetIntroCameraLength(int frames);
	// The fight of the replay's last recorded round has ended (round end phase or later): the
	// match is decided and nothing after this is recorded. Earlier than match phase 7, by
	// which the battle scene has already begun to leave.
	bool FinalFightOver();
	// Called after every tick of a replay battle (after the tick observer).
	void SetPreTick(void (*hook)());
	// The battle that is up now plays another replay from its start (BotBuilder's battle
	// reuse): the checks and counters begin again as for a new replay.
	void RestartReplay();

	// Write a per-tick state trace (BBCF_IM\ReplaySimTrace_N.csv) for every replay played.
	void SetTrace(bool on);
}
