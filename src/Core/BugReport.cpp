#include "BugReport.h"

#include "Core/info.h"
#include "Core/interfaces.h"
#include "Core/LargeAddressAware.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <thread>

#include "Core/BugReportInfo.h"
#include "Core/BugReportPack.h"

namespace BugReport
{
namespace
{
	using namespace BugReportPack;

	constexpr size_t kNoteMax = 4096;
	constexpr DWORD kRateLimitMs = 5 * 60 * 1000;
	constexpr int kMaxBootTries = 5;
	constexpr int kMaxQueueDays = 7;

	std::mutex g_mutex;
	Status g_status;
	std::atomic<bool> g_busy{ false };
	DWORD g_lastSentTick = 0;
	bool g_sentOnce = false;

	void SetStatus(State state, const std::string& detail = std::string())
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status.state = state;
		g_status.detail = detail;
	}

	std::wstring ImDir() { return GamePathW(L"BBCF_IM"); }
	std::wstring PendingDir() { return GamePathW(L"BBCF_IM\\PendingReports"); }
	std::wstring CrashRoot() { return GamePathW(L"BBCF_IM\\CrashReports"); }
	std::wstring OfferMarkerPath() { return GamePathW(L"BBCF_IM\\CrashReports\\report_offer.txt"); }

	bool InOnlineMatch()
	{
		return g_gameVals.pGameMode && g_gameVals.pGameState &&
			*g_gameVals.pGameMode == GameMode_Online && *g_gameVals.pGameState == GameState_InMatch;
	}

	std::string RelayUrlUtf8()
	{
#if defined(BBCF_DEV_TOOLS) || defined(BBCF_TESTER_BUILD)
		// Dev and tester builds only: a release sends to the constant and nowhere else, whatever
		// the environment says.
		char buf[512] = {};
		size_t n = 0;
		if (getenv_s(&n, buf, sizeof(buf), "BBCF_IM_BUGREPORT_URL") == 0 && n > 1)
			return buf;
		// Dev and tester builds: BBCF_IM\bugreport_url.txt names a test relay (a game started by
		// Steam does not get our environment). Same arrangement as replaydb_v2.txt.
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\bugreport_url.txt").c_str(), L"rb") == 0 && f)
		{
			std::string url;
			if (fgets(buf, sizeof(buf), f))
				url = buf;
			fclose(f);
			while (!url.empty() && (url.back() == '\n' || url.back() == '\r' || url.back() == ' '))
				url.pop_back();
			if (!url.empty())
				return url;
		}
#endif
		return DefaultRelayUrl();
	}

	bool ReadWholeFile(const std::wstring& path, std::string& out, uint64_t maxBytes)
	{
		const uint64_t size = FileSize(path);
		if (size == 0 || size > maxBytes)
			return false;
		return ReadCapped(path, maxBytes, out);
	}

	// ---- building the zip ------------------------------------------------------------------

	std::string BuildReportJson(const std::string& id, const Draft& d, const std::vector<std::string>& left)
	{
		std::string j = "{\n";
		auto kv = [&](const char* k, const std::string& v, bool last = false) {
			j += "  \""; j += k; j += "\": \""; j += JsonEscape(v); j += last ? "\"\n" : "\",\n";
		};
		kv("id", id);
		kv("modVersion", MOD_VERSION);
#ifdef BBCF_DEV_TOOLS
		kv("build", "developer");
#else
		kv("build", "release");
#endif
		char when[64];
		const time_t now = time(nullptr);
		tm local{};
		localtime_s(&local, &now);
		strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S %z", &local);
		kv("createdLocal", when);
		kv("generateDebugLogs", d.logsOn ? "on" : "off");
		kv("largeAddressAware", LargeAddressAware::IsProcessLargeAddressAware() ? "yes" : "no");
		kv("language", Localization::GetCurrentLanguage());
		kv("gameMode", g_gameVals.pGameMode ? std::to_string(*g_gameVals.pGameMode) : "?");
		kv("gameState", g_gameVals.pGameState ? std::to_string(*g_gameVals.pGameState) : "?");
		kv("afterCrash", d.afterCrash ? "yes" : "no");
		kv("crashFolder", d.crashFolder);
		kv("playerName", d.playerName);
		std::string leftOut;
		for (const std::string& s : left) { if (!leftOut.empty()) leftOut += "; "; leftOut += s; }
		kv("leftOut", leftOut);
		kv("logBytesThisSession", std::to_string(GetLogCaptureTotalBytes()), true);
		j += "}\n";
		return j;
	}

	// ---- sending ------------------------------------------------------------------------------

	// One POST, logged (the relay's answer included).
	SendResult Send(const std::string& id, const std::string& zip, const std::string& noteFirstLine, const std::string& playerName,
		bool logsOn, bool crash, std::string& why)
	{
		SendInfo info;
		const SendResult r = Upload(RelayUrlUtf8(), id, MOD_VERSION, zip, noteFirstLine, playerName, logsOn, crash, info);
		LOG(1, "[BugReport] POST %s (%zu bytes) -> %d (winhttp error %lu) %.200s\n", id.c_str(), info.bodyBytes, info.status, info.error, info.response.c_str());
		why = info.why;
		return r;
	}

	void Unqueue(const std::wstring& base)
	{
		DeleteFileW((base + L".zip").c_str());
		DeleteFileW((base + L".meta").c_str());
	}

	void BuildAndSendInner(Draft& draft, std::string& note)
	{
		const std::string id = NewReportId();
		const ULONGLONG startedMs = GetTickCount64();
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status = Status();
			g_status.state = State::Building;
			g_status.id = id;
		}
		LOG(1, "[BugReport] building %s (logs %s, %zu files listed)\n", id.c_str(), draft.logsOn ? "on" : "off", draft.files.size());

		std::vector<Deflated> items;
		std::vector<std::string> leftOut;
		const FileEntry* dump = nullptr;
		// One file at a time: read, redact, deflate, release, so only one raw log is in memory at
		// once (a 32-bit process; a 33 MB log is the largest). Out of memory: that file is read
		// again at 4 MB (head + tail), or left out.
		auto addPayload = [&](Payload&& p) {
			MakeSendableText(p.data);
			Redact(p.data);
			const std::string name = p.zipName;
			Deflated z;
			if (Deflate(std::move(p), z))
				items.push_back(std::move(z));
			else
				leftOut.push_back(name + " (not enough memory to pack it)");
		};
		for (const FileEntry& f : draft.files)
		{
			if (!f.include)
			{
				// Nothing is ticked by hand any more: the mod decides. Say why it stayed home.
				if (f.isDump && f.size > DumpSendMax(f.zipName))
					leftOut.push_back(f.zipName + " (" + FormatSize(f.size) + ", too big to send)");
				else if (f.zipName.rfind("CrashReports/", 0) == 0)
					leftOut.push_back(f.zipName + " (an older crash, not this report's)");
				else
					leftOut.push_back(f.zipName + " (not sent)");
				continue;
			}
			if (f.isDump)
			{
				dump = &f;
				continue;
			}
			Payload p{ f.zipName, {}, f.priority, f.shrinkable };
			try
			{
				if (f.isCapture)
				{
					p.data = "GenerateDebugLogs was OFF: this is the log the mod keeps in memory (the session's first 1 MB and its newest 4 MB), saved when the report was made.\n\n";
					p.data += GetLogCapture(4u << 20, 1u << 20);
				}
				else if (!ReadCapped(f.path, f.sendCap, p.data))
				{
					leftOut.push_back(f.zipName + " (could not be read)");
					continue;
				}
				addPayload(std::move(p));
			}
			catch (const std::bad_alloc&)
			{
				std::string().swap(p.data);
				Payload lean{ f.zipName, {}, f.priority, f.shrinkable };
				try
				{
					if (!f.isCapture && ReadCapped(f.path, (std::min<uint64_t>)(f.sendCap, 4u << 20), lean.data))
						addPayload(std::move(lean));
					else
						leftOut.push_back(f.zipName + " (not enough memory to read it)");
				}
				catch (const std::bad_alloc&)
				{
					leftOut.push_back(f.zipName + " (not enough memory to read it)");
				}
			}
		}
		// Made now, on this thread (an Event Log query and a few hundred version reads are too
		// slow for the render thread). Windows' records are the only thing from outside the game
		// folder, and only what concerns BBCF.
		{
			const ULONGLONG genStart = GetTickCount64();
			try
			{
				addPayload({ "WindowsErrorReports.txt", BugReportInfo::WindowsErrors(7, 256u << 10), kPrioGenerated, false });
				addPayload({ "GameFolder.txt", BugReportInfo::GameFolderListing(GetGameDirectoryW()), kPrioGenerated, false });
				addPayload({ "Modules.txt", BugReportInfo::LoadedModules(), kPrioGenerated, false });
			}
			catch (const std::bad_alloc&)
			{
				leftOut.push_back("WindowsErrorReports.txt/GameFolder.txt/Modules.txt (not enough memory)");
			}
			LOG(1, "[BugReport] %s: generated files in %llu ms\n", id.c_str(), GetTickCount64() - genStart);
		}
		if (note.size() > kNoteMax)
			note.resize(kNoteMax);
		const std::string noteFirst = FirstLine(note);

		// The size rules (the dump counted first, the lowest Priority out first) live in Pack.
		const Packed packed = Pack(std::move(items), dump ? dump->path : L"", dump ? dump->zipName : "", leftOut,
			[&](const std::vector<std::string>& left) {
				std::vector<Payload> v;
				v.push_back({ "report.json", BuildReportJson(id, draft, left) });
				if (!note.empty())
					v.push_back({ "note.txt", note });
				return v;
			});
		if (!packed.ok)
		{
			SetStatus(State::Failed, "could not build the zip");
			g_busy = false;
			return;
		}
		const std::string& zip = packed.zip;
		const bool dumpDropped = packed.dumpDropped;
		LOG(1, "[BugReport] %s packed: %zu bytes in %llu ms%s\n", id.c_str(), zip.size(), GetTickCount64() - startedMs, dumpDropped ? " (dump left out)" : "");
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status.zipBytes = zip.size();
			g_status.dumpDropped = dumpDropped;
			g_status.state = State::Sending;
		}
		const bool crash = !draft.crashFolder.empty();
		std::string why;
		const SendResult r = Send(id, zip, noteFirst, draft.playerName, draft.logsOn, crash, why);
		if (r == SendResult::Delivered)
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status.state = State::Sent;
			g_lastSentTick = GetTickCount();
			g_sentOnce = true;
		}
		else if (r == SendResult::Retry)
		{
			Queue(PendingDir(), id, zip, noteFirst, draft.playerName, draft.logsOn, crash);
			SetStatus(State::Queued, why);
			std::lock_guard<std::mutex> lock(g_mutex);
			g_lastSentTick = GetTickCount();
			g_sentOnce = true;
		}
		else
			SetStatus(State::Failed, why);
		LOG(1, "[BugReport] %s: %zu bytes, %s%s\n", id.c_str(), zip.size(),
			r == SendResult::Delivered ? "sent" : r == SendResult::Retry ? "queued for the next start" : "refused",
			dumpDropped ? ", dump left out" : "");
		g_busy = false;
	}

	// A detached thread: nothing may escape it (std::terminate would take the game down).
	void BuildAndSend(Draft draft, std::string note)
	{
		try
		{
			BuildAndSendInner(draft, note);
		}
		catch (const std::exception& e)
		{
			LOG(1, "[BugReport] building the report failed: %s\n", e.what());
			SetStatus(State::Failed, "not enough memory to build the report");
			g_busy = false;
		}
		catch (...)
		{
			LOG(1, "[BugReport] building the report failed\n");
			SetStatus(State::Failed, "the report could not be built");
			g_busy = false;
		}
	}

	void RetryPending()
	{
		Sleep(60 * 1000);   // after the boot burst, and out of the way of the first menus
		const std::wstring dir = PendingDir();
		WIN32_FIND_DATAW fd;
		HANDLE f = FindFirstFileW((dir + L"\\BR-*.zip").c_str(), &fd);
		if (f == INVALID_HANDLE_VALUE)
			return;
		std::vector<std::pair<std::wstring, FILETIME>> found;
		do found.push_back({ fd.cFileName, fd.ftLastWriteTime });
		while (FindNextFileW(f, &fd));
		FindClose(f);

		FILETIME nowFt;
		GetSystemTimeAsFileTime(&nowFt);
		const uint64_t now = ((uint64_t)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
		for (const auto& e : found)
		{
			const std::wstring name = e.first.substr(0, e.first.size() - 4);   // without .zip
			const std::wstring base = dir + L"\\" + name;
			// Only what the mod queued: a BR-XXXX-XXXX name (Upload also checks the zip's entries
			// against the whitelist). Anything else is left where it is, unsent.
			if (!IsReportId(Narrow(name)))
			{
				LOG(1, "[BugReport] PendingReports: skipping %S (not a report id)\n", e.first.c_str());
				continue;
			}
			const uint64_t written = ((uint64_t)e.second.dwHighDateTime << 32) | e.second.dwLowDateTime;
			const uint64_t ageDays = now > written ? (now - written) / (10000000ull * 86400ull) : 0;

			std::string meta;
			ReadWholeFile(base + L".meta", meta, 64 * 1024);
			std::vector<std::string> lines;
			for (size_t p = 0; p <= meta.size();)
			{
				const size_t nl = meta.find('\n', p);
				lines.push_back(meta.substr(p, nl == std::string::npos ? std::string::npos : nl - p));
				if (nl == std::string::npos) break;
				p = nl + 1;
			}
			while (lines.size() < 5) lines.push_back("");   // [4] the player name, absent before it existed
			const int tries = atoi(lines[3].c_str());
			if (ageDays >= (uint64_t)kMaxQueueDays || tries >= kMaxBootTries)
			{
				LOG(1, "[BugReport] giving up on queued %s (%llu days old, %d tries)\n", Narrow(name).c_str(), (unsigned long long)ageDays, tries);
				Unqueue(base);
				continue;
			}
			while (InOnlineMatch())
				Sleep(5000);
			std::string zip;
			if (!ReadWholeFile(base + L".zip", zip, 32ull << 20))
			{
				Unqueue(base);
				continue;
			}
			std::string why;
			const SendResult r = Send(Narrow(name), zip, lines[0], CleanPlayerName(lines[4]), lines[1] == "on", lines[2] == "yes", why);
			if (r == SendResult::Retry)
			{
				const std::string updated = lines[0] + "\n" + lines[1] + "\n" + lines[2] + "\n" + std::to_string(tries + 1) + "\n" +
					lines[4] + "\n";
				WriteWholeFile(base + L".meta", updated.data(), updated.size());
				LOG(1, "[BugReport] queued %s still not sent: %s\n", Narrow(name).c_str(), why.c_str());
				break;   // the server is not there: the rest waits too
			}
			LOG(1, "[BugReport] queued %s %s\n", Narrow(name).c_str(), r == SendResult::Delivered ? "sent" : ("refused: " + why).c_str());
			Unqueue(base);
		}
	}
}

std::string FormatSize(uint64_t bytes)
{
	return BugReportPack::FormatSize(bytes);
}

std::wstring RelayUrl()
{
	return Widen(RelayUrlUtf8());
}

Draft Prepare(bool afterCrash)
{
	Draft d;
	d.afterCrash = afterCrash;
	d.logsOn = IsLoggingEnabled();
	const std::wstring im = ImDir();
	// Only stats and folder listings here (Prepare runs on the render thread); the reading is
	// BuildAndSend's. cap: at most this much of the file goes (its head and newest part).
	auto add = [&](const std::wstring& path, const std::string& zipName, uint64_t cap, int priority = kPrioKeep) {
		const uint64_t size = FileSize(path);
		// A name the relay would refuse sinks the whole report (crash_report.dmp goes as .lzma).
		const bool lzmaDump = zipName.size() > 16 && zipName.compare(zipName.size() - 16, 16, "crash_report.dmp") == 0;
		if (size == 0 || !IsAllowedEntry(lzmaDump ? zipName + ".lzma" : zipName))
			return;
		FileEntry e;
		e.zipName = zipName;
		e.path = path;
		e.size = size;
		e.sendCap = cap;
		e.priority = priority;
		d.files.push_back(e);
	};
	const uint64_t now = NowFileTime();
	add(GamePathW(L"settings.ini"), "settings.ini", 1u << 20);
	if (d.logsOn)
	{
		// The whole file: DEBUG.txt moves to DebugHistory at 32 MB (logger.cpp kDebugFileCapBytes)
		// and real logs deflate ~11x (measured on players' 4.5-6.3 MB logs: 11.4-12.2x), so a
		// full one is ~3 MB in the zip. Cut to its head and tail only when the zip is too full.
		add(im + L"\\DEBUG.txt", "DEBUG.txt", 33u << 20);
		if (!d.files.empty() && d.files.back().zipName == "DEBUG.txt")
			d.files.back().shrinkable = true;
	}
	else
	{
		FileEntry e;
		e.zipName = "DEBUG_capture.txt";
		e.isCapture = true;
		e.size = (std::min<uint64_t>)(GetLogCaptureTotalBytes(), 5u << 20);
		e.sendCap = 5u << 20;
		d.files.push_back(e);
	}
	// The newest is often the first part of this same long session (moved at 32 MB). 12 MB each
	// keeps the worst case (every file at its cap, ~73 MB of text) well inside the relay's 96 MB
	// unpacked limit, the packed dump included.
	int history = 0;
	for (const std::wstring& n : Newest(im + L"\\DebugHistory", L"DEBUG_*.txt", 2, false))
		add(im + L"\\DebugHistory\\" + n, "DebugHistory/" + Narrow(n), 12u << 20, history++ == 0 ? kPrioHistoryNewest : kPrioHistoryOlder);
	add(im + L"\\FrameStallIncidents.log", "FrameStallIncidents.log", 1u << 20, kPrioIncidents);
	add(im + L"\\DCodeIncidents.log", "DCodeIncidents.log", 1u << 20, kPrioIncidents);

	// 4 GB mode decisions (LaaExe.cpp, deleted past 64 KB): out-of-memory crashes.
	add(im + L"\\LargeAddressSpace.log", "LargeAddressSpace.log", 256u << 10, kPrioConfig);
	// "The mod did not update": the updater's log (appended, never trimmed) and its state.
	add(im + L"\\Updater\\logs\\updater.log", "Updater/updater.log", 1u << 20, kPrioConfig);
	add(im + L"\\Updater\\state.ini", "Updater/state.ini", 64u << 10, kPrioConfig);
	// What the player can change besides settings.ini.
	add(GamePathW(L"palettes.ini"), "palettes.ini", 256u << 10, kPrioConfig);
	add(GamePathW(L"menus.ini"), "menus.ini", 256u << 10, kPrioConfig);
	add(im + L"\\controllers.ini", "controllers.ini", 256u << 10, kPrioConfig);
	add(im + L"\\dummy_actions.ini", "dummy_actions.ini", 256u << 10, kPrioConfig);
	// Bot trainer: which build is installed (CPU / GPU / CUDA 12.8) and the timing it measured.
	// Its Python output already goes to DEBUG.txt ([BotTrainer] lines); bots, models and
	// replays never go.
	add(im + L"\\ReplayAI\\Trainer\\installed.ini", "ReplayAI/Trainer/installed.ini", 64u << 10, kPrioSmallExtras);
	add(im + L"\\ReplayAI\\timing.ini", "ReplayAI/timing.ini", 64u << 10, kPrioSmallExtras);
	// A dead keyboard/controller at boot leaves an incident file: the newest, if from the last 3 days.
	{
		const std::vector<FoundFile> late = ListFiles(im + L"\\Incidents", L"late_device_*.txt");
		if (!late.empty() && now - late[0].writeTime < 3 * kFileTimeDay)
			add(im + L"\\Incidents\\" + late[0].name, "Incidents/" + Narrow(late[0].name), 512u << 10, kPrioLateDevice);
	}
	// Ghost Bots build workers (logger.cpp: BBCF_IM\DEBUG_worker<n>[_try<m>].txt): the last
	// build session only (files written within 30 minutes of the newest, which must be from the
	// last 3 days), at most 8 files, 1 MB each, 6 MB in all.
	{
		const std::vector<FoundFile> workers = ListFiles(im, L"DEBUG_worker*.txt");
		uint64_t total = 0;
		int taken = 0;
		if (!workers.empty() && now - workers[0].writeTime < 3 * kFileTimeDay)
			for (const FoundFile& w : workers)
			{
				if (taken == 8 || total >= (6u << 20) || workers[0].writeTime - w.writeTime > 30 * kFileTimeMinute)
					break;
				const uint64_t cap = (std::min<uint64_t>)(1u << 20, (6u << 20) - total);
				const size_t before = d.files.size();
				add(im + L"\\" + w.name, "BotWorkers/" + Narrow(w.name), cap, kPrioBotWorkers);
				if (d.files.size() > before)
				{
					total += (std::min<uint64_t>)(w.size, cap);
					++taken;
				}
			}
	}

	std::string offered;
	const bool hasOffer = afterCrash && PendingCrashOffer(&offered);
	std::wstring crashName = hasOffer ? Widen(offered) : L"";
	if (crashName.empty())
	{
		const std::vector<std::wstring> newest = Newest(CrashRoot(), L"Crash_*", 1, true);
		if (!newest.empty())
			crashName = newest[0];
	}
	if (!crashName.empty() && Exists(CrashRoot() + L"\\" + crashName))
	{
		d.crashFolder = Narrow(crashName);
		const std::wstring b = CrashRoot() + L"\\" + crashName;
		const std::string z = "CrashReports/" + d.crashFolder + "/";
		const size_t before = d.files.size();
		add(b + L"\\crash_context.txt", z + "crash_context.txt", 1u << 20);
		add(b + L"\\logs.txt", z + "logs.txt", 3u << 20);
		// crash_report.dmp is the dump written to be sent (a few MB); bundles from before it
		// existed only have crash.dmp, which goes when it fits.
		if (FileSize(b + L"\\crash_report.dmp") != 0)
			add(b + L"\\crash_report.dmp", z + "crash_report.dmp", 0);
		else
			add(b + L"\\crash.dmp", z + "crash.dmp", 0);
		// A crash from long ago is rarely what is being reported: listed, but not sent unless
		// this report is about it.
		WIN32_FILE_ATTRIBUTE_DATA a{};
		bool recent = afterCrash;
		if (!recent && GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &a))
		{
			FILETIME nowFt;
			GetSystemTimeAsFileTime(&nowFt);
			const uint64_t now = ((uint64_t)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
			const uint64_t t = ((uint64_t)a.ftCreationTime.dwHighDateTime << 32) | a.ftCreationTime.dwLowDateTime;
			recent = now > t && now - t < 3ull * 86400ull * 10000000ull;
		}
		for (size_t i = before; i < d.files.size(); ++i)
		{
			FileEntry& e = d.files[i];
			e.isDump = e.zipName.size() > 4 && e.zipName.compare(e.zipName.size() - 4, 4, ".dmp") == 0;
			e.include = recent && (!e.isDump || e.size <= DumpSendMax(e.zipName));
		}
		if (!recent)
			d.crashFolder.clear();
	}
	return d;
}

bool Start(const Draft& draft, const std::string& note, const std::string& playerName)
{
	bool expected = false;
	if (!g_busy.compare_exchange_strong(expected, true))
		return false;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status = Status();
		g_status.state = State::Building;
	}
	Draft d = draft;
	d.playerName = CleanPlayerName(playerName);
	if (!SavePlayerName(ImDir(), d.playerName))
		LOG(1, "[BugReport] could not remember the player name\n");
	std::thread(BuildAndSend, d, note).detach();
	return true;
}

std::string RememberedPlayerName()
{
	return LoadPlayerName(ImDir());
}

Status Current()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status;
}

void ResetStatus()
{
	if (g_busy)
		return;
	std::lock_guard<std::mutex> lock(g_mutex);
	g_status = Status();
}

std::string BlockedReason()
{
	if (InOnlineMatch())
		return L("Not during an online match. Send it once the match is over.");
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_busy)
		return L("A report is being sent.");
	if (g_sentOnce && GetTickCount() - g_lastSentTick < kRateLimitMs)
		return L("You sent a report a moment ago. You can send another in a few minutes.");
	return std::string();
}

void OnStartup()
{
	static bool s_started = false;
	if (s_started)
		return;
	s_started = true;
	if (GetFileAttributesW(PendingDir().c_str()) == INVALID_FILE_ATTRIBUTES)
		return;
	std::thread(RetryPending).detach();
}

bool PendingCrashOffer(std::string* crashFolder)
{
	std::string name;
	if (!ReadWholeFile(OfferMarkerPath(), name, 4096))
		return false;
	while (!name.empty() && (name.back() == '\n' || name.back() == '\r' || name.back() == ' '))
		name.pop_back();
	if (name.empty() || name.find_first_of("\\/:") != std::string::npos || !Exists(CrashRoot() + L"\\" + Widen(name)))
	{
		DeleteFileW(OfferMarkerPath().c_str());
		return false;
	}
	if (crashFolder)
		*crashFolder = name;
	return true;
}

void AnswerCrashOffer(bool never)
{
	DeleteFileW(OfferMarkerPath().c_str());
	if (never)
	{
		Settings::changeSetting("OfferBugReportAfterCrash", "0");
		Settings::settingsIni.offerBugReportAfterCrash = false;
	}
}

void WriteCrashOfferMarker(const std::wstring& crashRoot, const std::wstring& crashFolderName)
{
	// A dying process: plain Win32, a few bytes.
	char name[MAX_PATH] = {};
	const int n = WideCharToMultiByte(CP_UTF8, 0, crashFolderName.c_str(), (int)crashFolderName.size(), name, sizeof(name) - 1, nullptr, nullptr);
	if (n <= 0)
		return;
	const std::wstring path = crashRoot + L"\\report_offer.txt";
	HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return;
	DWORD w = 0;
	WriteFile(h, name, (DWORD)n, &w, nullptr);
	CloseHandle(h);
}


}
