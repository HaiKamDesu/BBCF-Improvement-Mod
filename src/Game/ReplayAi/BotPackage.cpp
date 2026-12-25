#include "BotPackage.h"
#include "BotList.h"
#include "BotData.h"

#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace BotPackage
{
namespace
{
	const char kMagic[8] = { 'B', 'B', 'C', 'F', 'B', 'O', 'T', 1 };
	constexpr uint32_t kVersion = 1;
	const wchar_t* const kFiles[] = { L"bot.ini", L"frames.bin", L"actions.txt", L"replays.txt", L"rejected.txt", L"model.bin", L"mech.bin", L"custom.ini",
		L"scorecard.txt", L"list.txt",
		// its route models (2026-12-05: every build makes them; an older mod reads past them)
		L"routescore.bin", L"routescore_1.bin", L"routescore_2.bin", L"routescore_3.bin", L"routescore_4.bin",
		// where each step of its combos works (2026-12-09, BotPipeline Step_Edges; written after frames.bin, so it reads as current)
		L"stepedges.tsv",
		// each replay's date and colour (2026-12-23), read from the replay files where the bot was made: the
		// player who imports it has none of those files, so without these every recording was undated there -
		// no recency in its choices and another set of replays when the bot is too big to load whole - and the
		// same bot played differently on another PC
		L"dates.tsv", L"colours.tsv" };
	constexpr uint64_t kMaxFileSize = 1ull << 31;

	struct FileCloser { void operator()(FILE* f) const { if (f) fclose(f); } };
	using File = std::unique_ptr<FILE, FileCloser>;

	File OpenFile(const std::wstring& path, const wchar_t* mode)
	{
		FILE* f = nullptr;
		_wfopen_s(&f, path.c_str(), mode);
		return File(f);
	}

	struct Hasher
	{
		uint64_t h = 1469598103934665603ull;
		void Add(const void* data, size_t size)
		{
			const unsigned char* p = (const unsigned char*)data;
			for (size_t i = 0; i < size; ++i)
				h = (h ^ p[i]) * 1099511628211ull;
		}
	};

	bool WriteHashed(FILE* f, Hasher& hash, const void* data, size_t size)
	{
		hash.Add(data, size);
		return fwrite(data, 1, size, f) == size;
	}

	bool ReadHashed(FILE* f, Hasher& hash, void* data, size_t size)
	{
		if (fread(data, 1, size, f) != size)
			return false;
		hash.Add(data, size);
		return true;
	}

	bool KnownFile(const std::wstring& name)
	{
		for (const wchar_t* k : kFiles)
			if (name == k)
				return true;
		return false;
	}

	void DeleteFolder(const std::wstring& folder)
	{
		for (const wchar_t* k : kFiles)
			DeleteFileW((folder + L"\\" + k).c_str());
		RemoveDirectoryW(folder.c_str());
	}

	// Reads the package. With `folder` set, the files are written there as they go by;
	// without, they are only checked. frames.bin must start with a segment.
	bool Read(const std::string& path, Info& info, const std::wstring* folder, std::string& error)
	{
		File in = OpenFile(utf8_to_utf16(path), L"rb");
		if (!in)
		{
			error = L("the file could not be opened");
			return false;
		}
		Hasher hash;
		char magic[8];
		uint32_t version = 0, fileCount = 0;
		uint64_t steamId = 0;
		int32_t character = -1;
		if (!ReadHashed(in.get(), hash, magic, 8) || memcmp(magic, kMagic, 8) != 0)
		{
			error = L("this is not a Ghost Bot file");
			return false;
		}
		if (!ReadHashed(in.get(), hash, &version, 4) || version != kVersion)
		{
			error = L("this bot file was made by a newer version of the mod");
			return false;
		}
		if (!ReadHashed(in.get(), hash, &steamId, 8) || !ReadHashed(in.get(), hash, &character, 4) ||
			!ReadHashed(in.get(), hash, &fileCount, 4) || !steamId || character < 0 || character >= 0x24 ||
			fileCount == 0 || fileCount > 32)
		{
			error = L("the bot file is damaged");
			return false;
		}
		info.steamId = steamId;
		info.character = character;
		bool sawFrames = false;
		std::vector<char> buffer(1 << 16);
		for (uint32_t i = 0; i < fileCount; ++i)
		{
			uint8_t nameLength = 0;
			char name[64] = {};
			uint64_t size = 0;
			if (!ReadHashed(in.get(), hash, &nameLength, 1) || nameLength == 0 || nameLength >= sizeof(name) ||
				!ReadHashed(in.get(), hash, name, nameLength) || !ReadHashed(in.get(), hash, &size, 8) || size > kMaxFileSize)
			{
				error = L("the bot file is damaged");
				return false;
			}
			const std::wstring wname = utf8_to_utf16(name);
			// A file a newer mod packs and this one does not know: read past it (it is still in the checksum).
			const bool known = KnownFile(wname);
			File out;
			if (folder && known)
			{
				out = OpenFile(*folder + L"\\" + wname, L"wb");
				if (!out)
				{
					error = L("the bot could not be written to the mod's folder");
					return false;
				}
			}
			std::string ini;
			bool first = true;
			for (uint64_t left = size; left > 0;)
			{
				const size_t chunk = (size_t)(left < buffer.size() ? left : buffer.size());
				if (!ReadHashed(in.get(), hash, buffer.data(), chunk))
				{
					error = L("the bot file is cut short");
					return false;
				}
				if (first && wname == L"frames.bin")
				{
					BotData::SegmentHeader h = {};
					if (chunk >= sizeof(h))
						memcpy(&h, buffer.data(), sizeof(h));
					if (h.magic != BotData::kSegmentMagic || h.version < 1 || h.version > BotData::kSegmentVersion)
					{
						error = L("the bot file is damaged");
						return false;
					}
					sawFrames = true;
				}
				if (wname == L"bot.ini" && ini.size() < 4096)
					ini.append(buffer.data(), chunk);
				if (out && fwrite(buffer.data(), 1, chunk, out.get()) != chunk)
				{
					error = L("the bot could not be written to the mod's folder");
					return false;
				}
				first = false;
				left -= chunk;
			}
			if (wname == L"bot.ini")
			{
				auto value = [&](const char* key) {
					const size_t at = ini.find(std::string("\n") + key + "=");
					if (at == std::string::npos)
						return std::string();
					const size_t start = at + strlen(key) + 2;
					const size_t end = ini.find_first_of("\r\n", start);
					return ini.substr(start, end == std::string::npos ? std::string::npos : end - start);
				};
				info.name = value("Name");
				info.replays = atoi(value("Replays").c_str());
			}
		}
		uint64_t stored = 0;
		const uint64_t computed = hash.h;
		if (fread(&stored, 1, 8, in.get()) != 8 || stored != computed || !sawFrames)
		{
			error = L("the bot file is damaged");
			return false;
		}
		return true;
	}
}

bool Export(uint64_t steamId, int character, const std::string& path, std::string& error)
{
	const std::wstring folder = BotData::BotFolder(steamId, character);
	// every replay's date in dates.tsv first: the player importing it has none of the replay files
	BotData::FillReplayDates(folder);
	struct Entry { std::wstring name; uint64_t size; };
	std::vector<Entry> entries;
	for (const wchar_t* k : kFiles)
	{
		WIN32_FILE_ATTRIBUTE_DATA attr = {};
		if (GetFileAttributesExW((folder + L"\\" + k).c_str(), GetFileExInfoStandard, &attr) &&
			!(attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			entries.push_back({ k, ((uint64_t)attr.nFileSizeHigh << 32) | attr.nFileSizeLow });
	}
	bool hasFrames = false;
	for (const Entry& e : entries)
		hasFrames |= e.name == L"frames.bin" && e.size > sizeof(BotData::SegmentHeader);
	if (!hasFrames)
	{
		error = L("this bot has no recorded replays yet");
		return false;
	}
	const std::wstring wpath = utf8_to_utf16(path);
	const std::wstring partial = wpath + L".part";
	bool ok = false;
	{
		File out = OpenFile(partial, L"wb");
		if (!out)
		{
			error = L("the file could not be written");
			return false;
		}
		Hasher hash;
		const uint32_t version = kVersion, fileCount = (uint32_t)entries.size();
		const int32_t ch = character;
		ok = WriteHashed(out.get(), hash, kMagic, 8) && WriteHashed(out.get(), hash, &version, 4) &&
			WriteHashed(out.get(), hash, &steamId, 8) && WriteHashed(out.get(), hash, &ch, 4) &&
			WriteHashed(out.get(), hash, &fileCount, 4);
		std::vector<char> buffer(1 << 16);
		for (size_t i = 0; ok && i < entries.size(); ++i)
		{
			const std::string name = utf16_to_utf8(entries[i].name);
			const uint8_t nameLength = (uint8_t)name.size();
			File in = OpenFile(folder + L"\\" + entries[i].name, L"rb");
			ok = in && WriteHashed(out.get(), hash, &nameLength, 1) && WriteHashed(out.get(), hash, name.data(), nameLength) &&
				WriteHashed(out.get(), hash, &entries[i].size, 8);
			for (uint64_t left = entries[i].size; ok && left > 0;)
			{
				const size_t chunk = (size_t)(left < buffer.size() ? left : buffer.size());
				ok = fread(buffer.data(), 1, chunk, in.get()) == chunk && WriteHashed(out.get(), hash, buffer.data(), chunk);
				left -= chunk;
			}
		}
		const uint64_t sum = hash.h;
		ok = ok && fwrite(&sum, 1, 8, out.get()) == 8;
	}
	if (!ok || !MoveFileExW(partial.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(partial.c_str());
		error = L("the file could not be written");
		return false;
	}
	LOG(1, "[BotPackage] exported %llu_%d to %s\n", (unsigned long long)steamId, character, path.c_str());
	return true;
}

bool Inspect(const std::string& path, Info& info, std::string& error)
{
	info = Info();
	if (!Read(path, info, nullptr, error))
		return false;
	std::wstring folder = BotData::BotFolder(info.steamId, info.character);
	info.exists = GetFileAttributesW((folder + L"\\frames.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
	// A bot made from a replay search has a number of this PC (1000, 1001...), not a player's:
	// someone else's lands next to ours under a free number instead of replacing it.
	if (BotData::IsList(info.steamId) && info.exists)
	{
		info.steamId = BotList::NewKey(info.character);
		info.exists = false;
	}
	return true;
}

bool Import(const std::string& path, Info& info, std::string& error)
{
	// Checked in full first, then unpacked next to the final folder and swapped in, so a bad
	// file or a full disk never leaves half a bot (or destroys the one being replaced).
	if (!Inspect(path, info, error))
		return false;
	const std::wstring folder = BotData::BotFolder(info.steamId, info.character);
	const std::wstring incoming = folder + L".importing", old = folder + L".old";
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI\\Bots").c_str(), nullptr);
	DeleteFolder(incoming);
	if (!CreateDirectoryW(incoming.c_str(), nullptr))
	{
		error = L("the bot could not be written to the mod's folder");
		return false;
	}
	Info unpacked;
	if (!Read(path, unpacked, &incoming, error))
	{
		DeleteFolder(incoming);
		return false;
	}
	DeleteFolder(old);
	const bool hadOld = MoveFileExW(folder.c_str(), old.c_str(), 0) != 0;
	if (!MoveFileExW(incoming.c_str(), folder.c_str(), 0))
	{
		if (hadOld)
			MoveFileExW(old.c_str(), folder.c_str(), 0);
		DeleteFolder(incoming);
		error = L("the bot could not be written to the mod's folder");
		return false;
	}
	if (hadOld)
		DeleteFolder(old);
	if (BotData::IsList(info.steamId))   // its number on this PC (Inspect may have given it a free one)
		WritePrivateProfileStringW(L"Bot", L"SteamId", std::to_wstring(info.steamId).c_str(), (folder + L"\\bot.ini").c_str());
	LOG(1, "[BotPackage] imported %s (%llu_%d, %d replays) from %s\n", info.name.c_str(),
		(unsigned long long)info.steamId, info.character, info.replays, path.c_str());
	return true;
}
}
