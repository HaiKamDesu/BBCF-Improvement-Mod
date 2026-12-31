#pragma once

#include "ReplayDb.h"

#include <cstdint>
#include <string>
#include <vector>

// Builds a replay-trained bot end to end (feature/replay-ai): finds the player's replays on the
// community database, downloads them, plays each one through the game's own simulation at
// turbo speed in the replay theater, and records the player's side of every fight frame into
// the bot's folder (BotRecorder / BotData).
//
// Network work runs on a worker thread; everything that touches the game runs from OnFrame on
// the game thread.
namespace BotBuilder
{
	// ---- player search (for the UI) -----------------------------------------------------------
	void StartSearch(const std::string& query);
	bool SearchRunning();
	// Copy of the last finished search. error is empty on success.
	void GetSearchResults(std::vector<ReplayDb::PlayerMatch>& out, std::string& error);

	// ---- building -----------------------------------------------------------------------------
	struct Request
	{
		uint64_t steamId = 0;
		std::string playerName;   // UTF-8, also the database name filter
		int character = -1;
		int opponent = -1;        // only replays against this character (-1 any)
		int replayCount = 50;
		// Every matchup at once (an all-rounder): perOpponent[c] new replays against character c,
		// the newest of each, instead of the newest replays whatever the matchup (which are
		// mostly the matchups the player plays most). replayCount is their sum. Empty = off.
		std::vector<int> perOpponent;
		// Only replays played in this range of dates (year*10000 + month*100 + day, inclusive;
		// 0 = open end): the bot of a player as they were in some era.
		int dateFrom = 0, dateTo = 0;
		bool winsOnly = false;    // only matches the player won
		bool fromList = false;    // record the bot's list.txt (BotList) instead of searching the player's replays
		// Another player's replays into this bot (its menu: Add replays > From another player):
		// whose replays are searched, recorded on their side; 0 = the bot's own player.
		uint64_t sourceSteam = 0;
		int workers = -1;         // extra hidden copies of the game to build with (BotFarm); -1 = as many as this PC takes
	};

	// Only the downloads of a build, in the background, from anywhere in the game: lists the
	// replays the request asks for and fetches them into the cache, so that a later build
	// finds them there and has nothing to wait for. Starting a build stops it (the build
	// downloads whatever is still missing itself).
	struct DownloadStatus
	{
		bool active = false;      // listing or downloading right now
		bool finished = false;    // the last one ran to its end
		uint64_t steamId = 0;
		int character = -1;
		int found = 0;            // replays listed for the request
		int downloaded = 0;       // of those, in the cache now
		int failed = 0;
		std::string message;
	};
	bool StartDownload(const Request& request, std::string& whyNot);
	void CancelDownload();
	DownloadStatus GetDownload();

	// False (with a reason) when a build cannot start right now.
	bool Start(const Request& request, std::string& whyNot);
	// Records every replay the bot is made of again, at the current recording version
	// (BotData::kSegmentVersion: what the bot sees of a fight grows with it). The old recordings
	// are kept beside the new ones (*.before_rerecord). Follow it with BotPipeline::FollowBuild
	// so the bot is trained and tested again.
	bool StartRerecord(uint64_t steamId, int character, std::string& whyNot);
	// The oldest recording version in the bot's frames.bin (0 = none), and how many replays.
	int RecordingVersion(uint64_t steamId, int character, int* replays = nullptr);
	void Cancel();
	// A worker copy joins the build another copy started (BotFarm).
	bool StartFarmWorker(std::string& whyNot);
	// Dev: plays an evaluation plan (BotEval) through the same replay queue instead of building.
	// resume: a test the build steps play (BotPipeline), which goes on where it stopped when the game crashed or was
	// closed in it (BotEval::PrepareResume); playedBefore: how many of its replays were played then (-1 = it starts
	// clean). Without it, the plan plays from its first replay, as always.
	bool StartEval(const std::wstring& planPath, std::string& whyNot, bool resume = false, int* playedBefore = nullptr);

	enum Stage
	{
		Stage_Idle,
		Stage_Collecting,   // asking the database for the player's replays
		Stage_Running,      // downloading and playing them
		Stage_Done,
		Stage_Failed,
		Stage_Cancelled,
	};

	struct Status
	{
		Stage stage = Stage_Idle;
		Request request;
		int found = 0;          // replays the database gave for this player and character
		int downloaded = 0;
		int recorded = 0;       // replays played and written to the bot
		int skipped = 0;        // downloads or plays that failed (desyncs included)
		int desynced = 0;       // replays that stopped following their recording in round 1 (dropped)
		int partial = 0;        // replays that desynced later: their verified rounds were kept
		long long frames = 0;   // fight frames written this build
		float progress = 0.f;   // 0..1 overall
		std::string message;    // what is happening right now, for the UI
		double secondsPerReplay = 0.0;   // per replay tried (usable or not)
		double elapsedSeconds = 0.0;
		double etaSeconds = 0.0;         // estimated time left
		float replayProgress = 0.f;      // 0..1 through the replay being played
		int copies = 1;                  // copies of the game building right now (this one included)
		int doneAll = -1;                // a test over several copies: replays done by all of them (-1: see recorded)
	};
	Status GetStatus();
	bool Busy();
	// The game's BB_Assert box came up (ExitDiagnostics' MessageBoxA hook): during a build or test the
	// replay being played goes on the rejected list (not in tests) and the game ends (it does not
	// return then); false = not building, show the box as usual.
	bool OnGameAssert(const char* text);

	// Whether the game is somewhere a build can start from (main menu or replay theater,
	// offline).
	bool CanStartHere(std::string& whyNot);

	// Every rendered frame (EndScene).
	void OnFrame();

	// Plays one replay file for the user to watch (the replay browser): takes the game from
	// the main menu to the replay theater if needed and starts the file there, exactly as the
	// theater's own Play does. False with a reason when it cannot be started from here.
	bool WatchReplay(const std::wstring& path, std::string& whyNot);
	// Leaves the battle being played so a replay can start ("Watch in-game" from the website, Play
	// now): only an offline Training, Versus or replay theater battle (never online, nor a mode
	// whose progress would be lost). The battle is torn down as a build leaves its replays, then the
	// engine goes straight to the replay theater, where WatchReplay can start. False with a reason.
	bool LeaveBattleForReplay(std::string& whyNot);
	// Whether LeaveBattleForReplay would work here now (the same reasons), without leaving.
	bool CanLeaveBattleForReplay(std::string& whyNot);
	// A build is running frames nobody needs to see (a replay's character intros): the D3D
	// wrapper draws and presents nothing for them.
	bool FastFrames();

	// Dev, speed test of several copies of the game at once: a copy started with
	// BBCF_IM_WORKER=<n> boots to the main menu, plays the evaluation plan named on the first
	// line of BBCF_IM\replayai_worker_<n>.txt, and ends its process when the plan is done.
	void WorkerOnFrame();

	// Turbo budget per rendered frame while building (ms).
	void SetBudgetMs(int ms);
	int GetBudgetMs();
}
