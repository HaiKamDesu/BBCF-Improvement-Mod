#include "BugReportInfo.h"

#include "Core/BugReportPack.h"

#include <Windows.h>
#include <ShlObj.h>
#include <TlHelp32.h>
#include <winevt.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#pragma comment(lib, "version.lib")

namespace BugReportInfo
{
namespace
{
	using BugReportPack::Narrow;

	std::string LowerAscii(std::string s)
	{
		for (char& c : s)
			if (c >= 'A' && c <= 'Z')
				c = (char)(c - 'A' + 'a');
		return s;
	}

	std::string FileTimeLocal(uint64_t ft)
	{
		FILETIME utc{ (DWORD)ft, (DWORD)(ft >> 32) }, local{};
		SYSTEMTIME st{};
		if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &st))
			return "????-??-?? ??:??";
		char b[32];
		snprintf(b, sizeof(b), "%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
		return b;
	}

	std::string KnownFolder(REFKNOWNFOLDERID id)
	{
		wchar_t* p = nullptr;
		std::string out;
		if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p)
			out = Narrow(p);
		if (p)
			CoTaskMemFree(p);
		return out;
	}

	// ---- Event Log ---------------------------------------------------------------------------
	// wevtapi is looked up at run time: the DLL must load where it is missing or a stub (Wine).

	using EvtQuery_t = decltype(&::EvtQuery);
	using EvtNext_t = decltype(&::EvtNext);
	using EvtRender_t = decltype(&::EvtRender);
	using EvtClose_t = decltype(&::EvtClose);

	std::string XmlUnescape(const std::string& s)
	{
		std::string o;
		o.reserve(s.size());
		for (size_t i = 0; i < s.size(); ++i)
		{
			if (s[i] != '&')
			{
				o += s[i];
				continue;
			}
			static const struct { const char* e; char c; } kEnt[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
			bool done = false;
			for (const auto& e : kEnt)
				if (s.compare(i, strlen(e.e), e.e) == 0)
				{
					o += e.c;
					i += strlen(e.e) - 1;
					done = true;
					break;
				}
			if (!done)
				o += '&';
		}
		return o;
	}

	// The text between <tag ...> and </tag>, first one.
	std::string XmlElement(const std::string& xml, const char* tag)
	{
		const std::string open = std::string("<") + tag;
		size_t at = 0;
		while ((at = xml.find(open, at)) != std::string::npos)
		{
			const char next = at + open.size() < xml.size() ? xml[at + open.size()] : '\0';
			if (next == '>' || next == ' ' || next == '/')
				break;
			at += open.size();
		}
		if (at == std::string::npos)
			return {};
		const size_t gt = xml.find('>', at);
		if (gt == std::string::npos || xml[gt - 1] == '/')
			return {};
		const size_t end = xml.find(std::string("</") + tag + ">", gt);
		return end == std::string::npos ? std::string() : XmlUnescape(xml.substr(gt + 1, end - gt - 1));
	}

	std::string XmlAttribute(const std::string& xml, const char* tag, const char* attr)
	{
		const size_t at = xml.find(std::string("<") + tag + " ");
		if (at == std::string::npos)
			return {};
		const size_t gt = xml.find('>', at);
		const std::string head = xml.substr(at, gt == std::string::npos ? std::string::npos : gt - at);
		const std::string key = std::string(attr) + "=";
		const size_t k = head.find(key);
		if (k == std::string::npos || k + key.size() >= head.size())
			return {};
		const char q = head[k + key.size()];
		const size_t end = head.find(q, k + key.size() + 1);
		return end == std::string::npos ? std::string() : XmlUnescape(head.substr(k + key.size() + 1, end - k - key.size() - 1));
	}

	// Every <Data ...>value</Data> (or <Data/>) of EventData, in order.
	std::vector<std::string> XmlDataValues(const std::string& xml)
	{
		std::vector<std::string> v;
		size_t at = 0;
		while ((at = xml.find("<Data", at)) != std::string::npos)
		{
			const size_t gt = xml.find('>', at);
			if (gt == std::string::npos)
				break;
			if (xml[gt - 1] == '/')
			{
				v.push_back({});
				at = gt + 1;
				continue;
			}
			const size_t end = xml.find("</Data>", gt);
			if (end == std::string::npos)
				break;
			v.push_back(XmlUnescape(xml.substr(gt + 1, end - gt - 1)));
			at = end + 7;
		}
		return v;
	}

	struct Entry
	{
		std::string when;   // sortable, UTC
		std::string line;   // one line summary
		std::string body;   // details
		int kind = 0;       // 0 crash, 1 hang, 2 other
		bool eventLog = false;
	};

	// "2026-12-26T22:00:01.1234567Z" -> "2026-12-26 22:00:01 UTC"
	std::string EventTime(const std::string& iso)
	{
		if (iso.size() < 19)
			return iso;
		std::string t = iso.substr(0, 19);
		t[10] = ' ';
		return t + " UTC";
	}

	void QueryEventLog(int days, std::vector<Entry>& out, std::string& status)
	{
		HMODULE wevt = LoadLibraryW(L"wevtapi.dll");
		if (!wevt)
		{
			status = "Event Log: not available on this system (no wevtapi.dll)";
			return;
		}
		const auto query = (EvtQuery_t)GetProcAddress(wevt, "EvtQuery");
		const auto next = (EvtNext_t)GetProcAddress(wevt, "EvtNext");
		const auto render = (EvtRender_t)GetProcAddress(wevt, "EvtRender");
		const auto close = (EvtClose_t)GetProcAddress(wevt, "EvtClose");
		if (!query || !next || !render || !close)
		{
			status = "Event Log: not available on this system";
			FreeLibrary(wevt);
			return;
		}
		wchar_t xpath[256];
		swprintf_s(xpath, L"*[System[(EventID=1000 or EventID=1001 or EventID=1002) and TimeCreated[timediff(@SystemTime) <= %llu]]]",
			(unsigned long long)days * 86400000ull);
		EVT_HANDLE results = query(nullptr, L"Application", xpath, EvtQueryChannelPath | EvtQueryReverseDirection);
		if (!results)
		{
			status = "Event Log: could not be read (error " + std::to_string(GetLastError()) + ")";
			FreeLibrary(wevt);
			return;
		}
		size_t scanned = 0;
		std::vector<wchar_t> buf(16384);
		EVT_HANDLE events[32];
		DWORD got = 0;
		// At most a few thousand entries (other programs crash too) and never long.
		const ULONGLONG started = GetTickCount64();
		while (scanned < 3000 && GetTickCount64() - started < 5000 && next(results, 32, events, 2000, 0, &got) && got > 0)
		{
			for (DWORD i = 0; i < got; ++i)
			{
				DWORD used = 0, props = 0;
				if (!render(nullptr, events[i], EvtRenderEventXml, (DWORD)(buf.size() * sizeof(wchar_t)), buf.data(), &used, &props))
				{
					if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && used < (1u << 20))
					{
						buf.resize(used / sizeof(wchar_t) + 16);
						if (!render(nullptr, events[i], EvtRenderEventXml, (DWORD)(buf.size() * sizeof(wchar_t)), buf.data(), &used, &props))
							used = 0;
					}
					else
						used = 0;
				}
				close(events[i]);
				++scanned;
				if (used == 0)
					continue;
				const std::string xml = Narrow(std::wstring(buf.data(), wcsnlen(buf.data(), used / sizeof(wchar_t))));
				if (LowerAscii(xml).find("bbcf") == std::string::npos)
					continue;
				Entry e;
				const std::string id = XmlElement(xml, "EventID");
				const std::string provider = XmlAttribute(xml, "Provider", "Name");
				e.when = EventTime(XmlAttribute(xml, "TimeCreated", "SystemTime"));
				const std::vector<std::string> d = XmlDataValues(xml);
				auto at = [&](size_t k) { return k < d.size() ? d[k] : std::string("?"); };
				if (id == "1000" && d.size() >= 8)
				{
					// AppName, AppVersion, AppStamp, ModuleName, ModuleVersion, ModuleStamp,
					// ExceptionCode, FaultOffset, ProcessId, StartTime, AppPath, ModulePath, ReportId
					e.kind = 0;
					e.line = "crash: " + at(0) + " " + at(1) + ", faulting module " + at(3) + " " + at(4) +
						", exception 0x" + at(6) + " at offset 0x" + at(7);
					e.body = "  app path: " + at(10) + "\n  module path: " + at(11) + "\n  report id: " + at(12) + "\n";
				}
				else if (id == "1002")
				{
					e.kind = 1;
					e.line = "hang (stopped responding and was closed): " + at(0) + " " + at(1);
				}
				else if (id == "1001" && d.size() >= 6)
				{
					// Bucket, BucketType, EventName, Response, CabId, P1..P10, attached files, ...
					e.kind = 2;   // the same crash/hang as its 1000/1002 entry: not counted twice
					e.line = "WER " + at(2) + ":";
					for (size_t k = 5; k < 15 && k < d.size(); ++k)
						if (!d[k].empty())
							e.line += " " + d[k];
				}
				else
				{
					e.kind = 2;
					e.line = (provider.empty() ? std::string("event") : provider) + " " + id;
				}
				e.eventLog = true;
				if (e.body.empty())
				{
					std::string all;
					for (const std::string& v : d)
						if (!v.empty())
						{
							if (!all.empty()) all += " | ";
							all += v;
						}
					e.body = "  " + all.substr(0, 4096) + "\n";
				}
				e.line = "[" + e.when + "] Event Log " + id + " " + e.line;
				out.push_back(std::move(e));
			}
		}
		close(results);
		FreeLibrary(wevt);
		status = "Event Log: " + std::to_string(scanned) + " Application Error/WER/Hang entries looked at";
	}

	// ---- WER report files ------------------------------------------------------------------

	void ReadWerFiles(int days, std::vector<Entry>& out, std::string& status)
	{
		struct Found { std::wstring path; uint64_t t; };
		std::vector<Found> dirs;
		const uint64_t now = BugReportPack::NowFileTime();
		for (const std::string& base : { KnownFolder(FOLDERID_LocalAppData), KnownFolder(FOLDERID_ProgramData) })
		{
			if (base.empty())
				continue;
			for (const wchar_t* sub : { L"\\Microsoft\\Windows\\WER\\ReportArchive", L"\\Microsoft\\Windows\\WER\\ReportQueue" })
			{
				const std::wstring root = BugReportPack::Widen(base) + sub;
				WIN32_FIND_DATAW fd;
				HANDLE f = FindFirstFileW((root + L"\\*BBCF*").c_str(), &fd);
				if (f == INVALID_HANDLE_VALUE)
					continue;
				do
				{
					if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
						continue;
					const uint64_t t = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
					if (now > t && now - t > (uint64_t)days * BugReportPack::kFileTimeDay)
						continue;
					dirs.push_back({ root + L"\\" + fd.cFileName, t });
				} while (FindNextFileW(f, &fd));
				FindClose(f);
			}
		}
		std::sort(dirs.begin(), dirs.end(), [](const Found& a, const Found& b) { return a.t > b.t; });
		if (dirs.size() > 10)
			dirs.resize(10);
		for (const Found& d : dirs)
		{
			std::string text;
			if (!BugReportPack::ReadCapped(d.path + L"\\Report.wer", 64u << 10, text))
				continue;
			BugReportPack::MakeSendableText(text);
			text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
			Entry e;
			FILETIME ft{ (DWORD)d.t, (DWORD)(d.t >> 32) };
			SYSTEMTIME st{};
			FileTimeToSystemTime(&ft, &st);
			char when[40];
			snprintf(when, sizeof(when), "%04u-%02u-%02u %02u:%02u:%02u UTC", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
			e.when = when;
			const std::string folder = Narrow(d.path.substr(d.path.find_last_of(L'\\') + 1));
			const std::string lower = LowerAscii(folder);
			e.kind = lower.rfind("apphang", 0) == 0 ? 1 : lower.rfind("appcrash", 0) == 0 || lower.rfind("bex", 0) == 0 ? 0 : 2;
			// The signature lines say it in one: Sig[3] module, Sig[6] code, Sig[7] offset.
			auto value = [&](const char* key) {
				const std::string k = std::string("\n") + key + "=";
				const size_t at = ("\n" + text).find(k);
				if (at == std::string::npos) return std::string();
				const size_t from = at + k.size() - 1;
				return text.substr(from, text.find('\n', from) - from);
			};
			e.line = "[" + e.when + "] WER report " + folder + ": " + value("FriendlyEventName") + " " + value("Sig[0].Value") + " " +
				value("Sig[1].Value") + ", module " + value("Sig[3].Value") + " " + value("Sig[4].Value") + ", code " +
				value("Sig[6].Value") + " offset " + value("Sig[7].Value");
			e.body = text;
			if (!e.body.empty() && e.body.back() != '\n')
				e.body += '\n';
			out.push_back(std::move(e));
		}
		status = "WER report folders: " + std::to_string(dirs.size()) + " about BBCF";
	}

	// ---- versions ----------------------------------------------------------------------------

	bool HasVersion(const std::wstring& name)
	{
		const size_t dot = name.find_last_of(L'.');
		if (dot == std::wstring::npos)
			return false;
		std::wstring ext = name.substr(dot);
		for (wchar_t& c : ext) c = (wchar_t)towlower(c);
		return ext == L".dll" || ext == L".exe" || ext == L".asi";
	}

	// "1.2.3.4 (ProductName - FileDescription)", or empty.
	std::string FileVersion(const std::wstring& path)
	{
		DWORD ignored = 0;
		const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
		if (size == 0 || size > (4u << 20))
			return {};
		std::vector<char> data(size);
		if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()))
			return {};
		std::string out;
		VS_FIXEDFILEINFO* fixed = nullptr;
		UINT len = 0;
		if (VerQueryValueW(data.data(), L"\\", (void**)&fixed, &len) && fixed && len >= sizeof(VS_FIXEDFILEINFO))
		{
			char b[64];
			snprintf(b, sizeof(b), "%u.%u.%u.%u", HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
				HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
			out = b;
		}
		struct Lang { WORD lang, cp; };
		Lang* langs = nullptr;
		std::string desc;
		if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", (void**)&langs, &len) && langs && len >= sizeof(Lang))
		{
			for (const wchar_t* key : { L"ProductName", L"FileDescription" })
			{
				wchar_t q[128];
				swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\%s", langs[0].lang, langs[0].cp, key);
				wchar_t* v = nullptr;
				UINT vlen = 0;
				if (VerQueryValueW(data.data(), q, (void**)&v, &vlen) && v && vlen > 1)
				{
					std::string s = Narrow(std::wstring(v, wcsnlen(v, vlen)));
					if (!s.empty() && desc.find(s) == std::string::npos)
						desc += (desc.empty() ? "" : " - ") + s.substr(0, 80);
				}
			}
		}
		if (!desc.empty())
			out += (out.empty() ? "(" : " (") + desc + ")";
		return out;
	}

	std::string Size(uint64_t n)
	{
		char b[32];
		snprintf(b, sizeof(b), "%12llu", (unsigned long long)n);
		return b;
	}

	void ListFolder(const std::wstring& dir, const char* title, std::string& out)
	{
		struct E { std::wstring name; uint64_t t, size; bool isDir; };
		std::vector<E> v;
		WIN32_FIND_DATAW fd;
		HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
		if (f == INVALID_HANDLE_VALUE)
		{
			out += "== " + std::string(title) + ": cannot be listed\n\n";
			return;
		}
		do
		{
			if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
				continue;
			v.push_back({ fd.cFileName, ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime,
				((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 });
		} while (FindNextFileW(f, &fd));
		FindClose(f);
		// Folders first by name, then files newest first.
		std::sort(v.begin(), v.end(), [](const E& a, const E& b) {
			if (a.isDir != b.isDir) return a.isDir;
			if (a.isDir) return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
			return a.t > b.t;
		});
		size_t files = 0;
		for (const E& e : v)
			files += e.isDir ? 0 : 1;
		out += "== " + std::string(title) + " (" + std::to_string(v.size() - files) + " folders, " + std::to_string(files) + " files)\n";
		const size_t kMaxLines = 300;
		size_t shown = 0;
		for (const E& e : v)
		{
			if (shown == kMaxLines)
			{
				out += "  ... " + std::to_string(v.size() - shown) + " more (oldest) not listed\n";
				break;
			}
			++shown;
			out += FileTimeLocal(e.t) + "  " + (e.isDir ? std::string("       <dir>") : Size(e.size)) + "  " + Narrow(e.name);
			if (!e.isDir && HasVersion(e.name))
			{
				const std::string ver = FileVersion(dir + L"\\" + e.name);
				out += "  [" + (ver.empty() ? std::string("no version info") : ver) + "]";
			}
			out += "\n";
		}
		out += "\n";
	}
}

std::string WindowsErrors(int days, size_t maxBytes)
{
	std::vector<Entry> entries;
	std::string eventStatus, werStatus;
	try
	{
		QueryEventLog(days, entries, eventStatus);
		ReadWerFiles(days, entries, werStatus);
	}
	catch (const std::bad_alloc&)
	{
		eventStatus += " (out of memory)";
	}
	std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.when > b.when; });
	// One crash shows up up to three times (1000, 1001, its Report.wer): crashes and hangs are
	// counted from the Event Log's 1000/1002, or from the WER folders where there is no Event Log.
	int events = 0, wer = 0, crashes[2] = {}, hangs[2] = {};
	for (const Entry& e : entries)
	{
		(e.eventLog ? events : wer)++;
		crashes[e.eventLog] += e.kind == 0;
		hangs[e.eventLog] += e.kind == 1;
	}
	const int src = events > 0 ? 1 : 0;
	char summary[256];
	snprintf(summary, sizeof(summary), "Summary: %d Event Log entries and %d WER reports about BBCF in the last %d days (%d crashes, %d hangs)\n",
		events, wer, days, crashes[src], hangs[src]);
	std::string out = "Windows' own records of BBCF crashes and hangs (made when the report was sent, newest first).\n";
	out += summary;
	out += eventStatus + "\n" + werStatus + "\n\n";
	if (entries.empty())
	{
		out += "Nothing found.\n";
		return out;
	}
	out += "== In short\n";
	for (const Entry& e : entries)
		out += e.line + "\n";
	out += "\n== Details\n";
	for (const Entry& e : entries)
	{
		const std::string add = e.line + "\n" + e.body + "\n";
		if (out.size() + add.size() > maxBytes)
		{
			out += "[... older entries left out: the file is capped at " + std::to_string(maxBytes >> 10) + " KB ...]\n";
			break;
		}
		out += add;
	}
	if (out.size() > maxBytes)
		out.resize(maxBytes);
	return out;
}

std::string GameFolderListing(const std::wstring& gameDir)
{
	std::string out = "The game folder when the report was sent: names, sizes, dates (local time), and versions of .exe/.dll/.asi.\n";
	try
	{
		out += "Game folder: " + Narrow(gameDir) + "\n\n";
		ListFolder(gameDir, "game folder", out);
		ListFolder(gameDir + L"\\BBCF_IM", "BBCF_IM", out);
	}
	catch (const std::bad_alloc&)
	{
		out += "\n[out of memory]\n";
	}
	return out;
}

std::string LoadedModules()
{
	// BBCF.exe declares no Windows 10 support, so Windows reports its own DLLs to it as 6.2.x;
	// the build numbers after that are right.
	std::string out = "Modules loaded in BBCF.exe when the report was sent, in load order: base, size, version, path.\n"
		"(Windows shows its own DLLs to this game as version 6.2.x: the build numbers after that are the real ones.)\n\n";
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
	if (snap == INVALID_HANDLE_VALUE)
		return out + "(the module list could not be read, error " + std::to_string(GetLastError()) + ")\n";
	try
	{
		MODULEENTRY32W me{};
		me.dwSize = sizeof(me);
		int n = 0;
		for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
		{
			char head[64];
			snprintf(head, sizeof(head), "%08lX %9lu  ", (unsigned long)(uintptr_t)me.modBaseAddr, (unsigned long)me.modBaseSize);
			const std::string ver = FileVersion(me.szExePath);
			out += head + (ver.empty() ? std::string("-") : ver) + "  " + Narrow(me.szExePath) + "\n";
			++n;
		}
		out += "\n" + std::to_string(n) + " modules\n";
	}
	catch (const std::bad_alloc&)
	{
		out += "\n[out of memory]\n";
	}
	CloseHandle(snap);
	return out;
}
}
