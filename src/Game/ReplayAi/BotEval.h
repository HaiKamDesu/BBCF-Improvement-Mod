#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Whole-exchange test of a replay-trained bot (feature/replay-ai, dev tool).
//
// The offline benchmark (replayai_bench.py) scores single decisions from the player's
// exact situation. This plays replays the bot was NOT built from, and at planned moments
// hands the player's side to the bot for a few seconds while the opponent's recorded inputs
// keep playing: the bot's inputs are written into the replay's own input table, one frame
// ahead, so the game runs them exactly as it would the recording. Every tick around the
// window is logged; replayai_bench.py compares the log with what the player really did
// in those frames (moves chosen, damage dealt and taken, combos finished).
//
// Driven by BotBuilder (its replay queue and chained battles): BotBuilder::StartEval.
namespace BotEval
{
	struct Window
	{
		int round = 0;      // 1-based
		int start = 0;      // replay frame the bot takes over at
		std::string kind;   // free label from the plan (neutral, combo, ...)
		int frames = 0;     // how long the bot plays, 0 = the plan's window length ("round:start:kind:frames")
	};

	struct PlanJob
	{
		std::string filename;   // replay file in the cache
		std::vector<Window> windows;   // by round, at most one per round
		// Its place in the whole plan when this plan is one copy's share of it ("@<n> <file> ..."):
		// the bot's random seed and the log's job column come from it, so a test split over
		// several copies gives exactly the rows one copy would. -1 = its place in this plan.
		int index = -1;
	};

	struct Plan
	{
		uint64_t steamId = 0;
		int character = -1;
		int holdoutMod = 0, holdoutRem = 0;   // the replays the bot must not have seen
		int windowFrames = 180;
		bool skipIntros = false;  // "set skipintro 1": cut the character intros short (the old, wrong behaviour; to compare)
		bool rewind = false;   // "set rewind 1": save state at each takeover and rewind after it, many windows per round
		// "set augment 1" (with rewind): instead of the bot, each window plays the player's own
		// recorded inputs from a shifted start - window kind "aug<px>_<delay>": the player moved
		// <px> farther from the opponent (negative: closer) at the takeover, his inputs <delay>
		// frames late - and records the window as a segment of the bot's variant 59
		// (BotData::kAugmentVariant), for replayai_augment.py to keep or drop.
		bool augment = false;
		// "set comboend N": a window whose kind starts with combo/shift ends (rewinds) once the
		// opponent has been out of hitstun for more than N frames: the combo is over and nothing
		// after it is scored (tools' combo exam stops at a 12-frame gap). 0 = full windows.
		int comboEnd = 0;
		// "set warm N": the bot only watches the N frames before each window (its memory and
		// network start fresh there, as at a round start) instead of the whole replay. 0 = all.
		int warm = 0;
		// "set seed K": mixed into every replay's random seed (several runs of one plan).
		uint32_t seed = 0;
		// "set record 1" (with rewind): the bot plays each window as usual and the window is
		// recorded as a segment of the bot's variant 58 (kSelfVariant), named
		// "<replay>@<round>.<frame>_s<seed>" (replayai_selfplay.py keeps the best runs).
		bool record = false;
		// "set repeat N" (with rewind): each window is played N times from its one save state (the
		// bot's random draws differ), the log's window column is window * 100 + run.
		int repeat = 1;
		// "set sameseed 1": every repeat of a window starts from the window's own random state, so
		// the bot plays it the same up to whatever the run changes (the teacher's route: V1 of the
		// combo envelopes, the Ghost Bots development notes).
		bool sameSeed = false;
		// "set botlate K": the bot's decision of each tick reaches the game K ticks later (the bot
		// running late, as online when it presses less ahead than the delay): the input of K ticks
		// before is played. 0 = on time.
		int botLate = 0;
		// "set envelope 1" with "envvar <dx> <wall> <delay> <objdx>" lines (and "set repeat" = their
		// count): combo envelopes (the Ghost Bots development notes). Each "env" window starts on one of the player's
		// own combos; run k replays his recorded inputs from the window's save state under variant k:
		// dx px farther from the opponent, both characters wall px toward the wall behind the
		// opponent, his inputs delay frames late, his own objects objdx px toward the opponent. The
		// opponent defends from the first hit on (DefenderInput). The bot does not play.
		bool envelope = false;
		struct EnvVariant { int dx = 0, wall = 0, delay = 0, objDx = 0; };
		std::vector<EnvVariant> envVariants;
		// "envaxis <dim> <extreme> <precision>" lines: the edge search instead of fixed variants.
		// Per window: run 0 unchanged (the reference), then per axis the extreme (dim: dx, wall,
		// delay, objx, objy, selfy, oppy) and halving between the last value that works and the
		// first that fails until they are `precision` apart; then "set envmix N" runs that change
		// every axis at once, inside the edges found. One "envrun" row per run in the log.
		struct EnvAxis { int dim = 0, extreme = 0, precision = 1; };
		std::vector<EnvAxis> envAxes;
		int envMix = 0;
		// "set branch P" (with rewind): a combo decision of the bot becomes a branch point with P%
		// chance (at most kBranchMax per run): every option it weighed is played out from there
		// (second save state) until the combo ends, then the run goes on with its own choice.
		// Each branch point goes to "<plan>.picks.bin" (BranchLog): the pick scorer's data.
		int branch = 0;
		// "set tryall 1" (with rewind): at each window's takeover, every combo the player recorded is played from there
		// as his exact inputs (BotRuntime::EvalTryCombos), one per reload of the moment, against an opponent who techs and
		// blocks as early as he can; one row per combo in "<plan>.tryall.tsv", then the window plays on as usual.
		// "set trylead N": start N frames before the opener's press; "set trycopies N" + "set tryslice K": this game
		// plays only the combos with index % N == K (several games share one moment).
		int tryAll = 0, tryLead = 0, tryCopies = 1, trySlice = 0;
		// truelock (2026-12-09, Kam's 12-03 mark 2): a combo goes on only while the opponent is in a hit reaction - the
		// hitstun counter keeps running after a tech or into the bounce's landing, where people block and attack
		int trueLock = 0;
		bool extend = false;   // defend windows run on while the combo does (BotEval.cpp)
		std::vector<std::pair<std::string, float>> tunables;   // "set <name> <value>" lines
		// "opp <bot key> <char>": the opponent is played by that bot too (the runtime's second bot)
		// instead of the recording, from each takeover on: a closed-loop test, both sides reacting.
		uint64_t oppSteamId = 0;
		// "seat <steamid>": the bot takes that player's side of each replay, not its own player's
		uint64_t seatSteamId = 0;
		int seatSide = -1;   // "seatside 0|1": the side the bot takes in an offline replay (no Steam ids in it)
		bool realBot = false;   // "set realbot 1": the installed models, not the test's (*_test.bin)
		int oppCharacter = -1;
		std::vector<PlanJob> jobs;
	};

	// Plan file (text): "eval <steamid> <char> <mod> <rem> <frames>" then optional
	// "set <name> <value>" lines (BotRuntime::SetTunable) and one line per replay play: "<file> <round>:<start>:<kind> ...". The log goes next to it as <plan>.out.csv.
	bool LoadPlan(const std::wstring& path, Plan& plan, std::string& error);

	bool Open(const std::wstring& planPath, const Plan& plan, std::string& error);
	void Close();
	// A test plan is open (this copy is playing a test): the bot must play the same for the same seed.
	bool Testing();
	// The plan's seat override (0 = the bot's own player).
	uint64_t SeatSteam();
	// The plan's side for an offline replay (-1 = none): offline replays carry no Steam ids.
	int SeatSide();
	// "set realbot 1": the bot as it plays (installed models), not its test models.
	bool RealBot();

	void BeginReplay(int jobIndex, int side);
	// complete = false: the replay was cut short (the test stopped in it), its rows are not a whole replay's.
	void EndReplay(bool complete = true);

	// A test that was cut short (the game crashed or was closed) goes on where it stopped instead of from its first
	// replay (2026-12-28: Toby's builds died hours into Combo edges' 2,918 replays, and each start played them all
	// again). Every log (<plan>.out.csv, <plan>.copy<pid>.out.csv) has a <base>.commit beside it: one line
	// "<job> <bytes>" written after each replay played to its end, the log's length with that replay's rows in it.
	// <plan>.resume holds what the test is: the plan file's contents, the bot files it plays with and this build of the
	// mod. Only a test that is all three the same goes on; anything else starts clean.
	//
	// The record matches the plan file and the bot as they are now (the plan need not be written again).
	bool ResumeMatches(const std::wstring& planPath);
	// At the start of a test that may go on (BotBuilder::StartEval, resume): when the record matches, the logs of the
	// runs that stopped are kept, each cut after its last finished replay (<plan>.kept<k>.out.csv/.commit), and done
	// says which of the plan's jobs they hold (returns how many). Otherwise everything of an earlier run goes, the
	// record is written for this one, and it returns -1.
	int PrepareResume(const std::wstring& planPath, int jobs, std::vector<bool>& done);
	// The kept logs of earlier runs (put together with this run's into <plan>.out.csv).
	std::vector<std::wstring> KeptLogs(const std::wstring& planPath);
	// The test's results were used (its out.csv is about to go): the record, the kept logs and the copies' logs go.
	void ForgetResume(const std::wstring& planPath);
	// The plan rewinds (save states): the builder goes through the theater for every replay,
	// where the game's save-state machinery is known to be up.
	bool Rewinds();
	bool SkipIntros();
	// Nothing left to measure in the replay being played.
	bool ReplayDone();
	// After every battle tick of the replay (ReplaySim tick observer).
	void OnTick();
}
