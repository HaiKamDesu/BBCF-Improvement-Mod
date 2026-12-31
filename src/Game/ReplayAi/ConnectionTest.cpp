// The replay database window's "Test connection" (see ConnectionTest.h). Kept apart from
// HttpFetch.cpp because wininet.h (the uploader and the update check use WinINet) and winhttp.h
// cannot be included together.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <wininet.h>

#include "ConnectionTest.h"
#include "ReplayDb.h"

#include "Core/info.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <cctype>
#include <memory>
#include <mutex>
#include <thread>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "ws2_32.lib")

namespace ReplayDb
{
int HttpProbe(const std::wstring& host, int port, bool tls, const std::wstring& path, int timeoutMs, size_t maxBody,
	std::string& body, unsigned long& error);
}

namespace ConnectionTest
{
namespace
{
	constexpr int kTimeoutMs = 10000;
	// A check still running this long after it started is shown as timed out, whatever its
	// thread is still waiting for (WinHTTP's timeouts are per phase, and a SYN to a black hole
	// is retried by Windows itself).
	constexpr ULONGLONG kGiveUpMs = 12500;

	struct Run
	{
		std::mutex mutex;
		Row rows[Check_Count];
		ULONGLONG rowStart[Check_Count] = {};
		std::string when;
		bool simulated = false;
		bool logged = false;
	};

	std::mutex g_mutex;
	std::shared_ptr<Run> g_run;

	// ---- one check -----------------------------------------------------------------------------

	struct Result
	{
		bool ok = false;
		Reason reason = Reason_None;
		int code = 0;
	};

	// WinHTTP and WinINet share their error numbers (12000 and up) for everything asked here.
	Result FromInternetError(unsigned long error)
	{
		Result r;
		switch (error)
		{
		case 12002: r.reason = Reason_Timeout; break;                 // ERROR_(WINHTTP|INTERNET)_TIMEOUT
		case 12007: r.reason = Reason_Dns; break;                     // NAME_NOT_RESOLVED
		case 12029: r.reason = Reason_Refused; break;                 // CANNOT_CONNECT
		case 12030: case 12031: r.reason = Reason_Reset; break;       // CONNECTION_ERROR / ABORTED / RESET
		case 12152: r.reason = Reason_BadAnswer; break;               // INVALID_SERVER_RESPONSE
		case 12157: case 12175: case 12169: case 12037: case 12038: case 12044: case 12045:
			r.reason = Reason_Tls; break;                             // secure channel / certificate failures
		default: r.reason = Reason_Other; r.code = (int)error; break;
		}
		return r;
	}

	Result FromStatus(int status, unsigned long error, bool accepted)
	{
		if (status == 0)
			return FromInternetError(error);
		Result r;
		r.ok = accepted;
		if (!accepted)
		{
			r.reason = Reason_Http;
			r.code = status;
		}
		return r;
	}

	// A GET the way the uploader (direct) and the update check (the system's proxy) make theirs.
	int InetProbe(const std::wstring& host, int port, bool tls, const std::wstring& path, bool direct,
		const std::wstring& agent, const wchar_t* headers, unsigned long& error)
	{
		error = 0;
		int status = 0;
		HINTERNET inet = InternetOpenW(agent.c_str(), direct ? INTERNET_OPEN_TYPE_DIRECT : INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
		HINTERNET conn = nullptr, req = nullptr;
		if (inet)
		{
			DWORD timeout = kTimeoutMs;
			InternetSetOptionW(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
			InternetSetOptionW(inet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
			InternetSetOptionW(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
			conn = InternetConnectW(inet, host.c_str(), (INTERNET_PORT)port, nullptr, nullptr, INTERNET_SERVICE_HTTP, 0, 0);
		}
		if (conn)
			req = HttpOpenRequestW(conn, L"GET", path.c_str(), nullptr, nullptr, nullptr,
				INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_UI | (tls ? INTERNET_FLAG_SECURE : 0), 0);
		if (!req)
			error = GetLastError();
		else if (HttpSendRequestW(req, headers, headers ? (DWORD)-1L : 0, nullptr, 0))
		{
			DWORD code = 0, size = sizeof(code);
			if (HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &size, nullptr))
				status = (int)code;
		}
		else
			error = GetLastError();
		if (req) InternetCloseHandle(req);
		if (conn) InternetCloseHandle(conn);
		if (inet) InternetCloseHandle(inet);
		return status;
	}

	// Connects and closes: nothing is sent.
	Result TcpProbe(const char* address, int port)
	{
		Result r;
		WSADATA wsa;
		if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		{
			r.reason = Reason_Other;
			r.code = WSAGetLastError();
			return r;
		}
		SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (s == INVALID_SOCKET)
		{
			r.reason = Reason_Other;
			r.code = WSAGetLastError();
			WSACleanup();
			return r;
		}
		u_long nonBlocking = 1;
		ioctlsocket(s, FIONBIO, &nonBlocking);
		sockaddr_in to = {};
		to.sin_family = AF_INET;
		to.sin_port = htons((u_short)port);
		inet_pton(AF_INET, address, &to.sin_addr);
		int error = 0;
		if (connect(s, (sockaddr*)&to, sizeof(to)) == 0)
			r.ok = true;
		else if ((error = WSAGetLastError()) == WSAEWOULDBLOCK)
		{
			fd_set writable, failed;
			FD_ZERO(&writable); FD_ZERO(&failed);
			FD_SET(s, &writable); FD_SET(s, &failed);
			timeval tv = { kTimeoutMs / 1000, 0 };
			const int n = select(0, nullptr, &writable, &failed, &tv);
			if (n == 0)
				error = WSAETIMEDOUT;
			else if (FD_ISSET(s, &writable))
				r.ok = true;
			else
			{
				int len = sizeof(error);
				getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&error, &len);
			}
		}
		if (!r.ok)
		{
			switch (error)
			{
			case WSAETIMEDOUT: r.reason = Reason_Timeout; break;
			case WSAECONNREFUSED: r.reason = Reason_Refused; break;
			case WSAECONNRESET: r.reason = Reason_Reset; break;
			case WSAENETUNREACH: case WSAEHOSTUNREACH: case WSAENETDOWN: r.reason = Reason_Unreachable; break;
			default: r.reason = Reason_Other; r.code = error; break;
			}
		}
		closesocket(s);
		WSACleanup();
		return r;
	}

	bool Simulating()
	{
#if defined(BBCF_DEV_TOOLS) || defined(BBCF_TESTER_BUILD)
		return GetFileAttributesW(GamePathW(L"BBCF_IM\\conntest_fail.txt").c_str()) != INVALID_FILE_ATTRIBUTES;
#else
		return false;
#endif
	}

	// ---- the run ---------------------------------------------------------------------------------

	bool AllFinal(const Run& run)
	{
		for (const Row& row : run.rows)
			if (row.state == State_Waiting || row.state == State_Running)
				return false;
		return true;
	}

	void LogIfDone(const std::shared_ptr<Run>& run)
	{
		{
			std::lock_guard<std::mutex> lock(run->mutex);
			if (run->logged || !AllFinal(*run))
				return;
			run->logged = true;
		}
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_run != run)
				return;
		}
		const std::string text = ResultsText();
		LOG(1, "%s", text.c_str());
	}

	// False when the screen already gave up on it (Downloads after a search shown as timed out).
	bool Begin(const std::shared_ptr<Run>& run, Check check)
	{
		std::lock_guard<std::mutex> lock(run->mutex);
		if (run->rows[check].state != State_Waiting)
			return false;
		run->rows[check].state = State_Running;
		run->rowStart[check] = GetTickCount64();
		return true;
	}

	void Finish(const std::shared_ptr<Run>& run, Check check, const Result& result, State state = State_Failed)
	{
		{
			std::lock_guard<std::mutex> lock(run->mutex);
			Row& row = run->rows[check];
			if (row.state != State_Running && row.state != State_Waiting)
				return;   // already given up on (timed out on screen)
			row.state = result.ok ? State_Ok : state;
			row.reason = result.ok ? Reason_None : result.reason;
			row.code = result.code;
			row.ms = run->rowStart[check] ? (int)(GetTickCount64() - run->rowStart[check]) : 0;
		}
		LogIfDone(run);
	}

	// Each check's thread. Replay downloads waits for the search's replay name.
	void RunCheck(std::shared_ptr<Run> run, Check check)
	{
		const bool sim = run->simulated;
		std::wstring dbHost;
		int dbPort = 0;
		bool dbTls = false;
		ReplayDb::ServerAddress(dbHost, dbPort, dbTls);
		std::string body;
		unsigned long error = 0;
		switch (check)
		{
		case Check_Search:
		{
			Begin(run, check);
			const int status = ReplayDb::HttpProbe(sim ? L"10.255.255.1" : dbHost, dbPort, dbTls, L"/api/v2/replays?limit=1", kTimeoutMs, 64 * 1024, body, error);
			Result r = FromStatus(status, error, status == 200);
			if (r.ok && body.find("\"replays\"") == std::string::npos)
			{
				r.ok = false;
				r.reason = Reason_BadAnswer;
			}
			Finish(run, check, r);
			// Downloads: one replay the search named
			std::string filename;
			const size_t at = r.ok ? body.find("\"filename\"") : std::string::npos;
			if (at != std::string::npos)
			{
				const size_t q1 = body.find('"', body.find(':', at) + 1);
				const size_t q2 = q1 == std::string::npos ? q1 : body.find('"', q1 + 1);
				if (q2 != std::string::npos)
					filename = body.substr(q1 + 1, q2 - q1 - 1);
			}
			bool safe = !filename.empty() && filename.size() < 80;
			for (char c : filename)
				if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-'))
					safe = false;
			if (!safe)
			{
				Result skip;
				skip.reason = Reason_NeedsSearch;
				Finish(run, Check_Downloads, skip, State_Skipped);
				break;
			}
			if (!Begin(run, Check_Downloads))
				break;
			// Read only its first bytes: that it starts coming is the answer.
			const int dl = ReplayDb::HttpProbe(dbHost, dbPort, dbTls, L"/download/" + utf8_to_utf16(filename), kTimeoutMs, 4096, body, error);
			// 429: the file server's per-minute limit (ReplayDb::Download waits it out) - it answered
			Result d = FromStatus(dl, error, (dl == 200 && !body.empty()) || dl == 429);
			if (dl == 200 && body.empty())
				d.reason = Reason_BadAnswer;
			Finish(run, Check_Downloads, d);
			break;
		}
		case Check_Uploads:
		{
			Begin(run, check);
			// The upload address, asked with a GET: the server answers 405 (it takes only POSTs), so
			// it is there and nothing is sent.
			const std::wstring path = utf8_to_utf16(g_modVals.uploadReplayDataEndpoint.empty() ? std::string("/upload") : g_modVals.uploadReplayDataEndpoint);
			const int status = InetProbe(sim ? L"127.0.0.1" : utf8_to_utf16(g_modVals.uploadReplayDataHost), sim ? 1 : g_modVals.uploadReplayDataPort,
				g_modVals.uploadReplayDataUseTls, path, true, L"im", nullptr, error);
			Finish(run, check, FromStatus(status, error, status == 405 || status == 200 || status == 400));
			break;
		}
		case Check_Website:
		{
			Begin(run, check);
			const int status = ReplayDb::HttpProbe(L"89.167.76.6", 2000, false, L"/", kTimeoutMs, 64 * 1024, body, error);
			Finish(run, check, FromStatus(status, error, status == 200));
			break;
		}
		case Check_Backup:
		{
			Begin(run, check);
			const int status = ReplayDb::HttpProbe(L"bbreplay.ovh", 443, true, L"/", kTimeoutMs, 64 * 1024, body, error);
			Finish(run, check, FromStatus(status, error, status == 200));
			break;
		}
		case Check_Update:
		{
			Begin(run, check);
			// 403: GitHub's hourly limit for one address (the update check is then refused too, but
			// the connection works: it is not this PC's connection).
			const int status = InetProbe(sim ? L"bbcf-im-connection-test.invalid" : L"api.github.com", 443, true,
				L"/repos/HaiKamDesu/BBCF-Improvement-Mod/releases/latest", false, utf8_to_utf16(std::string("BBCFIM/") + MOD_VERSION),
				L"Accept: application/vnd.github+json\r\n", error);
			Finish(run, check, FromStatus(status, error, status == 200 || status == 403));
			break;
		}
		case Check_ArcSys:
			Begin(run, check);
			Finish(run, check, TcpProbe("153.122.81.62", 80));
			break;
		default:
			break;
		}
	}

	const char* StateWord(State s)
	{
		switch (s)
		{
		case State_Ok: return "OK";
		case State_Failed: return "FAILED";
		case State_Skipped: return "skipped";
		case State_Running: return "still running";
		default: return "waiting";
		}
	}
}

void Start()
{
	std::shared_ptr<Run> run = std::make_shared<Run>();
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_run)
		{
			std::lock_guard<std::mutex> runLock(g_run->mutex);
			if (!AllFinal(*g_run))
				return;
		}
		SYSTEMTIME t;
		GetLocalTime(&t);
		char when[32];
		sprintf_s(when, "%04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
		run->when = when;
		run->simulated = Simulating();
		g_run = run;
	}
	LOG(1, "[ConnectionTest] started%s\n", run->simulated ? " (conntest_fail.txt: three checks fail on purpose)" : "");
	// Downloads runs on the search's thread, after it
	for (int c = 0; c < Check_Count; ++c)
		if (c != Check_Downloads)
			std::thread(RunCheck, run, (Check)c).detach();
}

Snapshot Get()
{
	Snapshot out;
	std::shared_ptr<Run> run;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		run = g_run;
	}
	if (!run)
		return out;
	bool gaveUp = false;
	{
		std::lock_guard<std::mutex> lock(run->mutex);
		const ULONGLONG now = GetTickCount64();
		for (int c = 0; c < Check_Count; ++c)
		{
			Row& row = run->rows[c];
			if (row.state == State_Running && now - run->rowStart[c] > kGiveUpMs)
			{
				row.state = State_Failed;
				row.reason = Reason_Timeout;
				row.ms = (int)(now - run->rowStart[c]);
				gaveUp = true;
				// Downloads never starts once the search is given up on
				if (c == Check_Search && run->rows[Check_Downloads].state == State_Waiting)
				{
					run->rows[Check_Downloads].state = State_Skipped;
					run->rows[Check_Downloads].reason = Reason_NeedsSearch;
				}
			}
		}
		out.started = true;
		out.done = AllFinal(*run);
		for (int c = 0; c < Check_Count; ++c)
			out.rows[c] = run->rows[c];
		out.when = run->when;
		out.simulated = run->simulated;
	}
	if (gaveUp)
		LogIfDone(run);
	return out;
}

const char* CheckName(Check check)
{
	switch (check)
	{
	case Check_Search: return "Replay search";
	case Check_Downloads: return "Replay downloads";
	case Check_Uploads: return "Replay uploads";
	case Check_Website: return "Replay database website";
	case Check_Backup: return "Backup replay search";
	case Check_Update: return "Update check";
	case Check_ArcSys: return "ArcSys sign-in server";
	default: return "";
	}
}

const char* CheckWhat(Check check)
{
	switch (check)
	{
	case Check_Search: return "Searching replays, the Overview and Players pages, Ghost Bots";
	case Check_Downloads: return "Watching database replays and making Ghost Bots from them";
	case Check_Uploads: return "Sending your online matches to the database";
	case Check_Website: return "The database's page in your web browser";
	case Check_Backup: return "The older search, used when the first one does not answer";
	case Check_Update: return "Finding new versions of the mod (GitHub)";
	case Check_ArcSys: return "The game's own online sign-in and profile (not the mod's)";
	default: return "";
	}
}

bool IsReplayServer(Check check)
{
	return check == Check_Search || check == Check_Downloads || check == Check_Uploads || check == Check_Website;
}

bool IsDownStatus(int httpStatus)
{
	return httpStatus == 502 || httpStatus == 503 || httpStatus == 504 || (httpStatus >= 520 && httpStatus <= 524);
}

Verdict Judge(const Snapshot& s)
{
	if (!s.done)
		return Verdict_Running;
	bool allOk = true;
	for (const Row& row : s.rows)
		allOk = allOk && row.state == State_Ok;
	if (allOk)
		return Verdict_AllGood;
	// Down for everyone: something else answered from here (so the connection works), and the
	// replay server's failures are a server saying it is down - an HTTP 5xx "down" from it or
	// the Cloudflare in front of it (its answer came back, so nothing blocked the way), or
	// every failure being a refused connection (a server that is not running). 2026-12-29:
	// Apache answered 503, Cloudflare 521, ports 5000/2000 refused, for ten hours.
	const bool otherOk = s.rows[Check_Update].state == State_Ok || s.rows[Check_Backup].state == State_Ok;
	bool httpDown = false, anyFailed = false, allRefusedOrDown = true;
	for (int c = 0; c < Check_Count; ++c)
	{
		const Row& row = s.rows[c];
		if (!IsReplayServer((Check)c) || row.state != State_Failed)
			continue;
		anyFailed = true;
		const bool down = row.reason == Reason_Http && IsDownStatus(row.code);
		httpDown = httpDown || down;
		allRefusedOrDown = allRefusedOrDown && (down || row.reason == Reason_Refused);
	}
	// Refused alone is only "down" while the backup search (another server, another host)
	// answered: both refusing at once is this connection (a firewall, a block, a hosts file),
	// not two servers going down together. A 5xx came from the server itself either way.
	const bool backupFailed = s.rows[Check_Backup].state == State_Failed;
	if (otherOk && anyFailed && (httpDown || (allRefusedOrDown && !backupFailed)))
		return Verdict_ServerDown;
	return Verdict_CantReach;
}

std::string ReasonText(const Row& row, bool localized, Check check)
{
	auto T = [localized](const char* key) { return localized ? L(key) : std::string(key); };
	if (row.reason == Reason_Http && IsDownStatus(row.code))
		return FormatText(T(IsReplayServer(check) ? "The replay server is down (HTTP %d)" : "The server is down (HTTP %d)").c_str(), row.code);
	switch (row.reason)
	{
	case Reason_Dns: return T("The server's name could not be found (DNS)");
	case Reason_Timeout: return T("No answer (timed out)");
	case Reason_Refused: return T("Could not connect (refused or blocked)");
	case Reason_Reset: return T("The connection was cut off");
	case Reason_Tls: return T("The secure connection failed (TLS)");
	case Reason_Unreachable: return T("No route to the server");
	case Reason_Http: return FormatText(T("The server answered HTTP %d").c_str(), row.code);
	case Reason_BadAnswer: return T("The server's answer was not what it should be");
	case Reason_NeedsSearch: return T("Skipped: needs Replay search to work first");
	case Reason_Other: return FormatText(T("Windows error %d").c_str(), row.code);
	default: return std::string();
	}
}

std::string ResultsText()
{
	const Snapshot s = Get();
	if (!s.started)
		return std::string();
	const Verdict verdict = Judge(s);
	std::string text = FormatText("[ConnectionTest] BBCF Improvement Mod %s, test of %s%s: %s\n", MOD_VERSION, s.when.c_str(),
		s.simulated ? " (SIMULATED FAILURES)" : "", verdict == Verdict_Running ? "still running" : verdict == Verdict_AllGood ? "all good"
		: verdict == Verdict_ServerDown ? "the replay server is down for everyone (not this connection)" : "some services can't be reached");
	for (int c = 0; c < Check_Count; ++c)
	{
		const Row& row = s.rows[c];
		text += FormatText("  %-24s %-8s", CheckName((Check)c), StateWord(row.state));
		if (row.state == State_Ok || row.state == State_Failed)
			text += FormatText(" %5d ms", row.ms);
		if (row.state != State_Ok && row.reason != Reason_None)
			text += "  " + ReasonText(row, false, (Check)c);
		text += "\n";
	}
	return text;
}
}
