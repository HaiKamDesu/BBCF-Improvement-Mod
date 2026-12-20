#include "HatModel.h"

#include "Overlay/Seasonal.h"

// Which head piece is drawn: every build (the in-game hats use it).
namespace Hat
{
int& StyleChoice()
{
	// 0 (Auto) unless the editor's style box or hat.style (developer builds) changes it.
	static int choice = 0;
	return choice;
}

Style ActiveStyle() { return ActiveStyleFor(StyleChoice()); }

Style ActiveStyleFor(int choice)
{
	if (choice >= 1 && choice <= (int)Style_Count)
		return (Style)(choice - 1);
	// Seasonal's DrawHeadPiece: what the mod's windows and sprites wear in each look. No look
	// (the seasonal look setting off, or no holiday today) draws no hat in game; the editor shows Santa.
	switch (Seasonal::Current())
	{
	case Seasonal::Theme_Easter: return Style_Bunny;
	case Seasonal::Theme_Anniversary: return Style_Party;
	case Seasonal::Theme_Halloween: return Style_Witch;
	default: return Style_Santa;
	}
}
}

#ifdef BBCF_DEV_TOOLS
#include "Core/BackgroundIo.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/HatPlacements.h"

#include <imgui.h>
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <atomic>
#include <cstring>
#include <memory>

namespace Hat
{
namespace
{
	struct AnchorRow { const char* sprite; float faceX, faceY, topY; };
	// tools/hat/make_hat_anchors.py, per character.
	const AnchorRow kAnchorsKk[] = {
#include "HatAnchors_kk.inc"
	};
	struct AnchorTable { const char* tag; const AnchorRow* rows; size_t count; };
	const AnchorTable kAnchorTables[] = {
		{ "kk", kAnchorsKk, sizeof(kAnchorsKk) / sizeof(kAnchorsKk[0]) },
	};

	std::string Narrow(const std::wstring& w)
	{
		const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		std::string out((size_t)(n > 0 ? n : 0), '\0');
		if (n > 0)
			WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
		return out;
	}
}

bool Anchor(const std::string& tag, const std::string& sprite, float* faceX, float* faceY, float* topY)
{
	for (const AnchorTable& t : kAnchorTables)
	{
		if (tag != t.tag)
			continue;
		const AnchorRow* end = t.rows + t.count;
		const AnchorRow* it = std::lower_bound(t.rows, end, sprite, [](const AnchorRow& r, const std::string& n) { return strcmp(r.sprite, n.c_str()) < 0; });
		if (it == end || sprite != it->sprite)
			return false;
		*faceX = it->faceX; *faceY = it->faceY; *topY = it->topY;
		return true;
	}
	return false;
}

bool HasAnchors(const std::string& tag)
{
	for (const AnchorTable& t : kAnchorTables)
		if (tag == t.tag)
			return true;
	return false;
}

const Entry* CharacterData::Find(const std::string& sprite) const
{
	auto it = entries.find(sprite);
	return it == entries.end() ? nullptr : &it->second;
}

const char* StatusWord(Status s)
{
	switch (s)
	{
	case Status_Done: return "done";
	case Status_Hidden: return "hidden";
	case Status_Suggested: return "suggested";
	case Status_Auto: return "auto";
	default: return "untouched";
	}
}

namespace
{
	std::map<std::string, std::unique_ptr<CharacterData>> g_data;

	void Load(CharacterData& d)
	{
		// Every sprite the anchors cover starts as a suggestion; the file says what was done.
		for (const AnchorTable& t : kAnchorTables)
			if (d.tag == t.tag)
				for (size_t i = 0; i < t.count; ++i)
				{
					Entry e;
					e.status = Status_Suggested;
					e.hasPoints = true;
					e.ai = true;
					e.p = OnHead(t.rows[i].faceX, t.rows[i].faceY, t.rows[i].topY);
					d.entries[t.rows[i].sprite] = e;
				}
		FILE* f = nullptr;
		if (_wfopen_s(&f, d.path.c_str(), L"rb") != 0 || !f)
		{
			// No local file: the placements the mod ships for this character (Kokonoe's), so the
			// editor starts from what players see. The first save writes them out as the local file.
			const int shipped = HatPlacements::ForEachShipped(d.tag, [&](const char* sprite, const Placement& p) {
				Entry e;
				e.status = Status_Done;
				e.hasPoints = true;
				e.p = p;
				d.entries[sprite] = e;
			});
			if (shipped > 0)
				LOG(1, "[HatEditor] %s: no %s yet, starting from the %d placements the mod ships\n", d.tag.c_str(), Narrow(d.path).c_str(), shipped);
			return;
		}
		char line[512];
		int read = 0;
		while (fgets(line, sizeof(line), f))
		{
			if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
				continue;
			double seconds = 0.0;
			if (sscanf_s(line, "active_seconds %lf", &seconds) == 1)
			{
				d.activeSeconds = seconds;
				continue;
			}
			char name[64] = {}, status[16] = {};
			Entry e;
			Placement& p = e.p;
			const int n = sscanf_s(line, "%63s %15s %f %f %f %f %f %f %f %f %f", name, (unsigned)sizeof(name), status, (unsigned)sizeof(status),
				&p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y, &p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y, &e.confidence);
			if (n < 2)
				continue;
			if (n == 2 && !strcmp(status, "body")) { d.body.insert(name); continue; }
			if (n == 2 && !strcmp(status, "nolearn")) { d.noLearn.insert(name); continue; }
			// The last word: "ai" on a done line (an automatic hat accepted as it was).
			const char* last = line + strlen(line);
			while (last > line && (last[-1] == '\n' || last[-1] == '\r' || last[-1] == ' ')) --last;
			const bool aiWord = last - line >= 3 && !strncmp(last - 3, " ai", 3);
			const bool adjWord = last - line >= 4 && !strncmp(last - 4, " adj", 4);
			if (!strcmp(status, "wrong") && n >= 10)
			{
				(adjWord ? d.adjusted : d.rejected)[name].push_back(p);
				continue;
			}
			if (!strcmp(status, "done")) e.status = Status_Done;
			else if (!strcmp(status, "hidden")) e.status = Status_Hidden;
			else if (!strcmp(status, "auto") && n >= 10) e.status = Status_Auto;
			else continue;
			if (e.status != Status_Auto)
				e.confidence = 0.0f;
			e.hasPoints = n >= 10;
			if (!e.hasPoints)
				e.p = Placement();
			e.ai = e.status == Status_Auto || (e.status == Status_Done && aiWord);
			d.entries[name] = e;
			++read;
		}
		fclose(f);
		// A hat marked wrong and not fixed yet: still to fix (with the hat that was wrong showing).
		for (const auto& kv : d.rejected)
		{
			Entry& e = d.entries[kv.first];
			if (e.status == Status_Done || e.status == Status_Hidden || e.status == Status_Auto || kv.second.empty())
				continue;
			e.status = Status_Suggested;
			e.hasPoints = true;
			e.ai = true;
			e.p = kv.second.back();
		}
		LOG(1, "[HatEditor] %s: %d placements read from %s, %.0f s of editing so far\n", d.tag.c_str(), read, Narrow(d.path).c_str(), d.activeSeconds);
	}
}

CharacterData& Data(const std::string& tag)
{
	std::unique_ptr<CharacterData>& d = g_data[tag];
	if (!d)
	{
		d.reset(new CharacterData());
		d->tag = tag;
		d->path = GamePathW(L"BBCF_IM\\HatPlacements\\" + std::wstring(tag.begin(), tag.end()) + L".txt");
		Load(*d);
	}
	return *d;
}

void Changed(CharacterData& d)
{
	++d.version;
	d.changedAt = GetTickCount64();
	if (!d.changedAt)
		d.changedAt = 1;
}

bool SavePending(const CharacterData& d)
{
	return d.changedAt != 0;
}

void SaveNow(CharacterData& d)
{
	d.changedAt = 0;
	std::string text = "# Santa hat placements (BBCF-IM developer hat editor). Sprite space: pixels, y down, origin the\n"
		"# character's position, sprite facing left. sprite status brimL.x brimL.y brimR.x brimR.y curve.x curve.y tip.x tip.y\n"
		"# Sprites not listed use the suggestion from the head anchors. \"auto\" lines come from Propagate (not\n"
		"# reviewed yet) and end with its confidence, 0..1. A done line ending in \"ai\" is an automatic hat accepted as\n"
		"# it was; \"wrong\" lines are hats the review marked wrong (Learn & re-place never offers them again), and\n"
		"# the ones ending in \"adj\" automatic hats moved into place by hand (the done line is the hat as moved).\n"
		"# \"<sprite> body\": a different body (its head another size: learned only among those marked so);\n"
		"# \"<sprite> nolearn\": its hat teaches Learn & re-place nothing.\n";
	char buf[256];
	sprintf_s(buf, "active_seconds %.1f\n", d.activeSeconds);
	text += buf;
	for (const auto& kv : d.entries)
	{
		const Entry& e = kv.second;
		if (e.status != Status_Done && e.status != Status_Hidden && e.status != Status_Auto)
			continue;
		if (e.status == Status_Auto && e.hasPoints)
			sprintf_s(buf, "%s auto %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.3f\n", kv.first.c_str(),
				e.p.brimL.x, e.p.brimL.y, e.p.brimR.x, e.p.brimR.y, e.p.curve.x, e.p.curve.y, e.p.tip.x, e.p.tip.y, e.confidence);
		else if (e.status == Status_Auto)
			continue;
		else if (e.hasPoints)
			sprintf_s(buf, "%s %s %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f%s\n", kv.first.c_str(), StatusWord(e.status),
				e.p.brimL.x, e.p.brimL.y, e.p.brimR.x, e.p.brimR.y, e.p.curve.x, e.p.curve.y, e.p.tip.x, e.p.tip.y,
				e.status == Status_Done && e.ai ? " ai" : "");
		else
			sprintf_s(buf, "%s %s\n", kv.first.c_str(), StatusWord(e.status));
		text += buf;
	}
	for (const auto& kv : d.rejected)
		for (const Placement& p : kv.second)
		{
			sprintf_s(buf, "%s wrong %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f\n", kv.first.c_str(),
				p.brimL.x, p.brimL.y, p.brimR.x, p.brimR.y, p.curve.x, p.curve.y, p.tip.x, p.tip.y);
			text += buf;
		}
	for (const auto& kv : d.adjusted)
		for (const Placement& p : kv.second)
		{
			sprintf_s(buf, "%s wrong %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f adj\n", kv.first.c_str(),
				p.brimL.x, p.brimL.y, p.brimR.x, p.brimR.y, p.curve.x, p.curve.y, p.tip.x, p.tip.y);
			text += buf;
		}
	for (const std::string& s : d.body)
		text += s + " body\n";
	for (const std::string& s : d.noLearn)
		text += s + " nolearn\n";
	const std::wstring path = d.path;
	BackgroundIo::Post([path, text]() {
		const size_t slash = path.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
			CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
		const std::wstring tmp = path + L".tmp";
		FILE* f = nullptr;
		if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f)
		{
			LOG(1, "[HatEditor] could not write %s\n", Narrow(tmp).c_str());
			return;
		}
		const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
		fclose(f);
		if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			LOG(1, "[HatEditor] could not save %s (%lu)\n", Narrow(path).c_str(), GetLastError());
	});
}

// ---- history ------------------------------------------------------------------------------------
//
// <tag>.history, one line per event, tab-separated: Unix ms, sprite, what, the entry before, the entry
// after. An entry is "<status> <a|h> <confidence>" (a: placed by the computer, h: by hand) and, when it
// has a hat, its eight points. Only ever appended to; past kHistoryCompactBytes it is cut down to each
// sprite's last kHistoryKeep events when it is next read.

struct HistoryLoad
{
	std::atomic<bool> done{ false };
	std::map<std::string, std::vector<HistoryEvent>> events;
};

namespace
{
	const long kHistoryCompactBytes = 4L << 20;
	const size_t kHistoryKeep = 64;
	std::vector<std::shared_ptr<HistoryLoad>> g_loads;   // the reads in flight (the job and the render thread share each)

	std::wstring HistoryPath(const CharacterData& d)
	{
		std::wstring p = d.path;
		const size_t dot = p.rfind(L".txt");
		if (dot != std::wstring::npos)
			p.erase(dot);
		return p + L".history";
	}

	void PutEntry(std::string& out, const Entry& e)
	{
		char buf[160];
		sprintf_s(buf, "%s %c %.3f", StatusWord(e.status), e.ai ? 'a' : 'h', e.confidence);
		out += buf;
		if (e.hasPoints)
		{
			sprintf_s(buf, " %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f", e.p.brimL.x, e.p.brimL.y, e.p.brimR.x, e.p.brimR.y, e.p.curve.x, e.p.curve.y,
				e.p.tip.x, e.p.tip.y);
			out += buf;
		}
	}

	bool ParseEntry(const char* s, Entry& e)
	{
		char status[16] = {}, who[4] = {};
		Placement& p = e.p;
		const int n = sscanf_s(s, "%15s %3s %f %f %f %f %f %f %f %f %f", status, (unsigned)sizeof(status), who, (unsigned)sizeof(who), &e.confidence,
			&p.brimL.x, &p.brimL.y, &p.brimR.x, &p.brimR.y, &p.curve.x, &p.curve.y, &p.tip.x, &p.tip.y);
		if (n < 3)
			return false;
		const Status all[] = { Status_Untouched, Status_Suggested, Status_Done, Status_Hidden, Status_Auto };
		e.status = Status_Untouched;
		for (Status st : all)
			if (!strcmp(status, StatusWord(st)))
				e.status = st;
		e.ai = who[0] == 'a';
		e.hasPoints = n >= 11;
		if (!e.hasPoints)
			e.p = Placement();
		return true;
	}

	// Appends to the history file on BackgroundIo (its jobs run in order, so the lines stay in order).
	void PostAppend(const std::wstring& path, const std::string& text)
	{
		BackgroundIo::Post([path, text]() {
			const size_t slash = path.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
				CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
			FILE* f = nullptr;
			if (_wfopen_s(&f, path.c_str(), L"ab") == 0 && f)
			{
				fwrite(text.data(), 1, text.size(), f);
				fclose(f);
			}
			else
				LOG(1, "[HatEditor] could not append to %s\n", Narrow(path).c_str());
		});
	}

	std::string HistoryLine(const std::string& sprite, const HistoryEvent& ev)
	{
		std::string line = std::to_string(ev.ms) + "\t" + sprite + "\t" + ev.what + "\t";
		PutEntry(line, ev.before);
		line += "\t";
		PutEntry(line, ev.after);
		line += "\n";
		return line;
	}
}

long long NowMs()
{
	FILETIME ft;
	GetSystemTimeAsFileTime(&ft);
	const unsigned long long t = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
	return (long long)(t / 10000ULL) - 11644473600000LL;
}

void Record(CharacterData& d, const std::string& sprite, const std::string& what, const Entry& before, const Entry& after)
{
	HistoryEvent ev;
	ev.ms = NowMs();
	ev.what = what;
	for (char& ch : ev.what)
		if (ch == '\t' || ch == '\n' || ch == '\r' || ch == ' ')
			ch = '_';
	ev.before = before;
	ev.after = after;
	d.historyPending += HistoryLine(sprite, ev);
	d.history[sprite].push_back(ev);
}

void RequestHistory(CharacterData& d)
{
	if (d.historyState != 0)
		return;
	d.historyState = 1;
	// This session's events so far go to the file first (the jobs run in order), then come back from
	// it with the rest: d.history keeps only what happens while it is read.
	if (!d.historyPending.empty())
	{
		std::string text;
		text.swap(d.historyPending);
		PostAppend(HistoryPath(d), text);
	}
	d.history.clear();
	std::shared_ptr<HistoryLoad> load(new HistoryLoad());
	d.historyLoad = load.get();
	g_loads.push_back(load);
	const std::wstring path = HistoryPath(d);
	BackgroundIo::Post([load, path]() {
		FILE* f = nullptr;
		long size = 0;
		if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f)
		{
			fseek(f, 0, SEEK_END);
			size = ftell(f);
			fseek(f, 0, SEEK_SET);
			char buf[1024];
			while (fgets(buf, sizeof(buf), f))
			{
				// ms \t sprite \t what \t before \t after
				const std::string line = buf;
				size_t t[4], at = 0;
				bool ok = true;
				for (int k = 0; k < 4 && ok; ++k)
				{
					t[k] = line.find('\t', at);
					ok = t[k] != std::string::npos;
					at = ok ? t[k] + 1 : at;
				}
				if (!ok)
					continue;
				HistoryEvent ev;
				ev.ms = _atoi64(line.c_str());
				const std::string sprite = line.substr(t[0] + 1, t[1] - t[0] - 1);
				ev.what = line.substr(t[1] + 1, t[2] - t[1] - 1);
				const std::string before = line.substr(t[2] + 1, t[3] - t[2] - 1);
				if (!ParseEntry(before.c_str(), ev.before) || !ParseEntry(line.c_str() + t[3] + 1, ev.after))
					continue;
				load->events[sprite].push_back(ev);
			}
			fclose(f);
		}
		if (size > kHistoryCompactBytes)
		{
			// Each sprite's last events only (written whole, then swapped in).
			std::string text;
			for (auto& kv : load->events)
			{
				if (kv.second.size() > kHistoryKeep)
					kv.second.erase(kv.second.begin(), kv.second.end() - kHistoryKeep);
				for (const HistoryEvent& ev : kv.second)
					text += HistoryLine(kv.first, ev);
			}
			const std::wstring tmp = path + L".tmp";
			FILE* o = nullptr;
			if (_wfopen_s(&o, tmp.c_str(), L"wb") == 0 && o)
			{
				const bool ok = fwrite(text.data(), 1, text.size(), o) == text.size();
				fclose(o);
				if (ok)
					MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
			}
			LOG(1, "[HatEditor] history %s compacted: %ld bytes -> %d\n", Narrow(path).c_str(), size, (int)text.size());
		}
		load->done = true;
	});
}

void TickAutosave()
{
	const unsigned long long now = GetTickCount64();
	for (auto& kv : g_data)
	{
		CharacterData& d = *kv.second;
		if (d.changedAt && now - d.changedAt > 1500)
			SaveNow(d);
		if (d.historyState == 1 && d.historyLoad && d.historyLoad->done)
		{
			// The file's events first, this session's (already in d.history) after them.
			std::map<std::string, std::vector<HistoryEvent>> merged = std::move(d.historyLoad->events);
			for (auto& s : d.history)
				merged[s.first].insert(merged[s.first].end(), s.second.begin(), s.second.end());
			d.history = std::move(merged);
			HistoryLoad* done = d.historyLoad;
			g_loads.erase(std::remove_if(g_loads.begin(), g_loads.end(), [done](const std::shared_ptr<HistoryLoad>& p) { return p.get() == done; }), g_loads.end());
			d.historyLoad = nullptr;
			d.historyState = 2;
		}
		if (!d.historyPending.empty() && d.historyState != 1)
		{
			// Appended (BackgroundIo runs its jobs in order, so the lines stay in order; not while the
			// file is being read: a compaction could drop lines appended under it).
			std::string text;
			text.swap(d.historyPending);
			PostAppend(HistoryPath(d), text);
		}
	}
}
}
#endif
