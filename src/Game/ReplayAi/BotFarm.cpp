#include "BotFarm.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <TlHelp32.h>
#include <algorithm>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace BotFarm
{
namespace
{
	constexpr int kMaxJobs = 8192;
	constexpr uint32_t kMagic = 0x4D524146;   // "FARM"
	constexpr ULONGLONG kLaunchGapMs = 4000;      // between two worker launches
	// A copy that is gone is seen at once (PidAlive); these limits are only for a copy that is
	// still there and silent. A slow PC (few cores, every copy loading at once, a busy disk, an
	// antivirus scan of each new copy) is only slow: a copy killed for it loses its replay and
	// boots again, which makes the build slower still, and a replay that took two copies down
	// is dropped. Kam 2026-12-24 (Vega's "It stopped before the end"): give up on critical
	// evidence only, with limits far above a slow PC's worst pause.
	constexpr ULONGLONG kAttachTimeoutMs = 60000;  // from launch to the copy saying it exists (was 25 s)
	constexpr ULONGLONG kBootTimeoutMs = 300000;   // from launch to the first heartbeat of a running game (was 2 min)
	constexpr ULONGLONG kSilenceTimeoutMs = 180000; // no frame for this long = frozen (was 30 s)
	// Until a copy has recorded its first replay it is still loading (the title skip, the theater,
	// its first battle), with every other copy loading beside it: a frame can take far longer
	// then, and a copy killed there starts its whole boot again (2026-11-20: 17 restarts in a
	// build's first 4 minutes, none of them a real hang).
	constexpr ULONGLONG kStartSilenceTimeoutMs = 300000;   // (was 2 min)
	constexpr int kMaxRestarts = 6;               // per worker; after that it is left out

	enum JobState : LONG { Job_Free = 0, Job_Ready, Job_Claimed, Job_Done };

	struct SharedJob
	{
		char filename[40];
		int8_t side, p1Char, p2Char, winner;
		volatile LONG state;
		LONG owner;
		LONG attempts;
		LONG key;                   // BotBuilder's battle key of the replay (matchup, stage...), -1 unknown
		LONG planIndex;             // a test: the replay's place in the plan
	};

	struct Slot
	{
		volatile LONG pid;          // 0 = nobody
		volatile LONG frames;       // rendered frames (0 until the game runs)
		ULONGLONG heartbeatMs;      // GetTickCount64 of the last frame
		LONG recorded, skipped, desynced, partial;
		LONGLONG fightFrames;
		float replayProgress;
		LONG playing;
		// Odd while the copy is writing its counters: a reader never takes half of one update
		// (a new "recorded" with the old replay progress put the progress bar ahead, then back).
		volatile LONG seq;
	};

	struct Shared
	{
		uint32_t magic;
		uint32_t mainPid;
		uint64_t steamId;
		int32_t character;
		int32_t replayTarget;
		char playerName[128];
		// Which side each replay is recorded from: the list's (a replay search, a group bot, a
		// bot recorded again), and whose replays these are when not the key's own player.
		int32_t fromList;
		uint64_t sourceSteam;
		wchar_t testPlan[300];      // a test (BotEval plan path), "" = a build
		volatile LONG stop;
		volatile LONG jobCount;
		Slot slots[kMaxWorkers + 1];   // 0 = the main copy
		// A parked worker stays in the replay theater and claims nothing (the tuner below
		// takes copies out of the build and puts them back without the cost of a start).
		volatile LONG parked[kMaxWorkers + 1];
		// The battle each copy has up, as its key + 1 (0 = none): a copy takes replays of that
		// battle first and leaves the battles of other copies to them (Claim).
		volatile LONG battleKey[kMaxWorkers + 1];
		// Replays written or being written into the bot, by every copy together (ReserveRecord):
		// never more than replayTarget.
		volatile LONG recordsTaken;
		// Counters of workers that were restarted (their slot starts again from zero).
		LONG carriedRecorded, carriedSkipped, carriedDesynced, carriedPartial;
		LONGLONG carriedFrames;
		SharedJob jobs[kMaxJobs];
	};

	HANDLE g_mapping = nullptr;
	Shared* g_shared = nullptr;
	int g_me = -1;            // slot index: 0 main, 1.. worker, -1 not attached
	int g_workerEnv = -2;     // BBCF_IM_WORKER, -1 none
	bool g_headless = false;

	// Main copy only.
	struct WorkerProc
	{
		bool wanted = false;
		ULONGLONG launchedMs = 0;
		int restarts = 0;
		HANDLE launcher = nullptr;   // the process we started (the game may run in a child of it)
		DWORD launcherPid = 0;
	};
	WorkerProc g_procs[kMaxWorkers + 1];
	ULONGLONG g_lastLaunchMs = 0;
	bool g_holdLaunches = false;   // HoldLaunches
	std::wstring g_mappingName;

	// ---- the number of copies, tuned while the build runs (main copy) ---------------------
	// How many copies are fastest depends on what the PC is short of right now: cores, the
	// disk the game is on, memory, whatever else is running. So it is measured: the build's
	// pace over a window, one copy more, the pace again; kept when it got faster, taken back
	// when it did not, and then one copy fewer is tried the same way (the same pace with
	// fewer copies leaves the PC more room). After that it holds, and probes again every ten
	// minutes, since a long build outlives the state the PC was in when it began.
	constexpr ULONGLONG kTuneSettleMs = 15000;   // after a change, before measuring
	constexpr ULONGLONG kTuneWindowMs = 120000;  // one measurement (40 s could not tell 7 copies from 8: +-8%)
	constexpr ULONGLONG kTuneHoldMs = 600000;    // between two rounds of probing
	constexpr double kTuneUpGain = 1.05;         // one more copy must be this much faster
	constexpr double kTuneDownKeep = 0.98;       // one fewer may cost this much at most
	enum TunePhase { Tune_Off, Tune_Settle, Tune_Base, Tune_ProbeSettle, Tune_Probe, Tune_Hold };
	struct Tuner
	{
		TunePhase phase = Tune_Off;
		int maxWorkers = 0;
		int dir = 1;            // of the probe being made
		bool climbed = false;   // the last probe upwards was kept
		bool triedDown = false; // in this round
		ULONGLONG since = 0;    // start of the phase
		double mark = 0;        // progress at the start of a window
		double base = 0;        // replays a minute before the probe
	} g_tune;

	int ActiveWorkers()
	{
		int n = 0;
		for (int k = 1; k <= kMaxWorkers; ++k)
			if (g_procs[k].wanted && g_procs[k].restarts < kMaxRestarts && !g_shared->parked[k])
				++n;
		return n;
	}
	// Every worker that should be playing is.
	bool WorkersUp()
	{
		for (int k = 1; k <= kMaxWorkers; ++k)
			if (g_procs[k].wanted && g_procs[k].restarts < kMaxRestarts && !g_shared->parked[k] && g_shared->slots[k].frames == 0)
				return false;
		return true;
	}
	bool AddWorker()
	{
		for (int k = 1; k <= kMaxWorkers; ++k)   // a parked one first: it is already running
			if (g_procs[k].wanted && g_procs[k].restarts < kMaxRestarts && g_shared->parked[k])
			{
				InterlockedExchange(&g_shared->parked[k], 0);
				return true;
			}
		for (int k = 1; k <= kMaxWorkers; ++k)
			if (!g_procs[k].wanted)
			{
				g_procs[k] = WorkerProc();
				g_procs[k].wanted = true;
				return true;
			}
		return false;
	}
	bool ParkWorker()
	{
		for (int k = kMaxWorkers; k >= 1; --k)
			if (g_procs[k].wanted && g_procs[k].restarts < kMaxRestarts && !g_shared->parked[k])
			{
				InterlockedExchange(&g_shared->parked[k], 1);
				return true;
			}
		return false;
	}
	double Progress()
	{
		const Totals t = GetTotals();
		return t.recorded + t.skipped + t.inFlight;
	}
	void TuneTo(TunePhase phase)
	{
		g_tune.phase = phase;
		g_tune.since = GetTickCount64();
		g_tune.mark = Progress();
	}
	void Tune()
	{
		Tuner& t = g_tune;
		if (t.phase == Tune_Off)
			return;
		const ULONGLONG now = GetTickCount64();
		const ULONGLONG spent = now - t.since;
		const bool measuring = t.phase == Tune_Base || t.phase == Tune_Probe;
		// A window only counts while every copy that should be playing is.
		if (!WorkersUp())
		{
			if (measuring)
				TuneTo(t.phase == Tune_Base ? Tune_Settle : Tune_ProbeSettle);
			else if (t.phase != Tune_Hold)
				t.since = now;
			return;
		}
		switch (t.phase)
		{
		case Tune_Settle:
			if (spent >= kTuneSettleMs)
				TuneTo(Tune_Base);
			break;
		case Tune_ProbeSettle:
			if (spent >= kTuneSettleMs)
				TuneTo(Tune_Probe);
			break;
		case Tune_Hold:
			if (spent >= kTuneHoldMs)
			{
				t.dir = 1;
				t.climbed = false;
				t.triedDown = false;
				TuneTo(Tune_Base);
			}
			break;
		case Tune_Base:
		case Tune_Probe:
		{
			if (spent < kTuneWindowMs)
				break;
			const double rate = (Progress() - t.mark) * 60000.0 / (double)spent;
			const int copies = ActiveWorkers() + 1;
			bool again = false;   // probe further from the pace just measured
			if (t.phase == Tune_Base)
			{
				t.base = rate;
				again = true;
			}
			else if (t.dir > 0)
			{
				if (rate > t.base * kTuneUpGain)
				{
					LOG(1, "[BotFarm] tuning: %d copies make %.1f replays a minute, %d made %.1f: kept\n", copies, rate, copies - 1, t.base);
					t.base = rate;
					t.climbed = true;
					again = true;
				}
				else
				{
					LOG(1, "[BotFarm] tuning: %d copies make %.1f replays a minute, %d made %.1f: back to %d\n", copies, rate, copies - 1, t.base, copies - 1);
					ParkWorker();
					if (t.climbed || t.triedDown)
						TuneTo(Tune_Hold);
					else
					{
						t.dir = -1;
						TuneTo(Tune_Settle);   // a fresh pace to compare one copy fewer with
					}
				}
			}
			else
			{
				if (rate >= t.base * kTuneDownKeep)
				{
					LOG(1, "[BotFarm] tuning: %d copies make %.1f replays a minute, %d made %.1f: kept\n", copies, rate, copies + 1, t.base);
					if (rate > t.base)
						t.base = rate;
					again = true;
				}
				else
				{
					LOG(1, "[BotFarm] tuning: %d copies make %.1f replays a minute, %d made %.1f: back to %d\n", copies, rate, copies + 1, t.base, copies + 1);
					AddWorker();
					TuneTo(Tune_Hold);
				}
			}
			if (again)
			{
				if (t.dir > 0 && (ActiveWorkers() >= t.maxWorkers || !AddWorker()))
				{
					if (t.climbed || t.triedDown)
					{
						TuneTo(Tune_Hold);
						break;
					}
					t.dir = -1;
				}
				if (t.dir < 0)
				{
					t.triedDown = true;
					if (ActiveWorkers() <= 0 || !ParkWorker())
					{
						TuneTo(Tune_Hold);
						break;
					}
				}
				TuneTo(Tune_ProbeSettle);
			}
			break;
		}
		default:
			break;
		}
	}

	int WorkerEnv()
	{
		if (g_workerEnv == -2)
		{
			wchar_t value[8] = {};
			const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_WORKER", value, 8);
			g_workerEnv = len > 0 && len < 8 ? _wtoi(value) : -1;
			wchar_t hide[4] = {};
			g_headless = g_workerEnv > 0 && GetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", hide, 4) > 0 && hide[0] == L'1';
			// Or an unattended test run on a PC someone is using: "headless=1" in an unexpired BBCF_IM\automation.flag
			// (bbcfctl run -headless) - the game runs with no window on screen, no drawing and no sound, like a worker.
			if (!g_headless)
			{
				FILE* f = nullptr;
				if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\automation.flag").c_str(), L"rb") == 0 && f)
				{
					char text[128] = {};
					fread(text, 1, sizeof(text) - 1, f);
					fclose(f);
					g_headless = _atoi64(text) > (long long)time(nullptr) && strstr(text, "headless=1") != nullptr;
					if (g_headless)
						LOG(1, "[BotFarm] headless: automation.flag asks for no window, drawing or sound\n");
				}
			}
		}
		return g_workerEnv;
	}

	void KillPid(DWORD pid)
	{
		if (!pid)
			return;
		if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid))
		{
			TerminateProcess(h, 0);
			CloseHandle(h);
		}
	}

	bool PidAlive(DWORD pid)
	{
		HANDLE h = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
		if (!h)
			return false;
		const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
		CloseHandle(h);
		return alive;
	}

	void Launch(int k)
	{
		WorkerProc& p = g_procs[k];
		if (p.launcher)
		{
			CloseHandle(p.launcher);
			p.launcher = nullptr;
		}
		Slot& slot = g_shared->slots[k];
		memset(&slot, 0, sizeof(slot));

		// The child inherits this environment. Steam's own variables are already in it when
		// the game was started by Steam; set them when it was not.
		wchar_t value[64];
		swprintf_s(value, L"%d", k);
		SetEnvironmentVariableW(L"BBCF_IM_WORKER", value);
		SetEnvironmentVariableW(L"BBCF_IM_FARM", g_mappingName.c_str());
		swprintf_s(value, L"%lu", GetCurrentProcessId());
		SetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", value);
		SetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", L"1");
		if (GetEnvironmentVariableW(L"SteamAppId", nullptr, 0) == 0)
		{
			SetEnvironmentVariableW(L"SteamAppId", L"586140");
			SetEnvironmentVariableW(L"SteamGameId", L"586140");
		}

		std::wstring exe = GamePathW(L"BBCF.exe");
		std::wstring commandLine = L"\"" + exe + L"\"";
		STARTUPINFOW si = { sizeof(si) };
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		PROCESS_INFORMATION pi = {};
		const BOOL ok = CreateProcessW(exe.c_str(), &commandLine[0], nullptr, nullptr, FALSE, 0, nullptr,
			GetGameDirectoryW().c_str(), &si, &pi);
		SetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr);
		SetEnvironmentVariableW(L"BBCF_IM_FARM", nullptr);
		SetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", nullptr);
		SetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", nullptr);
		p.launchedMs = GetTickCount64();
		g_lastLaunchMs = p.launchedMs;
		if (!ok)
		{
			LOG(1, "[BotFarm] worker %d could not be started (error %lu)\n", k, GetLastError());
			p.restarts = kMaxRestarts;   // no point trying again
			return;
		}
		CloseHandle(pi.hThread);
		p.launcher = pi.hProcess;
		p.launcherPid = pi.dwProcessId;
		LOG(1, "[BotFarm] worker %d started (launcher pid %lu, try %d)\n", k, pi.dwProcessId, p.restarts + 1);
	}

	// The worker is gone or frozen: its replay goes back to the queue, its counters are kept.
	void Retire(int k, const char* why)
	{
		Slot& slot = g_shared->slots[k];
		LOG(1, "[BotFarm] worker %d %s (pid %ld, %ld frames, %ld recorded)\n", k, why, slot.pid, slot.frames, slot.recorded);
		KillPid((DWORD)slot.pid);
		// The game runs in a child of what we started; a copy that never said it exists
		// (stuck on an error box before the mod was up) is only reachable that way.
		if (g_procs[k].launcherPid)
		{
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
			if (snapshot != INVALID_HANDLE_VALUE)
			{
				PROCESSENTRY32W entry = { sizeof(entry) };
				if (Process32FirstW(snapshot, &entry))
					do
					{
						if (entry.th32ParentProcessID == g_procs[k].launcherPid)
							KillPid(entry.th32ProcessID);
					} while (Process32NextW(snapshot, &entry));
				CloseHandle(snapshot);
			}
		}
		if (g_procs[k].launcher)
			TerminateProcess(g_procs[k].launcher, 0);
		// The copy's log is written again from the start by its next try: keep this one
		// (DEBUG_worker<k>_try<n>.txt) to see why it stopped.
		{
			const std::wstring log = GamePathW((L"BBCF_IM\\DEBUG_worker" + std::to_wstring(k) + L".txt").c_str());
			const std::wstring kept = GamePathW((L"BBCF_IM\\DEBUG_worker" + std::to_wstring(k) + L"_try" + std::to_wstring(g_procs[k].restarts + 1) + L".txt").c_str());
			for (int attempt = 0; attempt < 10 && !CopyFileW(log.c_str(), kept.c_str(), FALSE); ++attempt)
				Sleep(50);   // the killed process can still hold the file for a moment
		}
		const LONG count = g_shared->jobCount;
		for (LONG i = 0; i < count; ++i)
		{
			SharedJob& job = g_shared->jobs[i];
			if (job.state == Job_Claimed && job.owner == k)
			{
				// A replay that took two workers down is not tried a third time.
				InterlockedExchange(&job.state, job.attempts >= 2 ? Job_Done : Job_Ready);
			}
		}
		g_shared->carriedRecorded += slot.recorded;
		g_shared->carriedSkipped += slot.skipped;
		g_shared->carriedDesynced += slot.desynced;
		g_shared->carriedPartial += slot.partial;
		g_shared->carriedFrames += slot.fightFrames;
		memset(&slot, 0, sizeof(slot));
		++g_procs[k].restarts;
		g_procs[k].launchedMs = 0;
	}

	// This process's sound, off (ProcessMute). It is asked for again every few seconds until
	// the game has opened its audio.
	void MuteProcess()
	{
		static ULONGLONG lastTry = 0;
		static int done = 0;
		if (done >= 3 || GetTickCount64() - lastTry < 3000)
			return;
		lastTry = GetTickCount64();
		const bool on = true;
		if (ProcessMute(nullptr, &on))
			++done;
	}
}

bool ProcessMute(bool* was, const bool* set)
{
	// The default render session of this process (where the game's XAudio2 plays), as the
	// Windows volume mixer shows it.
	bool ok = false;
	const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	IMMDeviceEnumerator* devices = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&devices)) && devices)
	{
		IMMDevice* device = nullptr;
		if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) && device)
		{
			IAudioSessionManager* manager = nullptr;
			if (SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, (void**)&manager)) && manager)
			{
				ISimpleAudioVolume* volume = nullptr;
				if (SUCCEEDED(manager->GetSimpleAudioVolume(nullptr, FALSE, &volume)) && volume)
				{
					BOOL muted = FALSE;
					ok = true;
					if (was)
						ok = SUCCEEDED(volume->GetMute(&muted)), *was = muted != FALSE;
					if (ok && set)
						ok = SUCCEEDED(volume->SetMute(*set ? TRUE : FALSE, nullptr));
					volume->Release();
				}
				manager->Release();
			}
			device->Release();
		}
		devices->Release();
	}
	if (SUCCEEDED(init))
		CoUninitialize();
	return ok;
}

void* LaunchTestCopy(int k)
{
	wchar_t value[64];
	swprintf_s(value, L"%d", k);
	SetEnvironmentVariableW(L"BBCF_IM_WORKER", value);
	SetEnvironmentVariableW(L"BBCF_IM_FARM", nullptr);
	swprintf_s(value, L"%lu", GetCurrentProcessId());
	SetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", value);
	SetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", L"1");
	if (GetEnvironmentVariableW(L"SteamAppId", nullptr, 0) == 0)
	{
		SetEnvironmentVariableW(L"SteamAppId", L"586140");
		SetEnvironmentVariableW(L"SteamGameId", L"586140");
	}
	std::wstring exe = GamePathW(L"BBCF.exe");
	std::wstring commandLine = L"\"" + exe + L"\"";
	STARTUPINFOW si = { sizeof(si) };
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi = {};
	const BOOL ok = CreateProcessW(exe.c_str(), &commandLine[0], nullptr, nullptr, FALSE, 0, nullptr, GetGameDirectoryW().c_str(), &si, &pi);
	SetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr);
	SetEnvironmentVariableW(L"BBCF_IM_WORKER_PARENT", nullptr);
	SetEnvironmentVariableW(L"BBCF_IM_WORKER_HIDE", nullptr);
	if (!ok)
	{
		LOG(1, "[BotFarm] test copy %d could not be started (error %lu)\n", k, GetLastError());
		return nullptr;
	}
	CloseHandle(pi.hThread);
	LOG(1, "[BotFarm] test copy %d started (pid %lu)\n", k, pi.dwProcessId);
	return pi.hProcess;
}

bool IsWorker() { return WorkerEnv() > 0; }

bool Headless()
{
	WorkerEnv();
	return g_headless;
}

bool AttachWorker()
{
	const int k = WorkerEnv();
	if (k <= 0 || k > kMaxWorkers)
		return false;
	if (g_shared)
		return true;
	wchar_t name[128] = {};
	const DWORD len = GetEnvironmentVariableW(L"BBCF_IM_FARM", name, 128);
	if (len == 0 || len >= 128)
		return false;
	g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
	if (!g_mapping)
		return false;
	g_shared = (Shared*)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
	if (!g_shared || g_shared->magic != kMagic)
	{
		if (g_shared)
			UnmapViewOfFile(g_shared);
		g_shared = nullptr;
		CloseHandle(g_mapping);
		g_mapping = nullptr;
		return false;
	}
	g_me = k;
	Slot& slot = g_shared->slots[k];
	slot.heartbeatMs = GetTickCount64();
	InterlockedExchange(&slot.pid, (LONG)GetCurrentProcessId());
	LOG(1, "[BotFarm] worker %d attached (main pid %u)\n", k, g_shared->mainPid);
	return true;
}

void HeadlessTick()
{
	if (!Headless())
		return;
	const HWND window = g_gameProc.hWndGameWindow;
	if (window && IsWindowVisible(window))
	{
		const LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
		SetWindowLongPtrW(window, GWL_EXSTYLE, (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
		ShowWindow(window, SW_HIDE);
	}
	MuteProcess();
}

bool Create(uint64_t steamId, int character, int replayTarget, int workers, int maxWorkers, const std::wstring& testPlan)
{
	Close();
	if (workers <= 0)
		return false;
	if (workers > kMaxWorkers)
		workers = kMaxWorkers;
	if (maxWorkers > kMaxWorkers)
		maxWorkers = kMaxWorkers;
	wchar_t name[64];
	swprintf_s(name, L"Local\\BBCF_IM_Farm_%lu_%llu", GetCurrentProcessId(), GetTickCount64());
	g_mappingName = name;
	g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name);
	if (!g_mapping)
		return false;
	g_shared = (Shared*)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared));
	if (!g_shared)
	{
		CloseHandle(g_mapping);
		g_mapping = nullptr;
		return false;
	}
	memset(g_shared, 0, sizeof(Shared));
	g_shared->mainPid = GetCurrentProcessId();
	g_shared->steamId = steamId;
	g_shared->character = character;
	g_shared->replayTarget = replayTarget;
	wcsncpy_s(g_shared->testPlan, testPlan.c_str(), _TRUNCATE);
	g_shared->slots[0].pid = (LONG)GetCurrentProcessId();
	g_shared->slots[0].heartbeatMs = GetTickCount64();
	g_shared->magic = kMagic;
	g_me = 0;
	for (int k = 0; k <= kMaxWorkers; ++k)
	{
		if (g_procs[k].launcher)
			CloseHandle(g_procs[k].launcher);
		g_procs[k] = WorkerProc();
		g_procs[k].wanted = k >= 1 && k <= workers;
	}
	g_lastLaunchMs = 0;
	g_holdLaunches = false;
	g_tune = Tuner();
	if (maxWorkers > 0)
	{
		g_tune.maxWorkers = maxWorkers;
		TuneTo(Tune_Settle);
	}
	LOG(1, "[BotFarm] farm %ls: %d workers wanted%s\n", name, workers, maxWorkers > 0 ? ", tuned while it runs" : "");
	return true;
}

void SetSource(bool fromList, uint64_t sourceSteam)
{
	if (g_shared && g_me == 0)
	{
		g_shared->fromList = fromList ? 1 : 0;
		g_shared->sourceSteam = sourceSteam;
	}
}

bool FromList() { return g_shared && g_shared->fromList != 0; }
uint64_t SourceSteam() { return g_shared ? g_shared->sourceSteam : 0; }

void SetPlayerName(const std::string& name)
{
	if (g_shared && g_me == 0)
		strncpy_s(g_shared->playerName, name.c_str(), _TRUNCATE);
}

bool Publish(const JobInfo& job)
{
	if (!g_shared || g_me != 0)
		return false;
	const LONG index = g_shared->jobCount;
	if (index >= kMaxJobs)
		return false;
	SharedJob& slot = g_shared->jobs[index];
	memset(&slot, 0, sizeof(slot));
	strncpy_s(slot.filename, job.filename.c_str(), _TRUNCATE);
	slot.side = (int8_t)job.side;
	slot.p1Char = (int8_t)job.p1Char;
	slot.p2Char = (int8_t)job.p2Char;
	slot.winner = (int8_t)job.winner;
	slot.owner = -1;
	slot.key = job.key;
	slot.planIndex = job.planIndex;
	slot.state = Job_Ready;
	MemoryBarrier();
	InterlockedIncrement(&g_shared->jobCount);
	return true;
}

void Supervise()
{
	if (!g_shared || g_me != 0 || g_shared->stop)
		return;
	// Signed: a worker's heartbeat can be a millisecond newer than this reading, and an
	// unsigned difference would then be enormous (it killed healthy workers, 2026-11-13).
	const LONGLONG now = (LONGLONG)GetTickCount64();
	for (int k = 1; k <= kMaxWorkers; ++k)
	{
		WorkerProc& p = g_procs[k];
		if (!p.wanted || p.restarts >= kMaxRestarts)
			continue;
		Slot& slot = g_shared->slots[k];
		if (!p.launchedMs)
		{
			// One at a time: copies that create their graphics device in the same second
			// have frozen inside the display driver.
			if (g_holdLaunches)
				continue;
			if (!g_lastLaunchMs || GetTickCount64() >= g_lastLaunchMs + kLaunchGapMs)
				Launch(k);
			continue;
		}
		if (slot.frames == 0)
		{
			// A copy says it exists within a second or two of starting, long before its first
			// frame: one that has not by then is stuck before the mod even loaded.
			if (now - (LONGLONG)p.launchedMs > (LONGLONG)(slot.pid ? kBootTimeoutMs : kAttachTimeoutMs))
				Retire(k, slot.pid ? "never got going" : "never started");
			else if (slot.pid && now - (LONGLONG)p.launchedMs > 5000 && !PidAlive((DWORD)slot.pid))
				Retire(k, "died while starting");
			continue;
		}
		if (!PidAlive((DWORD)slot.pid))
			Retire(k, "is gone");
		else if (now - (LONGLONG)slot.heartbeatMs > (LONGLONG)(slot.recorded > 0 ? kSilenceTimeoutMs : kStartSilenceTimeoutMs))
			Retire(k, "stopped answering");
	}
	Tune();
}

void HoldLaunches(bool hold)
{
	if (g_holdLaunches != hold)
		LOG(1, "[BotFarm] new copies %s\n", hold ? "held until this copy's first replay has loaded" : "may start");
	g_holdLaunches = hold;
}

void Stop(StopReason reason)
{
	if (g_shared && g_me == 0 && !g_shared->stop)
	{
		InterlockedExchange(&g_shared->stop, (LONG)reason);
		LOG(1, "[BotFarm] stop (%d)\n", (int)reason);
	}
}

void Close()
{
	if (g_shared && g_me == 0)
		InterlockedCompareExchange(&g_shared->stop, (LONG)Stop_Cancelled, 0);
	if (g_shared)
		UnmapViewOfFile(g_shared);
	g_shared = nullptr;
	if (g_mapping)
		CloseHandle(g_mapping);
	g_mapping = nullptr;
	for (int k = 0; k <= kMaxWorkers; ++k)
		if (g_procs[k].launcher)
		{
			CloseHandle(g_procs[k].launcher);
			g_procs[k].launcher = nullptr;
		}
	g_me = -1;
}

int Unclaimed()
{
	int n = 0;
	if (g_shared)
		for (LONG i = 0, count = g_shared->jobCount; i < count; ++i)
			n += g_shared->jobs[i].state == Job_Ready;
	return n;
}

int Claimed()
{
	int n = 0;
	if (g_shared)
		for (LONG i = 0, count = g_shared->jobCount; i < count; ++i)
			n += g_shared->jobs[i].state == Job_Claimed;
	return n;
}

bool Active() { return g_shared != nullptr; }
bool IsMain() { return g_shared != nullptr && g_me == 0; }

void SetBattleKey(int key)
{
	if (g_shared && g_me >= 0)
		InterlockedExchange(&g_shared->battleKey[g_me], key >= 0 ? key + 1 : 0);
}

// The next replay for this copy. One that fits the battle it has up comes first (BotBuilder
// then plays it without loading anything); failing that, one whose battle no other copy has
// up, so that every copy works through a matchup of its own instead of all of them sharing
// one and reloading in turn; failing that, the first there is.
bool Claim(JobInfo& job, int& index)
{
	if (!g_shared || g_shared->stop || (g_me > 0 && g_shared->parked[g_me]))
		return false;
	const LONG count = g_shared->jobCount;
	const LONG mine = g_shared->battleKey[g_me];
	LONG others[kMaxWorkers + 1];
	int otherCount = 0;
	for (int k = 0; k <= kMaxWorkers; ++k)
		if (k != g_me && g_shared->battleKey[k] && g_shared->slots[k].pid && !g_shared->parked[k])
			others[otherCount++] = g_shared->battleKey[k];
	for (int pass = mine ? 0 : 1; pass < 3; ++pass)
		for (LONG i = 0; i < count; ++i)
		{
			SharedJob& slot = g_shared->jobs[i];
			if (slot.state != Job_Ready)
				continue;
			if (pass == 0 && slot.key + 1 != mine)
				continue;
			if (pass == 1)
			{
				bool taken = false;
				for (int k = 0; k < otherCount && !taken; ++k)
					taken = slot.key + 1 == others[k];
				if (taken)
					continue;
			}
			if (InterlockedCompareExchange(&slot.state, Job_Claimed, Job_Ready) != Job_Ready)
				continue;
			slot.owner = g_me;
			++slot.attempts;
			job.filename = slot.filename;
			job.side = slot.side;
			job.p1Char = slot.p1Char;
			job.p2Char = slot.p2Char;
			job.winner = slot.winner;
			job.key = slot.key;
			job.planIndex = slot.planIndex;
			index = (int)i;
			// Its battle is this copy's from now on, not only once it is loaded: the copies
			// all start at the same moment and would otherwise all take the first group.
			if (slot.key >= 0)
				InterlockedExchange(&g_shared->battleKey[g_me], slot.key + 1);
			return true;
		}
	return false;
}

void Report(int index)
{
	if (g_shared && index >= 0 && index < g_shared->jobCount)
		InterlockedExchange(&g_shared->jobs[index].state, Job_Done);
}

void Heartbeat(const Counters& mine)
{
	if (!g_shared || g_me < 0)
		return;
	Slot& slot = g_shared->slots[g_me];
	InterlockedIncrement(&slot.seq);   // odd: writing
	slot.recorded = mine.recorded;
	slot.skipped = mine.skipped;
	slot.desynced = mine.desynced;
	slot.partial = mine.partial;
	slot.fightFrames = mine.frames;
	slot.replayProgress = mine.replayProgress;
	slot.playing = mine.playing ? 1 : 0;
	slot.heartbeatMs = GetTickCount64();
	InterlockedIncrement(&slot.seq);   // even: done
	InterlockedIncrement(&slot.frames);
}

bool ReserveRecord()
{
	if (!g_shared)
		return true;   // not a farm: the caller counts for itself
	if (g_shared->stop)
		return false;
	if (InterlockedIncrement(&g_shared->recordsTaken) <= (LONG)g_shared->replayTarget)
		return true;
	InterlockedDecrement(&g_shared->recordsTaken);
	return false;
}

void ReleaseRecord()
{
	if (g_shared)
		InterlockedDecrement(&g_shared->recordsTaken);
}

int RecordsLeft()
{
	return g_shared ? (std::max)(0, (int)g_shared->replayTarget - (int)g_shared->recordsTaken) : 0;
}

StopReason Stopped()
{
	return g_shared ? (StopReason)g_shared->stop : Stop_None;
}

Totals GetTotals()
{
	Totals t;
	if (!g_shared)
		return t;
	t.recorded = g_shared->carriedRecorded;
	t.skipped = g_shared->carriedSkipped;
	t.desynced = g_shared->carriedDesynced;
	t.partial = g_shared->carriedPartial;
	t.frames = g_shared->carriedFrames;
	for (int k = 0; k <= kMaxWorkers; ++k)
	{
		const Slot& live = g_shared->slots[k];
		if (!live.pid)
			continue;
		// A whole update of this copy's counters (see Slot::seq).
		Slot slot;
		for (int tries = 0; tries < 100; ++tries)
		{
			const LONG before = live.seq;
			MemoryBarrier();
			memcpy((void*)&slot, (const void*)&live, sizeof(slot));
			MemoryBarrier();
			if (!(before & 1) && before == live.seq)
				break;
			YieldProcessor();
		}
		t.recorded += slot.recorded;
		t.skipped += slot.skipped;
		t.desynced += slot.desynced;
		t.partial += slot.partial;
		t.frames += slot.fightFrames;
		if (slot.playing)
			t.inFlight += slot.replayProgress;
		if (k == 0 || (slot.frames > 0 && !g_shared->parked[k]))
			++t.copies;
	}
	return t;
}

uint64_t SteamId() { return g_shared ? g_shared->steamId : 0; }
int Character() { return g_shared ? g_shared->character : -1; }
int ReplayTarget() { return g_shared ? g_shared->replayTarget : 0; }
std::string PlayerName() { return g_shared ? std::string(g_shared->playerName, strnlen(g_shared->playerName, sizeof(g_shared->playerName))) : std::string(); }
std::wstring TestPlan() { return g_shared ? std::wstring(g_shared->testPlan, wcsnlen(g_shared->testPlan, sizeof(g_shared->testPlan) / sizeof(wchar_t))) : std::wstring(); }
}
