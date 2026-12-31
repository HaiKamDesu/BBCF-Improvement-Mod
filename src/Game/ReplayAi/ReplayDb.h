#pragma once

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

// Community replay database client for the replay-trained AI (feature/replay-ai).
//
// Listing: https://bbreplay.ovh/api/replays?page=&per_page=&p1=&p1_steamid64=&p1_character_id=
// &p2_character_id=. Verified 2026-11-13: p1= is a case-insensitive name substring on EITHER side;
// p1_steamid64 matches the player on either side; with it, p1_character_id / p2_character_id
// narrow to a character and an opponent character (either side as well), so results are still
// checked against the exact side. Newest first. Every query takes ~10 s whatever the page size
// (the server counts the matches), and max_page is the match count when per_page is 1. Downloads come from the upload host in settings.ini
// (UploadReplayDataHost/Port/UseTls)/download/<filename>, the same place the replay list
// download in ReplayFileManager uses; bbreplay.ovh does not serve files.
//
// Version 2 (the database's own API, /api/v2 on the upload host, docs/ReplayDbApiV2.md): used
// whenever the upload host answers it, else everything goes to bbreplay.ovh as above. It filters
// by levels, results and dates too, answers in well under a second, and counts per character in
// one request. A dev override: BBCF_IM_REPLAYDB_V2=http://127.0.0.1:5055 (a local test server).
//
// Everything here blocks on the network: call it from a worker thread, never the game thread.
namespace ReplayDb
{
	struct Entry
	{
		std::string filename;   // "<hex>.dat", the database id
		std::string datetime;   // "Fri, 13 Nov 2026 04:05:11 GMT": the match time (see recorderTz for what clock)
		std::string uploaded;   // upload_datetime_, same format, always UTC ("" when the answer has none)
		// Version 2 servers with UTC match times send recorder_tz: then datetime is UTC when the recorder's
		// offset is known (recorderTzKnown, minutes east of UTC) and the recorder's own clock when it is null.
		// Without the field (servers before the change) datetime is always the recorder's own clock.
		bool hasRecorderTz = false;
		bool recorderTzKnown = false;
		int recorderTz = 0;
		std::string p1, p2;     // UTF-8 names as recorded
		uint64_t p1Steam = 0, p2Steam = 0;
		int p1Char = -1, p2Char = -1;
		int winner = -1;        // 0 = p1, 1 = p2 (as the database reports it)
		int p1Level = -1, p2Level = -1;   // ranked levels, -1 unknown (version 2 only)
		// From the replay header (servers with migration 009): colour slots 0-23 and the stage id, -1 unknown
		int p1Color = -1, p2Color = -1, stage = -1;
		// Also from the header: the music (bgm id), online (1) or on one PC (0), each side's controls
		// (1 Stylish, 0 Technical), the rounds ("<winner 1|2, 0 draw>:<frames>,...") and the match length
		// in frames. -1 / "" / 0 unknown.
		int bgm = -1, netplay = -1, p1Stylish = -1, p2Stylish = -1;
		std::string rounds;
		int matchFrames = 0;
	};

	struct Filter
	{
		std::string name;       // name substring, either side
		std::string opponentName;   // name substring of the other player (the API matches the pair either way round)
		uint64_t steamId = 0;   // the player, either side
		int character = -1;     // a character in the match (with steamId: theirs)
		int opponent = -1;      // the other character in the match
		// Version 2 only (ignored by bbreplay.ovh): about the side of steamId / name / character
		// ("this side") and the other side.
		uint64_t opponentSteam = 0;
		int minLevel = 0, maxLevel = 0;         // this side's level, 0 = open
		int oppMinLevel = 0, oppMaxLevel = 0;   // the other side's
		int result = 0;         // 1 this side won, 2 lost (nothing on either side: side 1 / side 2 won)
		int dateFrom = 0, dateTo = 0;   // year*10000 + month*100 + day, 0 = open
		int sort = 0;           // 0 newest match first, 1 oldest, 2 newest upload
		// From the replay header (servers with match_settings; -1 = any)
		int stage = -1;         // stage id
		int netplay = -1;       // 1 online, 0 on one PC
		int roundsToWin = -1;   // first to 1 / 2 / 3
		// Servers with replay_filters 2 (-1 / empty = any)
		int roundTime = -1;     // the round timer in seconds, 0 = none
		int stylish = -1;       // this side's controls: 1 Stylish, 0 Technical
		int uploadedFrom = 0, uploadedTo = 0;   // when it was uploaded, as dateFrom / dateTo
		std::string recorderName;   // who uploaded it (a name part)
	};

	// A JSON value of a version 2 answer (objects keep their field order).
	struct JsonValue
	{
		enum Kind { Null, Number, Text, Array, Object } kind = Null;
		std::string text;   // a number's or a string's text
		std::vector<JsonValue> items;
		std::vector<std::pair<std::string, JsonValue>> fields;
		const JsonValue* Get(const char* key) const
		{
			for (const auto& f : fields)
				if (f.first == key)
					return &f.second;
			return nullptr;
		}
		std::string Str(const char* key) const { const JsonValue* v = Get(key); return v ? v->text : std::string(); }
		long long Int(const char* key, long long fallback = 0) const
		{
			const JsonValue* v = Get(key);
			return v && (v->kind == Number || v->kind == Text) && !v->text.empty() ? _strtoi64(v->text.c_str(), nullptr, 10) : fallback;
		}
		double Num(const char* key, double fallback = 0) const
		{
			const JsonValue* v = Get(key);
			return v && (v->kind == Number || v->kind == Text) && !v->text.empty() ? strtod(v->text.c_str(), nullptr) : fallback;
		}
		long long AsInt() const { return text.empty() ? 0 : _strtoi64(text.c_str(), nullptr, 10); }
		bool IsNull() const { return kind == Null; }
	};

	// GET <path> of version 2 (e.g. "/api/v2/stats/overview"), parsed. Blocking: call it from a
	// worker thread. False with the reason when there is no answer, an error status or bad JSON.
	// notFound (optional): set when the answer is "this player has nothing on the database"
	// (IsPlayerNotFound), so a profile can say so instead of showing an error.
	bool V2GetJson(const std::string& path, JsonValue& out, std::string& error, bool* notFound = nullptr);

	// Whether an answer of /api/v2/players/<id>[/profile] means the account has no replays on
	// the database: 404 with {"error": "player_not_found"} (servers since 2026-12-20), or the
	// HTML 404 page of servers before that, which says "no replays of this player". Any other
	// 404 (a missing endpoint) and every other status are not this.
	bool IsPlayerNotFound(int status, const std::string& body);

	// Whether the database's own API (version 2) answers. Asked once; when it did not, again
	// after a minute while a window that uses it is open (KeepChecking), else after 10 minutes.
	// A "server down" answer to any later request (no connection, 502-504, 52x) makes it ask
	// again. Blocks on the network until the server answers or times out: never on the render
	// thread (use V2State there).
	bool HasV2();
	// The same, without asking: 1 yes, 0 no (down: searches use the backup), -1 not known yet
	// (for the UI thread).
	int V2State();
	// Every frame from a window that uses the database (render thread; never touches the
	// network itself): marks it wanted, so a failed check is repeated every minute, and starts
	// that check on a worker thread when it is due.
	void KeepChecking();
	// The database's website: the public one, or a test server's own copy (its /web/) when
	// BBCF_IM_REPLAYDB_V2 / replaydb_v2.txt names one.
	std::wstring WebsiteUrl();
	// The server version 2 and the replay downloads are asked of: the upload host, or the test
	// server BBCF_IM_REPLAYDB_V2 / replaydb_v2.txt names (for the connection test).
	void ServerAddress(std::wstring& host, int& port, bool& tls);

	// One page. Returns false on a network or parse failure (error says which). maxPage is the
	// database's page count for this query.
	// exactCount (version 2): how many replays match, -1 when not known.
	bool QueryPage(const Filter& filter, int page, int perPage, std::vector<Entry>& out, int& maxPage,
		std::string& error, int* exactCount = nullptr);
	bool QueryPage(const std::string& nameFilter, int charFilter, int page, int perPage,
		std::vector<Entry>& out, int& maxPage, std::string& error);

	// How many replays match (one ~10 s query).
	bool CountReplays(const Filter& filter, int& count, std::string& error);
	// Replays of the player on each character 0..characters-1, asked all at once (~9 s);
	// a count that could not be had is -1. False when any is missing.
	bool CountPerCharacter(uint64_t steamId, int characters, int* counts);

	// A Steam ID typed or pasted by a user: the 17-digit id itself or a steamcommunity.com
	// /profiles/<id> link. False for anything else (names, vanity /id/ links).
	bool ParseSteamId(const std::string& text, uint64_t& out);
	// A custom profile link (steamcommunity.com/id/<name>): asks Steam which account it is
	// (the profile's public XML). Blocking, a second or so; false when it is not such a link or
	// Steam does not know it.
	bool ResolveSteamLink(const std::string& text, uint64_t& out);

	struct PlayerMatch
	{
		uint64_t steamId = 0;
		std::string name;              // most recent name seen
		std::vector<std::string> otherNames;   // older names seen in the same results
		int replaysPerChar[40] = {};   // seen in the scanned pages, by character
		int total = 0;
		bool partial = false;          // the database had more pages than were scanned: counts are lower bounds
	};

	// Distinct players whose name contains the query (case-insensitive), from the first pages of
	// results, most replays first.
	bool SearchPlayers(const std::string& query, int pagesToScan, std::vector<PlayerMatch>& out, std::string& error);

	// A typed name cut to what a replay can hold: the game records names of more than 14 characters
	// as the first 14 and "...", so a longer search would never match the recorded (or uploaded) one.
	std::string RecordedName(const std::string& typedUtf8);

	// A database date ("Fri, 13 Nov 2026 04:05:11 GMT") as year*10000 + month*100 + day; 0 when
	// it cannot be read.
	int DateKey(const std::string& datetime);

	// Whether a player may be turned into a bot. The single policy point for consent: today
	// everyone is allowed (user decision 2026-11-12, "allow by default"); an opt-out or opt-in
	// list goes here and nowhere else.
	bool PlayerAllowsBots(uint64_t steamId);

	// The local cache file for a database replay; empty when the name is not a plain filename.
	std::wstring CachePath(const std::string& filename);

	// Downloads (or reuses the cache) and checks the result is a replay file. True when the
	// cache file is ready.
	bool Download(const std::string& filename, std::string& error);
	// Many at once: with version 2, a hundred per request (a tar of the stored gzip files), the
	// rest left for Download. done[i] = in the cache now (or already was). Returns how many are.
	int DownloadMany(const std::vector<std::string>& filenames, std::vector<bool>& done);
}
