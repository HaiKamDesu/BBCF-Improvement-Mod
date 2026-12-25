#include "ResultUpload.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Game/NetworkStallDiagnostics.h"
#include "Game/gamestates.h"
#include "Hooks/HookManager.h"
#include "Network/ProfileSync.h"
#include "Network/TestLink.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Design, anti-exploit analysis and the decompile evidence: docs/Decompilation/ResultUpload.md.
// Every decision is logged as a [ResultUpload] line in BBCF_IM\DCodeIncidents.log (and DEBUG.txt).

namespace
{
	constexpr size_t kSize = SIZE_ProfileBlob;
	constexpr int32_t kPollPending = -100;
	constexpr int32_t kPollOk = 0;
	constexpr int32_t kPollFailed = 100;
	constexpr int32_t kPostMatchBudget = 3000; // MatchCtx_PostMatchTick state 7 sets ctx+0x10 to this

	// ---- Game functions ----
	typedef void* (__cdecl* NetManagerFn)();
	typedef uint8_t* (__thiscall* GetOwnBlobFn)(void* netManager);
	typedef void (__fastcall* BlobFn)(uint8_t* blob);           // thiscall(blob), no stack args
	typedef void* (__thiscall* BlockInitFn)(uint8_t* block);
	typedef void (__thiscall* CopyOwnIdFn)(void* netManager, uint8_t* block);
	typedef uint8_t* (__cdecl* CharSelectFn)();
	typedef void* (__cdecl* SingletonFn)();
	typedef int32_t (__thiscall* SubmitUploadFn)(void* transfer, int32_t user, uint8_t* block, uint8_t* buffer, uint32_t size, int32_t kind);

	uintptr_t Base()
	{
		return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	}

	template <typename T>
	T Game(uintptr_t rva)
	{
		return reinterpret_cast<T>(Base() + rva);
	}

	int32_t TusLatch()
	{
		return *reinterpret_cast<const int32_t*>(Base() + ADDR_TusLatch);
	}

	uint8_t* OwnBlob()
	{
		return Game<GetOwnBlobFn>(ADDR_GetOwnProfileBlob)(Game<NetManagerFn>(ADDR_NetManager)());
	}

	// The AASTEAM_CUMSTask worker, or null before its first use.
	uint8_t* Worker()
	{
		uint8_t* const* const singleton = reinterpret_cast<uint8_t* const*>(Base() + ADDR_UserManagedStorage);
		if (IsBadReadPtr(singleton, sizeof(void*)) || *singleton == nullptr || IsBadReadPtr(*singleton + 4, sizeof(void*)))
		{
			return nullptr;
		}
		uint8_t* const worker = *reinterpret_cast<uint8_t* const*>(*singleton + 4);
		return (worker != nullptr && !IsBadReadPtr(worker, 0xD0)) ? worker : nullptr;
	}

	bool WorkerIdle()
	{
		const uint8_t* const worker = Worker();
		return worker == nullptr || worker[0x1D] == 0;
	}

	void Log(const char* fmt, ...)
	{
		char buffer[768];
		va_list args;
		va_start(args, fmt);
		vsnprintf(buffer, sizeof(buffer), fmt, args);
		va_end(args);
		NetworkStallDiagnostics::IncidentLog("[ResultUpload] %s\n", buffer);
	}

	void Notify(const std::string& text)
	{
		if (g_notificationBar != nullptr)
		{
			g_notificationBar->AddNotification("%s", text.c_str());
		}
	}

	// ---- Who asked ----
	enum Reason
	{
		Reason_PostMatch,  // MatchCtx_PostMatchTick state 7: a result was just recorded
		Reason_Ranked37,   // NetTask_Ranked 0x37: the disconnect charge before the first ranked match
		Reason_Sync,       // the network-entry sync (ProfileSync's State_Upload)
		Reason_Task,       // the network menu / cabinet tasks (0x4B01B0, 0x4AAAD0)
		Reason_Mod,        // ResultUpload::RequestSnapshot (recovery, owed disconnect)
		Reason_Other,
	};

	const char* ReasonName(int reason)
	{
		switch (reason)
		{
		case Reason_PostMatch: return "post-match result";
		case Reason_Ranked37:  return "ranked pre-match charge (0x37)";
		case Reason_Sync:      return "network-entry sync";
		case Reason_Task:      return "network menu task";
		case Reason_Mod:       return "mod";
		default:               return "other caller";
		}
	}

	int Classify(uintptr_t caller)
	{
		const uintptr_t rva = caller - Base();
		if (rva == RET_UploadOwnProfile_PostMatch) return Reason_PostMatch;
		if (rva == RET_UploadOwnProfile_Ranked37) return Reason_Ranked37;
		if (rva == RET_UploadOwnProfile_4AAAD0 || rva == RET_UploadOwnProfile_4B01B0) return Reason_Task;
		// The mod's own callers (the network-entry sync rewrite) call from inside this DLL.
		HMODULE from = nullptr;
		HMODULE self = nullptr;
		const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
		GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(caller), &from);
		GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&Classify), &self);
		return (from != nullptr && from == self) ? Reason_Sync : Reason_Other;
	}

	// ---- Game-thread state ----
	bool g_installed = false;
	bool g_postMatchHooked = false;

	std::vector<uint8_t> g_next;          // newest sealed snapshot
	uint64_t g_nextGen = 0;
	int g_nextReason = Reason_Other;
	bool g_nextPersist = false;           // must be on disk before the window may open without it

	alignas(16) uint8_t g_sending[kSize]; // what the worker reads; never written while in flight
	uint64_t g_sendingGen = 0;
	uint64_t g_attemptedGen = 0;          // newest gen whose job has finished (either way)
	uint64_t g_confirmedGen = 0;          // newest gen the server confirmed
	uint64_t g_failedGen = 0;             // newest gen whose last job failed

	enum JobState { Job_Idle, Job_InFlight, Job_Fake };
	JobState g_job = Job_Idle;
	ULONGLONG g_jobStartMs = 0;
	uint64_t g_jobWritesBefore = 0;
	bool g_jobBackground = false;

	// Retries
	constexpr ULONGLONG kBackoffMs[] = { 20000, 40000, 80000, 160000, 300000 };
	constexpr int kMaxBackgroundPerHour = 12;
	int g_failedJobs = 0;          // consecutive failed jobs
	int g_backoffStep = 0;
	ULONGLONG g_retryAtMs = 0;
	std::deque<ULONGLONG> g_backgroundJobs;
	bool g_waitForSignIn = false;
	ULONGLONG g_rejectedAtMs = 0;
	unsigned g_transfersAtFailure = 0;
	bool g_capLogged = false;
	bool g_gateLoggedOffline = false;
	ULONGLONG g_testHoldUntilMs = 0;
	int g_testFailsDone = 0;

	// Persistence lineage: a result (or the ranked charge) not confirmed yet.
	bool g_lineage = false;
	bool g_lineageRanked = false;
	uint64_t g_baselineRanked = UINT64_MAX; // ranked matches the server is known to hold

	// Notices
	bool g_releasedNotified = false;   // once per outage
	bool g_stillFailingNotified = false;
	int g_recoveredResults = 0;
	uint64_t g_recoveredGen = 0;

	// Post-match gate log de-duplication
	uint64_t g_gateLoggedGen = 0;

	// Quit
	ULONGLONG g_quitHoldSinceMs = 0;
	bool g_quitAllowed = false;
	std::atomic<bool> g_quitAnyway{ false };
	bool g_quitRetryDone = false;
	constexpr ULONGLONG kQuitHoldMs = 10000;
	// The hold is released by Tick, which runs from EndScene. With no frames (minimized, device
	// lost, a render hang) Tick never runs and the swallowed close would never come back; a
	// window timer, dispatched by the message loop, releases it a little after Tick would have.
	constexpr ULONGLONG kQuitBackstopMs = kQuitHoldMs + 1500;
	constexpr UINT_PTR kQuitTimerId = 0xB1C0901;
	// "result.quittest" (developer builds, TestLink): closes the game with the close held as if
	// a result were unconfirmed and Tick ignoring the hold, as when no frames run, so only the
	// backstop can let it close.
	bool g_quitTestNoFrames = false;

	// ---- Writer thread: pending file, backup, deletes (HDD-safe, off the game thread) ----
	enum OpKind { Op_WritePending, Op_DeletePending, Op_ConfirmBackup, Op_Forget };
	struct Op
	{
		OpKind kind;
		std::vector<uint8_t> data;
		uint64_t gen = 0;
		bool ranked = false;
	};
	std::mutex g_ioMutex;
	std::condition_variable g_ioCv;
	std::deque<Op> g_ioQueue;
	bool g_ioStarted = false;
	std::atomic<uint64_t> g_persistedGen{ 0 };
	std::atomic<uint64_t> g_persistFailedGen{ 0 };
	uint64_t g_writtenGen = 0; // writer thread only: newest gen in the pending file this process

	void WriterLoop()
	{
		for (;;)
		{
			Op op;
			{
				std::unique_lock<std::mutex> lock(g_ioMutex);
				g_ioCv.wait(lock, [] { return !g_ioQueue.empty(); });
				op = std::move(g_ioQueue.front());
				g_ioQueue.pop_front();
				// Only the newest of several queued pending writes matters.
				if (op.kind == Op_WritePending)
				{
					while (!g_ioQueue.empty() && g_ioQueue.front().kind == Op_WritePending)
					{
						op = std::move(g_ioQueue.front());
						g_ioQueue.pop_front();
					}
				}
			}
			switch (op.kind)
			{
			case Op_WritePending:
				if (ProfileSync::WritePendingResult(op.data.data(), op.gen, op.ranked))
				{
					g_writtenGen = op.gen;
					g_persistedGen = op.gen;
					Log("pending written: gen %llu%s", static_cast<unsigned long long>(op.gen), op.ranked ? ", holds a ranked result" : "");
				}
				else
				{
					g_persistFailedGen = op.gen;
					Log("!!! pending NOT written for gen %llu: the window waits for the server like vanilla", static_cast<unsigned long long>(op.gen));
				}
				break;
			case Op_ConfirmBackup:
				ProfileSync::OnProfileUploadConfirmedSnapshot(op.data.data());
				break;
			case Op_Forget:
				// A new network entry decides about the file on disk; it is no longer this
				// process's to delete on a confirm.
				g_writtenGen = 0;
				break;
			case Op_DeletePending:
				// Only a pending file this process wrote, and only if nothing newer went into it.
				if (g_writtenGen != 0 && g_writtenGen <= op.gen)
				{
					char why[80];
					snprintf(why, sizeof(why), "gen %llu confirmed", static_cast<unsigned long long>(op.gen));
					ProfileSync::DeletePendingResult(why);
					g_writtenGen = 0;
				}
				break;
			}
		}
	}

	void Queue(Op op)
	{
		{
			const std::lock_guard<std::mutex> lock(g_ioMutex);
			if (!g_ioStarted)
			{
				g_ioStarted = true;
				std::thread(WriterLoop).detach();
			}
			g_ioQueue.push_back(std::move(op));
		}
		g_ioCv.notify_one();
	}

	// ---- Submitting ----

	bool InOnlineMode()
	{
		return g_gameVals.pGameMode != nullptr && !IsBadReadPtr(g_gameVals.pGameMode, sizeof(int)) &&
			*g_gameVals.pGameMode == GameMode_Online;
	}

	// Background retries: only with a real profile, saving on, in network mode (or the profile
	// server answered something in the last minute, e.g. a D-Code in the lobby).
	unsigned g_lastTransfers = 0;
	ULONGLONG g_lastTransferMs = 0;

	bool BackgroundAllowed(const char** why)
	{
		if (TusLatch() != 0) { *why = "saving is off (TUS latch)"; return false; }
		if (!ProfileSync::OwnProfileIsReal()) { *why = "the profile is not loaded"; return false; }
		const ULONGLONG now = GetTickCount64();
		if (!InOnlineMode() && !(g_lastTransferMs != 0 && now - g_lastTransferMs < 60000))
		{
			*why = "not in network mode";
			return false;
		}
		return true;
	}

	void Submit(bool background, const char* why)
	{
		memcpy(g_sending, g_next.data(), kSize);
		g_sendingGen = g_nextGen;
		g_jobStartMs = GetTickCount64();
		g_jobBackground = background;
		g_jobWritesBefore = NetworkStallDiagnostics::ConfirmedWrites();
		if (background)
		{
			g_backgroundJobs.push_back(g_jobStartMs);
		}

		if (g_testFailsDone < Settings::settingsIni.resultUploadTestFailJobs)
		{
			++g_testFailsDone;
			g_job = Job_Fake;
			Log("TEST: job for gen %llu (%s) fails without being sent (%d/%d)", static_cast<unsigned long long>(g_sendingGen),
				why, g_testFailsDone, Settings::settingsIni.resultUploadTestFailJobs);
			return;
		}

		// UploadOwnProfile's own steps after the seal, with the private buffer.
		alignas(16) uint8_t block[0x100] = {};
		Game<BlockInitFn>(ADDR_UploadRequestInit)(block);
		Game<CopyOwnIdFn>(ADDR_NetDataCopyOwnId)(Game<NetManagerFn>(ADDR_NetManager)(), block);
		const int32_t user = *reinterpret_cast<const int32_t*>(Game<CharSelectFn>(ADDR_GetCharSelectStruct)() + 0x25F0);
		void* const transfer = Game<SingletonFn>(ADDR_OnlineStorageTransferSingleton)();
		const int32_t submitted = Game<SubmitUploadFn>(ADDR_TransferSubmitUpload)(transfer, user, block, g_sending, static_cast<uint32_t>(kSize), 0);

		const uint8_t* const worker = Worker();
		if (worker == nullptr || *reinterpret_cast<const uint32_t*>(worker + 0x90) != reinterpret_cast<uintptr_t>(g_sending))
		{
			// The worker was busy after all (the submit answers -100 and drops it): stays queued.
			g_job = Job_Idle;
			if (background && !g_backgroundJobs.empty())
			{
				g_backgroundJobs.pop_back();
			}
			Log("submit of gen %llu not taken by the worker (returned %d); stays queued", static_cast<unsigned long long>(g_sendingGen), submitted);
			return;
		}
		g_job = Job_InFlight;
		Log("submit gen %llu (%s, %s)", static_cast<unsigned long long>(g_sendingGen), ReasonName(g_nextReason), why);
	}

	void OnJobFinished(bool ok, const char* how)
	{
		const ULONGLONG now = GetTickCount64();
		const ULONGLONG took = now - g_jobStartMs;
		g_job = Job_Idle;
		g_attemptedGen = (std::max)(g_attemptedGen, g_sendingGen);
		if (ok)
		{
			g_confirmedGen = (std::max)(g_confirmedGen, g_sendingGen);
			Log("result: gen %llu confirmed after %llu ms (%s)%s", static_cast<unsigned long long>(g_sendingGen), took, how,
				g_nextGen > g_sendingGen ? "; a newer snapshot is queued" : "");
			g_baselineRanked = ProfileSync::RankedMatchCount(g_sending);
			Op backup;
			backup.kind = Op_ConfirmBackup;
			backup.data.assign(g_sending, g_sending + kSize);
			Queue(std::move(backup));
			if (g_confirmedGen >= g_nextGen)
			{
				g_lineage = false;
				g_lineageRanked = false;
				Op del;
				del.kind = Op_DeletePending;
				del.gen = g_confirmedGen;
				Queue(std::move(del));
			}
			if (g_failedJobs > 0)
			{
				Log("saved after %d failed job(s)", g_failedJobs);
				Notify(L("Your match results reached the profile server."));
			}
			if (g_recoveredResults > 0 && g_sendingGen >= g_recoveredGen)
			{
				char text[256];
				snprintf(text, sizeof(text), L("Sent %d result(s) from your last session to the profile server.").c_str(), g_recoveredResults);
				Notify(text);
				g_recoveredResults = 0;
			}
			g_failedJobs = 0;
			g_backoffStep = 0;
			g_retryAtMs = 0;
			g_waitForSignIn = false;
			g_releasedNotified = false;
			g_stillFailingNotified = false;
			return;
		}

		g_failedGen = (std::max)(g_failedGen, g_sendingGen);
		++g_failedJobs;
		const ULONGLONG delay = kBackoffMs[(std::min)(g_backoffStep, static_cast<int>(_countof(kBackoffMs)) - 1)];
		++g_backoffStep;
		g_retryAtMs = now + delay;
		g_transfersAtFailure = NetworkStallDiagnostics::SuccessfulTransfers();
		const ULONGLONG rejected = NetworkStallDiagnostics::LastSessionRejectionMs();
		g_waitForSignIn = rejected != 0 && rejected >= g_jobStartMs;
		g_rejectedAtMs = rejected;
		Log("result: gen %llu FAILED after %llu ms (%s)%s; failed jobs in a row %d, next try in %llu s%s",
			static_cast<unsigned long long>(g_sendingGen), took, how,
			g_waitForSignIn ? ", the server refused the session (status 3)" : "",
			g_failedJobs, delay / 1000, g_waitForSignIn ? " or 2 s after the re-login lands" : "");
		if (g_waitForSignIn)
		{
			NetworkStallDiagnostics::RequestRelogin("a result upload was refused (status 3)");
		}
		if (g_failedJobs >= 2 && !g_stillFailingNotified)
		{
			g_stillFailingNotified = true;
			Notify(L("The profile server still isn't taking your match results. They're kept on this PC and sent automatically, also the next time you start the game."));
		}
	}

	void WatchJob()
	{
		const ULONGLONG now = GetTickCount64();
		if (g_job == Job_Fake)
		{
			const ULONGLONG wait = (std::max)(1500ull, static_cast<ULONGLONG>((std::max)(0, Settings::settingsIni.resultUploadTestDelayMs)));
			if (now - g_jobStartMs >= wait)
			{
				OnJobFinished(false, "test failure");
			}
			return;
		}
		if (g_job != Job_InFlight)
		{
			return;
		}
		const uint8_t* const worker = Worker();
		const bool ours = worker != nullptr &&
			*reinterpret_cast<const uint32_t*>(worker + 0x90) == reinterpret_cast<uintptr_t>(g_sending) &&
			*reinterpret_cast<const uint32_t*>(worker + 0x94) == 0;
		if (ours)
		{
			if (worker[0x1D] != 0 || worker[0x1C] == 0)
			{
				return; // still running (busy, or done not published yet)
			}
			OnJobFinished((worker[0xC0] & 1) == 0, (worker[0xC0] & 1) == 0 ? "worker done" : "worker error latch");
			return;
		}
		// Another request replaced ours on the worker before this tick saw it finish (a D-Code
		// download submitted the same frame). A confirmed tus/write since the submit says how it went.
		const bool wrote = NetworkStallDiagnostics::ConfirmedWrites() > g_jobWritesBefore;
		OnJobFinished(wrote, wrote ? "lost track; a tus/write was confirmed since" : "lost track; no tus/write confirmed since");
	}

	bool g_dcodeWaitLogged = false;

	void TrySubmit()
	{
		if (g_job != Job_Idle || g_next.empty() || g_nextGen <= g_confirmedGen)
		{
			return;
		}
		const ULONGLONG now = GetTickCount64();
		const bool fresh = g_attemptedGen < g_nextGen;
		// A D-Code fetch held for a re-login keeps its slot pending only while the worker still
		// carries its request; a submit here would take the worker and the game would wipe the
		// card (the poll answers "done" for any other handle). Wait for its re-fetch (<= ~10 s).
		const bool quittingNow = g_quitHoldSinceMs != 0 && !g_quitRetryDone;
		if (!quittingNow && NetworkStallDiagnostics::DCodeFetchNeedsWorker())
		{
			if (!g_dcodeWaitLogged)
			{
				g_dcodeWaitLogged = true;
				Log("gen %llu waits: a D-Code fetch held for the re-login needs the worker first", static_cast<unsigned long long>(g_nextGen));
			}
			return;
		}
		g_dcodeWaitLogged = false;
		if (fresh)
		{
			// A new snapshot goes out at once, as vanilla sends it (the test delay aside).
			if (now < g_testHoldUntilMs || TusLatch() != 0 || !WorkerIdle())
			{
				return;
			}
			Submit(false, "new snapshot");
			return;
		}

		// A retry of the newest snapshot after a failed job.
		const bool quitting = g_quitHoldSinceMs != 0 && !g_quitRetryDone;
		const char* blocked = nullptr;
		if (!quitting && !BackgroundAllowed(&blocked))
		{
			if (!g_gateLoggedOffline)
			{
				g_gateLoggedOffline = true;
				Log("retry of gen %llu held: %s", static_cast<unsigned long long>(g_nextGen), blocked);
			}
			return;
		}
		if (quitting && TusLatch() != 0)
		{
			return;
		}
		g_gateLoggedOffline = false;
		bool due = now >= g_retryAtMs;
		if (g_waitForSignIn)
		{
			const ULONGLONG landed = NetworkStallDiagnostics::LastSignInOkMs();
			if (landed > g_rejectedAtMs)
			{
				due = due || now >= landed + 2000;
			}
		}
		if (!due && !quitting)
		{
			return;
		}
		while (!g_backgroundJobs.empty() && now - g_backgroundJobs.front() > 3600000ull)
		{
			g_backgroundJobs.pop_front();
		}
		if (!quitting && static_cast<int>(g_backgroundJobs.size()) >= kMaxBackgroundPerHour)
		{
			if (!g_capLogged)
			{
				g_capLogged = true;
				Log("12 background jobs in the last hour: no more until a match ends, network entry or quit");
			}
			return;
		}
		g_capLogged = false;
		if (!WorkerIdle())
		{
			return;
		}
		if (quitting)
		{
			g_quitRetryDone = true;
		}
		Submit(true, quitting ? "retry before quitting" : (g_waitForSignIn ? "retry after the re-login" : "retry after back-off"));
	}

	// What OwnProfileUploadPoll answers: -100 while the newest snapshot is on its way, 0 once
	// the server confirmed it, 100 when its latest job failed.
	int32_t Answer()
	{
		if (g_nextGen == 0 || g_confirmedGen >= g_nextGen)
		{
			return kPollOk;
		}
		if (g_job != Job_Idle)
		{
			return kPollPending;
		}
		if (TusLatch() != 0)
		{
			return kPollOk; // vanilla: the latch answers 0 without looking
		}
		if (g_attemptedGen < g_nextGen)
		{
			return kPollPending; // queued: the worker is busy or the test delay holds it
		}
		return kPollFailed;
	}

	// ---- Hooks ----

	// OwnProfileUploadPoll 0x004B8D30, thiscall(transfer, blob), ret 4: replaced outright.
	int32_t __cdecl PollAnswer(void* /*transfer*/, uint8_t* /*blob*/)
	{
		WatchJob();
		TrySubmit();
		return Answer();
	}

	void __declspec(naked) PollHook()
	{
		__asm
		{
			push dword ptr [esp + 4] // blob
			push ecx                 // transfer
			call PollAnswer
			add esp, 8
			ret 4
		}
	}

	// The call at 0x004A868A (MatchCtx_PostMatchTick state 7), same contract; esi = ctx.
	int32_t __cdecl PostMatchPoll(void* transfer, uint8_t* blob, const int32_t* ctx)
	{
		const int32_t real = PollAnswer(transfer, blob);
		if (Settings::settingsIni.asyncResultUpload == 0 || real != kPollPending)
		{
			if (real != kPollPending && g_gateLoggedGen != g_nextGen)
			{
				g_gateLoggedGen = g_nextGen;
				Log("post-match gate: gen %llu answered %s after %d frames", static_cast<unsigned long long>(g_nextGen),
					real == kPollOk ? "ok" : "failed", kPostMatchBudget - ctx[4]);
			}
			return real;
		}
		const int elapsed = kPostMatchBudget - ctx[4];
		if (elapsed < (std::max)(0, Settings::settingsIni.resultUploadGraceFrames))
		{
			return kPollPending;
		}
		if (g_nextPersist && g_persistedGen.load() < g_nextGen)
		{
			// Not on disk (yet, or the write failed): the window waits for the server as in vanilla.
			if (g_persistFailedGen.load() >= g_nextGen && g_gateLoggedGen != g_nextGen)
			{
				g_gateLoggedGen = g_nextGen;
				Log("post-match gate: gen %llu is not on disk; waiting for the server like vanilla", static_cast<unsigned long long>(g_nextGen));
			}
			return kPollPending;
		}
		if (g_gateLoggedGen != g_nextGen)
		{
			g_gateLoggedGen = g_nextGen;
			Log("post-match gate released after %d frames while gen %llu is %s; it continues in the background",
				elapsed, static_cast<unsigned long long>(g_nextGen), g_job != Job_Idle ? "in flight" : "queued");
			if (!g_releasedNotified)
			{
				g_releasedNotified = true;
				Notify(L("The profile server is slow, so the rematch screen didn't wait for it. Your result is kept on this PC and is still being sent."));
			}
		}
		return kPollOk;
	}

	void __declspec(naked) PostMatchPollHook()
	{
		__asm
		{
			push esi                 // ctx (MatchCtx_PostMatchTick's this)
			push dword ptr [esp + 8] // blob
			push ecx                 // transfer
			call PostMatchPoll
			add esp, 0Ch
			ret 4
		}
	}

	bool BytesMatch(uintptr_t rva, const uint8_t* expected, size_t size)
	{
		const uint8_t* const at = reinterpret_cast<const uint8_t*>(Base() + rva);
		return !IsBadReadPtr(at, size) && memcmp(at, expected, size) == 0;
	}

	int32_t TakeSnapshot(int reason, const char* why)
	{
		if (TusLatch() != 0)
		{
			return 0; // what the game's function does: nothing queued
		}
		uint8_t* const blob = OwnBlob();
		if (blob == nullptr)
		{
			return 0;
		}
		// UploadOwnProfile 0x004A96D0 up to the submit: clear +0x18, stamp the save time, seal.
		*reinterpret_cast<int32_t*>(blob + 0x18) = 0;
		Game<BlobFn>(ADDR_ProfileSealWithSaveTime)(blob);
		Game<BlobFn>(ADDR_ProfileBlobSealBlob)(blob);

		g_next.assign(blob, blob + kSize);
		++g_nextGen;
		g_nextReason = reason;

		const bool real = ProfileSync::OwnProfileIsReal();
		const bool persist = real && (reason == Reason_PostMatch || reason == Reason_Ranked37 || reason == Reason_Mod || g_lineage);
		const uint64_t ranked = ProfileSync::RankedMatchCount(blob);
		if (persist)
		{
			g_lineage = true;
			if (reason == Reason_Ranked37 || (g_baselineRanked != UINT64_MAX && ranked > g_baselineRanked))
			{
				g_lineageRanked = true;
			}
			Op op;
			op.kind = Op_WritePending;
			op.data = g_next;
			op.gen = g_nextGen;
			op.ranked = g_lineageRanked;
			Queue(std::move(op));
		}
		g_nextPersist = persist;
		if (Settings::settingsIni.resultUploadTestDelayMs > 0)
		{
			g_testHoldUntilMs = GetTickCount64() + static_cast<ULONGLONG>(Settings::settingsIni.resultUploadTestDelayMs);
		}
		Log("snapshot gen %llu (%s%s%s): ranked matches %llu, persist %d%s", static_cast<unsigned long long>(g_nextGen),
			ReasonName(reason), why != nullptr ? ", " : "", why != nullptr ? why : "", static_cast<unsigned long long>(ranked),
			persist ? 1 : 0, real ? "" : " (profile not loaded from the server: not kept on disk)");
		WatchJob();
		TrySubmit();
		return 0;
	}

	// Ends the quit hold and sends the close again. `landed`: nothing is left unconfirmed.
	// `post`: the WM_CLOSE was swallowed earlier and has to be re-sent (false when the close
	// being handled now goes through).
	void ReleaseQuitHold(const char* why, bool landed, bool post)
	{
		if (g_quitAllowed)
		{
			return;
		}
		g_quitAllowed = true;
		if (g_gameProc.hWndGameWindow != nullptr)
		{
			KillTimer(g_gameProc.hWndGameWindow, kQuitTimerId);
		}
		Log("quit: %s after %llu ms; closing (%s)", why, GetTickCount64() - g_quitHoldSinceMs,
			landed ? "nothing left" : (g_persistedGen.load() >= g_nextGen || !g_nextPersist ? "the pending file goes up next time" : "!!! the last snapshot is not on disk"));
		if (post)
		{
			PostMessageW(g_gameProc.hWndGameWindow, WM_CLOSE, 0, 0);
		}
	}

	void CALLBACK QuitBackstopTimer(HWND hwnd, UINT, UINT_PTR id, DWORD)
	{
		KillTimer(hwnd, id);
		if (g_quitHoldSinceMs != 0 && !g_quitAllowed)
		{
			ReleaseQuitHold("no frame ended the hold (minimized or not drawing)", false, true);
		}
	}
}

void ResultUpload::InstallHooks()
{
	if (g_installed)
	{
		return;
	}
	// FUN_004B8D30: push ebp / mov ebp,esp / cmp dword ptr [00CF77A8h],0
	// push ebp / mov ebp,esp / cmp dword ptr [DAT_00CF77A8],0. The cmp holds an absolute address,
	// which Windows relocates when the game does not load at 0x400000 (it loads at 0x5F0000 on
	// Kam's PC: the bytes read A8 77 EE 00). Compare against the relocated address, not the file's.
	const uint32_t latchVa = static_cast<uint32_t>(0x00CF77A8 - 0x00400000 + Base());
	const uint8_t kPollHead[] = { 0x55, 0x8B, 0xEC, 0x83, 0x3D,
		static_cast<uint8_t>(latchVa), static_cast<uint8_t>(latchVa >> 8), static_cast<uint8_t>(latchVa >> 16),
		static_cast<uint8_t>(latchVa >> 24), 0x00 };
	// 0x004A867F..0x004A8694: dec [esi+10h] / push eax / call 004B8F70 / mov ecx,eax /
	// call 004B8D30 / cmp eax,-100
	static const uint8_t kPostMatchSite[] = { 0xFF, 0x4E, 0x10, 0x50, 0xE8, 0xE8, 0x08, 0x01, 0x00, 0x8B, 0xC8,
		0xE8, 0xA1, 0x06, 0x01, 0x00, 0x83, 0xF8, 0x9C };
	if (!BytesMatch(ADDR_OwnProfileUploadPoll, kPollHead, sizeof(kPollHead)))
	{
		LOG(1, "[ResultUpload] upload poll differs from the RE'd build; result uploads left vanilla\n");
		return;
	}
	g_next.reserve(kSize);
	// Fully replaced: the JMP never comes back, so the 5 bytes may cut the cmp in two.
	if (HookManager::SetHook("ResultUploadPoll", static_cast<DWORD>(Base() + ADDR_OwnProfileUploadPoll), 5,
		reinterpret_cast<void*>(PollHook)) == 0)
	{
		LOG(1, "[ResultUpload] upload poll hook not installed; result uploads left vanilla\n");
		return;
	}
	g_installed = true;

	if (BytesMatch(ADDR_PostMatchUploadPollCall - 0xB, kPostMatchSite, sizeof(kPostMatchSite)))
	{
		const uintptr_t call = Base() + ADDR_PostMatchUploadPollCall;
		int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&PostMatchPollHook) - (call + 5));
		WriteToProtectedMemory(call + 1, reinterpret_cast<char*>(&rel), sizeof(rel));
		g_postMatchHooked = true;
	}
	else
	{
		LOG(1, "[ResultUpload] post-match call site differs; the result window waits like vanilla\n");
	}
	Log("installed (poll replaced, post-match gate %s, AsyncResultUpload=%d, grace %d frames)",
		g_postMatchHooked ? "hooked" : "NOT hooked", Settings::settingsIni.asyncResultUpload, Settings::settingsIni.resultUploadGraceFrames);
}

bool ResultUpload::Installed()
{
	return g_installed;
}

void ResultUpload::Tick()
{
	if (!g_installed)
	{
		return;
	}
	const ULONGLONG now = GetTickCount64();
	const unsigned transfers = NetworkStallDiagnostics::SuccessfulTransfers();
	if (transfers != g_lastTransfers)
	{
		g_lastTransfers = transfers;
		g_lastTransferMs = now;
	}
	// The server answered something since the last failure: it is back, try again soon.
	if (g_failedJobs > 0 && g_job == Job_Idle && transfers > g_transfersAtFailure && g_retryAtMs > now + 2000)
	{
		g_retryAtMs = now + 2000;
		g_backoffStep = 0;
		g_transfersAtFailure = transfers;
		Log("the profile server answered another request; retry of gen %llu in 2 s", static_cast<unsigned long long>(g_nextGen));
	}

	WatchJob();
	TrySubmit();

#ifdef BBCF_DEV_TOOLS
	static bool testRegistered = false;
	if (!testRegistered && TestLink::Active())
	{
		testRegistered = true;
		TestLink::RegisterCommand("result.quittest", [](const std::string&) {
			g_quitTestNoFrames = true;
			Log("quit test: closing with the hold forced and Tick not releasing it");
			PostMessageW(g_gameProc.hWndGameWindow, WM_CLOSE, 0, 0);
		});
	}
#endif

	if (g_quitHoldSinceMs != 0 && !g_quitAllowed && !g_quitTestNoFrames)
	{
		const bool landed = !HasUnconfirmed();
		const bool timedOut = now - g_quitHoldSinceMs >= kQuitHoldMs;
		const bool anyway = g_quitAnyway.load();
		if (landed || timedOut || anyway)
		{
			ReleaseQuitHold(landed ? "the result landed" : (anyway ? "the player chose Quit anyway" : "timed out"), landed, true);
		}
	}
}

int32_t ResultUpload::OnUploadRequested(uintptr_t caller)
{
	return TakeSnapshot(Classify(caller), nullptr);
}

void ResultUpload::RequestSnapshot(const char* why, bool ranked)
{
	if (!g_installed || !ProfileSync::OwnProfileSafeToUpload())
	{
		Log("snapshot for \"%s\" not taken: the profile may not be uploaded now", why);
		return;
	}
	if (ranked)
	{
		g_lineageRanked = true;
	}
	TakeSnapshot(Reason_Mod, why);
}

void ResultUpload::OnProfileDownloaded(const uint8_t* blob)
{
	if (!g_installed || blob == nullptr)
	{
		return;
	}
	g_baselineRanked = ProfileSync::RankedMatchCount(blob);
	// The single worker ran the download after any job of ours, so the server's answer already
	// holds whatever that job wrote. A snapshot still waiting here is from before this entry:
	// sending it now could put an older profile over one played elsewhere. The pending file on
	// disk is what the recovery that follows decides about.
	WatchJob();
	if (g_nextGen > g_confirmedGen)
	{
		Log("network entry: gen %llu (unconfirmed, %s) superseded by the download; the pending file decides",
			static_cast<unsigned long long>(g_nextGen), g_job != Job_Idle ? "still marked in flight" : "idle");
	}
	g_job = Job_Idle;
	g_confirmedGen = g_nextGen;
	g_attemptedGen = g_nextGen;
	g_lineage = false;
	g_lineageRanked = false;
	g_failedJobs = 0;
	g_backoffStep = 0;
	g_retryAtMs = 0;
	g_waitForSignIn = false;
	Op forget;
	forget.kind = Op_Forget;
	Queue(std::move(forget));
}

void ResultUpload::NoteRecoveredResults(int results)
{
	g_recoveredResults = results;
	g_recoveredGen = g_nextGen + 1; // the snapshot about to be taken
}

bool ResultUpload::HasUnconfirmed()
{
	return g_installed && g_nextGen > g_confirmedGen;
}

bool ResultUpload::InterceptClose()
{
	if (!g_installed || g_quitAllowed || (!HasUnconfirmed() && !g_quitTestNoFrames))
	{
		return false;
	}
	// Past the hold with nothing released (no frames ran Tick, the timer did not fire): let it close.
	if (g_quitHoldSinceMs != 0 && GetTickCount64() - g_quitHoldSinceMs >= kQuitBackstopMs)
	{
		ReleaseQuitHold("closed again past the hold", false, false);
		return false;
	}
	// Only when waiting can help: a job is on its way, or one can still be sent.
	if (!g_quitTestNoFrames && g_job == Job_Idle && (TusLatch() != 0 || !ProfileSync::OwnProfileIsReal()))
	{
		return false;
	}
	if (g_quitHoldSinceMs == 0)
	{
		g_quitHoldSinceMs = GetTickCount64();
		g_quitRetryDone = false;
		Log("quit: held, gen %llu not confirmed (%s); up to %llu s", static_cast<unsigned long long>(g_nextGen),
			g_job != Job_Idle ? "in flight" : "waiting for a retry", kQuitHoldMs / 1000);
		if (g_gameProc.hWndGameWindow == nullptr ||
			SetTimer(g_gameProc.hWndGameWindow, kQuitTimerId, static_cast<UINT>(kQuitBackstopMs), QuitBackstopTimer) == 0)
		{
			Log("quit: no backstop timer (error %lu); the hold ends with the next frame after %llu s", GetLastError(), kQuitHoldMs / 1000);
		}
	}
	return true;
}

bool ResultUpload::QuitPromptOpen()
{
	return g_quitHoldSinceMs != 0 && !g_quitAllowed;
}

void ResultUpload::DrawQuitPrompt()
{
	if (!QuitPromptOpen())
	{
		return;
	}
	ImGuiIO& io = ImGui::GetIO();
	io.MouseDrawCursor = true;
	LabUi::Scope look;
	const float em = LabUi::Em();
	const float width = (std::min)(420.0f * em, io.DisplaySize.x * 0.9f);
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowFocus();
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
	{ ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel()); bg.w = 0.98f; ImGui::PushStyleColor(ImGuiCol_WindowBg, bg); }
	if (ImGui::Begin("##resultuploadquit", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse))
	{
		ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.25f);
		ImGui::TextUnformatted(L("Saving your last results...").c_str());
		ImGui::PopFont();
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(L("The profile server hasn't confirmed your last match yet. The game closes as soon as it does, in 10 seconds at most.").c_str());
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(L("If you quit now, it is kept on this PC and sent the next time you play online.").c_str());
		ImGui::PopStyleColor();
		ImGui::PopTextWrapPos();
		const ULONGLONG left = kQuitHoldMs - (std::min)(kQuitHoldMs, GetTickCount64() - g_quitHoldSinceMs);
		ImGui::ProgressBar(static_cast<float>(left) / static_cast<float>(kQuitHoldMs), ImVec2(-1.0f, 4.0f * em), "");
		ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
		if (LabUi::Button(L("Quit anyway").c_str()))
		{
			g_quitAnyway = true;
		}
	}
	ImGui::End();
	ImGui::PopStyleColor();
	ImGui::PopStyleVar();
}
