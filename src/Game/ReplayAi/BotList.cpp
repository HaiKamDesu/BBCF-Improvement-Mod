#include "BotList.h"

#include "BotData.h"
#include "ReplayDb.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayFiles/ReplayFile.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>

namespace BotList
{
namespace
{
	std::mutex g_mutex;
	Status g_status;
	std::atomic<bool> g_cancel{ false };

	std::string Lower(std::string s)
	{
		for (char& ch : s)
			if ((unsigned char)ch < 0x80)
				ch = (char)tolower((unsigned char)ch);
		return s;
	}

	bool NameFits(const std::string& typed, const std::string& name)
	{
		return typed.empty() || Lower(name).find(Lower(typed)) != std::string::npos;
	}

	// The constraints on one side of the search ("first player" or "opponent").
	bool SideFits(uint64_t steamWanted, const std::string& nameWanted, int charWanted, int minLevel,
		uint64_t steam, const std::string& name, int character, int level)
	{
		if (steamWanted ? steam != steamWanted : !NameFits(nameWanted, name)) return false;
		if (charWanted >= 0 && character != charWanted) return false;
		if (minLevel > 0 && level < minLevel) return false;
		return true;
	}

	std::wstring ListPath(uint64_t key, int character) { return BotData::BotFolder(key, character) + L"\\list.txt"; }
}

int SideFor(const Criteria& c, int botCharacter, const uint64_t steam[2], const std::string name[2], const int character[2], const int level[2])
{
	// The bot learns the search's first player, unless it plays the opponent's character (and
	// not the first player's): then the opponent.
	const bool learnB = c.characterB == botCharacter && c.characterA != botCharacter;
	for (int s = 0; s < 2; ++s)
	{
		const int o = 1 - s;
		if (character[s] != botCharacter)
			continue;
		const bool aOnS = SideFits(c.steamA, c.player, c.characterA, c.minLevelA, steam[s], name[s], character[s], level[s]) &&
			SideFits(c.steamB, c.playerB, c.characterB, c.minLevelB, steam[o], name[o], character[o], level[o]);
		const bool aOnO = SideFits(c.steamA, c.player, c.characterA, c.minLevelA, steam[o], name[o], character[o], level[o]) &&
			SideFits(c.steamB, c.playerB, c.characterB, c.minLevelB, steam[s], name[s], character[s], level[s]);
		if (learnB ? aOnO : aOnS)
			return s;
	}
	return -1;
}

uint64_t NewKey(int botCharacter)
{
	for (uint64_t key = BotData::kListBase; key < BotData::kListEnd; ++key)
		if (GetFileAttributesW(BotData::BotFolder(key, botCharacter).c_str()) == INVALID_FILE_ATTRIBUTES)
			return key;
	return 0;
}

std::string CacheLocalFile(const std::wstring& path)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
		return std::string();
	std::vector<unsigned char> data(sizeof(ReplayFile));
	const size_t got = fread(data.data(), 1, data.size(), f);
	fclose(f);
	if (got != data.size())
		return std::string();
	// FNV-1a 64 of the whole file: the same file always gets the same id.
	uint64_t h = 1469598103934665603ull;
	for (unsigned char b : data)
	{
		h ^= b;
		h *= 1099511628211ull;
	}
	char id[40];
	sprintf_s(id, "L%016llx.dat", (unsigned long long)h);
	const std::wstring cache = ReplayDb::CachePath(id);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI\\Cache").c_str(), nullptr);
	if (GetFileAttributesW(cache.c_str()) == INVALID_FILE_ATTRIBUTES && !CopyFileW(path.c_str(), cache.c_str(), TRUE))
		return std::string();
	return id;
}

bool WriteList(uint64_t key, int botCharacter, const std::string& title, const std::vector<Pick>& picks, std::string& whyNot)
{
	if (!BotData::IsList(key) || botCharacter < 0 || picks.empty())
	{
		whyNot = "nothing to make a bot from";
		return false;
	}
	const std::wstring folder = BotData::BotFolder(key, botCharacter);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI\\Bots").c_str(), nullptr);
	CreateDirectoryW(folder.c_str(), nullptr);
	FILE* f = nullptr;
	if (_wfopen_s(&f, ListPath(key, botCharacter).c_str(), L"wb") != 0 || !f)
	{
		whyNot = "could not write the bot's list of replays";
		return false;
	}
	for (const Pick& p : picks)
		fprintf(f, "%s %d %d %d %d\n", p.id.c_str(), p.side, p.winner, p.character[0], p.character[1]);
	fclose(f);
	BotData::WriteCustom(key, botCharacter, L"Title", utf8_to_utf16(title));
	return true;
}

std::vector<Pick> ReadList(uint64_t key, int botCharacter)
{
	// Any bot may have one: a list bot's is what it is made of; a player's bot gets one when
	// replays from a search are added to it (Add replays > From a replay search) or when its
	// replays are recorded again (BotBuilder::StartRerecord).
	std::vector<Pick> out;
	FILE* f = nullptr;
	if (_wfopen_s(&f, ListPath(key, botCharacter).c_str(), L"rb") != 0 || !f)
		return out;
	char line[256];
	while (fgets(line, sizeof(line), f))
	{
		Pick p;
		char id[64] = {};
		if (sscanf_s(line, "%63s %d %d %d %d", id, (unsigned)sizeof(id), &p.side, &p.winner, &p.character[0], &p.character[1]) >= 2)
		{
			p.id = id;
			out.push_back(p);
		}
	}
	fclose(f);
	return out;
}

int AppendList(uint64_t key, int botCharacter, const std::vector<Pick>& picks)
{
	std::vector<Pick> have = ReadList(key, botCharacter);
	std::set<std::string> ids;
	for (const Pick& p : have)
		ids.insert(p.id);
	FILE* f = nullptr;
	if (_wfopen_s(&f, ListPath(key, botCharacter).c_str(), L"ab") != 0 || !f)
		return 0;
	int added = 0;
	for (const Pick& p : picks)
		if (ids.insert(p.id).second)
		{
			fprintf(f, "%s %d %d %d %d\n", p.id.c_str(), p.side, p.winner, p.character[0], p.character[1]);
			++added;
		}
	fclose(f);
	return added;
}

bool StartListing(const Criteria& c, int botCharacter, int maxCount, std::string& whyNot)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_status.running)
		{
			whyNot = "already listing replays";
			return false;
		}
		g_status = Status();
		g_status.running = true;
	}
	g_cancel = false;
	std::thread([c, botCharacter, maxCount]() {
		ReplayDb::Filter filter;
		filter.steamId = c.steamA;
		filter.name = c.steamA ? std::string() : c.player;
		filter.character = c.characterA;
		filter.opponentSteam = c.steamB;
		filter.opponentName = c.steamB ? std::string() : c.playerB;
		filter.opponent = c.characterB;
		filter.result = c.winner;
		filter.minLevel = c.minLevelA;
		filter.oppMinLevel = c.minLevelB;
		filter.dateFrom = c.dateFrom;
		filter.dateTo = c.dateTo;
		filter.sort = c.sort;
		const int perPage = ReplayDb::HasV2() ? 500 : 100;
		std::vector<Pick> picks;
		std::set<std::string> seen;
		std::string error;
		int maxPage = 1, exact = -1;
		for (int page = 0; page < maxPage && (int)picks.size() < maxCount && !g_cancel; ++page)
		{
			std::vector<ReplayDb::Entry> entries;
			if (!ReplayDb::QueryPage(filter, page, perPage, entries, maxPage, error, &exact))
				break;
			if (entries.empty())
				break;
			for (const ReplayDb::Entry& e : entries)
			{
				if ((int)picks.size() >= maxCount)
					break;
				const uint64_t steam[2] = { e.p1Steam, e.p2Steam };
				const std::string name[2] = { e.p1, e.p2 };
				const int character[2] = { e.p1Char, e.p2Char };
				const int level[2] = { e.p1Level, e.p2Level };
				const int side = SideFor(c, botCharacter, steam, name, character, level);
				if (side < 0 || !seen.insert(e.filename).second)
					continue;
				if (!ReplayDb::PlayerAllowsBots(steam[side]))
					continue;   // a player who asked not to be made into bots
				Pick p;
				p.id = e.filename;
				p.side = side;
				p.winner = e.winner == 0 || e.winner == 1 ? e.winner : -1;
				p.character[0] = e.p1Char;
				p.character[1] = e.p2Char;
				picks.push_back(p);
			}
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status.listed = (int)picks.size();
			g_status.found = exact;
		}
		LOG(1, "[BotList] listed %zu replays for character %d (%s)\n", picks.size(), botCharacter, error.empty() ? "ok" : error.c_str());
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status.running = false;
		g_status.finished = !g_cancel && (error.empty() || !picks.empty());
		g_status.error = picks.empty() && error.empty() ? std::string("none of these replays has that character on the side the search describes") : error;
		g_status.listed = (int)picks.size();
		g_status.picks = std::move(picks);
	}).detach();
	return true;
}

void CancelListing() { g_cancel = true; }

Status GetStatus()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status;
}

void ClearStatus()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_status.running)
		g_status = Status();
}
}
