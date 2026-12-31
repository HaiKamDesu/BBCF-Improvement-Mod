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
	// The files a version 1 package may hold (what a version 1 file is read for).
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

	// Our own scratch folders only (<bot>.importing, <bot>.old): every file in them, then the folder.
	void DeleteFolder(const std::wstring& folder)
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					DeleteFileW((folder + L"\\" + fd.cFileName).c_str());
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		RemoveDirectoryW(folder.c_str());
	}

	std::string ErrorText(BotPackageFormat::Error e)
	{
		using E = BotPackageFormat::Error;
		switch (e)
		{
		case E::Open: return L("the file could not be opened");
		case E::NotBot: return L("this is not a Ghost Bot file");
		case E::Newer: return L("this bot file was made by a newer version of the mod");
		case E::CutShort: return L("the bot file is cut short");
		case E::Write: return L("the bot could not be written to the mod's folder");
		case E::NoFrames: return L("this bot has no recorded replays yet");
		case E::Memory: return L("not enough memory to pack or unpack this bot");
		case E::Mismatch: return L("the bot did not come out exactly as it was packed");
		case E::Cancelled: return L("cancelled");
		default: return L("the bot file is damaged");
		}
	}

	// Name and Replays from a bot.ini's text.
	void ReadIni(const std::string& ini, Info& info)
	{
		auto value = [&](const char* key) {
			const std::string text = "\n" + ini;
			const size_t at = text.find(std::string("\n") + key + "=");
			if (at == std::string::npos)
				return std::string();
			const size_t start = at + strlen(key) + 2;
			const size_t end = text.find_first_of("\r\n", start);
			return text.substr(start, end == std::string::npos ? std::string::npos : end - start);
		};
		info.name = value("Name");
		info.replays = atoi(value("Replays").c_str());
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
				ReadIni(ini, info);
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

bool Export(uint64_t steamId, int character, const std::string& path, std::string& error, BotPackageFormat::Progress* progress)
{
	const std::wstring folder = BotData::BotFolder(steamId, character);
	// every replay's date in dates.tsv first: the player importing it has none of the replay files
	BotData::FillReplayDates(folder);
	BotPackageFormat::Stats stats;
	BotPackageFormat::Error e;
	if (!BotPackageFormat::Write(folder, steamId, character, utf8_to_utf16(path), BotPackageFormat::Options(), progress, &stats, e))
	{
		error = e == BotPackageFormat::Error::Open ? L("the bot's files could not be read") :
			e == BotPackageFormat::Error::Write ? L("the file could not be written") : ErrorText(e);
		LOG(1, "[BotPackage] export %llu_%d failed: %s\n", (unsigned long long)steamId, character, error.c_str());
		return false;
	}
	LOG(1, "[BotPackage] exported %llu_%d to %s: %llu replays (%llu carried as they are), %.1f MB, %.1f s on %d threads "
		"(%u MB dictionary, %.0f MB of address space free, %.0f MB given)\n", (unsigned long long)steamId, character, path.c_str(), stats.segments,
		stats.segmentsStored, stats.packedBytes / 1048576.0, stats.seconds, stats.threads, stats.dictSize >> 20, stats.freeSpace / 1048576.0,
		stats.budget / 1048576.0);
	return true;
}

bool Inspect(const std::string& path, Info& info, std::string& error)
{
	info = Info();
	BotPackageFormat::Error e = BotPackageFormat::Error::None;
	const uint32_t version = BotPackageFormat::PeekVersion(utf8_to_utf16(path), e);
	if (version == 0)
	{
		error = ErrorText(e);
		return false;
	}
	if (version == kVersion)
	{
		if (!Read(path, info, nullptr, error))
			return false;
	}
	else
	{
		BotPackageFormat::Header header;
		std::string ini;
		if (!BotPackageFormat::ReadHeader(utf8_to_utf16(path), header, &ini, e))
		{
			error = ErrorText(e);
			return false;
		}
		info.steamId = header.steamId;
		info.character = header.character;
		ReadIni(ini, info);
	}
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

bool Import(const std::string& path, Info& info, std::string& error, BotPackageFormat::Progress* progress)
{
	// Checked first, then unpacked next to the final folder (and checked file by file) and swapped
	// in, so a bad file or a full disk never leaves half a bot (or destroys the one being replaced).
	if (!Inspect(path, info, error))
		return false;
	BotPackageFormat::Error e = BotPackageFormat::Error::None;
	const uint32_t version = BotPackageFormat::PeekVersion(utf8_to_utf16(path), e);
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
	BotPackageFormat::Stats stats;
	if (version == kVersion)
	{
		Info unpacked;
		if (!Read(path, unpacked, &incoming, error))
		{
			DeleteFolder(incoming);
			return false;
		}
	}
	else if (!BotPackageFormat::Extract(utf8_to_utf16(path), incoming, BotPackageFormat::Options(), progress, &stats, e))
	{
		error = ErrorText(e);
		LOG(1, "[BotPackage] import of %s failed: %s\n", path.c_str(), error.c_str());
		DeleteFolder(incoming);
		return false;
	}
	if (progress)
		progress->stage = BotPackageFormat::Stage_Installing;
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
	LOG(1, "[BotPackage] imported %s (%llu_%d, %d replays) from %s (version %u%s)\n", info.name.c_str(),
		(unsigned long long)info.steamId, info.character, info.replays, path.c_str(), version,
		version == kVersion ? "" : FormatText(", every file checked, %.1f s on %d threads, %.0f MB of address space free",
			stats.seconds, stats.threads, stats.freeSpace / 1048576.0).c_str());
	return true;
}
}
