#pragma once

#include <cstdint>
#include <string>
#include <vector>

class CharData;

// Plays a replay-trained bot (feature/replay-ai) as the training dummy, or in offline Versus as
// the side no player is on.
//
// Every recorded fight frame of the bot is a "case": the situation from the player's side
// (their action and how far into it, the opponent's, distance, heights, stun, meters) and the
// input the player pressed on the very next frame. Each game tick the runtime compares the
// live situation, seen from the dummy, with the cases and presses what the player pressed
// next. Once it picks a case it keeps following that recording frame by frame while the
// recording still matches what is happening, so motion inputs, combos and pressure strings
// come out whole; when the match drifts away it looks for a new case.
//
// Offline only: in training mode it drives the dummy through the game's own "controller" dummy
// setting plus the battle input override; in Versus it takes the CPU's side (the Ghost Bots development notes).
namespace BotRuntime
{
	enum State
	{
		State_Off,
		State_Loading,
		State_Ready,     // loaded, not driving the dummy
		State_Playing,   // driving the dummy
		State_Failed,
	};

	struct Status
	{
		State state = State_Off;
		std::string botName;
		int character = -1;
		int colour = -1;          // the colour the player used most, -1 unknown
		uint64_t steamId = 0;
		int cases = 0;
		int replays = 0;          // replays loaded
		int replaysTotal = 0;     // replays the bot has (more than loaded when memory ran short)
		int replaysPlanned = 0;   // replays this load meant to take (all of them, or the frame cap's choice)
		bool cutByMemory = false; // the game ran short of memory before all of those were in
		std::string message;      // errors and what the bot is doing, for the UI
		// Live numbers (Playing)
		int switches = 0;         // times it jumped to a different recording
		int followed = 0;         // frames it kept following the current recording
		float lastCost = 0.f;     // how far the chosen case was from the live situation
	};

	// Loads the bot in the background, then starts driving the dummy as soon as the game is
	// in a training match with the dummy on the bot's character.
	// holdoutMod > 0 leaves out every holdoutMod-th replay (index % holdoutMod == holdoutRem):
	// the evaluation plays those back with the bot in the player's seat (BotEval).
	// netOnly loads the bot's network alone (no recordings): for evaluation runs that play it.
	void Use(uint64_t steamId, int character, int holdoutMod = 0, int holdoutRem = 0, bool netOnly = false, int bot = 0);
	// Gives the dummy back to the game (its normal dummy setting).
	void Stop();
	// Bot against bot: `bot` 1 is a second bot beside the one being fought (bot 0). In training or
	// a versus match against the CPU, bot 0 plays the dummy / the CPU's side and bot 1 the player's
	// own character, in the player's place. Offline only, like everything here.
	void StopBot(int bot);
	// A moment to find again (the freeze-frame key, or a note typed in a bot fight: BotNotes):
	// each open fight log gets a numbered marker with the note, so the moment can be found
	// exactly (replayai_fightlog.py --mark / --notes). Returns the marker's number.
	int MarkFightLog(const std::string& note = std::string());
	// A moment taken now and written later (a note: Ctrl+C takes it, Save writes it), so the
	// marker points at the press and not at the Save, while the game played on in between.
	struct Moment
	{
		int mark = 0;
		int hour = 0, minute = 0, second = 0;
		int rows[2] = {};
		std::wstring log[2];   // the fight log each bot was writing (empty: none)
	};
	Moment TakeMoment();
	// Writes a moment taken earlier; a log that changed since (a new file) is left out.
	void MarkFightLog(const Moment& at, const std::string& note);
	// The fight log a bot is writing now (file name only, empty when none) and its rows so far.
	std::wstring FightLogName(int bot, int* rows = nullptr);

	// An optional driver for bot 0, registered by a module built into the DLL (none by default).
	// While it is active it decides where bot 0 plays and receives bot 0's presses instead of the
	// battle input override. Every member runs on the game thread, except MenuItems and Heading
	// (overlay thread).
	struct SideDriver
	{
		virtual ~SideDriver() = default;
		virtual bool Active() const = 0;
		// Game modes besides training and versus that bot 0 may play in while the driver is active.
		virtual bool AllowsMode(int gameMode) const = 0;
		// The side bot 0 takes (0 = P1, 1 = P2), -1 for none. versusFreeSides: the versus sides
		// no player is on, as a mask (1 = P1, 2 = P2).
		virtual int Side(int gameMode, int character, int versusFreeSides) const = 0;
		// What bot 0 waits for when it cannot play ("" = the usual text).
		virtual std::string WhyNotPlaying(int gameMode, int character) const = 0;
		// How many frames ahead of its recording bot 0 presses. measuredDelay: the measured
		// press-to-character delay in decisions, -1 while unknown.
		virtual int Lead(int gameMode, int measuredDelay) const = 0;
		// The battle tick does not reach the bots in this mode: bot 0 decides from OnFrame instead.
		virtual bool DecidesPerFrame(int gameMode) const = 0;
		// Once per shown frame, before the bots.
		virtual void OnFrame() = 0;
		// False when this shown frame already had bot 0's decision (a rollback reruns the tick).
		virtual bool TakeDecision() = 0;
		// Bot 0's press, packed as the battle input takes it; -1 = nothing pressed.
		virtual void Press(int packedInput) = 0;
		// The bot was stopped.
		virtual void Stopped() = 0;
		// Extra entries in a bot's menu in the Ghost Bots window (loaded: it is bot 0).
		virtual void MenuItems(uint64_t steamId, int character, bool loaded) = 0;
		// Replaces the "is ready" / "is playing" heading while active (nullptr = the usual one).
		virtual const char* Heading(bool playing) const = 0;
	};
	void SetSideDriver(SideDriver* driver);
	SideDriver* GetSideDriver();

	Status GetStatus(int bot = 0);
	bool Active(int bot = 0);

	// What predicts a weaker bot than the one its maker fought, for the Ghost Bots page's status
	// (each measured or proven in code, 2026-12-23): how much of it loaded and why not all, its
	// replays against the character it fights, its replay dates, and how often this PC's time
	// limit cut its searches short. valid is false until a bot is loaded (Ready or Playing).
	struct Health
	{
		bool valid = false;
		bool playing = false;
		int replays = 0;          // replays loaded
		int replaysAll = 0;       // replays the bot has (the most of its frames.bin and its bot.ini list: a cut-short file has fewer)
		int replaysAway = 0;      // ... left out on purpose: the player was away from the controls
		bool capped = false;      // more recorded than fits: its matchup's replays first, then the newest
		bool cutByMemory = false; // the game ran short of memory before all of the chosen ones were in
		int datesKnown = 0;       // loaded replays whose date is known (dates.tsv)
		int opponent = -1;        // the character it fights now (-1: not fighting)
		int vsOpponent = 0;       // ... its loaded replays against that character
		bool rereading = false;   // reading its recordings again with that matchup first
		int searches = -1;        // live searches in the last 30 s of fighting (-1: none measured yet)
		int searchesCut = 0;      // ... of those, cut short by the time limit
		int searchSeconds = 0;    // ... how many seconds those are (10, 20 or 30)
		// Its files (File_* bits): not there, there but unreadable, there but made by an older mod.
		int filesMissing = 0, filesDamaged = 0, filesOld = 0;
		int filesStale = 0;       // ... there, but older than its recordings (trained before replays were added or taken out)
		int routeModels = 0;      // route models it plays with (a build makes kRouteModelsMade)
		int recordingVersion = 0; // the oldest recording version of its replays (BotData::kSegmentVersion now)
		int networkVersion = 0;   // its network's version, 0 = none read (BotData::kModelVersion now)
		int variety = 100;        // its Variety setting in use, percent (100 = as its player)
	};
	// The files a finished bot plays from (Health::filesMissing ...).
	enum File
	{
		File_Network = 1,      // model.bin: the trained network
		File_Routes = 2,       // routescore*.bin: its combo route models (bots of BotPipeline::kMinRouteReplays replays or more)
		File_StepEdges = 4,    // stepedges.tsv: where each step of its combos works
		File_Moves = 8,        // actions.txt: the names of its moves
		File_Mechanics = 16,   // mech.bin: its character's mechanics in the recordings
		File_Recordings = 32,  // frames.bin: the recordings themselves, all there and readable
	};
	constexpr int kRouteModelsMade = 5;   // route models a build makes (tools/replayai_routes.py MODELS)
	Health GetHealth(int bot = 0);
	// The side (0 = P1) the bot is driving while it plays, -1 when it is not playing.
	int DrivenSide(int bot = 0);   // loading, ready or playing

	// Use only the replays against the opponent's character when the bot has enough of them
	// (default on); otherwise the other matchups fill in, at a cost.
	void SetMatchupOnly(bool on);
	bool MatchupOnly();
	// Situations recorded against this character (loaded bot only).
	int CasesAgainst(int opponentChar);

	// Why the bot cannot drive the dummy right now (empty when it can).
	std::string WhyNotPlaying(int bot = 0);

	// Evaluation (BotEval), game thread: the same decision the dummy gets, for any two sides.
	// Returns the input for the next tick (0..255) or -1; with act == false the tick only
	// joins the history later decisions look back on.
	int EvalStep(const CharData* self, const CharData* opp, bool act, int bot = 0);
	// seed != 0 restarts the bot's random choices from it (the same plan gives the same run).
	void EvalReset(uint32_t seed = 0, int bot = 0);
	// The bot's own memory of the fight (history, action clocks), to put back after a rewind.
	// Slot 0: a window's takeover (the followed recording is dropped on restore); slot 1: a
	// branch point (the followed recording and the random state come back too).
	void EvalSaveMemory(int bot = 0, int slot = 0);
	void EvalRestoreMemory(int bot = 0, int slot = 0);

	// The pick scorer's data (BotEval "set branch"): every option a combo decision weighed.
	constexpr int kPickTerms = 34;     // the cost terms (BotRuntime's kTerms; 34 since the victim term, 2026-11-20)
	constexpr int kPickDeltas = 8;     // signed differences live - recorded
	constexpr int kPickOptions = 16;   // the ranked options, then the followed recording (16 since 2026-11-25: routeCommit 5)
	constexpr int kPickExtras = 14;    // more of how the recorded frame differs, what his route dealt from it, its links ahead and both landings (14 since 2026-11-25)
	constexpr int kPickLive = 16;
	constexpr int kPickMech = 8;       // the character's mechanics columns, live - recorded (2026-11-25: gauges)      // the live situation (the same for every option)
	struct PickOption
	{
		int32_t caseIndex;
		int32_t follow;      // 1 = keep following the recording (no switch)
		int32_t hisLeft;     // frames his recording's combo goes on after this frame (gap rule)
		int32_t next;        // the action his recording goes on to (hash)
		float cost;          // full cost as ranked
		float prob;          // chance it was picked (the follow: 1 or 0)
		float off;           // the network's plan term
		float terms[kPickTerms];
		float delta[kPickDeltas];   // dx, selfX, selfY, oppY, selfTime, oppTime, helperDx, helperDy
		// his damage from here on (the combo's gap rule), then live - recorded: ownHelperOx,
		// ownHelperOy, selfVy, oppVy, ownObjTime, oppComboTime4, oppProration; then the opponent's hitstun
		// left live - recorded, and his route ahead (true combo): the tightest link's spare hitstun, the next
		// link's, and the hits left
		float extra[kPickExtras];
		float mech[kPickMech];      // the case's mechanics columns (BotData::FrameMech, 0..255), live - recorded
	};
	struct PickRecord
	{
		int32_t valid;       // a ranked decision inside a combo was made in the last EvalStep
		int32_t n;           // options filled
		int32_t chosen;
		int32_t pad;
		// dx, selfX, selfY, oppY, selfTime, oppTime, selfVy, oppVy, ownHelperOx, ownHelperOy,
		// ownObjTime, oppComboTime4, oppProration, oppStun, oppAir, oppHp
		float live[kPickLive];
		PickOption opt[kPickOptions];
	};
	// The last EvalStep of bot 0: the combo decision's options (valid = 0 when there was none).
	void EvalLastPick(PickRecord& out);
	// The next EvalStep of bot 0 takes option k of its combo decision (as in PickRecord) instead
	// of its own choice; -1 = its own choice. Cleared by every EvalStep.
	// routeCommit 2: the next decision of bot 0 is likely the combo's commit point / the last one was.
	bool EvalCommitPending();
	bool EvalLastWasCommitPoint();
	void EvalForcePick(int k);
	// Tests, `set tryall 1` (BotEval): every combo bot 0's player recorded, each as the exact inputs from the frame he
	// pressed its opener (lead frames earlier) to the combo's end, one entry per distinct input list, already mirrored
	// for facingLeft. A manual check of which of his combos work from a moment, not part of any build.
	struct TryCombo
	{
		uint32_t startCase = 0;
		std::vector<uint8_t> inputs;
		int recDx = 0, recOppStun = 0, recDamage = 0, recStartStun = 0, recCounter = 0, recComboTime4 = 0, recOppAir = 0, recSelfTime = 0;   // at his first hit: spacing, the opponent's stun at the start, damage (life/64 * 64)
		uint32_t starter = 0;                            // hash of the opener
		uint32_t route[8] = {};                          // hashes of his own moves in order (common actions left out)
	};
	// mode 2: continuations instead - every recorded frame in the live move at the same point of it (2 frames either
	// way), the opponent in the same stun, played from there to the combo's end.
	void EvalTryCombos(int lead, int maxFrames, bool facingLeft, std::vector<TryCombo>& out, int bot = 0, int mode = 1, int liveOppHitstun = -1);
	// Mixes x into bot 0's random state (a rollout that differs only in the bot's later draws).
	// Tests: the bot's random state set to this (each window's own, BotEval).
	void EvalSeed(uint32_t seed, int bot = 0);
	// Tests, `set teacher 1`: the run's own one of his recorded combos to follow at the next combo (BotRuntime g_teacherOn).
	void EvalTeacher(int pick, int bot = 0);
	// Whether the teacher took one of his combos this run (the bot landed a hit to start one).
	bool EvalTeacherUsed(int bot = 0);
	// The combo envelope guard's counts since the last call, to the log.
	void LogEnvelopeGuard();
	void EvalPerturbRandom(uint32_t x);
	// Tests: bot 0 plays as without routeCommit while on (a branch's "as it plays anyway" rollout).
	void EvalSuspendRouteCommit(bool on);
	// The last EvalStep: the cost of the case it took and whether it left the recording it followed.
	void EvalLast(float& cost, bool& switched);
	// The last EvalStep: the player side's tracked first object (the puppet while it is out),
	// its action hash (0 none) and BotData::ObjFlags.
	void EvalLastObject(uint32_t& action, int& flags);
	// the puppet's place from the opponent (0.1 px, as the player faces) and life; the nearest own helper's offset
	void EvalLastObjectPlace(int& objDx, int& objHp, int& helperDx, int& helperDy);
	// the character's first two gauges (FrameMech, per mille): Relius's Ignis gauge and the like
	void EvalLastGauges(int& g0, int& g1);
	// The last EvalStep: the network's planned move and the move the followed case goes on to (hashes, 0 none).
	void EvalLastPlan(uint32_t& plan, uint32_t& next);
	// The recording the test's bot follows: file, frame in it, case index, frames left of a held route (-1 none).
	void EvalLastSource(std::string& file, int& frame, int& caseIndex, int& routeLeft);
	// Time the last EvalStep of bot 0 spent in the network and in the case search, and how many cases it ranked.
	void EvalLastPerf(double& netMs, double& searchMs, double& scanMs, int& candidates);
	// Evaluation plans: a matching weight or choice setting by name ("temperature", "followMax",
	// "switchMargin", or a Weights field); false when there is no such name.
	bool SetTunable(const std::string& name, float value);
	// The address of a tunable by name (nullptr: no such setting).
	float* TunableAt(const std::string& name);
	void ResetTunables();

	// Wired by ReplaySim: after every live (non-replay) battle tick, on the game thread.
	void AfterTick();
	// Every rendered frame (EndScene).
	void OnFrame();
}
