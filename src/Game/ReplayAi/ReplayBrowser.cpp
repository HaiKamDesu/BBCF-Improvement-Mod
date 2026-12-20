#include "ReplayBrowser.h"

#include "Core/Localization.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Game/characters.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

namespace ReplayBrowser
{
namespace
{
	std::mutex g_mutex;
	Players g_search;
	std::map<uint64_t, Profile> g_profiles;
	struct CharCounts { State state = State::None; int counts[40] = {}; };
	std::map<uint64_t, CharCounts> g_charCounts;
	std::map<std::pair<uint64_t, int>, CharacterInfo> g_characters;
	std::map<std::tuple<uint64_t, int, int>, MatchupInfo> g_matchups;

	// The player's own character and the opponent's in one database entry, or false when the
	// player is not in it.
	bool Sides(const ReplayDb::Entry& e, uint64_t steamId, int& own, int& opp, std::string& name)
	{
		if (e.p1Steam == steamId) { own = e.p1Char; opp = e.p2Char; name = e.p1; return true; }
		if (e.p2Steam == steamId) { own = e.p2Char; opp = e.p1Char; name = e.p2; return true; }
		return false;
	}

	// The sample and the count are separate ~10 s queries: run them side by side.
	template <typename SampleFn, typename CountFn>
	void SampleAndCount(SampleFn sample, CountFn count)
	{
		std::thread counter(count);
		sample();
		counter.join();
	}
}

void Search(const std::string& query)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_search.state == State::Loading || (g_search.query == query && g_search.state == State::Ready))
			return;
		g_search = Players();
		g_search.query = query;
		g_search.state = State::Loading;
	}
	std::thread([query]() {
		Players result;
		result.query = query;
		uint64_t steamId = 0;
		if (ReplayDb::ParseSteamId(query, steamId) || ReplayDb::ResolveSteamLink(query, steamId))
		{
			// A Steam ID: one player, whatever names they used.
			result.bySteamId = true;
			ReplayDb::Filter f;
			f.steamId = steamId;
			std::vector<ReplayDb::Entry> entries;
			int maxPage = 0;
			if (!ReplayDb::QueryPage(f, 0, 100, entries, maxPage, result.error))
				result.state = State::Failed;
			else if (entries.empty())
			{
				result.state = State::Failed;
				result.error = L("no replays of this Steam ID on the replay database");
			}
			else
			{
				ReplayDb::PlayerMatch m;
				m.steamId = steamId;
				for (const ReplayDb::Entry& e : entries)
				{
					int own, opp;
					std::string name;
					if (!Sides(e, steamId, own, opp, name))
						continue;
					if (m.name.empty())
						m.name = name;
					else if (name != m.name && std::find(m.otherNames.begin(), m.otherNames.end(), name) == m.otherNames.end())
						m.otherNames.push_back(name);
					if (own >= 0 && own < 40)
						m.replaysPerChar[own]++;
					m.total++;
				}
				m.partial = maxPage > 1;
				result.players.push_back(m);
				result.state = State::Ready;
			}
		}
		else
		{
			if (!ReplayDb::SearchPlayers(query, 2, result.players, result.error))
				result.state = State::Failed;
			else if (result.players.empty())
			{
				result.state = State::Failed;
				result.error = L("no player with that name in the replay database");
			}
			else
				result.state = State::Ready;
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_search.query == query)
			g_search = result;
	}).detach();
}

Players GetSearch()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_search;
}

void LoadProfile(uint64_t steamId)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		Profile& p = g_profiles[steamId];
		if (p.state == State::Loading || p.state == State::Ready)
			return;
		p = Profile();
		p.steamId = steamId;
		p.state = State::Loading;
	}
	std::thread([steamId]() {
		Profile p;
		p.steamId = steamId;
		ReplayDb::Filter f;
		f.steamId = steamId;
		std::string countError;
		bool sampled = false, counted = false;
		SampleAndCount(
			[&]() {
				std::vector<ReplayDb::Entry> entries;
				int maxPage = 0;
				if (!ReplayDb::QueryPage(f, 0, 100, entries, maxPage, p.error))
					return;
				sampled = true;
				for (const ReplayDb::Entry& e : entries)
				{
					int own, opp;
					std::string name;
					if (!Sides(e, steamId, own, opp, name))
						continue;
					if (std::find(p.names.begin(), p.names.end(), name) == p.names.end())
						p.names.push_back(name);
					if (own >= 0 && own < 40)
						p.recentPerChar[own]++;
					p.sample++;
				}
			},
			[&]() { counted = ReplayDb::CountReplays(f, p.total, countError); });
		if (!counted)
			p.total = -1;
		p.state = sampled ? State::Ready : State::Failed;
		std::lock_guard<std::mutex> lock(g_mutex);
		g_profiles[steamId] = p;
	}).detach();
	// Every character they have ever played, side by side with the sample: the sample only
	// covers their newest 100 replays, which can all be one character.
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		CharCounts& cc = g_charCounts[steamId];
		if (cc.state == State::Loading || cc.state == State::Ready)
			return;
		cc = CharCounts();
		cc.state = State::Loading;
	}
	std::thread([steamId]() {
		CharCounts cc;
		const int n = (std::min)(40, getCharactersCount());
		const bool all = ReplayDb::CountPerCharacter(steamId, n, cc.counts);
		bool any = false;
		for (int c = 0; c < n; ++c)
			any = any || cc.counts[c] >= 0;
		cc.state = any ? State::Ready : State::Failed;
		LOG(1, "[ReplayBrowser] per-character counts of %llu: %s\n", steamId, all ? "all in" : any ? "some missing" : "none");
		std::lock_guard<std::mutex> lock(g_mutex);
		g_charCounts[steamId] = cc;
	}).detach();
}

namespace
{
	std::string LowerText(std::string s)
	{
		for (char& c : s)
			c = (char)tolower((unsigned char)c);
		return s;
	}
}

std::vector<Friend> GetFriends()
{
	static std::vector<Friend> cached;
	static ULONGLONG readMs = 0;
	if (readMs && GetTickCount64() - readMs < 5000)
		return cached;
	readMs = GetTickCount64();
	cached.clear();
	if (!g_interfaces.pSteamFriendsWrapper)
		return cached;
	auto* steam = g_interfaces.pSteamFriendsWrapper;
	const int flags = 0x04;   // k_EFriendFlagImmediate
	const int count = steam->GetFriendCount(flags);
	for (int i = 0; i < count; ++i)
	{
		const CSteamID id = steam->GetFriendByIndex(i, flags);
		const char* persona = steam->GetFriendPersonaName(id);
		if (!persona || !persona[0])
			continue;
		Friend f;
		f.steamId = id.ConvertToUint64();
		f.name = persona;
		auto add = [&](const char* alias) {
			if (alias && alias[0] && alias != f.name && std::find(f.aliases.begin(), f.aliases.end(), alias) == f.aliases.end())
				f.aliases.push_back(alias);
		};
		add(steam->GetPlayerNickname(id));
		for (int k = 0; k < 12; ++k)
		{
			const char* old = steam->GetFriendPersonaNameHistory(id, k);
			if (!old || !old[0])
				break;
			add(old);
		}
		cached.push_back(f);
	}
	std::sort(cached.begin(), cached.end(), [](const Friend& a, const Friend& b) { return LowerText(a.name) < LowerText(b.name); });
	return cached;
}

bool FriendMatches(const Friend& f, const std::string& typed, std::string* alias)
{
	const std::string t = LowerText(typed);
	if (t.empty() || LowerText(f.name).find(t) != std::string::npos)
		return true;
	for (const std::string& a : f.aliases)
		if (LowerText(a).find(t) != std::string::npos)
		{
			if (alias)
				*alias = a;
			return true;
		}
	return false;
}

Profile GetProfile(uint64_t steamId)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_profiles.find(steamId);
	Profile p = it == g_profiles.end() ? Profile() : it->second;
	auto counts = g_charCounts.find(steamId);
	if (counts != g_charCounts.end())
	{
		p.counts = counts->second.state;
		memcpy(p.totalPerChar, counts->second.counts, sizeof(p.totalPerChar));
	}
	return p;
}

void LoadCharacter(uint64_t steamId, int character)
{
	const auto key = std::make_pair(steamId, character);
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		CharacterInfo& c = g_characters[key];
		if (c.state == State::Loading || c.state == State::Ready)
			return;
		c = CharacterInfo();
		c.state = State::Loading;
	}
	std::thread([steamId, character, key]() {
		CharacterInfo c;
		ReplayDb::Filter f;
		f.steamId = steamId;
		f.character = character;
		std::string countError;
		bool sampled = false, counted = false;
		SampleAndCount(
			[&]() {
				std::vector<ReplayDb::Entry> entries;
				int maxPage = 0;
				if (!ReplayDb::QueryPage(f, 0, 100, entries, maxPage, c.error))
					return;
				sampled = true;
				for (const ReplayDb::Entry& e : entries)
				{
					int own, opp;
					std::string name;
					if (!Sides(e, steamId, own, opp, name) || own != character)
						continue;
					if (opp >= 0 && opp < 40)
						c.recentPerOpponent[opp]++;
					if (c.newest.empty())
						c.newest = e.datetime;
					c.oldest = e.datetime;
					c.sample++;
				}
			},
			[&]() { counted = ReplayDb::CountReplays(f, c.total, countError); });
		if (!counted)
			c.total = -1;
		c.state = sampled ? State::Ready : State::Failed;
		std::lock_guard<std::mutex> lock(g_mutex);
		g_characters[key] = c;
	}).detach();
}

CharacterInfo GetCharacter(uint64_t steamId, int character)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_characters.find(std::make_pair(steamId, character));
	return it == g_characters.end() ? CharacterInfo() : it->second;
}

namespace
{
	std::map<std::tuple<uint64_t, int, int>, MatchList> g_matchLists;
}

void LoadMatchList(uint64_t steamId, int character, int opponent)
{
	const auto key = std::make_tuple(steamId, character, opponent);
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		MatchList& m = g_matchLists[key];
		if (m.state == State::Loading || m.state == State::Ready)
			return;
		m = MatchList();
		m.state = State::Loading;
	}
	std::thread([steamId, character, opponent, key]() {
		MatchList m;
		ReplayDb::Filter f;
		f.steamId = steamId;
		f.character = character;
		f.opponent = opponent;
		constexpr int kPerPage = 500;
		constexpr int kMaxPages = 40;   // 20,000 replays of one player on one character
		int maxPage = 1;
		bool ok = true;
		for (int page = 0; page < maxPage && page < kMaxPages && ok; ++page)
		{
			std::vector<ReplayDb::Entry> entries;
			ok = ReplayDb::QueryPage(f, page, kPerPage, entries, maxPage, m.error);
			for (const ReplayDb::Entry& e : entries)
			{
				int side = -1;
				if (e.p1Steam == steamId && e.p1Char == character) side = 0;
				else if (e.p2Steam == steamId && e.p2Char == character) side = 1;
				if (side < 0 || (opponent >= 0 && (side == 0 ? e.p2Char : e.p1Char) != opponent))
					continue;
				m.matches.push_back({ ReplayDb::DateKey(e.datetime), e.winner == side });
			}
			std::lock_guard<std::mutex> lock(g_mutex);
			MatchList& shown = g_matchLists[key];
			shown.pagesLoaded = page + 1;
			shown.pagesTotal = (std::min)(maxPage, kMaxPages);
		}
		m.state = ok ? State::Ready : State::Failed;
		std::lock_guard<std::mutex> lock(g_mutex);
		g_matchLists[key] = m;
	}).detach();
}

MatchList GetMatchList(uint64_t steamId, int character, int opponent)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_matchLists.find(std::make_tuple(steamId, character, opponent));
	return it == g_matchLists.end() ? MatchList() : it->second;
}

void LoadMatchup(uint64_t steamId, int character, int opponent)
{
	const auto key = std::make_tuple(steamId, character, opponent);
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		MatchupInfo& m = g_matchups[key];
		if (m.state == State::Loading || m.state == State::Ready)
			return;
		m = MatchupInfo();
		m.state = State::Loading;
	}
	std::thread([steamId, character, opponent, key]() {
		MatchupInfo m;
		ReplayDb::Filter f;
		f.steamId = steamId;
		f.character = character;
		f.opponent = opponent;
		m.state = ReplayDb::CountReplays(f, m.total, m.error) ? State::Ready : State::Failed;
		std::lock_guard<std::mutex> lock(g_mutex);
		g_matchups[key] = m;
	}).detach();
}

MatchupInfo GetMatchup(uint64_t steamId, int character, int opponent)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_matchups.find(std::make_tuple(steamId, character, opponent));
	return it == g_matchups.end() ? MatchupInfo() : it->second;
}
}
