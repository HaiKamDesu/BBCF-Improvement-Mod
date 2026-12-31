#include "BotPackageFormat.h"

#include "../../../depends/lzma/LzmaDec.h"
#include "../../../depends/lzma/LzmaEnc.h"
#include "../../../depends/miniz/miniz.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <thread>

#pragma comment(lib, "bcrypt.lib")

namespace BotPackageFormat
{
namespace
{
	const char kMagic[8] = { 'B', 'B', 'C', 'F', 'B', 'O', 'T', 1 };
	constexpr uint32_t kMaxFiles = 256;
	// A block's zero-run stream (what LZMA packs) and the raw bytes a plain file's block holds.
	constexpr uint32_t kMaxBlockRle = 64u << 20;
	constexpr uint32_t kPlainChunk = 16u << 20;
	constexpr uint64_t kMaxFileBytes = 16ull << 30;
	// frames.bin's segment header (BotData::SegmentHeader): 'BAIS' at 0, compressedSize at 12, 52 bytes.
	constexpr uint32_t kSegmentMagic = 0x53494142;
	constexpr size_t kSegmentHeader = 52;
	constexpr size_t kSegmentSizeAt = 12;
	// A replay inflated past this is carried as it is (a block holds whole items).
	constexpr size_t kMaxSegmentRaw = 256u << 20;
	// The deflate level BotRecorder writes frames.bin with.
	constexpr int kFramesLevel = 9;

	enum : uint8_t { Kind_Bytes = 0, Kind_Frames = 1, Kind_Planes = 2 };

	// The networks and route models (*.bin but frames.bin) are 4-byte floats: their bytes in four planes
	// (every first byte, then every second...) pack 9% smaller (model.bin of a real bot: 5.16 -> 4.71 MB).
	void ToPlanes(const unsigned char* in, size_t n, unsigned char* out)
	{
		const size_t q = n / 4;
		for (size_t i = 0; i < q; ++i)
			for (size_t k = 0; k < 4; ++k)
				out[k * q + i] = in[i * 4 + k];
		memcpy(out + q * 4, in + q * 4, n - q * 4);
	}
	void FromPlanes(const unsigned char* in, size_t n, unsigned char* out)
	{
		const size_t q = n / 4;
		for (size_t i = 0; i < q; ++i)
			for (size_t k = 0; k < 4; ++k)
				out[i * 4 + k] = in[k * q + i];
		memcpy(out + q * 4, in + q * 4, n - q * 4);
	}
	enum : uint8_t { Item_Deflate = 0, Item_Stored = 1 };

	std::string ToUtf8(const std::wstring& w)
	{
		if (w.empty())
			return std::string();
		const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		std::string s(n > 0 ? n : 0, '\0');
		if (n > 0)
			WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
		return s;
	}

	std::wstring ToUtf16(const std::string& s)
	{
		if (s.empty())
			return std::wstring();
		const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), nullptr, 0);
		std::wstring w(n > 0 ? n : 0, L'\0');
		if (n > 0)
			MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), &w[0], n);
		return w;
	}

	bool EndsWith(const std::wstring& s, const wchar_t* tail)
	{
		const size_t n = wcslen(tail);
		return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, tail) == 0;
	}

	bool StartsWith(const std::wstring& s, const wchar_t* head)
	{
		const size_t n = wcslen(head);
		return s.size() >= n && _wcsnicmp(s.c_str(), head, n) == 0;
	}

	// ".part", ".part3", ".kept2." ...: `word` as a whole dot-separated piece, digits allowed after it.
	bool HasPiece(const std::wstring& name, const wchar_t* word)
	{
		const size_t n = wcslen(word);
		std::wstring lower = name;
		for (wchar_t& c : lower)
			c = towlower(c);
		for (size_t at = lower.find(word); at != std::wstring::npos; at = lower.find(word, at + 1))
		{
			if (at == 0 || lower[at - 1] != L'.')
				continue;
			size_t end = at + n;
			while (end < lower.size() && iswdigit(lower[end]))
				++end;
			if (end == lower.size() || lower[end] == L'.')
				return true;
		}
		return false;
	}

	// ---- small Win32 file helpers ----

	struct Handle
	{
		HANDLE h = INVALID_HANDLE_VALUE;
		Handle() = default;
		explicit Handle(HANDLE v) : h(v) {}
		Handle(const Handle&) = delete;
		Handle& operator=(const Handle&) = delete;
		Handle(Handle&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
		~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
		bool ok() const { return h != INVALID_HANDLE_VALUE; }
	};

	bool ReadExact(HANDLE h, void* data, size_t size)
	{
		unsigned char* p = (unsigned char*)data;
		while (size > 0)
		{
			const DWORD want = (DWORD)(std::min)(size, (size_t)(1u << 24));
			DWORD got = 0;
			if (!ReadFile(h, p, want, &got, nullptr) || got == 0)
				return false;
			p += got;
			size -= got;
		}
		return true;
	}

	bool WriteAll(HANDLE h, const void* data, size_t size)
	{
		const unsigned char* p = (const unsigned char*)data;
		while (size > 0)
		{
			const DWORD want = (DWORD)(std::min)(size, (size_t)(1u << 24));
			DWORD wrote = 0;
			if (!WriteFile(h, p, want, &wrote, nullptr) || wrote != want)
				return false;
			p += wrote;
			size -= wrote;
		}
		return true;
	}

	// ---- SHA-256 (BCrypt) ----

	struct Sha256
	{
		BCRYPT_ALG_HANDLE alg = nullptr;
		BCRYPT_HASH_HANDLE hash = nullptr;
		bool ok = false;
		Sha256()
		{
			ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
				BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
		}
		~Sha256()
		{
			if (hash) BCryptDestroyHash(hash);
			if (alg) BCryptCloseAlgorithmProvider(alg, 0);
		}
		Sha256(const Sha256&) = delete;
		Sha256& operator=(const Sha256&) = delete;
		void Add(const void* p, size_t n)
		{
			while (ok && n)
			{
				const ULONG chunk = (ULONG)(std::min)(n, (size_t)(1u << 30));
				ok = BCryptHashData(hash, (PUCHAR)p, chunk, 0) == 0;
				p = (const unsigned char*)p + chunk;
				n -= chunk;
			}
		}
		bool Finish(unsigned char out[32]) { return ok && BCryptFinishHash(hash, out, 32, 0) == 0; }
	};

	// ---- byte buffers ----

	using Bytes = std::vector<unsigned char>;

	void Put(Bytes& b, const void* p, size_t n) { b.insert(b.end(), (const unsigned char*)p, (const unsigned char*)p + n); }
	template <class T> void PutValue(Bytes& b, const T& v) { Put(b, &v, sizeof(v)); }

	struct Reader
	{
		const unsigned char* p;
		size_t left;
		bool Get(void* out, size_t n)
		{
			if (n > left)
				return false;
			memcpy(out, p, n);
			p += n;
			left -= n;
			return true;
		}
		template <class T> bool Value(T& v) { return Get(&v, sizeof(v)); }
	};

	// ---- zero runs ----
	// frames.bin's columns hold each byte's change from the frame before: mostly zeroes. Every run of
	// zeroes becomes one 0 and the run's length less one (7 bits a byte, low first), the other bytes
	// stay. 256 MB of a real bot's replays come out at 8.5 MB, and LZMA packs that 17% smaller and ten
	// times faster than the bytes themselves (2026-12-29, xz -9e on a 317-replay bot: 2.34 -> 1.95 MB,
	// 68 -> 6.6 s); its dictionary then reaches over many more replays.

	struct ZeroRunWriter
	{
		Bytes& out;
		uint64_t zeros = 0;
		void Write(const unsigned char* p, size_t n)
		{
			size_t i = 0;
			while (i < n)
			{
				size_t j = i;
				if (p[i] == 0)
				{
					while (j < n && p[j] == 0)
						++j;
					zeros += j - i;
				}
				else
				{
					Flush();
					while (j < n && p[j] != 0)
						++j;
					out.insert(out.end(), p + i, p + j);
				}
				i = j;
			}
		}
		template <class T> void Value(const T& v) { Write((const unsigned char*)&v, sizeof(v)); }
		void Flush()
		{
			if (!zeros)
				return;
			out.push_back(0);
			uint64_t v = zeros - 1;
			do
			{
				const unsigned char b = (unsigned char)(v & 0x7F);
				v >>= 7;
				out.push_back(v ? (unsigned char)(b | 0x80) : b);
			} while (v);
			zeros = 0;
		}
	};

	struct ZeroRunReader
	{
		const unsigned char* p;
		size_t left;
		uint64_t zeros = 0;
		bool Read(unsigned char* dst, size_t n)
		{
			while (n)
			{
				if (zeros)
				{
					const size_t k = (size_t)(std::min)(zeros, (uint64_t)n);
					memset(dst, 0, k);
					dst += k;
					n -= k;
					zeros -= k;
					continue;
				}
				if (!left)
					return false;
				if (*p == 0)
				{
					++p;
					--left;
					uint64_t v = 0;
					for (int shift = 0;; shift += 7)
					{
						if (!left || shift > 63)
							return false;
						const unsigned char b = *p++;
						--left;
						v |= (uint64_t)(b & 0x7F) << shift;
						if (!(b & 0x80))
							break;
					}
					zeros = v + 1;
					continue;
				}
				size_t k = 0;
				while (k < n && k < left && p[k] != 0)
					++k;
				memcpy(dst, p, k);
				dst += k;
				n -= k;
				p += k;
				left -= k;
			}
			return true;
		}
		template <class T> bool Value(T& v) { return Read((unsigned char*)&v, sizeof(v)); }
		bool Done() const { return !left && !zeros; }
	};

	// ---- LZMA ----

	void* LzAlloc(ISzAllocPtr, size_t size) { return malloc(size); }
	void LzFree(ISzAllocPtr, void* address) { free(address); }
	const ISzAlloc g_alloc = { LzAlloc, LzFree };

	struct MemIn
	{
		ISeqInStream vt;
		const unsigned char* p;
		size_t left;
	};
	SRes MemRead(ISeqInStreamPtr pp, void* buf, size_t* size)
	{
		MemIn* in = (MemIn*)pp;
		const size_t n = (std::min)(*size, in->left);
		memcpy(buf, in->p, n);
		in->p += n;
		in->left -= n;
		*size = n;
		return SZ_OK;
	}
	struct MemOut
	{
		ISeqOutStream vt;
		Bytes* out;
	};
	size_t MemWrite(ISeqOutStreamPtr pp, const void* buf, size_t size)
	{
		MemOut* o = (MemOut*)pp;
		try { Put(*o->out, buf, size); }
		catch (...) { return 0; }
		return size;
	}

	// Lets a Cancel stop an encode in the middle (a 16 MB block takes seconds on one core).
	struct CancelCheck
	{
		ICompressProgress vt;
		const std::atomic<bool>* cancel;
	};
	SRes CancelProgress(ICompressProgressPtr pp, UInt64, UInt64)
	{
		const CancelCheck* c = (const CancelCheck*)pp;
		return c->cancel && *c->cancel ? SZ_ERROR_PROGRESS : SZ_OK;
	}

	Error Compress(const Bytes& raw, const Options& o, unsigned char props[5], Bytes& packed, const std::atomic<bool>* cancel)
	{
		packed.clear();
		CLzmaEncHandle enc = LzmaEnc_Create(&g_alloc);
		if (!enc)
			return Error::Memory;
		CLzmaEncProps p;
		LzmaEncProps_Init(&p);
		p.level = 9;
		p.dictSize = o.dictSize;
		p.fb = o.fb;
		if (o.mc > 0)
			p.mc = (UInt32)o.mc;
		p.numThreads = 1;
		p.reduceSize = raw.size();
		SRes r = LzmaEnc_SetProps(enc, &p);
		SizeT propsSize = 5;
		if (r == SZ_OK)
			r = LzmaEnc_WriteProperties(enc, props, &propsSize);
		if (r == SZ_OK)
		{
			try { packed.reserve(raw.size() / 32 + 4096); } catch (...) {}
			MemIn in{ { MemRead }, raw.data(), raw.size() };
			MemOut out{ { MemWrite }, &packed };
			CancelCheck check{ { CancelProgress }, cancel };
			r = LzmaEnc_Encode(enc, &out.vt, &in.vt, cancel ? &check.vt : nullptr, &g_alloc, &g_alloc);
		}
		LzmaEnc_Destroy(enc, &g_alloc, &g_alloc);
		if (r == SZ_ERROR_MEM)
			return Error::Memory;
		if (r == SZ_ERROR_PROGRESS)
			return Error::Cancelled;
		return r == SZ_OK && propsSize == 5 ? Error::None : Error::Write;
	}

	Error Decompress(const Bytes& packed, const unsigned char props[5], size_t rawSize, Bytes& raw)
	{
		raw.resize(rawSize);
		SizeT destLen = rawSize, srcLen = packed.size();
		ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
		const SRes r = LzmaDecode(raw.data(), &destLen, packed.data(), &srcLen, props, 5, LZMA_FINISH_END, &status, &g_alloc);
		if (r == SZ_ERROR_MEM)
			return Error::Memory;
		if ((r != SZ_OK && !(r == SZ_ERROR_INPUT_EOF && destLen == rawSize)) || destLen != rawSize || srcLen != packed.size())
			return Error::Damaged;
		return Error::None;
	}

	// ---- deflate (the call BotRecorder writes frames.bin with) ----

	bool Inflate(const unsigned char* src, size_t srcLen, Bytes& out)
	{
		// One MZ_FINISH call into a buffer big enough (miniz cannot go on after a first MZ_FINISH call
		// ran out of room): a replay inflates ~70x, so start at 128x and double when it did not fit.
		size_t cap = (std::min)((std::max)(srcLen * 128, (size_t)65536), kMaxSegmentRaw);
		for (;;)
		{
			out.resize(cap);
			mz_stream s;
			memset(&s, 0, sizeof(s));
			if (mz_inflateInit(&s) != MZ_OK)
				return false;
			s.next_in = src;
			s.avail_in = (mz_uint32)srcLen;
			s.next_out = out.data();
			s.avail_out = (mz_uint32)out.size();
			const int r = mz_inflate(&s, MZ_FINISH);
			const size_t total = s.total_out;
			const bool whole = s.avail_in == 0;
			const bool full = s.avail_out == 0;
			mz_inflateEnd(&s);
			if (r == MZ_STREAM_END)
			{
				out.resize(total);
				return whole;
			}
			if (r != MZ_BUF_ERROR || !full || cap >= kMaxSegmentRaw)
				return false;
			cap = (std::min)(cap * 2, kMaxSegmentRaw);
		}
	}

	// Deflates `raw` the way BotRecorder does, appended to `out`; false when it fails.
	bool Deflate(const unsigned char* raw, size_t rawLen, Bytes& out)
	{
		const size_t at = out.size();
		mz_ulong len = mz_compressBound((mz_ulong)rawLen);
		out.resize(at + len);
		if (mz_compress2(out.data() + at, &len, raw, (mz_ulong)rawLen, kFramesLevel) != MZ_OK)
		{
			out.resize(at);
			return false;
		}
		out.resize(at + len);
		return true;
	}

	uint32_t SegmentPacked(const unsigned char* header)
	{
		uint32_t v;
		memcpy(&v, header + kSegmentSizeAt, 4);
		return v;
	}

	// ---- an ordered worker pool: jobs run on any thread, their results are taken in order ----

	template <class Out>
	class Ordered
	{
	public:
		Ordered(int threads, size_t maxInFlight) : m_max((std::max)(maxInFlight, (size_t)1))
		{
			for (int i = 0; i < threads; ++i)
				m_threads.emplace_back([this]() { Work(); });
		}
		~Ordered()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_stop = true;
			}
			m_work.notify_all();
			for (std::thread& t : m_threads)
				t.join();
		}
		// Waits for room, handing finished results to `sink` in order meanwhile (sink false = stop).
		bool Add(std::function<void(Out&)> job, const std::function<bool(Out&)>& sink)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			for (;;)
			{
				if (!DrainReady(lock, sink))
					return false;
				if (m_slots.size() < m_max)
					break;
				m_done.wait(lock);
			}
			m_slots.push_back(std::make_unique<Slot>());
			m_queue.push_back({ m_slots.back().get(), std::move(job) });
			lock.unlock();
			m_work.notify_one();
			return true;
		}
		bool Finish(const std::function<bool(Out&)>& sink)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			while (!m_slots.empty())
			{
				if (!DrainReady(lock, sink))
					return false;
				if (!m_slots.empty())
					m_done.wait(lock);
			}
			return true;
		}

	private:
		struct Slot { bool ready = false; Out out; };
		struct Task { Slot* slot; std::function<void(Out&)> job; };

		bool DrainReady(std::unique_lock<std::mutex>& lock, const std::function<bool(Out&)>& sink)
		{
			while (!m_slots.empty() && m_slots.front()->ready)
			{
				std::unique_ptr<Slot> slot = std::move(m_slots.front());
				m_slots.pop_front();
				lock.unlock();
				const bool go = sink(slot->out);
				slot.reset();
				lock.lock();
				if (!go)
					return false;
			}
			return true;
		}

		void Work()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			for (;;)
			{
				Task task;
				{
					std::unique_lock<std::mutex> lock(m_mutex);
					m_work.wait(lock, [this]() { return m_stop || !m_queue.empty(); });
					if (m_queue.empty())
						return;
					task = std::move(m_queue.front());
					m_queue.pop_front();
				}
				task.job(task.slot->out);
				task.job = nullptr;
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					task.slot->ready = true;
				}
				m_done.notify_all();
			}
		}

		std::mutex m_mutex;
		std::condition_variable m_work, m_done;
		std::deque<std::unique_ptr<Slot>> m_slots;
		std::deque<Task> m_queue;
		std::vector<std::thread> m_threads;
		size_t m_max;
		bool m_stop = false;
	};

	int Cores()
	{
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		return (int)(std::max)(si.dwNumberOfProcessors, (DWORD)1);
	}

	// What this process can still give: half its free address space or free memory, whichever is less.
	// What the threads may take: the address space free now but 256 MB left to the game, at most half
	// the free memory and at most Options::memoryBudget. In the game the mod holds the upper 2 GB back
	// (HighMemoryReserve), so this is what is free below 2 GB: ~700 MB at the main menu of a test copy
	// (2026-12-29), two packing threads.
	constexpr uint64_t kLeaveFree = 256ull << 20;
	uint64_t Budget(const Options& o, uint64_t* freeSpace)
	{
		MEMORYSTATUSEX ms = { sizeof(ms) };
		uint64_t budget = o.memoryBudget;
		if (GlobalMemoryStatusEx(&ms))
		{
			const uint64_t space = ms.ullAvailVirtual > kLeaveFree ? ms.ullAvailVirtual - kLeaveFree : 0;
			budget = (std::min)(budget, (std::min)(space, ms.ullAvailPhys / 2));
			if (freeSpace)
				*freeSpace = ms.ullAvailVirtual;
		}
		return budget;
	}

	// How many blocks of `size` bytes the free address space holds, each in one piece. The LZMA
	// encoder takes its hash and links in one allocation (160 MB with a 16 MB dictionary): in the game,
	// 700 MB free below 2 GB did not hold two (2026-12-29, the export failed with two threads).
	int Fit(uint64_t size)
	{
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		int count = 0;
		for (uintptr_t at = (uintptr_t)si.lpMinimumApplicationAddress; at < (uintptr_t)si.lpMaximumApplicationAddress;)
		{
			MEMORY_BASIC_INFORMATION mbi;
			if (!VirtualQuery((void*)at, &mbi, sizeof(mbi)) || mbi.RegionSize == 0)
				break;
			if (mbi.State == MEM_FREE)
				count += (int)(mbi.RegionSize / size);
			at = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
		}
		return count;
	}

	int Threads(const Options& o, uint64_t perThread, uint64_t inOnePiece, Stats& st)
	{
		const uint64_t budget = Budget(o, &st.freeSpace);
		st.budget = budget;
		if (o.threads > 0)
			return o.threads;
		const int cores = (std::max)(Cores() - 1, 1);
		const int byMemory = (int)(std::max)(budget / (std::max)(perThread, (uint64_t)1), (uint64_t)1);
		// leave one such piece to the game
		const int byPieces = inOnePiece ? (std::max)(Fit(inOnePiece) - 1, 1) : cores;
		return (std::min)((std::min)(cores, byMemory), byPieces);
	}

	// Packing threads share this: each LZMA encode holds it shared; one that ran out of memory waits
	// for the others' encodes to finish and tries again alone.
	std::shared_mutex g_encodeGate;

	Error CompressGated(const Bytes& rle, const Options& o, unsigned char props[5], Bytes& packed, const std::atomic<bool>* cancel)
	{
		{
			std::shared_lock<std::shared_mutex> shared(g_encodeGate);
			const Error e = Compress(rle, o, props, packed, cancel);
			if (e != Error::Memory)
				return e;
		}
		std::unique_lock<std::shared_mutex> alone(g_encodeGate);
		if (cancel && *cancel)
			return Error::Cancelled;
		return Compress(rle, o, props, packed, cancel);
	}

	// Options::smallerDict: how many packing threads to aim for, and the smallest dictionary it goes to.
	constexpr int kWantThreads = 3;
	constexpr uint32_t kSmallestAutoDict = 4u << 20;

	// Memory a packing thread takes: the LZMA encoder (bt4: 4-byte hash and two links a dictionary byte,
	// the window) and a block's buffers (its zero runs, the replays being read, the packed result
	// waiting its turn). Measured 2026-12-29 on a 1019-replay bot (peak private bytes, 1 vs 2 threads):
	// 166 MB a thread with a 16 MB dictionary, 139 MB with 8 MB, 92 MB with 4 MB; this estimate is a
	// little above each (224 / 144 / 104).
	uint64_t EncodeMemory(const Options& o)
	{
		return (uint64_t)o.dictSize * 10 + (uint64_t)o.blockSize * 3 + (16ull << 20);
	}
	// Its biggest single allocation: the match finder's hash and links (bt4, numHashBytes 4).
	uint64_t EncodePiece(const Options& o)
	{
		return (uint64_t)o.dictSize * 10;
	}

	bool ValidName(const std::string& name)
	{
		if (name.empty() || name.size() >= 64 || name == "." || name == ".." || name.back() == '.' || name.back() == ' ')
			return false;
		for (unsigned char c : name)
			if (c < 32 || strchr("\\/:*?\"<>|", c))
				return false;
		const std::wstring w = ToUtf16(name);
		return !w.empty() && ToUtf8(w) == name;
	}

	Bytes HeaderBytes(uint64_t steamId, int32_t character, const std::vector<FileEntry>& files, uint32_t blockCount)
	{
		Bytes b;
		Put(b, kMagic, 8);
		PutValue(b, kVersion);
		PutValue(b, steamId);
		PutValue(b, character);
		PutValue(b, (uint32_t)files.size());
		PutValue(b, blockCount);
		for (const FileEntry& f : files)
		{
			PutValue(b, (uint8_t)f.name.size());
			Put(b, f.name.data(), f.name.size());
			PutValue(b, f.size);
			PutValue(b, f.writeTime);
			Put(b, f.sha256, 32);
		}
		const uint32_t crc = (uint32_t)mz_crc32(MZ_CRC32_INIT, b.data(), b.size());
		PutValue(b, crc);
		return b;
	}

	struct Block
	{
		uint32_t file = 0;
		uint8_t kind = 0;
		uint64_t rawSize = 0;
		uint32_t rleSize = 0;
		unsigned char props[5] = {};
		Bytes packed;
	};

	struct EncodeOut
	{
		Error error = Error::None;
		std::vector<Block> blocks;
		uint64_t sourceBytes = 0, segments = 0, stored = 0, raw = 0;
	};

	// A piece of a file for an encode job: a whole replay (header + deflate stream) or bytes as they are.
	struct Piece { size_t at, length; bool segment; };
}

bool IsPacked(const std::wstring& name)
{
	// This PC's working files, never part of the bot:
	//  - files half written: *.tmp, *.part, *.new, *.defrag, *.importing
	//  - a step's test plans and where it stood (made again whenever the step runs): *_plan.txt*,
	//    route_s/o/x1/x2.txt, route_next_*, route_resume.ini, *.done, *.partN, *.keptN, *.copyN, *.out.csv,
	//    *.commit, *.picks.bin, *.picks.jobs, *.keys, *.stop
	//  - backups beside the real file: *.before_*, *.bak, *.old, *knowngood*
	// Everything else is the bot and goes, files the mod does not know included.
	if (name.empty() || name == L"." || name == L"..")
		return false;
	for (const wchar_t* tail : { L".tmp", L".new", L".defrag", L".importing", L".done", L".out.csv", L".commit",
		L".picks.bin", L".picks.jobs", L".keys", L".stop", L".bak", L".old" })
		if (EndsWith(name, tail))
			return false;
	for (const wchar_t* piece : { L"part", L"kept", L"copy" })
		if (HasPiece(name, piece))
			return false;
	std::wstring lower = name;
	for (wchar_t& c : lower)
		c = towlower(c);
	if (lower.find(L"_plan.txt") != std::wstring::npos || lower.find(L".before") != std::wstring::npos ||
		lower.find(L"knowngood") != std::wstring::npos)
		return false;
	for (const wchar_t* plan : { L"route_s.txt", L"route_o.txt", L"route_x1.txt", L"route_x2.txt", L"route_resume.ini" })
		if (lower == plan)
			return false;
	if (StartsWith(lower, L"route_next_"))
		return false;
	return true;
}

uint32_t PeekVersion(const std::wstring& path, Error& error)
{
	Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
	if (!f.ok())
	{
		error = Error::Open;
		return 0;
	}
	unsigned char head[12];
	if (!ReadExact(f.h, head, sizeof(head)) || memcmp(head, kMagic, 8) != 0)
	{
		error = Error::NotBot;
		return 0;
	}
	uint32_t version;
	memcpy(&version, head + 8, 4);
	return version;
}

bool Write(const std::wstring& folder, uint64_t steamId, int character, const std::wstring& outPath,
	const Options& options, Progress* progress, Stats* stats, Error& error)
{
	const auto started = std::chrono::steady_clock::now();
	error = Error::None;
	Options o = options;
	o.dictSize = (std::max)(o.dictSize, 1u << 16);
	o.blockSize = (std::max)((std::min)(o.blockSize, kMaxBlockRle / 2), 1u << 20);

	// The folder's files: bot.ini first (what Inspect reads), frames.bin last.
	std::vector<FileEntry> files;
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
					continue;
				const std::wstring name = fd.cFileName;
				if (!IsPacked(name) || (o.leaveOutTestModels && (name == L"model_test.bin" || name.compare(0, 15, L"routescore_test") == 0)))
					continue;
				FileEntry e;
				e.name = ToUtf8(name);
				e.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
				e.writeTime = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
				if (ValidName(e.name) && e.size <= kMaxFileBytes)
					files.push_back(e);
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
	}
	auto rank = [](const std::string& n) { return n == "bot.ini" ? 0 : n == "frames.bin" ? 2 : 1; };
	std::sort(files.begin(), files.end(), [&](const FileEntry& a, const FileEntry& b) {
		return rank(a.name) != rank(b.name) ? rank(a.name) < rank(b.name) : a.name < b.name;
	});
	if (files.size() > kMaxFiles)
		files.resize(kMaxFiles);   // frames.bin is last: keep it
	bool hasFrames = false;
	uint64_t total = 0;
	for (const FileEntry& e : files)
	{
		hasFrames |= e.name == "frames.bin" && e.size > kSegmentHeader;
		total += e.size;
	}
	if (!hasFrames)
	{
		error = Error::NoFrames;
		return false;
	}
	if (progress)
	{
		progress->total = total;
		progress->done = 0;
	}

	const std::wstring partial = outPath + L".part";
	Handle out(CreateFileW(partial.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!out.ok())
	{
		error = Error::Write;
		return false;
	}
	const Bytes placeholder = HeaderBytes(steamId, character, files, 0);
	bool ok = WriteAll(out.h, placeholder.data(), placeholder.size());

	Stats st;
	int threads = Threads(o, EncodeMemory(o), EncodePiece(o), st);
	if (o.threads <= 0 && o.smallerDict)
	{
		// A smaller dictionary for more threads, when the address space is short (the game: ~700 MB
		// free below 2 GB at the main menu, one thread with 16 MB). The cost is small: measured on a
		// 1019-replay bot (2026-12-29), 8 MB packs 0.03% bigger (and a thread runs faster than with
		// 16 MB), 4 MB 1.2% bigger.
		const int want = (std::min)(kWantThreads, (std::max)(Cores() - 1, 1));
		Options t = o;
		while (threads < want && t.dictSize / 2 >= kSmallestAutoDict)
		{
			t.dictSize /= 2;
			Stats ts;
			const int n = Threads(t, EncodeMemory(t), EncodePiece(t), ts);
			if (n > threads)
			{
				threads = n;
				o.dictSize = t.dictSize;
				st = ts;
			}
		}
	}
	uint32_t blockCount = 0;
	st.threads = threads;
	st.dictSize = o.dictSize;
	if (progress)
		progress->stage = Stage_Files;
	{
		Ordered<EncodeOut> pool(threads, (size_t)threads + 1);
		auto sink = [&](EncodeOut& r) -> bool {
			if (r.error != Error::None)
			{
				error = r.error;
				return false;
			}
			for (const Block& b : r.blocks)
			{
				Bytes head;
				PutValue(head, b.file);
				PutValue(head, b.kind);
				PutValue(head, b.rawSize);
				PutValue(head, b.rleSize);
				PutValue(head, (uint32_t)b.packed.size());
				Put(head, b.props, 5);
				PutValue(head, (uint32_t)mz_crc32(MZ_CRC32_INIT, b.packed.data(), b.packed.size()));
				if (!WriteAll(out.h, head.data(), head.size()) || !WriteAll(out.h, b.packed.data(), b.packed.size()))
				{
					error = Error::Write;
					return false;
				}
				++blockCount;
				st.packedBytes += head.size() + b.packed.size();
				const std::string& n = files[b.file].name;
				if (n == "model_test.bin" || n.compare(0, 15, "routescore_test") == 0)
					st.testModelBytes += head.size() + b.packed.size();
			}
			st.segments += r.segments;
			st.segmentsStored += r.stored;
			st.rawBytes += r.raw;
			if (progress)
				progress->done += r.sourceBytes;
			return true;
		};

		for (uint32_t fi = 0; ok && fi < files.size(); ++fi)
		{
			FileEntry& e = files[fi];
			const std::wstring path = folder + L"\\" + ToUtf16(e.name);
			Handle in(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
			if (!in.ok())
			{
				error = Error::Open;
				ok = false;
				break;
			}
			Sha256 sha;
			const bool frames = e.name == "frames.bin";
			if (progress)
				progress->stage = frames ? Stage_Replays : Stage_Files;
			const bool planes = !frames && e.name.size() > 4 && _stricmp(e.name.c_str() + e.name.size() - 4, ".bin") == 0;
			// What one job takes: plain files in chunks; frames.bin in runs of replays of about a block once
			// inflated and turned into zero runs (deflate packs them ~2.5x more than the zero runs do).
			const size_t jobBytes = frames ? (std::max)(o.blockSize / 4, 1u << 16) : kPlainChunk;
			uint64_t pos = 0;
			while (ok && pos < e.size)
			{
				if (progress && progress->cancel)
				{
					error = Error::Cancelled;
					ok = false;
					break;
				}
				auto src = std::make_shared<Bytes>();
				auto pieces = std::make_shared<std::vector<Piece>>();
				try
				{
					if (!frames)
					{
						const size_t n = (size_t)(std::min)((uint64_t)jobBytes, e.size - pos);
						src->resize(n);
						if (!ReadExact(in.h, src->data(), n))
						{
							error = Error::Open;
							ok = false;
							break;
						}
						pos += n;
					}
					else
					{
						while (pos < e.size && src->size() < jobBytes)
						{
							unsigned char head[kSegmentHeader];
							bool segment = false;
							uint32_t packedLen = 0;
							if (e.size - pos >= kSegmentHeader)
							{
								LARGE_INTEGER at, back;
								at.QuadPart = (LONGLONG)pos;
								if (!ReadExact(in.h, head, kSegmentHeader))
								{
									error = Error::Open;
									ok = false;
									break;
								}
								uint32_t magic;
								memcpy(&magic, head, 4);
								packedLen = SegmentPacked(head);
								segment = magic == kSegmentMagic && packedLen <= e.size - pos - kSegmentHeader;
								if (!segment)
									SetFilePointerEx(in.h, at, &back, FILE_BEGIN);   // read it again as bytes
							}
							if (segment)
							{
								const size_t start = src->size();
								src->resize(start + kSegmentHeader + packedLen);
								memcpy(src->data() + start, head, kSegmentHeader);
								if (!ReadExact(in.h, src->data() + start + kSegmentHeader, packedLen))
								{
									error = Error::Open;
									ok = false;
									break;
								}
								pieces->push_back({ start, kSegmentHeader + (size_t)packedLen, true });
								pos += kSegmentHeader + packedLen;
							}
							else
							{
								// past the last whole replay: the rest as it is
								const size_t n = (size_t)(std::min)((uint64_t)(1u << 20), e.size - pos);
								const size_t start = src->size();
								src->resize(start + n);
								if (!ReadExact(in.h, src->data() + start, n))
								{
									error = Error::Open;
									ok = false;
									break;
								}
								pieces->push_back({ start, n, false });
								pos += n;
							}
						}
						if (!ok)
							break;
					}
				}
				catch (const std::bad_alloc&)
				{
					error = Error::Memory;
					ok = false;
					break;
				}
				sha.Add(src->data(), src->size());
				const uint32_t fileIndex = fi;
				const Options oc = o;
				const Progress* cancel = progress;
				ok = pool.Add([src, pieces, frames, planes, fileIndex, oc, cancel](EncodeOut& r) {
					try
					{
						r.sourceBytes = src->size();
						if (cancel && cancel->cancel)
						{
							r.error = Error::Cancelled;
							return;
						}
						Bytes rle;
						ZeroRunWriter zw{ rle };
						uint64_t blockRaw = 0;
						auto flush = [&](uint8_t kind) -> bool {
							zw.Flush();
							Block b;
							b.file = fileIndex;
							b.kind = kind;
							b.rawSize = blockRaw;
							b.rleSize = (uint32_t)rle.size();
							r.raw += blockRaw;
							r.error = CompressGated(rle, oc, b.props, b.packed, cancel ? &cancel->cancel : nullptr);
							if (r.error != Error::None)
								return false;
							r.blocks.push_back(std::move(b));
							rle.clear();
							blockRaw = 0;
							return true;
						};
						if (!frames)
						{
							if (planes)
							{
								Bytes t(src->size());
								ToPlanes(src->data(), src->size(), t.data());
								zw.Write(t.data(), t.size());
							}
							else
								zw.Write(src->data(), src->size());
							blockRaw = src->size();
							flush(planes ? Kind_Planes : Kind_Bytes);
							return;
						}
						Bytes inflated, again;
						for (const Piece& p : *pieces)
						{
							// a job is ~4 MB of replays, each inflated and deflated again: seconds of work
							if (cancel && cancel->cancel)
							{
								r.error = Error::Cancelled;
								return;
							}
							const unsigned char* at = src->data() + p.at;
							bool deflated = false;
							if (p.segment && Inflate(at + kSegmentHeader, p.length - kSegmentHeader, inflated))
							{
								again.clear();
								deflated = Deflate(inflated.data(), inflated.size(), again) && again.size() == p.length - kSegmentHeader &&
									memcmp(again.data(), at + kSegmentHeader, again.size()) == 0;
							}
							if (deflated)
							{
								zw.Value(Item_Deflate);
								zw.Write(at, kSegmentHeader);
								zw.Value((uint32_t)inflated.size());
								zw.Write(inflated.data(), inflated.size());
								blockRaw += 1 + kSegmentHeader + 4 + inflated.size();
							}
							else
							{
								zw.Value(Item_Stored);
								zw.Value((uint32_t)p.length);
								zw.Write(at, p.length);
								blockRaw += 1 + 4 + p.length;
								r.stored += p.segment ? 1 : 0;
							}
							r.segments += p.segment ? 1 : 0;
							if (rle.size() >= oc.blockSize && !flush(Kind_Frames))
								return;
						}
						if (blockRaw)
							flush(Kind_Frames);
					}
					catch (const std::bad_alloc&)
					{
						r.error = Error::Memory;
					}
				}, sink);
			}
			if (ok && !sha.Finish(e.sha256))
			{
				error = Error::Open;
				ok = false;
			}
		}
		// after a failure the jobs still queued finish, their results unused
		if (ok && progress)
			progress->stage = Stage_Finishing;
		if (ok)
			ok = pool.Finish(sink);
		else
			pool.Finish([](auto&) { return true; });
	}
	if (ok && error == Error::None)
	{
		const Bytes head = HeaderBytes(steamId, character, files, blockCount);
		LARGE_INTEGER zero = {};
		ok = SetFilePointerEx(out.h, zero, nullptr, FILE_BEGIN) && WriteAll(out.h, head.data(), head.size());
		if (!ok)
			error = Error::Write;
	}
	else
		ok = false;
	CloseHandle(out.h);
	out.h = INVALID_HANDLE_VALUE;
	if (!ok || !MoveFileExW(partial.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(partial.c_str());
		if (error == Error::None)
			error = Error::Write;
		return false;
	}
	st.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
	if (stats)
		*stats = st;
	return true;
}

namespace
{
	bool ParseHeader(HANDLE f, Header& header, Error& error)
	{
		header = Header();
		Bytes b(8 + 4 + 8 + 4 + 4 + 4);
		if (!ReadExact(f, b.data(), b.size()))
		{
			error = Error::NotBot;
			return false;
		}
		Reader r{ b.data(), b.size() };
		char magic[8];
		uint32_t fileCount = 0;
		r.Get(magic, 8);
		r.Value(header.version);
		if (memcmp(magic, kMagic, 8) != 0)
		{
			error = Error::NotBot;
			return false;
		}
		if (header.version != kVersion)
		{
			error = header.version > kVersion ? Error::Newer : Error::Damaged;
			return false;
		}
		r.Value(header.steamId);
		r.Value(header.character);
		r.Value(fileCount);
		r.Value(header.blockCount);
		if (!header.steamId || header.character < 0 || header.character >= 0x24 || fileCount == 0 || fileCount > kMaxFiles ||
			header.blockCount > (1u << 24))
		{
			error = Error::Damaged;
			return false;
		}
		bool sawIni = false, sawFrames = false;
		for (uint32_t i = 0; i < fileCount; ++i)
		{
			FileEntry e;
			uint8_t n = 0;
			char name[256];
			const size_t at = b.size();
			if (!ReadExact(f, &n, 1) || n == 0 || !ReadExact(f, name, n))
			{
				error = Error::CutShort;
				return false;
			}
			e.name.assign(name, n);
			unsigned char rest[8 + 8 + 32];
			if (!ReadExact(f, rest, sizeof(rest)))
			{
				error = Error::CutShort;
				return false;
			}
			memcpy(&e.size, rest, 8);
			memcpy(&e.writeTime, rest + 8, 8);
			memcpy(e.sha256, rest + 16, 32);
			b.resize(at + 1 + n + sizeof(rest));
			b[at] = n;
			memcpy(b.data() + at + 1, name, n);
			memcpy(b.data() + at + 1 + n, rest, sizeof(rest));
			if (!ValidName(e.name) || e.size > kMaxFileBytes)
			{
				error = Error::Damaged;
				return false;
			}
			const std::wstring w = ToUtf16(e.name);
			for (const FileEntry& other : header.files)
				if (_wcsicmp(ToUtf16(other.name).c_str(), w.c_str()) == 0)
				{
					error = Error::Damaged;
					return false;
				}
			sawIni |= e.name == "bot.ini";
			sawFrames |= e.name == "frames.bin" && e.size > kSegmentHeader;
			header.files.push_back(std::move(e));
		}
		uint32_t crc = 0;
		if (!ReadExact(f, &crc, 4))
		{
			error = Error::CutShort;
			return false;
		}
		if (crc != (uint32_t)mz_crc32(MZ_CRC32_INIT, b.data(), b.size()) || !sawIni || !sawFrames)
		{
			error = Error::Damaged;
			return false;
		}
		return true;
	}

	struct BlockHead
	{
		uint32_t file = 0;
		uint8_t kind = 0;
		uint64_t rawSize = 0;
		uint32_t rleSize = 0, packedSize = 0, crc = 0;
		unsigned char props[5] = {};
	};

	bool ReadBlockHead(HANDLE f, BlockHead& h)
	{
		unsigned char b[4 + 1 + 8 + 4 + 4 + 5 + 4];
		if (!ReadExact(f, b, sizeof(b)))
			return false;
		memcpy(&h.file, b, 4);
		h.kind = b[4];
		memcpy(&h.rawSize, b + 5, 8);
		memcpy(&h.rleSize, b + 13, 4);
		memcpy(&h.packedSize, b + 17, 4);
		memcpy(h.props, b + 21, 5);
		memcpy(&h.crc, b + 26, 4);
		// what the reader may allocate for it: a plain block is held whole, a frames block in replays
		return h.rleSize <= kMaxBlockRle && h.packedSize <= h.rleSize + h.rleSize / 2 + 4096 &&
			h.rawSize <= (h.kind != Kind_Frames ? (uint64_t)kMaxBlockRle : kMaxFileBytes);
	}

	struct DecodeOut
	{
		Error error = Error::None;
		uint32_t file = 0;
		Bytes bytes;
		uint64_t segments = 0, stored = 0;
	};
}

bool ReadHeader(const std::wstring& path, Header& header, std::string* botIni, Error& error)
{
	error = Error::None;
	Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
	if (!f.ok())
	{
		error = Error::Open;
		return false;
	}
	if (!ParseHeader(f.h, header, error))
		return false;
	if (!botIni)
		return true;
	botIni->clear();
	if (header.files[0].name != "bot.ini" || header.files[0].size == 0)
		return true;
	BlockHead h;
	Bytes packed, raw;
	if (!ReadBlockHead(f.h, h) || h.file != 0 || h.kind != Kind_Bytes || h.rawSize > (1u << 20) || h.rleSize > (2u << 20))
	{
		error = Error::Damaged;
		return false;
	}
	packed.resize(h.packedSize);
	if (!ReadExact(f.h, packed.data(), packed.size()))
	{
		error = Error::CutShort;
		return false;
	}
	Bytes rle;
	if (h.crc != (uint32_t)mz_crc32(MZ_CRC32_INIT, packed.data(), packed.size()) || (error = Decompress(packed, h.props, h.rleSize, rle)) != Error::None)
	{
		if (error == Error::None)
			error = Error::Damaged;
		return false;
	}
	raw.resize((size_t)h.rawSize);
	ZeroRunReader zr{ rle.data(), rle.size() };
	if (!zr.Read(raw.data(), raw.size()) || !zr.Done())
	{
		error = Error::Damaged;
		return false;
	}
	botIni->assign((const char*)raw.data(), raw.size());
	return true;
}

bool Extract(const std::wstring& path, const std::wstring& folder, const Options& options, Progress* progress,
	Stats* stats, Error& error)
{
	const auto started = std::chrono::steady_clock::now();
	error = Error::None;
	Handle f(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
		FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
	if (!f.ok())
	{
		error = Error::Open;
		return false;
	}
	Header header;
	if (!ParseHeader(f.h, header, error))
		return false;
	uint64_t total = 0;
	for (const FileEntry& e : header.files)
		total += e.size;
	if (progress)
	{
		progress->total = total;
		progress->done = 0;
	}

	struct Output
	{
		Handle h;
		std::unique_ptr<Sha256> sha;
		uint64_t written = 0;
	};
	std::vector<Output> outs(header.files.size());
	for (size_t i = 0; i < header.files.size(); ++i)
	{
		outs[i].h.h = CreateFileW((folder + L"\\" + ToUtf16(header.files[i].name)).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		outs[i].sha = std::make_unique<Sha256>();
		if (!outs[i].h.ok())
		{
			error = Error::Write;
			return false;
		}
	}

	// Decoding needs the block's zero runs, a replay and its output, no LZMA dictionary beside them:
	// measured 21 MB a thread (2026-12-29).
	Options o = options;
	Stats st;
	const int threads = Threads(o, 32ull << 20, 0, st);
	st.threads = threads;
	bool ok = true;
	{
		Ordered<DecodeOut> pool(threads, (size_t)threads + 1);
		auto sink = [&](DecodeOut& r) -> bool {
			if (r.error != Error::None)
			{
				error = r.error;
				return false;
			}
			Output& out = outs[r.file];
			if (out.written + r.bytes.size() > header.files[r.file].size)
			{
				error = Error::Damaged;
				return false;
			}
			if (!WriteAll(out.h.h, r.bytes.data(), r.bytes.size()))
			{
				error = Error::Write;
				return false;
			}
			out.sha->Add(r.bytes.data(), r.bytes.size());
			out.written += r.bytes.size();
			st.segments += r.segments;
			st.segmentsStored += r.stored;
			if (progress)
				progress->done += r.bytes.size();
			return true;
		};
		uint32_t lastFile = 0;
		for (uint32_t i = 0; ok && i < header.blockCount; ++i)
		{
			if (progress && progress->cancel)
			{
				error = Error::Cancelled;
				ok = false;
				break;
			}
			BlockHead h;
			if (!ReadBlockHead(f.h, h))
			{
				error = Error::Damaged;
				ok = false;
				break;
			}
			if (h.file >= header.files.size() || h.file < lastFile || h.kind > Kind_Planes ||
				(h.kind != Kind_Frames && h.rawSize > header.files[h.file].size) ||
				(h.kind == Kind_Frames && header.files[h.file].name != "frames.bin"))
			{
				error = Error::Damaged;
				ok = false;
				break;
			}
			lastFile = h.file;
			if (progress)
				progress->stage = h.kind == Kind_Frames ? Stage_Replays : Stage_Files;
			auto packed = std::make_shared<Bytes>();
			try { packed->resize(h.packedSize); }
			catch (const std::bad_alloc&)
			{
				error = Error::Memory;
				ok = false;
				break;
			}
			if (!ReadExact(f.h, packed->data(), packed->size()))
			{
				error = Error::CutShort;
				ok = false;
				break;
			}
			st.packedBytes += packed->size();
			st.rawBytes += h.rawSize;
			const Progress* cancel = progress;
			ok = pool.Add([packed, h, cancel](DecodeOut& r) {
				r.file = h.file;
				try
				{
					if (cancel && cancel->cancel)
					{
						r.error = Error::Cancelled;
						return;
					}
					if (h.crc != (uint32_t)mz_crc32(MZ_CRC32_INIT, packed->data(), packed->size()))
					{
						r.error = Error::Damaged;
						return;
					}
					Bytes rle;
					r.error = Decompress(*packed, h.props, h.rleSize, rle);
					packed->clear();
					packed->shrink_to_fit();
					if (r.error != Error::None)
						return;
					ZeroRunReader in{ rle.data(), rle.size() };
					if (h.kind == Kind_Bytes || h.kind == Kind_Planes)
					{
						Bytes t((size_t)h.rawSize);
						if (!in.Read(t.data(), t.size()) || !in.Done())
						{
							r.error = Error::Damaged;
							return;
						}
						if (h.kind == Kind_Bytes)
							r.bytes = std::move(t);
						else
						{
							r.bytes.resize(t.size());
							FromPlanes(t.data(), t.size(), r.bytes.data());
						}
						return;
					}
					Bytes item;
					uint64_t raw = 0;
					while (!in.Done())
					{
						if (cancel && cancel->cancel)
						{
							r.error = Error::Cancelled;
							return;
						}
						uint8_t type = 0;
						uint32_t length = 0;
						unsigned char head[kSegmentHeader];
						if (!in.Value(type))
						{
							r.error = Error::Damaged;
							return;
						}
						if (type == Item_Deflate)
						{
							if (!in.Read(head, kSegmentHeader) || !in.Value(length) || length > kMaxSegmentRaw)
							{
								r.error = Error::Damaged;
								return;
							}
							item.resize(length);
							if (!in.Read(item.data(), length))
							{
								r.error = Error::Damaged;
								return;
							}
							Put(r.bytes, head, kSegmentHeader);
							const size_t at = r.bytes.size();
							if (!Deflate(item.data(), length, r.bytes) || r.bytes.size() - at != SegmentPacked(head))
							{
								r.error = Error::Mismatch;   // this build's deflate does not give the recorder's bytes
								return;
							}
							raw += 1 + kSegmentHeader + 4 + (uint64_t)length;
							++r.segments;
						}
						else if (type == Item_Stored)
						{
							if (!in.Value(length) || length > kMaxSegmentRaw)
							{
								r.error = Error::Damaged;
								return;
							}
							const size_t at = r.bytes.size();
							r.bytes.resize(at + length);
							if (!in.Read(r.bytes.data() + at, length))
							{
								r.error = Error::Damaged;
								return;
							}
							raw += 1 + 4 + (uint64_t)length;
							++r.stored;
						}
						else
						{
							r.error = Error::Damaged;
							return;
						}
					}
					if (raw != h.rawSize)
						r.error = Error::Damaged;
				}
				catch (const std::bad_alloc&)
				{
					r.error = Error::Memory;
				}
			}, sink);
		}
		// after a failure the jobs still queued finish, their results unused
		if (ok && progress)
			progress->stage = Stage_Finishing;
		if (ok)
			ok = pool.Finish(sink);
		else
			pool.Finish([](auto&) { return true; });
	}
	if (ok && error == Error::None)
	{
		char extra;
		DWORD got = 0;
		if (ReadFile(f.h, &extra, 1, &got, nullptr) && got != 0)
		{
			error = Error::Damaged;   // something after the last block
			ok = false;
		}
	}
	else
		ok = false;
	for (size_t i = 0; ok && i < outs.size(); ++i)
	{
		unsigned char sha[32];
		if (outs[i].written != header.files[i].size || !outs[i].sha->Finish(sha) || memcmp(sha, header.files[i].sha256, 32) != 0)
		{
			error = Error::Mismatch;
			ok = false;
			break;
		}
		FILETIME ft;
		ft.dwLowDateTime = (DWORD)header.files[i].writeTime;
		ft.dwHighDateTime = (DWORD)(header.files[i].writeTime >> 32);
		SetFileTime(outs[i].h.h, nullptr, nullptr, &ft);
	}
	outs.clear();
	st.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
	if (stats)
		*stats = st;
	return ok;
}
}
