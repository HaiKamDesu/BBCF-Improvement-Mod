#include "BotBuilder.h"
#include "BotList.h"
#include "BotData.h"
#include "BotEval.h"
#include "BotFarm.h"
#include "BotRuntime.h"
#include "BotRecorder.h"
#include "ReplaySim.h"

#include "Core/Localization.h"
#include "Core/crashdump.h"
#include "Core/OfflineMode.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Game/ReplayFiles/ReplayFile.h"
#include "Game/SnapshotApparatus/SnapshotApparatus.h"
#include "Game/characters.h"
#include "Game/gamestates.h"

#include <Windows.h>
#include <wininet.h>
#include <atomic>
#include <deque>
#include <share.h>
#include <functional>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <algorithm>
#include <set>
#include <thread>
#include <unordered_map>

namespace BotBuilder
{
namespace
{
	// Scene ids (engine +0x10C) and game modes this file cares about.
	constexpr int kSceneReplayTheater = 0x1A;
	constexpr int kSceneVsSplash = 0xE;
	constexpr int kSceneMainMenu = 0x1B;
	constexpr int kModeMainMenu = 0xD;

	// How deep to dig for one player's replays: pages of 100 results each.
	constexpr int kMaxPagesToScan = 60;
	// Waits on the game, in rendered frames (60 per second).
	// Waits on the game, in real time: a hidden worker copy renders nothing and runs
	// hundreds of frames a second while it loads, so counting frames gave up on replays that
	// were still loading ("never started", 4 of 60 in a build with three workers).
	constexpr ULONGLONG kStartTimeoutMs = 60000;
	constexpr ULONGLONG kNavigateTimeoutMs = 30000;
	// The same waits while the game is visibly loading (a scene on its way, a battle loading or
	// playing out). Nobody can leave the menus during a build (its input is muted), so a slow
	// load is only slow: with 30 / 60 s a cold first load with the worker copies booting gave up
	// and said "Left the menus during the build" with the player in the replay theater (six
	// players on 9.0, 2026-12-21). This limit is only for a game that is truly stuck.
	constexpr ULONGLONG kLoadingTimeoutMs = 5 * 60000;
	// The worker copies start once this copy's first replay has loaded, or after this long.
	constexpr ULONGLONG kHoldLaunchesMaxMs = 45000;

	enum JobState { Job_Pending, Job_Ready, Job_Failed, Job_Played };
	struct Job
	{
		ReplayDb::Entry entry;
		int side = 0;
		JobState state = Job_Pending;
		int planIndex = -1;   // a test: the replay's place in the plan
	};

	std::mutex g_mutex;   // guards everything below that the worker touches
	std::vector<Job> g_jobs;
	std::vector<Job> g_fetch;              // main copy of a farm: what the download thread collects
	bool g_collectDone = false;
	bool g_workerDone = true;
	std::string g_workerError;
	bool g_exhausted = false;              // no more replays of this player to fetch
	std::string g_usualName;               // the name the player used most in the collected replays
	std::atomic<int> g_moreWanted{ 0 };    // game thread -> worker: fetch this many more
	std::atomic<bool> g_cancel{ false };

	Status g_status;      // game thread writes; UI reads through GetStatus (same thread)

	// Search
	std::mutex g_searchMutex;
	std::atomic<bool> g_searchRunning{ false };
	std::vector<ReplayDb::PlayerMatch> g_searchResults;
	std::string g_searchError;

	// Game-thread state machine while running.
	enum Sub { Sub_Navigate, Sub_WaitStart, Sub_Playing, Sub_Teardown, Sub_Reuse };
	Sub g_sub = Sub_Navigate;
	// Replay files are fetched this many at a time. The file server answers a request only
	// after 15-40 s (it varies by the hour; about 1 s on 2026-11-14) and that is a wait per
	// request, so what comes through is the number of requests in flight divided by that
	// wait. Measured 2026-11-15 with files asked for together: 6 in 16 s, 16 in 42 s, 32 in
	// 34 s, and of 48 the server refused 10 (HTTP 429) and served 38 in 45 s. Thirty-two stay
	// under what it refuses; a refused or failed request waits before it is asked again.
	constexpr int kDownloadThreads = 32;
	void AllowParallelDownloads()
	{
		DWORD connections = kDownloadThreads + 2;
		InternetSetOptionW(nullptr, INTERNET_OPTION_MAX_CONNS_PER_SERVER, &connections, sizeof(connections));
		InternetSetOptionW(nullptr, INTERNET_OPTION_MAX_CONNS_PER_1_0_SERVER, &connections, sizeof(connections));
	}
	// Battle reuse (see ReuseOnBattleStart): matchup and stage of the battle that is up, -1
	// when its start was not saved; and "the next replay goes into it at the next update".
	int g_reuseKey = -1;
	bool g_reusePending = false;
	int g_introFrames = 0, g_introFastFrames = 0;   // of the replay being played, for the timing log
	bool g_eval = false;      // playing an evaluation plan (BotEval), not building a bot
	bool g_evalSidesKnown = false;   // every exam replay's side came from the bot's recordings (StartEval)
	bool g_evalHasOpp = false; // ... and its opponent is played by a second bot (BotEval::Plan::oppSteamId)

	// A test over hidden copies of the game (StartEval), on the queue a build uses (BotFarm, the
	// number of copies tuned the same way): every copy loads the whole plan, plays the replays it
	// claims under their place in the plan (the bot's seed, the log's job column) and logs them to
	// <plan>.copy<pid>.out.csv; when the test is over the logs are put together, in plan order, as
	// the plan's log. g_evalWholePlan: the plan of the test this copy plays.
	std::wstring g_evalWholePlan;
	// A test that may go on after it was cut short (StartEval, resume; BotEval::PrepareResume): this copy logs to its
	// copy log as well, and the logs (the kept ones of the runs that stopped too) are put together at the end.
	bool g_evalMerge = false;
	bool MergeTestLogs(std::string& error);
	void PlayTest(const BotEval::Plan& plan);
	std::wstring CopyLogPath(const std::wstring& plan) { return plan + L".copy" + std::to_wstring(GetCurrentProcessId()); }
	// Building with several copies of the game (BotFarm). Every copy plays what it claims
	// from the shared queue: g_jobs holds this copy's claimed replays (g_farmIndex = their
	// place in the queue). In the main copy the download thread fills g_fetch instead, and
	// the game thread publishes what is downloaded.
	bool g_farm = false;
	bool g_farmDone = false;          // main copy: the build reached its goal (stop is a success, not a cancel)
	std::vector<int> g_farmIndex;
	size_t g_published = 0, g_reported = 0;
	int g_nextJob = 0;
	int g_moreAskedAt = -1;   // job count when more replays were last asked for
	int g_currentJob = -1;
	int g_waitFrames = 0;
	bool g_launchesHeld = false;   // BotFarm::HoldLaunches is on for this build
	ULONGLONG g_launchesHeldSinceMs = 0;
	// The start / navigate limits. Dev builds only: BBCF_IM\ReplayAI\waitlimits.txt
	// "<startMs> <navigateMs> [legacy]" shortens them, so the slow-load failure happens on any
	// PC; legacy 1 = the 9.0 rules (no allowance for loading, copies start at once), to compare.
	ULONGLONG g_startLimitMs = kStartTimeoutMs, g_navigateLimitMs = kNavigateTimeoutMs;
	bool g_legacyWaits = false;
	void LoadWaitLimits()
	{
		g_startLimitMs = kStartTimeoutMs;
		g_navigateLimitMs = kNavigateTimeoutMs;
		g_legacyWaits = false;
#ifdef BBCF_DEV_TOOLS
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\waitlimits.txt").c_str(), L"rb") == 0 && f)
		{
			unsigned long long start = 0, navigate = 0;
			int legacy = 0;
			if (fscanf_s(f, "%llu %llu %d", &start, &navigate, &legacy) >= 2 && start > 0 && navigate > 0)
			{
				g_startLimitMs = start;
				g_navigateLimitMs = navigate;
				g_legacyWaits = legacy != 0;
				LOG(1, "[BotBuilder] dev wait limits: start %llu ms, navigate %llu ms%s\n", start, navigate, g_legacyWaits ? ", 9.0 rules" : "");
			}
			fclose(f);
		}
#endif
	}
	// The limit of a start / navigate wait: much longer while the game is visibly loading.
	ULONGLONG WaitLimit(ULONGLONG normal, bool loading)
	{
		return loading && !g_legacyWaits ? kLoadingTimeoutMs : normal;
	}
	// Counts this frame of the current wait (g_waitFrames is reset to 0 when a wait begins)
	// and says whether the wait has lasted longer than limitMs. The time counts frame by frame,
	// at most kWaitStepMs for one frame: time alone gave up on the first frame after a long stall
	// (a PC back from sleep, the disk busy with the farm copies, an antivirus scan): "left the
	// menus" with the player in the replay theater; a suspect for three 9.0 reports, not proven).
	// A hidden worker (about 2 frames a second) still waits its limit in real time; asking for
	// 5 frames per second of the limit made its 5-minute loading limit last 12.5 minutes.
	constexpr ULONGLONG kWaitStepMs = 1000;
	ULONGLONG g_waitLastMs = 0, g_waitCountedMs = 0;
	bool WaitedLongerThan(ULONGLONG limitMs)
	{
		const ULONGLONG now = GetTickCount64();
		if (++g_waitFrames <= 1)
			g_waitCountedMs = 0;
		else
			g_waitCountedMs += (std::min)(now - g_waitLastMs, kWaitStepMs);
		g_waitLastMs = now;
		return g_waitCountedMs > limitMs;
	}
	bool g_requestedTheater = false;
	int g_previousBudget = 0;
	int g_budgetMs = 80;   // ms of extra replay ticks per rendered frame: the build window redraws ~11 times a second, which is plenty for a progress bar, and the render overhead drops from ~20% to ~7%
	// A hidden worker copy draws nothing anyone sees: every rendered frame there is overhead (the
	// frame's draw on the null device, the overlay, the message pump: 12.6 ms each, 13% of a
	// replay's play time at 80 ms, 2026-11-20). Workers run this long between frames instead
	// (BBCF_IM\ReplayAI\workerbudget.txt: another value, to compare); their heartbeat is per
	// frame, far inside its silence limit (BotFarm kSilenceTimeoutMs).
	int BuildBudgetMs()
	{
		if (!BotFarm::Active() || BotFarm::IsMain())
			return g_budgetMs;
		int ms = 500;
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\workerbudget.txt").c_str(), L"rb") == 0 && f)
		{
			if (fscanf_s(f, "%d", &ms) != 1 || ms < 20)
				ms = 500;
			fclose(f);
		}
		return ms;
	}
	ULONGLONG g_buildStartMs = 0;
	ULONGLONG g_replayStartMs = 0;
	ULONGLONG g_firstReplayMs = 0;   // when the first replay of the build started loading
	// Where one replay's time goes (logged per replay): load = start to the battle running,
	// intro = to the first fight frame, play = to the match being decided, leave = from there
	// to the next replay's start.
	ULONGLONG g_tStart = 0, g_tBattle = 0, g_tFight = 0, g_tOver = 0;

	char* Base() { return GetBbcfBaseAdress(); }
	int* TheaterMenu() { return (int*)(Base() + ADDR_ReplayTheaterMenu); }
	int EngineInt(uintptr_t off) { return *(int*)(Base() + ADDR_EngineSingleton + off); }

	bool SceneRunning(int scene)
	{
		return g_gameVals.pGameState && *g_gameVals.pGameState == scene &&
			EngineInt(OFFSET_Engine_SceneStep) == 9 && EngineInt(OFFSET_Engine_TransitionLock) == 0;
	}

	bool SceneRunningOrLeaving(int scene)
	{
		return g_gameVals.pGameState && *g_gameVals.pGameState == scene;
	}

	// The battle scene between its Init and the first running frame (scene steps 3..8).
	bool SceneLoading()
	{
		const int step = EngineInt(OFFSET_Engine_SceneStep);
		return g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch && step >= 3 && step <= 8;
	}

	// The game is on its way somewhere (a scene requested, loading or in transition), on the
	// VS splash a replay passes through, or in a battle (a replay loading or playing out; it
	// ends in the theater by itself).
	bool GameBusyLoading()
	{
		if (!g_gameVals.pGameState)
			return false;
		return *g_gameVals.pGameState == GameState_InMatch || *g_gameVals.pGameState == kSceneVsSplash ||
			EngineInt(OFFSET_Engine_SceneStep) != 9 || EngineInt(OFFSET_Engine_TransitionLock) != 0 ||
			EngineInt(OFFSET_Engine_SceneRequest) != 0;
	}

	// The worker copies wait for this copy's first replay (BotFarm::HoldLaunches).
	void HoldWorkerLaunches()
	{
		if (g_legacyWaits)
			return;
		g_launchesHeld = true;
		g_launchesHeldSinceMs = GetTickCount64();
		BotFarm::HoldLaunches(true);
	}
	void ReleaseWorkerLaunches(const char* why)
	{
		if (!g_launchesHeld)
			return;
		g_launchesHeld = false;
		LOG(1, "[BotBuilder] the worker copies start now (%s, %llu ms after the build began)\n", why, GetTickCount64() - g_launchesHeldSinceMs);
		BotFarm::HoldLaunches(false);
	}

	bool TheaterIdle()
	{
		if (!SceneRunning(kSceneReplayTheater))
			return false;
		const int* m = TheaterMenu();
		return m[1] < 0 && m[3] == 0 && m[4] == 0 && m[6] == 0;
	}

	bool AtMainMenu()
	{
		return SceneRunning(kSceneMainMenu) && g_gameVals.pGameMode && *g_gameVals.pGameMode == kModeMainMenu;
	}

	// Downloads for a list handed out in order (take), each file reported as it lands (landed).
	// With the database's own API, up to a thousand files per request (ReplayDb::DownloadMany), the
	// first request small so the first replays are there at once, at most kBundlesInFlight at
	// a time; whatever a bundle did not have (a server that does not hold the file) goes to the
	// one-file-per-request downloads, which every thread takes before a new bundle. Without the
	// API, one file per request (kDownloadThreads at a time). Several threads run FetchLoop on
	// one Fetcher; each returns when nothing is left to take.
	struct Fetcher
	{
		std::mutex mutex;
		std::deque<std::pair<size_t, std::string>> singles;
		int bundlesInFlight = 0;
		bool firstBundle = true;
	};
	constexpr int kBundlesInFlight = 2;
	void FetchLoop(Fetcher& f, const std::function<bool(size_t&, std::string&)>& take,
		const std::function<void(size_t, bool)>& landed, const std::function<bool()>& go)
	{
		const bool bundles = ReplayDb::HasV2();
		while (go())
		{
			std::pair<size_t, std::string> one;
			bool haveOne = false, bundle = false;
			size_t wantBundle = 0;
			{
				std::lock_guard<std::mutex> lock(f.mutex);
				if (!f.singles.empty())
				{
					one = f.singles.front();
					f.singles.pop_front();
					haveOne = true;
				}
				else if (bundles && f.bundlesInFlight < kBundlesInFlight)
				{
					bundle = true;
					// the first one small so the first replays are there at once, then as
					// many as one request takes (ReplayDb::DownloadMany)
					wantBundle = f.firstBundle ? 20 : 1000;
					f.firstBundle = false;
					++f.bundlesInFlight;
				}
			}
			if (!haveOne && !bundle && bundles)
			{
				// every bundle slot busy and nothing left over yet: wait for one of them
				Sleep(20);
				continue;
			}
			if (!haveOne && !bundles)
				haveOne = take(one.first, one.second);
			if (haveOne)
			{
				std::string error;
				const bool ok = ReplayDb::Download(one.second, error);
				if (!ok)
					LOG(1, "[BotBuilder] download %s failed: %s\n", one.second.c_str(), error.c_str());
				landed(one.first, ok);
				continue;
			}
			if (!bundles)
				return;   // nothing left to take
			std::vector<size_t> index;
			std::vector<std::string> names;
			size_t i;
			std::string name;
			while (names.size() < wantBundle && take(i, name))
			{
				index.push_back(i);
				names.push_back(name);
			}
			if (names.empty())
			{
				std::lock_guard<std::mutex> lock(f.mutex);
				--f.bundlesInFlight;
				if (f.singles.empty() && f.bundlesInFlight == 0)
					return;   // nothing to take, nothing in flight
				continue;
			}
			std::vector<bool> done;
			const int got = ReplayDb::DownloadMany(names, done);
			LOG(1, "[BotBuilder] bundle: %d of %zu came in one request\n", got, names.size());
			std::lock_guard<std::mutex> lock(f.mutex);
			--f.bundlesInFlight;
			for (size_t k = 0; k < names.size(); ++k)
				if (done[k])
					landed(index[k], true);
				else
					f.singles.push_back({ index[k], names[k] });
		}
	}

	// The player played this one with Stylish controls: their inputs there are the game's
	// auto-combo button, not the moves they meant, and teach the bot nonsense (Ð 2026-12-21).
	// Only a side known to be Stylish is left out; servers without the header data (-1) keep
	// everything. Done here rather than with the database's own stylish filter, which only
	// servers with replay_filters 2 understand.
	bool PlaysStylish(const ReplayDb::Entry& e, int side)
	{
		return (side == 0 ? e.p1Stylish : e.p2Stylish) == 1;
	}

	// Every matchup at once (Request::perOpponent): each opponent's newest replays up to its
	// count, asked of the database one opponent at a time (a page or two each, where reading
	// the player's whole list for their rare matchups would take hundreds). In order: the
	// counts taken one matchup at a time in turn, so a build stopped early is still balanced,
	// then about a quarter more of each as spares for replays that do not play back.
	std::vector<Job> ListPerOpponent(const Request& req, const std::function<bool()>& go, std::set<std::string>& seen,
		std::map<std::string, int>& names, int& pages, std::string& error)
	{
		const uint64_t player = req.sourceSteam ? req.sourceSteam : BotData::RealSteam(req.steamId);
		const size_t n = req.perOpponent.size();
		std::vector<std::vector<Job>> wanted(n), spares(n);
		for (size_t c = 0; c < n && go(); ++c)
		{
			const int need = req.perOpponent[c];
			if (need <= 0)
				continue;
			const int extra = (std::max)(2, need / 4);
			int page = 0, maxPage = 1;
			while (go() && (int)(wanted[c].size() + spares[c].size()) < need + extra && page < maxPage && page < kMaxPagesToScan)
			{
				std::vector<ReplayDb::Entry> entries;
				ReplayDb::Filter filter;
				filter.steamId = player;
				filter.character = req.character;
				filter.opponent = (int)c;
				if (!ReplayDb::QueryPage(filter, page, 100, entries, maxPage, error))
					break;
				++page;
				++pages;
				bool anyInOrAfter = entries.empty() || req.dateFrom == 0;
				for (const ReplayDb::Entry& e : entries)
				{
					const int date = ReplayDb::DateKey(e.datetime);
					if (req.dateFrom && (date == 0 || date >= req.dateFrom))
						anyInOrAfter = true;
					if (date && ((req.dateFrom && date < req.dateFrom) || (req.dateTo && date > req.dateTo)))
						continue;
					int side = -1;
					if (e.p1Steam == player && e.p1Char == req.character) side = 0;
					else if (e.p2Steam == player && e.p2Char == req.character) side = 1;
					if (side < 0 || (side == 0 ? e.p2Char : e.p1Char) != (int)c || !seen.insert(e.filename).second)
						continue;
					if (req.winsOnly && e.winner != side)
						continue;
					if (PlaysStylish(e, side))
						continue;
					names[side == 0 ? e.p1 : e.p2]++;
					if (!ReplayDb::PlayerAllowsBots(player) || BotRecorder::AlreadyTried(req.steamId, req.character, e.filename))
						continue;
					Job j;
					j.entry = e;
					j.side = side;
					if ((int)wanted[c].size() < need)
						wanted[c].push_back(j);
					else if ((int)spares[c].size() < extra)
						spares[c].push_back(j);
				}
				if (!anyInOrAfter)
					break;   // everything further is older still
			}
			LOG(1, "[BotBuilder] every matchup: %d of %d wanted against %s (%d spares)\n", (int)wanted[c].size(), need,
				getCharacterNameByIndexA((int)c).c_str(), (int)spares[c].size());
		}
		std::vector<Job> out;
		for (std::vector<std::vector<Job>>* part : { &wanted, &spares })
			for (size_t k = 0;; ++k)
			{
				bool any = false;
				for (size_t c = 0; c < n; ++c)
					if (k < (*part)[c].size())
					{
						out.push_back((*part)[c][k]);
						any = true;
					}
				if (!any)
					break;
			}
		return out;
	}

	// Finds the player's replays page by page and downloads them. The first batch is the
	// requested count plus a few spares; after that it fetches more whenever the game thread
	// asks (g_moreWanted), because some uploads do not play back correctly even in the game's
	// own theater and get dropped. It runs until the build ends (g_cancel).
	void WorkerMain(Request req)
	{
		std::vector<Job>& g_jobs = g_farm ? g_fetch : BotBuilder::g_jobs;   // the list this thread fills
		std::set<std::string> seen;
		std::deque<Job> backlog;   // matching replays from fetched pages, not handed out yet
		std::map<std::string, int> names;   // how often each name of the player appears
		int page = 0, maxPage = 1;
		std::string error;
		int handedOut = 0;

		// Moves up to `want` new jobs into g_jobs, fetching pages as needed; returns how many.
		// The pool: the replays to record are listed in BBCF_IM\ReplayAI\Pool\todo.txt (one id
		// per line, optionally "<id> <winner 0/1> <p1 character> <p2 character>"), in order;
		// the ones a pool folder already has or gave up on are skipped. Nothing is asked of the
		// database: the files come from the archive or the cache.
		const bool pool = BotData::IsPool(req.steamId);
		const bool list = BotData::IsList(req.steamId) || req.fromList;   // a bot from a replay search (or replays added from one): its list.txt says what to record
		std::deque<Job> poolList;
		if (list)
		{
			for (const BotList::Pick& p : BotList::ReadList(req.steamId, req.character))
			{
				if (BotRecorder::AlreadyTried(req.steamId, req.character, p.id))
					continue;
				Job j;
				j.entry.filename = p.id;
				j.entry.winner = p.winner;
				j.entry.p1Char = p.character[0];
				j.entry.p2Char = p.character[1];
				j.side = p.side;
				poolList.push_back(j);
			}
			if (poolList.empty())
				error = L("every replay of this bot's list is already recorded");
			LOG(1, "[BotBuilder] list bot: %zu replays to record\n", poolList.size());
		}
		else if (pool)
		{
			std::set<std::string> have;
			for (int shard = 0; shard < 16; ++shard)
			{
				const std::wstring folder = BotData::BotFolder(req.steamId, shard);
				for (const wchar_t* name : { L"\\replays.txt", L"\\rejected.txt" })
				{
					FILE* f = nullptr;
					if (_wfopen_s(&f, (folder + name).c_str(), L"rb") != 0 || !f)
						continue;
					char line[256];
					while (fgets(line, sizeof(line), f))
						have.insert(std::string(line, strcspn(line, "\t\r\n ")));
					fclose(f);
				}
			}
			FILE* f = nullptr;
			if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\Pool\\todo.txt").c_str(), L"rb") == 0 && f)
			{
				char line[256];
				while (fgets(line, sizeof(line), f))
				{
					Job j;
					char name[64] = {};
					int winner = -1, c1 = -1, c2 = -1;
					if (sscanf_s(line, "%63s %d %d %d", name, (unsigned)sizeof(name), &winner, &c1, &c2) < 1 || have.count(name))
						continue;
					j.entry.filename = name;
					j.entry.winner = winner;
					j.entry.p1Char = c1;
					j.entry.p2Char = c2;
					j.side = 0;
					poolList.push_back(j);
				}
				fclose(f);
			}
			else
				error = "BBCF_IM\\ReplayAI\\Pool\\todo.txt is missing";
			LOG(1, "[BotBuilder] pool: %zu replays to record (%zu already done or given up on)\n", poolList.size(), have.size());
		}
		bool perOpponentListed = false;
		auto collect = [&](int want) {
			if (!pool && !list && !req.perOpponent.empty())
			{
				if (!perOpponentListed)
				{
					perOpponentListed = true;
					for (const Job& j : ListPerOpponent(req, [] { return !g_cancel.load(); }, seen, names, page, error))
						backlog.push_back(j);
				}
				int added = 0;
				std::lock_guard<std::mutex> lock(g_mutex);
				int best = 0;
				for (const auto& kv : names)
					if (kv.second > best && !kv.first.empty())
					{
						best = kv.second;
						g_usualName = kv.first;
					}
				while (added < want && !backlog.empty())
				{
					g_jobs.push_back(backlog.front());
					backlog.pop_front();
					++added;
				}
				if (backlog.empty())
					g_exhausted = true;
				return added;
			}
			if (pool || list)
			{
				int added = 0;
				std::lock_guard<std::mutex> lock(g_mutex);
				while (added < want && !poolList.empty())
				{
					g_jobs.push_back(poolList.front());
					poolList.pop_front();
					++added;
				}
				if (poolList.empty())
					g_exhausted = true;
				return added;
			}
			while (!g_cancel && (int)backlog.size() < want && page < maxPage && page < kMaxPagesToScan)
			{
				std::vector<ReplayDb::Entry> entries;
				// By Steam ID: every replay of the player whatever name they had then.
				ReplayDb::Filter filter;
				const uint64_t player = req.sourceSteam ? req.sourceSteam : BotData::RealSteam(req.steamId);
				filter.steamId = player;
				filter.character = req.character;
				filter.opponent = req.opponent;
				if (!ReplayDb::QueryPage(filter, page, 100, entries, maxPage, error))
					break;
				++page;
				// The database lists newest first: a page that is all older than the range ends it.
				bool anyInOrAfter = entries.empty() || req.dateFrom == 0;
				for (const ReplayDb::Entry& e : entries)
				{
					const int date = ReplayDb::DateKey(e.datetime);
					if (req.dateFrom && (date == 0 || date >= req.dateFrom))
						anyInOrAfter = true;
					if (date && ((req.dateFrom && date < req.dateFrom) || (req.dateTo && date > req.dateTo)))
						continue;
					int side = -1;
					if (e.p1Steam == player && e.p1Char == req.character) side = 0;
					else if (e.p2Steam == player && e.p2Char == req.character) side = 1;
					if (side < 0 || !seen.insert(e.filename).second)
						continue;
					if (req.opponent >= 0 && (side == 0 ? e.p2Char : e.p1Char) != req.opponent)
						continue;
					if (req.winsOnly && e.winner != side)
						continue;
					if (PlaysStylish(e, side))
						continue;
					names[side == 0 ? e.p1 : e.p2]++;
					if (!ReplayDb::PlayerAllowsBots(player))
						continue;
					if (BotRecorder::AlreadyTried(req.steamId, req.character, e.filename))
						continue;
					Job j;
					j.entry = e;
					j.side = side;
					backlog.push_back(j);
				}
				if (!anyInOrAfter)
					page = maxPage;   // everything further is older still
			}
			int added = 0;
			std::lock_guard<std::mutex> lock(g_mutex);
			// A bot is named after what the player is usually called, not the newest name
			// (which can be a joke handle for a week).
			int best = 0;
			for (const auto& kv : names)
				if (kv.second > best && !kv.first.empty())
				{
					best = kv.second;
					g_usualName = kv.first;
				}
			while (added < want && !backlog.empty())
			{
				g_jobs.push_back(backlog.front());
				backlog.pop_front();
				++added;
			}
			if (backlog.empty() && (page >= maxPage || page >= kMaxPagesToScan))
				g_exhausted = true;
			return added;
		};

		Fetcher fetcher;
		auto downloadNew = [&]() {
			FetchLoop(fetcher,
				[&](size_t& index, std::string& name) {
					std::lock_guard<std::mutex> lock(g_mutex);
					if (handedOut >= (int)g_jobs.size())
						return false;
					index = (size_t)handedOut++;
					name = g_jobs[index].entry.filename;
					return true;
				},
				[&](size_t index, bool ok) {
					std::lock_guard<std::mutex> lock(g_mutex);
					if (index < g_jobs.size() && g_jobs[index].state == Job_Pending)
						g_jobs[index].state = ok ? Job_Ready : Job_Failed;
				},
				[] { return !g_cancel.load(); });
		};

		const int first = collect(req.replayCount + (std::max)(3, req.replayCount / 4));
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_collectDone = true;
			if (first == 0)
				g_workerError = error.empty() ? L("no new replays of this player on this character") : error;
		}
		LOG(1, "[BotBuilder] collected %d replays in %d pages (database has %d pages for the filter)\n", first, page, maxPage);

		// Several downloads at a time. The file server answers a request only after 12-20 s
		// (measured 2026-11-15; about 1 s the day before), and it is a wait per request, not
		// a queue: six files asked for together all came in 15 s. One at a time, a build got
		// a replay every 18 s and the game sat in the theater waiting for each (kDownloadThreads).
		// The database's own API sends a hundred replays per request (FetchLoop), in the order
		// they are played, so the first ones are there at once.
		AllowParallelDownloads();
		while (!g_cancel)
		{
			{
				std::vector<std::thread> helpers;
				if (!pool)
					for (int i = 1; i < kDownloadThreads; ++i)
						helpers.emplace_back(downloadNew);
				downloadNew();
				for (std::thread& t : helpers)
					t.join();
			}
			const int more = g_moreWanted.exchange(0);
			if (more > 0)
			{
				const int added = collect(more);
				LOG(1, "[BotBuilder] %d more replays wanted, %d found (page %d of %d)\n", more, added, page, maxPage);
				continue;
			}
			Sleep(50);
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		g_workerDone = true;
	}

	int g_fileChar[2] = { -1, -1 };   // both characters of the replay file last loaded (LoadReplayData)
	std::string g_currentReplay;      // the replay file last loaded (OnGameAssert)

	// The "character" a replay's recording is filed under: the bot's, or for the pool the
	// folder its id falls in.
	int TargetCharacter(const std::string& filename)
	{
		return BotData::IsPool(g_status.request.steamId) ? BotData::PoolShard(filename) : g_status.request.character;
	}

	// The address space at the end of every replay: a long test (Ghost Bots' combo routes) plays hundreds in
	// one session beside the bots it loaded, and a crash for want of room shows here first.
	void LogAddressSpace()
	{
		char space[200], heaps[600];
		DescribeAddressSpaceForLog(space, sizeof(space));
		DescribeHeapsForLog(heaps, sizeof(heaps));
		LOG(1, "[BotBuilder] %s; %s\n", space, heaps);
	}

	// Every replay of a build is played on the training stage (54): one loaded battle serves
	// replays of every stage (battle reuse), and it is the lightest stage to simulate (2026-11-20:
	// 600 replays 207 s against 222-230 s on stage 16; a stage's own scene update costs 145 to
	// 1,087 us a frame). The stage only changes how long an intro nobody skipped lasts: it ends
	// with the stage's intro camera path, whose length the real stage's is written over
	// (ReplaySim::SetIntroCameraLength). BBCF_IM\ReplayAI\forcestage.txt names another stage, or
	// -1 for each replay's own.
	int ForcedStage()
	{
		static int stage = -2;
		if (stage == -2)
		{
			stage = 54;
			FILE* f = nullptr;
			if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\forcestage.txt").c_str(), L"rb") == 0 && f)
			{
				if (fscanf_s(f, "%d", &stage) != 1)
					stage = -1;
				fclose(f);
			}
			LOG(1, "[BotBuilder] every replay on stage %d\n", stage);
		}
		return stage;
	}

	// The intro camera path length of each stage, in frames (the static battle camera's +0x100;
	// measured from [ReplaySim] intro over lines, 2026-11-20). A stage not here keeps its own
	// battle. BBCF_IM\ReplayAI\stagelen.txt ("<stage id> <frames>" lines) adds or corrects.
	int StageIntroLength(int stage)
	{
		static std::map<int, int> lengths;
		static bool read = false;
		if (!read)
		{
			read = true;
			static const int kMeasured[][2] = { { 1, 699 }, { 2, 649 }, { 3, 699 }, { 4, 799 }, { 5, 599 }, { 6, 799 }, { 7, 699 }, { 8, 749 }, { 9, 898 }, { 10, 799 }, { 11, 499 }, { 12, 349 }, { 13, 599 }, { 14, 749 }, { 15, 849 }, { 16, 849 }, { 17, 699 }, { 18, 549 }, { 20, 849 }, { 24, 749 }, { 25, 749 }, { 26, 699 }, { 27, 649 }, { 28, 818 }, { 29, 649 }, { 30, 599 }, { 31, 549 }, { 32, 599 }, { 33, 649 }, { 34, 718 }, { 35, 649 }, { 36, 239 }, { 37, 449 }, { 38, 724 }, { 40, 849 }, { 43, 824 }, { 44, 749 }, { 45, 724 }, { 47, 524 }, { 49, 524 }, { 50, 499 }, { 52, 774 }, { 54, 399 }, { 60, 599 }, { 61, 549 }, { 62, 599 }, { 63, 449 }, { 64, 449 }, { 65, 599 }, { 66, 599 }, { 67, 599 }, { 68, 699 }, { 69, 549 }, { 70, 549 }, { 71, 599 }, { 72, 599 }, { 73, 599 }, { 74, 649 }, { 75, 599 }, { 76, 599 }, { 77, 239 }, { 78, 349 }, { 79, 599 }, { 80, 599 }, { 81, 599 }, { 82, 599 }, { 83, 599 }, { 84, 649 }, { 85, 599 }, { 86, 499 }, { 87, 649 }, { 88, 799 } };
			for (const auto& m : kMeasured)
				lengths[m[0]] = m[1];
			FILE* f = nullptr;
			if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\stagelen.txt").c_str(), L"rb") == 0 && f)
			{
				int id = 0, frames = 0;
				while (fscanf_s(f, "%d %d", &id, &frames) == 2)
					lengths[id] = frames;
				fclose(f);
			}
		}
		const auto it = lengths.find(stage);
		return it == lengths.end() ? -1 : it->second;
	}

	// The stage a replay is played on: the forced one, unless the real stage's intro length is
	// not known. A forced stage whose own camera path is shorter runs it longer: the path is
	// stepped by key (frame % key count, FUN_00566440), so past its last key the camera loops
	// its own path, and the round call puts the camera back before the fight either way.
	int PlayStage(int real)
	{
		const int forced = ForcedStage();
		if (forced < 0 || forced == real)
			return real;
		return StageIntroLength(real) > 0 && StageIntroLength(forced) > 0 ? forced : real;
	}

	// Reads the cached replay, decides the player's side from its header and unpacks it into the
	// game's replay manager (buffer + per-round input arrays), as the theater's file load does.
	bool LoadReplayData(const Job& job, int& side, std::string& error)
	{
		const std::wstring path = ReplayDb::CachePath(job.entry.filename);
		FILE* f = nullptr;
		if (path.empty() || _wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		{
			error = L("cache file missing");
			return false;
		}
		static ReplayFile file;
		const size_t got = fread(&file, 1, sizeof(file), f);
		fclose(f);
		if (got != sizeof(file) || file.valid == 0 || file.p1_toon >= 0x24 || file.p2_toon >= 0x24)
		{
			error = L("not a replay file");
			if (!g_eval)
				BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(job.entry.filename), job.entry.filename, "not a replay file");
			return false;
		}
		{
			// A side set up in a way no ordinary match is: the word at +0xC of each side's 0x14-byte
			// block (file 0x3B4 / 0x420; the battle slot's +0x534, set by the character select from
			// css+0xA1C == 2). 0 in all of 15,000 replays recorded for the Carl pool; a group of
			// Carl vs Tsubaki replays with 1 there sent the game's script engine into a name string
			// ("Effe" read as an opcode: BB_Assert in obj_BBScript.cpp line 170 from Scr_CommandSize),
			// and the game quits after that box, every time (2026-11-21).
			const unsigned char* raw = (const unsigned char*)&file;
			const uint32_t a = *(const uint32_t*)(raw + 0x3B4), b = *(const uint32_t*)(raw + 0x420);
			// ReplayAI\sidecheckoff.txt: plays them anyway (to test the assert handling, OnGameAssert)
			static const bool checkOff = GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\sidecheckoff.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
			if ((a != 0 || b != 0) && !checkOff)
			{
				error = L("this replay sets the characters up in a way the game cannot play back");
				LOG(1, "[BotBuilder] %s: side setup words %u / %u, not played\n", job.entry.filename.c_str(), a, b);
				if (!g_eval)
					BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(job.entry.filename), job.entry.filename, "unsupported side setup");
				return false;
			}
		}
		g_currentReplay = job.entry.filename;
		g_fileChar[0] = (int)file.p1_toon;
		g_fileChar[1] = (int)file.p2_toon;
		// The file's own header decides the side; the database listing is only a hint.
		side = job.side;
		// a test plan's seat override (a noted match the bot played in Kam's seat) names whose side it takes
		const uint64_t seat = g_eval ? BotEval::SeatSteam() : 0;
		const uint64_t player = seat ? seat : g_status.request.sourceSteam ? g_status.request.sourceSteam : BotData::RealSteam(g_status.request.steamId);
		if (!seat && BotData::IsPool(g_status.request.steamId))
			side = 0;   // a pool recording is P1's; whoever trains from it takes either player
		else if (!seat && (BotData::IsList(g_status.request.steamId) || g_status.request.fromList))
		{
			// The list says the side; the file must have the bot's character there.
			const int c = job.side == 0 ? (int)file.p1_toon : (int)file.p2_toon;
			if (c != g_status.request.character)
			{
				error = L("the bot's character is not on that side of this replay");
				if (!g_eval)
					BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(job.entry.filename), job.entry.filename, "character not on the listed side");
				return false;
			}
		}
		// an offline replay (a Ghost Bot match saved by RecordBotMatches, 2026-12-09) has no Steam ids: a test plan names
		// the side ("seatside"), and the bot's character must be there
		else if (g_eval && BotEval::SeatSide() >= 0 && file.p1_steamID64 == 0 && file.p2_steamID64 == 0 &&
			(int)(BotEval::SeatSide() == 0 ? file.p1_toon : file.p2_toon) == g_status.request.character)
			side = BotEval::SeatSide();
		else if (file.p1_steamID64 == player && (int)file.p1_toon == g_status.request.character) side = 0;
		else if (file.p2_steamID64 == player && (int)file.p2_toon == g_status.request.character) side = 1;
		else
		{
			error = L("the player is not in this replay");
			if (!g_eval)
				BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(job.entry.filename), job.entry.filename, "player not in replay");
			return false;
		}

		char* base = Base();
		char* manager = base + ADDR_ReplayManagerSingleton;
		memcpy(manager + OFFSET_ReplayManager_ReplayBuffer, &file, sizeof(file));
		if (ForcedStage() >= 0 && !g_eval)
		{
			uint32_t* stage = (uint32_t*)(manager + OFFSET_ReplayManager_ReplayBuffer + 0x3A0);   // the stage id
			const int real = (int)*stage, play = PlayStage(real);
			ReplaySim::SetIntroCameraLength(play != real ? StageIntroLength(real) : -1);
			*stage = (uint32_t)play;
		}
		using CopyInputsFn = int(__thiscall*)(void*);
		if (!((CopyInputsFn)(base + ADDR_Battle_CopyInputs))(manager))
		{
			error = L("the game refused the replay data");
			return false;
		}
		return true;
	}

	// First replay of a build, from the idle theater: the theater's own play path (0x006C2B70)
	// after its file load: the pre-play UI cleanup on [HudObjectManager + 0x29C4], then a
	// 30-frame fade-out with the matching countdown; its Leave then sets the match up.
	bool StartReplayFromTheater(const Job& job, int& side, std::string& error)
	{
		if (!LoadReplayData(job, side, error))
			return false;

		char* base = Base();
		using GetterFn = char* (__cdecl*)();
		using PrePlayFn = void(__thiscall*)(void*);
		using FadeOutFn = void(__cdecl*)(int frames);
		char* hud = ((GetterFn)(base + ADDR_HudObjectManagerGet))();
		void* prePlayObj = hud ? *(void**)(hud + OFFSET_HudObjectManager_TheaterObj) : nullptr;
		if (!prePlayObj)
		{
			error = L("the replay theater is not set up");
			return false;
		}
		((PrePlayFn)(base + ADDR_ReplayTheater_PrePlay))(prePlayObj);
		int* menu = TheaterMenu();
		menu[0] = 0;
		menu[1] = 0x1E;
		((FadeOutFn)(base + ADDR_Fade_StartOut))(0x1E);
		return true;
	}

	// Every replay after the first: straight from the torn-down battle into the next one,
	// without the theater. Runs once the teardown request has cleared (Scenes.md primitive A):
	// the theater's own Leave (0x006C2960) does the match setup exactly as after a Play (replay
	// mode, both sides human, both slot blocks from the replay header, BGM), and points the
	// engine at the VS splash, which goes straight to the battle instead.
	bool StartReplayChained(const Job& job, int& side, std::string& error)
	{
		if (!LoadReplayData(job, side, error))
			return false;

		char* base = Base();
		TheaterMenu()[0] = 0;   // Leave reads the chosen row: >= 0 means "play"
		using LeaveFn = void(__fastcall*)(void* scene);
		uint8_t dummyScene[0x40] = {};   // Leave only writes +0x14 (its own scene state)
		((LeaveFn)(base + ADDR_ReplayTheater_Leave))(dummyScene);
		// The theater fades out for 30 frames before it leaves, and the battle's opening waits
		// on the fade coming back in: without it the round starts 16 frames early and the
		// recorded inputs of those frames (a held walk) move the characters. Leave the fade
		// layer exactly as the theater's finished fade-out does (started, then elapsed ==
		// duration). It all has to happen in this one frame: Leave already pointed the waiting
		// engine at the VS splash, which it builds on its next tick.
		using FadeOutFn = void(__cdecl*)(int frames);
		((FadeOutFn)(base + ADDR_Fade_StartOut))(0x1E);
		int* layer = *(int**)(base + ADDR_FadeManager + 4);
		if (layer)
			layer[3] = layer[1];   // +0xC elapsed = +4 duration
		*(int*)(base + ADDR_EngineSingleton + OFFSET_Engine_NextScene) = 0xF;
		LOG(1, "[BotBuilder] stage %d of %s\n", *(int*)(base + ADDR_EngineSingleton + 0x168C), job.entry.filename.c_str());
		return true;
	}

	void BeginRecording(const Job& job, int side)
	{
		if (g_eval)
		{
			BotEval::BeginReplay(job.planIndex >= 0 ? job.planIndex : g_nextJob, side);
			return;
		}
		BotRecorder::Target t;
		t.steamId = g_status.request.steamId;
		t.character = TargetCharacter(job.entry.filename);
		{
			// The name the player was picked under (their name now); the one they used most in
			// their replays only when there is none (it can be an old handle: Guu's replays are
			// mostly "X").
			std::lock_guard<std::mutex> lock(g_mutex);
			if (!g_usualName.empty() && g_status.request.playerName.empty())
				g_status.request.playerName = g_usualName;
		}
		if (g_farm && !BotFarm::IsMain())
			g_status.request.playerName = BotFarm::PlayerName();
		t.playerName = g_status.request.playerName;
		t.selfSide = side;
		t.oppChar = side == 0 ? job.entry.p2Char : job.entry.p1Char;
		if (BotData::IsPool(t.steamId))
		{
			// The characters from the replay file itself (the pool's list need not say; the
			// players' objects do not exist yet when the recording is set up).
			t.selfChar = g_fileChar[0];
			t.oppChar = g_fileChar[1];
		}
		t.winner = job.entry.winner < 0 ? -1 : (job.entry.winner == side ? 0 : 1);
		t.filename = job.entry.filename;
		BotRecorder::Begin(t);
	}

	// The game caps itself at 60 FPS, and its battle loader advances once per frame: a build
	// runs uncapped instead (the limiter only sleeps, so nothing simulated changes). Turning it
	// back on restarts its count, or it would sleep to "catch up" on the frames run uncapped.
	int g_limiterWasDisabled = 0;
	bool g_limiterOff = false;
	void SetFrameLimiter(bool on)
	{
		char* limiter = Base() + ADDR_FrameLimiter;
		int& disabled = *(int*)(limiter + OFFSET_FrameLimiter_Disabled);
		if (!on && !g_limiterOff)
		{
			g_limiterWasDisabled = disabled;
			disabled = 1;
			g_limiterOff = true;
		}
		else if (on && g_limiterOff)
		{
			*(int*)(limiter + OFFSET_FrameLimiter_FrameCount) = 0;
			void* timer = *(void**)limiter;
			if (timer)
				((void(__fastcall*)(void*))(Base() + ADDR_HqTimer_Restart))(timer);
			disabled = g_limiterWasDisabled;
			g_limiterOff = false;
		}
	}

	// The character intros of a replay must run their full length, but not at 60 frames a
	// second: the limiter's period (+8, microseconds, 16666) is shortened while they play.
	// Not switched off altogether: with intro frames run back to back the game drew things a
	// frame before they existed (BBCF+0x481CF, guarded since) and a worker copy died of heap
	// corruption (0xC0000374) - the same failure fully uncapped builds had. Four times the
	// normal pace keeps the game's own threads ahead of its main loop.
	constexpr int kIntroSpeed = 4;
	bool g_introPaceFast = false;
	int g_limiterPeriod = 0;
	void SetIntroPace(bool fast)
	{
		if (fast == g_introPaceFast)
			return;
		char* limiter = Base() + ADDR_FrameLimiter;
		int& period = *(int*)(limiter + 8);
		if (fast)
		{
			g_limiterPeriod = period;
			if (period < 1000 || period > 100000)
				return;   // not the limiter this was written for
			period = g_limiterPeriod / kIntroSpeed;
		}
		else
			period = g_limiterPeriod;
		// A new period needs a new count, or it would wait (or rush) to make up the difference.
		*(int*)(limiter + OFFSET_FrameLimiter_FrameCount) = 0;
		if (void* timer = *(void**)limiter)
			((void(__fastcall*)(void*))(Base() + ADDR_HqTimer_Restart))(timer);
		g_introPaceFast = fast;
	}

	// The game's sound while replays play for a build or a test: muted (the Windows mixer's
	// mute for this process), and put back as it was when it ends, muted or not. The hidden
	// copies mute themselves for good (BotFarm).
	//
	// Windows remembers an app's mute in the mixer from one run to the next, so a game that
	// crashed (or was killed) mid-build started muted every time after, until the player found
	// BBCF in the volume mixer (Vega 12-25). A file says "the mod muted it": written before the
	// mute, removed once the sound is put back, and found at the next start (RestoreSoundAfterCrash).
	bool g_muteSaved = false, g_wasMuted = false;
	std::wstring MuteMarkerPath() { return GamePathW(L"BBCF_IM\\sound_muted_by_bot_build.txt"); }
	void MuteForReplays()
	{
		if (g_muteSaved || BotFarm::IsWorker())
			return;
		bool was = false;
		if (!BotFarm::ProcessMute(&was, nullptr))
			return;
		// Only a mute of ours needs undoing: a player who had BBCF muted already keeps it muted.
		if (!was)
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, MuteMarkerPath().c_str(), L"wb") == 0 && f)
			{
				fputs("The game's sound was muted for a bot build or test. If this file is still here when the game starts, the mod unmutes it.\r\n", f);
				fclose(f);
			}
		}
		const bool on = true;
		if (BotFarm::ProcessMute(nullptr, &on))
		{
			g_muteSaved = true;
			g_wasMuted = was;
			LOG(1, "[BotBuilder] sound muted while replays play (it was %s)\n", was ? "muted already" : "on");
		}
		else if (!was)
			DeleteFileW(MuteMarkerPath().c_str());
	}
	void RestoreSound()
	{
		if (!g_muteSaved)
			return;
		g_muteSaved = false;
		BotFarm::ProcessMute(nullptr, &g_wasMuted);
		DeleteFileW(MuteMarkerPath().c_str());
		LOG(1, "[BotBuilder] sound put back (%s)\n", g_wasMuted ? "muted" : "on");
	}

	// The start after a build that never got to RestoreSound. The game opens its audio some
	// seconds into the boot and Windows applies the remembered mute to the session then, so the
	// unmute is repeated a few times, 3 s apart, before the file goes.
	void RestoreSoundAfterCrash()
	{
		static int state = 0;   // 0 not looked yet, 1 restoring, 2 done
		static int done = 0;
		static ULONGLONG lastTry = 0;
		if (state == 2 || BotFarm::IsWorker())
			return;
		if (state == 0)
		{
			state = GetFileAttributesW(MuteMarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES ? 1 : 2;
			if (state == 1)
				LOG(1, "[BotBuilder] the last bot build or test ended without putting the sound back; unmuting\n");
			return;
		}
		if (g_muteSaved)
		{
			state = 2;   // a new build muted it again and owns the file now
			return;
		}
		if (GetTickCount64() - lastTry < 3000)
			return;
		lastTry = GetTickCount64();
		bool was = false;
		const bool off = false;
		if (BotFarm::ProcessMute(&was, &off))
		{
			if (done == 0 || was)
				LOG(1, "[BotBuilder] sound unmuted after the interrupted build (it was %s)\n", was ? "muted" : "on");
			if (++done >= 4)
			{
				DeleteFileW(MuteMarkerPath().c_str());
				state = 2;
			}
		}
	}

	void Finish(Stage stage, const std::string& messageIn)
	{
		std::string shownMessage = messageIn;
		const std::string& message = shownMessage;
		RestoreSound();
		SetIntroPace(false);
		SetFrameLimiter(true);
		g_cancel = true;   // the worker may still be fetching spares nobody needs now
		g_launchesHeld = false;
		if (g_eval)
		{
			BotEval::Close();
			BotRuntime::Stop();
			g_eval = false;
			if (((g_farm && BotFarm::IsMain()) || g_evalMerge) && !g_evalWholePlan.empty())
			{
				// this copy's log is closed: the test's log is every copy's
				std::string error;
				if (stage == Stage_Done && !MergeTestLogs(error))
				{
					stage = Stage_Failed;
					shownMessage = error;
				}
			}
			// a test that does not go on (one copy, logged as the plan's own log): nothing reads its commit lines
			else if (!g_farm && !BotFarm::IsWorker() && !g_evalWholePlan.empty())
				DeleteFileW((g_evalWholePlan + L".commit").c_str());
			g_evalMerge = false;
		}
		BotRecorder::Abort();
		ReplaySim::SetTickObserver(nullptr);
		ReplaySim::SetStartObserver(nullptr);
		ReplaySim::SetLeanTicks(false);
		ReplaySim::SetPreTick(nullptr);
		g_reusePending = false;
		g_reuseKey = -1;
		if (g_farm)
		{
			if (BotFarm::IsMain())
			{
				// What the user is told is the whole build, not this copy's share.
				const BotFarm::Totals t = BotFarm::GetTotals();
				g_status.recorded = t.recorded;
				g_status.skipped = t.skipped;
				g_status.desynced = t.desynced;
				g_status.partial = t.partial;
				g_status.frames = t.frames;
				BotFarm::Stop(stage == Stage_Done ? BotFarm::Stop_Done : BotFarm::Stop_Cancelled);
				BotFarm::Close();
			}
			g_farm = false;
			g_farmDone = false;
		}

		ReplaySim::SetBudgetMs(g_previousBudget);
		g_status.stage = stage;
		g_status.message = message;
		if (stage == Stage_Done)
			g_status.progress = 1.f;
		LOG(1, "[BotBuilder] finished (%d): %s - %d recorded, %d skipped, %lld frames, %.1f s\n", (int)stage,
			message.c_str(), g_status.recorded, g_status.skipped, g_status.frames,
			(GetTickCount64() - g_buildStartMs) / 1000.0);
		if (BotData::IsPool(g_status.request.steamId) && !BotFarm::IsWorker())
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\Pool\\finished.txt").c_str(), L"wb") == 0 && f)
			{
				fprintf(f, "%d %d %d\n", (int)stage, g_status.recorded, g_status.skipped);
				fclose(f);
			}
		}
	}

	// Progress and time left. Every replay tried takes about the same time (loading dominates),
	// and some fraction of them cannot be used, so: time left = replays still needed / share of
	// usable replays * seconds per replay tried.
	void UpdateProgress(int total)
	{
		const int others = 0;
		const int goal = (std::max)(1, (std::min)((std::max)(total, g_status.request.replayCount), g_status.request.replayCount));
		const int tried = g_status.recorded + g_status.skipped + others;
		const double elapsed = (GetTickCount64() - g_buildStartMs) / 1000.0;
		g_status.elapsedSeconds = elapsed;
		const double usable = tried >= 4 ? (std::max)(0.25, (double)(g_status.recorded + others) / tried) : 0.75;
		double perTry = 6.0;
		if (tried > 0 && g_firstReplayMs)
			perTry = (GetTickCount64() - g_firstReplayMs) / 1000.0 / (tried + (g_sub == Sub_Playing ? ReplaySim::ReplayProgress() : 0.0));
		g_status.secondsPerReplay = perTry;
		// The replay being played, until it is counted (FinishReplay counts it and clears
		// g_currentJob in the same frame: counting it in both places put the bar ahead, then back).
		const double inFlight = g_sub == Sub_Playing && g_currentJob >= 0 ? ReplaySim::ReplayProgress() : 0.0;
		const double left = (std::max)(0.0, goal - g_status.recorded - others - inFlight * usable);
		g_status.etaSeconds = left / usable * perTry;
		g_status.replayProgress = (float)inFlight;
		// The bar: replays done plus how far the one in hand is (not scaled by the usable share: that
		// estimate changes as replays come in and made the bar jump; it only shapes the time left).
		float progress = (float)((g_status.recorded + others + inFlight) / goal);
		g_status.progress = progress > 1.f ? 1.f : progress;
	}
}

namespace
{
	// Bookkeeping when a replay is over: checks the last round against the recorded winner,
	// keeps or drops the frames, counts the result.
	// ---- battle reuse --------------------------------------------------------------------
	// Loading a battle is a quarter of a replay's time, and the next replay of the same
	// matchup on the same stage needs exactly the battle that is already up. So the battle
	// is saved (the game's own rollback save state) before its first tick, and when the next
	// replay has the same characters, sides and stage, its data is put into the replay
	// manager and that state is loaded: no teardown, no load.
	constexpr size_t kReplayStageOffset = 0x3A0;   // of the stage id in a replay file (found against 29 logged battles)
	constexpr uintptr_t kManagerTail = 0x64ED8;   // playback frame, transport state and what follows
	SnapshotApparatus* g_reuseSnap = nullptr;
	char g_reuseManagerHead[8], g_reuseManagerTail[0x40];
	Job g_reuseJob;
	int g_reused = 0;

	// On for every build; BBCF_IM\ReplayAI\noreuse.txt turns it off (to compare, or if a game
	// update ever breaks it). Never in an evaluation, which rewinds with the same save states.
	bool ReuseEnabled()
	{
		static const bool off = GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\noreuse.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
		return !off && !g_eval;
	}

	// Characters, sides and stage of a replay file; -1 when it cannot be read.
	int ReplayKey(const std::string& filename)
	{
		const std::wstring path = ReplayDb::CachePath(filename);
		FILE* f = nullptr;
		if (path.empty() || _wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return -1;
		static unsigned char header[0x8D0];
		const size_t got = fread(header, 1, sizeof(header), f);
		fclose(f);
		if (got != sizeof(header))
			return -1;
		const uint32_t p1 = *(const uint32_t*)(header + 0x230), p2 = *(const uint32_t*)(header + 0x234);
		if (ForcedStage() >= 0 && !g_eval)
			*(uint32_t*)(header + kReplayStageOffset) = (uint32_t)PlayStage((int)*(const uint32_t*)(header + kReplayStageOffset));   // the stage it is played on
		const uint32_t stage = *(const uint32_t*)(header + kReplayStageOffset);
		if (p1 >= 0x24 || p2 >= 0x24 || stage > 0xFF)
			return -1;
		// Everything the theater puts into the live match from the header before the battle
		// loads (Desc_ApplyToLiveSlots 0x0069DE70, whose descriptor is the file from byte 8 on,
		// so its +0x3B8 is the file's 0x3B0): the stage, each side's flags (control type among
		// them), character, the two words after it and the "variant" word rolled at character
		// select (file 0x3B8 / 0x424), the ruleset, and the option the Leave copies. Left out:
		// the BGM and the colour, which do not reach the simulation.
		// The variant has to be in it: writing the next replay's into the live slots (which is
		// where scripts read it) fixed most but not all recordings (148 of 150 identical, the
		// two others with an effect object or a projectile's path off), so part of it is
		// taken when the battle is built.
		// And the match's own settings, which the battle takes when it is built: the rounds
		// needed to win at 0x398 (2 in almost every replay, 3 in 18 of 3,145: a first-to-3
		// match played in a battle saved from a first-to-2 one ended a round early and no
		// check noticed, 1 recording in 2,274 of the soak run of 2026-11-15) with the words
		// around it, and the flag at 0x31C.
		static const struct { size_t from, to; } kParts[] = {
			{ 0x230, 0x238 }, { 0x390, 0x3A4 }, { 0x3A8, 0x3BC }, { 0x414, 0x428 }, { 0x848, 0x84C }, { 0x304, 0x308 }, { 0x31C, 0x320 } };
		uint32_t hash = 0x811C9DC5;
		for (const auto& part : kParts)
			for (size_t i = part.from; i < part.to; ++i)
				hash = (hash ^ header[i]) * 0x01000193;
		return (int)(hash & 0x7FFFFFFF);
	}

	// Diagnostic (Pool\\reusediag.txt): the game's writable image memory at a fresh battle's
	// start, compared with the same moment of a reused battle, lists what the save state
	// does not put back.
	std::vector<std::pair<char*, std::vector<char>>> g_diagImage;
	bool DiagOn()
	{
		static const bool on = GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\Pool\\reusediag.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
		return on;
	}
	void DiagCapture()
	{
		g_diagImage.clear();
		char* base = Base();
		const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
		const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
		const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
		for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
			if ((sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) && !(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE))
			{
				char* at = base + sec[i].VirtualAddress;
				const size_t size = sec[i].Misc.VirtualSize;
				if (!IsBadReadPtr(at, size))
					g_diagImage.emplace_back(at, std::vector<char>(at, at + size));
			}
	}
	void DiagCompare()
	{
		char* base = Base();
		int ranges = 0;
		for (const auto& part : g_diagImage)
		{
			const char* now = part.first;
			const std::vector<char>& then = part.second;
			size_t i = 0;
			while (i < then.size())
			{
				if (now[i] == then[i]) { ++i; continue; }
				size_t end = i, last = i;
				while (end < then.size() && end - last < 16)   // differences closer than 16 bytes are one range
				{
					if (now[end] != then[end]) last = end;
					++end;
				}
				if (++ranges <= 400)
					LOG(1, "[ReuseDiag] +0x%06X len %u: %08X -> %08X\n", (unsigned)(part.first + i - base), (unsigned)(last + 1 - i),
						*(const unsigned*)(then.data() + i), *(const unsigned*)(now + i));
				i = last + 1;
			}
		}
		LOG(1, "[ReuseDiag] %d ranges differ\n", ranges);
	}

	// The game's random number streams (AA_CRandomManager: an array of MT19937 states, 0x9CC
	// bytes each, pointer at RVA 0x6135C8, element count in the array's cookie before it).
	// There are two, both seeded from the replay at each round's start (FUN_0069D3E0), and
	// they are not in the save state: put back with the saved start so that whatever draws
	// from them before round 1's seeding sees what a freshly loaded battle would.
	constexpr uintptr_t kRandomStreams = 0x006135C8;
	constexpr size_t kRandomStreamSize = 0x9CC;
	std::vector<char> g_reuseRandom;
	char* RandomStreams(size_t& bytes)
	{
		char* streams = *(char**)(Base() + kRandomStreams);
		bytes = 0;
		if (!streams || IsBadReadPtr(streams - 4, 4))
			return nullptr;
		const uint32_t count = *(const uint32_t*)(streams - 4);
		if (count == 0 || count > 64 || IsBadReadPtr(streams, count * kRandomStreamSize))
			return nullptr;
		bytes = count * kRandomStreamSize;
		return streams;
	}

	// Before the first tick of a battle the build loaded: save it.
	void ReuseOnBattleStart()
	{
		g_reuseKey = -1;
		if (!ReuseEnabled() || !Busy() || g_sub != Sub_WaitStart || g_currentJob < 0)
			return;
		std::string filename;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			filename = g_jobs[g_currentJob].entry.filename;
		}
		delete g_reuseSnap;
		g_reuseSnap = new SnapshotApparatus();
		if (!g_reuseSnap->save_snapshot_index(0))
		{
			LOG(1, "[BotBuilder] reuse: the battle's start could not be saved\n");
			return;
		}
		const char* manager = Base() + ADDR_ReplayManagerSingleton;
		memcpy(g_reuseManagerHead, manager, sizeof(g_reuseManagerHead));
		memcpy(g_reuseManagerTail, manager + kManagerTail, sizeof(g_reuseManagerTail));
		size_t randomBytes = 0;
		const char* streams = RandomStreams(randomBytes);
		g_reuseRandom.assign(streams, streams + randomBytes);
		g_reuseKey = streams ? ReplayKey(filename) : -1;

		if (DiagOn())
			DiagCapture();
		// What the copy's next claim looks for is the group of the replay it claimed last: a copy
		// claims its next replay as soon as it starts one, so by the time this battle has loaded
		// that claim is made. Setting this battle's key here put a copy that had just moved on to a
		// new group back on the old one: it took the old group's next replay, then the new one's,
		// and loaded a battle for every replay (2026-11-20: the main copy 67 replays in 67 loads
		// over 17 groups; a battle reused for 36% of replays where 75% could be).
		if (g_nextJob >= (int)g_jobs.size())
			BotFarm::SetBattleKey(g_reuseKey);
		LOG(1, "[BotBuilder] reuse: battle start saved, key %08X\n", g_reuseKey);
	}

	void LeaveBattle()
	{
		*(int*)(Base() + ADDR_EngineSingleton + OFFSET_Engine_SceneRequest) = 0x10;   // teardown only
		ReplaySim::EndReplayNow();
		g_reuseKey = -1;
		g_sub = Sub_Teardown;
		g_waitFrames = 0;
	}

	void ReuseAfterTick();

	void FinishReplay(int total)
	{
		if (g_eval)
		{
			BotEval::EndReplay(!g_cancel);
			if (g_currentJob >= 0)
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				LOG(1, "[BotEval] check %s desyncRound=%d lastRound=%d ahead=P%d\n", g_jobs[g_currentJob].entry.filename.c_str(),
					ReplaySim::DesyncRound(), ReplaySim::LastFightRound(), ReplaySim::LastRoundWinner() + 1);
			}
			++g_status.recorded;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				if (g_currentJob >= 0 && g_currentJob < (int)g_jobs.size())
					g_jobs[g_currentJob].state = Job_Played;
			}
			g_currentJob = -1;
			UpdateProgress(total);
			return;
		}
		if (g_cancel)
			BotRecorder::Abort();
		// The last round has no next round to verify it: the simulated match must end with the
		// recorded winner, or that round is not trusted.
		int desyncRound = ReplaySim::DesyncRound();
		if (!desyncRound && g_currentJob >= 0 && BotRecorder::Active())
		{
			int winner;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				winner = g_jobs[g_currentJob].entry.winner;
			}
			if ((winner == 0 || winner == 1) && ReplaySim::LastRoundWinner() != winner)
			{
				desyncRound = ReplaySim::LastFightRound() > 0 ? ReplaySim::LastFightRound() : 1;
				LOG(1, "[BotBuilder] the match ended with P%d ahead, the recording says P%d won: round %d is not trusted\n",
					ReplaySim::LastRoundWinner() + 1, winner + 1, desyncRound);
			}
		}
		if (desyncRound > 1 && BotRecorder::Active())
		{
			// The rounds before the desync were verified against the file: keep them.
			LOG(1, "[BotBuilder] replay desynced in round %d; earlier rounds kept\n", desyncRound);
			BotRecorder::DropFromRound(desyncRound);
			++g_status.partial;
		}
		else if (desyncRound)
		{
			LOG(1, "[BotBuilder] %s desynced; its frames are dropped\n", BotRecorder::Active() ? "replay" : "aborted replay");
			BotRecorder::Abort();
			++g_status.desynced;
			if (g_currentJob >= 0)
			{
				std::string filename;
				{
					std::lock_guard<std::mutex> lock(g_mutex);
					filename = g_jobs[g_currentJob].entry.filename;
				}
				BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(filename), filename, "desync");
			}
		}
		// With hidden copies, the bot gets this replay only if the request still has a place for it
		// (BotFarm::ReserveRecord, taken before the frames are packed and written, which is when the
		// main copy hears of it).
		bool reserved = false, refused = false;
		if (g_farm && BotRecorder::Active() && BotRecorder::FramesCollected() > 0)
		{
			reserved = BotFarm::ReserveRecord();
			if (!reserved)
			{
				LOG(1, "[BotBuilder] the build has all its replays: this one is not written\n");
				BotRecorder::Abort();
				refused = true;
			}
		}
		const int frames = BotRecorder::Finish();
		if (reserved && frames <= 0)
			BotFarm::ReleaseRecord();
		if (frames > 0)
		{
			++g_status.recorded;
			g_status.frames += frames;
		}
		else if (!g_cancel && !refused)
			++g_status.skipped;   // a replay left half way because the build stopped is not a bad replay
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_currentJob >= 0 && g_currentJob < (int)g_jobs.size())
				g_jobs[g_currentJob].state = Job_Played;
		}
		g_currentJob = -1;
		UpdateProgress(total);
	}

	enum NextJob { Next_Ready, Next_Wait, Next_Skip, Next_Done };

	// After a tick: when the match was just decided (the game stops ticking a finished battle,
	// so this is the moment) and the next replay is the same matchup on the same stage, it
	// goes into the battle that is up.
	void ReuseAfterTick()
	{
		if (g_sub != Sub_Playing || g_reuseKey < 0 || g_cancel || g_eval || g_currentJob < 0)
			return;
		// Phase 7 (match over) is too late: by then the battle scene has begun to leave for the
		// theater, and loading the saved start does not undo that (first try, 2026-11-15: every
		// reused replay ended in the theater). The fight of the last round ending is the moment.
		if (!ReplaySim::FinalFightOver() && !ReplaySim::Desynced())
			return;
		if (g_gameVals.pMatchState && *g_gameVals.pMatchState >= 7)
			return;
		Job next;
		int total = 0;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			total = (int)g_jobs.size();
			if (g_nextJob >= total || g_jobs[g_nextJob].state != Job_Ready)
				return;
			next = g_jobs[g_nextJob];
		}
		if (g_farm ? BotFarm::Stopped() != BotFarm::Stop_None : g_status.recorded + 1 >= g_status.request.replayCount)
			return;
		if (ReplayKey(next.entry.filename) != g_reuseKey)
			return;

		g_tOver = GetTickCount64();
		LOG(1, "[BotBuilder] timing: load %llu ms, intro %llu ms, play %llu ms (intro frames %d, %d at 4x, %ld draws skipped so far)\n",
			g_tBattle - g_tStart, (g_tFight ? g_tFight : g_tOver) - g_tBattle, g_tOver - (g_tFight ? g_tFight : g_tBattle),
			g_introFrames, g_introFastFrames, ReplaySim::DrawCommandsSkipped());
		LogAddressSpace();
		g_introFrames = 0;
		g_introFastFrames = 0;
		FinishReplay(total);

		// The saved start first, the next replay's data after it: the save state holds the
		// replay's inputs as well (the other way round, every reused battle played the first
		// replay again: 2026-11-15).
		if (!g_reuseSnap || !g_reuseSnap->load_snapshot_index(0))
		{
			LOG(1, "[BotBuilder] reuse: the saved start could not be loaded\n");
			LeaveBattle();   // the job is still the next one: it gets a battle of its own
			return;
		}

		int side = 0;
		std::string error;
		if (!LoadReplayData(next, side, error))
		{
			LOG(1, "[BotBuilder] cannot play %s: %s\n", next.entry.filename.c_str(), error.c_str());
			++g_status.skipped;
			++g_nextJob;
			LeaveBattle();
			return;
		}
		char* manager = Base() + ADDR_ReplayManagerSingleton;
		memcpy(manager, g_reuseManagerHead, sizeof(g_reuseManagerHead));
		memcpy(manager + kManagerTail, g_reuseManagerTail, sizeof(g_reuseManagerTail));
		{
			size_t randomBytes = 0;
			char* streams = RandomStreams(randomBytes);
			if (!streams || randomBytes != g_reuseRandom.size())
			{
				LOG(1, "[BotBuilder] reuse: the random streams changed place\n");
				LeaveBattle();
				return;
			}
			memcpy(streams, g_reuseRandom.data(), randomBytes);
		}
		if (DiagOn() && g_reused < 2)
			DiagCompare();
		ReplaySim::RestartReplay();
		BeginRecording(next, side);
		g_currentJob = g_nextJob++;
		g_waitFrames = 0;
		g_replayStartMs = GetTickCount64();
		g_tStart = g_tBattle = g_replayStartMs;
		g_tFight = 0;
		++g_reused;
		LOG(1, "[BotBuilder] reuse: %s in the battle that was up (%d so far)\n", next.entry.filename.c_str(), g_reused);
	}

	// What to do next: play the next job, wait (download, or more replays asked of the
	// worker), skip a job that failed to download, or finish the build.
	NextJob PickNextJob(int total, JobState nextState, bool exhausted, int downloaded)
	{
		if (g_farm)
		{
			// FarmTick claims the next replay and decides when the build is over.
			if (g_nextJob >= total)
			{
				if (downloaded < g_status.found)
				{
					char buf[160];
					sprintf_s(buf, L("Downloading replays (%d of %d)...").c_str(), downloaded, g_status.found);
					g_status.message = buf;
				}
				else
					g_status.message = L("Looking for more replays on the database...");
				return Next_Wait;
			}
		}
		else if (g_nextJob >= total || g_status.recorded >= g_status.request.replayCount)
		{
			if (g_status.recorded < g_status.request.replayCount && !exhausted)
			{
				// Ran out of collected replays (some were dropped): ask the worker for more.
				if (g_moreAskedAt != total)
				{
					g_moreAskedAt = total;
					g_moreWanted = g_status.request.replayCount - g_status.recorded + 2;
				}
				g_status.message = L("Looking for more replays on the database...");
				return Next_Wait;
			}
			if (g_status.recorded == 0)
			{
				Finish(Stage_Failed, L("None of the replays could be used."));
				return Next_Done;
			}
			char buf[160];
			_snprintf_s(buf, _TRUNCATE, L("Done: %d replays, %lld frames of %s.").c_str(), g_status.recorded, g_status.frames,
				g_status.request.playerName.c_str());
			Finish(Stage_Done, buf);
			return Next_Done;
		}
		if (nextState == Job_Pending)
		{
			char buf[160];
			sprintf_s(buf, L("Downloading replays (%d of %d)...").c_str(), downloaded, total);
			g_status.message = buf;
			return Next_Wait;
		}
		if (nextState != Job_Ready)
		{
			++g_status.skipped;
			++g_nextJob;
			return Next_Skip;
		}
		return Next_Ready;
	}
}

void StartSearch(const std::string& query)
{
	if (g_searchRunning)
		return;
	g_searchRunning = true;
	// Detached: a joinable std::thread left at process exit calls std::terminate.
	std::thread([query]() {
		std::vector<ReplayDb::PlayerMatch> results;
		std::string error;
		if (!ReplayDb::SearchPlayers(query, 3, results, error) && error.empty())
			error = L("search failed");
		if (results.empty() && error.empty())
			error = L("no player with that name in the replay database");
		{
			std::lock_guard<std::mutex> lock(g_searchMutex);
			g_searchResults = results;
			g_searchError = error;
		}
		g_searchRunning = false;
	}).detach();
}

bool SearchRunning() { return g_searchRunning; }

void GetSearchResults(std::vector<ReplayDb::PlayerMatch>& out, std::string& error)
{
	std::lock_guard<std::mutex> lock(g_searchMutex);
	out = g_searchResults;
	error = g_searchError;
}

bool CanStartHere(std::string& whyNot)
{
	if (!Base() || !g_gameVals.pGameState || !g_gameVals.pGameMode)
	{
		whyNot = L("the game is not ready");
		return false;
	}
	if (AtMainMenu() || SceneRunning(kSceneReplayTheater))
		return true;
	whyNot = L("go to the main menu (or the replay theater) first");
	return false;
}

// ---- downloads on their own ------------------------------------------------------------------
namespace
{
	std::mutex g_dlMutex;
	DownloadStatus g_dl;
	std::atomic<bool> g_dlCancel{ false };
	std::atomic<int> g_dlRun{ 0 };   // which run the status belongs to: an older thread writes nothing

	void DownloadRun(Request req, int run)
	{
		auto mine = [run]() { return g_dlRun.load() == run && !g_dlCancel.load(); };
		auto say = [&](const std::string& message) {
			std::lock_guard<std::mutex> lock(g_dlMutex);
			if (g_dlRun.load() == run)
				g_dl.message = message;
		};
		AllowParallelDownloads();
		// The same listing a build makes (by Steam account, the character on either side,
		// the date range, wins only), newest first, a quarter more than asked for as spares.
		const uint64_t player = req.sourceSteam ? req.sourceSteam : BotData::RealSteam(req.steamId);
		const int want = req.replayCount + (std::max)(3, req.replayCount / 4);
		std::vector<std::string> files;
		std::set<std::string> seen;
		int page = 0, maxPage = 1;
		std::string error;
		say(L("Asking the database for the replays..."));
		if (!req.perOpponent.empty())
		{
			std::map<std::string, int> names;
			for (const Job& j : ListPerOpponent(req, mine, seen, names, page, error))
				files.push_back(j.entry.filename);
			std::lock_guard<std::mutex> lock(g_dlMutex);
			if (g_dlRun.load() == run)
				g_dl.found = (int)files.size();
			maxPage = 0;   // listed: the page-by-page listing below has nothing to do
		}
		while (mine() && (int)files.size() < want && page < maxPage && page < 400)
		{
			std::vector<ReplayDb::Entry> entries;
			ReplayDb::Filter filter;
			filter.steamId = player;
			filter.character = req.character;
			filter.opponent = req.opponent;
			if (!ReplayDb::QueryPage(filter, page, 100, entries, maxPage, error))
				break;
			++page;
			bool anyInOrAfter = entries.empty() || req.dateFrom == 0;
			for (const ReplayDb::Entry& e : entries)
			{
				const int date = ReplayDb::DateKey(e.datetime);
				if (req.dateFrom && (date == 0 || date >= req.dateFrom))
					anyInOrAfter = true;
				if (date && ((req.dateFrom && date < req.dateFrom) || (req.dateTo && date > req.dateTo)))
					continue;
				int side = -1;
				if (e.p1Steam == player && e.p1Char == req.character) side = 0;
				else if (e.p2Steam == player && e.p2Char == req.character) side = 1;
				if (side < 0 || !seen.insert(e.filename).second)
					continue;
				if (req.opponent >= 0 && (side == 0 ? e.p2Char : e.p1Char) != req.opponent)
					continue;
				if (req.winsOnly && e.winner != side)
					continue;
				if (PlaysStylish(e, side))
					continue;
				if (BotRecorder::AlreadyTried(req.steamId, req.character, e.filename))
					continue;
				if ((int)files.size() < want)
					files.push_back(e.filename);
			}
			if (!anyInOrAfter)
				page = maxPage;
			std::lock_guard<std::mutex> lock(g_dlMutex);
			if (g_dlRun.load() == run)
				g_dl.found = (int)files.size();
		}
		// The same downloads a build makes (FetchLoop): bundles in order, the rest one by one.
		Fetcher fetcher;
		std::atomic<size_t> next{ 0 };
		auto fetch = [&]() {
			FetchLoop(fetcher,
				[&](size_t& index, std::string& name) {
					const size_t i = next.fetch_add(1);
					if (i >= files.size())
						return false;
					index = i;
					name = files[i];
					return true;
				},
				[&](size_t, bool ok) {
					std::lock_guard<std::mutex> lock(g_dlMutex);
					if (g_dlRun.load() != run)
						return;
					++(ok ? g_dl.downloaded : g_dl.failed);
					// Counted against what was asked for; the rest are spares for replays that
					// do not play back (a quarter more are listed, as a build does).
					const int wanted = req.replayCount;
					char buf[200];
					if (g_dl.downloaded <= wanted)
						sprintf_s(buf, L("Downloading replays: %d of %d ready...").c_str(), g_dl.downloaded, wanted);
					else
						sprintf_s(buf, L("%d replays ready; downloading %d spares for any that do not play back...").c_str(), wanted, g_dl.downloaded - wanted);
					g_dl.message = buf;
				},
				mine);
		};
		std::vector<std::thread> threads;
		for (int i = 0; i < kDownloadThreads; ++i)
			threads.emplace_back(fetch);
		for (std::thread& t : threads)
			t.join();
		std::lock_guard<std::mutex> lock(g_dlMutex);
		if (g_dlRun.load() != run)
			return;
		g_dl.active = false;
		g_dl.finished = !g_dlCancel.load();
		char buf[200];
		if (files.empty())
			g_dl.message = error.empty() ? L("no new replays of this player on this character") : error;
		else
		{
			const int wanted = req.replayCount;
			if (!g_dl.finished)
				sprintf_s(buf, L("Stopped: %d of %d replays ready.").c_str(), (std::min)(g_dl.downloaded, wanted), wanted);
			else if (g_dl.downloaded >= wanted)
				sprintf_s(buf, L("All %d replays ready for the build, and %d spares for any that do not play back.").c_str(), wanted, g_dl.downloaded - wanted);
			else
				sprintf_s(buf, L("%d of %d replays ready: the player has no more, or %d could not be downloaded. The build looks for others itself.").c_str(),
					g_dl.downloaded, wanted, g_dl.failed);
			g_dl.message = buf;
		}
		LOG(1, "[BotBuilder] download only: %d listed, %d downloaded, %d failed%s\n", (int)files.size(), g_dl.downloaded, g_dl.failed, g_dl.finished ? "" : " (stopped)");
	}
}

bool StartDownload(const Request& request, std::string& whyNot)
{
	std::lock_guard<std::mutex> lock(g_dlMutex);
	if (g_dl.active)
	{
		whyNot = L("replays are already being downloaded");
		return false;
	}
	if (!request.steamId || request.character < 0 || request.replayCount <= 0)
	{
		whyNot = L("pick a player, a character and how many replays");
		return false;
	}
	if (!ReplayDb::PlayerAllowsBots(request.sourceSteam ? request.sourceSteam : BotData::RealSteam(request.steamId)))
	{
		whyNot = L("this player does not allow bots to be made from their replays");
		return false;
	}
	g_dlCancel = false;
	g_dl = DownloadStatus();
	g_dl.active = true;
	g_dl.steamId = request.steamId;
	g_dl.character = request.character;
	std::thread(DownloadRun, request, ++g_dlRun).detach();
	return true;
}

void CancelDownload()
{
	g_dlCancel = true;
}

DownloadStatus GetDownload()
{
	std::lock_guard<std::mutex> lock(g_dlMutex);
	return g_dl;
}

bool Busy()
{
	return g_status.stage == Stage_Collecting || g_status.stage == Stage_Running;
}

bool OnGameAssert(const char* text)
{
	// The game shows its assert box and then asks to quit (PostQuitMessage right after it), but
	// the script engine that asserted runs on and asserts again at once, so the quit is never
	// reached: a box left up stalled a build for ever, and one answered automatically came back
	// thousands of times a second (2026-11-21). During a build or test the replay goes on the
	// rejected list (once; tests never reject, their replays are fixed by the plan) and the game
	// ends here, as it meant to: the pool runner and the farm start it again, and the replay is
	// skipped from then on.
	const bool building = Busy() || BotFarm::IsWorker();
	if (!building)
		return false;
	LOG(0, "[BotBuilder] the game asserted while playing %s: %s, the game ends (%.60s)\n",
		g_currentReplay.empty() ? "(no replay yet)" : g_currentReplay.c_str(), g_eval || g_currentReplay.empty() ? "not rejected" : "rejected",
		text ? text : "");
	if (!g_eval && !g_currentReplay.empty())
		BotRecorder::MarkRejected(g_status.request.steamId, TargetCharacter(g_currentReplay), g_currentReplay, "game assert");
	closeLogger();
	TerminateProcess(GetCurrentProcess(), 3);
	return true;
}

int RecordingVersion(uint64_t steamId, int character, int* replays)
{
	if (replays)
		*replays = 0;
	FILE* f = nullptr;
	if (_wfopen_s(&f, (BotData::BotFolder(steamId, character) + L"\\frames.bin").c_str(), L"rb") != 0 || !f)
		return 0;
	int oldest = 0;
	BotData::SegmentHeader h;
	while (fread(&h, sizeof(h), 1, f) == 1 && h.magic == BotData::kSegmentMagic)
	{
		oldest = oldest == 0 ? h.version : (std::min)(oldest, (int)h.version);
		if (replays)
			++*replays;
		if (fseek(f, h.compressedSize, SEEK_CUR) != 0)
			break;
	}
	fclose(f);
	return oldest;
}

bool StartRerecord(uint64_t steamId, int character, std::string& whyNot)
{
	if (Busy())
	{
		whyNot = "a bot is being made right now";
		return false;
	}
	const std::wstring folder = BotData::BotFolder(steamId, character);
	// What the bot is made of now: every recorded replay, which side, who won.
	std::vector<BotList::Pick> picks;
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, (folder + L"\\frames.bin").c_str(), L"rb") != 0 || !f)
		{
			whyNot = "this bot has no recordings";
			return false;
		}
		BotData::SegmentHeader h;
		while (fread(&h, sizeof(h), 1, f) == 1 && h.magic == BotData::kSegmentMagic)
		{
			if (h.filename[31] == 0 && h.filename[0])
			{
				BotList::Pick p;
				p.id.assign(h.filename, strnlen(h.filename, 31));
				p.side = h.selfSide;
				p.winner = h.winner < 0 ? -1 : (h.winner == 0 ? h.selfSide : 1 - h.selfSide);
				const int own = h.pad[1] ? h.pad[1] - 1 : character;
				p.character[h.selfSide & 1] = own;
				p.character[1 - (h.selfSide & 1)] = h.oppChar;
				picks.push_back(p);
			}
			if (fseek(f, h.compressedSize, SEEK_CUR) != 0)
				break;
		}
		fclose(f);
	}
	if (picks.empty())
	{
		whyNot = "this bot has no recordings";
		return false;
	}
	// The old recordings stay next to the new ones until the bot is made again (and are put
	// back if it cannot start).
	const wchar_t* moved[] = { L"frames.bin", L"replays.txt", L"mech.bin", L"list.txt" };
	for (const wchar_t* name : moved)
	{
		const std::wstring from = folder + L"\\" + name, to = from + L".before_rerecord";
		DeleteFileW(to.c_str());
		MoveFileW(from.c_str(), to.c_str());
	}
	auto restore = [&]() {
		for (const wchar_t* name : moved)
		{
			const std::wstring to = folder + L"\\" + name, from = to + L".before_rerecord";
			DeleteFileW(to.c_str());
			MoveFileW(from.c_str(), to.c_str());
		}
	};
	if (BotList::AppendList(steamId, character, picks) != (int)picks.size())
	{
		restore();
		whyNot = "could not write the bot's list of replays";
		return false;
	}
	Request request;
	request.steamId = steamId;
	request.character = character;
	request.playerName = BotData::BotIniName(folder);
	request.replayCount = (int)picks.size();
	request.fromList = true;
	if (!Start(request, whyNot))
	{
		restore();
		return false;
	}
	LOG(1, "[BotBuilder] recording %llu_%d again: %zu replays at recording version %d\n", (unsigned long long)steamId, character,
		picks.size(), (int)BotData::kSegmentVersion);
	return true;
}

bool Start(const Request& request, std::string& whyNot)
{
	if (Busy())
	{
		whyNot = L("a bot is already being built");
		return false;
	}
	const bool pool = BotData::IsPool(request.steamId);
	if (!request.steamId || (request.character < 0 && !pool) || request.replayCount <= 0)
	{
		whyNot = L("pick a player, a character and how many replays");
		return false;
	}
	if (!request.fromList && !BotData::IsList(request.steamId) && !ReplayDb::PlayerAllowsBots(request.sourceSteam ? request.sourceSteam : BotData::RealSteam(request.steamId)))
	{
		whyNot = L("this player does not allow bots to be made from their replays");
		return false;
	}
	if (!CanStartHere(whyNot))
		return false;
	CancelDownload();   // the build fetches whatever is still missing itself
	// Who made it (shown like a palette's creator, kept in its exported file): this PC's Steam name.
	if (!pool && BotData::ReadCustom(request.steamId, request.character, L"Creator").empty() && g_interfaces.pSteamFriendsWrapper)
	{
		const char* me = g_interfaces.pSteamFriendsWrapper->GetPersonaName();
		if (me && me[0])
			BotData::WriteCustom(request.steamId, request.character, L"Creator", utf8_to_utf16(me));
	}
	// The date range belongs to the bot: adding replays later keeps to it.
	if (!pool)
	{
		BotData::WriteCustom(request.steamId, request.character, L"DateFrom", std::to_wstring(request.dateFrom));
		BotData::WriteCustom(request.steamId, request.character, L"DateTo", std::to_wstring(request.dateTo));
		BotData::WriteCustom(request.steamId, request.character, L"WinsOnly", request.winsOnly ? L"1" : L"0");
	}
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_workerDone)
		{
			whyNot = L("the last build is still stopping");
			return false;
		}
	}

	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_jobs.clear();
		g_fetch.clear();
		g_farmIndex.clear();
		g_collectDone = false;
		g_workerDone = false;
		g_workerError.clear();
		g_exhausted = false;
		g_usualName.clear();
	}
	// More copies of the game, when this PC has the cores and the memory for them: one
	// simulation uses one core, and a copy takes about 1 GB.
	int workers = request.workers;
	int maxWorkers = 0;   // > 0: tuned while the build runs (BotFarm)
	if (workers < 0)
	{
		SYSTEM_INFO si = {};
		GetSystemInfo(&si);
		MEMORYSTATUSEX mem = { sizeof(mem) };
		GlobalMemoryStatusEx(&mem);
		const int byCores = (int)si.dwNumberOfProcessors / 2 - 1;
		const int byMemory = (int)(mem.ullAvailPhys / (1500ull << 20)) - 1;
		// Measured on 8 cores / 16 threads (160-240 cached replays, start-up included): 4 games
		// 1.72 s per replay, 8 games 1.47 s, 12 games 1.36 s with the CPU at 88-99%. Each game
		// uses one core, so one game per physical core is the useful limit.
		// That is where it starts; from there the farm measures what one copy more or fewer
		// does and follows it, up to a copy per logical processor.
		workers = (std::max)(0, (std::min)(BotFarm::kMaxWorkers, (std::min)(byCores, byMemory)));
		// (A copy holds 500-700 MB while it plays; 1.5 GB each is the cautious figure to start
		// from, 1 GB each with 2 GB left over the limit to tune up to.)
		const int byMemoryMost = (int)(mem.ullAvailPhys / (1024ull << 20)) - 3;
		maxWorkers = (std::max)(workers, (std::min)((int)si.dwNumberOfProcessors - 1, byMemoryMost));
	}
	g_eval = false;
	g_farm = workers > 0 && BotFarm::Create(request.steamId, request.character, request.replayCount, workers, maxWorkers);
	g_launchesHeld = false;
	LoadWaitLimits();
	if (g_farm)
	{
		BotFarm::SetSource(request.fromList, request.sourceSteam);
		HoldWorkerLaunches();
	}
	g_farmDone = false;
	g_published = 0;
	g_reported = 0;
	g_moreWanted = 0;
	g_moreAskedAt = -1;
	g_cancel = false;
	g_status = Status();
	g_status.stage = Stage_Collecting;
	g_status.request = request;
	MuteForReplays();
	g_status.message = L("Looking for replays on the database...");
	g_sub = Sub_Navigate;
	g_nextJob = 0;
	g_currentJob = -1;
	g_waitFrames = 0;
	g_requestedTheater = false;
	g_buildStartMs = GetTickCount64();
	g_firstReplayMs = 0;

	g_previousBudget = ReplaySim::GetBudgetMs();
	ReplaySim::SetBudgetMs(BuildBudgetMs());

	ReplaySim::SetTickObserver(&BotRecorder::OnTick);
	ReplaySim::SetStartObserver(&ReuseOnBattleStart);
	ReplaySim::SetLeanTicks(true);
	ReplaySim::SetPreTick(&ReuseAfterTick);


	LOG(1, "[BotBuilder] start: %s (steam %llu) on %s, %d replays\n", request.playerName.c_str(),
		(unsigned long long)request.steamId, getCharacterNameByIndexA(request.character).c_str(), request.replayCount);
	std::thread(WorkerMain, request).detach();   // detached, see StartSearch
	return true;
}

namespace
{
	// A farm copy's frame: the main copy publishes what its download thread has ready, looks
	// after the workers and decides when the build is over; every copy claims its next replay,
	// reports the ones it is done with and its counters.
	// How long the copies sat with nothing downloaded to play (the downloads behind the
	// recording): logged every minute and at the end, the number the time estimate is checked on.
	unsigned long long g_starvedMs = 0, g_lastFarmTick = 0, g_lastStarveLog = 0;
	unsigned long long g_allTakenSinceMs = 0;   // a build's places all taken since (FarmTick)

	void FarmTick()
	{
		if (BotFarm::IsMain())
		{
			std::string name;
			size_t fetchSize = 0;
			int pending = 0;
			bool exhausted = false;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				while (g_published < g_fetch.size() && g_fetch[g_published].state != Job_Pending)
				{
					const Job& j = g_fetch[g_published];
					if (j.state == Job_Ready)
					{
						BotFarm::JobInfo info;
						info.filename = j.entry.filename;
						info.side = j.side;
						info.p1Char = j.entry.p1Char;
						info.p2Char = j.entry.p2Char;
						info.winner = j.entry.winner;
						info.key = ReuseEnabled() ? ReplayKey(j.entry.filename) : -1;
						info.planIndex = j.planIndex;
						BotFarm::Publish(info);
					}
					else
						++g_status.skipped;   // the download failed
					++g_published;
				}
				name = g_usualName;
				fetchSize = g_fetch.size();
				pending = (int)(fetchSize - g_published);
				exhausted = g_exhausted;
			}
			BotFarm::SetPlayerName(g_status.request.playerName.empty() ? name : g_status.request.playerName);
			if (g_launchesHeld && GetTickCount64() - g_launchesHeldSinceMs > kHoldLaunchesMaxMs)
				ReleaseWorkerLaunches("its first replay is not loaded yet");
			BotFarm::Supervise();
			if (g_cancel && !g_farmDone)
				BotFarm::Stop(BotFarm::Stop_Cancelled);
			else if (!g_farmDone && g_status.stage == Stage_Running)
			{
				const BotFarm::Totals t = BotFarm::GetTotals();
				const int target = g_status.request.replayCount;
				const int waiting = BotFarm::Unclaimed() + pending;
				const int flying = BotFarm::Claimed();
				{
					const unsigned long long now = GetTickCount64();
					if (g_lastFarmTick && BotFarm::Unclaimed() == 0 && pending > 0 && t.recorded < target)
						g_starvedMs += now - g_lastFarmTick;
					g_lastFarmTick = now;
					if (!g_lastStarveLog)
						g_lastStarveLog = now;
					else if (now - g_lastStarveLog >= 60000)
					{
						g_lastStarveLog = now;
						LOG(1, "[BotBuilder] downloads: %d ready to play, %d still downloading, %d recorded; copies waited for downloads %.0f s so far\n",
							BotFarm::Unclaimed(), pending, t.recorded, g_starvedMs / 1000.0);
					}
				}
				bool done = t.recorded >= target;
				// Every place taken (BotFarm::ReserveRecord) but not every count in: a copy that took one
				// writes it in the same frame, so a count still missing after a few seconds belongs to a
				// copy that died writing it, and nothing more can be recorded anyway.
				if (BotFarm::RecordsLeft() > 0)
					g_allTakenSinceMs = 0;
				else if (!g_allTakenSinceMs)
					g_allTakenSinceMs = GetTickCount64();
				else if (!done && GetTickCount64() - g_allTakenSinceMs > 5000)
					done = true;
				if (!done && waiting + flying == 0 && exhausted)
					done = true;   // nothing left anywhere
				else if (!done && !exhausted && waiting < t.copies + 1 && g_moreAskedAt != (int)fetchSize)
				{
					// Keep every copy fed: ask for more before the queue runs dry.
					const int need = target - t.recorded - flying - waiting + t.copies + 2;
					if (need > 0)
					{
						g_moreAskedAt = (int)fetchSize;
						g_moreWanted = need;
					}
				}
				if (done)
				{
					LOG(1, "[BotBuilder] the copies waited for downloads %.0f s in all\n", g_starvedMs / 1000.0);
					g_starvedMs = g_lastFarmTick = g_lastStarveLog = 0;
					g_farmDone = true;
					BotFarm::Stop(BotFarm::Stop_Done);
					g_cancel = true;   // leaves the replay being played, see OnFrame
				}
			}
		}
		else if (BotFarm::Stopped() != BotFarm::Stop_None)
			g_cancel = true;

		// A test: no replay is taken before this copy's bot has loaded (a hidden copy joins at
		// once, and its first replays would otherwise be played without the bot).
		const BotRuntime::State botState = BotRuntime::GetStatus().state;
		const bool botReady = !g_eval || botState == BotRuntime::State_Ready || botState == BotRuntime::State_Playing;
		if (!g_cancel && botReady && g_nextJob >= (int)g_jobs.size())
		{
			BotFarm::JobInfo info;
			int index = -1;
			if (BotFarm::Claim(info, index))
			{
				Job j;
				j.entry.filename = info.filename;
				j.entry.p1Char = info.p1Char;
				j.entry.p2Char = info.p2Char;
				j.entry.winner = info.winner;
				j.side = info.side;
				j.state = Job_Ready;
				j.planIndex = info.planIndex;
				std::lock_guard<std::mutex> lock(g_mutex);
				g_jobs.push_back(j);
				g_farmIndex.push_back(index);
			}
		}
		while ((int)g_reported < g_nextJob && (int)g_reported != g_currentJob && g_reported < g_farmIndex.size())
			BotFarm::Report(g_farmIndex[g_reported++]);

		BotFarm::Counters mine;
		mine.recorded = g_status.recorded;
		mine.skipped = g_status.skipped;
		mine.desynced = g_status.desynced;
		mine.partial = g_status.partial;
		mine.frames = g_status.frames;
		mine.playing = g_sub == Sub_Playing;
		mine.replayProgress = mine.playing && g_currentJob >= 0 ? ReplaySim::ReplayProgress() : 0.f;   // (as UpdateProgress)
		BotFarm::Heartbeat(mine);
	}
}

// A worker copy joins the build another copy started (BotFarm): no search, no downloads, it
// plays what it claims from the shared queue and records into the same bot.
bool StartFarmWorker(std::string& whyNot)
{
	if (Busy() || !BotFarm::Active() || BotFarm::IsMain())
	{
		whyNot = "not a worker of a running build";
		return false;
	}
	if (!CanStartHere(whyNot))
		return false;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_jobs.clear();
		g_farmIndex.clear();
		g_collectDone = true;
		g_workerError.clear();
		g_exhausted = false;
		g_usualName.clear();
	}
	g_eval = false;
	g_farm = true;
	g_farmDone = false;
	g_published = 0;
	g_reported = 0;
	g_moreWanted = 0;
	g_moreAskedAt = -1;
	g_cancel = false;
	g_status = Status();
	g_status.stage = Stage_Running;
	g_status.request.steamId = BotFarm::SteamId();
	g_status.request.character = BotFarm::Character();
	g_status.request.replayCount = BotFarm::ReplayTarget();
	g_status.request.playerName = BotFarm::PlayerName();
	g_status.request.fromList = BotFarm::FromList();
	g_status.request.sourceSteam = BotFarm::SourceSteam();
	g_sub = Sub_Navigate;
	g_nextJob = 0;
	g_currentJob = -1;
	g_waitFrames = 0;
	g_requestedTheater = false;
	g_buildStartMs = GetTickCount64();
	g_firstReplayMs = 0;
	g_previousBudget = ReplaySim::GetBudgetMs();
	ReplaySim::SetBudgetMs(BuildBudgetMs());
	ReplaySim::SetTickObserver(&BotRecorder::OnTick);
	ReplaySim::SetStartObserver(&ReuseOnBattleStart);
	ReplaySim::SetLeanTicks(true);
	ReplaySim::SetPreTick(&ReuseAfterTick);
	// A test instead of a build: the whole plan, this copy's own log, the bot it plays.
	const std::wstring testPlan = BotFarm::TestPlan();
	if (!testPlan.empty())
	{
		BotEval::Plan plan;
		if (!BotEval::LoadPlan(testPlan, plan, whyNot) || !BotEval::Open(CopyLogPath(testPlan), plan, whyNot))
		{
			g_farm = false;
			g_status = Status();
			return false;
		}
		g_eval = true;
		g_exhausted = true;
		g_evalWholePlan.clear();   // the copy that started the test puts the logs together
		g_evalMerge = false;
		g_status.request.playerName = "evaluation";
		PlayTest(plan);
		LOG(1, "[BotBuilder] worker joined the test of steam %llu char %d\n", (unsigned long long)g_status.request.steamId, g_status.request.character);
		return true;
	}
	LOG(1, "[BotBuilder] worker joined the build of steam %llu char %d\n", (unsigned long long)g_status.request.steamId, g_status.request.character);
	return true;
}

namespace
{
	// Hidden copies for a test, as a build gets them (Start): a copy per physical core to start
	// with, then tuned by what one more or one fewer does to the pace (BotFarm), up to a copy per
	// logical processor and 1 GB of free memory each; never more than half the replays.
	// BBCF_IM\\ReplayAI\\testcopies.txt: a fixed number instead (0 = this copy alone).
	void TestWorkers(int jobs, int& workers, int& maxWorkers)
	{
		SYSTEM_INFO si = {};
		GetSystemInfo(&si);
		MEMORYSTATUSEX mem = { sizeof(mem) };
		GlobalMemoryStatusEx(&mem);
		const int byJobs = jobs / 2;
		const int byCores = (int)si.dwNumberOfProcessors / 2 - 1;
		const int byMemory = (int)(mem.ullAvailPhys / (1500ull << 20)) - 1;
		workers = (std::max)(0, (std::min)((std::min)(BotFarm::kMaxWorkers, byJobs), (std::min)(byCores, byMemory)));
		const int byMemoryMost = (int)(mem.ullAvailPhys / (1024ull << 20)) - 3;
		maxWorkers = (std::max)(workers, (std::min)((std::min)((int)si.dwNumberOfProcessors - 1, byMemoryMost), byJobs));
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\testcopies.txt").c_str(), L"rb") == 0 && f)
		{
			int n = -1;
			if (fscanf_s(f, "%d", &n) == 1 && n >= 0)
				workers = maxWorkers = (std::min)(n, (std::min)(BotFarm::kMaxWorkers, byJobs));
			fclose(f);
		}
	}

	// Every <plan>.copy*.out.csv (from an earlier test of the plan too: deleted at the start).
	// suffix ".done": the copies' progress markers (BotEval), which a copy deletes when its log
	// closes; only a copy that crashed leaves one, deleted at the start of the next test as well.
	std::vector<std::wstring> TestLogs(const std::wstring& plan, const wchar_t* suffix = L".out.csv")
	{
		std::vector<std::wstring> out;
		const size_t slash = plan.find_last_of(L"\\/");
		const std::wstring folder = slash == std::wstring::npos ? std::wstring() : plan.substr(0, slash + 1);
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((plan + L".copy*" + suffix).c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return out;
		do
			out.push_back(folder + fd.cFileName);
		while (FindNextFileW(h, &fd));
		FindClose(h);
		return out;
	}

	// Every copy's log as the plan's: one header, the rows in plan order (the order one copy
	// writes them). A replay played twice (a copy restarted after hanging in it) keeps the
	// copy that wrote the most of it. With the logs kept from runs of the test that were cut
	// short (BotEval::KeptLogs). Read twice instead of held: where each replay's rows are, then
	// copied from there (a test's rows run to hundreds of MB, in a 32-bit game).
	bool MergeTestLogs(std::string& error)
	{
		std::vector<std::wstring> logs = TestLogs(g_evalWholePlan);
		for (const std::wstring& kept : BotEval::KeptLogs(g_evalWholePlan))
			logs.push_back(kept);
		struct Piece { long long at = 0, bytes = 0; };
		struct Rows { size_t file = 0; size_t count = 0; std::vector<Piece> pieces; };
		std::string header;
		std::map<int, Rows> best;   // job -> the log that holds the most of it
		std::vector<FILE*> files(logs.size(), nullptr);
		auto closeAll = [&files]() {
			for (FILE*& f : files)
				if (f)
					fclose(f);
		};
		static char line[16384];
		for (size_t k = 0; k < logs.size(); ++k)
		{
			FILE*& f = files[k];
			// shared, and asked again for a few seconds: a copy that just stopped may still hold it
			for (int attempt = 0; attempt < 50 && !f; ++attempt)
			{
				f = _wfsopen(logs[k].c_str(), L"rb", _SH_DENYNO);
				if (!f)
					Sleep(100);
			}
			if (!f)
			{
				LOG(1, "[BotBuilder] test: %ls cannot be read (%lu)\n", logs[k].c_str(), GetLastError());
				error = L("the results of one of the game copies could not be read");
				closeAll();
				return false;
			}
			std::map<int, Rows> mine;
			bool first = true;
			int lastJob = INT_MIN;
			long long at = _ftelli64(f);
			while (fgets(line, sizeof(line), f))
			{
				const size_t n = strlen(line);
				const long long next = _ftelli64(f);
				if (n == 0 || line[n - 1] != '\n')
				{
					if (feof(f))
						break;   // a row cut short (a copy that died writing it)
					LOG(1, "[BotBuilder] test: %ls has a row over %zu bytes\n", logs[k].c_str(), sizeof(line));
					error = L("the results of one of the game copies could not be read");
					closeAll();
					return false;
				}
				if (first)
				{
					first = false;
					if (header.empty())
						header = line;
				}
				else
				{
					const int job = atoi(line);
					Rows& r = mine[job];
					if (job == lastJob && r.pieces.back().at + r.pieces.back().bytes == at)
						r.pieces.back().bytes += next - at;
					else
						r.pieces.push_back({ at, next - at });
					++r.count;
					lastJob = job;
				}
				at = next;
			}
			for (auto& job : mine)
			{
				if (job.second.count == 0)
					continue;
				job.second.file = k;
				auto it = best.find(job.first);
				if (it == best.end() || job.second.count > it->second.count)
					best[job.first] = std::move(job.second);
			}
		}
		FILE* out = nullptr;
		if (header.empty() || _wfopen_s(&out, (g_evalWholePlan + L".out.csv").c_str(), L"wb") != 0 || !out)
		{
			error = L("cannot write the test log");
			closeAll();
			return false;
		}
		fputs(header.c_str(), out);
		size_t rows = 0;
		bool readOk = true;
		static char buf[65536];
		for (const auto& job : best)
		{
			FILE* f = files[job.second.file];
			for (const Piece& p : job.second.pieces)
			{
				if (_fseeki64(f, p.at, SEEK_SET) != 0)
				{
					readOk = false;
					continue;
				}
				for (long long left = p.bytes; left > 0; )
				{
					const size_t want = (size_t)(std::min)(left, (long long)sizeof(buf));
					const size_t got = fread(buf, 1, want, f);
					if (got == 0)
					{
						readOk = false;
						break;
					}
					fwrite(buf, 1, got, out);
					left -= (long long)got;
				}
			}
			rows += job.second.count;
		}
		const bool written = fclose(out) == 0;
		closeAll();
		if (!readOk || !written)
		{
			error = L("cannot write the test log");
			return false;
		}
		LOG(1, "[BotBuilder] test: %zu logs put together: %zu replays, %zu rows\n", logs.size(), best.size(), rows);
		return true;
	}

	// The game ticks a test listens to, and the bot(s) it plays: one copy or many.
	void PlayTest(const BotEval::Plan& plan)
	{
		ReplaySim::SetTickObserver(&BotEval::OnTick);
		ReplaySim::SetStartObserver(nullptr);
		// The fast-forward ticks leave out the passes nothing in the fight reads (as a build's
		// do: recordings byte-identical with and without), now that every tick gets the sprite
		// matrix pool it should (ReplaySim). Battle reuse stays a build's: a test rewinds with
		// its own save state.
		ReplaySim::SetLeanTicks(true);
		ReplaySim::SetPreTick(nullptr);
		// A plan that plays the network needs none of the recordings in memory.
		bool netOnly = false;
		for (const auto& t : plan.tunables)
			if (t.first == "neural")
				netOnly = t.second > 0 && t.second < 1.5f;   // the last one counts; 2 = with the recordings
		BotRuntime::Use(plan.steamId, plan.character, plan.holdoutMod, plan.holdoutRem, netOnly);
		g_evalHasOpp = plan.oppSteamId != 0;
		if (g_evalHasOpp)
			BotRuntime::Use(plan.oppSteamId, plan.oppCharacter, 0, 0, false, 1);
	}
}

bool StartEval(const std::wstring& planPathIn, std::string& whyNot, bool resume, int* playedBefore)
{
	if (playedBefore)
		*playedBefore = -1;
	std::wstring planPath = planPathIn;
	if (Busy())
	{
		whyNot = "a build is running";
		return false;
	}
	if (!CanStartHere(whyNot))
		return false;
	BotEval::Plan plan;
	if (!BotEval::LoadPlan(planPath, plan, whyNot))
		return false;
	// Its replays over hidden copies of the game as well, on a build's queue (BotFarm).
	const int wholeJobs = (int)plan.jobs.size();
	// The same test cut short before: only the replays it had not played to their end (BotEval::PrepareResume),
	// each still under its place in the plan (its seed, its rows), and the kept logs put together with this run's.
	std::vector<bool> playedJobs;
	const int played = resume ? BotEval::PrepareResume(planPath, wholeJobs, playedJobs) : -1;
	const int jobsLeft = wholeJobs - (std::max)(0, played);
	if (playedBefore)
		*playedBefore = played;
	int workers = 0, maxWorkers = 0;
	if (!BotFarm::IsWorker())
		TestWorkers(jobsLeft, workers, maxWorkers);
	for (const wchar_t* suffix : { L".out.csv", L".done", L".commit" })
		for (const std::wstring& old : TestLogs(planPath, suffix))
			DeleteFileW(old.c_str());
	g_evalWholePlan = planPath;
	g_evalMerge = resume;
	if (resume && jobsLeft <= 0)
	{
		// every replay played already (it stopped after the last one): its log is the kept ones
		std::string error;
		if (!MergeTestLogs(error))
		{
			g_evalMerge = false;
			whyNot = error;
			return false;
		}
		g_evalMerge = false;
		g_status = Status();
		g_status.stage = Stage_Done;
		g_status.progress = 1.f;
		g_status.request.steamId = plan.steamId;
		g_status.request.character = plan.character;
		g_status.request.playerName = "evaluation";
		LOG(1, "[BotBuilder] evaluation: all %d replay plays were played before it stopped: their logs put together\n", wholeJobs);
		return true;
	}
	g_farm = workers > 0 && BotFarm::Create(plan.steamId, plan.character, jobsLeft, workers, maxWorkers, planPath);
	g_launchesHeld = false;
	LoadWaitLimits();
	if (g_farm)
		HoldWorkerLaunches();
	if (!BotEval::Open(g_farm || g_evalMerge ? CopyLogPath(planPath) : planPath, plan, whyNot))
	{
		if (g_farm)
			BotFarm::Close();
		g_farm = false;
		g_evalMerge = false;
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_workerDone)
		{
			whyNot = "the last build is still stopping";
			BotEval::Close();
			g_evalMerge = false;
			return false;
		}
		g_jobs.clear();
		g_fetch.clear();
		g_farmIndex.clear();
		// One copy plays them in order; with hidden copies they go on the shared queue the way a
		// build's downloaded replays do (FarmTick publishes g_fetch).
		// Each replay is played from the side the bot recorded it from (its frames.bin): a
		// bot whose key is not a player (a group bot, a replay search) has no player to look
		// for in the file, and "the player is not in this replay" skipped its whole exam
		// (Kishin+'s group bot, 2026-11-22). The same side as before for a player's own bot.
		std::map<std::string, int> recordedSide;
		BotData::ForEachSegment(BotData::BotFolder(plan.steamId, plan.character) + L"\\frames.bin", [&recordedSide](const BotData::SegmentHeader& h) {
			if (h.filename[31] != BotData::kAugmentMark)
				recordedSide[std::string(h.filename, strnlen(h.filename, 31))] = h.selfSide & 1;
			return true;
		});
		g_evalSidesKnown = !plan.jobs.empty();
		for (size_t i = 0; i < plan.jobs.size(); ++i)
		{
			if (i < playedJobs.size() && playedJobs[i])
				continue;
			Job job;
			job.entry.filename = plan.jobs[i].filename;
			job.entry.winner = -1;
			job.state = Job_Ready;
			job.planIndex = (int)i;
			const auto known = recordedSide.find(job.entry.filename);
			if (known != recordedSide.end())
				job.side = known->second;
			else
				g_evalSidesKnown = false;
			(g_farm ? g_fetch : g_jobs).push_back(job);
		}
		if (g_farm)
			BotFarm::SetSource(g_evalSidesKnown, 0);
		g_collectDone = true;
		g_workerError.clear();
		g_exhausted = true;
		g_usualName.clear();
	}
	g_eval = true;
	g_farmDone = false;
	g_published = 0;
	g_reported = 0;
	g_moreWanted = 0;
	g_moreAskedAt = -1;
	g_cancel = false;
	g_status = Status();
	g_status.stage = Stage_Collecting;
	MuteForReplays();
	g_status.request.steamId = plan.steamId;
	g_status.request.character = plan.character;
	g_status.request.replayCount = jobsLeft;
	g_status.request.playerName = "evaluation";
	g_status.request.fromList = g_evalSidesKnown || (BotFarm::IsWorker() && BotFarm::FromList());   // play the recorded sides
	g_status.message = "Loading the bot for the evaluation...";
	g_sub = Sub_Navigate;
	g_nextJob = 0;
	g_currentJob = -1;
	g_waitFrames = 0;
	g_requestedTheater = false;
	g_buildStartMs = GetTickCount64();
	g_firstReplayMs = 0;
	g_previousBudget = ReplaySim::GetBudgetMs();
	ReplaySim::SetBudgetMs(BuildBudgetMs());
	PlayTest(plan);
	LOG(1, "[BotBuilder] evaluation start: %d replay plays, holdout %d/%d, %d-frame windows%s\n", (int)plan.jobs.size(),
		plan.holdoutRem, plan.holdoutMod, plan.windowFrames, g_farm ? ", with hidden copies of the game" : "");
	if (played > 0)
		LOG(1, "[BotBuilder] evaluation goes on where it stopped: %d of %d replay plays played already, %d left\n", played, wholeJobs, jobsLeft);
	return true;
}

void Cancel()
{
	if (!Busy())
		return;
	g_cancel = true;
	g_status.message = L("Stopping...");
}

Status GetStatus()
{
	if (!g_farm || !BotFarm::IsMain())
		return g_status;
	// The whole build: every copy's counters, and the time left from how fast they are
	// together (same sums as UpdateProgress does for one copy).
	Status s = g_status;
	const BotFarm::Totals t = BotFarm::GetTotals();
	s.recorded = t.recorded;
	s.skipped = t.skipped;
	s.desynced = t.desynced;
	s.partial = t.partial;
	s.frames = t.frames;
	s.copies = (std::max)(1, t.copies);
	const int goal = (std::max)(1, s.request.replayCount);
	const int tried = s.recorded + s.skipped;
	const double usable = tried >= 4 ? (std::max)(0.25, (double)s.recorded / tried) : 0.9;
	double perTry = 7.0 / s.copies;
	if (tried > 0 && g_firstReplayMs)
		perTry = (GetTickCount64() - g_firstReplayMs) / 1000.0 / (tried + t.inFlight);
	s.secondsPerReplay = perTry;
	const double left = (std::max)(0.0, goal - s.recorded - t.inFlight * usable);
	s.etaSeconds = left / usable * perTry;
	const float progress = (float)((s.recorded + t.inFlight) / goal);
	s.progress = progress > 1.f ? 1.f : progress;
	if (s.stage == Stage_Running && t.inFlight > 0)
	{
		char buf[160];
		if (g_eval)
			s.message = L("The bot is taking its exam in the replays it never learned from...");
		else
		{
			sprintf_s(buf, L("Learning from replay %d of %d").c_str(), (std::min)(goal, s.recorded + 1), goal);
			s.message = buf;
		}
	}
	return s;
}

void SetBudgetMs(int ms) { g_budgetMs = ms; }

int GetBudgetMs() { return g_budgetMs; }

namespace
{
	// Evaluation only ("set skipintro 1"), to reproduce the old behaviour: skips the character
	// intros before round 1 the way a Start press does. A build must NOT do this: a replay
	// plays the intros for as long as the players let them run in the real match, and the
	// inputs they pressed meanwhile did nothing; with the intros cut short those inputs move
	// the characters and round 1 goes another way. The control tool's "hurry" did exactly that
	// to every build until 2026-11-13 (Automation::Hurry now leaves replays alone), which is
	// where most "unusable" database replays came from.
	// The replay being played is in its character intros or story event (match phases 0, 1).
	bool IntroRunning()
	{
		return g_sub == Sub_Playing && ReplaySim::InReplay() && g_gameVals.pMatchState && *g_gameVals.pMatchState < 2;
	}

	// The game's background file reader has nothing queued (AAWin_CFileReader_Thread, lazy
	// static at RVA 0x65C140, guard bit at 0x65C198, queue count at +0x2C; ExitDiagnostics).
	bool FileReaderIdle()
	{
		const char* base = Base();
		if (!(*(const uint32_t*)(base + 0x0065C198) & 1))
			return true;
		return *(const volatile int32_t*)(base + 0x0065C140 + 0x2C) == 0;
	}

	bool IntroFast()
	{
		static int idleFrames = 0;
		if (!IntroRunning())
		{
			idleFrames = 0;
			return false;
		}
		++g_introFrames;
		// (An unpaced intro frame could still draw something a frame before it existed, even
		// with the file reader idle: ReplaySim's draw lookup guard skips such a draw.)
		if (!FileReaderIdle())
		{
			idleFrames = 0;
			return false;
		}
		if (++idleFrames <= 4)   // what was just read has been collected
			return false;
		++g_introFastFrames;
		return true;
	}

	void SkipIntrosNow()
	{
		__try
		{
			OfflineMode::SkipVersusIntros((uintptr_t)Base() - 0x400000);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}
}

bool FastFrames()
{
	static const bool enabled = GetEnvironmentVariableW(L"BBCF_IM_FASTFRAMES", nullptr, 0) > 0;   // off: see the Ghost Bots development notes
	return enabled && Busy() && IntroRunning();
}

void WorkerOnFrame()
{
	// A hidden copy started by another copy's build (BotFarm): waits for the menus, joins the
	// build, and ends its process when the build is over or the copy that started it is gone.
	if (BotFarm::AttachWorker())
	{
		static HANDLE mainCopy = nullptr;
		static bool looked = false, joined = false;
		static int ready = 0;
		if (!looked)
		{
			looked = true;
			wchar_t value[16] = {};
			const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", value, 16);
			if (len > 0 && len < 16)
				mainCopy = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(value));
		}
		BotFarm::HeadlessTick();
		if ((mainCopy && WaitForSingleObject(mainCopy, 0) == WAIT_OBJECT_0) || (!Busy() && (joined || BotFarm::Stopped())))
			TerminateProcess(GetCurrentProcess(), 0);
		if (!Busy())
			BotFarm::Heartbeat(BotFarm::Counters());
		// Test switch for worker crash handling (no Steam dump in the game folder, one mod bundle
		// per session): with BBCF_IM\test_worker_crash.flag present, a worker faults on the game's
		// main thread ~10 s after joining, like a real worker crash.
		static int sinceJoined = 0;
		if (joined && ++sinceJoined == 600 && GetFileAttributesW(GamePathW(L"BBCF_IM\\test_worker_crash.flag").c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			LOG(0, "[BotBuilder] test_worker_crash.flag: this worker faults now\n");
			*(volatile int*)nullptr = 0;
		}
		std::string why;
		if (!joined && CanStartHere(why) && ++ready >= 60)
		{
			joined = true;
			if (!StartFarmWorker(why))
			{
				LOG(1, "[BotBuilder] this worker could not join the build: %s\n", why.c_str());
				TerminateProcess(GetCurrentProcess(), 1);
			}
		}
		return;
	}
	// A test copy (BotFarm::LaunchTestCopy, or a test script): plays the share of a test named in
	// BBCF_IM\replayai_worker_<n>.txt, then ends.
	static int worker = -2;
	static int readyFrames = 0;
	static bool started = false;
	if (worker == -2)
	{
		wchar_t value[8] = {};
		const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_WORKER", value, 8);
		worker = len > 0 && len < 8 ? _wtoi(value) : -1;
	}
	if (worker < 0)
		return;
	// A worker lives only as long as the copy that started it (BBCF_IM_WORKER_PARENT=<pid>),
	// and can run unseen (BBCF_IM_WORKER_HIDE=1): to the user it is one game.
	static HANDLE parent = nullptr;
	static bool setUp = false;
	if (!setUp)
	{
		setUp = true;
		wchar_t value[16] = {};
		DWORD len = GetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", value, 16);
		if (len > 0 && len < 16)
			parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(value));
		len = GetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", value, 16);
		if (len > 0 && value[0] == L'1' && g_gameProc.hWndGameWindow)
			ShowWindow(g_gameProc.hWndGameWindow, SW_HIDE);
	}
	if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0)
		TerminateProcess(GetCurrentProcess(), 0);
	// the copy that split the test stopped it (<share>.stop)
	static std::wstring s_plan;
	static int s_stopCheck = 0;
	if (!s_plan.empty() && ++s_stopCheck % 30 == 0 && GetFileAttributesW((s_plan + L".stop").c_str()) != INVALID_FILE_ATTRIBUTES)
	{
		LOG(1, "[BotBuilder] worker %d: the test was stopped\n", worker);
		TerminateProcess(GetCurrentProcess(), 0);
	}
	BotFarm::HeadlessTick();   // hidden and muted for good: the game shows its window again by itself
	if (started)
	{
		if (!Busy())
		{
			LOG(1, "[BotBuilder] worker %d done: %s\n", worker, g_status.message.c_str());
			TerminateProcess(GetCurrentProcess(), 0);
		}
		return;
	}
	std::string why;
	if (!CanStartHere(why) || ++readyFrames < 120)
		return;
	started = true;
	wchar_t name[64];
	swprintf_s(name, L"BBCF_IM\\replayai_worker_%d.txt", worker);
	std::wstring plan;
	FILE* f = nullptr;
	if (_wfopen_s(&f, GamePathW(name).c_str(), L"rb") == 0 && f)
	{
		char line[600] = {};
		fgets(line, sizeof(line) - 1, f);
		fclose(f);
		std::string text(line);
		while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
			text.pop_back();
		plan = utf8_to_utf16(text);
	}
	s_plan = plan;
	if (plan.empty() || !StartEval(plan, why))
	{
		LOG(1, "[BotBuilder] worker %d could not start: %s\n", worker, why.c_str());
		TerminateProcess(GetCurrentProcess(), 1);
	}
}

namespace
{
	// WatchReplay: waiting for an idle theater to start the file in.
	std::wstring g_watchPath;
	bool g_watchPending = false, g_watchAskedTheater = false;
	ULONGLONG g_watchSinceMs = 0;

	bool StartFileFromTheater(const std::wstring& path, std::string& error)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		{
			error = "the replay file is missing";
			return false;
		}
		static ReplayFile file;
		const size_t got = fread(&file, 1, sizeof(file), f);
		fclose(f);
		if (got != sizeof(file) || file.valid == 0 || file.p1_toon >= 0x24 || file.p2_toon >= 0x24)
		{
			error = "this is not a replay file";
			return false;
		}
		char* base = Base();
		char* manager = base + ADDR_ReplayManagerSingleton;
		using GetterFn = char* (__cdecl*)();
		char* hud = ((GetterFn)(base + ADDR_HudObjectManagerGet))();
		void* prePlayObj = hud ? *(void**)(hud + OFFSET_HudObjectManager_TheaterObj) : nullptr;
		if (!prePlayObj)
		{
			error = "the replay theater is not set up";
			return false;
		}
		memcpy(manager + OFFSET_ReplayManager_ReplayBuffer, &file, sizeof(file));
		using CopyInputsFn = int(__thiscall*)(void*);
		if (!((CopyInputsFn)(base + ADDR_Battle_CopyInputs))(manager))
		{
			error = "the game refused the replay data";
			return false;
		}
		// The theater's own play path after its file load (see StartReplayFromTheater).
		using PrePlayFn = void(__thiscall*)(void*);
		using FadeOutFn = void(__cdecl*)(int frames);
		((PrePlayFn)(base + ADDR_ReplayTheater_PrePlay))(prePlayObj);
		int* menu = TheaterMenu();
		menu[0] = 0;
		menu[1] = 0x1E;
		((FadeOutFn)(base + ADDR_Fade_StartOut))(0x1E);
		return true;
	}

	void WatchTick()
	{
		if (!g_watchPending)
			return;
		if (!TheaterIdle())
		{
			if (AtMainMenu() && !g_watchAskedTheater)
			{
				*(int*)(Base() + ADDR_EngineSingleton + OFFSET_Engine_SceneRequest) = 7;
				g_watchAskedTheater = true;
			}
			if (GetTickCount64() - g_watchSinceMs > 30000)
			{
				g_watchPending = false;
				LOG(1, "[ReplayWatch] the replay theater did not open\n");
			}
			return;
		}
		g_watchPending = false;
		std::string error;
		const bool ok = StartFileFromTheater(g_watchPath, error);
		LOG(1, "[ReplayWatch] %ls: %s\n", g_watchPath.c_str(), ok ? "started" : error.c_str());
	}
}

namespace
{
	bool g_leaveForWatch = false;      // LeaveBattleForReplay: torn down, the theater asked for once it is gone
	ULONGLONG g_leaveSinceMs = 0;

	void LeaveForWatchTick()
	{
		if (!g_leaveForWatch)
			return;
		char* engine = Base() + ADDR_EngineSingleton;
		if (*(int*)(engine + OFFSET_Engine_SceneRequest) == 0)
		{
			// the battle is gone and the engine waits for the next scene: the replay theater
			*(int*)(engine + OFFSET_Engine_NextScene) = kSceneReplayTheater;
			g_leaveForWatch = false;
			LOG(1, "[ReplayWatch] left the battle for a replay (%llu ms)\n", GetTickCount64() - g_leaveSinceMs);
		}
		else if (GetTickCount64() - g_leaveSinceMs > 15000)
		{
			g_leaveForWatch = false;
			LOG(1, "[ReplayWatch] the battle did not end in time\n");
		}
	}
}

bool CanLeaveBattleForReplay(std::string& whyNot)
{
	if (Busy())
	{
		whyNot = L("a bot is being built");
		return false;
	}
	if (!Base() || !g_gameVals.pGameState || !g_gameVals.pGameMode)
	{
		whyNot = L("the game is not ready");
		return false;
	}
	const int mode = *g_gameVals.pGameMode, state = *g_gameVals.pGameState;
	if (mode == GameMode_Online)
	{
		whyNot = L("you are online: leaving would end the match for your opponent");
		return false;
	}
	const bool battle = state == GameState_InMatch || (state >= GameState_VictoryScreen && state <= GameState_VictoryScreen2);
	if (!battle || (mode != GameMode_Training && mode != GameMode_Versus && mode != GameMode_ReplayTheater))
	{
		whyNot = L("this mode's progress would be lost");
		return false;
	}
	if (g_leaveForWatch)
	{
		whyNot = L("already leaving");
		return false;
	}
	return true;
}

bool LeaveBattleForReplay(std::string& whyNot)
{
	if (!CanLeaveBattleForReplay(whyNot))
		return false;
	// as a build leaves the replays it learned from (LeaveBattle): teardown only, then the theater
	*(int*)(Base() + ADDR_EngineSingleton + OFFSET_Engine_SceneRequest) = 0x10;
	if (*g_gameVals.pGameMode == GameMode_ReplayTheater)
		ReplaySim::EndReplayNow();
	g_leaveForWatch = true;
	g_leaveSinceMs = GetTickCount64();
	LOG(1, "[ReplayWatch] leaving the battle (mode %d) for a replay\n", *g_gameVals.pGameMode);
	return true;
}

bool WatchReplay(const std::wstring& path, std::string& whyNot)
{
	if (Busy())
	{
		whyNot = L("a bot is being built");
		return false;
	}
	if (!CanStartHere(whyNot))
		return false;
	g_watchPath = path;
	g_watchPending = true;
	g_watchAskedTheater = false;
	g_watchSinceMs = GetTickCount64();
	return true;
}

void OnFrame()
{
	RestoreSoundAfterCrash();
	LeaveForWatchTick();
	WatchTick();
	if (!Busy())
	{
		// The pool is started by a file, so that it also runs in builds without the dev
		// commands: BBCF_IM\ReplayAI\Pool\start.txt holding "<replays> [copies of the game]",
		// taken (and deleted) at the main menu or in the replay theater. Only looked for there:
		// a file stat every 2 s anywhere else (in a match, online) would be a disk touch for nothing.
		static unsigned tick = 0;
		std::string whyNot;
		if (++tick % 120 == 0 && CanStartHere(whyNot))
		{
			const std::wstring start = GamePathW(L"BBCF_IM\\ReplayAI\\Pool\\start.txt");
			FILE* f = nullptr;
			if (GetFileAttributesW(start.c_str()) != INVALID_FILE_ATTRIBUTES &&
				_wfopen_s(&f, start.c_str(), L"rb") == 0 && f)
			{
				int count = 0, workers = -1;
				const int got = fscanf_s(f, "%d %d", &count, &workers);
				fclose(f);
				DeleteFileW(start.c_str());
				DeleteFileW(GamePathW(L"BBCF_IM\\ReplayAI\\Pool\\finished.txt").c_str());
				Request request;
				request.steamId = BotData::kPoolSteam;
				request.playerName = "pool";
				// One build holds 8,192 replays in the copies' shared queue (rejected ones
				// included): a longer list is recorded in runs of this many, and whoever wrote
				// the file writes it again when Pool\finished.txt appears.
				request.replayCount = (std::min)(count, 7500);
				request.workers = got >= 2 ? workers : -1;
				const bool ok = got >= 1 && count > 0 && Start(request, whyNot);
				LOG(1, "[BotBuilder] pool start file: %d replays, %d copies: %s\n", count, request.workers, ok ? "started" : whyNot.c_str());
			}
		}
		return;
	}

	// Uncapped only while a battle loads (its loader advances once per frame): never while a
	// replay plays or a scene is torn down, where running the game's frames back to back has
	// nothing to gain and is not how the game was ever run.
	SetFrameLimiter(!(g_sub == Sub_WaitStart && SceneLoading()));
	SetIntroPace(IntroFast());   // the character intros, at four times the normal pace (see SetIntroPace)
	if ((g_sub == Sub_WaitStart || g_sub == Sub_Playing) && g_eval && BotEval::SkipIntros())
		SkipIntrosNow();

	// Snapshot what the worker has.
	if (g_farm)
		FarmTick();
	int total = 0;
	bool collectDone = false, workerDone = false, exhausted = false;
	int downloaded = 0;
	int found = 0;
	std::string workerError;
	JobState nextState = Job_Pending;
	Job nextJob;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		total = (int)g_jobs.size();
		collectDone = g_collectDone;
		workerDone = g_workerDone;
		exhausted = g_exhausted;
		workerError = g_workerError;
		const std::vector<Job>& fetched = g_farm && BotFarm::IsMain() ? g_fetch : g_jobs;
		found = (int)fetched.size();
		for (const Job& j : fetched)
			if (j.state != Job_Pending)
				++downloaded;
		if (g_nextJob < total)
		{
			nextJob = g_jobs[g_nextJob];
			nextState = nextJob.state;
		}
	}
	g_status.found = found;
	g_status.downloaded = downloaded;

	if (g_status.stage == Stage_Collecting)
	{
		if (g_eval)
		{
			// The bot (without the held-out replays) loads in the background first.
			const BotRuntime::Status rt = BotRuntime::GetStatus();
			if (rt.state == BotRuntime::State_Failed)
			{
				Finish(Stage_Failed, rt.message);
				return;
			}
			if (rt.state == BotRuntime::State_Loading)
				return;
			if (g_evalHasOpp)
			{
				// and the opponent's bot of a closed-loop plan
				const BotRuntime::Status ro = BotRuntime::GetStatus(1);
				if (ro.state == BotRuntime::State_Failed)
				{
					Finish(Stage_Failed, "the opponent's bot: " + ro.message);
					return;
				}
				if (ro.state == BotRuntime::State_Loading)
					return;
			}
		}
		if (!collectDone)
			return;
		if (found == 0)
		{
			Finish(g_cancel ? Stage_Cancelled : Stage_Failed, g_cancel ? L("Cancelled.") : workerError);
			return;
		}
		g_status.stage = Stage_Running;
	}

	if (g_sub == Sub_Playing)
	{
		if (ReplaySim::InReplay())
		{
			if (!g_tFight && g_gameVals.pMatchState && *g_gameVals.pMatchState == 3)
				g_tFight = GetTickCount64();
			// Done as soon as the match is decided (nothing after it is recorded) or it desynced
			// (nothing after that can be used): leave the battle now.
			const bool matchOver = g_gameVals.pMatchState && *g_gameVals.pMatchState >= 7;
			if (matchOver || (g_eval ? BotEval::ReplayDone() : ReplaySim::Desynced()) || g_cancel)
			{
				g_tOver = GetTickCount64();
				LOG(1, "[BotBuilder] timing: load %llu ms, intro %llu ms, play %llu ms (intro frames %d, %d at 4x, %ld draws skipped so far)\n",
					g_tBattle - g_tStart, (g_tFight ? g_tFight : g_tOver) - g_tBattle, g_tOver - (g_tFight ? g_tFight : g_tBattle),
					g_introFrames, g_introFastFrames, ReplaySim::DrawCommandsSkipped());
				LogAddressSpace();
				g_introFrames = 0;
				g_introFastFrames = 0;
				FinishReplay(total);
				LeaveBattle();
				return;
			}
			char buf[160];
			sprintf_s(buf, L("Learning from replay %d of %d").c_str(), g_status.recorded + 1, g_status.request.replayCount);
			g_status.message = buf;
			UpdateProgress(total);
			return;
		}
		// It ended on its own (it should not get that far): back to the theater flow.
		FinishReplay(total);
		g_sub = Sub_Navigate;
		g_waitFrames = 0;
		return;
	}

	if (g_sub == Sub_Reuse)
	{
		// ReusePreTick takes it from here, in the battle's next update.
		if (WaitedLongerThan(5000))
		{
			g_reusePending = false;
			LeaveBattle();
		}
		return;
	}

	if (g_sub == Sub_Teardown)
	{
		char* engine = Base() + ADDR_EngineSingleton;
		if (*(int*)(engine + OFFSET_Engine_SceneRequest) != 0)
		{
			// The battle being torn down is the game unloading a scene: as slow as a load on a
			// busy PC, so it gets the loading limit (30 s could stop a build on a slow PC, 2026-12-24).
			if (WaitedLongerThan(WaitLimit(kNavigateTimeoutMs, true)))
				Finish(Stage_Failed, L("The game did not leave the replay."));
			return;
		}
		// The battle is gone and the engine waits for the next scene: chain the next replay
		// straight into a new battle, or go back to the theater when there is none to play now.
		int side = 0;
		std::string error;
		const NextJob next = PickNextJob(total, nextState, exhausted, downloaded);
		if (next == Next_Ready && !g_cancel && !(g_eval && BotEval::Rewinds()))
		{
			if (StartReplayChained(nextJob, side, error))
			{
				LOG(1, "[BotBuilder] timing: leave %llu ms\n", GetTickCount64() - g_tOver);
				g_tStart = GetTickCount64();
				g_tFight = 0;
				BeginRecording(nextJob, side);
				g_currentJob = g_nextJob++;
				g_sub = Sub_WaitStart;
				g_waitFrames = 0;
				g_replayStartMs = GetTickCount64();
				return;
			}
			LOG(1, "[BotBuilder] cannot play %s: %s\n", nextJob.entry.filename.c_str(), error.c_str());
			++g_status.skipped;
			++g_nextJob;
		}
		*(int*)(engine + OFFSET_Engine_NextScene) = kSceneReplayTheater;
		g_sub = Sub_Navigate;
		g_waitFrames = 0;
		return;
	}

	if (g_cancel)
	{
		if (g_farmDone)
		{
			// The farm reached the goal: this copy's "cancel" was only how it left its replay.
			const BotFarm::Totals t = BotFarm::GetTotals();
			char buf[160];
			_snprintf_s(buf, _TRUNCATE, L("Done: %d replays, %lld frames of %s.").c_str(), t.recorded, t.frames, g_status.request.playerName.c_str());
			Finish(t.recorded > 0 ? Stage_Done : Stage_Failed, t.recorded > 0 ? std::string(buf) : L("None of the replays could be used."));
		}
		else
			Finish(Stage_Cancelled, L("Cancelled."));
		return;
	}

	if (g_sub == Sub_WaitStart)
	{
		// From the theater, its Leave sends the game to the VS splash (0xE), which shows the
		// portraits for ~8 s before it loads the battle. Nobody watches a build: go to the
		// battle (0xF) directly, as a teleport does. The VS Init's resume save only runs in
		// modes 5/6, so nothing the replay needs is skipped.
		int& nextScene = *(int*)(Base() + ADDR_EngineSingleton + OFFSET_Engine_NextScene);
		if (nextScene == 0xE && SceneRunningOrLeaving(kSceneReplayTheater))
		{
			nextScene = 0xF;
			LOG(1, "[BotBuilder] VS screen skipped\n");
		}
		if (ReplaySim::InReplay())
		{
			g_tBattle = GetTickCount64();
			g_sub = Sub_Playing;
			ReleaseWorkerLaunches("the first replay has loaded");
			return;
		}
		g_status.message = L("Loading a replay...");
		UpdateProgress(total);
		// Anything but the theater sitting there is the replay on its way (the theater's Leave,
		// the VS splash, the battle loading); only a replay that left the theater idle again
		// gets the short limit.
		if (WaitedLongerThan(WaitLimit(g_startLimitMs, GameBusyLoading() || !SceneRunning(kSceneReplayTheater))))
		{
			ReleaseWorkerLaunches("the first replay did not start");
			LOG(1, "[BotBuilder] replay %s never started\n", nextJob.entry.filename.c_str());
			BotRecorder::Abort();
			++g_status.skipped;
			g_currentJob = -1;
			g_sub = Sub_Navigate;
			g_waitFrames = 0;
		}
		return;
	}

	// Sub_Navigate: get to an idle replay theater, then start the next ready replay from it.
	if (!TheaterIdle())
	{
		if (AtMainMenu() && !g_requestedTheater)
		{
			*(int*)(Base() + ADDR_EngineSingleton + OFFSET_Engine_SceneRequest) = 7;
			g_requestedTheater = true;
			LOG(1, "[BotBuilder] main menu -> replay theater\n");
		}
		g_status.message = L("Opening the replay theater...");
		const bool loading = GameBusyLoading() || ReplaySim::InReplay();
		if (WaitedLongerThan(WaitLimit(g_navigateLimitMs, loading)) && !SceneRunning(kSceneReplayTheater) && !ReplaySim::InReplay())
		{
			LOG(1, "[BotBuilder] gave up getting to the replay theater: scene %d step %d lock %d request %d, %d frames\n",
				g_gameVals.pGameState ? *g_gameVals.pGameState : -1, EngineInt(OFFSET_Engine_SceneStep),
				EngineInt(OFFSET_Engine_TransitionLock), EngineInt(OFFSET_Engine_SceneRequest), g_waitFrames);
			std::string why;
			Finish(Stage_Failed, loading && !g_legacyWaits ? L("The game took too long to load (over 5 minutes).")
				: CanStartHere(why) ? L("The replay theater did not open.") : L("Left the menus during the build: ") + why + ".");
		}
		return;
	}
	g_requestedTheater = false;
	g_waitFrames = 0;

	switch (PickNextJob(total, nextState, exhausted, downloaded))
	{
	case Next_Wait:
		UpdateProgress(total);
		return;
	case Next_Done:
		return;   // PickNextJob finished the build
	case Next_Skip:
		return;
	case Next_Ready:
		break;
	}

	int side = 0;
	std::string error;
	if (!StartReplayFromTheater(nextJob, side, error))
	{
		LOG(1, "[BotBuilder] cannot play %s: %s\n", nextJob.entry.filename.c_str(), error.c_str());
		++g_status.skipped;
		++g_nextJob;
		UpdateProgress(total);
		return;
	}
	BeginRecording(nextJob, side);
	g_currentJob = g_nextJob++;
	g_sub = Sub_WaitStart;
	g_waitFrames = 0;
	g_replayStartMs = GetTickCount64();
	g_tStart = g_replayStartMs;
	g_tFight = 0;
	if (!g_firstReplayMs)
		g_firstReplayMs = g_replayStartMs;
	g_status.message = L("Loading a replay...");
}
}
