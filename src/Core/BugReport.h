#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The "Report a bug" button (Overlay/Window/BugReportWindow).
//
// A report is one zip with everything a player could send us about a problem, so nobody has
// to be asked for another file: settings.ini, the debug log (DEBUG.txt when file logging is
// on, else DEBUG_capture.txt from the in-memory capture, see GetLogCapture), the two newest
// DebugHistory logs, the incident logs, the newest crash bundle (its dump when it fits), the
// 4 GB mode log, the updater's log and state, the last bot build's worker logs, a recent
// dead-input-at-boot incident, the small config files (palettes, menus, controllers, dummy
// actions, bot trainer), and three files made when it is sent: Windows' own crash/hang records
// for BBCF (WindowsErrorReports.txt), a listing of the game folder (GameFolder.txt) and the
// loaded modules (Modules.txt). Prepare lists the files (cheap, render thread); reading,
// generating and packing happen on BuildAndSend's thread. Sizes and what goes first when it
// does not fit: BugReportPack::Priority. report.json, the player's note and the name they go
// by complete it. The player does not pick files: the dialog is a note, a name and Send. The
// Windows account name, the PC name and OneDrive organisation names are taken out of every
// text file. Nothing from outside the game folder is sent except the generated Windows
// error text. It is POSTed to a small relay on the replay server's
// machine which e-mails it to the developer and keeps nothing; the DLL holds no
// credentials of any kind. A report that cannot be sent waits in BBCF_IM\PendingReports
// and is tried again at the next start.

namespace BugReport
{
	struct FileEntry
	{
		std::string zipName;     // name inside the zip, also what the dialog shows
		std::wstring path;       // empty for the in-memory capture
		uint64_t size = 0;       // on disk (or in memory); what is sent may be less (caps)
		uint64_t sendCap = 0;    // at most this much is sent (head + newest part)
		bool isDump = false;     // crash_report.dmp (or crash.dmp): sent only when it fits
		bool isCapture = false;  // DEBUG_capture.txt, made when the report is built
		bool include = true;
		int priority = 100;      // BugReportPack::Priority: the lowest is left out first
		bool shrinkable = false; // DEBUG.txt: cut to head + tail before the dump is left out
	};

	struct Draft
	{
		std::vector<FileEntry> files;
		bool logsOn = false;
		std::string crashFolder;   // newest Crash_* folder found, or empty
		bool afterCrash = false;   // opened from the "last session crashed" offer
		std::string playerName;    // "Player name (optional)", cleaned (Start sets it)
	};

	enum class State { Idle, Building, Sending, Sent, Queued, Failed };

	struct Status
	{
		State state = State::Idle;
		std::string id;        // BR-XXXX-XXXX
		std::string detail;    // why it failed / what was left out
		uint64_t zipBytes = 0;
		bool dumpDropped = false;
	};

	// Lists what a report would contain right now.
	Draft Prepare(bool afterCrash);

	// Builds and sends on a worker thread; Current() follows it. False when a report is
	// already being sent. playerName is cleaned, remembered for next time and sent.
	bool Start(const Draft& draft, const std::string& note, const std::string& playerName);

	// What the player typed as their name last time (BugReportPack::LoadPlayerName).
	std::string RememberedPlayerName();
	Status Current();
	void ResetStatus();

	// Why the button cannot be used right now (online match, a report a moment ago), or
	// empty when it can.
	std::string BlockedReason();

	// Once at start-up, after settings: retries what PendingReports holds (on a worker
	// thread, a minute in, never during an online match).
	void OnStartup();

	// The last session crashed and the player has not been asked about it yet: the Crash_*
	// folder's name. The crash handler leaves the marker (WriteCrashOfferMarker).
	bool PendingCrashOffer(std::string* crashFolder);
	// Answered: forget the marker. never = do not ask after crashes again.
	void AnswerCrashOffer(bool never);
	// Called by the crash handler (a dying process): names the bundle it just wrote.
	void WriteCrashOfferMarker(const std::wstring& crashRoot, const std::wstring& crashFolderName);

	// Where reports go (constant, or a developer override).
	std::wstring RelayUrl();

	// "12.3 MB"
	std::string FormatSize(uint64_t bytes);
}
