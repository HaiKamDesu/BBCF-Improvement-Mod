#pragma once

#include "ReplayDb.h"

#include <cstdint>
#include <string>
#include <vector>

// Background lookups on the replay database for the Replay AI window (feature/replay-ai).
//
// Every database query takes ~10 s, so each question is asked once on a worker thread, cached,
// and polled by the UI every frame (Get* returns a copy with its state). Asking again for
// something cached or in flight does nothing.
namespace ReplayBrowser
{
	enum class State { None, Loading, Ready, Failed };

	// Players matching a search: by name (several), or by Steam ID / profile link (one).
	struct Players
	{
		State state = State::None;
		std::string query;
		std::string error;
		bool bySteamId = false;
		std::vector<ReplayDb::PlayerMatch> players;
	};
	void Search(const std::string& query);
	Players GetSearch();

	// The user's Steam friends, sorted by name, each with the other names they go by: their
	// earlier Steam names and the nickname the user gave them. Read again every few seconds.
	struct Friend
	{
		uint64_t steamId = 0;
		std::string name;                   // the name they use now
		std::vector<std::string> aliases;   // nickname first, then earlier names, newest first
	};
	std::vector<Friend> GetFriends();
	// Whether the typed text (any case) is in the friend's name or one of the aliases; when
	// only an alias has it, *alias is that alias.
	bool FriendMatches(const Friend& f, const std::string& typed, std::string* alias = nullptr);

	// One player: their names and how their recent replays split by character.
	struct Profile
	{
		State state = State::None;
		std::string error;
		uint64_t steamId = 0;
		std::vector<std::string> names;   // most recent first
		int total = -1;                   // replays on the database
		int recentPerChar[40] = {};       // in the newest `sample` replays
		int sample = 0;
		// Every character on the whole database, counted separately (one query per character,
		// all at once): `counts` says whether they have come in yet.
		State counts = State::None;
		int totalPerChar[40] = {};        // -1 = could not be counted
	};
	void LoadProfile(uint64_t steamId);
	Profile GetProfile(uint64_t steamId);

	// One player on one character: how many replays, and against whom recently.
	struct CharacterInfo
	{
		State state = State::None;
		std::string error;
		int total = -1;
		int recentPerOpponent[40] = {};
		int sample = 0;
		std::string newest, oldest;       // dates of the sample's ends
	};
	void LoadCharacter(uint64_t steamId, int character);
	CharacterInfo GetCharacter(uint64_t steamId, int character);

	// One matchup: how many replays.
	struct MatchupInfo
	{
		State state = State::None;
		std::string error;
		int total = -1;
	};
	// Every replay of the player on a character (against one opponent, or -1 any), as a date
	// and whether they won: what the build filters count from before anything is built. A few
	// listing queries of 500 (each takes the server about as long as a small one).
	struct MatchList
	{
		State state = State::None;
		std::string error;
		struct Match { int date; bool won; };   // date as ReplayDb::DateKey
		std::vector<Match> matches;
		int pagesLoaded = 0, pagesTotal = 0;    // while loading
		int Count(int dateFrom, int dateTo, bool winsOnly) const
		{
			int n = 0;
			for (const Match& m : matches)
				if ((!dateFrom || m.date >= dateFrom) && (!dateTo || m.date <= dateTo) && (!winsOnly || m.won))
					++n;
			return n;
		}
	};
	void LoadMatchList(uint64_t steamId, int character, int opponent);
	MatchList GetMatchList(uint64_t steamId, int character, int opponent);

	void LoadMatchup(uint64_t steamId, int character, int opponent);
	MatchupInfo GetMatchup(uint64_t steamId, int character, int opponent);
}
