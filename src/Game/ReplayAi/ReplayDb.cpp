#include "ReplayDb.h"

#include "Core/info.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayFiles/ReplayFile.h"
#include "Web/url_downloader.h"
#include "Web/UploadQueue.h"

#include <thread>
#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <miniz.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <cmath>

namespace ReplayDb
{
namespace
{
	const char* kListHost = "https://bbreplay.ovh";

	// ---- a minimal JSON reader for the flat objects of /api/replays ----------------------------

	void AppendUtf8(std::string& s, uint32_t cp)
	{
		if (cp < 0x80) s += (char)cp;
		else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
		else if (cp < 0x10000) { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
		else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
	}

	struct Reader
	{
		const std::string& s;
		size_t i = 0;
		explicit Reader(const std::string& text) : s(text) {}

		void Ws() { while (i < s.size() && isspace((unsigned char)s[i])) ++i; }
		bool Eat(char c) { Ws(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }

		bool Hex4(uint32_t& v)
		{
			if (i + 4 > s.size()) return false;
			v = 0;
			for (int k = 0; k < 4; ++k)
			{
				const char c = s[i++];
				v <<= 4;
				if (c >= '0' && c <= '9') v |= c - '0';
				else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
				else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
				else return false;
			}
			return true;
		}

		bool String(std::string& out)
		{
			out.clear();
			if (!Eat('"')) return false;
			while (i < s.size())
			{
				const char c = s[i++];
				if (c == '"') return true;
				if (c != '\\') { out += c; continue; }
				if (i >= s.size()) return false;
				const char e = s[i++];
				switch (e)
				{
				case 'n': out += '\n'; break;
				case 't': out += '\t'; break;
				case 'r': out += '\r'; break;
				case 'b': out += '\b'; break;
				case 'f': out += '\f'; break;
				case 'u':
				{
					uint32_t cp = 0;
					if (!Hex4(cp)) return false;
					if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u')
					{
						i += 2;
						uint32_t lo = 0;
						if (!Hex4(lo)) return false;
						cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
					}
					AppendUtf8(out, cp);
					break;
				}
				default: out += e; break;
				}
			}
			return false;
		}

		// Any scalar as text (numbers, true/false/null), or a string.
		bool Scalar(std::string& out, bool& isString)
		{
			Ws();
			if (i < s.size() && s[i] == '"') { isString = true; return String(out); }
			isString = false;
			const size_t start = i;
			while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && !isspace((unsigned char)s[i])) ++i;
			out = s.substr(start, i - start);
			return i > start;
		}
	};

	bool ParseReplays(const std::string& body, std::vector<Entry>& out, int& maxPage)
	{
		maxPage = 0;
		const size_t mp = body.find("\"max_page\"");
		if (mp != std::string::npos)
		{
			const size_t colon = body.find(':', mp);
			if (colon != std::string::npos)
				maxPage = atoi(body.c_str() + colon + 1);
		}
		const size_t arr = body.find("\"replays\"");
		if (arr == std::string::npos)
			return false;
		Reader r(body);
		r.i = body.find('[', arr);
		if (r.i == std::string::npos)
			return false;
		++r.i;
		if (r.Eat(']'))
			return true;
		for (;;)
		{
			if (!r.Eat('{'))
				return false;
			Entry e;
			if (!r.Eat('}'))
			{
				for (;;)
				{
					std::string key, value;
					bool isString = false;
					if (!r.String(key) || !r.Eat(':') || !r.Scalar(value, isString))
						return false;
					if (key == "filename") e.filename = value;
					else if (key == "datetime_") e.datetime = value;
					else if (key == "upload_datetime_") e.uploaded = value;
					else if (key == "recorder_tz")
					{
						e.hasRecorderTz = true;
						e.recorderTzKnown = isString ? !value.empty() : value != "null";
						e.recorderTz = e.recorderTzKnown ? atoi(value.c_str()) : 0;
					}
					else if (key == "p1") e.p1 = value;
					else if (key == "p2") e.p2 = value;
					else if (key == "p1_steamid64") e.p1Steam = _strtoui64(value.c_str(), nullptr, 10);
					else if (key == "p2_steamid64") e.p2Steam = _strtoui64(value.c_str(), nullptr, 10);
					else if (key == "p1_toon") e.p1Char = atoi(value.c_str());
					else if (key == "p2_toon") e.p2Char = atoi(value.c_str());
					else if (key == "winner") e.winner = atoi(value.c_str());
					else if (key == "p1_level") e.p1Level = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "p2_level") e.p2Level = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "p1_color") e.p1Color = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "p2_color") e.p2Color = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "stage") e.stage = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "bgm") e.bgm = isString || value == "null" ? -1 : atoi(value.c_str());
					else if (key == "netplay") e.netplay = isString || value == "null" ? -1 : value == "true" ? 1 : value == "false" ? 0 : atoi(value.c_str());
					else if (key == "p1_stylish") e.p1Stylish = value == "true" || value == "1" ? 1 : value == "false" || value == "0" ? 0 : -1;
					else if (key == "p2_stylish") e.p2Stylish = value == "true" || value == "1" ? 1 : value == "false" || value == "0" ? 0 : -1;
					else if (key == "rounds") e.rounds = isString ? value : std::string();
					else if (key == "match_frames") e.matchFrames = isString || value == "null" ? 0 : atoi(value.c_str());
					if (r.Eat(',')) continue;
					if (r.Eat('}')) break;
					return false;
				}
			}
			out.push_back(e);
			if (r.Eat(',')) continue;
			if (r.Eat(']')) return true;
			return false;
		}
	}

	std::string UrlEscape(const std::string& in)
	{
		static const char* hex = "0123456789ABCDEF";
		std::string out;
		for (unsigned char c : in)
		{
			if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
				out += (char)c;
			else
			{
				out += '%';
				out += hex[c >> 4];
				out += hex[c & 15];
			}
		}
		return out;
	}

	std::string Lower(std::string s)
	{
		// ASCII only; the database's own filter is what handles other scripts.
		for (char& c : s)
			c = (char)tolower((unsigned char)c);
		return s;
	}

	// Whether the input streams of every recorded round (both sides) decode within the first
	// `available` bytes, the way Battle_CopyInputBuffer 0x0069C930 reads them: from 0x8CC
	// rounded up to 4, (word input, word count) pairs per side until the round's length (capped
	// at 0x3840), a pair even for an empty round, six rounds.
	bool InputsFit(const char* file, unsigned long available)
	{
		size_t o = (0x8CC + 3) & ~(size_t)3;
		for (int r = 0; r < 6; ++r)
		{
			int length = *(const int*)(file + 0x488 + r * 0xA0);
			if (length > 0x3840) length = 0x3840;
			for (int side = 0; side < 2; ++side)
			{
				int frames = 0;
				do
				{
					if (o + 4 > available)
						return false;
					frames += *(const unsigned short*)(file + o + 2);
					o += 4;
				} while (frames < length);
			}
		}
		return true;
	}

	bool PlainFilename(const std::string& name)
	{
		if (name.empty() || name.size() > 64)
			return false;
		for (char c : name)
			if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-'))
				return false;
		return true;
	}
}

int HttpGet(const std::wstring& host, int port, bool tls, const std::wstring& path, std::string& body);
int HttpRequest(const std::wstring& host, int port, bool tls, const std::wstring& path, const std::string* post, std::string& body);

// ---- version 2: the database's own API ---------------------------------------------------------

namespace
{
	struct V2Target
	{
		std::wstring host;
		int port = 0;
		bool tls = false;
		bool overridden = false;   // a test server was named: never fall back to bbreplay.ovh
	};

	// The upload host (where replays are downloaded from), or BBCF_IM_REPLAYDB_V2.
	V2Target Target()
	{
		V2Target t;
		char buf[256] = {};
		size_t n = 0;
		std::string url;
		if (getenv_s(&n, buf, sizeof(buf), "BBCF_IM_REPLAYDB_V2") == 0 && n > 1)
			url = buf;
#if defined(BBCF_DEV_TOOLS) || defined(BBCF_TESTER_BUILD)
		// Dev and tester builds: BBCF_IM\replaydb_v2.txt names a test server too (a game started by Steam
		// does not get our environment).
		if (url.empty())
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\replaydb_v2.txt").c_str(), L"rb") == 0 && f)
			{
				if (fgets(buf, sizeof(buf), f))
					url = buf;
				fclose(f);
				while (!url.empty() && (url.back() == '\n' || url.back() == '\r' || url.back() == ' '))
					url.pop_back();
			}
		}
#endif
		if (!url.empty())
		{
			t.tls = url.rfind("https://", 0) == 0;
			const size_t start = url.find("://") == std::string::npos ? 0 : url.find("://") + 3;
			std::string hostPort = url.substr(start);
			const size_t slash = hostPort.find('/');
			if (slash != std::string::npos)
				hostPort.resize(slash);
			const size_t colon = hostPort.rfind(':');
			t.port = colon != std::string::npos ? atoi(hostPort.c_str() + colon + 1) : (t.tls ? 443 : 80);
			t.host = utf8_to_utf16(colon != std::string::npos ? hostPort.substr(0, colon) : hostPort);
			t.overridden = true;
			static std::atomic<bool> s_logged{ false };
			if (!s_logged.exchange(true))   // once: which server a test build talks to
				LOG(1, "[ReplayDb] v2 server overridden: %s\n", url.c_str());
			return t;
		}
		t.host = utf8_to_utf16(g_modVals.uploadReplayDataHost);
		t.port = g_modVals.uploadReplayDataPort;
		t.tls = g_modVals.uploadReplayDataUseTls;
		return t;
	}

	void NoteAnswer(int status);

	int V2GetOnce(const std::string& path, std::string& body)
	{
		const V2Target t = Target();
		if (t.host.empty())
			return 0;
		// 503: a query ran over the server's time limit, usually on a cold cache (a profile's
		// matchup opened for the first time). What it read stays cached, so asking again soon
		// answers quickly: twice more before giving up. (Always called off the render thread.)
		int status = 0;
		for (int attempt = 0; attempt < 3; ++attempt)
		{
			if (attempt)
				Sleep(400 + 800 * (attempt - 1));
			body.clear();
			status = HttpGet(t.host, t.port, t.tls, utf8_to_utf16(path), body);
			if (status != 503)
				break;
			LOG(1, "[ReplayDb] v2 %s -> 503, asking again\n", path.c_str());
		}
		return status;
	}
	int V2Get(const std::string& path, std::string& body)
	{
		const int status = V2GetOnce(path, body);
		NoteAnswer(status);
		return status;
	}
	int V2Post(const std::string& path, const std::string& post, std::string& body)
	{
		const V2Target t = Target();
		return t.host.empty() ? 0 : HttpRequest(t.host, t.port, t.tls, utf8_to_utf16(path), &post, body);
	}
	// Bundles of up to a thousand by POST; a server that only takes the 100 of a GET says so
	// once (anything but 200 to a POST) and is asked that way from then on.
	std::atomic<int> g_bundlePost{ 1 };

	using Json = JsonValue;

	bool ParseJson(Reader& r, Json& out, int depth = 0)
	{
		if (depth > 16)
			return false;
		r.Ws();
		if (r.i >= r.s.size())
			return false;
		const char c = r.s[r.i];
		if (c == '{')
		{
			++r.i;
			out.kind = Json::Object;
			if (r.Eat('}'))
				return true;
			for (;;)
			{
				std::string key;
				Json value;
				if (!r.String(key) || !r.Eat(':') || !ParseJson(r, value, depth + 1))
					return false;
				out.fields.emplace_back(key, std::move(value));
				if (r.Eat(',')) continue;
				return r.Eat('}');
			}
		}
		if (c == '[')
		{
			++r.i;
			out.kind = Json::Array;
			if (r.Eat(']'))
				return true;
			for (;;)
			{
				Json value;
				if (!ParseJson(r, value, depth + 1))
					return false;
				out.items.push_back(std::move(value));
				if (r.Eat(',')) continue;
				return r.Eat(']');
			}
		}
		bool isString = false;
		if (!r.Scalar(out.text, isString))
			return false;
		out.kind = isString ? Json::Text : out.text == "null" ? Json::Null : Json::Number;
		if (out.kind == Json::Null)
			out.text.clear();
		return true;
	}

	// What the server said about a refused request, for the person: the {"error": ...} of its
	// JSON answers (503 "this search takes too long: add a player or a character"), or the text
	// of an HTML error page (a 400 "a name needs at least 2 characters"). "" when it said nothing.
	std::string ServerMessage(const std::string& body)
	{
		std::string said;
		Json j;
		Reader r(body);
		if (ParseJson(r, j) && j.kind == Json::Object)
			said = j.Str("error") == "player_not_found" || j.Str("error").empty() ? j.Str("message") : j.Str("error");
		else
		{
			const size_t a = body.find("<p>"), z = a == std::string::npos ? a : body.find("</p>", a);
			if (z != std::string::npos)
				said = body.substr(a + 3, z - a - 3);
		}
		static const char* const entities[][2] = { { "&#39;", "'" }, { "&quot;", "\"" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&amp;", "&" } };
		for (const auto& e : entities)
			for (size_t at; (at = said.find(e[0])) != std::string::npos;)
				said.replace(at, strlen(e[0]), e[1]);
		if (said.size() > 200)
			said = said.substr(0, 200) + "...";
		return said;
	}

	// The error for a request the server answered with `status`.
	std::string AnswerError(int status, const std::string& body)
	{
		if (status == 0)
			return "no answer from the replay database";
		const std::string said = ServerMessage(body);
		if (!said.empty())
			return "the replay database answered " + std::to_string(status) + ": " + said;
		return status == 503 ? "the replay database is busy, try again in a moment" : "the replay database answered " + std::to_string(status);
	}

	std::string DateParam(int key)
	{
		char buf[16];
		sprintf_s(buf, "%04d-%02d-%02d", key / 10000, key / 100 % 100, key % 100);
		return buf;
	}

	std::string V2Params(const Filter& f)
	{
		std::string q;
		auto add = [&q](const char* k, const std::string& v) { q += std::string(q.empty() ? "" : "&") + k + "=" + v; };
		if (f.steamId) add("player", std::to_string(f.steamId));
		else if (f.name.size() >= 2) add("name", UrlEscape(RecordedName(f.name)));
		if (f.character >= 0) add("character", std::to_string(f.character));
		if (f.opponentSteam) add("opponent", std::to_string(f.opponentSteam));
		else if (f.opponentName.size() >= 2) add("opponent_name", UrlEscape(RecordedName(f.opponentName)));
		if (f.opponent >= 0) add("opponent_character", std::to_string(f.opponent));
		if (f.minLevel > 0) add("min_level", std::to_string(f.minLevel));
		if (f.maxLevel > 0) add("max_level", std::to_string(f.maxLevel));
		if (f.oppMinLevel > 0) add("opponent_min_level", std::to_string(f.oppMinLevel));
		if (f.oppMaxLevel > 0) add("opponent_max_level", std::to_string(f.oppMaxLevel));
		// "This side won" needs a side to be about: with no player, name or character on either
		// side the server refuses result= (400), and the sides are the recorded ones (side 1 the
		// left, as min_level then is), so the winner is asked for by side.
		const bool sided = f.steamId || f.name.size() >= 2 || f.character >= 0 ||
			f.opponentSteam || f.opponentName.size() >= 2 || f.opponent >= 0;
		if (f.result == 1 || f.result == 2)
			sided ? add("result", f.result == 1 ? "win" : "loss") : add("winner", std::to_string(f.result));
		if (f.dateFrom) add("from", DateParam(f.dateFrom));
		if (f.dateTo) add("to", DateParam(f.dateTo) + "%2023:59:59");
		if (f.uploadedFrom) add("uploaded_from", DateParam(f.uploadedFrom));
		if (f.uploadedTo) add("uploaded_to", DateParam(f.uploadedTo) + "%2023:59:59");
		if (f.stage >= 0) add("stage", std::to_string(f.stage));
		if (f.netplay >= 0) add("netplay", std::to_string(f.netplay));
		if (f.roundsToWin > 0) add("rounds_to_win", std::to_string(f.roundsToWin));
		if (f.roundTime >= 0) add("round_time", std::to_string(f.roundTime));
		if (f.stylish >= 0) add("stylish", std::to_string(f.stylish));
		if (f.recorderName.size() >= 2) add("recorder_name", UrlEscape(f.recorderName));
		if (f.sort == 1) add("sort", "oldest");
		if (f.sort == 2) add("sort", "uploaded");
		return q;
	}

	// Pages are numbered for the callers; version 2 continues from a cursor. The cursors of a
	// query are kept so page k is one request when page k-1 was seen.
	struct CursorChain
	{
		std::vector<std::string> cursors{ "" };   // cursors[k] starts page k; "" = from the start
		bool ended = false;   // the last page is known (cursors.size() pages)
		int count = -1;
	};
	std::mutex g_v2Mutex;
	std::map<std::string, CursorChain> g_chains;
	int g_v2State = -1;           // -1 not asked, 0 no, 1 yes
	ULONGLONG g_v2CheckedMs = 0;  // when it was last asked (0 = never)
	ULONGLONG g_v2WantedMs = 0;   // a replay window that uses the database was last drawn (KeepChecking)
	bool g_v2Probing = false;     // KeepChecking's own check is running
	ULONGLONG g_v2DownSinceMs = 0;  // the first failed check of the current outage
	// After a failure the server is asked again this soon: every minute while a window that
	// uses it is open (so a short outage ends on screen quickly), else every 10 minutes (a test
	// server named by replaydb_v2.txt: 15 s).
	constexpr ULONGLONG kRetryWantedMs = 60000;
	constexpr ULONGLONG kRetryIdleMs = 600000;
	constexpr ULONGLONG kRetryIdleTestMs = 15000;
	constexpr ULONGLONG kWantedForMs = 5000;

	// Caller holds g_v2Mutex.
	ULONGLONG RetryMs(ULONGLONG now)
	{
		if (g_v2WantedMs && now - g_v2WantedMs < kWantedForMs)
			return kRetryWantedMs;
		return Target().overridden ? kRetryIdleTestMs : kRetryIdleMs;
	}

	// The answers of a server that is down, not of one that is refusing a single question:
	// no connection at all (0) or a proxy/gateway saying the server behind it is not there
	// (Cloudflare's 52x, 502/504, and 503 even after V2Get's two extra tries).
	bool IsDownStatus(int status)
	{
		return status == 0 || status == 502 || status == 503 || status == 504 || (status >= 520 && status <= 524);
	}

	// Any version 2 answer: a "down" one while the database was thought to be up makes HasV2 ask
	// again (one light request) instead of trusting "yes" for the rest of the session, so an
	// outage that starts mid-session switches the search to the backup within one check.
	void NoteAnswer(int status)
	{
		if (!IsDownStatus(status))
			return;
		std::lock_guard<std::mutex> lock(g_v2Mutex);
		if (g_v2State != 1)
			return;
		g_v2State = -1;
		LOG(1, "[ReplayAi] replay database answered %d: asking again whether it is up\n", status);
	}

	// "2026-11-15 20:29:08" -> "Sun, 15 Nov 2026 20:29:08 GMT", the form the rest of the mod reads.
	std::string HttpDate(const std::string& v2)
	{
		int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
		if (sscanf_s(v2.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6 || mo < 1 || mo > 12)
			return v2;
		static const char* const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		static const char* const days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
		// Day of the week (Sakamoto).
		static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
		const int yy = mo < 3 ? y - 1 : y;
		const int wd = (yy + yy / 4 - yy / 100 + yy / 400 + t[mo - 1] + d) % 7;
		char buf[48];
		sprintf_s(buf, "%s, %02d %s %d %02d:%02d:%02d GMT", days[wd], d, months[mo - 1], y, h, mi, se);
		return buf;
	}

	bool QueryPageV2(const Filter& filter, int page, int perPage, std::vector<Entry>& out, int& maxPage, std::string& error, int* exactCount)
	{
		const std::string params = V2Params(filter);
		const std::string key = params + "#" + std::to_string(perPage);
		for (;;)
		{
			std::string cursor;
			int at = 0;
			bool jump = false;   // straight to the page by offset (the server allows up to the 10,000th match)
			bool needCount = false;
			{
				std::lock_guard<std::mutex> lock(g_v2Mutex);
				CursorChain& chain = g_chains[key];
				needCount = chain.count < 0;
				if (page < (int)chain.cursors.size())
					at = page;
				else if (!chain.ended && (long long)page * perPage <= 10000 && page > (int)chain.cursors.size())
				{
					at = page;
					jump = true;
				}
				else if (chain.ended)
				{
					maxPage = (int)chain.cursors.size();
					if (exactCount)
						*exactCount = chain.count;
					return true;   // past the last page: nothing
				}
				else
					at = (int)chain.cursors.size() - 1;   // walk forward from the last page known
				if (!jump)
					cursor = chain.cursors[at];
			}
			std::string path = "/api/v2/replays?limit=" + std::to_string(perPage) + (params.empty() ? "" : "&" + params);
			if (jump)
				path += "&offset=" + std::to_string(page * perPage);
			else if (!cursor.empty())
				path += "&cursor=" + UrlEscape(cursor);
			if (at == 0 || needCount)
				path += "&count=1";
			std::string body;
			const int status = V2Get(path, body);
			Json j;
			Reader r(body);
			if (status != 200 || !ParseJson(r, j) || j.kind != Json::Object)
			{
				error = status == 200 ? "the replay database sent an answer that could not be read" : AnswerError(status, body);
				LOG(1, "[ReplayAi] v2 %s -> %d %.200s\n", path.c_str(), status, body.c_str());
				return false;
			}
			const std::string next = j.Str("next_cursor");
			int count = -1;
			{
				std::lock_guard<std::mutex> lock(g_v2Mutex);
				CursorChain& chain = g_chains[key];
				if (j.Get("count"))
					chain.count = (int)j.Int("count");
				if (!jump && at + 1 == (int)chain.cursors.size())
				{
					if (next.empty())
						chain.ended = true;
					else
						chain.cursors.push_back(next);
				}
				count = chain.count;
				if (exactCount)
					*exactCount = count;
				maxPage = count >= 0 ? (count + perPage - 1) / perPage : (int)chain.cursors.size() + (chain.ended ? 0 : 1);
			}
			if (at != page)
				continue;   // a page on the way to the one asked for
			int ignored = 0;
			const size_t before = out.size();
			if (!ParseReplays(body, out, ignored))
			{
				out.resize(before);
				error = "the replay database answered something unexpected";
				return false;
			}
			for (size_t k = before; k < out.size(); ++k)
			{
				out[k].datetime = HttpDate(out[k].datetime);
				out[k].uploaded = HttpDate(out[k].uploaded);
			}
			return true;
		}
	}
}

bool IsPlayerNotFound(int status, const std::string& body)
{
	return status == 404 && (body.find("\"player_not_found\"") != std::string::npos
		|| body.find("no replays of this player") != std::string::npos);
}

bool V2GetJson(const std::string& path, JsonValue& out, std::string& error, bool* notFound)
{
	std::string body;
	const int status = V2Get(path, body);
	out = JsonValue();
	if (notFound)
		*notFound = false;
	Reader r(body);
	if (status == 200 && ParseJson(r, out))
		return true;
	if (IsPlayerNotFound(status, body))
	{
		if (notFound)
			*notFound = true;
		error = "this player has no replays on the replay database";
		return false;
	}
	error = AnswerError(status, body);
	LOG(1, "[ReplayDb] v2 %s -> %d %.200s\n", path.c_str(), status, body.c_str());
	return false;
}

int V2State()
{
	std::lock_guard<std::mutex> lock(g_v2Mutex);
	return g_v2State;
}

std::wstring WebsiteUrl()
{
	const V2Target t = Target();
	if (!t.overridden)
		return REPLAY_DB_FRONTEND;
	// a test server: its own copy of the website (backend/web.py serves it at /web/)
	return std::wstring(t.tls ? L"https://" : L"http://") + t.host + L":" + std::to_wstring(t.port) + L"/web/";
}

void ServerAddress(std::wstring& host, int& port, bool& tls)
{
	const V2Target t = Target();
	host = t.host;
	port = t.port;
	tls = t.tls;
}

bool HasV2()
{
	ULONGLONG downSince = 0;
	{
		std::lock_guard<std::mutex> lock(g_v2Mutex);
		const ULONGLONG now = GetTickCount64();
		if (g_v2State == 1 || (g_v2State == 0 && now - g_v2CheckedMs < RetryMs(now)))
			return g_v2State == 1;
		downSince = g_v2State == 0 ? g_v2DownSinceMs : 0;
	}
	std::string body;
	int status = 0;
	if (downSince)
	{
		// known to be down: one request per check, no extra tries on 503
		const V2Target t = Target();
		status = t.host.empty() ? 0 : HttpGet(t.host, t.port, t.tls, L"/api/v2/replays?limit=1", body);
	}
	else
		status = V2GetOnce("/api/v2/replays?limit=1", body);
	const bool yes = status == 200 && body.find("\"replays\"") != std::string::npos;
	std::lock_guard<std::mutex> lock(g_v2Mutex);
	const ULONGLONG now = GetTickCount64();
	if (!yes && g_v2State != 0)
		g_v2DownSinceMs = now;
	g_v2State = yes ? 1 : 0;
	g_v2CheckedMs = now;
	if (yes)
		UploadQueue::Kick();   // replays kept while it was down go now (it only wakes the queue's worker)
	if (yes && downSince)
	{
		LOG(1, "[ReplayAi] replay database API v2: yes (status %d), back after %llu s\n", status, (now - downSince) / 1000);
	}
	else
	{
		LOG(1, "[ReplayAi] replay database API v2: %s (status %d)%s\n", yes ? "yes" : "no", status,
			yes ? "" : FormatText(", next check in %llu s", RetryMs(now) / 1000).c_str());
	}
	return yes;
}

void KeepChecking()
{
	const ULONGLONG now = GetTickCount64();
	{
		std::lock_guard<std::mutex> lock(g_v2Mutex);
		g_v2WantedMs = now;
		// down and due, or "up" forgotten after a failed answer (NoteAnswer); never the first
		// check (whatever opened the window asks that itself)
		const bool due = (g_v2State == 0 && now - g_v2CheckedMs >= RetryMs(now)) || (g_v2State == -1 && g_v2CheckedMs);
		if (g_v2Probing || !due)
			return;
		g_v2Probing = true;
	}
	std::thread([]() {
		HasV2();
		std::lock_guard<std::mutex> lock(g_v2Mutex);
		g_v2Probing = false;
	}).detach();
}

bool QueryPage(const std::string& nameFilter, int charFilter, int page, int perPage,
	std::vector<Entry>& out, int& maxPage, std::string& error)
{
	Filter f;
	f.name = nameFilter;
	f.character = charFilter;
	return QueryPage(f, page, perPage, out, maxPage, error);
}

bool CountReplays(const Filter& filter, int& count, std::string& error)
{
	std::vector<Entry> one;
	int maxPage = 0;
	if (!QueryPage(filter, 0, 1, one, maxPage, error))
		return false;
	count = one.empty() ? 0 : maxPage;
	return true;
}

// How many replays the player has on each character: one count per character, all asked at
// once (each is a ~9 s wait at the database; 36 side by side took 8.7 s, 2026-11-15). WinHTTP,
// because WinINet would run them six at a time. The database answers 404 for none.
bool CountPerCharacter(uint64_t steamId, int characters, int* counts)
{
	if (HasV2())
	{
		std::string body;
		const int status = V2Get("/api/v2/players/" + std::to_string(steamId), body);
		for (int c = 0; c < characters; ++c)
			counts[c] = status == 404 ? 0 : -1;
		if (status == 404)
			return true;
		Json j;
		Reader r(body);
		if (status == 200 && ParseJson(r, j) && j.Get("characters"))
		{
			for (int c = 0; c < characters; ++c)
				counts[c] = 0;
			for (const Json& ch : j.Get("characters")->items)
			{
				const int c = (int)ch.Int("character", -1);
				if (c >= 0 && c < characters)
					counts[c] = (int)ch.Int("replays");
			}
			return true;
		}
		return false;
	}
	std::vector<std::thread> threads;
	for (int c = 0; c < characters; ++c)
	{
		counts[c] = -1;
		threads.emplace_back([steamId, c, counts]() {
			const std::string path = "/api/replays?page=1&per_page=1&p1_steamid64=" + std::to_string(steamId) +
				"&p1_character_id=" + std::to_string(c);
			std::string body;
			const int status = Target().overridden ? -1 : HttpGet(L"bbreplay.ovh", 443, true, utf8_to_utf16(path), body);
			if (status == 404)
				counts[c] = 0;
			else if (status == 200)
			{
				const size_t at = body.find("\"max_page\":");
				if (at != std::string::npos)
					counts[c] = atoi(body.c_str() + at + 11);
			}
		});
	}
	bool all = true;
	for (int c = 0; c < characters; ++c)
	{
		threads[c].join();
		all = all && counts[c] >= 0;
	}
	return all;
}

bool ParseSteamId(const std::string& text, uint64_t& out)
{
	std::string digits;
	const size_t at = text.find("/profiles/");
	const size_t start = at == std::string::npos ? 0 : at + 10;
	for (size_t i = start; i < text.size(); ++i)
	{
		const char c = text[i];
		if (c >= '0' && c <= '9')
			digits += c;
		else if (at != std::string::npos && (c == '/' || c == '?'))
			break;
		else if (!(c == ' ' && digits.empty()))
			return false;
	}
	if (digits.size() != 17 || digits.compare(0, 4, "7656") != 0)
		return false;
	out = _strtoui64(digits.c_str(), nullptr, 10);
	return true;
}

bool ResolveSteamLink(const std::string& text, uint64_t& out)
{
	const size_t at = text.find("steamcommunity.com/id/");
	if (at == std::string::npos)
		return false;
	std::string name = text.substr(at + 22);
	name = name.substr(0, name.find_first_of("/?# \r\n"));
	if (name.empty())
		return false;
	for (char c : name)
		if (!isalnum((unsigned char)c) && c != '_' && c != '-')
			return false;
	std::string body;
	const int status = HttpGet(L"steamcommunity.com", 443, true, L"/id/" + utf8_to_utf16(name) + L"/?xml=1", body);
	const size_t tag = body.find("<steamID64>");
	const bool ok = status == 200 && tag != std::string::npos && ParseSteamId(body.substr(tag + 11, 17), out);
	LOG(1, "[ReplayDb] Steam link /id/%s: HTTP %d, %zu bytes, %s\n", name.c_str(), status, body.size(),
		ok ? std::to_string(out).c_str() : "no account");
	return ok;
}

bool QueryPage(const Filter& filter, int page, int perPage, std::vector<Entry>& out, int& maxPage,
	std::string& error, int* exactCount)
{
	if (exactCount)
		*exactCount = -1;
	if (HasV2())
		return QueryPageV2(filter, page, perPage, out, maxPage, error, exactCount);
	if (Target().overridden)
	{
		// A test server is set (replaydb_v2.txt / BBCF_IM_REPLAYDB_V2) but did not answer: fail
		// instead of reading the real database, so a test build never talks to production.
		error = "the test replay server is not answering";
		return false;
	}
	std::string url = std::string(kListHost) + "/api/replays?page=" + std::to_string(page + 1) +
		"&per_page=" + std::to_string(perPage);
	if (!filter.name.empty())
		url += "&p1=" + UrlEscape(filter.name);
	if (!filter.opponentName.empty())
		url += "&p2=" + UrlEscape(filter.opponentName);
	if (filter.steamId)
		url += "&p1_steamid64=" + std::to_string(filter.steamId);
	if (filter.character >= 0)
		url += "&p1_character_id=" + std::to_string(filter.character);
	if (filter.opponent >= 0)
		url += "&p2_character_id=" + std::to_string(filter.opponent);
	std::wstring wurl = utf8_to_utf16(url);
	const std::string body = DownloadUrl(wurl);
	if (body.empty())
	{
		error = "no answer from the replay database";
		return false;
	}
	const size_t before = out.size();
	if (!ParseReplays(body, out, maxPage))
	{
		out.resize(before);
		error = "the replay database answered something unexpected";
		LOG(1, "[ReplayAi] unexpected database answer for %s: %.200s\n", url.c_str(), body.c_str());
		return false;
	}
	return true;
}

std::string RecordedName(const std::string& typedUtf8)
{
	const int kRecordedChars = 14;   // UTF-16 units, as the replay header stores them
	const int wlen = MultiByteToWideChar(CP_UTF8, 0, typedUtf8.c_str(), (int)typedUtf8.size(), nullptr, 0);
	if (wlen <= kRecordedChars)
		return typedUtf8;
	std::wstring w(wlen, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, typedUtf8.c_str(), (int)typedUtf8.size(), &w[0], wlen);
	int keep = kRecordedChars;
	if (IS_HIGH_SURROGATE(w[keep - 1]))
		--keep;   // never split a surrogate pair
	const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), keep, nullptr, 0, nullptr, nullptr);
	std::string out(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), keep, &out[0], n, nullptr, nullptr);
	return out;
}

bool SearchPlayers(const std::string& typedQuery, int pagesToScan, std::vector<PlayerMatch>& out, std::string& error)
{
	const std::string query = RecordedName(typedQuery);
	out.clear();
	if (HasV2())
	{
		std::string body;
		const int status = V2Get("/api/v2/players?limit=25&q=" + UrlEscape(query), body);
		Json j;
		Reader r(body);
		if (status != 200 || !ParseJson(r, j) || !j.Get("players"))
		{
			error = status == 200 ? "the replay database answered something unexpected" : AnswerError(status, body);
			return false;
		}
		for (const Json& p : j.Get("players")->items)
		{
			PlayerMatch m;
			m.steamId = _strtoui64(p.Str("steamid64").c_str(), nullptr, 10);
			m.name = p.Str("name");
			if (const Json* names = p.Get("names"))
				for (const Json& n : names->items)
					if (n.text != m.name)
						m.otherNames.push_back(n.text);
			if (const Json* chars = p.Get("characters"))
				for (const auto& f : chars->fields)
				{
					const int c = atoi(f.first.c_str());
					if (c >= 0 && c < 40)
						m.replaysPerChar[c] = atoi(f.second.text.c_str());
				}
			m.total = (int)p.Int("replays");
			if (m.steamId)
				out.push_back(m);
		}
		return true;
	}
	const std::string needle = Lower(query);
	std::map<uint64_t, PlayerMatch> found;
	int maxPage = 1;
	for (int page = 0; page < pagesToScan && page < maxPage; ++page)
	{
		std::vector<Entry> entries;
		if (!QueryPage(query, -1, page, 100, entries, maxPage, error))
		{
			if (page == 0)
				return false;
			error.clear();   // keep what the earlier pages found
			break;
		}
		for (const Entry& e : entries)
		{
			for (int side = 0; side < 2; ++side)
			{
				const std::string& name = side ? e.p2 : e.p1;
				const uint64_t id = side ? e.p2Steam : e.p1Steam;
				const int ch = side ? e.p2Char : e.p1Char;
				if (!id || Lower(name).find(needle) == std::string::npos)
					continue;
				PlayerMatch& m = found[id];
				m.steamId = id;
				if (m.name.empty())
					m.name = name;   // results are newest first
				else if (name != m.name && std::find(m.otherNames.begin(), m.otherNames.end(), name) == m.otherNames.end())
					m.otherNames.push_back(name);
				if (ch >= 0 && ch < 40)
					m.replaysPerChar[ch]++;
				m.total++;
			}
		}
	}
	const bool partial = maxPage > pagesToScan;
	for (auto& kv : found)
	{
		kv.second.partial = partial;
		out.push_back(kv.second);
	}
	std::sort(out.begin(), out.end(), [](const PlayerMatch& a, const PlayerMatch& b) { return a.total > b.total; });
	return true;
}

int DateKey(const std::string& datetime)
{
	char month[8] = {};
	int day = 0, year = 0;
	const size_t comma = datetime.find(',');
	if (comma == std::string::npos || sscanf_s(datetime.c_str() + comma + 1, "%d %3s %d", &day, month, (unsigned)sizeof(month), &year) != 3)
		return 0;
	static const char* const kMonths[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	for (int m = 0; m < 12; ++m)
		if (_stricmp(month, kMonths[m]) == 0)
			return year > 1990 && day >= 1 && day <= 31 ? year * 10000 + (m + 1) * 100 + day : 0;
	return 0;
}

bool PlayerAllowsBots(uint64_t /*steamId*/)
{
	return true;
}

std::wstring CachePath(const std::string& filename)
{
	if (!PlainFilename(filename))
		return L"";
	return GamePathW(L"BBCF_IM\\ReplayAI\\Cache\\" + utf8_to_utf16(filename));
}

namespace
{
	// A replay already on this PC as the database sent it (the one-time archive of the
	// database, BBCF_IM\ReplayAI\Archive\raw\<first two letters>\<file>): read instead of
	// downloaded. Returns its size and a new[] buffer, 0 when it is not there.
	unsigned long ReadArchived(const std::string& filename, void** out)
	{
		if (filename.size() < 2)
			return 0;
		const std::wstring path = GamePathW(L"BBCF_IM\\ReplayAI\\Archive\\raw\\" + utf8_to_utf16(filename.substr(0, 2)) + L"\\" + utf8_to_utf16(filename));
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return 0;
		char* buffer = new char[sizeof(ReplayFile)];
		const size_t got = fread(buffer, 1, sizeof(ReplayFile), f);
		fclose(f);
		if (got == 0)
		{
			delete[] buffer;
			return 0;
		}
		*out = buffer;
		return (unsigned long)got;
	}
}

// HttpFetch.cpp: WinHTTP, which unlike WinINet lets many downloads run at once.
unsigned long HttpFetch(const std::wstring& host, int port, bool tls, const std::wstring& path, void** out);

namespace
{
	// A replay as fetched (raw is new[]; taken over): checked, padded to the full size and
	// written to the cache. The checks of Download.
	bool StoreFetched(const std::string& filename, void* raw, unsigned long got, std::string& error)
	{
		const std::wstring path = CachePath(filename);
		char* full = nullptr;
		if (raw && got >= 0x8D0 && got <= sizeof(ReplayFile))
		{
			full = new char[sizeof(ReplayFile)]();
			memcpy(full, raw, got);
			const ReplayFile* rp = (const ReplayFile*)full;
			if (!(rp->valid != 0 && rp->p1_toon < 0x24 && rp->p2_toon < 0x24 && InputsFit(full, got)))
			{
				delete[] full;
				full = nullptr;
			}
		}
		delete[] (char*)raw;
		if (!full || path.empty())
		{
			delete[] full;
			error = "not a replay file";
			return false;
		}
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
		CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI\\Cache").c_str(), nullptr);
		FILE* f = nullptr;
		const std::wstring tmp = path + L".part";
		bool written = false;
		if (_wfopen_s(&f, tmp.c_str(), L"wb") == 0 && f)
		{
			written = fwrite(full, 1, sizeof(ReplayFile), f) == sizeof(ReplayFile);
			fclose(f);
		}
		delete[] full;
		if (!written || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(tmp.c_str());
			error = "cannot write the replay cache";
			return false;
		}
		return true;
	}

	// The contents of a gzip file (one member), or an empty vector.
	std::vector<unsigned char> Gunzip(const unsigned char* p, size_t n)
	{
		std::vector<unsigned char> out;
		if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8)
			return out;
		const unsigned char flags = p[3];
		size_t o = 10;
		if (flags & 4) { if (o + 2 > n) return out; o += 2 + (p[o] | (p[o + 1] << 8)); }
		if (flags & 8) { while (o < n && p[o]) ++o; ++o; }
		if (flags & 16) { while (o < n && p[o]) ++o; ++o; }
		if (flags & 2) o += 2;
		if (o >= n - 8)
			return out;
		const size_t size = p[n - 4] | (p[n - 3] << 8) | (p[n - 2] << 16) | ((size_t)p[n - 1] << 24);
		if (size == 0 || size > sizeof(ReplayFile))
			return out;
		out.resize(size);
		if (tinfl_decompress_mem_to_mem(out.data(), size, p + o, n - 8 - o, 0) != size)
			out.clear();
		return out;
	}
}

int DownloadMany(const std::vector<std::string>& filenames, std::vector<bool>& done)
{
	done.assign(filenames.size(), false);
	int stored = 0;
	std::vector<size_t> missing;
	for (size_t i = 0; i < filenames.size(); ++i)
	{
		const std::wstring path = CachePath(filenames[i]);
		WIN32_FILE_ATTRIBUTE_DATA attr = {};
		if (!path.empty() && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr) && attr.nFileSizeLow == sizeof(ReplayFile))
		{
			done[i] = true;
			++stored;
		}
		else if (!path.empty())
			missing.push_back(i);
	}
	if (missing.empty() || !HasV2())
		return stored;
	for (size_t at = 0; at < missing.size();)
	{
		// A thousand per request by POST (the server gzips the whole answer), else a hundred
		// in the URL of a GET.
		const bool post = g_bundlePost.load() != 0;
		const size_t chunk = post ? 1000 : 100;
		std::string list;
		std::map<std::string, size_t> wanted;
		for (size_t k = at; k < missing.size() && k < at + chunk; ++k)
		{
			const std::string& name = filenames[missing[k]];
			list += (list.empty() ? "" : post ? "\n" : ",") + name;
			wanted[name + ".gz"] = missing[k];
		}
		std::string body;
		const int status = post ? V2Post("/api/v2/bundle", list, body) : V2Get("/api/v2/bundle?files=" + list, body);
		if (post && status != 200 && status != 0)
		{
			LOG(1, "[ReplayAi] bundles by POST: status %d, asking 100 at a time from now\n", status);
			g_bundlePost = 0;
			continue;   // the same files again, the other way
		}
		at += wanted.size();
		if (status != 200)
		{
			LOG(1, "[ReplayAi] bundle of %zu: status %d\n", wanted.size(), status);
			continue;   // those are left to the one-at-a-time path
		}
		LOG(1, "[ReplayAi] bundle of %zu: %zu bytes\n", wanted.size(), body.size());
		// A tar: 512-byte headers (name at 0, size in octal at 124), data padded to 512.
		size_t o = 0;
		while (o + 512 <= body.size() && body[o] != 0)
		{
			const std::string name(body.c_str() + o, strnlen(body.c_str() + o, 100));
			const size_t size = (size_t)strtoull(std::string(body.c_str() + o + 124, 12).c_str(), nullptr, 8);
			o += 512;
			if (o + size > body.size())
				break;
			auto it = wanted.find(name);
			if (it != wanted.end())
			{
				std::vector<unsigned char> replay = Gunzip((const unsigned char*)body.data() + o, size);
				if (!replay.empty())
				{
					char* raw = new char[replay.size()];
					memcpy(raw, replay.data(), replay.size());
					std::string why;
					if (StoreFetched(filenames[it->second], raw, (unsigned long)replay.size(), why))
					{
						done[it->second] = true;
						++stored;
					}
				}
			}
			o += (size + 511) / 512 * 512;
		}
	}
	return stored;
}

namespace
{
	// How many file requests go to the file server at once. It answers a burst by refusing or
	// cutting some (2026-11-17: 48 of 125 failed with 32 in flight, every one of them fine when
	// asked again alone), so the number follows it: a refused request takes it down to 60%,
	// every file served lets it grow back slowly, between 4 and 32.
	std::mutex g_gateMutex;
	std::condition_variable g_gateCv;
	int g_inFlight = 0;
	double g_gateLimit = 16;
	struct Gate
	{
		Gate()
		{
			std::unique_lock<std::mutex> lock(g_gateMutex);
			g_gateCv.wait(lock, [] { return g_inFlight < (int)g_gateLimit; });
			++g_inFlight;
		}
		~Gate()
		{
			std::lock_guard<std::mutex> lock(g_gateMutex);
			--g_inFlight;
			g_gateCv.notify_all();
		}
	};
	void GateRefused(int status)
	{
		std::lock_guard<std::mutex> lock(g_gateMutex);
		const double before = g_gateLimit;
		g_gateLimit = (std::max)(4.0, g_gateLimit * 0.6);
		if ((int)before != (int)g_gateLimit)
			LOG(1, "[ReplayAi] the file server refused a download (status %d): %d at a time from now\n", status, (int)g_gateLimit);
	}
	void GateServed()
	{
		std::lock_guard<std::mutex> lock(g_gateMutex);
		g_gateLimit = (std::min)(32.0, g_gateLimit + 0.25);
		g_gateCv.notify_all();
	}
}

bool Download(const std::string& filename, std::string& error)
{
	const std::wstring path = CachePath(filename);
	if (path.empty())
	{
		error = "bad replay name";
		return false;
	}
	WIN32_FILE_ATTRIBUTE_DATA attr = {};
	if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr) && attr.nFileSizeLow == sizeof(ReplayFile))
		return true;

	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI\\Cache").c_str(), nullptr);
	// Some uploads are stored without the zero padding after the inputs (a valid replay of
	// ~8-12 KB), and the server sometimes cuts a transfer short. A short answer is accepted
	// when every round's inputs decode inside it (then padded to the full size), retried
	// otherwise.
	char* data = nullptr;
	unsigned long size = 0;
	int badFiles = 0;   // answers that came whole but are not a replay: the file itself is bad
	int refused = 0;    // "too many requests": the file is fine, the server's limit is not
	for (int attempt = 0; attempt < 7 && badFiles < 2; ++attempt)
	{
		void* raw = nullptr;
		unsigned long got = attempt == 0 ? ReadArchived(filename, &raw) : 0;
		// Asked again only after a pause: a request the server refused (it does when too many
		// are in flight) must not come straight back at it.
		if (!raw && attempt > 0)
			Sleep(2000 * attempt);
		if (!raw)
		{
			std::string body;
			int status = 0;
			{
				Gate gate;
				// The same server the bundles come from: the upload host, or in a dev build the
				// test server BBCF_IM\replaydb_v2.txt names (then nothing goes to the real one).
				const V2Target t = Target();
				status = HttpGet(t.host, t.port, t.tls, L"/download/" + utf8_to_utf16(filename), body);
			}
			if (status == 429 && refused < 12)
			{
				// The file server allows so many requests a minute from one address (its
				// limiter: 30 a minute per server process, 2026-11-17), whatever arrives
				// together; past it, it refuses until the minute is over. Not a failed file:
				// wait into the next minute and ask again, without using up a try.
				++refused;
				GateRefused(status);
				Sleep(10000 + 2000 * (refused % 5));
				--attempt;
				continue;
			}
			if (status == 404 || status == 400)
			{
				// the server has no such replay (or refuses the name): asking again cannot help, and
				// a website link to it must say so at once, not after a minute of retries
				GateServed();
				error = "the replay is not on the server";
				return false;
			}
			if (status != 200 || body.empty())
			{
				GateRefused(status);
				continue;
			}
			GateServed();
			raw = new char[body.size()];
			memcpy(raw, body.data(), body.size());
			got = (unsigned long)body.size();
		}
		if (raw && got >= 0x8D0 && got <= sizeof(ReplayFile))
		{
			char* full = new char[sizeof(ReplayFile)]();
			memcpy(full, raw, got);
			delete[] (char*)raw;
			const ReplayFile* rp = (const ReplayFile*)full;
			if (rp->valid != 0 && rp->p1_toon < 0x24 && rp->p2_toon < 0x24 && InputsFit(full, got))
			{
				data = full;
				size = sizeof(ReplayFile);
				if (got != sizeof(ReplayFile))
					LOG(1, "[ReplayAi] %s: compact file (%lu bytes), padded\n", filename.c_str(), got);
				break;
			}
			delete[] full;
			if (got == sizeof(ReplayFile))
				++badFiles;   // whole, and still not a replay
			LOG(1, "[ReplayAi] %s: incomplete download (%lu bytes), try %d\n", filename.c_str(), got, attempt + 1);
		}
		else
		{
			delete[] (char*)raw;
			if (raw)
				++badFiles;
		}
	}
	if (!data)
	{
		error = "not a replay file (or the download kept breaking off)";
		return false;
	}
	FILE* f = nullptr;
	const std::wstring tmp = path + L".part";
	if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f)
	{
		error = "cannot write the replay cache";
		delete[] (char*)data;
		return false;
	}
	const bool written = fwrite(data, 1, size, f) == size;
	fclose(f);
	delete[] (char*)data;
	if (!written || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(tmp.c_str());
		error = "cannot write the replay cache";
		return false;
	}
	return true;
}
}
