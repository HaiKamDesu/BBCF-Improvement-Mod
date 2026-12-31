#include "FrameStallWatchdog.h"
#include "Core/utils.h"

#include "Core/BuildInfo.autogen.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Game/gamestates.h"

#include <Windows.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace
{
	// Not stalled: how often to check whether the frame has advanced.
	constexpr DWORD kPollIntervalMs = 5;
	// A frame is considered a candidate stall once it has held the render
	// thread for this long without reaching the next Heartbeat(). Below the
	// FrameStallDiagnostics report threshold (33ms) on purpose, so sampling
	// has a head start and even borderline hitches get some coverage.
	constexpr double kStallArmThresholdMs = 20.0;
	// While actively sampling a stall, how often to capture the instruction
	// pointer.
	constexpr DWORD kSampleIntervalMs = 3;
	// Safety cap so a truly hung/crashed process (not just a slow frame)
	// can't grow this unbounded. At ~3ms/sample this is ~12 seconds of
	// coverage before we force a flush.
	constexpr size_t kMaxSamplesPerStall = 4000;
	// After a forced flush (cap hit), wait this long before arming again, so
	// a hard freeze doesn't spam the log every 12 seconds indefinitely.
	constexpr DWORD kCooldownAfterForcedFlushMs = 2000;
	// How often the log states that the watchdog is still running, so a gap in
	// the file can be read as "quiet" rather than "game was closed".
	constexpr ULONGLONG kAliveLineIntervalMs = 60 * 1000;

	std::atomic<bool> g_running{ false };
	std::atomic<bool> g_stopRequested{ false };
	HANDLE g_watchdogThread = nullptr;
	HANDLE g_wakeEvent = nullptr;
	bool g_timePeriodRaised = false;

	std::mutex g_handleMutex;
	DWORD g_heartbeatThreadId = 0;
	HANDLE g_heartbeatThreadHandle = nullptr;

	LARGE_INTEGER g_qpcFrequency{};
	bool g_haveFrequency = false;

	std::atomic<LONGLONG> g_lastHeartbeatQpc{ 0 };
	std::atomic<uint64_t> g_frameSeq{ 0 };

	// A Replay AI worker copy (BBCF_IM_WORKER) is headless and runs frames of hundreds of fast-forward
	// ticks on purpose: a "stall" there is the work itself, and sampling it suspended the game thread
	// on every frame. While any copy builds a bot (SetQuiet) the same holds.
	std::atomic<bool> g_quiet{ false };

	bool IsEnabled()
	{
		return Settings::settingsIni.logFrameStalls && GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) == 0;
	}

	double ToMs(LONGLONG ticks)
	{
		return g_haveFrequency
			? (1000.0 * static_cast<double>(ticks) / static_cast<double>(g_qpcFrequency.QuadPart))
			: 0.0;
	}

	// Both this thread and the render thread (FrameStallDiagnostics) write this file, so the
	// append and the once-per-session rotation both live in the logger where they can be
	// serialised across writers.
	void AppendToIncidentFile(const char* message)
	{
		AppendToSessionLog(L"FrameStallIncidents.log", message);
	}

	int CurrentGameState()
	{
		return g_gameVals.pGameState ? *g_gameVals.pGameState : -1;
	}

	// --- Module table -------------------------------------------------------
	// Sampling resolves raw addresses to modules thousands of times per stall.
	// Doing that with GetModuleHandleExA per address would be far too slow, so
	// the loaded-module ranges are snapshotted up front and resolution becomes
	// a range compare. Refreshed when a stall arms (before any suspend), which
	// is often enough - modules rarely load mid-match.
	struct ModuleRange
	{
		uintptr_t base = 0;
		uintptr_t end = 0;
		char name[64] = {};
	};

	std::vector<ModuleRange> g_modules;
	uintptr_t g_selfBase = 0;
	uintptr_t g_selfEnd = 0;
	uintptr_t g_gameBase = 0;
	uintptr_t g_gameEnd = 0;

	void RefreshModuleTable()
	{
		g_modules.clear();

		const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
		if (snapshot == INVALID_HANDLE_VALUE)
		{
			return;
		}

		MODULEENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		if (Module32FirstW(snapshot, &entry))
		{
			do
			{
				ModuleRange range;
				range.base = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
				range.end = range.base + entry.modBaseSize;
				WideCharToMultiByte(CP_UTF8, 0, entry.szModule, -1, range.name, sizeof(range.name) - 1,
					nullptr, nullptr);
				g_modules.push_back(range);
			} while (Module32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);
	}

	void InitSelfRange()
	{
		HMODULE hSelf = nullptr;
		if (!GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(&InitSelfRange), &hSelf) || !hSelf)
		{
			return;
		}

		const IMAGE_DOS_HEADER* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hSelf);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		{
			return;
		}
		const IMAGE_NT_HEADERS* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
			reinterpret_cast<const BYTE*>(hSelf) + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
		{
			return;
		}

		g_selfBase = reinterpret_cast<uintptr_t>(hSelf);
		g_selfEnd = g_selfBase + nt->OptionalHeader.SizeOfImage;

		const HMODULE hGame = GetModuleHandleW(nullptr);
		const IMAGE_DOS_HEADER* const gameDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hGame);
		if (hGame && gameDos->e_magic == IMAGE_DOS_SIGNATURE)
		{
			const IMAGE_NT_HEADERS* const gameNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
				reinterpret_cast<const BYTE*>(hGame) + gameDos->e_lfanew);
			if (gameNt->Signature == IMAGE_NT_SIGNATURE)
			{
				g_gameBase = reinterpret_cast<uintptr_t>(hGame);
				g_gameEnd = g_gameBase + gameNt->OptionalHeader.SizeOfImage;
			}
		}
	}

	const ModuleRange* FindModule(uintptr_t address)
	{
		for (const ModuleRange& m : g_modules)
		{
			if (address >= m.base && address < m.end)
			{
				return &m;
			}
		}
		return nullptr;
	}

	// Modules that only ever appear as the *callee* of a blocking call. When
	// working out who is responsible for a kernel wait, these are skipped so
	// the first real caller underneath them is reported instead.
	bool IsSystemGlue(const char* name)
	{
		static const char* const kGlue[] = {
			"ntdll.dll", "KERNELBASE.dll", "KERNEL32.DLL", "kernel32.dll",
			"win32u.dll", "user32.dll", "sechost.dll", "msvcrt.dll",
			"ucrtbase.dll", "gdi32.dll", "gdi32full.dll", "combase.dll",
			"RPCRT4.dll", "rpcrt4.dll", "ws2_32.dll", "WS2_32.dll",
			"kernel.appcore.dll", "bcryptprimitives.dll"
		};
		for (const char* glue : kGlue)
		{
			if (_stricmp(name, glue) == 0)
			{
				return true;
			}
		}
		return false;
	}

	// --- Stack sampling -----------------------------------------------------
	// How much of the render thread's stack to copy per sample. Scanned
	// upward from ESP (toward addresses already used), never downward, so the
	// guard page at the low end of the stack is never touched -- reading it
	// would sabotage the thread's own stack growth.
	// Deep enough to reach our own frames underneath a long OS call chain. 2KB
	// was not: a DirectInput device enumeration buries the caller under
	// dinput8 -> SETUPAPI -> cfgmgr32 -> RPC -> ntdll, so the scan stopped short
	// and reported "BBCF-IM in call path: 0%" for a stall that was entirely our
	// own EnumDevices call. Under-reporting our own involvement is the single
	// worst failure mode this tool can have, so err heavily toward more depth.
	constexpr size_t kStackScanBytes = 16384;
	constexpr size_t kStackCopyChunk = 256;

	unsigned char g_stackBuffer[kStackScanBytes];

	// Runs while the sampled thread is suspended, so it must never raise an exception.
	// It used to memcpy until it faulted off the top of the stack; dispatching that fault
	// walks the loaded-module list (RtlPcToFileHeader), and if the suspended thread was
	// inside a DLL load or unload it holds that lock: the sampler waited forever and the
	// main thread was never resumed. 2026-10-09: the game hung on close that way, in
	// CoUninitialize unloading DLLs. VirtualQuery bounds the copy to the committed region
	// and ReadProcessMemory reports a failure instead of faulting; both are plain syscalls.
	size_t CopyStackTop(uintptr_t stackPointer, unsigned char* out, size_t maxBytes)
	{
		MEMORY_BASIC_INFORMATION region = {};
		if (VirtualQuery(reinterpret_cast<const void*>(stackPointer), &region, sizeof(region)) == 0 ||
			region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD) != 0)
		{
			return 0;
		}
		const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
		if (regionEnd - stackPointer < maxBytes)
		{
			maxBytes = regionEnd - stackPointer;
		}

		size_t copied = 0;
		while (copied + kStackCopyChunk <= maxBytes)
		{
			SIZE_T read = 0;
			if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(stackPointer + copied),
				out + copied, kStackCopyChunk, &read) || read != kStackCopyChunk)
			{
				break;
			}
			copied += kStackCopyChunk;
		}
		return copied;
	}

	struct StallSample
	{
		uintptr_t ip = 0;
		bool modInCallPath = false;
		// First non-glue module found walking up the stack: the best available
		// answer to "who made the call that is currently blocked".
		const ModuleRange* blamedCaller = nullptr;
		// The first few addresses inside our own DLL on the stack, as offsets from its base
		// (0 = none): which of our functions the stall is in, to look up in the build's .pdb.
		// Module names alone could not tell a 15 s stall on the Ghost Bots page apart (2026-11-22).
		uint32_t selfRva[3] = {};
		// The same for BBCF.exe, as RVAs (BBCF.exe+0x...; the game's VA is 0x400000 + RVA).
		// "called by: BBCF.exe 100%" alone could not say where the game waited for 45 s after
		// the headset was unplugged (2026-12-20 16:45, main menu): the first of these names the
		// function that made the blocking call, the rest its callers (raw scan: expect strays).
		uint32_t gameRva[4] = {};
	};

	// Suspends the render thread just long enough to read its instruction
	// pointer and copy the top of its stack, then resumes it immediately. No
	// allocation, no locks, no loader calls happen between suspend and resume;
	// all resolution work below happens with the thread already running again.
	bool SampleThread(HANDLE hThread, StallSample& out)
	{
		if (SuspendThread(hThread) == static_cast<DWORD>(-1))
		{
			return false; // thread may have exited or the handle is stale; skip this sample
		}

		CONTEXT ctx = {};
		ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		const BOOL gotContext = GetThreadContext(hThread, &ctx);

		size_t stackBytes = 0;
		if (gotContext)
		{
#if defined(_M_IX86)
			stackBytes = CopyStackTop(static_cast<uintptr_t>(ctx.Esp), g_stackBuffer, kStackScanBytes);
#elif defined(_M_X64)
			stackBytes = CopyStackTop(static_cast<uintptr_t>(ctx.Rsp), g_stackBuffer, kStackScanBytes);
#endif
		}

		ResumeThread(hThread);

		if (!gotContext)
		{
			return false;
		}

#if defined(_M_IX86)
		out.ip = static_cast<uintptr_t>(ctx.Eip);
#elif defined(_M_X64)
		out.ip = static_cast<uintptr_t>(ctx.Rip);
#else
		return false;
#endif

		// The sampled IP sits in ntdll for every kernel wait, whether the wait
		// was started by the game or by us -- which is exactly why report 2
		// could not attribute its stalls. Scanning the stack for return
		// addresses recovers the call path. This is a raw scan rather than a
		// frame walk: x86 release builds omit frame pointers, so an EBP chain
		// is not reliable. Stale leftovers can produce false positives, hence
		// the per-sample counting in the summary rather than a single verdict.
		out.modInCallPath = false;
		out.blamedCaller = nullptr;

		const size_t slots = stackBytes / sizeof(uintptr_t);
		const uintptr_t* const words = reinterpret_cast<const uintptr_t*>(g_stackBuffer);
		for (size_t i = 0; i < slots; ++i)
		{
			const uintptr_t candidate = words[i];
			if (candidate < 0x10000)
			{
				continue;
			}

			if (g_selfBase && candidate >= g_selfBase && candidate < g_selfEnd)
			{
				out.modInCallPath = true;
				for (uint32_t& rva : out.selfRva)
					if (!rva)
					{
						rva = (uint32_t)(candidate - g_selfBase);
						break;
					}
			}

			if (g_gameBase && candidate >= g_gameBase && candidate < g_gameEnd)
			{
				for (uint32_t& rva : out.gameRva)
					if (!rva)
					{
						rva = (uint32_t)(candidate - g_gameBase);
						break;
					}
			}

			if (out.blamedCaller == nullptr)
			{
				const ModuleRange* const owner = FindModule(candidate);
				if (owner != nullptr && !IsSystemGlue(owner->name))
				{
					out.blamedCaller = owner;
				}
			}
		}

		return true;
	}

	struct ModuleCount
	{
		std::string name;
		int count = 0;
	};

	void Tally(std::vector<ModuleCount>& counts, const char* name)
	{
		const auto it = std::find_if(counts.begin(), counts.end(),
			[&](const ModuleCount& m) { return m.name == name; });
		if (it != counts.end())
		{
			++it->count;
		}
		else
		{
			counts.push_back({ name, 1 });
		}
	}

	std::string FormatCounts(const std::vector<ModuleCount>& counts, size_t total)
	{
		std::string out;
		for (const ModuleCount& c : counts)
		{
			char part[160];
			sprintf_s(part, "%s=%d(%.0f%%) ", c.name.c_str(), c.count,
				100.0 * c.count / static_cast<double>(total));
			out += part;
		}
		return out;
	}

	// DEBUG.txt gets the full sample block only for long stalls. Debug logs are on for every
	// player since 9.1 and the short ones (20-50 ms, most of them) were 25-47% of a session's
	// DEBUG.txt. FrameStallIncidents.log still gets every stall in full.
	constexpr double kDebugLogFullStallMs = 100.0;
	constexpr double kDebugLogLineStallMs = 50.0;

	// Stalls under kDebugLogLineStallMs since the last summary line (watchdog thread only).
	struct ShortStallSummary
	{
		unsigned count = 0;
		double totalMs = 0.0;
		double maxMs = 0.0;
		std::vector<ModuleCount> topModules; // each stall's top "blocked in" module
	};
	ShortStallSummary g_shortStalls;

	void FlushShortStallSummary()
	{
		if (g_shortStalls.count == 0)
		{
			return;
		}
		std::sort(g_shortStalls.topModules.begin(), g_shortStalls.topModules.end(),
			[](const ModuleCount& a, const ModuleCount& b) { return a.count > b.count; });
		const ModuleCount* const top = g_shortStalls.topModules.empty() ? nullptr : &g_shortStalls.topModules[0];
		LOG(1, "[FrameStallWatchdog] %u short stalls (<%.0fms) in the last minute: max %.1fms, avg %.1fms, mostly blocked in %s (%d)\n",
			g_shortStalls.count, kDebugLogLineStallMs, g_shortStalls.maxMs,
			g_shortStalls.totalMs / g_shortStalls.count,
			top ? top->name.c_str() : "?", top ? top->count : 0);
		g_shortStalls = ShortStallSummary();
	}

	void FlushStallSummary(const std::vector<StallSample>& samples, double durationMs, bool capped,
		int gameState)
	{
		if (samples.empty())
		{
			return;
		}

		std::vector<ModuleCount> ipCounts;
		std::vector<ModuleCount> callerCounts;
		int modInCallPath = 0;

		for (const StallSample& sample : samples)
		{
			const ModuleRange* const ipModule = FindModule(sample.ip);
			Tally(ipCounts, ipModule ? ipModule->name : "unknown");
			Tally(callerCounts, sample.blamedCaller ? sample.blamedCaller->name : "unresolved");
			if (sample.modInCallPath)
			{
				++modInCallPath;
			}
		}

		const auto byCount = [](const ModuleCount& a, const ModuleCount& b) { return a.count > b.count; };
		std::sort(ipCounts.begin(), ipCounts.end(), byCount);
		std::sort(callerCounts.begin(), callerCounts.end(), byCount);

		// Innermost addresses in our DLL and in the game, most common first.
		const auto topRvas = [&samples](bool game)
		{
			std::vector<std::pair<uint32_t, int>> rvas;
			for (const StallSample& sample : samples)
			{
				const uint32_t* const list = game ? sample.gameRva : sample.selfRva;
				const size_t n = game ? _countof(sample.gameRva) : _countof(sample.selfRva);
				for (size_t i = 0; i < n && list[i]; ++i)
				{
					const uint32_t rva = list[i];
					auto it = std::find_if(rvas.begin(), rvas.end(), [rva](const std::pair<uint32_t, int>& r) { return r.first == rva; });
					if (it != rvas.end()) ++it->second; else rvas.push_back({ rva, 1 });
				}
			}
			std::sort(rvas.begin(), rvas.end(), [](const std::pair<uint32_t, int>& a, const std::pair<uint32_t, int>& b) { return a.second > b.second; });
			std::string text;
			for (size_t k = 0; k < rvas.size() && k < 8; ++k)
			{
				char part[32];
				sprintf_s(part, "+0x%X=%d ", rvas[k].first, rvas[k].second);
				text += part;
			}
			return text;
		};
		const std::string rvaList = topRvas(false);
		const std::string gameRvaList = topRvas(true);
		const std::string ipBreakdown = FormatCounts(ipCounts, samples.size());
		const std::string callerBreakdown = FormatCounts(callerCounts, samples.size());

		// _TRUNCATE: the two breakdown strings grow with the number of distinct modules a
		// stall touched, so this format has no upper bound. sprintf_s would abort the process
		// on a stall that touched enough of them.
		char message[2400];
		_snprintf_s(message, sizeof(message), _TRUNCATE,
			"[FrameStallWatchdog] stall ~%.1fms state=%d, %zu samples%s\n"
			"    blocked in: %s\n"
			"    called by:  %s\n"
			"    BBCF-IM in call path: %d/%zu (%.0f%%)\n"
			"    BBCF-IM addresses (dinput8.dll+offset=samples): %s\n"
			"    game addresses (BBCF.exe+offset=samples): %s\n",
			durationMs, gameState, samples.size(), capped ? " (capped, still ongoing)" : "",
			ipBreakdown.c_str(), callerBreakdown.c_str(),
			modInCallPath, samples.size(),
			100.0 * modInCallPath / static_cast<double>(samples.size()), rvaList.c_str(), gameRvaList.c_str());

		AppendToIncidentFile(message);

		if (capped || durationMs >= kDebugLogFullStallMs)
		{
			LOG(1, "%s", message);
		}
		else if (durationMs >= kDebugLogLineStallMs)
		{
			const int ipTop = ipCounts.empty() ? 0 : ipCounts[0].count;
			const int callerTop = callerCounts.empty() ? 0 : callerCounts[0].count;
			LOG(1, "[FrameStallWatchdog] stall ~%.1fms state=%d, %zu samples: blocked in %s %.0f%%, called by %s %.0f%%, BBCF-IM in call path %.0f%%\n",
				durationMs, gameState, samples.size(),
				ipCounts.empty() ? "?" : ipCounts[0].name.c_str(), 100.0 * ipTop / static_cast<double>(samples.size()),
				callerCounts.empty() ? "?" : callerCounts[0].name.c_str(), 100.0 * callerTop / static_cast<double>(samples.size()),
				100.0 * modInCallPath / static_cast<double>(samples.size()));
		}
		else
		{
			++g_shortStalls.count;
			g_shortStalls.totalMs += durationMs;
			if (durationMs > g_shortStalls.maxMs)
			{
				g_shortStalls.maxMs = durationMs;
			}
			Tally(g_shortStalls.topModules, ipCounts.empty() ? "?" : ipCounts[0].name.c_str());
		}
	}

	DWORD WINAPI WatchdogThreadProc(LPVOID)
	{
		// Wait until the first Heartbeat() has established which thread to sample.
		while (!g_stopRequested.load(std::memory_order_relaxed))
		{
			{
				std::lock_guard<std::mutex> lock(g_handleMutex);
				if (g_heartbeatThreadHandle != nullptr)
				{
					break;
				}
			}
			WaitForSingleObject(g_wakeEvent, 50);
		}

		uint64_t lastSeenSeq = 0;
		bool inStall = false;
		LONGLONG stallStartQpc = 0;
		ULONGLONG cooldownUntilTickMs = 0;
		int stallGameState = -1;
		std::vector<StallSample> samples;
		samples.reserve(kMaxSamplesPerStall);

		// Report 2 (Ramiro) ended at 23:39 while the incident he reported was
		// at 23:58, and there was no way to tell whether the game had been
		// closed, the watchdog had died, or the window was simply quiet. A
		// periodic liveness line makes the log state its own coverage window.
		unsigned long long stallsSeen = 0;
		ULONGLONG nextAliveLineTickMs = GetTickCount64() + kAliveLineIntervalMs;

		while (!g_stopRequested.load(std::memory_order_relaxed))
		{
			const DWORD waitMs = inStall ? kSampleIntervalMs : kPollIntervalMs;
			WaitForSingleObject(g_wakeEvent, waitMs);
			if (g_stopRequested.load(std::memory_order_relaxed))
			{
				break;
			}

			const uint64_t seq = g_frameSeq.load(std::memory_order_acquire);
			const LONGLONG lastHeartbeat = g_lastHeartbeatQpc.load(std::memory_order_acquire);

			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);

			{
				const ULONGLONG nowTickMs = GetTickCount64();
				if (nowTickMs >= nextAliveLineTickMs)
				{
					nextAliveLineTickMs = nowTickMs + kAliveLineIntervalMs;
					char alive[256];
					sprintf_s(alive, "[FrameStallWatchdog] alive, state=%d, %llu stalls captured so far\n",
						CurrentGameState(), stallsSeen);
					AppendToIncidentFile(alive);
					FlushShortStallSummary();
				}
			}

			if (!inStall)
			{
				if (seq != lastSeenSeq)
				{
					lastSeenSeq = seq;
					continue;
				}

				// Same frame as last poll: how long have we been stuck on it?
				//
				// No longer gated on being in a match. Report 2 was captured in
				// training mode and the gate meant menu, lobby and loading
				// stalls were invisible; the state is recorded per incident
				// instead, so the filtering can happen while reading the log.
				const double elapsedMs = ToMs(now.QuadPart - lastHeartbeat);
				const ULONGLONG nowTickMs = GetTickCount64();
				if (elapsedMs >= kStallArmThresholdMs && nowTickMs >= cooldownUntilTickMs && !g_quiet.load(std::memory_order_relaxed))
				{
					HANDLE hThread;
					{
						std::lock_guard<std::mutex> lock(g_handleMutex);
						hThread = g_heartbeatThreadHandle;
					}
					if (hThread == nullptr)
					{
						continue;
					}

					inStall = true;
					stallStartQpc = lastHeartbeat;
					stallGameState = CurrentGameState();
					samples.clear();

					// Done before the first suspend: allocates and takes a
					// snapshot handle, neither of which is safe to do while
					// the render thread is held.
					RefreshModuleTable();

					StallSample sample;
					if (SampleThread(hThread, sample))
					{
						samples.push_back(sample);
					}
				}
			}
			else
			{
				if (seq != lastSeenSeq)
				{
					// Frame advanced: the stall is over. Flush what we captured.
					lastSeenSeq = seq;
					inStall = false;
					++stallsSeen;

					LARGE_INTEGER endQpc;
					QueryPerformanceCounter(&endQpc);
					FlushStallSummary(samples, ToMs(endQpc.QuadPart - stallStartQpc), false, stallGameState);
					continue;
				}

				HANDLE hThread;
				{
					std::lock_guard<std::mutex> lock(g_handleMutex);
					hThread = g_heartbeatThreadHandle;
				}
				if (hThread == nullptr)
				{
					inStall = false;
					continue;
				}

				StallSample sample;
				if (SampleThread(hThread, sample) && samples.size() < kMaxSamplesPerStall)
				{
					samples.push_back(sample);
				}

				if (samples.size() >= kMaxSamplesPerStall)
				{
					++stallsSeen;
					FlushStallSummary(samples, ToMs(now.QuadPart - stallStartQpc), true, stallGameState);
					inStall = false;
					cooldownUntilTickMs = GetTickCount64() + kCooldownAfterForcedFlushMs;
				}
			}
		}

		FlushShortStallSummary();
		return 0;
	}
}

void FrameStallWatchdog::Start()
{
	if (!IsEnabled() || g_running.load(std::memory_order_relaxed))
	{
		return;
	}

	if (!g_haveFrequency)
	{
		QueryPerformanceFrequency(&g_qpcFrequency);
		g_haveFrequency = g_qpcFrequency.QuadPart != 0;
	}

	if (timeBeginPeriod(1) == TIMERR_NOERROR)
	{
		g_timePeriodRaised = true;
	}

	// Must happen before the sampling thread exists: SampleThread() reads this
	// range to decide whether the mod is in the blocked call path.
	InitSelfRange();

	g_stopRequested.store(false, std::memory_order_relaxed);
	g_wakeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!g_wakeEvent)
	{
		LOG(1, "[FrameStallWatchdog] CreateEventW failed, watchdog disabled this session\n");
		return;
	}

	g_watchdogThread = CreateThread(nullptr, 0, WatchdogThreadProc, nullptr, 0, nullptr);
	if (!g_watchdogThread)
	{
		LOG(1, "[FrameStallWatchdog] CreateThread failed, watchdog disabled this session\n");
		CloseHandle(g_wakeEvent);
		g_wakeEvent = nullptr;
		return;
	}

	g_running.store(true, std::memory_order_relaxed);

	// Session banner: makes each run of the game a distinct, self-describing
	// block in an append-only file that spans sessions.
	char banner[512];
	sprintf_s(banner,
		"===== session start: build %s%s (%s), threshold %dms =====\n",
		BUILD_GIT_HASH, BUILD_GIT_DIRTY ? "-dirty" : "", BUILD_TIMESTAMP,
		Settings::settingsIni.frameStallThresholdMs);
	AppendToIncidentFile(banner);

	LOG(1, "[FrameStallWatchdog] started\n");
}

void FrameStallWatchdog::Stop()
{
	if (!g_running.load(std::memory_order_relaxed))
	{
		return;
	}

	g_stopRequested.store(true, std::memory_order_relaxed);
	if (g_wakeEvent)
	{
		SetEvent(g_wakeEvent);
	}
	if (g_watchdogThread)
	{
		WaitForSingleObject(g_watchdogThread, 2000);
		CloseHandle(g_watchdogThread);
		g_watchdogThread = nullptr;
	}
	if (g_wakeEvent)
	{
		CloseHandle(g_wakeEvent);
		g_wakeEvent = nullptr;
	}

	{
		std::lock_guard<std::mutex> lock(g_handleMutex);
		if (g_heartbeatThreadHandle)
		{
			CloseHandle(g_heartbeatThreadHandle);
			g_heartbeatThreadHandle = nullptr;
		}
		g_heartbeatThreadId = 0;
	}

	if (g_timePeriodRaised)
	{
		timeEndPeriod(1);
		g_timePeriodRaised = false;
	}

	AppendToIncidentFile("===== session end (clean shutdown) =====\n");

	g_running.store(false, std::memory_order_relaxed);
}

void FrameStallWatchdog::Heartbeat()
{
	if (!g_running.load(std::memory_order_relaxed))
	{
		return;
	}

	const DWORD currentThreadId = GetCurrentThreadId();
	if (currentThreadId != g_heartbeatThreadId)
	{
		std::lock_guard<std::mutex> lock(g_handleMutex);
		if (currentThreadId != g_heartbeatThreadId)
		{
			if (g_heartbeatThreadHandle)
			{
				CloseHandle(g_heartbeatThreadHandle);
				g_heartbeatThreadHandle = nullptr;
			}

			HANDLE hDup = nullptr;
			if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &hDup,
				THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0))
			{
				g_heartbeatThreadHandle = hDup;
				g_heartbeatThreadId = currentThreadId;
			}
		}
	}

	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	g_lastHeartbeatQpc.store(now.QuadPart, std::memory_order_release);
	g_frameSeq.fetch_add(1, std::memory_order_acq_rel);
}

void FrameStallWatchdog::SetQuiet(bool quiet)
{
	g_quiet.store(quiet, std::memory_order_relaxed);
}
