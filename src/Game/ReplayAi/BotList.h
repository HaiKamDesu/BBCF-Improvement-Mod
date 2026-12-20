#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Ghost bots made from a replay search ("Ruler Ragna", "Kokonoe vs Ragna this year"): instead of
// one player's replays, the bot learns one side of every replay a search found, whoever played
// it. Such a bot has a key of its own (BotData::IsList: 1000 and up, never a Steam ID), and its
// folder holds list.txt, the replays to record and which side of each:
//   <id> <side 0/1> <winner 0/1/-1> <p1 character> <p2 character>
// The builder (BotBuilder) records exactly that list. Replays from this PC (my replays, the
// archive, favourites) are copied into the replay cache under an id of their own ("L" + a hash
// of the file), so the builder finds them the way it finds a downloaded one.
namespace BotList
{
	// The replay browser's filters (ReplayBrowserWindow): the same meaning as there.
	struct Criteria
	{
		int characterA = -1, characterB = -1;
		std::string player, playerB;        // names typed (when no Steam ID was picked)
		uint64_t steamA = 0, steamB = 0;
		int winner = 0;                     // 1 the first side won, 2 the opponent
		int minLevelA = 0, minLevelB = 0;
		int dateFrom = 0, dateTo = 0;
		int sort = 0;                       // 0 newest match, 1 oldest, 2 newest upload
	};

	// One side of one replay.
	struct Pick
	{
		std::string id;          // database id, or "L<hash>.dat" for a file of this PC
		int side = 0;            // which side the bot learns
		int winner = -1;         // 0 P1, 1 P2, -1 unknown
		int character[2] = { -1, -1 };
	};

	// Which side of a replay the bot learns: the one on its character that fits the search's
	// first player (or, when the bot plays the opponent's character, the second). -1 = neither.
	int SideFor(const Criteria& c, int botCharacter, const uint64_t steam[2], const std::string name[2], const int character[2], const int level[2]);

	// A free key for a new bot of this character.
	uint64_t NewKey(int botCharacter);

	// Copies a replay file of this PC into the cache; its id ("L<hash>.dat"), empty on failure.
	std::string CacheLocalFile(const std::wstring& path);

	// Writes the bot's list (and its name) so a build can start. False with a reason.
	bool WriteList(uint64_t key, int botCharacter, const std::string& title, const std::vector<Pick>& picks, std::string& whyNot);
	// Adds to an existing list bot's list (replays already there are skipped). How many were new.
	int AppendList(uint64_t key, int botCharacter, const std::vector<Pick>& picks);
	// The bot's list.txt (a list bot's replays; for a player's bot, replays added from a search
	// or being recorded again); empty when it has none.
	std::vector<Pick> ReadList(uint64_t key, int botCharacter);

	// Lists every replay a database search finds (up to maxCount, newest first in the search's
	// own order), on a worker thread: the replay pages show 100 at a time, a bot wants them all.
	struct Status
	{
		bool running = false;
		bool finished = false;   // the last listing ran to its end (picks are ready)
		int found = 0;           // replays the search matched (as the server counts, up to 10,000)
		int listed = 0;          // sides picked so far
		std::string error;
		std::vector<Pick> picks;
	};
	bool StartListing(const Criteria& c, int botCharacter, int maxCount, std::string& whyNot);
	void CancelListing();
	Status GetStatus();
	void ClearStatus();
}
