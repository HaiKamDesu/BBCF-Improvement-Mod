#include "ReplayLibrary.h"

#include "ReplayFile.h"
#include "ReplayFileManager.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotRecorder.h"
#include "Game/ReplayAi/ReplayDb.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>

extern ReplayFileManager g_rep_manager;

namespace ReplayLibrary
{
namespace
{
	constexpr size_t kHeaderBytes = 0x390 + 8;          // what the list needs of a replay file
	constexpr ULONGLONG kMinSearchGapMs = 4000;         // between two searches of the old API (each costs it ~10 s)
	constexpr ULONGLONG kMinPageGapMs = 300;            // between two pages of the database's own API (milliseconds each)
	constexpr ULONGLONG kCacheMs = 10 * 60 * 1000;      // a search's results are reused this long
	constexpr int kPageSize = 100;

	std::mutex g_mutex;
	std::shared_ptr<const Listing> g_listing[Source_Count];
	bool g_scanned[Source_Count] = {};
	std::atomic<bool> g_scanning[Source_Count];
	unsigned g_serial = 0;

	// Database search state (g_mutex).
	std::atomic<bool> g_searching{ false };
	ULONGLONG g_lastSearchMs = 0;
	DbQuery g_lastQuery;
	int g_lastPage = 0;
	// One search, page by page: only the pages looked at are fetched, each kept ten minutes.
	struct CachedSearch
	{
		std::map<int, std::vector<Item>> pages;
		std::map<int, ULONGLONG> fetchedMs;
		int matches = -1;
		int maxPage = 1;
	};
	std::map<std::string, CachedSearch> g_cache;

	// Favourites (g_mutex): what is in the favourites folder, by content and by database id.
	std::set<std::string> g_favoriteKeys;
	std::set<std::string> g_favoriteDbFiles;

	// Watch / save status.
	std::string g_status;
	bool g_statusFailed = false;
	std::wstring g_pendingWatch;      // set by a worker once a download is ready; taken by Tick
	std::atomic<bool> g_transferring{ false };

	std::shared_ptr<const Listing> Empty()
	{
		static const std::shared_ptr<const Listing> empty = std::make_shared<Listing>();
		return empty;
	}

	void SetStatus(const std::string& text, bool failed)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status = text;
		g_statusFailed = failed;
	}

	void Publish(Source source, Listing&& listing)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		listing.serial = ++g_serial;
		g_listing[source] = std::make_shared<Listing>(std::move(listing));
	}

	bool ItemFromHeader(const unsigned char* data, Item& item)
	{
		const ReplayFile* file = (const ReplayFile*)data;
		if (file->valid != 1 || file->p1_toon >= 0x24 || file->p2_toon >= 0x24)
			return false;
		wchar_t name[0x13] = {};
		memcpy(name, file->p1_name, sizeof(file->p1_name));
		item.name[0] = utf16_to_utf8(name);
		memset(name, 0, sizeof(name));
		memcpy(name, file->p2_name, sizeof(file->p2_name));
		item.name[1] = utf16_to_utf8(name);
		item.steam[0] = file->p1_steamID64;
		item.steam[1] = file->p2_steamID64;
		item.character[0] = (int)file->p1_toon;
		item.character[1] = (int)file->p2_toon;
		item.level[0] = file->p1_lvl < 1000 ? (int)file->p1_lvl + 1 : -1;
		item.level[1] = file->p2_lvl < 1000 ? (int)file->p2_lvl + 1 : -1;
		item.winner = file->winner_maybe <= 1 ? (int)file->winner_maybe : -1;
		const uint32_t* d = file->date1_int;
		if (d[0] >= 2000 && d[0] < 2200 && d[1] <= 12 && d[2] <= 31)
			item.when = (((((long long)d[0] * 100 + d[1]) * 100 + d[2]) * 100 + d[3]) * 100 + d[4]) * 100 + d[5];
		return true;
	}

	std::wstring FolderOf(Source source)
	{
		return GamePathW(source == Source_Archive ? L"Save\\Replay\\archive" : source == Source_Favorites ? L"Save\\Replay\\favorites" : L"Save\\Replay");
	}

	// The same match, wherever the file is: who, on what, when.
	std::string ContentKey(const Item& item)
	{
		char buf[128];
		sprintf_s(buf, "%lld|%llu|%llu|%d|%d", item.when, (unsigned long long)item.steam[0], (unsigned long long)item.steam[1],
			item.character[0], item.character[1]);
		return buf;
	}

	void ScanFolder(Source source)
	{
		const std::wstring folder = FolderOf(source);
		Listing listing;
		WIN32_FIND_DATAW fd;
		const HANDLE h = FindFirstFileW((folder + L"\\*.dat").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			unsigned char header[kHeaderBytes];
			do
			{
				if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					continue;
				if (_wcsicmp(fd.cFileName, L"replay_list.dat") == 0)
					continue;
				Item item;
				item.source = source;
				item.path = folder + L"\\" + fd.cFileName;
				item.fileName = utf16_to_utf8(fd.cFileName);
				FILE* f = nullptr;
				if (_wfopen_s(&f, item.path.c_str(), L"rb") != 0 || !f)
					continue;
				const size_t got = fread(header, 1, sizeof(header), f);
				fclose(f);
				if (got == sizeof(header) && ItemFromHeader(header, item))
					listing.items.push_back(std::move(item));
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		if (source == Source_Favorites)
		{
			std::set<std::string> keys, dbFiles;
			for (const Item& item : listing.items)
			{
				keys.insert(ContentKey(item));
				if (item.fileName.compare(0, 3, "db_") == 0)
					dbFiles.insert(item.fileName.substr(3));
			}
			std::lock_guard<std::mutex> lock(g_mutex);
			g_favoriteKeys.swap(keys);
			g_favoriteDbFiles.swap(dbFiles);
		}
		Publish(source, std::move(listing));
		g_scanning[source] = false;
	}

	// "Sat, 14 Nov 2026 02:40:36 GMT" -> 20261114024036
	long long ParseHttpDate(const std::string& text)
	{
		static const char* const months[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		char dayName[8] = {}, month[8] = {};
		int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
		if (sscanf_s(text.c_str(), "%7[^,], %d %7s %d %d:%d:%d", dayName, (unsigned)sizeof(dayName), &day, month, (unsigned)sizeof(month),
			&year, &hh, &mm, &ss) < 7)
			return 0;
		int m = 0;
		for (int i = 0; i < 12; ++i)
			if (_stricmp(month, months[i]) == 0)
				m = i + 1;
		return (((((long long)year * 100 + m) * 100 + day) * 100 + hh) * 100 + mm) * 100 + ss;
	}

	// "Fri, 13 Nov 2026 04:05:11 GMT" as seconds since 1970 (the text read as UTC), 0 when it is not a date.
	long long HttpDateSeconds(const std::string& text)
	{
		const long long s = ParseHttpDate(text);
		if (s <= 0)
			return 0;
		tm t = {};
		t.tm_year = (int)(s / 10000000000LL) - 1900;
		t.tm_mon = (int)(s / 100000000LL % 100) - 1;
		t.tm_mday = (int)(s / 1000000LL % 100);
		t.tm_hour = (int)(s / 10000LL % 100);
		t.tm_min = (int)(s / 100LL % 100);
		t.tm_sec = (int)(s % 100);
		const time_t v = _mkgmtime(&t);
		return v > 0 ? (long long)v : 0;
	}

	// Seconds since 1970 (UTC) as yyyymmddhhmmss in this PC's time zone (with its summer time on that date).
	long long LocalStamp(long long utcSeconds)
	{
		ULARGE_INTEGER u;
		u.QuadPart = (ULONGLONG)(utcSeconds + 11644473600LL) * 10000000ULL;
		FILETIME ft = { u.LowPart, u.HighPart };
		SYSTEMTIME st, local;
		if (!FileTimeToSystemTime(&ft, &st) || !SystemTimeToTzSpecificLocalTime(nullptr, &st, &local))
			return 0;
		return (((((long long)local.wYear * 100 + local.wMonth) * 100 + local.wDay) * 100 + local.wHour) * 100 + local.wMinute) * 100 + local.wSecond;
	}

	// A database row's times in this PC's time. The upload time is UTC. The match time is UTC on servers that
	// know the recorder's offset (recorder_tz), else the recorder's own clock: then the offset is worked out
	// from the upload, the way the server does it (the mod uploads right after the match), and a time that
	// cannot be placed stays on the recorder's clock (whenTheirClock).
	void SetDatabaseTimes(Item& item, const ReplayDb::Entry& e)
	{
		const long long up = HttpDateSeconds(e.uploaded);
		item.uploaded = up ? LocalStamp(up) : 0;
		long long played = HttpDateSeconds(e.datetime);
		bool known = false;
		int tz = 0;
		if (e.hasRecorderTz)
		{
			known = e.recorderTzKnown;
			tz = e.recorderTz;
		}
		else if (played && up)
		{
			const double diff = (double)(played - up) / 60.0;   // minutes the recorder's clock is ahead of UTC
			if (diff >= -12 * 60 - 15 && diff <= 14 * 60)
			{
				tz = (int)ceil(diff / 15.0) * 15;
				tz = (std::max)(-12 * 60, (std::min)(14 * 60, tz));
				played -= (long long)tz * 60;
				known = true;
			}
		}
		item.whenTheirClock = !known;
		item.recorderTz = tz;
		item.when = known && played ? LocalStamp(played) : ParseHttpDate(e.datetime);
	}

	std::string CacheKey(const DbQuery& q)
	{
		return std::to_string(q.characterA) + "|" + std::to_string(q.characterB) + "|" + q.player + "|" + q.playerB + "|" +
			std::to_string(q.steamA) + "|" + std::to_string(q.steamB) + "|" + std::to_string(q.winner) + "|" +
			std::to_string(q.minLevelA) + "|" + std::to_string(q.minLevelB) + "|" + std::to_string(q.dateFrom) + "|" +
			std::to_string(q.dateTo) + "|" + std::to_string(q.sort) + "|" + std::to_string(q.stage) + "|" + std::to_string(q.netplay) + "|" +
			std::to_string(q.roundsToWin) + "|" + std::to_string(q.roundTime) + "|" + std::to_string(q.stylish) + "|" +
			std::to_string(q.uploadedFrom) + "|" + std::to_string(q.uploadedTo) + "|" + q.recorderName;
	}

	// What the browser shows: page `page` of the search (while it loads, the page shown before).
	void PublishSearch(const CachedSearch& cached, int page, bool loading, const std::string& error)
	{
		Listing listing;
		listing.loading = loading;
		listing.error = error;
		auto it = cached.pages.find(page);
		if (it != cached.pages.end())
			listing.items = it->second;
		else if (loading)
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_listing[Source_Database])
				listing.items = g_listing[Source_Database]->items;
		}
		listing.matches = cached.pages.empty() ? -1 : cached.matches;
		listing.page = page;
		listing.pageCount = cached.pages.empty() ? 0 : cached.maxPage;
		listing.more = !cached.pages.empty() && page + 1 < cached.maxPage;
		Publish(Source_Database, std::move(listing));
	}

	void SearchWorker(DbQuery query, int page)
	{
		ReplayDb::Filter filter;
		if (ReplayDb::HasV2())
		{
			// The database's own API takes both sides and every filter as they are.
			filter.steamId = query.steamA;
			filter.name = query.steamA ? std::string() : query.player;
			filter.character = query.characterA;
			filter.opponentSteam = query.steamB;
			filter.opponentName = query.steamB ? std::string() : query.playerB;
			filter.opponent = query.characterB;
			filter.result = query.winner;
			filter.minLevel = query.minLevelA;
			filter.oppMinLevel = query.minLevelB;
			filter.dateFrom = query.dateFrom;
			filter.dateTo = query.dateTo;
			filter.sort = query.sort;
			filter.stage = query.stage;
			filter.netplay = query.netplay;
			filter.roundsToWin = query.roundsToWin;
			filter.roundTime = query.roundTime;
			filter.stylish = query.stylish;
			filter.uploadedFrom = query.uploadedFrom;
			filter.uploadedTo = query.uploadedTo;
			filter.recorderName = query.recorderName;
		}
		else
		{
		filter.character = query.characterA;
		filter.opponent = query.characterB;
		filter.name = query.steamA ? std::string() : query.player;
		filter.opponentName = query.steamB ? std::string() : query.playerB;
		// A chosen player is asked for by Steam ID, which finds them under every name they
		// had. The API takes one id (either side): the left player's, else the opponent's; the
		// browser then keeps the rows that fit both.
		filter.steamId = query.steamA ? query.steamA : query.steamB;
		if (!query.steamA && query.steamB)
		{
			std::swap(filter.character, filter.opponent);
			std::swap(filter.name, filter.opponentName);
		}
		// The API matches a pair either way round (strict_side is off), so when only the
		// second side was described it can simply be asked for as the first.
		if (!filter.steamId && filter.character < 0 && filter.name.empty())
		{
			std::swap(filter.character, filter.opponent);
			std::swap(filter.name, filter.opponentName);
		}
		}
		std::vector<ReplayDb::Entry> entries;
		int maxPage = 1;
		std::string error;
		int exact = -1;
		const bool ok = ReplayDb::QueryPage(filter, page, kPageSize, entries, maxPage, error, &exact);
		LOG(1, "[ReplayLibrary] database search page %d: %s, %zu replays, %d pages\n", page, ok ? "ok" : error.c_str(), entries.size(), maxPage);
		CachedSearch result;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			CachedSearch& cached = g_cache[CacheKey(query)];
			if (ok)
			{
				std::vector<Item>& items = cached.pages[page];
				items.clear();
				for (const ReplayDb::Entry& e : entries)
				{
					Item item;
					item.source = Source_Database;
					item.dbFile = e.filename;
					item.fileName = e.filename;
					item.name[0] = e.p1;
					item.name[1] = e.p2;
					item.steam[0] = e.p1Steam;
					item.steam[1] = e.p2Steam;
					item.character[0] = e.p1Char;
					item.character[1] = e.p2Char;
					item.winner = e.winner == 0 || e.winner == 1 ? e.winner : -1;
					item.level[0] = e.p1Level;
					item.level[1] = e.p2Level;
					item.colour[0] = e.p1Color;
					item.colour[1] = e.p2Color;
					item.stage = e.stage;
					item.bgm = e.bgm;
					item.netplay = e.netplay;
					item.stylish[0] = e.p1Stylish;
					item.stylish[1] = e.p2Stylish;
					item.rounds = e.rounds;
					item.matchFrames = e.matchFrames;
					SetDatabaseTimes(item, e);
					items.push_back(std::move(item));
				}
				cached.maxPage = (std::max)(1, maxPage);
				// bbreplay.ovh gives pages only: an upper bound, the last page may be short.
				cached.matches = exact >= 0 ? exact : maxPage * kPageSize;
				cached.fetchedMs[page] = GetTickCount64();
			}
			result = cached;
		}
		PublishSearch(result, page, false, ok ? std::string() : error);
		g_searching = false;
	}

	bool StartSearch(const DbQuery& query, int page, std::string& whyNot)
	{
		if (!kDatabaseEnabled)
		{
			whyNot = "the replay database is not available in this build";
			return false;
		}
		if (g_searching)
		{
			whyNot = "a search is already running";
			return false;
		}
		CachedSearch shown;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_lastQuery = query;
			g_lastPage = page;
			auto it = g_cache.find(CacheKey(query));
			// The same page of the same search, asked again within ten minutes: what is already here is the answer.
			const bool have = it != g_cache.end() && it->second.pages.count(page) &&
				GetTickCount64() - it->second.fetchedMs[page] < kCacheMs;
			if (have)
				shown = it->second;
			else
			{
				// V2State, never HasV2: this runs on the render thread (holding g_mutex), and HasV2
				// asks the server when it does not know yet - a slow or unreachable one froze
				// the game for its whole timeout (2.1 s, 12-25). The worker asks.
				const ULONGLONG gap = ReplayDb::V2State() == 1 ? kMinPageGapMs : kMinSearchGapMs;
				if (GetTickCount64() - g_lastSearchMs < gap && g_lastSearchMs)
				{
					whyNot = "wait a few seconds between searches";
					return false;
				}
				g_lastSearchMs = GetTickCount64();
				if (it != g_cache.end())
					shown = it->second;   // its page count while the new page loads
				g_searching = true;
			}
		}
		if (!g_searching)
		{
			PublishSearch(shown, page, false, std::string());
			return true;
		}
		PublishSearch(shown, page, true, std::string());
		std::thread(SearchWorker, query, page).detach();
		return true;
	}

	bool ReadWholeFile(const std::wstring& path, std::vector<unsigned char>& out)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return false;
		out.resize(sizeof(ReplayFile));
		const size_t got = fread(out.data(), 1, out.size(), f);
		fclose(f);
		return got == out.size();
	}
}

std::shared_ptr<const Listing> Get(Source source)
{
	if (source < 0 || source >= Source_Count)
		return Empty();
	if (source != Source_Database && !g_scanned[source])
	{
		g_scanned[source] = true;
		Rescan(source);
	}
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_listing[source] ? g_listing[source] : Empty();
}

void Rescan(Source source)
{
	if (source != Source_Local && source != Source_Archive && source != Source_Favorites)
		return;
	if (g_scanning[source].exchange(true))
		return;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		Listing listing = g_listing[source] ? *g_listing[source] : Listing();
		listing.loading = true;
		listing.serial = ++g_serial;
		g_listing[source] = std::make_shared<Listing>(std::move(listing));
	}
	std::thread(ScanFolder, source).detach();
}

bool SearchDatabase(const DbQuery& query, std::string& whyNot)
{
	return StartSearch(query, 0, whyNot);
}

void ShowBotReplays(const std::vector<BotReplay>& recorded, int botCharacter)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		Listing listing = g_listing[Source_Bot] ? *g_listing[Source_Bot] : Listing();
		listing.loading = true;
		listing.items.clear();
		listing.serial = ++g_serial;
		g_listing[Source_Bot] = std::make_shared<Listing>(std::move(listing));
	}
	std::thread([recorded, botCharacter]() {
		SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // a replay file each: behind the game's reads
		Listing listing;
		for (const BotReplay& r : recorded)
		{
			Item item;
			item.source = Source_Bot;
			item.fileName = r.id;
			item.dbFile = r.id[0] == 'L' ? std::string() : r.id;   // "L..." ids are files of this PC, not on the database
			item.path = ReplayDb::CachePath(r.id);
			item.learnedSide = r.side;
			// the header from the bot's training cache (ReadBotReplays): no replay file is opened here
			const bool read = r.header.size() == kHeaderBytes && ItemFromHeader((const unsigned char*)r.header.data(), item);
			if (!read)
			{
				// What the recording itself says.
				item.fileMissing = true;
				const int self = r.selfChar >= 0 ? r.selfChar : botCharacter;
				item.character[r.side] = self;
				item.character[1 - r.side] = r.oppChar;
				item.winner = r.winner < 0 ? -1 : r.winner == 0 ? r.side : 1 - r.side;
			}
			item.source = Source_Bot;
			listing.items.push_back(std::move(item));
		}
		Publish(Source_Bot, std::move(listing));
	}).detach();
}

// ---- a bot's training cache ---------------------------------------------------------------------

namespace
{
	constexpr uint32_t kTrainingCacheMagic = 0x43525442;   // "BTRC"
	constexpr uint32_t kTrainingCacheVersion = 1;
	std::mutex g_trainingCacheMutex;   // one build of a bot's cache at a time (the UI and the refresh sweep)

	bool FramesStamp(const std::wstring& framesPath, uint64_t& size, uint64_t& written)
	{
		WIN32_FILE_ATTRIBUTE_DATA a;
		if (!GetFileAttributesExW(framesPath.c_str(), GetFileExInfoStandard, &a))
			return false;
		size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
		written = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
		return true;
	}

	// The cache, if it was made from this very frames.bin (size and write time).
	bool LoadTrainingCache(const std::wstring& cachePath, uint64_t size, uint64_t written, std::vector<BotReplay>* out)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, cachePath.c_str(), L"rb") != 0 || !f)
			return false;
		struct { uint32_t magic, version; uint64_t size, written; uint32_t count; } h = {};
		bool ok = fread(&h.magic, 4, 1, f) == 1 && fread(&h.version, 4, 1, f) == 1 && fread(&h.size, 8, 1, f) == 1
			&& fread(&h.written, 8, 1, f) == 1 && fread(&h.count, 4, 1, f) == 1
			&& h.magic == kTrainingCacheMagic && h.version == kTrainingCacheVersion && h.size == size && h.written == written
			&& h.count < 1000000;
		if (ok && out)
		{
			std::vector<char> data;   // the rest of the file at once
			const long start = ftell(f);
			fseek(f, 0, SEEK_END);
			data.resize((size_t)(ftell(f) - start));
			fseek(f, start, SEEK_SET);
			ok = data.empty() || fread(data.data(), 1, data.size(), f) == data.size();
			size_t at = 0;
			auto take = [&](void* dst, size_t n) { if (!ok || at + n > data.size()) { ok = false; return; } memcpy(dst, data.data() + at, n); at += n; };
			out->clear();
			out->reserve(h.count);
			for (uint32_t i = 0; ok && i < h.count; ++i)
			{
				BotReplay r;
				uint8_t idLen = 0; int8_t side = 0, self = 0, opp = 0, winner = 0; uint16_t headerLen = 0;
				take(&idLen, 1);
				r.id.resize(idLen);
				if (idLen) take(&r.id[0], idLen);
				take(&side, 1); take(&self, 1); take(&opp, 1); take(&winner, 1);
				take(&r.frames, 4);
				take(&headerLen, 2);
				r.header.resize(headerLen);
				if (headerLen) take(&r.header[0], headerLen);
				r.side = side; r.selfChar = self; r.oppChar = opp; r.winner = winner;
				out->push_back(std::move(r));
			}
		}
		fclose(f);
		return ok;
	}

	// From frames.bin's segment headers and each replay's header in the replay cache, then saved.
	bool BuildTrainingCache(uint64_t steamId, int character, const std::wstring& cachePath, uint64_t size, uint64_t written,
		std::vector<BotReplay>& out)
	{
		const ULONGLONG started = GetTickCount64();
		std::vector<BotRecorder::Recorded> recorded;
		if (!BotRecorder::ReadRecorded(steamId, character, recorded))
			return false;
		out.clear();
		out.reserve(recorded.size());
		int headers = 0;
		for (const BotRecorder::Recorded& rec : recorded)
		{
			BotReplay r;
			r.id = rec.id; r.side = rec.side; r.selfChar = rec.selfChar; r.oppChar = rec.oppChar; r.winner = rec.winner;
			r.frames = rec.frames;
			const std::wstring path = ReplayDb::CachePath(rec.id);
			FILE* f = nullptr;
			if (!path.empty() && _wfopen_s(&f, path.c_str(), L"rb") == 0 && f)
			{
				r.header.resize(kHeaderBytes);
				if (fread(&r.header[0], 1, kHeaderBytes, f) != kHeaderBytes)
					r.header.clear();
				else
					++headers;
				fclose(f);
			}
			out.push_back(std::move(r));
		}
		// Saved only if frames.bin did not change while it was read (a recording going on).
		uint64_t size2 = 0, written2 = 0;
		if (!FramesStamp(BotData::BotFolder(steamId, character) + L"\\frames.bin", size2, written2) || size2 != size || written2 != written)
			return true;
		std::string data;
		auto put = [&data](const void* p, size_t n) { data.append((const char*)p, n); };
		const uint32_t count = (uint32_t)out.size();
		put(&kTrainingCacheMagic, 4); put(&kTrainingCacheVersion, 4); put(&size, 8); put(&written, 8); put(&count, 4);
		for (const BotReplay& r : out)
		{
			const uint8_t idLen = (uint8_t)(std::min)(r.id.size(), (size_t)255);
			const int8_t side = (int8_t)r.side, self = (int8_t)r.selfChar, opp = (int8_t)r.oppChar, winner = (int8_t)r.winner;
			const uint16_t headerLen = (uint16_t)r.header.size();
			put(&idLen, 1); put(r.id.data(), idLen);
			put(&side, 1); put(&self, 1); put(&opp, 1); put(&winner, 1);
			put(&r.frames, 4);
			put(&headerLen, 2); put(r.header.data(), headerLen);
		}
		const std::wstring temp = cachePath + L".new";
		FILE* f = nullptr;
		if (_wfopen_s(&f, temp.c_str(), L"wb") != 0 || !f)
			return true;
		const bool wrote = fwrite(data.data(), 1, data.size(), f) == data.size();
		fclose(f);
		if (!wrote || !MoveFileExW(temp.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(temp.c_str());
			return true;
		}
		LOG(1, "[ReplayLibrary] training cache made for %llu_%d: %zu replays (%d headers) in %llu ms\n",
			(unsigned long long)steamId, character, out.size(), headers, GetTickCount64() - started);
		return true;
	}
}

bool ReadBotReplays(uint64_t steamId, int character, std::vector<BotReplay>& out)
{
	out.clear();
	const std::wstring folder = BotData::BotFolder(steamId, character);
	uint64_t size = 0, written = 0;
	if (!FramesStamp(folder + L"\\frames.bin", size, written))
		return false;
	const std::wstring cachePath = folder + L"\\training_replays.cache";
	std::lock_guard<std::mutex> lock(g_trainingCacheMutex);
	if (LoadTrainingCache(cachePath, size, written, &out))
		return true;
	return BuildTrainingCache(steamId, character, cachePath, size, written, out);
}

void RefreshBotReplayCache(uint64_t steamId, int character)
{
	const std::wstring folder = BotData::BotFolder(steamId, character);
	uint64_t size = 0, written = 0;
	if (!FramesStamp(folder + L"\\frames.bin", size, written))
		return;
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	const uint64_t nowTicks = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
	if (nowTicks - written < 120ull * 10000000ull)
		return;   // written in the last two minutes: still being recorded, made when it settles
	const std::wstring cachePath = folder + L"\\training_replays.cache";
	std::lock_guard<std::mutex> lock(g_trainingCacheMutex);
	if (LoadTrainingCache(cachePath, size, written, nullptr))
		return;
	std::vector<BotReplay> replays;
	BuildTrainingCache(steamId, character, cachePath, size, written, replays);
}

bool SearchAgain(std::string& whyNot)
{
	DbQuery query;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (!g_lastSearchMs)
			return true;   // nothing was searched yet: nothing to redo
		if (g_searching)
		{
			whyNot = "a search is already running";
			return false;
		}
		query = g_lastQuery;
		// what is kept came from the other server (or is an error): ask again, at once
		g_cache.clear();
		g_lastSearchMs = 0;
	}
	return StartSearch(query, 0, whyNot);
}

bool SearchPage(int page, std::string& whyNot)
{
	DbQuery query;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		query = g_lastQuery;
		auto it = g_cache.find(CacheKey(query));
		if (it == g_cache.end() || page < 0 || page >= it->second.maxPage)
		{
			whyNot = "there is no such page";
			return false;
		}
	}
	return StartSearch(query, page, whyNot);
}

bool CanWatch(std::string& whyNot)
{
	if (!BotBuilder::CanStartHere(whyNot))
		return false;
	if (g_transferring.load())
	{
		whyNot = "a replay is being downloaded";
		return false;
	}
	return true;
}

bool ReadFileItem(const std::wstring& path, Item& item)
{
	HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return false;
	unsigned char header[kHeaderBytes] = {};
	DWORD read = 0;
	const bool ok = ReadFile(f, header, (DWORD)sizeof(header), &read, nullptr) && read == sizeof(header);
	CloseHandle(f);
	return ok && ItemFromHeader(header, item);
}

bool Watch(const Item& item, std::string& whyNot)
{
	if (!BotBuilder::CanStartHere(whyNot))
		return false;
	if (item.source != Source_Database)
	{
		if (!BotBuilder::WatchReplay(item.path, whyNot))
			return false;
		SetStatus("", false);   // started: nothing left to say (the browser closes)
		return true;
	}
	if (g_transferring.exchange(true))
	{
		whyNot = "a download is already running";
		return false;
	}
	SetStatus("Downloading the replay...", false);
	const std::string file = item.dbFile;
	std::thread([file]() {
		std::string error;
		if (ReplayDb::Download(file, error))
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_pendingWatch = ReplayDb::CachePath(file);
			g_status = "Opening the replay...";
			g_statusFailed = false;
		}
		else
			SetStatus("Could not download the replay: " + error, true);
		g_transferring = false;
	}).detach();
	return true;
}

void SaveToArchive(const Item& item)
{
	if (item.source != Source_Database || g_transferring.exchange(true))
		return;
	SetStatus("Downloading the replay...", false);
	const std::string file = item.dbFile;
	std::thread([file]() {
		std::string error;
		std::vector<unsigned char> data;
		if (!ReplayDb::Download(file, error))
			SetStatus("Could not download the replay: " + error, true);
		else if (!ReadWholeFile(ReplayDb::CachePath(file), data) || !g_rep_manager.archive_replay((ReplayFile*)data.data()))
			SetStatus("Could not save the replay to the archive.", true);
		else
		{
			SetStatus("Saved to the archive.", false);
			Rescan(Source_Archive);
		}
		g_transferring = false;
	}).detach();
}

bool IsFavorite(const Item& item)
{
	if (!g_scanned[Source_Favorites])
		Get(Source_Favorites);   // first use: read the folder
	if (item.source == Source_Favorites)
		return true;
	std::lock_guard<std::mutex> lock(g_mutex);
	if (item.source == Source_Database)
		return g_favoriteDbFiles.count(item.dbFile) != 0;
	return g_favoriteKeys.count(ContentKey(item)) != 0;
}

void SetFavorite(const Item& item, bool favorite)
{
	const std::wstring folder = FolderOf(Source_Favorites);
	if (!favorite)
	{
		// Remove the copy: the one this item is, or the one that holds the same match.
		const auto listing = Get(Source_Favorites);
		for (const Item& f : listing->items)
			if ((item.source == Source_Favorites && f.path == item.path) ||
				(item.source == Source_Database && f.fileName == "db_" + item.dbFile) ||
				(item.source != Source_Favorites && item.source != Source_Database && ContentKey(f) == ContentKey(item)))
				DeleteFileW(f.path.c_str());
		Rescan(Source_Favorites);
		return;
	}
	CreateDirectoryW(folder.c_str(), nullptr);
	if (item.source != Source_Database)
	{
		// The game reuses its replayNN.dat names, so a favourite made from one is named after the match.
		wchar_t unique[96];
		swprintf_s(unique, L"%lld_%llu_%llu.dat", item.when, (unsigned long long)item.steam[0], (unsigned long long)item.steam[1]);
		const std::wstring target = folder + L"\\" + (item.source == Source_Local ? std::wstring(unique) : utf8_to_utf16(item.fileName));
		if (!CopyFileW(item.path.c_str(), target.c_str(), FALSE))
			SetStatus("Could not copy the replay to the favourites.", true);
		Rescan(Source_Favorites);
		return;
	}
	if (g_transferring.exchange(true))
		return;
	SetStatus("Downloading the replay...", false);
	const std::string file = item.dbFile;
	std::thread([file, folder]() {
		std::string error;
		if (!ReplayDb::Download(file, error))
			SetStatus("Could not download the replay: " + error, true);
		else if (!CopyFileW(ReplayDb::CachePath(file).c_str(), (folder + L"\\db_" + utf8_to_utf16(file)).c_str(), FALSE))
			SetStatus("Could not copy the replay to the favourites.", true);
		else
		{
			SetStatus("Added to your favourites.", false);
			Rescan(Source_Favorites);
		}
		g_transferring = false;
	}).detach();
}

std::string Status(bool& failed)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	failed = g_statusFailed;
	return g_status;
}

void Tick()
{
	std::wstring path;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		path.swap(g_pendingWatch);
	}
	if (path.empty())
		return;
	std::string why;
	if (!BotBuilder::WatchReplay(path, why))
		SetStatus("Could not open the replay: " + why, true);
	else
		SetStatus("", false);   // started: "Opening the replay..." would stay up the next time the browser opens
}
}
