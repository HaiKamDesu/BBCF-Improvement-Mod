#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Everything the replay browser lists: the game's own replays (Save\Replay), the archive
// (Save\Replay\archive), the favourites (Save\Replay\favorites) and, when it is compiled in, the community replay database.
//
// The database is somebody else's server and every search costs it about ten seconds of
// work, so that part is kept deliberately light and is OFF in builds for players until its
// host has agreed (kDatabaseEnabled): a search runs only when the user asks for one, one at
// a time, never more often than every few seconds, results are kept for ten minutes so the
// same search is not asked twice, and a replay file is downloaded only when it is watched
// or saved. Sorting and the finer filters (who won, which side) are done here, on what a
// search already returned.
//
// Folder scans, searches and downloads run on worker threads; Tick() runs on the game thread.
namespace ReplayLibrary
{
	// Database searches in this build. A constant, not a setting: players cannot switch it on.
	// On since the database's host agreed (2026-11-14); the limits described above stay.
	constexpr bool kDatabaseEnabled = true;

	// Source_Bot: the replays a ghost bot learned from (ShowBotReplays), for its "Training replays".
	enum Source { Source_Local, Source_Archive, Source_Favorites, Source_Database, Source_Bot, Source_Count };

	struct Item
	{
		Source source = Source_Local;
		std::wstring path;        // local and archive: the file
		std::string dbFile;       // database: its file id
		std::string fileName;     // shown as is
		std::string name[2];      // UTF-8 player names, P1 and P2
		uint64_t steam[2] = {};
		int character[2] = { -1, -1 };
		int level[2] = { -1, -1 };   // ranked level, -1 unknown (the database does not list it)
		int colour[2] = { -1, -1 };  // database: each side's colour slot (0-23) from the replay header, -1 unknown
		int stage = -1;              // database: the stage id from the replay header, -1 unknown
		// Database: the rest of the header the website shows (ReplayDb::Entry): music, online or on one
		// PC, each side's controls (1 Stylish), the rounds ("<winner 1|2>:<frames>,...") and the length.
		int bgm = -1, netplay = -1;
		int stylish[2] = { -1, -1 };
		std::string rounds;
		int matchFrames = 0;
		int winner = -1;          // 0 = P1, 1 = P2, -1 unknown
		long long when = 0;       // yyyymmddhhmmss, for sorting: when it was played, in this PC's time
		// Database replays: when it was uploaded, in this PC's time (0 = unknown), and whether `when` could
		// not be converted (the recorder's time zone is unknown: it is then the recorder's own clock).
		long long uploaded = 0;
		bool whenTheirClock = false;
		int recorderTz = 0;           // minutes east of UTC, when it is known (whenTheirClock false)
		int learnedSide = -1;     // Source_Bot: the side the bot learned (0 P1, 1 P2)
		bool fileMissing = false; // Source_Bot: the replay file is no longer in the cache (only what the recording says is known)
	};

	struct Listing
	{
		bool loading = false;
		std::string error;
		std::vector<Item> items;
		// Database only
		int matches = -1;         // how many replays the last search matched on the server
		bool more = false;        // further pages exist
		int page = 0;             // the page shown (0-based), of pageCount (0 = nothing searched yet)
		int pageCount = 0;
		unsigned serial = 0;      // changes whenever the items do
	};

	// The current listing of a source (never null). Cheap: a shared snapshot.
	std::shared_ptr<const Listing> Get(Source source);
	// Reads the folder again (local, archive). Runs once by itself the first time Get is called.
	void Rescan(Source source);

	struct DbQuery
	{
		int characterA = -1, characterB = -1;   // either side
		std::string player;                     // name contains: the player on characterA's side
		std::string playerB;                    // name contains: the opponent
		uint64_t steamA = 0, steamB = 0;        // a chosen player (Steam ID) instead of a name
		// Done by the database itself when it has version 2 of its API (ReplayDb::V2State),
		// else by the browser over what was fetched (winner) or not at all (levels, dates).
		int winner = 0;                         // 1 the first side won, 2 the opponent
		int minLevelA = 0, minLevelB = 0;       // 0 = any
		int dateFrom = 0, dateTo = 0;           // year*10000 + month*100 + day, 0 = open
		int sort = 0;                           // 0 newest match, 1 oldest, 2 newest upload
		// The database's own filters (version 2 with match_settings / replay_filters 2; ReplayDb::Filter)
		int stage = -1, netplay = -1, roundsToWin = -1, roundTime = -1, stylish = -1;
		int uploadedFrom = 0, uploadedTo = 0;
		std::string recorderName;
	};
	// Starts a database search (its first page), or shows another page of the last one (one
	// request, kept ten minutes). False with a reason when it cannot start right now
	// (searching already, asked too soon, database not available in this build).
	bool SearchDatabase(const DbQuery& query, std::string& whyNot);
	bool SearchPage(int page, std::string& whyNot);
	// The last search again from its first page, with nothing kept: for when the database went
	// down or came back (ReplayDb::V2State changed), so the list comes from the server in use now.
	// True when started (or nothing was searched yet); false while a search is still running.
	bool SearchAgain(std::string& whyNot);

	// Plays the replay now: downloads it first when it is a database one, then takes the game
	// to the replay theater and starts it. False with a reason when the game is somewhere a
	// replay cannot be started from (not at the main menu or in the theater, or online).
	bool Watch(const Item& item, std::string& whyNot);
	// Whether Watch could start a replay now (where the game is, no download running).
	bool CanWatch(std::string& whyNot);
	// Who played whom in a replay file (its header): players, characters, levels, winner. False
	// when the file is missing or is not a replay.
	bool ReadFileItem(const std::wstring& path, Item& item);
	// Copies a database replay into the archive (downloading it if needed).
	void SaveToArchive(const Item& item);
	// Favourites: a copy of the replay kept in Save\Replay\favorites, so it is never lost -
	// not when the game's list of 100 rolls over, and not if the database drops it (a database
	// replay is downloaded when it is made a favourite).
	bool IsFavorite(const Item& item);
	void SetFavorite(const Item& item, bool favorite);

	// What Watch / SaveToArchive are doing or how they ended, for the UI ("" when nothing to say).
	std::string Status(bool& failed);

	// Lists a bot's training replays as Source_Bot (reads each one's header from the replay
	// cache, on a worker thread). `recorded` = BotRecorder::ReadRecorded.
	struct BotReplay
	{
		std::string id; int side = 0; int selfChar = -1, oppChar = -1, winner = -1;
		uint32_t frames = 0;
		std::string header;   // the replay file's first bytes (what the list shows), "" = not on this PC
	};
	void ShowBotReplays(const std::vector<BotReplay>& recorded, int botCharacter);

	// A bot's training replays, headers included, from its training cache (training_replays.cache
	// in the bot's folder). The cache is made once from frames.bin and the replay cache and made
	// again only when frames.bin changes. Disk work: never on the game thread (BackgroundIo).
	bool ReadBotReplays(uint64_t steamId, int character, std::vector<BotReplay>& out);
	// Makes the bot's training cache if it is missing or out of date (frames.bin changed), so
	// opening its "Training replays" later reads one small file. Skips a bot still being recorded.
	void RefreshBotReplayCache(uint64_t steamId, int character);

	// Every rendered frame, game thread.
	void Tick();
}
