#include "JukeboxPlayer.h"

#include "Audio/BgmReplacementManager.h"
#include "Audio/MusicManager.h"
#include "Audio/PacFile.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"

#include <Windows.h>
#include <malloc.h>

#include <algorithm>
#include <set>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

namespace JukeboxPlayer
{
namespace
{
	// ---- The game's sound table and music calls (docs/Decompilation/Bgm.md) ------------------
	// Addresses are VAs of the Steam build; Va() rebases them.
	constexpr uintptr_t kSoundTable = 0x00EBFFF8;   // 17 x {u32 engineHandle, u32 valid}
	constexpr uintptr_t kSoundHolder = 0x00A23630;  // +4 bank array, +0x10 bank count
	constexpr uintptr_t kLoadBank = 0x004C0A70;     // cdecl(slot, void** fpacCells, count, reuse), returns 1
	constexpr uintptr_t kSetSlotVolume = 0x004BFF40;// cdecl(slot, pct, frames)
	constexpr uintptr_t kBgmPlayIndex = 0x004BF1A0; // cdecl(int* cue, int* outHandle, int* outCue, flags, volPct); stops slots 4 and 2 first
	constexpr uintptr_t kCssPlayIndex = 0x004BF2B0; // cdecl(int* cue, int* outHandle, int* outCue, volPct): slot 2, the resident CSS song
	constexpr uintptr_t kStopStreams = 0x004C0D80;  // cdecl(): stops slots 4 and 2
	constexpr uintptr_t kWaveBankDb = 0x00A5C1A8;   // 0x40 x {data ptr, IXACTWaveBank*, refcount} (WaveBankDb_Register 0x4517C0)
	constexpr int kMusicSlot = 4, kCssSlot = 2;
	constexpr unsigned kFlagRestart = 4;            // the cue starts again when it stops

	typedef int(__cdecl* LoadBank_t)(int, void**, int, int);
	typedef void(__cdecl* SetSlotVolume_t)(int, int, int);
	typedef int(__cdecl* PlayIndex_t)(int*, int*, int*, unsigned, int);
	typedef int(__cdecl* CssPlayIndex_t)(int*, int*, int*, int);
	typedef void(__cdecl* StopStreams_t)();

	uintptr_t Va(uintptr_t va)
	{
		char* base = GetBbcfBaseAdress();
		return base ? (uintptr_t)base + (va - 0x00400000) : 0;
	}

	// A live cue in one table slot, read without trusting anything (POD only: SEH).
	struct CueInfo
	{
		bool ok = false;
		unsigned handle = 0;
		void* bank = nullptr;
		void* soundBank = nullptr;   // bank+8: the IXACTSoundBank the bank was built with
		void* waveData = nullptr;    // the memory its first wave bank plays from (the file the bank was built on)
		void* cue = nullptr;         // the IXACT3Cue
		bool paused = false;         // paused by the Jukebox (XACT pause)
		unsigned flags = 0;
		int elapsed = 0, length = 0; // frames (elapsed: as heard, the paused time left out)
		int raw = 0;                 // the cue's own clock (frames ticked, paused ones too)
		char name[64] = {};
	};

	// ---- Starting a song part way in --------------------------------------------------------
	// IXACT3SoundBank::Prepare(cueIndex, flags, timeOffsetMs, ppCue) is vtable +0x0C; the game
	// always passes 0 (XactCue_Prepare 0x451700). To start the next song at X seconds, the
	// sound banks' vtable entry is wrapped once: the wrapper hands XACT the offset asked for,
	// for the next Prepare on the game thread only, and notes the cue it made. Only the first
	// play starts late: the cue's loop region brings it back to 0:00 like any other play.
	// The cue's clock in the game's record (cue+0x14) still counts from 0, so the offset is
	// added when that clock is read (ReadSlot).
	typedef long(__stdcall* SbPrepare_t)(void* self, unsigned short cue, unsigned long flags, unsigned long offsetMs, void** outCue);
	SbPrepare_t g_origPrepare = nullptr;
	void** g_prepareSlot = nullptr;
	unsigned long g_nextOffsetMs = 0;
	DWORD g_nextOffsetThread = 0;
	DWORD g_nextOffsetTick = 0;
	void* g_seekCue = nullptr;   // the cue that started late, and by how many frames
	int g_seekFrames = 0;
	double g_consumedSeconds = 0.0;   // the armed offset a Prepare used (DisarmStart)

	void ForgetAnchor(void* cue);   // WallRaw's

	long __stdcall HookedPrepare(void* self, unsigned short cue, unsigned long flags, unsigned long offsetMs, void** outCue)
	{
		bool mine = g_nextOffsetMs && GetCurrentThreadId() == g_nextOffsetThread && GetTickCount() - g_nextOffsetTick < 5000;
		const unsigned long use = mine ? g_nextOffsetMs : offsetMs;
		if (mine) g_nextOffsetMs = 0;
		if (mine) LOG(1, "[JukeboxPlayer] Prepare(cue %u) %lu ms in\n", (unsigned)cue, use);
		long hr = g_origPrepare(self, cue, flags, use, outCue);
		if (mine && hr < 0)
		{
			// The engine refuses a start time for some waves: never fail the play over it.
			LOG(1, "[JukeboxPlayer] the engine refused starting %lu ms in (0x%08lX): from 0:00\n", use, (unsigned long)hr);
			mine = false;
			hr = g_origPrepare(self, cue, flags, offsetMs, outCue);
		}
		// The engine reuses a stopped cue's memory: a cue made at the late-started one's address
		// is a new one, from 0:00.
		if (!mine && hr >= 0 && outCue && *outCue == g_seekCue)
			g_seekCue = nullptr;
		if (hr >= 0 && outCue && *outCue)
			ForgetAnchor(*outCue);
		if (mine && hr >= 0 && outCue && *outCue)
		{
			g_seekCue = *outCue;
			g_seekFrames = (int)(use * 60ull / 1000ull);
			g_consumedSeconds = use / 1000.0;
		}
		return hr;
	}

	// True when `p` lies inside XACT's engine DLL (xactengine3_7.dll).
	bool InXactEngine(const void* p)
	{
		HMODULE m = nullptr;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &m) || !m) return false;
		wchar_t name[MAX_PATH] = {};
		GetModuleFileNameW(m, name, MAX_PATH);
		_wcslwr_s(name);
		return wcsstr(name, L"xactengine") != nullptr;
	}

	bool WrapPrepare(void* soundBank)
	{
		if (g_prepareSlot) return true;
		if (!soundBank) return false;
		__try
		{
			void** vtable = *reinterpret_cast<void***>(soundBank);
			// Only an engine sound bank's: its vtable and its Prepare both in XACT's DLL.
			if (!InXactEngine(vtable) || !InXactEngine(vtable[3])) return false;
			DWORD old = 0;
			if (!VirtualProtect(&vtable[3], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
			g_origPrepare = reinterpret_cast<SbPrepare_t>(vtable[3]);
			vtable[3] = reinterpret_cast<void*>(&HookedPrepare);
			VirtualProtect(&vtable[3], sizeof(void*), old, &old);
			g_prepareSlot = &vtable[3];
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	double ClockMs()
	{
		static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
	}

	// The next CD's start: where it should be at a given moment (joining someone part way in).
	struct Join { bool valid = false; double seconds = 0.0, atMs = 0.0; };
	Join g_join;
	bool g_joinOnRestore = false;   // the screen's own song, put back, joins too (ReloadScreenSongAt)

	// The Jukebox's pause. The cue's own clock (cue+0x14) counts frames ticked, paused or not,
	// so the time heard is that less the frames spent paused.
	struct PauseClock
	{
		void* cue = nullptr;   // the cue the numbers below are for
		bool paused = false;
		int pausedAt = 0;      // its raw clock when paused
		int offset = 0;        // frames spent paused before that
	};
	PauseClock g_clock;

	// The cue's clock counts game frames, and after a stall (the last of a match's loading) the
	// game runs frames back to back to catch up: 190 ms of stall became 15 frames in 60 ms, so a
	// song started just before one read ~0.2 s further on than it was heard (2026-12-15, music
	// sharing: listeners joined that much early). The sound plays in real time, so each live
	// cue's clock is taken once, when first seen, and from then on advanced by the wall clock.
	struct WallAnchor { void* cue; int raw; double ms; int last; };   // last: the frame clock last read
	WallAnchor g_anchors[8] = {};
	int g_nextAnchor = 0;

	int WallRaw(void* cue, int raw)
	{
		const double now = ClockMs();
		for (WallAnchor& a : g_anchors)
		{
			if (a.cue != cue) continue;
			// A new cue at the same address: its frame clock starts over.
			if (raw < a.last) { a.raw = raw; a.ms = now; a.last = raw; return raw; }
			a.last = raw;
			return a.raw + (int)((now - a.ms) * 60.0 / 1000.0);
		}
		g_anchors[g_nextAnchor] = { cue, raw, now, raw };
		g_nextAnchor = (g_nextAnchor + 1) % 8;
		return raw;
	}

	void ForgetAnchor(void* cue)
	{
		for (WallAnchor& a : g_anchors)
			if (a.cue == cue) a.cue = nullptr;
	}

	bool ReadSlot(int slot, CueInfo& out, bool needLiveCue)
	{
		__try
		{
			const unsigned* table = reinterpret_cast<const unsigned*>(Va(kSoundTable));
			if (!table || !table[slot * 2 + 1]) return false;
			const unsigned handle = table[slot * 2];
			const uintptr_t holder = Va(kSoundHolder);
			unsigned char** banks = *reinterpret_cast<unsigned char***>(holder + 4);
			const unsigned count = *reinterpret_cast<unsigned*>(holder + 0x10);
			if (!banks || handle >= count) return false;
			unsigned char* bank = banks[handle];
			if (!bank) return false;
			out.handle = handle;
			out.bank = bank;
			out.soundBank = *reinterpret_cast<void**>(bank + 8);
			// Wave banks: count at +0x8C, WaveBankDb indices at +0x4C (XactBank_AddWaveBank 0x450DD0).
			const unsigned waves = *reinterpret_cast<unsigned*>(bank + 0x8C);
			if (waves > 0 && waves <= 16)
			{
				const unsigned db = *reinterpret_cast<unsigned*>(bank + 0x4C);
				if (db < 0x40)
					out.waveData = *reinterpret_cast<void**>(Va(kWaveBankDb) + db * 12);
			}
			const unsigned n = *reinterpret_cast<unsigned*>(bank + 4);
			unsigned char* cues = *reinterpret_cast<unsigned char**>(bank + 0x90);
			for (unsigned i = 0; cues && i < n && i < 64; ++i)
			{
				unsigned char* cue = cues + i * 0x98;
				void* xactCue = *reinterpret_cast<void**>(cue + 4);
				if (xactCue == nullptr) continue;
				// Playing, the way the game asks (XactBank_IsAnyPlaying 0x4512E0: IXACT3Cue
				// vtable +8 GetState == 8). A stopped cue keeps its record (the resident CSS
				// song's does all session), so a filled record alone is not "playing".
				typedef long(__stdcall* GetState_t)(void*, unsigned long*);
				unsigned long state = 0;
				reinterpret_cast<GetState_t>((*reinterpret_cast<void***>(xactCue))[2])(xactCue, &state);
				// 8 PLAYING; paused it reads PLAYING | PAUSED (0x40), never STOPPING/STOPPED.
				const bool paused = (state & 0x40) != 0 && (state & 0x30) == 0;
				if (state != 8 && !paused) continue;
				out.cue = xactCue;
				out.paused = paused;
				out.length = *reinterpret_cast<int*>(cue + 0x10);
				out.elapsed = *reinterpret_cast<int*>(cue + 0x14);
				if (xactCue == g_seekCue) out.elapsed += g_seekFrames;   // it started part way in
				out.elapsed = WallRaw(xactCue, out.elapsed);
				out.raw = out.elapsed;
				if (g_clock.cue == xactCue)
					out.elapsed = g_clock.paused ? g_clock.pausedAt - g_clock.offset : out.elapsed - g_clock.offset;
				out.flags = *reinterpret_cast<unsigned*>(cue + 0x44);
				memcpy(out.name, cue + 0x58, 63);
				out.name[63] = 0;
				out.ok = true;
				return true;
			}
			out.ok = !needLiveCue;
			return out.ok;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	// The bank plays from memory inside [data, data + size): it was built on that buffer. The
	// only sure test: a bank the game builds later can land on the same handle and even the
	// same heap addresses as ours (character select -> main menu did, 2026-12-14: the Jukebox
	// went on showing Oriental Flower over the menu's Rebellion III), but never in our buffer.
	bool BankUsesBuffer(void* bank, const void* data, size_t size)
	{
		if (!bank || !data || !size) return false;
		__try
		{
			const unsigned char* b = static_cast<const unsigned char*>(bank);
			const unsigned waves = *reinterpret_cast<const unsigned*>(b + 0x8C);
			for (unsigned i = 0; i < waves && i < 16; ++i)
			{
				const unsigned db = *reinterpret_cast<const unsigned*>(b + 0x4C + i * 4);
				if (db >= 0x40) continue;
				const unsigned char* p = *reinterpret_cast<const unsigned char* const*>(Va(kWaveBankDb) + db * 12);
				if (p >= static_cast<const unsigned char*>(data) && p < static_cast<const unsigned char*>(data) + size)
					return true;
			}
			return false;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	unsigned g_playFail = 0;
	void* g_playFailAt = nullptr;
	int PlayFilter(EXCEPTION_POINTERS* e)
	{
		g_playFail = e->ExceptionRecord->ExceptionCode;
		g_playFailAt = e->ExceptionRecord->ExceptionAddress;
		return EXCEPTION_EXECUTE_HANDLER;
	}   // why the last CallLoadAndPlay failed: 1 LoadBank, 2 PlayIndex, else an exception code
	bool CallLoadAndPlay(void* buffer, int reuse, unsigned flags)
	{
		g_playFail = 0;
		__try
		{
			void* cell = buffer;
			if (!reinterpret_cast<LoadBank_t>(Va(kLoadBank))(kMusicSlot, &cell, 1, reuse))
			{
				g_playFail = 1;
				return false;
			}
			reinterpret_cast<SetSlotVolume_t>(Va(kSetSlotVolume))(kMusicSlot, 100, 0);
			int index = 0, handle = 0, cue = 0;
			if (reinterpret_cast<PlayIndex_t>(Va(kBgmPlayIndex))(&index, &handle, &cue, flags, 100) != 0) return true;
			g_playFail = 2;
			return false;
		}
		__except (PlayFilter(GetExceptionInformation()))
		{
			return false;
		}
	}

	void CallCssSong()
	{
		__try
		{
			reinterpret_cast<StopStreams_t>(Va(kStopStreams))();
			int index = 0, handle = 0, cue = 0;
			reinterpret_cast<CssPlayIndex_t>(Va(kCssPlayIndex))(&index, &handle, &cue, 100);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}

	// IXACT3Cue::Pause (vtable +0x20, after GetVariable): a real pause, unlike the game's own
	// (XactBank_SetPaused only mutes, the song runs on underneath).
	bool CallCuePause(void* cue, bool pause)
	{
		__try
		{
			typedef long(__stdcall* Pause_t)(void*, int);
			return reinterpret_cast<Pause_t>((*reinterpret_cast<void***>(cue))[8])(cue, pause ? 1 : 0) >= 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	void CallStopStreams()
	{
		__try { reinterpret_cast<StopStreams_t>(Va(kStopStreams))(); }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}

	struct Bytes
	{
		const unsigned char* p;
		size_t n;
		size_t size() const { return n; }
		const unsigned char* data() const { return p; }
	};

	unsigned Rd(const Bytes& b, size_t off)
	{
		if (off + 4 > b.size()) return 0;
		unsigned v;
		memcpy(&v, b.data() + off, 4);
		return v;
	}

	// The song's length from its wave bank (entry 0: duration in samples, rate), 0 if unknown.
	double PacSeconds(const Bytes& pac)
	{
		if (pac.size() < 0x20 || memcmp(pac.data(), "FPAC", 4) != 0) return 0.0;
		const unsigned dataStart = Rd(pac, 0x04), count = Rd(pac, 0x0C), nameField = Rd(pac, 0x14);
		if (dataStart < 0x20 || dataStart > pac.size() || count < 1 || count > 8 || nameField < 4 || nameField > 256) return 0.0;
		const unsigned stride = (dataStart - 0x20) / count;
		for (unsigned i = 0; i < count; ++i)
		{
			const size_t e = 0x20 + (size_t)i * stride;
			if (e + nameField + 12 > pac.size()) return 0.0;
			const size_t nl = strnlen((const char*)pac.data() + e, nameField);
			if (nl < 4 || _strnicmp((const char*)pac.data() + e + nl - 4, ".xwb", 4) != 0) continue;
			const size_t o = (size_t)dataStart + Rd(pac, e + nameField + 4);
			if (o + 0x34 > pac.size() || memcmp(pac.data() + o, "WBND", 4) != 0) return 0.0;
			const size_t meta = o + Rd(pac, o + 0x14);
			const unsigned d0 = Rd(pac, meta), mini = Rd(pac, meta + 4);
			const unsigned rate = (mini >> 5) & 0x3FFFF;
			return rate ? (double)(d0 >> 4) / rate : 0.0;
		}
		return 0.0;
	}

	// XACT finds a sound bank's audio by the NAME of its wave bank, across every wave bank the
	// engine holds. Character select's song stays loaded all session (slot 2) with a wave bank
	// named "201_charaselect", so any other "201_charaselect" .pac the Jukebox loaded there (a
	// replacement made on the screen, a Random pick, the game's own Next force as a CD) played
	// that resident song's audio instead: Devils Never Cry whatever was picked (Kam,
	// 2026-12-14). Each load gets a wave bank name of its own: the wave bank's (BANKDATA +8)
	// and the sound bank's reference to it (its wave bank name table), whose CRC is then
	// recomputed (CRC-16/X-25 over the sound bank from +0x12, stored at +8). Cue names stay.
	uint16_t XsbCrc(const unsigned char* p, size_t n)
	{
		uint16_t crc = 0xFFFF;
		for (size_t i = 0; i < n; ++i)
		{
			crc ^= p[i];
			for (int b = 0; b < 8; ++b)
				crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
		}
		return (uint16_t)(crc ^ 0xFFFF);
	}

	void MakeWaveBankNamesUnique(unsigned char* pac, size_t size)
	{
		static volatile long s_serial = 0;
		const Bytes b{ pac, size };
		if (size < 0x20 || memcmp(pac, "FPAC", 4) != 0) return;
		const unsigned dataStart = Rd(b, 0x04), count = Rd(b, 0x0C), nameField = Rd(b, 0x14);
		if (dataStart < 0x20 || dataStart > size || count < 1 || count > 8 || nameField < 4 || nameField > 256) return;
		const unsigned stride = (dataStart - 0x20) / count;
		struct Part { size_t off, len; bool xwb; };
		std::vector<Part> parts;
		for (unsigned i = 0; i < count; ++i)
		{
			const size_t e = 0x20 + (size_t)i * stride;
			if (e + nameField + 12 > size) return;
			const size_t nl = strnlen((const char*)pac + e, nameField);
			if (nl < 4) continue;
			const bool xwb = _strnicmp((const char*)pac + e + nl - 4, ".xwb", 4) == 0;
			const bool xsb = _strnicmp((const char*)pac + e + nl - 4, ".xsb", 4) == 0;
			if (!xwb && !xsb) continue;
			const size_t off = (size_t)dataStart + Rd(b, e + nameField + 4), len = Rd(b, e + nameField + 8);
			if (off + len > size) return;
			parts.push_back({ off, len, xwb });
		}
		char suffix[16];
		sprintf_s(suffix, "~jb%lx", (unsigned long)InterlockedIncrement(&s_serial));
		for (const Part& w : parts)
		{
			if (!w.xwb || w.len < 0x60 || memcmp(pac + w.off, "WBND", 4) != 0) continue;
			const size_t bankData = w.off + Rd(b, w.off + 0x0C);
			if (bankData + 8 + 64 > w.off + w.len) continue;
			char* name = (char*)pac + bankData + 8;
			char old[64];
			memcpy(old, name, 64);
			old[63] = 0;
			if (!old[0]) continue;
			std::string fresh = std::string(old).substr(0, 63 - strlen(suffix)) + suffix;
			for (const Part& s : parts)
			{
				if (s.xwb || s.len < 0x4A + 64 || memcmp(pac + s.off, "SDBK", 4) != 0) continue;
				unsigned char* x = pac + s.off;
				const unsigned banks = x[0x1B];
				const size_t table = Rd(b, s.off + 0x3A);
				bool changed = false;
				for (unsigned k = 0; k < banks && table + (k + 1) * 64 <= s.len; ++k)
				{
					char* ref = (char*)x + table + k * 64;
					if (strncmp(ref, old, 64) == 0)
					{
						memset(ref, 0, 64);
						memcpy(ref, fresh.c_str(), fresh.size());
						changed = true;
					}
				}
				if (changed)
				{
					const uint16_t crc = XsbCrc(x + 0x12, s.len - 0x12);
					memcpy(x + 8, &crc, 2);
				}
			}
			memset(name, 0, 64);
			memcpy(name, fresh.c_str(), fresh.size());
		}
	}

	// ---- Buffers the game's banks read in place -----------------------------------------------
	// One per bank we built; freed once that bank is gone (its handle no longer in slot 4, or
	// rebuilt from another sound bank).
	struct Owned
	{
		void* data = nullptr;
		size_t size = 0;
		unsigned handle = 0;
		void* soundBank = nullptr;
	};
	std::vector<Owned> g_owned;

	bool StillUsed(const Owned& o)
	{
		CueInfo now;
		return ReadSlot(kMusicSlot, now, false) && now.handle == o.handle && BankUsesBuffer(now.bank, o.data, o.size);
	}

	// Frees every buffer no bank can be reading any more. Only the buffer loaded last into slot
	// 4 can be: a later LoadBank on the same handle destroyed the bank built on an earlier one,
	// and a scene unload (slot 4 empty, or another handle there) destroyed them all.
	void* g_live = nullptr;   // the buffer last loaded into slot 4 (ours or the screen's song put back)
	// The engine's wave bank list still holds one in [data, data + size): XACT keeps a wave bank
	// it was given until the game releases it from that list, whatever happened to the sound
	// bank. Freed under it, the next bank XACT builds walks its wave banks (it binds them by
	// name) into freed memory: an access violation in xactengine (2026-12-15, a song played on
	// the title screen, the screen changing, the next song).
	bool DbUsesBuffer(const void* data, size_t size)
	{
		__try
		{
			const unsigned char* db = reinterpret_cast<const unsigned char*>(Va(kWaveBankDb));
			for (int i = 0; db && i < 0x40; ++i)
			{
				const unsigned char* p = *reinterpret_cast<const unsigned char* const*>(db + i * 12);
				void* wb = *reinterpret_cast<void* const*>(db + i * 12 + 4);
				if (wb && p >= static_cast<const unsigned char*>(data) && p < static_cast<const unsigned char*>(data) + size)
					return true;
			}
			return false;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return true;   // cannot tell: keep it
		}
	}

	// Every bank the engine holds that was built on [data, data + size), and so plays from it.
	// Stops their live cues when `stop` (IXACT3Cue::Stop, vtable +4, immediate), and says
	// whether there was any.
	bool BanksOnBuffer(const void* data, size_t size, bool stop)
	{
		bool any = false;
		__try
		{
			const uintptr_t holder = Va(kSoundHolder);
			unsigned char** banks = *reinterpret_cast<unsigned char***>(holder + 4);
			const unsigned count = *reinterpret_cast<unsigned*>(holder + 0x10);
			for (unsigned h = 0; banks && h < count && h < 64; ++h)
			{
				unsigned char* bank = banks[h];
				if (!bank || !BankUsesBuffer(bank, data, size)) continue;
				any = true;
				if (!stop) continue;
				const unsigned n = *reinterpret_cast<unsigned*>(bank + 4);
				unsigned char* cues = *reinterpret_cast<unsigned char**>(bank + 0x90);
				for (unsigned i = 0; cues && i < n && i < 64; ++i)
				{
					void* xactCue = *reinterpret_cast<void**>(cues + i * 0x98 + 4);
					if (!xactCue) continue;
					typedef long(__stdcall* Stop_t)(void*, unsigned long);
					reinterpret_cast<Stop_t>((*reinterpret_cast<void***>(xactCue))[1])(xactCue, 1);
				}
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return true;
		}
		return any;
	}

	void FreeUnused()
	{
		CueInfo now;
		const bool valid = ReadSlot(kMusicSlot, now, false);
		for (auto it = g_owned.begin(); it != g_owned.end(); )
		{
			const bool inUse = (valid && it->handle == now.handle && it->data == g_live && BankUsesBuffer(now.bank, it->data, it->size)) ||
				DbUsesBuffer(it->data, it->size) || BanksOnBuffer(it->data, it->size, false);
			if (!inUse)
			{
				if (it->data == g_live) g_live = nullptr;
				_aligned_free(it->data);
				it = g_owned.erase(it);
			}
			else
				++it;
		}
	}

	// ---- Loading (background) ------------------------------------------------------------------
	struct Loaded
	{
		bool ok = false;
		std::string error;
		void* data = nullptr;   // the FPAC, 4 KB aligned, owned until handed over
		size_t size = 0;
		double seconds = 0.0;
	};
	struct Pending
	{
		std::mutex lock;
		std::shared_ptr<Loaded> result;
		bool done = false;
		bool cancelled = false;   // a newer load took over: the result is freed, never used
	};

	// The largest music .pac taken (a ten-minute PCM song is ~110 MB).
	constexpr unsigned long long kMaxPacBytes = 160ull * 1024 * 1024;

	// Reads the .pac straight into the one buffer the bank will use (no second copy: these can
	// be tens of MB in a 32-bit game). Never throws.
	std::shared_ptr<Loaded> Load(const std::string& path)
	{
		std::shared_ptr<Loaded> out;
		try
		{
			out = std::make_shared<Loaded>();
			HANDLE f = CreateFileW(utf8_to_utf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
			if (f == INVALID_HANDLE_VALUE) { out->error = "cannot open " + path; return out; }
			LARGE_INTEGER size = {};
			GetFileSizeEx(f, &size);
			if (size.QuadPart < 0x20 || (unsigned long long)size.QuadPart > kMaxPacBytes)
			{
				CloseHandle(f);
				out->error = "not a music .pac (or too large)";
				return out;
			}
			const DWORD bytes = (DWORD)size.QuadPart;
			void* data = _aligned_malloc(bytes, 4096);
			if (!data) { CloseHandle(f); out->error = "not enough memory for this song right now"; return out; }
			DWORD read = 0;
			const BOOL ok = ReadFile(f, data, bytes, &read, nullptr);
			CloseHandle(f);
			if (!ok || read != bytes) { _aligned_free(data); out->error = "cannot read " + path; return out; }
			if (memcmp(data, "FPAC", 4) != 0)
			{
				// A compressed .pac (DFASFPAC): inflate it, then one aligned copy.
				_aligned_free(data);
				std::vector<unsigned char> pac;
				std::string err;
				if (!PacFile::Read(path, pac, &err) || pac.size() < 0x20 || memcmp(pac.data(), "FPAC", 4) != 0 || pac.size() > kMaxPacBytes)
				{
					out->error = err.empty() ? "not a music .pac" : err;
					return out;
				}
				data = _aligned_malloc(pac.size(), 4096);
				if (!data) { out->error = "not enough memory for this song right now"; return out; }
				memcpy(data, pac.data(), pac.size());
				out->size = pac.size();
				MakeWaveBankNamesUnique((unsigned char*)data, pac.size());
				out->seconds = PacSeconds(Bytes{ (const unsigned char*)data, pac.size() });
			}
			else
			{
				out->seconds = PacSeconds(Bytes{ (const unsigned char*)data, bytes });
				out->size = bytes;
				MakeWaveBankNamesUnique((unsigned char*)data, bytes);
			}
			out->data = data;
			out->ok = true;
		}
		catch (...)
		{
			if (!out) return std::make_shared<Loaded>();
			if (out->data) { _aligned_free(out->data); out->data = nullptr; }
			out->ok = false;
			out->error = "not enough memory for this song right now";
		}
		return out;
	}

	// ---- State (game thread) -------------------------------------------------------------------
	std::vector<Source> g_queue;
	std::vector<int> g_order;
	int g_step = -1;
	bool g_loop = true;
	Source g_current;                 // what plays (or loads)
	std::shared_ptr<Pending> g_pending;
	bool g_loading = false;
	bool g_restoring = false;         // the pending load is the screen's own song, put back
	unsigned g_restoreFlags = 0;
	double g_seconds = 0.0;           // the current CD's length
	Owned g_mine;                     // the bank playing our CD (data == nullptr: none)
	std::string g_error;

	// The screen's song as the Jukebox last loaded it itself (a replacement made or removed on
	// this screen), so a second change compares against that rather than what the game loaded.
	// The bank's identity is its sound bank and the memory it plays from, and its cue's clock:
	// the game can build a screen's new bank at the very addresses of the last one (the same
	// file read again lands where it was), but its song then starts from 0 again.
	// `stamp`: when the file was written, as loaded. Every replacement of one song is built
	// under the same file name, so a new CD in its place only shows in the stamp.
	struct ScreenLoad { std::string cue, file; void* soundBank = nullptr; void* waveData = nullptr; int elapsed = 0; unsigned long long stamp = 0; };

	unsigned long long FileStamp(const std::string& relNoExt)
	{
		WIN32_FILE_ATTRIBUTE_DATA fa = {};
		if (!GetFileAttributesExW(utf8_to_utf16(GamePath("data/Sound/BGM/" + relNoExt + ".pac")).c_str(), GetFileExInfoStandard, &fa))
			return 0;
		return ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
	}
	ScreenLoad g_screenLoad;
	unsigned g_screenSerial = 0;   // +1 each time a screen's own song is seen loaded (ScreenSongSerial)
	unsigned g_residentSerial = 0; // +1 each time character select's resident song starts again
	// What character select's resident song (slot 2) was loaded from: noted once at boot, as the
	// game loads it then and never again.
	struct Resident { bool known = false; std::string cue, file; unsigned long long stamp = 0; };
	Resident g_resident;

	bool SameBank(const ScreenLoad& s, const CueInfo& c)
	{
		return s.soundBank && s.soundBank == c.soundBank && s.waveData == c.waveData && _stricmp(s.cue.c_str(), c.name) == 0;
	}

	// The replacement for this game song is being rebuilt (its entry points at the shipped file
	// meanwhile): not the moment to decide what the screen should play.
	bool Rebuilding(const std::string& cue)
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		for (const BgmReplaceableTrack& t : brm.GetTracks())
			if (_stricmp(t.baseName.c_str(), cue.c_str()) == 0)
				return brm.GetState(t.tableIndex) == BgmReplacementState::Converting;
		return false;
	}
	constexpr const char* kVsCue = "250_vsinfo";   // the versus / loading screen's song (table 84)

	// The screen's own song, from before the Jukebox took the music over.
	struct Saved { bool valid = false; bool css = false; std::string cue; unsigned flags = 0; };
	Saved g_saved;

	bool OursAlive()
	{
		return g_mine.data && StillUsed(g_mine);
	}

	void CancelPending()
	{
		if (!g_pending) return;
		// Held here until the lock is released: when the reading thread has finished, this was
		// the last reference, and resetting it under the lock destroyed the mutex being held
		// (unlocking it then aborted the game: 2026-12-15, a Debug build, DropPreload).
		const std::shared_ptr<Pending> keep = g_pending;
		g_pending.reset();
		std::lock_guard<std::mutex> g(keep->lock);
		keep->cancelled = true;
		if (keep->done && keep->result && keep->result->data)
		{
			_aligned_free(keep->result->data);
			keep->result->data = nullptr;
		}
	}

	// A read of `path` on a thread of its own; null if no thread could be started.
	std::shared_ptr<Pending> Spawn(const std::string& path)
	{
		auto pending = std::make_shared<Pending>();
		try
		{
			std::thread([pending, path]() {
				std::shared_ptr<Loaded> r = Load(path);
				std::lock_guard<std::mutex> g(pending->lock);
				if (pending->cancelled)
				{
					if (r && r->data) _aligned_free(r->data);
					return;
				}
				pending->result = r;
				pending->done = true;
			}).detach();
		}
		catch (...)
		{
			return nullptr;
		}
		return pending;
	}

	// A .pac read ahead (music sharing: starting a song together means it must start at once).
	struct Preloaded { std::string path; std::shared_ptr<Pending> pending; DWORD tick = 0; };
	Preloaded g_pre;

	void DropPreload()
	{
		const std::shared_ptr<Pending> keep = g_pre.pending;   // past the lock (CancelPending says why)
		g_pre = Preloaded();
		if (!keep) return;
		std::lock_guard<std::mutex> g(keep->lock);
		keep->cancelled = true;
		if (keep->done && keep->result && keep->result->data)
		{
			_aligned_free(keep->result->data);
			keep->result->data = nullptr;
		}
	}

	// A load ready to play, waiting for the screen to start its music (HandOver): played or
	// dropped by Update.
	std::shared_ptr<Loaded> g_held;
	DWORD g_heldTick = 0;
	void DropHeld()
	{
		if (g_held && g_held->data) _aligned_free(g_held->data);
		g_held.reset();
	}

	void StartLoading(const std::string& path)
	{
		DropHeld();
		CancelPending();
		g_loading = true;
		g_error.clear();
		// Read ahead already (or still reading): that read is this load.
		if (g_pre.pending && _stricmp(g_pre.path.c_str(), path.c_str()) == 0)
		{
			g_pending = g_pre.pending;
			g_pre = Preloaded();
			return;
		}
		g_pending = Spawn(path);
		if (!g_pending)
		{
			g_loading = false;
			g_error = "could not start loading";
		}
	}

	void HandOver(const std::shared_ptr<Loaded>& r);

	// A load that has finished: built and played now.
	void TakeLoaded()
	{
		if (!g_loading || !g_pending) return;
		std::shared_ptr<Loaded> result;
		{
			std::lock_guard<std::mutex> g(g_pending->lock);
			if (g_pending->done) result = g_pending->result;
		}
		if (result)
		{
			g_pending.reset();
			g_loading = false;
			HandOver(result);
			g_restoring = false;
		}
	}

	void LoadCurrent()
	{
		g_restoring = false;
		StartLoading(g_current.pacPath);
	}

	bool g_shuffled = false;
	std::vector<int> g_nextOrder;   // a shuffled queue's next pass, drawn ahead (so it can be told ahead)
	std::set<int> g_once;           // queue entries played once (InsertNext), then dropped from the order

	void StripOnce(std::vector<int>& order)
	{
		order.erase(std::remove_if(order.begin(), order.end(), [](int i) { return g_once.count(i) != 0; }), order.end());
	}

	// After moving on from `prevIdx` (a queue index): a one-shot entry leaves the order.
	void DropOnce(int prevIdx)
	{
		if (!g_once.count(prevIdx)) return;
		g_once.erase(prevIdx);
		auto it = std::find(g_order.begin(), g_order.end(), prevIdx);
		if (it != g_order.end())
		{
			const int pos = (int)(it - g_order.begin());
			if (pos != g_step)
			{
				g_order.erase(it);
				if (pos < g_step) --g_step;
			}
		}
		g_nextOrder.clear();
		// None left: the queue is what it was (one-shot entries are always at its end), so a
		// single CD goes back to repeating by itself.
		if (g_once.empty() && !g_order.empty())
		{
			const int top = *std::max_element(g_order.begin(), g_order.end());
			if (top + 1 < (int)g_queue.size()) g_queue.resize(top + 1);
		}
	}

	void BuildOrder(int start, Order order)
	{
		g_once.clear();
		g_nextOrder.clear();
		g_shuffled = order == Order::Shuffle;
		g_order.clear();
		for (int i = 0; i < (int)g_queue.size(); ++i) g_order.push_back(i);
		if (order == Order::Shuffle && g_order.size() > 1)
		{
			static std::mt19937 rng(GetTickCount());
			std::shuffle(g_order.begin(), g_order.end(), rng);
			if (start >= 0)
				std::iter_swap(g_order.begin(), std::find(g_order.begin(), g_order.end(), start));
		}
		else if (start > 0 && start < (int)g_order.size())
			std::rotate(g_order.begin(), g_order.begin() + start, g_order.end());
		g_step = 0;
	}

	void PlayStep()
	{
		g_current = g_queue[g_order[g_step]];
		LoadCurrent();
	}

	// Every CD has played: a shuffled queue is shuffled again (not opening on the last one).
	const std::vector<int>& NextPassOrder()
	{
		if (g_nextOrder.empty())
		{
			g_nextOrder = g_order;
			if (g_shuffled && g_order.size() > 1)
			{
				const int last = g_order.back();
				static std::mt19937 rng(GetTickCount() ^ 0x9e3779b9u);
				std::shuffle(g_nextOrder.begin(), g_nextOrder.end(), rng);
				if (g_nextOrder[0] == last) std::swap(g_nextOrder[0], g_nextOrder.back());
			}
			StripOnce(g_nextOrder);
			if (g_nextOrder.empty()) g_nextOrder = g_order;
		}
		return g_nextOrder;
	}

	void NewPass()
	{
		if (!g_shuffled || g_order.size() < 2) { g_step = 0; g_nextOrder.clear(); return; }
		g_order = NextPassOrder();
		g_nextOrder.clear();
		g_step = 0;
	}

	void Advance()
	{
		if (g_queue.empty()) return;
		const int prevIdx = g_step >= 0 && g_step < (int)g_order.size() ? g_order[g_step] : -1;
		if (g_step + 1 < (int)g_order.size()) ++g_step;
		else if (g_loop) NewPass();
		DropOnce(prevIdx);
		PlayStep();
		TakeLoaded();   // read ahead (the last seconds of the song before): it starts this frame
	}

	// Remembers the screen's own song before the first take-over on this screen.
	void SaveScreenSong()
	{
		if (OursAlive()) return;   // already ours: the saved song is still the screen's
		g_saved = Saved();
		CueInfo c;
		if (ReadSlot(kMusicSlot, c, true))
		{
			g_saved.valid = true;
			g_saved.cue = c.name;
			g_saved.flags = c.flags;
		}
		else if (ReadSlot(kCssSlot, c, true))
		{
			g_saved.valid = true;
			g_saved.css = true;
			g_saved.cue = c.name;
		}
	}

	// A load finished: build the bank in slot 4 and play it.
	void HandOver(const std::shared_ptr<Loaded>& r)
	{
		if (!r->ok)
		{
			g_error = r->error;
			LOG(1, "[JukeboxPlayer] cannot play %s: %s\n", g_restoring ? g_saved.cue.c_str() : g_current.title.c_str(), g_error.c_str());
			if (!g_restoring && g_queue.size() > 1) Advance();
			else if (!g_restoring) { g_queue.clear(); g_current = Source(); }
			return;
		}
		if (GetMusicManager().IsInMatch())
		{
			_aligned_free(r->data);   // a match started meanwhile: MusicManager plays there
			return;
		}
		CueInfo slot4;
		const bool slotValid = ReadSlot(kMusicSlot, slot4, false);
		// No scene music bank to rebuild, and not character select (whose song is the resident
		// slot 2): between two scenes. A bank made now gets a new handle below the next scene's
		// resource mark, which no scene unload ever frees: it stays for the whole session and
		// shifts every bank after it (MusicManager's match song lands in the wrong one: two
		// songs at once, 2026-12-15). Held until the scene has started its own song.
		CueInfo css;
		if (!g_restoring && !slotValid && !ReadSlot(kCssSlot, css, true))
		{
			if (g_held != r)
			{
				LOG(1, "[JukeboxPlayer] %s waits for the screen to start its music\n", g_current.title.c_str());
				DropHeld();
				g_held = r;
				g_heldTick = GetTickCount();
			}
			return;
		}
		if (!g_restoring)
			SaveScreenSong();
		// reuse 1 rebuilds slot 4's bank in place (the gallery's way); never with slot 4 empty,
		// where the game would rebuild handle 0, its system sound bank.
		const int reuse = slotValid ? 1 : 0;
		double joinAt = 0.0;
		if ((!g_restoring || g_joinOnRestore) && g_join.valid && ClockMs() - g_join.atMs < 15000.0)
		{
			// Where the song is now on the side being joined: where it was then, plus the time since.
			joinAt = g_join.seconds + (ClockMs() - g_join.atMs) / 1000.0;
			if (r->seconds > 1.0) joinAt = std::fmod(joinAt, r->seconds);
			if (joinAt < 0.05 || !StartNextAt(joinAt)) joinAt = 0.0;   // three frames: anything later is heard
		}
		g_join = Join();
		g_joinOnRestore = false;
		const bool played = CallLoadAndPlay(r->data, reuse, g_restoring ? g_restoreFlags : kFlagRestart);
		if (joinAt > 0.0 && DisarmStart() <= 0.0)
		{
			LOG(1, "[JukeboxPlayer] the engine did not take the start time: from 0:00\n");
			joinAt = 0.0;
		}
		if (!played)
		{
			// The bank may have been built before the play failed: keep the buffer until the
			// bank is gone rather than free it under the game.
			CueInfo now;
			if (ReadSlot(kMusicSlot, now, false)) { g_owned.push_back({ r->data, r->size, now.handle, now.soundBank }); g_live = r->data; }
			else _aligned_free(r->data);
			g_error = "the game would not play it";
			{
				HMODULE m = nullptr;
				char mod[MAX_PATH] = "?";
				if (g_playFailAt && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)g_playFailAt, &m))
					GetModuleFileNameA(m, mod, MAX_PATH);
				LOG(1, "[JukeboxPlayer] LoadBank/PlayIndex failed (%s 0x%08X at %s+0x%X)\n", g_playFail == 1 ? "LoadBank" : g_playFail == 2 ? "PlayIndex" : "exception", g_playFail,
					strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod, (unsigned)((char*)g_playFailAt - (char*)m));
			}
			return;
		}
		CueInfo now;
		ReadSlot(kMusicSlot, now, false);
		Owned o;
		o.data = r->data;
		o.size = r->size;
		o.handle = now.handle;
		o.soundBank = now.soundBank;
		g_owned.push_back(o);
		g_live = o.data;
		if (g_restoring)
		{
			g_mine = Owned();
			g_saved = Saved();
			g_screenLoad.soundBank = now.soundBank;
			g_screenLoad.waveData = now.waveData;
			g_screenLoad.elapsed = 0;
			++g_screenSerial;
			LOG(1, "[JukeboxPlayer] the screen's own song is %s\n", g_screenLoad.file.empty() ? "back" : ("now " + g_screenLoad.file).c_str());
		}
		else
		{
			g_mine = o;
			g_seconds = r->seconds;
			LOG(1, "[JukeboxPlayer] playing %s natively (slot 4, handle %u, reuse %d, %.0f s), from %.2f s\n", g_current.title.c_str(), now.handle, reuse, r->seconds, joinAt);
		}
		FreeUnused();
	}

	// Elapsed frames of our cue (0 when it is not live).
	int OurElapsed()
	{
		CueInfo c;
		if (!OursAlive() || !ReadSlot(kMusicSlot, c, true)) return 0;
		return c.elapsed;
	}

	// Lengths of the game's own songs (for "now playing"), read once per cue in the background.
	std::mutex g_lengthLock;
	std::map<std::string, double> g_lengths;   // file (relative, no .pac) -> seconds (-1 = reading)

	// The length of the file a screen's bank was built from (`file`, relative to
	// data/Sound/BGM without .pac): keyed by file, so a replacement made on the screen reads its own.
	// When each path was last asked of the disk, and what it said: the "now playing" lines ask
	// for the current song's length several times a frame, and a file-attribute read on an HDD
	// install every time is a disk round trip on the game thread.
	struct PathStamp { ULONGLONG checkedAt; std::string cue; };
	std::map<std::string, PathStamp> g_stamps;   // path -> last stat (under g_lengthLock)
	const ULONGLONG kStampMaxAgeMs = 500;

	double LengthOfPath(const std::string& path)
	{
		if (path.empty()) return 0.0;
		// Keyed by the file and when it was written: a song rebuilt in place (a new random
		// pick, a new replacement) is measured again. The write time is read again at most
		// every half second per path, so a rebuilt file is noticed within that.
		const ULONGLONG now = GetTickCount64();
		std::string cue;
		{
			std::lock_guard<std::mutex> g(g_lengthLock);
			auto st = g_stamps.find(path);
			if (st != g_stamps.end() && now - st->second.checkedAt < kStampMaxAgeMs)
				cue = st->second.cue;
		}
		if (cue.empty())
		{
			WIN32_FILE_ATTRIBUTE_DATA fa = {};
			cue = path;
			if (GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &fa))
				cue += "|" + std::to_string(((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime);
			std::lock_guard<std::mutex> g(g_lengthLock);
			if (g_stamps.size() > 256) g_stamps.clear();
			g_stamps[path] = { now, cue };
		}
		{
			std::lock_guard<std::mutex> g(g_lengthLock);
			auto it = g_lengths.find(cue);
			if (it != g_lengths.end()) return it->second > 0.001 ? it->second : 0.0;
			g_lengths[cue] = -1.0;
		}
		try
		{
			std::thread([cue, path]() {
				double s = 0.0;
				try
				{
					std::shared_ptr<Loaded> r = Load(path);
					if (r->ok) { s = r->seconds; _aligned_free(r->data); }
				}
				catch (...) {}
				std::lock_guard<std::mutex> g(g_lengthLock);
				g_lengths[cue] = s > 0 ? s : 0.0001;
			}).detach();
		}
		catch (...) {}
		return 0.0;
	}

	double LengthOfFile(const std::string& file)
	{
		return LengthOfPath(GamePath("data/Sound/BGM/" + file + ".pac"));
	}
}

bool Available() { return GetBbcfBaseAdress() != nullptr; }

void Play(const std::vector<Source>& queue, int start, Order order, bool loop)
{
	std::vector<Source> playable;
	for (const Source& s : queue)
		if (!s.pacPath.empty()) playable.push_back(s);
	if (playable.empty()) return;
	g_queue = playable;
	g_loop = loop;
	BuildOrder(start, order);
	PlayStep();
	TakeLoaded();   // read ahead: it starts this very frame
}

void Preload(const std::string& pacPath)
{
	if (pacPath.empty() || (g_pre.pending && _stricmp(g_pre.path.c_str(), pacPath.c_str()) == 0)) return;
	DropPreload();
	g_pre.pending = Spawn(pacPath);
	if (g_pre.pending) { g_pre.path = pacPath; g_pre.tick = GetTickCount(); }
}

bool IsPreloaded(const std::string& pacPath)
{
	if (!g_pre.pending || _stricmp(g_pre.path.c_str(), pacPath.c_str()) != 0) return false;
	std::lock_guard<std::mutex> g(g_pre.pending->lock);
	return g_pre.pending->done && g_pre.pending->result && g_pre.pending->result->ok;
}

void CancelPreload() { DropPreload(); }

void Next()
{
	if (g_queue.empty()) return;
	const int prevIdx = g_step >= 0 && g_step < (int)g_order.size() ? g_order[g_step] : -1;
	if (g_step + 1 >= (int)g_order.size()) NewPass();   // Next always moves on
	else ++g_step;
	DropOnce(prevIdx);
	PlayStep();
}

bool InsertNext(const Source& once)
{
	if (!IsActive() || g_queue.empty() || g_step < 0 || g_step >= (int)g_order.size() || once.pacPath.empty()) return false;
	g_queue.push_back(once);
	const int idx = (int)g_queue.size() - 1;
	int at = g_step + 1;
	while (at < (int)g_order.size() && g_once.count(g_order[at])) ++at;   // after the ones queued before it
	g_order.insert(g_order.begin() + at, idx);
	g_once.insert(idx);
	g_nextOrder.clear();
	return true;
}

void Stop()
{
	DropHeld();
	const bool wasOurs = OursAlive();
	g_queue.clear();
	g_order.clear();
	g_step = -1;
	g_current = Source();
	CancelPending();
	g_loading = false;
	g_mine = Owned();
	if (!wasOurs || GetMusicManager().IsInMatch())
	{
		g_saved = Saved();
		return;
	}
	// Give the screen its own song back.
	if (g_saved.valid && g_saved.css)
	{
		CallCssSong();
		g_saved = Saved();
	}
	else if (g_saved.valid)
	{
		const std::string rel = BgmReplacementManager::GetInstance().GetActiveReplacementPlayPath(g_saved.cue, false);
		g_restoreFlags = g_saved.flags;
		g_restoring = true;
		g_screenLoad = ScreenLoad{ g_saved.cue, rel.empty() ? g_saved.cue : rel, nullptr };
		g_screenLoad.stamp = FileStamp(g_screenLoad.file);
		StartLoading(GamePath("data/Sound/BGM/" + g_screenLoad.file + ".pac"));
	}
	else
		CallStopStreams();
}

bool IsActive() { return !g_current.key.empty() && (g_loading || OursAlive() || !g_queue.empty()); }
bool IsLoading() { return g_loading && !g_restoring; }
std::string CurrentKey() { return IsActive() ? g_current.key : std::string(); }
std::string CurrentTitle() { return IsActive() ? g_current.title : std::string(); }
std::string LastError() { return g_error; }
double DurationSeconds() { return g_seconds; }

double PositionSeconds()
{
	const double played = OurElapsed() / 60.0;
	return g_seconds > 0.0 ? std::fmod(played, g_seconds) : played;
}

void RefreshScreenSong() { RefreshScreenSong(false); }

void RefreshScreenSong(bool force)
{
	if (IsActive() || g_loading || GetMusicManager().IsInMatch())
		return;
	CueInfo c;
	unsigned flags = 0;
	if (ReadSlot(kMusicSlot, c, true)) flags = c.flags;
	else if (!ReadSlot(kCssSlot, c, true)) return;
	const std::string cue = c.name;
	if (Rebuilding(cue))
		return;   // asked again once it is built (the replacements' signature changes then)
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	const std::string want = [&] { const std::string r = brm.GetActiveReplacementPlayPath(cue, false); return r.empty() ? cue : r; }();
	// What this screen's bank was built from: noted when the bank was first seen (Update), or
	// when the Jukebox loaded it.
	std::string have;
	unsigned long long haveStamp = 0;
	if (SameBank(g_screenLoad, c))
	{
		have = g_screenLoad.file;
		haveStamp = g_screenLoad.stamp;
	}
	else
	{
		const std::string r = brm.GetActiveReplacementPlayPath(cue, true);
		have = r.empty() ? cue : r;
		haveStamp = FileStamp(have);
	}
	const unsigned long long wantStamp = FileStamp(want);
	if (!force && _stricmp(want.c_str(), have.c_str()) == 0 && wantStamp == haveStamp)
		return;
	LOG(1, "[JukeboxPlayer] the song on screen (%s) changed: %s -> %s%s\n", cue.c_str(), have.c_str(), want.c_str(),
		_stricmp(want.c_str(), have.c_str()) == 0 ? " (rebuilt)" : "");
	g_screenLoad = ScreenLoad{ cue, want, nullptr };
	g_screenLoad.stamp = wantStamp;
	g_restoreFlags = flags;
	g_restoring = true;
	StartLoading(GamePath("data/Sound/BGM/" + want + ".pac"));
}

unsigned StreamInstance(const std::string& key)
{
	if (key.empty() || g_current.key != key || g_loading || !OursAlive()) return 0;
	return (unsigned)(uintptr_t)g_mine.data ^ 0x5A5Au;   // the buffer identifies the load
}

bool StreamWrite(const std::string& key, unsigned instance, size_t pacOffset, const void* data, size_t size)
{
	if (!instance || StreamInstance(key) != instance || pacOffset > g_mine.size || size > g_mine.size - pacOffset) return false;
	memcpy((unsigned char*)g_mine.data + pacOffset, data, size);
	return true;
}

unsigned ScreenSongSerial() { return g_screenSerial; }
unsigned ResidentSongSerial() { return g_residentSerial; }

bool SetPaused(bool pause)
{
	if (g_loading) return false;
	CueInfo c;
	if (!ReadSlot(kMusicSlot, c, true) && !ReadSlot(kCssSlot, c, true))
		return false;
	if (c.paused == pause)
		return true;
	if (g_clock.cue != c.cue)
		g_clock = PauseClock{ c.cue, false, 0, 0 };
	if (!CallCuePause(c.cue, pause))
		return false;
	if (pause)
	{
		g_clock.paused = true;
		g_clock.pausedAt = c.raw;
	}
	else
	{
		// The cue's clock ran on while paused: those frames are not heard.
		g_clock.paused = false;
		g_clock.offset += c.raw - g_clock.pausedAt;
	}
	if (GetMusicManager().IsInMatch())
		GetMusicManager().SetClockPaused(pause);
	LOG(1, "[JukeboxPlayer] %s %s (cue clock %d, paused at %d, %d frames paused in all)\n", c.name, pause ? "paused" : "resumed",
		c.raw, g_clock.pausedAt, g_clock.offset);
	return true;
}

bool IsPaused()
{
	CueInfo c;
	return (ReadSlot(kMusicSlot, c, true) || ReadSlot(kCssSlot, c, true)) && c.paused;
}
std::string ScreenSongCue() { return g_screenLoad.cue; }
double PacLength(const std::string& path) { return LengthOfPath(path); }

bool SlotLive(int slot)
{
	CueInfo c;
	return ReadSlot(slot, c, true);
}

bool SlotBankUses(int slot, const void* data, size_t size)
{
	CueInfo c;
	return ReadSlot(slot, c, false) && BankUsesBuffer(c.bank, data, size);
}

bool OverlayGameSong(std::string& cue, double& playedSeconds, double& lengthSeconds)
{
	CueInfo c;
	if (!ReadSlot(5, c, true)) return false;
	cue = c.name;
	const std::string r = BgmReplacementManager::GetInstance().GetActiveReplacementPlayPath(cue, true);
	lengthSeconds = LengthOfFile(r.empty() ? cue : r);
	playedSeconds = c.elapsed / 60.0;
	return true;
}

bool CurrentGameSong(std::string& cue, double& playedSeconds, double& lengthSeconds)
{
	// Astral / Bang's short theme over the scene's song, then the scene's, then the CSS's.
	static const int kSlots[] = { 5, kMusicSlot, kCssSlot, 3 };
	for (int slot : kSlots)
	{
		CueInfo c;
		if (!ReadSlot(slot, c, true)) continue;
		cue = c.name;
		std::string file;
		if (SameBank(g_screenLoad, c) && !g_screenLoad.file.empty())
			file = g_screenLoad.file;
		else
		{
			const std::string r = BgmReplacementManager::GetInstance().GetActiveReplacementPlayPath(cue, true);
			file = r.empty() ? cue : r;
		}
		lengthSeconds = LengthOfFile(file);
		playedSeconds = c.elapsed / 60.0;   // unwrapped: the caller wraps it by the song's length
		return true;
	}
	return false;
}

void Update()
{
	// Note what character select's resident song was loaded from, as early as the replacements
	// are known (boot).
	if (!g_resident.known && BgmReplacementManager::GetInstance().IsInitialized())
	{
		g_resident.known = true;
		g_resident.cue = "201_charaselect";
		const std::string r = BgmReplacementManager::GetInstance().GetActiveReplacementPlayPath(g_resident.cue, true);
		g_resident.file = r.empty() ? g_resident.cue : r;
		g_resident.stamp = FileStamp(g_resident.file);
		LOG(1, "[JukeboxPlayer] character select's song was loaded from %s\n", g_resident.file.c_str());
	}
	// Every music slot's live cue seen on its first frame (its clock's anchor, WallRaw).
	{
		CueInfo c;
		for (int slot : { 5, kMusicSlot, kCssSlot, 3 }) ReadSlot(slot, c, true);
	}
	// A load finished.
	TakeLoaded();
	// One waiting for the screen to start its music: played once it has (or dropped).
	if (g_held)
	{
		if (GetMusicManager().IsInMatch() || GetTickCount() - g_heldTick > 15000)
		{
			LOG(1, "[JukeboxPlayer] %s: the screen never started its music, not played\n", g_current.title.c_str());
			DropHeld();
		}
		else
		{
			CueInfo c;
			if (ReadSlot(kMusicSlot, c, false) || ReadSlot(kCssSlot, c, true))
			{
				std::shared_ptr<Loaded> r = g_held;
				g_held.reset();
				HandOver(r);
			}
		}
	}
	// A read ahead nobody played: its memory back after half a minute.
	if (g_pre.pending && GetTickCount() - g_pre.tick > 30000)
		DropPreload();
	const bool inMatch = GetMusicManager().IsInMatch();
	// Note what each screen's own music bank was built from, the first time it is seen (the
	// replacement engine only knows what is assigned now, which a change makes stale).
	if (!inMatch && !g_loading && !OursAlive())
	{
		CueInfo c;
		const bool scene = ReadSlot(kMusicSlot, c, true);
		if (scene || ReadSlot(kCssSlot, c, true))
			if (!SameBank(g_screenLoad, c) || c.elapsed + 2 < g_screenLoad.elapsed)
			{
				const std::string r = BgmReplacementManager::GetInstance().GetActiveReplacementPlayPath(c.name, true);
				g_screenLoad = ScreenLoad{ c.name, r.empty() ? std::string(c.name) : r, c.soundBank, c.waveData, c.elapsed };
				g_screenLoad.stamp = FileStamp(g_screenLoad.file);
				// Character select's resident song holds what was there at boot, whatever the
				// replacement says now (a replacement made since, in another screen, never
				// reached it: Kam's GUMI, 2026-12-14).
				if (!scene && g_resident.known && _stricmp(c.name, g_resident.cue.c_str()) == 0)
				{
					g_screenLoad.file = g_resident.file;
					g_screenLoad.stamp = g_resident.stamp;
				}
				// Character select's resident song (slot 2) was loaded once at boot: playing it
				// again loads nothing.
				if (scene)
					++g_screenSerial;
				else
					++g_residentSerial;
			}
			else
				g_screenLoad.elapsed = c.elapsed;
	}
	// The screen changed (the game unloaded our bank): the CD ends there. Every screen's
	// "change the music" moment happens as in the game: the new screen's own song (or what
	// replaces it) takes over, a match's included.
	if (!g_current.key.empty() && (inMatch || (g_mine.data && !OursAlive())))
	{
		LOG(1, "[JukeboxPlayer] %s ends: the screen changed\n", g_current.title.c_str());
		// The game moved its music slot on, but a bank of ours it did not unload plays on (a
		// screen change during a load, a match starting): silenced, or it is heard under the
		// next song for as long as it lasts (2026-12-15: three at once on a listener).
		for (const Owned& o : g_owned)
			if (BanksOnBuffer(o.data, o.size, true))
				LOG(1, "[JukeboxPlayer] stopped a song of ours left playing in a bank the game kept\n");
		g_queue.clear();
		g_order.clear();
		g_step = -1;
		g_current = Source();
		g_mine = Owned();
		g_saved = Saved();
		if (!g_restoring)
		{
			CancelPending();
			g_loading = false;
		}
	}
	// The paused song is gone (a new screen, a new song): nothing is paused any more.
	if (g_clock.cue)
	{
		CueInfo c;
		const bool here = (ReadSlot(kMusicSlot, c, true) && c.cue == g_clock.cue) || (ReadSlot(kCssSlot, c, true) && c.cue == g_clock.cue);
		if (!here)
		{
			if (g_clock.paused && inMatch) GetMusicManager().SetClockPaused(false);
			g_clock = PauseClock();
		}
	}
	if (!g_queue.empty() && !g_loading)
	{
		if (OursAlive() && g_queue.size() > 1 && g_seconds > 0.0 && OurElapsed() >= (int)(g_seconds * 60.0) - 1)
			Advance();   // the song ended: the next CD
		// Its last seconds: the next CD read ahead, so it starts on the very frame this one ends
		// (and on the same frame on a listener's side, whose disk may be slower).
		else if (OursAlive() && g_queue.size() > 1 && g_seconds > 20.0 && OurElapsed() >= (int)((g_seconds - 15.0) * 60.0))
		{
			const std::vector<Source> next = Upcoming(1);
			if (!next.empty() && next[0].pacPath != g_current.pacPath) Preload(next[0].pacPath);
		}
	}
	if (!g_owned.empty())
		FreeUnused();
}
}

namespace JukeboxPlayer
{

bool StartNextAt(double seconds)
{
	if (seconds <= 0.0) { g_nextOffsetMs = 0; return true; }
	if (!g_prepareSlot)
	{
		// Any engine sound bank (they all share one vtable; WrapPrepare checks it is the engine's).
		for (int slot = 0; slot < 17; ++slot)
		{
			CueInfo c;
			if (ReadSlot(slot, c, false) && c.soundBank && WrapPrepare(c.soundBank)) break;
		}
		if (!g_prepareSlot) return false;
		LOG(1, "[JukeboxPlayer] songs can start part way in now (vtable entry %p)\n", (void*)g_prepareSlot);
	}
	g_nextOffsetMs = (unsigned long)(seconds * 1000.0);
	g_nextOffsetThread = GetCurrentThreadId();
	g_nextOffsetTick = GetTickCount();
	g_consumedSeconds = 0.0;
	return true;
}

double DisarmStart()
{
	g_nextOffsetMs = 0;
	const double used = g_consumedSeconds;
	g_consumedSeconds = 0.0;
	return used;
}

void JoinAt(double seconds, double clockMs)
{
	g_join.valid = true;
	g_join.seconds = seconds;
	g_join.atMs = clockMs;
}

double NowClockMs() { return ClockMs(); }

namespace
{
	// 0x4BFD10 cdecl(int volume): looks the "Music" XACT category up and sets it to
	// volume * 0.5 / 100 (AA_CSoundEngine_XACT vt+0xC, 0x451B50); the options menu calls it with
	// optData+0x4C, the player's music volume (0..100, default 75). Above 100 is louder still:
	// an XACT category volume goes up to XACTVOLUME_MAX.
	constexpr uintptr_t kSetMusicVolumeRva = 0x000BFD10;
	constexpr int kOptionMusicVolume = 0x4C;
	typedef int(__cdecl* SetMusicVolume_t)(int volume);
	float g_musicOffset = 0.0f;
	// The loudest the mod turns the category: own * 10^(dB/20) stops here (8x the setting's 100).
	constexpr int kMaxMusicVolume = 800;

	int PlayerMusicVolume()
	{
		char* base = GetBbcfBaseAdress();
		if (!base) return -1;
		__try
		{
			unsigned char* opt = reinterpret_cast<GAME_GetOptionData_t>(base + ADDR_GetOptionData)();
			if (!opt) return -1;
			const int v = *reinterpret_cast<int*>(opt + kOptionMusicVolume);
			return v < 0 ? 0 : (v > 100 ? 100 : v);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return -1;
		}
	}

	bool CallSetMusicVolume(int volume)
	{
		char* base = GetBbcfBaseAdress();
		if (!base) return false;
		__try
		{
			reinterpret_cast<SetMusicVolume_t>(base + kSetMusicVolumeRva)(volume);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}
}

void SetMusicOffsetDb(float db)
{
	if (!(db > -40.0f && db < 40.0f)) db = 0.0f;
	// The game sets its "Music" volume itself from the player's setting (the options menu, a
	// save loaded): an offset is put back on top of the new value, and again now and then in
	// case the game set the same value. Nothing here is ever written to the player's setting
	// (optData+0x4C, what the game saves): only the engine's category is turned.
	static int s_own = -1;
	static DWORD s_applied = 0;
	if (db == 0.0f && g_musicOffset == 0.0f)
		return;   // nothing of ours on it: the game's own value, untouched
	const int own = PlayerMusicVolume();
	if (own < 0)
		return;
	const DWORD now = GetTickCount();
	const bool same = std::fabs(db - g_musicOffset) < 0.01f && own == s_own;
	if (same && (g_musicOffset == 0.0f || now - s_applied < 1000))
		return;
	const int volume = (std::min)((int)std::lround(own * std::pow(10.0, db / 20.0)), kMaxMusicVolume);
	if (CallSetMusicVolume(volume))
	{
		if (!same)
			LOG(1, "[JukeboxPlayer] music volume %+.1f dB from the player's %d: %d\n", db, own, volume);
		g_musicOffset = db;
		s_own = own;
		s_applied = now;
	}
}

void SetPlayerMusicVolumeForTest(int volume)
{
	// What the options menu's music slider does (0x69A9A0): the setting, then the category.
	char* base = GetBbcfBaseAdress();
	if (!base || volume < 0 || volume > 100) return;
	__try
	{
		unsigned char* opt = reinterpret_cast<GAME_GetOptionData_t>(base + ADDR_GetOptionData)();
		if (!opt) return;
		*reinterpret_cast<int*>(opt + kOptionMusicVolume) = volume;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return;
	}
	CallSetMusicVolume(volume);
	LOG(1, "[JukeboxPlayer] test: the player's music volume set to %d, as the options menu does\n", volume);
}

float MaxMusicOffsetDb()
{
	const int own = PlayerMusicVolume();
	if (own <= 0)
		return 40.0f;   // silent either way
	return (float)(20.0 * std::log10((double)kMaxMusicVolume / own));
}

float MusicOffsetDb() { return g_musicOffset; }

bool ReloadCurrent(const std::string& pacPath)
{
	if (!IsActive() || g_loading || g_queue.empty() || g_step < 0 || g_step >= (int)g_order.size() || pacPath.empty())
		return false;
	const double at = PositionSeconds();
	g_queue[g_order[g_step]].pacPath = pacPath;
	LOG(1, "[JukeboxPlayer] %s started again from its new file at %.1f s\n", g_current.title.c_str(), at);
	JoinAt(at, ClockMs());
	PlayStep();
	TakeLoaded();
	return true;
}

void ReloadScreenSongAt(double seconds)
{
	if (IsActive() || g_loading || GetMusicManager().IsInMatch())
		return;
	g_join = Join{ true, seconds, ClockMs() };
	g_joinOnRestore = true;
	RefreshScreenSong(true);
	if (!g_loading)
	{
		g_join = Join();   // nothing was loaded: the next play must not join
		g_joinOnRestore = false;
	}
}
}

namespace JukeboxPlayer
{
std::vector<Source> Upcoming(int count)
{
	std::vector<Source> out;
	if (!IsActive() || g_queue.empty() || g_order.empty() || g_step < 0) return out;
	if (g_queue.size() == 1) return out;   // one CD, repeating: nothing else comes
	for (int i = g_step + 1; i < (int)g_order.size() && (int)out.size() < count; ++i)
		out.push_back(g_queue[g_order[i]]);
	if ((int)out.size() < count)
	{
		if (!g_loop)
		{
			if (out.empty()) out.push_back(g_current);   // the last one repeats
		}
		else
			for (int i : NextPassOrder())
			{
				if ((int)out.size() >= count) break;
				out.push_back(g_queue[i]);
			}
	}
	return out;
}

bool SetUpcoming(const std::string& currentKey, const std::vector<Source>& next)
{
	if (!IsActive() || g_current.key != currentKey) return false;
	std::vector<Source> queue{ g_current };
	for (const Source& s : next)
		if (!s.pacPath.empty()) queue.push_back(s);
	g_queue = queue;
	g_order.clear();
	for (int i = 0; i < (int)g_queue.size(); ++i) g_order.push_back(i);
	g_step = 0;
	g_shuffled = false;
	g_once.clear();
	g_loop = false;   // the last one repeats until the plan says more
	g_nextOrder.clear();
	return true;
}
}

namespace JukeboxPlayer
{
// Tests: every live cue of every sound bank the engine holds (name, clock, length), logged.
void LogLiveCues()
{
	__try
	{
		const uintptr_t holder = Va(kSoundHolder);
		unsigned char** banks = *reinterpret_cast<unsigned char***>(holder + 4);
		const unsigned count = *reinterpret_cast<unsigned*>(holder + 0x10);
		for (unsigned h = 0; banks && h < count && h < 64; ++h)
		{
			unsigned char* bank = banks[h];
			if (!bank) continue;
			const unsigned n = *reinterpret_cast<unsigned*>(bank + 4);
			unsigned char* cues = *reinterpret_cast<unsigned char**>(bank + 0x90);
			for (unsigned i = 0; cues && i < n && i < 64; ++i)
			{
				unsigned char* cue = cues + i * 0x98;
				void* xactCue = *reinterpret_cast<void**>(cue + 4);
				if (!xactCue) continue;
				typedef long(__stdcall* GetState_t)(void*, unsigned long*);
				unsigned long state = 0;
				reinterpret_cast<GetState_t>((*reinterpret_cast<void***>(xactCue))[2])(xactCue, &state);
				char name[64] = {};
				memcpy(name, cue + 0x58, 63);
				LOG(1, "[JukeboxPlayer] live cue: bank %u #%u %s state 0x%lX clock %d length %d\n", h, i, name, state,
					*reinterpret_cast<int*>(cue + 0x14), *reinterpret_cast<int*>(cue + 0x10));
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		LOG(1, "[JukeboxPlayer] live cues: could not be read\n");
	}
}
}
