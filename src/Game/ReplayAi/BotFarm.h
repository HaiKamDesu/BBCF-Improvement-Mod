#pragma once

#include <cstdint>
#include <string>

// Several copies of the game building one bot (feature/replay-ai).
//
// A replay is simulated on one core, so a build is as fast as the number of games running
// it. The game the user started (the "main" copy) keeps doing what it did alone - finds and
// downloads the replays, plays them, shows the progress - and also starts hidden worker
// copies of the game that play replays from the same queue and write into the same bot.
//
// Everything they share is one block of shared memory: the queue of downloaded replays (each
// claimed by exactly one copy), one slot per copy with its counters and a heartbeat, and a
// stop flag. The main copy adds the slots up for the one progress bar the user sees, restarts
// a worker that stops answering (and gives its replay back to the queue), and tells the
// workers to leave when the build ends. A worker also leaves by itself when the main copy's
// process is gone.
//
// A worker is headless: its window is never shown, it draws nothing (the D3D wrapper drops
// its draw calls and presents), and its sound is muted.
namespace BotFarm
{
	constexpr int kMaxWorkers = 15;     // besides the main copy

	struct JobInfo
	{
		std::string filename;
		int side = 0;
		int p1Char = -1, p2Char = -1;
		int winner = -1;
		int key = -1;      // which battle the replay needs (BotBuilder's reuse key), -1 unknown
		int planIndex = -1;   // a test: the replay's place in the test plan (its seed, its log rows)
	};

	struct Counters
	{
		int recorded = 0, skipped = 0, desynced = 0, partial = 0;
		long long frames = 0;
		float replayProgress = 0.f;   // through the replay being played (0 when none)
		bool playing = false;
	};

	struct Totals
	{
		int recorded = 0, skipped = 0, desynced = 0, partial = 0;
		long long frames = 0;
		double inFlight = 0;          // sum of the copies' replayProgress
		int copies = 0;               // copies of the game working right now (main included)
	};

	enum StopReason { Stop_None = 0, Stop_Done = 1, Stop_Cancelled = 2 };

	// ---- this process ---------------------------------------------------------------------
	// Worker copy: BBCF_IM_WORKER=<n> with BBCF_IM_FARM=<mapping name> in the environment.
	// AttachWorker is called as early as possible (so the main copy knows the process even if
	// it never gets to its first frame) and again each frame; it returns false in any other
	// process.
	bool IsWorker();
	// This process's sound in the Windows volume mixer: *was gets whether it is muted now,
	// *set mutes or unmutes it (either may be null). False when Windows would not say.
	bool ProcessMute(bool* was, const bool* set);
	bool AttachWorker();
	// True in a worker that must not be seen or heard.
	bool Headless();
	// Each rendered frame of a headless worker: keeps its window hidden, mutes it once.
	void HeadlessTick();

	// A hidden, muted copy of the game that runs its share of a bot's test on its own
	// (BotBuilder::StartEval splits the plan; the copy reads BBCF_IM\replayai_worker_<k>.txt and
	// ends when its share is done or this process is gone). Returns its process handle (the
	// caller closes it), nullptr when it could not be started.
	void* LaunchTestCopy(int k);

	// ---- main copy ------------------------------------------------------------------------
	// Creates the shared block and starts `workers` hidden copies (launched a few seconds
	// apart, by Supervise). False when the block cannot be made; the build then runs alone.
	// maxWorkers > 0: the number of copies is tuned while the build runs, between none and
	// that many, by measuring what one more or one fewer does to the build's pace.
	// testPlan: the copies play a bot's test (BotEval plan) instead of recording replays.
	bool Create(uint64_t steamId, int character, int replayTarget, int workers, int maxWorkers = 0, const std::wstring& testPlan = std::wstring());
	void SetPlayerName(const std::string& name);
	// The build's request fields that decide each replay's side (BotBuilder::Request
	// fromList, sourceSteam): a worker records the same side the main copy would. Without
	// them a bot recorded again (a list of sides) had every worker look for the key's own
	// player in each replay: Kishin+'s group bot lost 1,491 of 1,500 (2026-11-22).
	void SetSource(bool fromList, uint64_t sourceSteam);
	bool FromList();
	uint64_t SourceSteam();
	bool Publish(const JobInfo& job);
	// Each frame: starts workers still to be started, restarts one that died or stopped
	// answering and returns its replay to the queue.
	void Supervise();
	// While held, Supervise starts no new copy (the ones running carry on). The main copy loads
	// its first replay alone: with every copy booting at the same time that load took 25 s on
	// a fast PC, and over the build's limits on slower ones (2026-12-21).
	void HoldLaunches(bool hold);
	void Stop(StopReason reason);
	// Detaches (main: the workers have been told to stop and end by themselves).
	void Close();
	int Unclaimed();    // replays in the queue nobody has taken
	int Claimed();      // replays being played right now

	// ---- both -----------------------------------------------------------------------------
	bool Active();      // attached to a farm (main or worker)
	bool IsMain();
	// Takes the next replay nobody has; false when there is none right now.
	bool Claim(JobInfo& job, int& index);
	// The battle this copy has up (-1 none): Claim prefers replays of the same key and leaves
	// the keys of other copies to them.
	void SetBattleKey(int key);
	void Report(int index);   // the replay was dealt with (recorded, rejected or skipped)
	// A build: a copy about to write a replay into the bot takes one of the request's places first
	// and writes it only if it got one, so the copies together never write more than asked. The
	// main copy stops the build on the copies' counters, and a copy counts a replay only once it
	// is packed and written (100 ms and more): every copy that reached a replay's end while the
	// others brought the count to the goal wrote one more (10 asked -> 11 or 14, 9.0.1).
	// ReleaseRecord gives the place back when nothing was written. RecordsLeft: places not taken.
	bool ReserveRecord();
	void ReleaseRecord();
	int RecordsLeft();
	void Heartbeat(const Counters& mine);
	StopReason Stopped();
	Totals GetTotals();
	// The request, for a worker.
	uint64_t SteamId();
	int Character();
	int ReplayTarget();
	std::string PlayerName();
	std::wstring TestPlan();   // "" = a build
}
