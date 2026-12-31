#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// What a bug report is made of and how it travels: packing, redaction, the report id, the
// upload and the PendingReports queue, for Core/BugReport.cpp ("Report a bug", the next-start
// crash offer and the PendingReports retry).
// Plain Win32 + miniz + WinHTTP only: no game state, logger or settings in here.
namespace BugReportPack
{
	// Mail providers take ~20-25 MB per message and an attachment grows by a third in
	// base64, so the zip stays under 15 MB; the relay refuses more than 16.
	constexpr uint64_t kZipCap = 15ull << 20;
	// A dump bigger than this is never tried: it would not fit compressed (~3.4x) and the
	// archive is built in memory, in a 32-bit process.
	constexpr uint64_t kDumpTryMax = 48ull << 20;
	// crash_report.dmp (the dump the crash handler writes for reports, a few tens of MB raw,
	// mostly zero pages) goes as crash_report.dmp.lzma: LZMA "alone" format (13-byte header:
	// properties, dictionary size, uncompressed size), stored in the zip without deflate.
	// Python's lzma module (FORMAT_ALONE) and `xz --format=lzma -d` read it.
	constexpr uint64_t kReportDumpRawMax = 160ull << 20;
	constexpr uint32_t kReportDumpDict = 4u << 20;
	// The largest dump (raw) that is tried: kReportDumpRawMax for crash_report.dmp, else kDumpTryMax.
	uint64_t DumpSendMax(const std::string& zipName);
	// path -> .lzma bytes. false when the file cannot be read or the encoder fails.
	bool LzmaCompressFile(const std::wstring& path, uint32_t dictSize, std::string& out);

	// The relay's address (the constant; the DLL adds developer overrides, see BugReport::RelayUrl).
	const char* DefaultRelayUrl();

	std::string Narrow(const std::wstring& w);
	std::wstring Widen(const std::string& s);
	uint64_t FileSize(const std::wstring& path);
	bool Exists(const std::wstring& path);

	// The whole file when it is within cap, else its start (an eighth of the cap) and its
	// newest part, cut to whole lines, with a marker between. Opened shared.
	bool ReadCapped(const std::wstring& path, uint64_t cap, std::string& out);
	// The same cut on text already in memory: s is left alone when it is within cap.
	void CutMiddle(std::string& s, uint64_t cap);
	// What the relay accepts as text: a UTF-16 file (BOM) becomes UTF-8 and any NUL byte (a
	// log cut short by a power loss is full of them) becomes a space.
	void MakeSendableText(std::string& s);
	bool WriteWholeFile(const std::wstring& path, const void* data, size_t size);

	// Takes the Windows account name out of every "\Users\<name>" path.
	void Redact(std::string& s);

	// "BR-XXXX-XXXX" (Crockford base32, random).
	std::string NewReportId();

	std::string JsonEscape(const std::string& s);
	// The note's first line, at most 120 bytes, never cutting a UTF-8 character.
	std::string FirstLine(const std::string& note);
	// "12.3 MB"
	std::string FormatSize(uint64_t bytes);

	// Newest entries of dir matching pattern, newest first.
	std::vector<std::wstring> Newest(const std::wstring& dir, const wchar_t* pattern, size_t count, bool dirs);

	struct FoundFile
	{
		std::wstring name;
		uint64_t writeTime = 0;   // FILETIME, UTC
		uint64_t size = 0;
	};
	// Files (not folders) of dir matching pattern, newest first.
	std::vector<FoundFile> ListFiles(const std::wstring& dir, const wchar_t* pattern);
	// Now as a FILETIME (UTC), and one day / one minute in its units.
	uint64_t NowFileTime();
	constexpr uint64_t kFileTimeDay = 86400ull * 10000000ull;
	constexpr uint64_t kFileTimeMinute = 60ull * 10000000ull;

	// "BR-XXXX-XXXX" in the id alphabet.
	bool IsReportId(const std::string& id);
	// A name the mod puts in a report (the relay's and the reader's whitelist, keep all three
	// the same): report.json, note.txt, settings.ini, DEBUG.txt, DEBUG_capture.txt, the two
	// incident logs, DebugHistory/DEBUG_*.txt,
	// CrashReports/Crash_*/(crash_context.txt|logs.txt|crash.dmp|crash_report.dmp.lzma),
	// LargeAddressSpace.log, Updater/updater.log, Updater/state.ini, palettes.ini, menus.ini,
	// controllers.ini, dummy_actions.ini, ReplayAI/Trainer/installed.ini, ReplayAI/timing.ini,
	// the generated WindowsErrorReports.txt, GameFolder.txt and Modules.txt,
	// BotWorkers/DEBUG_worker<1-3 digits>[_try<1-3 digits>].txt and
	// Incidents/late_device_<8 digits>_<6 digits>.txt. No "..".
	bool IsAllowedEntry(const std::string& zipName);
	// Opens the zip; every entry must be IsAllowedEntry, at most 64. bad: the first that is not.
	bool ZipEntriesAllowed(const std::string& zip, std::string* bad);

	// How much a file is worth when the zip is too big: the lowest goes first (Pack). Ties: the
	// one listed last goes first, so list the newer of two history logs before the older.
	enum Priority : int
	{
		kPrioBotWorkers = 10,    // BotWorkers/DEBUG_worker*.txt: only bot-build problems
		kPrioHistoryOlder = 20,  // the second DebugHistory log
		kPrioSmallExtras = 25,   // ReplayAI/*.ini: tiny, rarely needed
		kPrioHistoryNewest = 30, // the newest DebugHistory log (often the session's first part)
		kPrioLateDevice = 40,    // Incidents/late_device_*.txt
		kPrioIncidents = 50,     // FrameStallIncidents.log, DCodeIncidents.log
		kPrioConfig = 60,        // palettes/menus/controllers/dummy_actions.ini, updater files, LargeAddressSpace.log
		kPrioGenerated = 70,     // WindowsErrorReports.txt, GameFolder.txt, Modules.txt
		kPrioDump = 80,          // the crash dump: everything above goes before it
		kPrioKeep = 100,         // settings.ini, the debug log, crash_context.txt, logs.txt: never left out
	};

	struct Payload
	{
		std::string zipName;
		std::string data;
		int priority = kPrioKeep;
		bool shrinkable = false;   // DEBUG.txt: cut to its head and tail before the dump goes
	};

	// A payload deflated once (Pack only assembles; nothing is compressed twice).
	struct Deflated
	{
		std::string zipName;
		std::string packed;        // raw deflate, or the bytes as they are when stored
		uint64_t rawSize = 0;
		uint32_t crc = 0;
		int priority = kPrioKeep;
		bool stored = false;       // crash_report.dmp.lzma: already compressed
		std::string raw;           // kept only for a shrinkable payload
	};
	// Deflates p (its data is released). False when out of memory or miniz fails.
	bool Deflate(Payload&& p, Deflated& out);

	struct Packed
	{
		bool ok = false;
		bool dumpDropped = false;
		std::string zip;
	};

	// The size rules: the zip stays within kZipCap. The dump (dumpPath, may be empty; a
	// crash_report.dmp is LZMA-compressed to <dumpZipName>.lzma, an old crash.dmp deflated) is
	// counted first. Over the cap, items go lowest Priority first down to kPrioDump; then the
	// shrinkable ones (DEBUG.txt) are cut to 8 MB; then the dump goes; then the shrinkable ones
	// are cut to 2 MB. Each one left out is added to leftOut, and meta(leftOut) is asked again
	// for the payloads that describe the report (report.json, note.txt), so they always list it.
	Packed Pack(std::vector<Deflated> items, const std::wstring& dumpPath, const std::string& dumpZipName,
		std::vector<std::string>& leftOut, const std::function<std::vector<Payload>(const std::vector<std::string>&)>& meta);

	enum class SendResult { Delivered, Retry, Rejected };

	struct SendInfo
	{
		int status = 0;              // HTTP status, 0 when nothing answered
		unsigned long error = 0;     // WinHTTP error when nothing answered
		size_t bodyBytes = 0;
		std::string response;        // the first 64 KB of the answer
		std::string why;             // for the player when not delivered
	};

	// One multipart POST of the zip with its fields; refused (Rejected) without a network call
	// unless id IsReportId and the zip passes ZipEntriesAllowed. 2xx and 409 (the relay already has this id)
	// are Delivered; 400/413/415 Rejected (the same bytes cannot do better); anything else Retry.
	// playerName goes as its own field ("name"), may be empty.
	SendResult Upload(const std::string& url, const std::string& id, const std::string& version, const std::string& zip,
		const std::string& noteFirstLine, const std::string& playerName, bool logsOn, bool crash, SendInfo& info);

	// PendingReports\<id>.zip + <id>.meta (note line, logs on/off, crash yes/no, tries, player
	// name), which the DLL sends at its next start.
	bool Queue(const std::wstring& pendingDir, const std::string& id, const std::string& zip, const std::string& note,
		const std::string& playerName, bool logsOn, bool crash);

	// ---- the "Player name (optional)" field -----------------------------------------------
	// Asked in the "Report a bug" dialog and the next-start crash offer; what was typed last
	// time is offered again. Kept in BBCF_IM\bugreport_name.txt (one UTF-8 line), not
	// settings.ini: settings.ini is read and written through the ANSI code page
	// (Settings::changeSetting, readSettingsFilePropertyString), which mangles the names
	// players actually use (accents, kana).
	constexpr size_t kPlayerNameMax = 32;   // characters (code points), as the relay caps it
	// Control and invisible format characters out, spaces collapsed and trimmed, at most
	// kPlayerNameMax characters. UTF-8 in and out.
	std::string CleanPlayerName(const std::string& name);
	std::string LoadPlayerName(const std::wstring& imDir);
	bool SavePlayerName(const std::wstring& imDir, const std::string& name);
}
