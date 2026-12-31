#pragma once

#include <string>

// "Test connection" in the replay database window: asks every server the mod talks to one
// harmless, read-only question each and says which of them answered, so a player who cannot use
// the replay database (a country that blocks its servers, a firewall) can send one screenshot.
// Nothing is uploaded or written anywhere: GETs the mod already makes, a GET of the upload address
// (the server says "405 not a POST"), and a bare TCP connect to the ArcSys server (no request).
// Every check runs on a thread of its own; the UI only reads a snapshot.
//
// Dev and tester builds: BBCF_IM\conntest_fail.txt makes three checks fail on purpose (an
// unroutable address, a closed port, a name that does not exist) to see the failure screen.
namespace ConnectionTest
{
	enum Check
	{
		Check_Search,      // GET <upload host>/api/v2/replays?limit=1 (WinHTTP, as ReplayDb)
		Check_Downloads,   // GET <upload host>/download/<the replay the search returned> (WinHTTP, as ReplayDb::Download)
		Check_Uploads,     // GET <upload host><upload endpoint>: 405 = the upload address answers (WinINet direct, as the uploader)
		Check_Website,     // GET http://89.167.76.6:2000/ (WinHTTP)
		Check_Backup,      // GET https://bbreplay.ovh/ (WinHTTP; the old search, used when the first one does not answer)
		Check_Update,      // GET api.github.com .../releases/latest (WinINet with the system proxy, as the update check)
		Check_ArcSys,      // TCP connect to 153.122.81.62:80, closed at once (the game's own sign-in / profile server)
		Check_Count
	};

	enum State { State_Waiting, State_Running, State_Ok, State_Failed, State_Skipped };

	enum Reason
	{
		Reason_None,
		Reason_Dns,          // the name was not found
		Reason_Timeout,      // no answer in time
		Reason_Refused,      // could not connect (refused, or blocked on the way)
		Reason_Reset,        // the connection was cut off
		Reason_Tls,          // the secure connection failed
		Reason_Unreachable,  // no route to the server
		Reason_Http,         // the server answered with an unexpected status (code)
		Reason_BadAnswer,    // it answered, but not what it should
		Reason_NeedsSearch,  // skipped: needs a replay from the search
		Reason_Other         // a Windows error (code)
	};

	struct Row
	{
		State state = State_Waiting;
		Reason reason = Reason_None;
		int code = 0;        // the HTTP status (Reason_Http) or the Windows error (Reason_Other)
		int ms = 0;          // how long it took
	};

	struct Snapshot
	{
		bool started = false;   // a test was ever started this session
		bool done = false;
		Row rows[Check_Count];
		std::string when;       // "2026-12-24 18:05" (this PC's clock), when it started
		bool simulated = false; // conntest_fail.txt was used
	};

	void Start();               // no-op while one runs
	Snapshot Get();
	enum Verdict
	{
		Verdict_Running,
		Verdict_AllGood,
		// The replay server's rows answered "down" (HTTP 502-504 or Cloudflare's 520-524, or
		// refused while the backup search answered) while GitHub or the backup search worked:
		// the server is down for everyone, not this player's connection.
		Verdict_ServerDown,
		Verdict_CantReach      // anything else that failed (timeouts, DNS, TLS: blocked on the way?)
	};
	Verdict Judge(const Snapshot& s);
	// A row of the replay server itself (search, downloads, uploads, website).
	bool IsReplayServer(Check check);
	// An answer that means "the server is down", not "blocked": HTTP 502-504/520-524.
	bool IsDownStatus(int httpStatus);

	// The English words (localization keys) for the UI.
	const char* CheckName(Check check);
	const char* CheckWhat(Check check);   // one line: what it means when it fails
	std::string ReasonText(const Row& row, bool localized, Check check = Check_Count);

	// Plain text of the last test, for the clipboard and DEBUG.txt (English, for whoever reads it).
	std::string ResultsText();
}
