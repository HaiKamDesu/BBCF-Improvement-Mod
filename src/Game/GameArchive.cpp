#include "GameArchive.h"

#include "Core/utils.h"

#include "miniz.h"

#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <memory>

namespace GameArchive
{
namespace
{
	unsigned int ReadU32(const unsigned char* p) { unsigned int v; memcpy(&v, p, 4); return v; }

	// HIP encoding 0x10: 5-byte { B, G, R, A, run } records from 0x20. Cropped to the art (the
	// file is mostly transparent margin) and shrunk.
	bool DecodeImpl(const std::vector<unsigned char>& hip, Image& out, int kShrink)
	{
		if (hip.size() < 0x20 || memcmp(hip.data(), "HIP\0", 4) != 0 || hip[0x18] != 0x10)
			return false;
		const int w = (int)ReadU32(&hip[0x10]), h = (int)ReadU32(&hip[0x14]);
		if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
			return false;
		std::vector<unsigned int> full((size_t)w * h, 0);
		size_t pos = 0, i = 0x20;
		const size_t total = full.size();
		while (pos < total && i + 5 <= hip.size())
		{
			const unsigned int px = ((unsigned int)hip[i + 3] << 24) | ((unsigned int)hip[i + 2] << 16) | ((unsigned int)hip[i + 1] << 8) | hip[i];
			const size_t end = (std::min)(total, pos + hip[i + 4]);
			std::fill(full.begin() + pos, full.begin() + end, px);
			pos = end;
			i += 5;
		}
		int x0 = w, y0 = h, x1 = -1, y1 = -1;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				if ((full[(size_t)y * w + x] >> 24) > 8)
				{
					x0 = (std::min)(x0, x); x1 = (std::max)(x1, x);
					y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
				}
		if (x1 < x0 || y1 < y0)
			return false;
		const int cw = x1 - x0 + 1, ch = y1 - y0 + 1;
		out.width = (std::max)(1, cw / kShrink);
		out.height = (std::max)(1, ch / kShrink);
		out.pixels.assign((size_t)out.width * out.height, 0);
		for (int y = 0; y < out.height; ++y)
			for (int x = 0; x < out.width; ++x)
			{
				unsigned int sum[4] = { 0, 0, 0, 0 }, n = 0;
				for (int dy = 0; dy < kShrink; ++dy)
					for (int dx = 0; dx < kShrink; ++dx)
					{
						const int sx = x0 + x * kShrink + dx, sy = y0 + y * kShrink + dy;
						if (sx > x1 || sy > y1) continue;
						const unsigned int p = full[(size_t)sy * w + sx];
						for (int c = 0; c < 4; ++c) sum[c] += (p >> (c * 8)) & 0xFF;
						++n;
					}
				unsigned int v = 0;
				for (int c = 0; c < 4; ++c) v |= (n ? sum[c] / n : 0) << (c * 8);
				out.pixels[(size_t)y * out.width + x] = v;
			}
		return true;
	}

	// Walks the inflated archive as it streams past: the outer FPAC's table, then the inner
	// the inner pac's table, then copies out only the wanted HIPs. Nothing bigger than one
	// picture is ever held, though the archive inflates to 65 MB.
	class NestedReader
	{
	public:
		NestedReader(const std::map<std::string, int>& wanted, const char* inner) : m_wanted(wanted), m_inner(inner) {}

		void Feed(const unsigned char* data, size_t size)
		{
			while (size > 0 && !m_failed && !Finished())
			{
				if (m_phase < 2)
				{
					// Collecting a table: the outer one at 0, the inner one at m_innerBase.
					const unsigned long long base = m_phase == 0 ? 0 : m_innerBase;
					if (m_pos < base)
					{
						const size_t skip = (size_t)(std::min)((unsigned long long)size, base - m_pos);
						m_pos += skip; data += skip; size -= skip;
						continue;
					}
					const size_t need = m_dataStart ? m_dataStart : 0x20;
					const size_t take = (std::min)(size, need - m_head.size());
					m_head.insert(m_head.end(), data, data + take);
					m_pos += take; data += take; size -= take;
					if (m_head.size() < need)
						continue;
					if (!m_dataStart)
					{
						if (memcmp(m_head.data(), "FPAC", 4) != 0) { m_failed = true; return; }
						m_dataStart = ReadU32(&m_head[4]);
						if (m_dataStart < 0x20 || m_dataStart > 16u * 1024u * 1024u) { m_failed = true; return; }
						continue;
					}
					ParseTable(base);
					m_head.clear();
					m_dataStart = 0;
					continue;
				}

				Entry& entry = m_entries[m_next];
				if (m_pos < entry.start)
				{
					const size_t skip = (size_t)(std::min)((unsigned long long)size, entry.start - m_pos);
					m_pos += skip; data += skip; size -= skip;
					continue;
				}
				const size_t take = (size_t)(std::min)((unsigned long long)size, entry.end - m_pos);
				entry.bytes.insert(entry.bytes.end(), data, data + take);
				m_pos += take; data += take; size -= take;
				if (m_pos >= entry.end)
				{
					m_done.push_back(std::make_pair(entry.index, std::move(entry.bytes)));
					++m_next;
				}
			}
		}

		bool Failed() const { return m_failed; }
		bool Finished() const { return m_phase == 2 && m_next >= m_entries.size(); }
		std::vector<std::pair<int, std::vector<unsigned char>>> TakeDone()
		{
			std::vector<std::pair<int, std::vector<unsigned char>>> done;
			done.swap(m_done);
			return done;
		}

	private:
		struct Entry { int index; unsigned long long start, end; std::vector<unsigned char> bytes; };

		void ParseTable(unsigned long long base)
		{
			const unsigned int count = ReadU32(&m_head[0x0C]);
			const unsigned int nameField = ReadU32(&m_head[0x14]);
			if (count == 0 || nameField < 4 || nameField > 256) { m_failed = true; return; }
			const size_t stride = (m_dataStart - 0x20) / count;
			if (stride < nameField + 12) { m_failed = true; return; }
			for (unsigned int i = 0; i < count; ++i)
			{
				const unsigned char* e = &m_head[0x20 + i * stride];
				const std::string name((const char*)e, strnlen((const char*)e, nameField));
				const unsigned long long start = base + m_dataStart + ReadU32(e + nameField + 4);
				const unsigned long long end = start + ReadU32(e + nameField + 8);
				if (m_phase == 0)
				{
					if (name == m_inner) { m_innerBase = start; m_phase = 1; return; }
					continue;
				}
				auto it = m_wanted.find(name);
				if (it != m_wanted.end())
					m_entries.push_back({ it->second, start, end, {} });
			}
			if (m_phase == 0) { m_failed = true; return; }
			std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) { return a.start < b.start; });
			m_phase = 2;
			if (m_entries.empty()) m_failed = true;
		}

		const std::map<std::string, int>& m_wanted;
		std::string m_inner;
		int m_phase = 0;                 // 0 outer table, 1 inner table, 2 copying
		unsigned long long m_pos = 0, m_innerBase = 0;
		size_t m_dataStart = 0;
		std::vector<unsigned char> m_head;
		std::vector<Entry> m_entries;
		size_t m_next = 0;
		std::vector<std::pair<int, std::vector<unsigned char>>> m_done;
		bool m_failed = false;
	};

}

bool ReadNested(const std::wstring& relPath, const char* innerPac, const std::map<std::string, int>& wanted,
	const std::function<void(int index, std::vector<unsigned char>& bytes)>& onEntry)
{
		const std::wstring path = GamePathW(relPath);
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		bool ok = file != INVALID_HANDLE_VALUE;
		if (ok)
		{
			NestedReader reader(wanted, innerPac);
			std::vector<unsigned char> chunk(1u << 20);
			std::unique_ptr<tinfl_decompressor> inflater(new tinfl_decompressor);
			tinfl_init(inflater.get());
			std::vector<unsigned char> window(TINFL_LZ_DICT_SIZE);
			size_t windowPos = 0;
			bool header = true, done = false;
			while (!done && ok)
			{
				DWORD got = 0;
				if (!::ReadFile(file, chunk.data(), (DWORD)chunk.size(), &got, nullptr) || got == 0)
					break;
				size_t inPos = 0;
				if (header)
				{
					// "DFASFPAC", sizes, then one zlib stream over the whole FPAC.
					if (got < 0x10 || memcmp(chunk.data(), "DFASFPAC", 8) != 0) { ok = false; break; }
					inPos = 0x10;
					header = false;
				}
				while (inPos < got && !done)
				{
					size_t inBytes = got - inPos;
					size_t outBytes = TINFL_LZ_DICT_SIZE - windowPos;
					const tinfl_status status = tinfl_decompress(inflater.get(), &chunk[inPos], &inBytes,
						window.data(), window.data() + windowPos, &outBytes,
						TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT);
					inPos += inBytes;
					reader.Feed(window.data() + windowPos, outBytes);
					for (auto& item : reader.TakeDone())
						onEntry(item.first, item.second);
					windowPos = (windowPos + outBytes) & (TINFL_LZ_DICT_SIZE - 1);
					if (reader.Failed() || status < TINFL_STATUS_DONE) { ok = false; break; }
					if (reader.Finished() || status == TINFL_STATUS_DONE) { done = true; break; }
				}
			}
			CloseHandle(file);
			if (reader.Failed())
				ok = false;
		}
		return ok;
}

bool DecodeHip(const std::vector<unsigned char>& hip, Image& out, int shrink)
{
	return DecodeImpl(hip, out, (std::max)(1, shrink));
}

bool DecodeHipRaw(const std::vector<unsigned char>& hip, Image& out, int x0, int y0, int w, int h)
{
	if (hip.size() < 0x20 || memcmp(hip.data(), "HIP\0", 4) != 0 || hip[0x18] != 0x10)
		return false;
	const int fw = (int)ReadU32(&hip[0x10]), fh = (int)ReadU32(&hip[0x14]);
	if (fw <= 0 || fh <= 0 || fw > 8192 || fh > 8192)
		return false;
	if (w < 0) { w = fw; }
	if (h < 0) { h = fh; }
	out.width = w;
	out.height = h;
	out.pixels.assign((size_t)w * h, 0);
	const unsigned long long total = (unsigned long long)fw * fh;
	unsigned long long pos = 0;
	size_t i = 0x20;
	while (pos < total && i + 5 <= hip.size())
	{
		const unsigned int px = ((unsigned int)hip[i + 3] << 24) | ((unsigned int)hip[i + 2] << 16) | ((unsigned int)hip[i + 1] << 8) | hip[i];
		unsigned long long end = pos + hip[i + 4];
		if (end > total) end = total;
		// Copy only the part of this run inside the window, row by row.
		while (pos < end)
		{
			const int sy = (int)(pos / fw), sx = (int)(pos % fw);
			const unsigned long long rowEnd = (unsigned long long)(sy + 1) * fw;
			const unsigned long long segEnd = end < rowEnd ? end : rowEnd;
			const int ty = sy - y0;
			if (ty >= 0 && ty < h)
			{
				const int a = (std::max)(sx, x0), b = (std::min)((int)(sx + (segEnd - pos)), x0 + w);
				for (int x = a; x < b; ++x)
					out.pixels[(size_t)ty * w + (x - x0)] = px;
			}
			pos = segEnd;
		}
		i += 5;
	}
	return true;
}

namespace
{
	bool FindInFpac(const unsigned char* data, size_t size, const std::string& name, std::vector<unsigned char>& out, int depth)
	{
		if (depth > 4 || size < 0x20 || memcmp(data, "FPAC", 4) != 0)
			return false;
		const unsigned int dataStart = ReadU32(data + 4), count = ReadU32(data + 0x0C), nameField = ReadU32(data + 0x14);
		if (count == 0 || nameField < 4 || nameField > 256 || dataStart > size)
			return false;
		const size_t stride = (dataStart - 0x20) / count;
		for (unsigned int k = 0; k < count; ++k)
		{
			const unsigned char* e = data + 0x20 + k * stride;
			if (e + nameField + 12 > data + size)
				return false;
			const std::string entry((const char*)e, strnlen((const char*)e, nameField));
			const size_t off = (size_t)dataStart + ReadU32(e + nameField + 4), len = ReadU32(e + nameField + 8);
			if (off + len > size)
				continue;
			if (entry == name)
			{
				out.assign(data + off, data + off + len);
				return true;
			}
			if (len >= 4 && memcmp(data + off, "FPAC", 4) == 0 && FindInFpac(data + off, len, name, out, depth + 1))
				return true;
		}
		return false;
	}
}

bool ReadFile(const std::wstring& relPath, const std::string& name, std::vector<unsigned char>& out)
{
	HANDLE file = CreateFileW(GamePathW(relPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	std::vector<unsigned char> raw;
	if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 32ll * 1024 * 1024)
	{
		raw.resize((size_t)size.QuadPart);
		DWORD got = 0;
		if (!::ReadFile(file, raw.data(), (DWORD)raw.size(), &got, nullptr) || got != raw.size())
			raw.clear();
	}
	CloseHandle(file);
	if (raw.size() < 0x10)
		return false;
	if (memcmp(raw.data(), "DFASFPAC", 8) == 0)
	{
		size_t inflatedSize = 0;
		void* inflated = tinfl_decompress_mem_to_heap(raw.data() + 0x10, (std::min)((size_t)ReadU32(&raw[0x0C]), raw.size() - 0x10),
			&inflatedSize, TINFL_FLAG_PARSE_ZLIB_HEADER);
		if (!inflated)
			return false;
		const bool found = FindInFpac((const unsigned char*)inflated, inflatedSize, name, out, 0);
		mz_free(inflated);
		return found;
	}
	return FindInFpac(raw.data(), raw.size(), name, out, 0);
}

namespace
{
	void WalkFpac(const unsigned char* data, size_t size, int depth,
		const std::function<void(const std::string& name, const unsigned char* data, size_t size)>& onFile)
	{
		if (depth > 4 || size < 0x20 || memcmp(data, "FPAC", 4) != 0)
			return;
		const unsigned int dataStart = ReadU32(data + 4), count = ReadU32(data + 0x0C), nameField = ReadU32(data + 0x14);
		if (count == 0 || nameField < 4 || nameField > 256 || dataStart > size || dataStart < 0x20)
			return;
		const size_t stride = (dataStart - 0x20) / count;
		if (stride < nameField + 12)
			return;
		for (unsigned int k = 0; k < count; ++k)
		{
			const unsigned char* e = data + 0x20 + k * stride;
			if (e + nameField + 12 > data + size)
				return;
			const std::string entry((const char*)e, strnlen((const char*)e, nameField));
			const size_t off = (size_t)dataStart + ReadU32(e + nameField + 4), len = ReadU32(e + nameField + 8);
			if (off + len > size)
				continue;
			if (len >= 4 && memcmp(data + off, "FPAC", 4) == 0)
				WalkFpac(data + off, len, depth + 1, onFile);
			else
				onFile(entry, data + off, len);
		}
	}
}

bool ForEachFile(const std::wstring& relPath,
	const std::function<void(const std::string& name, const unsigned char* data, size_t size)>& onFile)
{
	HANDLE file = CreateFileW(GamePathW(relPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size;
	std::vector<unsigned char> raw;
	if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 32ll * 1024 * 1024)
	{
		raw.resize((size_t)size.QuadPart);
		DWORD got = 0;
		if (!::ReadFile(file, raw.data(), (DWORD)raw.size(), &got, nullptr) || got != raw.size())
			raw.clear();
	}
	CloseHandle(file);
	if (raw.size() < 0x20)
		return false;
	if (memcmp(raw.data(), "DFASFPAC", 8) != 0)
	{
		if (memcmp(raw.data(), "FPAC", 4) != 0)
			return false;
		WalkFpac(raw.data(), raw.size(), 0, onFile);
		return true;
	}
	size_t inflatedSize = 0;
	void* inflated = tinfl_decompress_mem_to_heap(raw.data() + 0x10, (std::min)((size_t)ReadU32(&raw[0x0C]), raw.size() - 0x10),
		&inflatedSize, TINFL_FLAG_PARSE_ZLIB_HEADER);
	if (!inflated)
		return false;
	const bool ok = inflatedSize >= 0x20 && memcmp(inflated, "FPAC", 4) == 0;
	if (ok)
		WalkFpac((const unsigned char*)inflated, inflatedSize, 0, onFile);
	mz_free(inflated);
	return ok;
}

unsigned long long FilesKey(const std::vector<std::wstring>& relPaths, unsigned int formatVersion)
{
	// FNV-1a over each file's size and last-write time: any change to a source file (a game
	// update) gives another key.
	unsigned long long h = 1469598103934665603ull ^ formatVersion;
	auto mix = [&](unsigned long long v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFF; h *= 1099511628211ull; } };
	for (const std::wstring& rel : relPaths)
	{
		WIN32_FILE_ATTRIBUTE_DATA info;
		if (GetFileAttributesExW(GamePathW(rel).c_str(), GetFileExInfoStandard, &info))
		{
			mix(((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow);
			mix(((unsigned long long)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime);
		}
		else
		{
			mix(0xFFFFFFFFull);
		}
	}
	return h;
}

namespace
{
	std::wstring CachePath(const wchar_t* name)
	{
		CreateDirectoryW(GamePathW(L"BBCF_IM\\cache").c_str(), nullptr);
		return GamePathW(std::wstring(L"BBCF_IM\\cache\\") + name);
	}
	const unsigned int kCacheMagic = 0x43494D42;   // "BMIC"
}

bool LoadImageCache(const wchar_t* name, unsigned long long key, std::vector<std::pair<std::string, Image>>& out)
{
	// These caches are a few MB and the overlay shows their pictures the moment F1 opens. Their
	// callers run on BackgroundIo's thread, at the system's background I/O priority, and on a
	// hard drive that priority waits behind every read the game makes while it boots: 4.5 MB of
	// stage pictures took 47 s and the song pictures 52 s (Kam, 2026-12-19), so the stage card
	// sat empty for most of a minute. The read itself runs at normal priority; whatever the
	// thread does next goes back to background.
	struct NormalIoPriority
	{
		bool lifted = SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END) != 0;   // fails harmlessly off background mode
		~NormalIoPriority() { if (lifted) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN); }
	} normalIo;
	out.clear();
	HANDLE file = CreateFileW(CachePath(name).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	std::vector<unsigned char> raw;
	LARGE_INTEGER size;
	if (GetFileSizeEx(file, &size) && size.QuadPart > 24 && size.QuadPart < 64ll * 1024 * 1024)
	{
		raw.resize((size_t)size.QuadPart);
		DWORD got = 0;
		if (!::ReadFile(file, raw.data(), (DWORD)raw.size(), &got, nullptr) || got != raw.size())
			raw.clear();
	}
	CloseHandle(file);
	// { magic, key (8), uncompressed size, then zlib }
	if (raw.size() < 16 + 4 || ReadU32(&raw[0]) != kCacheMagic)
		return false;
	unsigned long long stored;
	memcpy(&stored, &raw[4], 8);
	if (stored != key)
		return false;
	mz_ulong plainSize = ReadU32(&raw[12]);
	std::vector<unsigned char> plain(plainSize);
	if (mz_uncompress(plain.data(), &plainSize, raw.data() + 16, (mz_ulong)(raw.size() - 16)) != MZ_OK)
		return false;
	// Entries: { u32 nameLen, name, u32 width, u32 height, pixels }
	size_t pos = 0;
	while (pos + 4 <= plainSize)
	{
		const unsigned int nameLen = ReadU32(&plain[pos]); pos += 4;
		if (nameLen > 256 || pos + nameLen + 8 > plainSize) return false;
		std::string entryName((const char*)&plain[pos], nameLen); pos += nameLen;
		Image img;
		img.width = (int)ReadU32(&plain[pos]); img.height = (int)ReadU32(&plain[pos + 4]); pos += 8;
		const size_t bytes = (size_t)img.width * img.height * 4;
		if (img.width < 0 || img.height < 0 || pos + bytes > plainSize) return false;
		img.pixels.resize((size_t)img.width * img.height);
		memcpy(img.pixels.data(), &plain[pos], bytes);
		pos += bytes;
		out.emplace_back(std::move(entryName), std::move(img));
	}
	return !out.empty();
}

void SaveImageCache(const wchar_t* name, unsigned long long key, const std::vector<std::pair<std::string, Image>>& images)
{
	std::vector<unsigned char> plain;
	auto put32 = [&](unsigned int v) { plain.insert(plain.end(), (unsigned char*)&v, (unsigned char*)&v + 4); };
	for (const auto& entry : images)
	{
		put32((unsigned int)entry.first.size());
		plain.insert(plain.end(), entry.first.begin(), entry.first.end());
		put32((unsigned int)entry.second.width);
		put32((unsigned int)entry.second.height);
		const unsigned char* px = (const unsigned char*)entry.second.pixels.data();
		plain.insert(plain.end(), px, px + entry.second.pixels.size() * 4);
	}
	mz_ulong packedSize = mz_compressBound((mz_ulong)plain.size());
	std::vector<unsigned char> out(16 + packedSize);
	if (mz_compress2(out.data() + 16, &packedSize, plain.data(), (mz_ulong)plain.size(), 1) != MZ_OK)
		return;
	memcpy(&out[0], &kCacheMagic, 4);
	memcpy(&out[4], &key, 8);
	const unsigned int plainSize = (unsigned int)plain.size();
	memcpy(&out[12], &plainSize, 4);
	out.resize(16 + packedSize);
	// Written to a temporary file and moved into place, so a crash mid-write never leaves a
	// half cache that would be read next time.
	const std::wstring path = CachePath(name), temp = path + L".tmp";
	HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;
	DWORD written = 0;
	const bool ok = ::WriteFile(file, out.data(), (DWORD)out.size(), &written, nullptr) && written == out.size();
	CloseHandle(file);
	if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		DeleteFileW(temp.c_str());
}
}
