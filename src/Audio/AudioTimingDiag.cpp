#include "AudioTimingDiag.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Game/gamestates.h"
#include "Game/ReplayAi/BotRuntime.h"

#include <Windows.h>
#include <detours.h>
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <cstring>

#pragma intrinsic(_ReturnAddress)

// How the game's sound engine is reached
// --------------------------------------
// BBCF plays everything through XACT3 (xactengine3_7.dll). XACT makes its own XAudio2 2.7 engine:
// XACT::CXAudio2Renderer::Create -> xactengine3_7!XAudio2Create, which is CoCreateInstance(
// CLSID_XAudio2) + IXAudio2::Initialize (vtable +0x14) called from inside xactengine3_7.dll.
// XAudio2_7.dll 9.29.1962.0 (the June 2010 redist, the only build there is; public symbols):
//   IXAudio2 vtable  RVA 0x1390 (XAUDIO2::CX2Engine)
//   Initialize       RVA 0x269A0  stdcall(IXAudio2*, UINT32 flags, UINT32 processor), ret 0xC
//   CreateMastering  RVA 0x271B0  stdcall(IXAudio2*, voice**, ch, rate, flags, device, chain), ret 0x1C
//   Release          RVA 0x28FB0  stdcall(IXAudio2*), ret 4 (the IUnknown thunk 0x28880 jumps here)
// Initialize called from xactengine3_7.dll = the game's sound engine (the other XAudio2 engine in
// the process is Steam voice chat's, made by BBCF.exe). Release to 0 forgets it: the game tears
// XACT down and builds it again when the default output device changes.
// GetPerformanceData (vtable 14, RVA 0x27660) fills a 0x40-byte XAUDIO2_PERFORMANCE_DATA, the same
// layout later XAudio2 versions use.
namespace AudioTimingDiag
{
	namespace
	{
		constexpr DWORD kTimeStamp = 0x4C0641E5;
		constexpr DWORD kImageSize = 0x0008E000;
		constexpr DWORD kRvaVtable = 0x1390;
		constexpr DWORD kRvaInitialize = 0x269A0;
		constexpr DWORD kRvaCreateMastering = 0x271B0;
		constexpr DWORD kRvaRelease = 0x28FB0;

		// IXAudio2 (2.7) vtable slots.
		constexpr int kVtRegisterForCallbacks = 6;
		constexpr int kVtUnregisterForCallbacks = 7;
		constexpr int kVtGetPerformanceData = 14;

		constexpr DWORD kReportMs = 2000;
		constexpr DWORD kSampleMs = 500;
		constexpr double kPassesPerSecond = 100.0;     // XAudio2 2.7 processes 10 ms quanta
		constexpr double kTicksPerSecond = 60.0;
		constexpr double kRateTolerance = 0.05;        // ticks/passes per second off by more = anomaly
		constexpr double kLatencyAnomalyMs = 100.0;    // output latency above this = anomaly
		constexpr double kLatencyGrowthMs = 30.0;      // or this much above the lowest seen
		constexpr double kPassGapAnomalyMs = 50.0;     // the audio thread did not run for this long
		constexpr double kFrameHitchMs = 100.0;        // a rendered frame this long
		constexpr int kAnomaliesPerReport = 4;         // more are counted, not written

		struct PerfData
		{
			unsigned long long audioCyclesSinceLastQuery;
			unsigned long long totalCyclesSinceLastQuery;
			UINT32 minimumCyclesPerQuantum;
			UINT32 maximumCyclesPerQuantum;
			UINT32 memoryUsageInBytes;
			UINT32 currentLatencyInSamples;
			UINT32 glitchesSinceEngineStarted;
			UINT32 activeSourceVoiceCount;
			UINT32 totalSourceVoiceCount;
			UINT32 activeSubmixVoiceCount;
			UINT32 activeResamplerCount;
			UINT32 activeMatrixMixCount;
			UINT32 activeXmaSourceVoices;
			UINT32 activeXmaStreams;
		};
		static_assert(sizeof(PerfData) == 0x40, "XAUDIO2_PERFORMANCE_DATA is 0x40 bytes in 2.7");

		typedef HRESULT(__stdcall* Initialize_t)(void* self, UINT32 flags, UINT32 processor);
		typedef HRESULT(__stdcall* CreateMastering_t)(void* self, void** voice, UINT32 channels, UINT32 rate, UINT32 flags, UINT32 device, const void* chain);
		typedef ULONG(__stdcall* Release_t)(void* self);
		typedef HRESULT(__stdcall* RegisterCallbacks_t)(void* self, void* callback);
		typedef void(__stdcall* UnregisterCallbacks_t)(void* self, void* callback);
		typedef void(__stdcall* GetPerformanceData_t)(void* self, PerfData* out);
		typedef void(__stdcall* GetVoiceDetails_t)(void* voice, UINT32* out);

		Initialize_t g_origInitialize = nullptr;
		CreateMastering_t g_origCreateMastering = nullptr;
		Release_t g_origRelease = nullptr;
		uintptr_t g_vtable = 0;
		HMODULE g_xactModule = nullptr;
		const char* g_installNote = "not installed yet";

		// The game's engine. Written under g_lock; read without it only to skip other objects.
		CRITICAL_SECTION g_lock;
		bool g_lockReady = false;
		std::atomic<void*> g_engine{ nullptr };
		UINT32 g_masterRate = 0;
		UINT32 g_masterChannels = 0;
		bool g_registered = false;     // our engine callback is on g_engine

		// Filled by the audio processing thread through the engine callback.
		std::atomic<long> g_passes{ 0 };
		std::atomic<long long> g_lastPassQpc{ 0 };
		std::atomic<long long> g_passStartQpc{ 0 };
		std::atomic<long long> g_recentMaxGap{ 0 };     // since the last sample
		std::atomic<long long> g_recentMaxPass{ 0 };
		std::atomic<long> g_criticalErrors{ 0 };
		std::atomic<long> g_lastCriticalError{ 0 };

		// Game thread only.
		long g_ticks = 0;

		long long g_qpcFreq = 0;

		long long Qpc()
		{
			LARGE_INTEGER v;
			QueryPerformanceCounter(&v);
			return v.QuadPart;
		}

		double QpcMs(long long ticks)
		{
			return g_qpcFreq ? ticks * 1000.0 / g_qpcFreq : 0.0;
		}

		void StoreMax(std::atomic<long long>& slot, long long value)
		{
			long long cur = slot.load(std::memory_order_relaxed);
			while (value > cur && !slot.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {}
		}

		// IXAudio2EngineCallback (2.7: no IUnknown). Runs on XAudio2's processing thread, so it
		// only touches atomics.
		class EngineCallback
		{
		public:
			virtual void __stdcall OnProcessingPassStart()
			{
				const long long now = Qpc();
				const long long prev = g_lastPassQpc.exchange(now);
				if (prev)
					StoreMax(g_recentMaxGap, now - prev);
				g_passStartQpc.store(now, std::memory_order_relaxed);
				g_passes.fetch_add(1, std::memory_order_relaxed);
			}
			virtual void __stdcall OnProcessingPassEnd()
			{
				const long long start = g_passStartQpc.load(std::memory_order_relaxed);
				if (start)
					StoreMax(g_recentMaxPass, Qpc() - start);
			}
			virtual void __stdcall OnCriticalError(HRESULT error)
			{
				g_lastCriticalError.store(error);
				g_criticalErrors.fetch_add(1);
			}
		};
		EngineCallback g_callback;   // static: never freed, so an engine that dies holding it is fine

		bool CallerIsXact(void* returnAddress)
		{
			HMODULE mod = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				static_cast<LPCWSTR>(returnAddress), &mod))
				return false;
			if (!g_xactModule)
				g_xactModule = GetModuleHandleW(L"xactengine3_7.dll");
			return mod && mod == g_xactModule;
		}

		void CallerName(void* returnAddress, char* out, size_t size)
		{
			HMODULE mod = nullptr;
			char path[MAX_PATH] = {};
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				static_cast<LPCSTR>(returnAddress), &mod) && GetModuleFileNameA(mod, path, MAX_PATH))
			{
				const char* slash = strrchr(path, '\\');
				snprintf(out, size, "%s", slash ? slash + 1 : path);
			}
			else
				snprintf(out, size, "unknown module");
		}

		HRESULT __stdcall HookInitialize(void* self, UINT32 flags, UINT32 processor)
		{
			void* caller = _ReturnAddress();
			const HRESULT hr = g_origInitialize(self, flags, processor);
			if (FAILED(hr))
				return hr;
			char name[64];
			CallerName(caller, name, sizeof(name));
			if (CallerIsXact(caller))
			{
				EnterCriticalSection(&g_lock);
				g_engine.store(self);
				g_masterRate = g_masterChannels = 0;
				g_registered = false;
				LeaveCriticalSection(&g_lock);
				LOG(1, "[AudioTiming] the game's sound engine (XAudio2 0x%p) was created by %s\n", self, name);
			}
			else
				LOG(1, "[AudioTiming] an XAudio2 engine (0x%p) was created by %s: not the game's sound engine, not watched\n", self, name);
			return hr;
		}

		HRESULT __stdcall HookCreateMastering(void* self, void** voice, UINT32 channels, UINT32 rate, UINT32 flags, UINT32 device, const void* chain)
		{
			const HRESULT hr = g_origCreateMastering(self, voice, channels, rate, flags, device, chain);
			if (SUCCEEDED(hr) && voice && *voice && self == g_engine.load())
			{
				// XAUDIO2_VOICE_DETAILS (2.7): CreationFlags, InputChannels, InputSampleRate. Later
				// versions put ActiveFlags second; read room for both and keep whichever is sane.
				UINT32 d[8] = {};
				reinterpret_cast<GetVoiceDetails_t>((*reinterpret_cast<void***>(*voice))[0])(*voice, d);
				const bool v27 = d[2] >= 8000 && d[2] <= 384000;
				EnterCriticalSection(&g_lock);
				g_masterChannels = v27 ? d[1] : d[2];
				g_masterRate = v27 ? d[2] : d[3];
				LeaveCriticalSection(&g_lock);
				LOG(1, "[AudioTiming] the game's sound engine output: %u channels, %u Hz\n", g_masterChannels, g_masterRate);
			}
			return hr;
		}

		ULONG __stdcall HookRelease(void* self)
		{
			if (self != g_engine.load())
				return g_origRelease(self);
			EnterCriticalSection(&g_lock);
			const ULONG left = g_origRelease(self);
			const bool gone = left == 0 && g_engine.load() == self;
			if (gone)
			{
				g_engine.store(nullptr);
				g_registered = false;
				g_masterRate = g_masterChannels = 0;
			}
			LeaveCriticalSection(&g_lock);
			if (gone)
				LOG(1, "[AudioTiming] the game's sound engine (XAudio2 0x%p) was released\n", self);
			return left;
		}

		bool PrologueMatches(const BYTE* at)
		{
			static const BYTE kPrologue[] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
			__try
			{
				return std::memcmp(at, kPrologue, sizeof(kPrologue)) == 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		// The calls into the engine, under SEH: a wrong guess about the object must not take the
		// game down with it. The caller holds g_lock (the engine cannot be released meanwhile).
		bool EngineLooksRight(void* engine)
		{
			__try
			{
				return engine && *static_cast<uintptr_t*>(engine) == g_vtable;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		bool SafeGetPerformanceData(void* engine, PerfData* out)
		{
			__try
			{
				reinterpret_cast<GetPerformanceData_t>((*static_cast<void***>(engine))[kVtGetPerformanceData])(engine, out);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}

		HRESULT SafeRegister(void* engine, bool on)
		{
			__try
			{
				void** vt = *static_cast<void***>(engine);
				if (on)
					return reinterpret_cast<RegisterCallbacks_t>(vt[kVtRegisterForCallbacks])(engine, &g_callback);
				reinterpret_cast<UnregisterCallbacks_t>(vt[kVtUnregisterForCallbacks])(engine, &g_callback);
				return S_OK;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return E_POINTER;
			}
		}

		int ReadInt(const int* p, int fallback)
		{
			if (!p)
				return fallback;
			__try
			{
				return *p;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return fallback;
			}
		}

		const char* ModeName(int mode)
		{
			switch (mode)
			{
			case GameMode_Arcade: return "Arcade";
			case GameMode_Story: return "Story";
			case GameMode_Versus: return "Versus";
			case GameMode_Training: return "Training";
			case GameMode_Tutorial: return "Tutorial";
			case GameMode_Challenge: return "Challenge";
			case GameMode_ReplayTheater: return "Replay";
			case GameMode_Online: return "Online";
			case GameMode_Abyss: return "Abyss";
			default: return "other";
			}
		}

		// ---- The log (game thread) --------------------------------------------------------

		struct Window
		{
			long long startQpc = 0;
			long frames = 0;
			long long worstFrame = 0;
			long framesOver20 = 0;
			long ticksAtStart = 0;
			bool inMatchAtStart = false;
			long passes = 0;
			long long worstGap = 0;
			long long worstPass = 0;
			unsigned long long audioCycles = 0;
			unsigned long long totalCycles = 0;
			bool havePerf = false;
			PerfData last = {};
			UINT32 maxLatency = 0;
			UINT32 maxActiveVoices = 0;
			UINT32 glitchesAtStart = 0;
			int anomalies = 0;
			int suppressed = 0;
		};

		struct State
		{
			bool on = false;
			long long lastFrameQpc = 0;
			long long lastSampleQpc = 0;
			Window w;
			void* engineSeen = nullptr;
			bool haveGlitchBase = false;
			UINT32 lastGlitches = 0;
			UINT32 lowestLatency = 0;
			bool latencyFlagged = false;
			long criticalSeen = 0;
		};
		State s;

		bool InMatch()
		{
			return ReadInt(g_gameVals.pGameState, -1) == GameState_InMatch;
		}

		void Anomaly(const char* fmt, double a, double b = 0, double c = 0)
		{
			if (s.w.anomalies >= kAnomaliesPerReport)
			{
				++s.w.suppressed;
				return;
			}
			++s.w.anomalies;
			char text[256];
			snprintf(text, sizeof(text), fmt, a, b, c);
			LOG(0, "[AudioTiming] ANOMALY: %s\n", text);
		}

		void StartWindow(long long now)
		{
			const UINT32 glitches = s.w.havePerf ? s.w.last.glitchesSinceEngineStarted : s.lastGlitches;
			s.w = Window();
			s.w.startQpc = now;
			s.w.ticksAtStart = g_ticks;
			s.w.inMatchAtStart = InMatch();
			s.w.glitchesAtStart = glitches;
		}

		double LatencyMs(UINT32 samples, UINT32 rate)
		{
			return rate ? samples * 1000.0 / rate : 0.0;
		}

		// Every kSampleMs: engine registration, performance data, the immediate anomalies.
		void Sample(long long now)
		{
			s.lastSampleQpc = now;

			PerfData pd = {};
			bool got = false;
			UINT32 rate = 0;
			void* engine = nullptr;
			bool justRegistered = false;
			EnterCriticalSection(&g_lock);
			engine = g_engine.load();
			if (engine && EngineLooksRight(engine))
			{
				if (!g_registered)
				{
					g_lastPassQpc.store(0);
					const HRESULT hr = SafeRegister(engine, true);
					g_registered = SUCCEEDED(hr);
					justRegistered = g_registered;
					if (!g_registered)
						LOG(0, "[AudioTiming] could not watch the sound engine's processing passes (0x%08lX)\n", (unsigned long)hr);
				}
				got = SafeGetPerformanceData(engine, &pd);
				rate = g_masterRate;
			}
			LeaveCriticalSection(&g_lock);

			if (engine != s.engineSeen)
			{
				s.engineSeen = engine;
				s.haveGlitchBase = false;
				s.lowestLatency = 0;
				s.latencyFlagged = false;
				if (engine)
				{
					LOG(0, "[AudioTiming] watching the game's sound engine (XAudio2 0x%p, %u Hz)\n", engine, rate);
				}
				else
					LOG(0, "[AudioTiming] the game's sound engine is not running (%s)\n", g_installNote);
			}
			if (justRegistered)
			{
				// Passes counted from here on: the window restarts so its rate is not diluted.
				g_passes.store(0);
				g_recentMaxGap.store(0);
				g_recentMaxPass.store(0);
				s.w.passes = 0;
				s.w.worstGap = s.w.worstPass = 0;
				StartWindow(now);
			}

			const long long gap = g_recentMaxGap.exchange(0);
			const long long pass = g_recentMaxPass.exchange(0);
			if (gap > s.w.worstGap) s.w.worstGap = gap;
			if (pass > s.w.worstPass) s.w.worstPass = pass;
			if (QpcMs(gap) >= kPassGapAnomalyMs)
				Anomaly("the sound engine did not run for %.1f ms (it runs every 10 ms)", QpcMs(gap));

			const long critical = g_criticalErrors.load();
			if (critical != s.criticalSeen)
			{
				s.criticalSeen = critical;
				LOG(0, "[AudioTiming] ANOMALY: XAudio2 critical error 0x%08lX (the output device was lost)\n", (unsigned long)g_lastCriticalError.load());
			}

			if (!got)
				return;

			if (!s.w.havePerf)
				s.w.glitchesAtStart = s.haveGlitchBase ? s.lastGlitches : pd.glitchesSinceEngineStarted;
			s.w.havePerf = true;
			s.w.last = pd;
			s.w.audioCycles += pd.audioCyclesSinceLastQuery;
			s.w.totalCycles += pd.totalCyclesSinceLastQuery;
			if (pd.currentLatencyInSamples > s.w.maxLatency) s.w.maxLatency = pd.currentLatencyInSamples;
			if (pd.activeSourceVoiceCount > s.w.maxActiveVoices) s.w.maxActiveVoices = pd.activeSourceVoiceCount;

			if (s.haveGlitchBase && pd.glitchesSinceEngineStarted > s.lastGlitches)
				Anomaly("the sound engine glitched %.0f time(s) in the last %.1f s (%.0f since it started)",
					double(pd.glitchesSinceEngineStarted - s.lastGlitches), kSampleMs / 1000.0, double(pd.glitchesSinceEngineStarted));
			s.lastGlitches = pd.glitchesSinceEngineStarted;
			s.haveGlitchBase = true;

			if (pd.currentLatencyInSamples && (!s.lowestLatency || pd.currentLatencyInSamples < s.lowestLatency))
				s.lowestLatency = pd.currentLatencyInSamples;
			if (rate && pd.currentLatencyInSamples)
			{
				const double ms = LatencyMs(pd.currentLatencyInSamples, rate);
				const double lowest = LatencyMs(s.lowestLatency, rate);
				const bool high = ms > kLatencyAnomalyMs || ms > lowest + kLatencyGrowthMs;
				if (high && !s.latencyFlagged)
					Anomaly("sound output latency %.1f ms (lowest seen %.1f ms)", ms, lowest);
				s.latencyFlagged = high;
			}
		}

		void Report(long long now)
		{
			Window& w = s.w;
			const double secs = QpcMs(now - w.startQpc) / 1000.0;
			if (secs <= 0.0)
				return;
			const long passes = g_passes.exchange(0);
			const long ticks = g_ticks - w.ticksAtStart;
			const bool inMatch = InMatch();
			const double fps = w.frames / secs;
			const double tps = ticks / secs;
			const double pps = passes / secs;

			char audio[384];
			void* engine = g_engine.load();
			UINT32 rate = 0;
			bool registered = false;
			EnterCriticalSection(&g_lock);
			rate = g_masterRate;
			registered = g_registered;
			LeaveCriticalSection(&g_lock);
			if (!engine)
				snprintf(audio, sizeof(audio), "sound engine not running (%s)", g_installNote);
			else
			{
				char passText[128];
				if (registered)
					snprintf(passText, sizeof(passText), "%ld passes (%.1f/s, want 100), worst gap %.1f ms, worst pass %.2f ms",
						passes, pps, QpcMs(w.worstGap), QpcMs(w.worstPass));
				else
					snprintf(passText, sizeof(passText), "passes not watched");
				if (w.havePerf)
				{
					const PerfData& p = w.last;
					const double cpu = w.totalCycles ? 100.0 * double(w.audioCycles) / double(w.totalCycles) : 0.0;
					snprintf(audio, sizeof(audio), "audio %s | latency %.1f ms (%u smp @%u Hz, max %.1f), glitches +%u (total %u), voices %u/%u (max %u), submix %u, CPU %.1f%%, mem %u KB",
						passText, LatencyMs(p.currentLatencyInSamples, rate), p.currentLatencyInSamples, rate, LatencyMs(w.maxLatency, rate),
						p.glitchesSinceEngineStarted >= w.glitchesAtStart ? p.glitchesSinceEngineStarted - w.glitchesAtStart : p.glitchesSinceEngineStarted,
						p.glitchesSinceEngineStarted,
						p.activeSourceVoiceCount, p.totalSourceVoiceCount, w.maxActiveVoices, p.activeSubmixVoiceCount,
						cpu, p.memoryUsageInBytes / 1024);
				}
				else
					snprintf(audio, sizeof(audio), "audio %s | no performance data", passText);
			}

			char bots[32] = "none";
			{
				int n = 0;
				char* out = bots;
				for (int b = 0; b < 2; ++b)
				{
					const int side = BotRuntime::DrivenSide(b);
					if (side < 0)
						continue;
					out += snprintf(out, sizeof(bots) - (out - bots), "%sP%d", n++ ? "+" : "", side + 1);
				}
			}

			const int mode = ReadInt(g_gameVals.pGameMode, -1);
			LOG(0, "[AudioTiming] %.1f s | video %ld frames (%.1f/s), worst %.1f ms, %ld over 20 ms | game %ld ticks (%.1f/s) | %s | %s (mode %d), state %d, match %d, bots %s%s\n",
				secs, w.frames, fps, QpcMs(w.worstFrame), w.framesOver20, ticks, tps, audio,
				ModeName(mode), mode, ReadInt(g_gameVals.pGameState, -1), ReadInt(g_gameVals.pMatchState, -1), bots,
				w.suppressed ? " | more anomalies not written" : "");

			// Rates need a whole window in the same situation.
			if (w.inMatchAtStart && inMatch && ticks > 0 && (tps < kTicksPerSecond * (1 - kRateTolerance) || tps > kTicksPerSecond * (1 + kRateTolerance)))
				Anomaly("the game ran %.1f ticks/s over the last %.1f s (60 expected)", tps, secs);
			if (engine && registered && secs > 1.0 && (pps < kPassesPerSecond * (1 - kRateTolerance) || pps > kPassesPerSecond * (1 + kRateTolerance)))
				Anomaly(pps < kPassesPerSecond ? "the sound engine ran %.1f passes/s over the last %.1f s (100 expected): it is falling behind real time"
					: "the sound engine ran %.1f passes/s over the last %.1f s (100 expected): faster than real time", pps, secs);
			if (w.suppressed)
				LOG(0, "[AudioTiming] (%d more anomalies in that window not written)\n", w.suppressed);

			StartWindow(now);
		}

		void TurnOn(long long now)
		{
			s = State();
			s.on = true;
			s.lastFrameQpc = now;
			g_passes.store(0);
			g_recentMaxGap.store(0);
			g_recentMaxPass.store(0);
			s.criticalSeen = g_criticalErrors.load();
			s.engineSeen = reinterpret_cast<void*>(1);   // forces the "watching" line on the first sample
			StartWindow(now);
			LOG(0, "[AudioTiming] on: a line every %lu s, and one at once for each anomaly (hooks: %s)\n", kReportMs / 1000, g_installNote);
			Sample(now);
		}

		void TurnOff()
		{
			s.on = false;
			if (g_lockReady)
			{
				EnterCriticalSection(&g_lock);
				void* engine = g_engine.load();
				if (g_registered && engine && EngineLooksRight(engine))
					SafeRegister(engine, false);
				g_registered = false;
				LeaveCriticalSection(&g_lock);
			}
			LOG(0, "[AudioTiming] off\n");
		}
	}

	void Install()
	{
		static bool done = false;
		if (done)
			return;
		done = true;

		InitializeCriticalSection(&g_lock);
		g_lockReady = true;
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		g_qpcFreq = f.QuadPart;

		// Keeps a reference for the whole process (AudioDeviceLossFix does too): the hooked copy
		// can never be unloaded and come back unhooked.
		HMODULE xa = LoadLibraryW(L"XAudio2_7.dll");
		if (!xa)
		{
			g_installNote = "XAudio2_7.dll not found";
			LOG(1, "[AudioTiming] XAudio2_7.dll not found: the sound engine cannot be watched\n");
			return;
		}
		const BYTE* base = reinterpret_cast<const BYTE*>(xa);
		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE ||
			nt->FileHeader.TimeDateStamp != kTimeStamp || nt->OptionalHeader.SizeOfImage != kImageSize)
		{
			g_installNote = "unknown XAudio2_7.dll build";
			LOG(1, "[AudioTiming] XAudio2_7.dll is not the known build: the sound engine cannot be watched\n");
			return;
		}
		BYTE* init = const_cast<BYTE*>(base) + kRvaInitialize;
		BYTE* master = const_cast<BYTE*>(base) + kRvaCreateMastering;
		BYTE* release = const_cast<BYTE*>(base) + kRvaRelease;
		if (!PrologueMatches(init) || !PrologueMatches(master) || !PrologueMatches(release))
		{
			g_installNote = "XAudio2_7.dll code differs";
			LOG(1, "[AudioTiming] XAudio2_7.dll code differs from the expected bytes: the sound engine cannot be watched\n");
			return;
		}
		g_vtable = reinterpret_cast<uintptr_t>(base) + kRvaVtable;
		// Release first: once Initialize can record an engine, its release must be seen too.
		g_origRelease = reinterpret_cast<Release_t>(DetourFunction(release, reinterpret_cast<PBYTE>(HookRelease)));
		if (!g_origRelease)
		{
			g_installNote = "hook failed";
			LOG(1, "[AudioTiming] could not hook XAudio2 Release: the sound engine cannot be watched\n");
			return;
		}
		g_origCreateMastering = reinterpret_cast<CreateMastering_t>(DetourFunction(master, reinterpret_cast<PBYTE>(HookCreateMastering)));
		g_origInitialize = reinterpret_cast<Initialize_t>(DetourFunction(init, reinterpret_cast<PBYTE>(HookInitialize)));
		g_installNote = g_origInitialize ? (g_origCreateMastering ? "ok" : "ok, no sample rate") : "hook failed";
		LOG(1, "[AudioTiming] XAudio2 engine watch %s\n", g_installNote);
	}

	void OnGameTick()
	{
		++g_ticks;
	}

	void OnRenderFrame()
	{
		if (!Settings::settingsIni.logAudioTiming)
		{
			if (s.on)
				TurnOff();
			return;
		}
		if (!g_lockReady)
		{
			// Install only runs at startup with the setting on (it hooks a system DLL).
			static bool told = false;
			if (!told)
			{
				told = true;
				LOG(0, "[AudioTiming] turned on during this session: restart the game for it to start logging\n");
			}
			return;
		}
		const long long now = Qpc();
		if (!s.on)
		{
			TurnOn(now);
			return;
		}

		const long long frame = now - s.lastFrameQpc;
		s.lastFrameQpc = now;
		++s.w.frames;
		if (frame > s.w.worstFrame) s.w.worstFrame = frame;
		const double frameMs = QpcMs(frame);
		if (frameMs > 20.0) ++s.w.framesOver20;
		if (frameMs >= kFrameHitchMs)
			Anomaly("a frame took %.1f ms (game state %.0f)", frameMs, double(ReadInt(g_gameVals.pGameState, -1)));

		if (QpcMs(now - s.lastSampleQpc) >= kSampleMs)
			Sample(now);
		if (QpcMs(now - s.w.startQpc) >= kReportMs)
			Report(now);
	}
}
