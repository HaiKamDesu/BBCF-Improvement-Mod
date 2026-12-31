#include "BugReportPack.h"

#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <ShlObj.h>

#include <algorithm>
#include <cstdio>
#include <share.h>
#include <cstdlib>
#include <cstring>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#include "../../depends/lzma/LzmaEnc.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

namespace BugReportPack
{
namespace
{
	// THE ADDRESS (http:// or https://; https needs no other change, see HttpPost).
	// A relay on the replay server's machine that e-mails each report to the developer and
	// stores nothing (bbcf-im-replay-server, bugreport_relay/). Port 5090, a process of its own:
	// an upload on a slow line must never hold one of the replay backend's workers.
	const char* const kRelayUrl = "http://89.167.76.6:5090/api/v1/bugreport";

	bool ReadRange(HANDLE h, uint64_t at, size_t len, std::string& out)
	{
		LARGE_INTEGER pos;
		pos.QuadPart = (LONGLONG)at;
		if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN))
			return false;
		const size_t start = out.size();
		out.resize(start + len);
		size_t done = 0;
		while (done < len)
		{
			DWORD got = 0;
			if (!ReadFile(h, &out[start + done], (DWORD)(std::min<size_t>)(len - done, 1u << 20), &got, nullptr) || got == 0)
				break;
			done += got;
		}
		out.resize(start + done);
		return true;
	}

	struct Target { std::wstring host; int port = 80; bool tls = false; std::wstring path; };

	Target ParseUrl(const std::string& url)
	{
		Target t;
		t.tls = url.rfind("https://", 0) == 0;
		const size_t schemeEnd = url.find("://");
		std::string rest = schemeEnd == std::string::npos ? url : url.substr(schemeEnd + 3);
		const size_t slash = rest.find('/');
		std::string hostPort = slash == std::string::npos ? rest : rest.substr(0, slash);
		t.path = Widen(slash == std::string::npos ? "/api/v1/bugreport" : rest.substr(slash));
		const size_t colon = hostPort.rfind(':');
		t.port = colon != std::string::npos ? atoi(hostPort.c_str() + colon + 1) : (t.tls ? 443 : 80);
		t.host = Widen(colon != std::string::npos ? hostPort.substr(0, colon) : hostPort);
		return t;
	}

	int HttpPost(const Target& t, const std::wstring& headers, const void* data, size_t size, int timeoutMs,
		std::string& response, unsigned long& error)
	{
		response.clear();
		error = 0;
		DWORD status = 0;
		HINTERNET session = WinHttpOpen(L"BBCF-IM", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		HINTERNET connection = nullptr, request = nullptr;
		if (session)
		{
			WinHttpSetTimeouts(session, 10000, 10000, timeoutMs, timeoutMs);
			if (t.tls)
			{
				// Windows 7's WinHTTP offers only SSL3/TLS 1.0 unless told otherwise (TLS 1.1/1.2
				// still need KB3140245 there). TLS 1.3 where the flag is known; refused on older
				// systems, so fall back to 1.2 + 1.1.
				DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
				DWORD withTls13 = protocols | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
				if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &withTls13, sizeof(withTls13)))
#endif
					WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
			}
			connection = WinHttpConnect(session, t.host.c_str(), (INTERNET_PORT)t.port, 0);
		}
		if (connection)
			request = WinHttpOpenRequest(connection, L"POST", t.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, t.tls ? WINHTTP_FLAG_SECURE : 0);
		if (request)
		{
			// The report goes to the relay or nowhere: a redirect (a hijacked DNS name, a captive
			// portal) must not carry the player's logs to another host.
			DWORD noRedirects = WINHTTP_DISABLE_REDIRECTS;
			WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &noRedirects, sizeof(noRedirects));
		}
		if (!request)
			error = GetLastError();
		else if (WinHttpSendRequest(request, headers.c_str(), (DWORD)-1L, (LPVOID)data, (DWORD)size, (DWORD)size, 0) &&
			WinHttpReceiveResponse(request, nullptr))
		{
			DWORD len = sizeof(status);
			WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
			while (response.size() < 65536)
			{
				DWORD available = 0;
				if (!WinHttpQueryDataAvailable(request, &available) || available == 0)
					break;
				const size_t at = response.size();
				response.resize(at + available);
				DWORD read = 0;
				if (!WinHttpReadData(request, &response[at], available, &read))
				{
					response.resize(at);
					break;
				}
				response.resize(at + read);
				if (read == 0)
					break;
			}
		}
		else
			error = GetLastError();
		if (request) WinHttpCloseHandle(request);
		if (connection) WinHttpCloseHandle(connection);
		if (session) WinHttpCloseHandle(session);
		return (int)status;
	}

	// Plain CreateDirectoryW, one level at a time (SHCreateDirectoryExW pulls in COM).
	void EnsureDir(const std::wstring& path)
	{
		if (path.empty() || Exists(path))
			return;
		const size_t cut = path.find_last_of(L"\\/");
		if (cut != std::wstring::npos && cut > 2)
			EnsureDir(path.substr(0, cut));
		CreateDirectoryW(path.c_str(), nullptr);
	}
}

namespace
{
	// [\w.-]+ of the relay's pattern (ASCII word characters, '.', '-'), whole string.
	bool IsNamePart(const std::string& s)
	{
		if (s.empty())
			return false;
		for (unsigned char c : s)
			if (!(isalnum(c) || c == '_' || c == '.' || c == '-') || c >= 0x80)
				return false;
		return true;
	}

	bool StartsWith(const std::string& s, const char* prefix, size_t& rest)
	{
		const size_t n = strlen(prefix);
		if (s.compare(0, n, prefix) != 0)
			return false;
		rest = n;
		return true;
	}
}

bool IsReportId(const std::string& id)
{
	static const char* const kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
	if (id.size() != 12 || id.compare(0, 3, "BR-") != 0 || id[7] != '-')
		return false;
	for (size_t i = 3; i < 12; ++i)
		if (i != 7 && (id[i] == '\0' || !strchr(kAlphabet, id[i])))
			return false;
	return true;
}

namespace
{
	// count ASCII digits at s[at..], exactly n of them
	bool Digits(const std::string& s, size_t at, size_t n)
	{
		if (at + n > s.size())
			return false;
		for (size_t i = at; i < at + n; ++i)
			if (s[i] < '0' || s[i] > '9')
				return false;
		return true;
	}

	// 1 to 3 digits at s[at..]; at is moved past them
	bool SomeDigits(const std::string& s, size_t& at)
	{
		size_t n = 0;
		while (at + n < s.size() && n < 4 && s[at + n] >= '0' && s[at + n] <= '9')
			++n;
		if (n == 0 || n > 3)
			return false;
		at += n;
		return true;
	}
}

bool IsAllowedEntry(const std::string& name)
{
	if (name.find("..") != std::string::npos)
		return false;
	static const char* const kExact[] = { "report.json", "note.txt", "settings.ini", "DEBUG.txt", "DEBUG_capture.txt",
		"FrameStallIncidents.log", "DCodeIncidents.log", "LargeAddressSpace.log", "Updater/updater.log", "Updater/state.ini",
		"palettes.ini", "menus.ini", "controllers.ini", "dummy_actions.ini", "ReplayAI/Trainer/installed.ini",
		"ReplayAI/timing.ini", "WindowsErrorReports.txt", "GameFolder.txt", "Modules.txt" };
	for (const char* e : kExact)
		if (name == e)
			return true;
	size_t at = 0;
	if (StartsWith(name, "DebugHistory/DEBUG_", at))
		return name.size() > at + 4 && name.compare(name.size() - 4, 4, ".txt") == 0 && IsNamePart(name.substr(at, name.size() - 4 - at));
	if (StartsWith(name, "CrashReports/Crash_", at))
	{
		const size_t slash = name.find('/', at);
		if (slash == std::string::npos || !IsNamePart(name.substr(at, slash - at)))
			return false;
		const std::string file = name.substr(slash + 1);
		return file == "crash_context.txt" || file == "logs.txt" || file == "crash.dmp" || file == "crash_report.dmp.lzma";
	}
	if (StartsWith(name, "BotWorkers/DEBUG_worker", at))
	{
		// DEBUG_worker<n>.txt or DEBUG_worker<n>_try<m>.txt (logger.cpp, Ghost Bots workers)
		if (!SomeDigits(name, at))
			return false;
		if (name.compare(at, 4, "_try") == 0)
		{
			at += 4;
			if (!SomeDigits(name, at))
				return false;
		}
		return name.size() == at + 4 && name.compare(at, 4, ".txt") == 0;
	}
	if (StartsWith(name, "Incidents/late_device_", at))
		return name.size() == at + 8 + 1 + 6 + 4 && Digits(name, at, 8) && name[at + 8] == '_' && Digits(name, at + 9, 6) &&
			name.compare(at + 15, 4, ".txt") == 0;
	return false;
}

bool ZipEntriesAllowed(const std::string& zip, std::string* bad)
{
	mz_zip_archive z{};
	if (!mz_zip_reader_init_mem(&z, zip.data(), zip.size(), 0))
	{
		if (bad) *bad = "not a zip";
		return false;
	}
	bool ok = true;
	const mz_uint count = mz_zip_reader_get_num_files(&z);
	if (count == 0 || count > 64)
	{
		ok = false;
		if (bad) *bad = std::to_string(count) + " entries";
	}
	for (mz_uint i = 0; ok && i < count; ++i)
	{
		char name[512] = {};
		mz_zip_reader_get_filename(&z, i, name, sizeof(name));
		if (mz_zip_reader_is_file_a_directory(&z, i) || !IsAllowedEntry(name))
		{
			ok = false;
			if (bad) *bad = name;
		}
	}
	mz_zip_reader_end(&z);
	return ok;
}

const char* DefaultRelayUrl()
{
	return kRelayUrl;
}

std::string Narrow(const std::wstring& w)
{
	if (w.empty()) return {};
	const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s((size_t)n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
	return s;
}

std::wstring Widen(const std::string& s)
{
	if (s.empty()) return {};
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
	return w;
}

uint64_t FileSize(const std::wstring& path)
{
	WIN32_FILE_ATTRIBUTE_DATA d{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return 0;
	return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

bool Exists(const std::wstring& path)
{
	return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

namespace
{
	// head + marker + tail, cut to whole lines; leftOut counts what is missing from the original
	std::string JoinHeadTail(std::string head, std::string tail, uint64_t originalSize)
	{
		const size_t headEnd = head.rfind('\n');
		head.resize(headEnd == std::string::npos ? 0 : headEnd + 1);
		const size_t tailStart = tail.find('\n');
		if (tailStart != std::string::npos)
			tail.erase(0, tailStart + 1);
		char marker[160];
		snprintf(marker, sizeof(marker), "\n[... %llu bytes in the middle of this file left out of the report ...]\n\n",
			(unsigned long long)(originalSize - head.size() - tail.size()));
		std::string out;
		out.reserve(head.size() + tail.size() + 160);
		out = head;
		out += marker;
		out += tail;
		return out;
	}
}

bool ReadCapped(const std::wstring& path, uint64_t cap, std::string& out)
{
	out.clear();
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER sz{};
	GetFileSizeEx(h, &sz);
	const uint64_t size = (uint64_t)sz.QuadPart;
	if (size <= cap)
	{
		ReadRange(h, 0, (size_t)size, out);
		CloseHandle(h);
		return true;
	}
	const size_t headLen = (size_t)(cap / 8);
	const size_t tailLen = (size_t)(cap - headLen);
	std::string head, tail;
	ReadRange(h, 0, headLen, head);
	ReadRange(h, size - tailLen, tailLen, tail);
	CloseHandle(h);
	out = JoinHeadTail(std::move(head), std::move(tail), size);
	return true;
}

void CutMiddle(std::string& s, uint64_t cap)
{
	if (s.size() <= cap)
		return;
	const size_t headLen = (size_t)(cap / 8);
	const size_t tailLen = (size_t)(cap - headLen);
	std::string head = s.substr(0, headLen);
	std::string tail = s.substr(s.size() - tailLen);
	const uint64_t size = s.size();
	s.clear();
	s.shrink_to_fit();
	s = JoinHeadTail(std::move(head), std::move(tail), size);
}

void MakeSendableText(std::string& s)
{
	if (s.size() >= 2 && (unsigned char)s[0] == 0xFF && (unsigned char)s[1] == 0xFE)
	{
		// UTF-16LE with a BOM (Report.wer, an ini saved by Notepad as "Unicode")
		std::wstring w((s.size() - 2) / 2, L'\0');
		if (!w.empty())
			memcpy(&w[0], s.data() + 2, w.size() * sizeof(wchar_t));
		s = Narrow(w);
	}
	for (char& c : s)
		if (c == '\0')
			c = ' ';
}

bool WriteWholeFile(const std::wstring& path, const void* data, size_t size)
{
	HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD w = 0;
	const BOOL ok = WriteFile(h, data, (DWORD)size, &w, nullptr);
	CloseHandle(h);
	return ok && w == size;
}

namespace
{
	inline char Lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

	std::string LowerAscii(std::string s)
	{
		for (char& c : s) c = Lower(c);
		return s;
	}

	bool IsNameChar(unsigned char c) { return isalnum(c) || c == '_' || c >= 0x80; }

	// The original, lower- and upper-case forms (Unicode case, not just ASCII), as UTF-8 and
	// ASCII-lowered for the comparison; duplicates dropped.
	std::vector<std::string> CaseForms(const std::wstring& w)
	{
		std::vector<std::string> out;
		auto add = [&](const std::wstring& v) {
			const std::string u = LowerAscii(Narrow(v));
			if (!u.empty() && std::find(out.begin(), out.end(), u) == out.end())
				out.push_back(u);
		};
		add(w);
		for (DWORD flag : { (DWORD)LCMAP_LOWERCASE, (DWORD)LCMAP_UPPERCASE })
		{
			std::wstring v(w.size() * 2 + 4, L'\0');
			const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, flag, w.c_str(), (int)w.size(), &v[0], (int)v.size(), nullptr, nullptr, 0);
			if (n > 0)
			{
				v.resize((size_t)n);
				add(v);
			}
		}
		return out;
	}

	struct Needle
	{
		std::string match;   // ASCII-lowered
		std::string repl;
		bool wholeWord;      // no name character on either side
		size_t keep;         // bytes of the original kept before repl (a path's "C:\Users\")
	};

	// What identifies the PC's owner, worked out once: the profile folder path in the three ways
	// logs write it (a renamed account, a Microsoft account's cut-short folder or name.DOMAIN
	// differ from the user name), the account name (inside "\Users\<name>" only, see Redact) and
	// the computer name.
	struct Identity
	{
		std::vector<Needle> needles;          // longest first
		std::vector<std::string> userForms;   // for "\Users\<name>"
		bool firstByte[256] = {};
	};

	const Identity& GetIdentity()
	{
		static const Identity id = [] {
			Identity r;
			wchar_t* profile = nullptr;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &profile)) && profile)
			{
				std::wstring p = profile;
				const size_t cut = p.find_last_of(L"\\/");
				if (cut != std::wstring::npos && p.size() - cut > 2)
				{
					for (const std::string& form : CaseForms(p))
					{
						const size_t c = form.find_last_of("\\/");
						const std::string base = form.substr(0, c);        // "c:\users"
						std::string fwd = base, dbl;
						std::replace(fwd.begin(), fwd.end(), '\\', '/');
						for (char ch : base) { dbl += ch; if (ch == '\\') dbl += '\\'; }
						const std::string leaf = form.substr(c + 1);
						r.needles.push_back({ base + "\\" + leaf, "<user>", false, base.size() + 1 });
						r.needles.push_back({ fwd + "/" + leaf, "<user>", false, fwd.size() + 1 });
						r.needles.push_back({ dbl + "\\\\" + leaf, "<user>", false, dbl.size() + 2 });
					}
				}
			}
			if (profile)
				CoTaskMemFree(profile);
			wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = {};
			DWORD n = ARRAYSIZE(pc);
			if (GetComputerNameW(pc, &n) && n >= 3)
				for (const std::string& form : CaseForms(pc))
					r.needles.push_back({ form, "<pc>", true, 0 });
			wchar_t user[256] = {};
			n = ARRAYSIZE(user);
			if (GetUserNameW(user, &n) && n >= 3)   // n counts the terminator; skip 1-char names
				r.userForms = CaseForms(user);
			std::sort(r.needles.begin(), r.needles.end(), [](const Needle& a, const Needle& b) { return a.match.size() > b.match.size(); });
			for (const Needle& nd : r.needles)
			{
				r.firstByte[(unsigned char)nd.match[0]] = true;
				r.firstByte[(unsigned char)toupper((unsigned char)nd.match[0])] = true;
			}
			r.firstByte['\\'] = r.firstByte['/'] = true;   // "\Users\<name>"
			r.firstByte['o'] = r.firstByte['O'] = true;    // "OneDrive - <organisation>"
			return r;
		}();
		return id;
	}
}

// One pass that builds a new string: replacing in place moved the rest of a 4 MB log once per
// hit, and a log with the path on every line took over 10 s. Takes out:
//  - the profile folder ("C:\Users\<folder>", also with / and with doubled \\) -> <user>;
//  - the account name inside any "\Users\<name>" path, any drive, either slash -> <user>;
//  - "OneDrive - <organisation>" folder names (often a company or a real name);
//  - the computer name, as a whole word -> <pc>.
// ASCII letters compare in any case; other letters in the forms Windows' invariant case
// mapping gives (original, lower, upper).
void Redact(std::string& s)
{
	const Identity& id = GetIdentity();
	auto matchesAt = [&](size_t at, const std::string& what) {
		if (at + what.size() > s.size()) return false;
		for (size_t k = 0; k < what.size(); ++k)
			if (Lower(s[at + k]) != what[k]) return false;
		return true;
	};
	static const std::string kOneDrive = "onedrive - ";
	std::string out;
	size_t copiedTo = 0;
	auto replace = [&](size_t from, size_t to, const std::string& with) {
		if (out.empty()) out.reserve(s.size());
		out.append(s, copiedTo, from - copiedTo);
		out += with;
		copiedTo = to;
	};
	for (size_t p = 0; p < s.size(); ++p)
	{
		const unsigned char c0 = (unsigned char)s[p];
		if (!id.firstByte[c0])
			continue;
		bool hit = false;
		for (const Needle& nd : id.needles)
		{
			if (Lower(s[p]) != nd.match[0] || !matchesAt(p, nd.match))
				continue;
			const size_t after = p + nd.match.size();
			if (nd.wholeWord && ((p > 0 && IsNameChar((unsigned char)s[p - 1])) || (after < s.size() && IsNameChar((unsigned char)s[after]))))
				continue;
			// a path needle: only the whole folder name ("\Users\Kam" must not eat "\Users\Kamila")
			if (!nd.wholeWord && after < s.size() && (IsNameChar((unsigned char)s[after]) || s[after] == '-' || s[after] == '.'))
				continue;
			replace(p + nd.keep, after, nd.repl);
			p = after - 1;
			hit = true;
			break;
		}
		if (hit)
			continue;
		if (c0 == '\\' || c0 == '/')
		{
			// "\users\", "/users/" or the doubled "\\users\\" of an escaped path
			const char sep = s[p];
			size_t q = p + 1;
			if (sep == '\\' && q < s.size() && s[q] == '\\') ++q;
			if (!matchesAt(q, "users")) continue;
			q += 5;
			if (q >= s.size() || s[q] != sep) continue;
			++q;
			if (sep == '\\' && q < s.size() && s[q] == '\\') ++q;
			for (const std::string& user : id.userForms)
			{
				if (!matchesAt(q, user))
					continue;
				const size_t after = q + user.size();
				if (after < s.size() && (IsNameChar((unsigned char)s[after]) || s[after] == '-' || s[after] == '.'))
					continue;
				replace(q, after, "<user>");
				p = after - 1;
				break;
			}
			continue;
		}
		if ((c0 == 'o' || c0 == 'O') && matchesAt(p, kOneDrive))
		{
			const size_t from = p + kOneDrive.size();
			size_t to = from;
			while (to < s.size() && !strchr("\\/\"'\r\n<>|:*?", s[to]) && s[to] != '\0')
				++to;
			if (to > from && s.compare(from, to - from, "<org>") != 0)
			{
				replace(from, to, "<org>");
				p = to - 1;
			}
		}
	}
	if (copiedTo == 0)
		return;
	out.append(s, copiedTo, std::string::npos);
	s.swap(out);
}

std::string NewReportId()
{
	static const char* const kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";   // Crockford: no I L O U
	unsigned char r[8] = {};
	if (BCryptGenRandom(nullptr, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		for (int i = 0; i < 8; ++i)
			r[i] = (unsigned char)((t.QuadPart >> (i * 5)) ^ (GetTickCount() >> i) ^ (GetCurrentProcessId() * 31 + i));
	}
	std::string id = "BR-";
	for (int i = 0; i < 8; ++i)
	{
		if (i == 4) id += '-';
		id += kAlphabet[r[i] & 31];
	}
	return id;
}

std::string JsonEscape(const std::string& s)
{
	std::string o;
	for (unsigned char c : s)
	{
		switch (c)
		{
		case '"': o += "\\\""; break;
		case '\\': o += "\\\\"; break;
		case '\n': o += "\\n"; break;
		case '\r': o += "\\r"; break;
		case '\t': o += "\\t"; break;
		default:
			if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
			else o += (char)c;
		}
	}
	return o;
}

std::string FirstLine(const std::string& note)
{
	std::string s = note.substr(0, note.find_first_of("\r\n"));
	if (s.size() > 120)
	{
		s.resize(120);
		// do not cut a UTF-8 character in half
		while (!s.empty() && ((unsigned char)s.back() & 0xC0) == 0x80) s.pop_back();
		if (!s.empty() && ((unsigned char)s.back() & 0x80)) s.pop_back();
	}
	return s;
}

std::string FormatSize(uint64_t bytes)
{
	char b[32];
	if (bytes >= (1ull << 20)) snprintf(b, sizeof(b), "%.1f MB", bytes / 1048576.0);
	else if (bytes >= 1024) snprintf(b, sizeof(b), "%.0f KB", bytes / 1024.0);
	else snprintf(b, sizeof(b), "%llu B", (unsigned long long)bytes);
	return b;
}

std::vector<std::wstring> Newest(const std::wstring& dir, const wchar_t* pattern, size_t count, bool dirs)
{
	struct E { FILETIME t; std::wstring n; };
	std::vector<E> v;
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
	if (f == INVALID_HANDLE_VALUE)
		return {};
	do
	{
		const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (isDir != dirs || fd.cFileName[0] == L'.')
			continue;
		v.push_back({ fd.ftLastWriteTime, fd.cFileName });
	} while (FindNextFileW(f, &fd));
	FindClose(f);
	std::sort(v.begin(), v.end(), [](const E& a, const E& b) { return CompareFileTime(&a.t, &b.t) > 0; });
	std::vector<std::wstring> out;
	for (size_t i = 0; i < v.size() && i < count; ++i)
		out.push_back(v[i].n);
	return out;
}

std::vector<FoundFile> ListFiles(const std::wstring& dir, const wchar_t* pattern)
{
	std::vector<FoundFile> v;
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
	if (f == INVALID_HANDLE_VALUE)
		return v;
	do
	{
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		FoundFile e;
		e.name = fd.cFileName;
		e.writeTime = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
		e.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
		v.push_back(e);
	} while (FindNextFileW(f, &fd));
	FindClose(f);
	std::sort(v.begin(), v.end(), [](const FoundFile& a, const FoundFile& b) { return a.writeTime > b.writeTime; });
	return v;
}

uint64_t NowFileTime()
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

namespace
{
	struct LzmaIn
	{
		ISeqInStream vt;
		FILE* f;
	};
	struct LzmaOut
	{
		ISeqOutStream vt;
		std::string* out;
	};
	SRes LzmaRead(ISeqInStreamPtr p, void* buf, size_t* size)
	{
		const LzmaIn* in = reinterpret_cast<const LzmaIn*>(p);
		*size = fread(buf, 1, *size, in->f);
		return ferror(in->f) ? SZ_ERROR_READ : SZ_OK;
	}
	size_t LzmaWrite(ISeqOutStreamPtr p, const void* buf, size_t size)
	{
		const LzmaOut* o = reinterpret_cast<const LzmaOut*>(p);
		try { o->out->append(static_cast<const char*>(buf), size); }
		catch (...) { return 0; }
		return size;
	}
	void* LzmaAlloc(ISzAllocPtr, size_t size) { return malloc(size); }
	void LzmaFree(ISzAllocPtr, void* address) { free(address); }
}

uint64_t DumpSendMax(const std::string& zipName)
{
	return zipName.size() >= 16 && zipName.compare(zipName.size() - 16, 16, "crash_report.dmp") == 0 ? kReportDumpRawMax : kDumpTryMax;
}

bool LzmaCompressFile(const std::wstring& path, uint32_t dictSize, std::string& out)
{
	out.clear();
	const uint64_t size = FileSize(path);
	if (size == 0)
		return false;
	FILE* f = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
	if (!f)
		return false;
	static const ISzAlloc alloc = { LzmaAlloc, LzmaFree };
	CLzmaEncHandle enc = LzmaEnc_Create(&alloc);
	bool ok = enc != nullptr;
	if (ok)
	{
		// Level 9 with a 4 MB dictionary: ~50 MB of encoder memory, a few seconds. Measured on a
		// real 40 MB report dump: 0.86 MB, the same as 8-32 MB dictionaries or fb 273 (within 1%),
		// against 1.37 MB for deflate level 9 and 0.92 MB for zstd -19.
		CLzmaEncProps props;
		LzmaEncProps_Init(&props);
		props.level = 9;
		props.dictSize = dictSize;
		props.numThreads = 1;
		props.reduceSize = size;
		ok = LzmaEnc_SetProps(enc, &props) == SZ_OK;
		unsigned char header[13] = {};
		SizeT propsSize = 5;
		ok = ok && LzmaEnc_WriteProperties(enc, header, &propsSize) == SZ_OK && propsSize == 5;
		for (int i = 0; i < 8; ++i)
			header[5 + i] = static_cast<unsigned char>(size >> (8 * i));
		try { out.reserve(static_cast<size_t>(size / 8) + 4096); } catch (...) {}
		if (ok)
			out.assign(reinterpret_cast<const char*>(header), sizeof(header));
		LzmaIn in{ { LzmaRead }, f };
		LzmaOut o{ { LzmaWrite }, &out };
		ok = ok && LzmaEnc_Encode(enc, &o.vt, &in.vt, nullptr, &alloc, &alloc) == SZ_OK;
		LzmaEnc_Destroy(enc, &alloc, &alloc);
	}
	fclose(f);
	if (!ok)
		out.clear();
	return ok;
}

bool Deflate(Payload&& p, Deflated& out)
{
	out = Deflated();
	out.zipName = std::move(p.zipName);
	out.priority = p.priority;
	out.rawSize = p.data.size();
	try
	{
		out.crc = (uint32_t)mz_crc32(MZ_CRC32_INIT, (const unsigned char*)p.data.data(), p.data.size());
		size_t len = 0;
		void* buf = p.data.empty() ? nullptr :
			tdefl_compress_mem_to_heap(p.data.data(), p.data.size(), &len, tdefl_create_comp_flags_from_zip_params(MZ_DEFAULT_LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY));
		if (!p.data.empty() && !buf)
			return false;
		if (buf)
		{
			out.packed.assign((const char*)buf, len);
			mz_free(buf);
		}
		else
			out.stored = true;   // empty: stored as nothing
		if (p.shrinkable)
			out.raw = std::move(p.data);
	}
	catch (const std::bad_alloc&)
	{
		return false;
	}
	std::string().swap(p.data);
	return true;
}

namespace
{
	// One archive in memory from parts that are already compressed.
	bool Assemble(const std::vector<Deflated>& items, const std::vector<Payload>& meta, std::string& out)
	{
		mz_zip_archive zip{};
		if (!mz_zip_writer_init_heap(&zip, 0, 1u << 20))
			return false;
		bool ok = true;
		for (const Deflated& d : items)
		{
			if (!ok)
				break;
			if (d.stored)
				ok = mz_zip_writer_add_mem(&zip, d.zipName.c_str(), d.packed.data(), d.packed.size(), MZ_NO_COMPRESSION) != 0;
			else
				ok = mz_zip_writer_add_mem_ex(&zip, d.zipName.c_str(), d.packed.data(), d.packed.size(), nullptr, 0,
					MZ_DEFAULT_LEVEL | MZ_ZIP_FLAG_COMPRESSED_DATA, d.rawSize, d.crc) != 0;
		}
		for (const Payload& p : meta)
			ok = ok && mz_zip_writer_add_mem(&zip, p.zipName.c_str(), p.data.data(), p.data.size(), MZ_DEFAULT_LEVEL);
		void* buf = nullptr;
		size_t len = 0;
		if (ok)
			ok = mz_zip_writer_finalize_heap_archive(&zip, &buf, &len) != 0;
		if (ok)
		{
			try { out.assign((const char*)buf, len); }
			catch (const std::bad_alloc&) { ok = false; }
		}
		if (buf)
			mz_free(buf);
		mz_zip_writer_end(&zip);
		return ok;
	}

	// The dump as one part: crash_report.dmp -> .lzma (stored), an old crash.dmp deflated.
	bool PrepareDump(const std::wstring& path, const std::string& zipName, Deflated& out, std::string& why)
	{
		const uint64_t size = FileSize(path);
		const bool reportDump = zipName.size() >= 16 && zipName.compare(zipName.size() - 16, 16, "crash_report.dmp") == 0;
		if (size == 0 || size > (reportDump ? kReportDumpRawMax : kDumpTryMax))
		{
			why = ", too big to send";
			return false;
		}
		try
		{
			if (reportDump)
			{
				out = Deflated();
				out.zipName = zipName + ".lzma";
				out.priority = kPrioDump;
				out.stored = true;
				if (!LzmaCompressFile(path, kReportDumpDict, out.packed))
				{
					why = ", could not be compressed";
					return false;
				}
				out.rawSize = out.packed.size();
				return true;
			}
			Payload p{ zipName, {}, kPrioDump, false };
			if (!ReadCapped(path, size, p.data) || p.data.size() != size || !Deflate(std::move(p), out))
			{
				why = ", could not be compressed";
				return false;
			}
			return true;
		}
		catch (const std::bad_alloc&)
		{
			why = ", not enough memory to compress it";
			return false;
		}
	}
}

Packed Pack(std::vector<Deflated> items, const std::wstring& dumpPath, const std::string& dumpZipName,
	std::vector<std::string>& leftOut, const std::function<std::vector<Payload>(const std::vector<std::string>&)>& meta)
{
	Packed r;
	// The dump is counted first: the text files make room for it, not the other way round.
	if (!dumpPath.empty())
	{
		Deflated dump;
		std::string why;
		if (PrepareDump(dumpPath, dumpZipName, dump, why))
			items.push_back(std::move(dump));
		else
		{
			r.dumpDropped = true;
			leftOut.push_back(dumpZipName + " (" + FormatSize(FileSize(dumpPath)) + why + ")");
		}
	}
	auto shrink = [&](uint64_t cap) {
		bool any = false;
		for (size_t i = 0; i < items.size(); ++i)
		{
			Deflated& d = items[i];
			if (d.raw.empty() || d.raw.size() <= cap + 4096)   // + the marker line: once cut is enough
				continue;
			const std::string name = d.zipName;
			Payload p{ name, std::move(d.raw), d.priority, true };
			Deflated cut;
			bool ok = false;
			try
			{
				CutMiddle(p.data, cap);
				ok = Deflate(std::move(p), cut);
			}
			catch (const std::bad_alloc&) {}
			if (ok)
			{
				d = std::move(cut);
				leftOut.push_back(name + " (cut to its first and last " + FormatSize(cap) + " to fit)");
			}
			else
			{
				items.erase(items.begin() + i);
				leftOut.push_back(name + " (not enough memory to cut it down)");
			}
			any = true;
			break;   // one at a time: the zip is measured again after each
		}
		return any;
	};
	// Each step makes the zip smaller; Assemble is cheap (nothing is compressed again).
	int stage = 0;   // 0 drop below the dump, 1 cut DEBUG.txt to 8 MB, 2 drop the dump, 3 cut to 2 MB
	for (;;)
	{
		if (!Assemble(items, meta(leftOut), r.zip))
			return r;
		if (r.zip.size() <= kZipCap)
			break;
		bool changed = false;
		while (!changed && stage <= 3)
		{
			if (stage == 0 || stage == 2)
			{
				const int below = stage == 0 ? kPrioDump : kPrioKeep;
				size_t victim = items.size();
				for (size_t i = 0; i < items.size(); ++i)
					if (items[i].priority < below && (victim == items.size() || items[i].priority <= items[victim].priority))
						victim = i;
				if (victim != items.size())
				{
					const Deflated& v = items[victim];
					if (v.priority == kPrioDump)
					{
						r.dumpDropped = true;
						leftOut.push_back(dumpZipName + " (" + FormatSize(FileSize(dumpPath)) + ", too big to send)");
					}
					else
						leftOut.push_back(v.zipName + " (did not fit)");
					items.erase(items.begin() + victim);
					changed = true;
					break;
				}
			}
			else
				changed = shrink(stage == 1 ? (8ull << 20) : (2ull << 20));
			if (!changed)
				++stage;
		}
		if (!changed)
			break;   // nothing left to take out: send what there is (the relay says if it is too big)
	}
	r.ok = true;
	return r;
}

SendResult Upload(const std::string& url, const std::string& id, const std::string& version, const std::string& zip,
	const std::string& noteFirstLine, const std::string& playerName, bool logsOn, bool crash, SendInfo& info)
{
	info = SendInfo();
	// Only what the mod makes leaves the PC: a BR- id and a zip of whitelisted files (the relay
	// checks the same list). Covers the PendingReports retry, where anything could sit.
	std::string bad;
	if (!IsReportId(id))
	{
		info.why = "not a report id";
		return SendResult::Rejected;
	}
	if (!ZipEntriesAllowed(zip, &bad))
	{
		info.why = "not a report (" + bad + ")";
		return SendResult::Rejected;
	}
	const Target t = ParseUrl(url);
	if (t.host.empty())
	{
		info.why = "no relay address";
		return SendResult::Retry;
	}
	char boundary[64];
	snprintf(boundary, sizeof(boundary), "----bbcfim%08lx%08lx", GetTickCount(), GetCurrentProcessId() * 2654435761u);
	std::string body;
	body.reserve(zip.size() + 2048);
	auto field = [&](const char* name, const std::string& value) {
		body += "--"; body += boundary; body += "\r\nContent-Disposition: form-data; name=\""; body += name;
		body += "\"\r\n\r\n"; body += value; body += "\r\n";
	};
	field("id", id);
	field("version", version);
	field("note", noteFirstLine);
	if (!playerName.empty())
		field("name", playerName);
	field("logs", logsOn ? "on" : "off");
	field("crash", crash ? "yes" : "no");
	body += "--"; body += boundary;
	body += "\r\nContent-Disposition: form-data; name=\"report\"; filename=\"" + id + ".zip\"\r\nContent-Type: application/zip\r\n\r\n";
	body += zip;
	body += "\r\n--"; body += boundary; body += "--\r\n";
	info.bodyBytes = body.size();

	const std::wstring headers = L"Content-Type: multipart/form-data; boundary=" + Widen(boundary) +
		L"\r\nX-IM-Report-Id: " + Widen(id) + L"\r\n";
	info.status = HttpPost(t, headers, body.data(), body.size(), 120000, info.response, info.error);
	const int status = info.status;
	if (status >= 200 && status < 300)
		return SendResult::Delivered;
	if (status == 409)   // the relay already has this id: an earlier try got through
		return SendResult::Delivered;
	if (status == 0)
	{
		info.why = "the report server did not answer (error " + std::to_string(info.error) + ")";
		return SendResult::Retry;
	}
	info.why = "the report server answered " + std::to_string(status);
	if (status == 400 || status == 413 || status == 415)
		return SendResult::Rejected;   // sending the same bytes again cannot help
	return SendResult::Retry;          // 429, 5xx: later
}

bool Queue(const std::wstring& pendingDir, const std::string& id, const std::string& zip, const std::string& note,
	const std::string& playerName, bool logsOn, bool crash)
{
	EnsureDir(pendingDir);
	const std::wstring base = pendingDir + L"\\" + Widen(id);
	// The name is the fifth line: a .meta from before it existed has four, and reads as no name.
	const std::string meta = note + "\n" + (logsOn ? "on" : "off") + "\n" + (crash ? "yes" : "no") + "\n0\n" +
		CleanPlayerName(playerName) + "\n";
	// The meta first and the zip under its final name last: the retry lists *.zip, so it never
	// picks up a half-written report.
	if (!WriteWholeFile(base + L".meta", meta.data(), meta.size()))
		return false;
	if (!WriteWholeFile(base + L".zip.part", zip.data(), zip.size()) ||
		!MoveFileExW((base + L".zip.part").c_str(), (base + L".zip").c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW((base + L".zip.part").c_str());
		DeleteFileW((base + L".meta").c_str());
		return false;
	}
	return true;
}

namespace
{
	bool IsInvisible(uint32_t c)
	{
		return c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0xAD || (c >= 0x200B && c <= 0x200F) ||
			(c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF ||
			(c >= 0xFFF9 && c <= 0xFFFB) || (c >= 0xD800 && c <= 0xDFFF);
	}

	std::wstring PlayerNamePath(const std::wstring& imDir)
	{
		return imDir + L"\\bugreport_name.txt";
	}
}

std::string CleanPlayerName(const std::string& name)
{
	// Code points, so a cut never splits a character (UTF-16 surrogate pairs kept together).
	const std::wstring w = Widen(name.size() > 1024 ? name.substr(0, 1024) : name);
	std::wstring out;
	size_t count = 0;
	bool pendingSpace = false;
	for (size_t i = 0; i < w.size() && count < kPlayerNameMax; ++i)
	{
		uint32_t c = w[i];
		size_t units = 1;
		if (c >= 0xD800 && c <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF)
		{
			c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
			units = 2;
		}
		if (c == L' ' || c == L'\t' || c == 0xA0 || c == 0x3000)
		{
			pendingSpace = !out.empty();
			continue;
		}
		if (IsInvisible(c) || c == 0xFFFD)
			continue;
		if (pendingSpace)
		{
			if (count + 2 > kPlayerNameMax)
				break;   // no room for the space and a character after it
			out += L' ';
			++count;
			pendingSpace = false;
		}
		out.append(w, i, units);
		i += units - 1;
		++count;
	}
	return Narrow(out);
}

std::string LoadPlayerName(const std::wstring& imDir)
{
	std::string s;
	if (FileSize(PlayerNamePath(imDir)) > 4096 || !ReadCapped(PlayerNamePath(imDir), 4096, s))
		return std::string();
	if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
		s.erase(0, 3);   // a UTF-8 BOM, if someone saved it with Notepad
	return CleanPlayerName(s.substr(0, s.find_first_of("\r\n")));
}

bool SavePlayerName(const std::wstring& imDir, const std::string& name)
{
	const std::string clean = CleanPlayerName(name);
	if (clean == LoadPlayerName(imDir) && (clean.empty() || Exists(PlayerNamePath(imDir))))
		return true;
	if (clean.empty())
	{
		// Cleared on purpose: the next report starts empty too.
		DeleteFileW(PlayerNamePath(imDir).c_str());
		return true;
	}
	EnsureDir(imDir);
	const std::string line = clean + "\r\n";
	return WriteWholeFile(PlayerNamePath(imDir), line.data(), line.size());
}
}
