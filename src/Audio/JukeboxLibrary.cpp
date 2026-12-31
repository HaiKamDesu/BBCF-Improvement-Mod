#include "JukeboxLibrary.h"
#include "Overlay/OverlayProfile.h"

#include "Audio/AudioDecode.h"
#include "Audio/CdArt.h"
#include "Audio/CustomMusicConverter.h"
#include "Audio/BgmReplacementManager.h"
#include "Audio/JukeboxPlayer.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicManager.h"
#include "Audio/MusicPackage.h"
#include "Audio/MusicShare.h"
#include "Audio/RebellionIII.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/StageCatalog.h"
#include "Network/TestLink.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <chrono>
#include <cmath>
#include <future>
#include <memory>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <unordered_map>

namespace JukeboxLibrary
{
const char* const kRandomKey = "sys:random";
const char* const kAutoKey = "sys:auto";

namespace
{
	const char* const kCustomDirRel = "data/Sound/BGM/custom";
	const char* const kRebellionIIIKey = "ost:RebellionIII";
	// "All Astral Themes" (Kam 2026-12-15): not a song, a slot for one. What replaces it plays for
	// every astral theme that has no replacement of its own.
	const char* const kAllAstralKey = "ost:AllAstral";
	const int kIniVersion = 2;

	bool g_initialized = false;
	bool g_migrationWaiting = false;   // no (current) jukebox.ini: made once the custom songs have ids
	bool g_hadV1 = false;              // the file was version 1 (playlists of one became replacements)
	std::vector<Cd> g_cds;
	// g_cds by key, and the game's CDs by table entry (FindCd, TableIndexOf, KeyOfIndex): positions
	// in g_cds, the first CD of each, made again at the end of RebuildCds, the only place the list
	// changes. While it is rebuilt the searches go through the list (2026-12-29: a scan pass's
	// CurrentReplacements made ~144 searches through ~350 CDs, ~3 ms in a Debug build).
	std::unordered_map<std::string, size_t> g_cdByKey;
	std::unordered_map<int, size_t> g_cdByTable;
	bool g_cdIndexValid = false;
	void IndexCds()
	{
		g_cdByKey.clear();
		g_cdByTable.clear();
		g_cdByKey.reserve(g_cds.size());
		for (size_t i = 0; i < g_cds.size(); ++i)
		{
			g_cdByKey.emplace(g_cds[i].key, i);
			if (!g_cds[i].mine) g_cdByTable.emplace(g_cds[i].tableIndex, i);
		}
		g_cdIndexValid = true;
	}
	std::vector<Replacement> g_replacements;
	std::vector<Playlist> g_playlists;
	// The playlist that plays every match (the rotation), -1 none (2026-12-18; before, it was
	// always playlist 0, "Every match").
	int g_everyMatch = -1;
	std::vector<Folder> g_folders;
	// Shared CDs moved out of "Shared with you" into the user's songs with no folder (2026-12-15).
	std::set<std::string> g_sharedLoose;
	std::vector<std::string> g_files;  // the user's songs kept elsewhere (full paths)
	// A CD's own picture (Audio/CdArt): the design as saved (its images relative to the game's
	// folder), the same with full paths (what is drawn), and that one's text (the cache key).
	struct Art { CdArt::Design design, resolved; std::string key; };
	std::map<std::string, Art> g_arts;   // cd key -> picture
	Art MakeArt(const CdArt::Design& design);
	std::map<std::string, std::string> g_titles;  // cd key -> the name the user gave it
	// What the library itself put in each table entry's place (table index -> cd key), so it
	// only touches the replacements it made and never redoes one that is already right.
	std::map<int, std::string> g_applied;
	// Random replacements: the game song each one has in its place now (`file`, built), the
	// one being built (`pending`), and the one the game loaded the last time it played the
	// song (`loaded`, what "now playing" names).
	// A roll is a table entry whose song changes each time the game plays it: a Random
	// replacement (`source` kRandomKey: one of the music menu's songs) or a shuffled playlist
	// that plays for it (`source` "shuffle:<playlist>": its CDs in a shuffled order, none twice
	// until all have played).
	// `fresh`: just set by the user, so the screen takes its first pick at once; the picks
	// built after each use wait for the next time the game loads the song.
	struct Roll { std::string source, file, pending; std::vector<std::string> bag; bool fresh = true; };
	std::map<int, Roll> g_rolls;   // table index -> its roll
	// What each table entry had in the song's place when the game last loaded it (its own key =
	// the game's own song): what "now playing" names, whatever has been asked for since.
	std::map<int, std::string> g_loaded;
	UiState g_ui;
	int g_playingPlaylist = -1;   // the playlist a play button started (-1: one CD)
	bool g_dirty = true;
	bool g_saveDue = false;
	int g_lastCustomCount = -1;
	unsigned int g_lastReplacementSignature = 0;

	std::wstring W(const std::string& s) { return utf8_to_utf16(s); }
	std::string IniPath() { return GamePath("BBCF_IM/jukebox.ini"); }
	std::string CustomDir() { return GamePath(kCustomDirRel); }

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		return s;
	}

	std::string FileNameOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("/\\");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	std::string StemOf(const std::string& name)
	{
		const size_t dot = name.find_last_of('.');
		return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
	}

	bool FileExists(const std::string& path)
	{
		const DWORD a = GetFileAttributesW(W(path).c_str());
		return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
	}

	bool SamePath(const std::string& a, const std::string& b)
	{
		std::string x = Lower(a), y = Lower(b);
		std::replace(x.begin(), x.end(), '/', '\\');
		std::replace(y.begin(), y.end(), '/', '\\');
		return x == y;
	}

	// The key a user file goes by: "song:" inside the custom folder, "file:" anywhere else.
	// The mod's own Rebellion III file (built by every 9.0 from the game's): the CD
	// "ost:RebellionIII", never a song of the user's (it would be shared as a file, and an import
	// takes only audio files).
	bool IsRebellionIIIFile(const std::string& path)
	{
		std::string p = Lower(path), want = Lower(std::string(RebellionIII::kRelPathNoExt) + ".pac");
		std::replace(p.begin(), p.end(), '\\', '/');
		if (p.size() >= want.size() && p.compare(p.size() - want.size(), want.size(), want) == 0)
			return true;
		// Its copy at its own volume (and the user's replacement of it) live in its folder too.
		const std::string folder = "bbcfim_music/rebellioniii/", file = Lower(RebellionIII::kBaseFile);
		return p.find(folder) != std::string::npos && p.size() >= file.size() && p.compare(p.size() - file.size(), file.size(), file) == 0;
	}

	std::string KeyForPath(const std::string& path)
	{
		if (IsRebellionIIIFile(path)) return "ost:RebellionIII";
		const std::string dir = CustomDir();
		if (path.size() > dir.size() + 1 && SamePath(path.substr(0, dir.size()), dir) &&
			path.find_first_of("/\\", dir.size() + 1) == std::string::npos)
			return "song:" + path.substr(dir.size() + 1);
		return "file:" + path;
	}

	std::string PathOfKey(const std::string& key)
	{
		if (key.rfind("song:", 0) == 0) return CustomDir() + "\\" + key.substr(5);
		if (key.rfind("file:", 0) == 0) return key.substr(5);
		return "";
	}

	bool IsMine(const std::string& key) { return key.rfind("song:", 0) == 0 || key.rfind("file:", 0) == 0; }
	bool IsSharedKey(const std::string& key) { return key.rfind("shared:", 0) == 0; }

	// The game's sections, in the order the shelf shows them.
	int SectionRank(const std::string& c)
	{
		static const char* const kOrder[] = { "Battle", "Versus", "Boss", "Astral", "Story", "Menus", "Other" };
		for (int i = 0; i < 7; ++i)
			if (c == kOrder[i]) return i;
		return 7;
	}

	std::string CategoryName(const std::string& c)
	{
		const std::string l = Lower(c);
		if (l == "btl" || l == "old") return "Battle";   // each song's versions together, like the game
		if (l == "boss") return "Boss";
		if (l == "astral") return "Astral";
		if (l == "vs") return "Versus";
		if (l == "sys") return "Menus";
		if (l == "story") return "Story";
		return "Other";
	}

	int CatalogIndexForFile(const std::string& fileName, bool rebellionIII)
	{
		for (int i = 0; i < MusicCatalog::Count(); ++i)
		{
			const MusicCatalog::Track& t = MusicCatalog::Get(i);
			if (rebellionIII ? t.id == RebellionIII::kTrackId
				: (t.id != RebellionIII::kTrackId && _stricmp(t.file, fileName.c_str()) == 0))
				return i;
		}
		return -1;
	}

	std::vector<std::string> CustomFiles()
	{
		std::vector<std::string> out;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(W(CustomDir() + "\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return out;
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			const std::string name = utf16_to_utf8(fd.cFileName);
			const size_t dot = name.find_last_of('.');
			if (dot == std::string::npos || !AudioDecode::IsSupportedExtension(Lower(name.substr(dot + 1))))
				continue;
			out.push_back(name);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		return out;
	}

	bool IsSystem(const std::string& key) { return key.rfind("sys:", 0) == 0; }

	int g_cdsRevision = 0;   // RebuildCds calls

	void RebuildCds()
	{
		++g_cdsRevision;
		g_cdIndexValid = false;
		g_cds.clear();
		// The music menu's two choices that are not songs, first of the Vanilla OST.
		{
			Cd random;
			random.key = kRandomKey;
			random.title = "Random";
			random.category = "System";
			random.catalogIndex = MusicCatalog::FindById(0x100);
			g_cds.push_back(random);
			Cd autoCd;
			autoCd.key = kAutoKey;
			autoCd.title = "Auto";
			autoCd.category = "System";
			autoCd.catalogIndex = MusicCatalog::FindById(0x200);
			g_cds.push_back(autoCd);
		}
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		if (brm.IsInitialized())
		{
			struct Row { Cd cd; int rank; int order; };
			std::vector<Row> rows;
			for (const BgmReplaceableTrack& t : brm.GetTracks())
			{
				if (!t.everUsed)
					continue;
				const bool r3 = t.baseName == "RebellionIII";
				Row row;
				row.cd.key = "ost:" + t.baseName;
				row.cd.catalogIndex = CatalogIndexForFile(t.fileName, r3);
				row.cd.title = row.cd.catalogIndex >= 0 ? MusicCatalog::Get(row.cd.catalogIndex).title : t.displayName;
				row.cd.category = row.cd.catalogIndex >= 0 ? "Battle" : CategoryName(t.category);
				row.cd.exists = !t.originalDir.empty();
				row.cd.tableIndex = t.tableIndex;
				row.cd.path = t.originalDir.empty() ? std::string() : GamePath(t.originalDir + "/" + t.fileName);
				// The music menu's order puts each song's versions side by side (Rebellion,
				// Rebellion II, Rebellion III); everything else keeps the game's table order.
				row.rank = SectionRank(row.cd.category);
				row.order = row.cd.catalogIndex >= 0 ? row.cd.catalogIndex : 1000 + t.tableIndex;
				rows.push_back(row);
			}
			std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
				return a.rank != b.rank ? a.rank < b.rank : a.order < b.order;
			});
			// "All Astral Themes" leads the Astral section.
			{
				Row all;
				all.cd.key = kAllAstralKey;
				all.cd.title = "All Astral Themes";
				all.cd.category = "Astral";
				all.cd.exists = true;
				all.rank = SectionRank("Astral");
				all.order = -1;
				rows.push_back(all);
				std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
					return a.rank != b.rank ? a.rank < b.rank : a.order < b.order;
				});
			}
			for (Row& r : rows)
				g_cds.push_back(std::move(r.cd));
		}
		std::set<std::string> have;
		auto addMine = [&](const std::string& key) {
			if (have.count(key)) return;
			have.insert(key);
			Cd cd;
			cd.key = key;
			cd.path = PathOfKey(key);
			cd.title = StemOf(FileNameOf(cd.path));
			cd.mine = true;
			cd.exists = FileExists(cd.path);
			g_cds.push_back(cd);
		};
		std::vector<std::string> mine;
		for (const std::string& name : CustomFiles()) mine.push_back("song:" + name);
		for (const std::string& path : g_files) mine.push_back("file:" + path);
		std::sort(mine.begin(), mine.end(), [](const std::string& a, const std::string& b) {
			return Lower(StemOf(FileNameOf(PathOfKey(a)))) < Lower(StemOf(FileNameOf(PathOfKey(b))));
		});
		for (const std::string& k : mine) addMine(k);
		// Songs something still names but that are gone show too, so they can be removed.
		for (const Replacement& r : g_replacements) if (IsMine(r.cd)) addMine(r.cd);
		for (const Playlist& p : g_playlists) for (const std::string& k : p.items) if (IsMine(k)) addMine(k);
		// Songs other players shared (MusicShare), on the "Shared with you" shelf.
		for (const MusicShare::Song& s : MusicShare::Songs())
		{
			Cd cd;
			cd.key = "shared:" + s.hash;
			cd.title = s.title;
			cd.category = "Shared";
			cd.shared = true;
			cd.path = MusicShare::PacPath(s.hash);
			cd.exists = FileExists(cd.path);
			g_cds.push_back(cd);
		}
		// Names the user gave.
		for (Cd& c : g_cds)
		{
			auto it = g_titles.find(c.key);
			if (it != g_titles.end()) c.title = it->second;
		}
		// The ready-made playlists follow the shelf: every CD, the game's, the user's. Their
		// order is the user's (dragged): CDs gone from the shelf leave, new ones go at the end.
		for (Playlist& p : g_playlists)
		{
			if (!p.autoKind) continue;
			std::set<std::string> eligible;
			for (const Cd& c : g_cds)
				if (c.exists && !IsSystem(c.key) && !c.shared && c.key != kAllAstralKey && (p.autoKind == 1 || (p.autoKind == 2) == !c.mine))
					eligible.insert(c.key);
			std::vector<std::string> items;
			std::set<std::string> seen;
			for (const std::string& k : p.items)
				if (eligible.count(k) && seen.insert(k).second)
					items.push_back(k);
			for (const Cd& c : g_cds)
				if (eligible.count(c.key) && seen.insert(c.key).second)
					items.push_back(c.key);
			p.items = items;
		}
		IndexCds();
	}

	// A playlist put in at `at`, the every-match mark staying on its playlist.
	void InsertPlaylistAt(int at, const Playlist& p)
	{
		at = (std::max)(0, (std::min)(at, (int)g_playlists.size()));
		g_playlists.insert(g_playlists.begin() + at, p);
		if (g_everyMatch >= at) ++g_everyMatch;
	}

	// The ready-made playlists (All tracks, Vanilla OST, Custom OST), added when missing (at the
	// top, in that order). Their CDs come from the shelf (RebuildCds); what they play for, their
	// order and their end are the user's.
	void EnsureAutoPlaylists()
	{
		static const char* const kNames[] = { "", "All tracks", "Vanilla OST", "Custom OST" };
		int at = 0;
		for (int kind = 1; kind <= 3; ++kind)
		{
			auto it = std::find_if(g_playlists.begin(), g_playlists.end(), [&](const Playlist& p) { return p.autoKind == kind; });
			if (it == g_playlists.end())
			{
				Playlist p;
				p.name = kNames[kind];
				p.autoKind = kind;
				p.order = Order::Shuffle;
				InsertPlaylistAt(at, p);
				++at;
			}
			else
				at = (int)(it - g_playlists.begin()) + 1;
		}
		if (g_everyMatch >= (int)g_playlists.size()) g_everyMatch = -1;
	}

	// ---- jukebox.ini ----------------------------------------------------------------------

	std::vector<std::string> Split(const std::string& s, char sep)
	{
		std::vector<std::string> out;
		std::string cur;
		for (char c : s)
		{
			if (c == sep) { if (!cur.empty()) out.push_back(cur); cur.clear(); }
			else cur += c;
		}
		if (!cur.empty()) out.push_back(cur);
		return out;
	}

	std::string Join(const std::vector<std::string>& v, char sep)
	{
		std::string out;
		for (size_t i = 0; i < v.size(); ++i) { if (i) out += sep; out += v[i]; }
		return out;
	}

	void Save()
	{
		const std::string path = IniPath(), temp = path + ".tmp";
		{
			std::ofstream f(W(temp), std::ios::binary | std::ios::trunc);
			if (!f)
				return;
			f << "; Jukebox (Improvement Mod). CDs: ost:<game file>, song:<file in data/Sound/BGM/custom>, file:<full path>.\n";
			// Layout 2: any playlist can be the every-match one (EveryMatch=1); before, playlist 0
			// always was.
			f << "[Jukebox]\nVersion=" << kIniVersion << "\nLayout=2\n\n";
			f << "[Songs]\n";
			for (const std::string& p : g_files) f << "File=" << p << "\n";
			f << "\n[Replacements]\n";
			for (const Replacement& r : g_replacements) f << "Replace=" << r.target << "|" << r.cd << "\n";
			f << "\n";
			for (size_t i = 0; i < g_playlists.size(); ++i)
			{
				const Playlist& p = g_playlists[i];
				f << "[Playlist" << i << "]\n";
				f << "Name=" << p.name << "\n";
				f << "Items=" << Join(p.items, '|') << "\n";
				f << "PlaysFor=" << Join(p.playsFor, '|') << "\n";
				f << "Order=" << (p.order == Order::Shuffle ? "shuffle" : "inorder") << "\n";
				f << "AtEnd=" << (p.atEnd == AtEnd::Stop ? "repeatlast" : "loop") << "\n";
				if (p.autoKind) f << "Auto=" << p.autoKind << "\n";
				if ((int)i == g_everyMatch) f << "EveryMatch=1\n";
				f << "\n";
			}
			f << "[Folders]\n";
			for (const Folder& fo : g_folders) f << "Folder=" << fo.name << "|" << Join(fo.cds, '|') << "\n";
			for (const std::string& k : g_sharedLoose) f << "SharedLoose=" << k << "\n";
			f << "\n[Pictures]\n";
			for (const auto& kv : g_arts)
			{
				// Builds before layered pictures (9.0) read only Picture=: its main image as
				// they would draw it. Art= (after it) is the whole picture.
				const CdArt::Design& d = kv.second.design;
				if (const CdArt::Layer* main = d.mode == CdArt::Mode_Custom ? d.MainImage() : nullptr)
				{
					char fit[64];
					_snprintf_s(fit, _TRUNCATE, "%.3f|%.3f|%.3f", (std::max)(1.0f, std::fabs(main->t.sx)), main->t.x, main->t.y);
					f << "Picture=" << kv.first << "|" << main->image << "|" << fit << "\n";
				}
				f << "Art=" << kv.first << "|" << d.Serialize() << "\n";
			}
			f << "\n[Titles]\n";
			for (const auto& kv : g_titles) f << "Title=" << kv.first << "|" << kv.second << "\n";
			f << "\n[Window]\n";
			f << "Shelf=" << g_ui.shelf << "\nRightTab=" << g_ui.rightTab << "\nPlaylist=" << g_ui.selectedPlaylist << "\n";
			f << "Split=" << g_ui.split << "\nListWidth=" << g_ui.listWidth << "\n";
			f << "Collapsed=" << Join(std::vector<std::string>(g_ui.collapsed.begin(), g_ui.collapsed.end()), '|') << "\n";
			f << "Pinned=" << (g_ui.pinned ? 1 : 0) << "\n";
			f << "\n[Applied]\n";
			for (const auto& kv : g_applied) f << kv.first << "=" << kv.second << "\n";
		}
		if (!MoveFileExW(W(temp).c_str(), W(path).c_str(), MOVEFILE_REPLACE_EXISTING))
			DeleteFileW(W(temp).c_str());
	}

	// 0 = no file, 1 = the first version (playlists only), 2 = current.
	int Load()
	{
		std::ifstream f(W(IniPath()), std::ios::binary);
		if (!f)
			return 0;
		std::string line, section;
		Playlist* cur = nullptr;
		int version = 1, layout = 1;
		g_everyMatch = -1;
		g_playlists.clear(); g_replacements.clear(); g_folders.clear(); g_files.clear();
		g_arts.clear(); g_applied.clear(); g_titles.clear();
		while (std::getline(f, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.empty() || line[0] == ';') continue;
			if (line[0] == '[')
			{
				section = line.substr(1, line.find(']') - 1);
				cur = nullptr;
				if (section.rfind("Playlist", 0) == 0)
				{
					g_playlists.push_back(Playlist());
					cur = &g_playlists.back();
				}
				continue;
			}
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
			if (cur)
			{
				if (k == "Name") cur->name = v;
				else if (k == "Auto") cur->autoKind = std::atoi(v.c_str());
				else if (k == "EveryMatch" && v == "1") g_everyMatch = (int)g_playlists.size() - 1;
				else if (k == "Items") cur->items = Split(v, '|');
				else if (k == "PlaysFor") cur->playsFor = Split(v, '|');
				else if (k == "Order") cur->order = v == "shuffle" ? Order::Shuffle : Order::InOrder;
				else if (k == "AtEnd") cur->atEnd = v == "repeatlast" ? AtEnd::Stop : AtEnd::Loop;
			}
			else if (section == "Jukebox" && k == "Version") version = std::atoi(v.c_str());
			else if (section == "Jukebox" && k == "Layout") layout = std::atoi(v.c_str());
			else if (section == "Songs" && k == "File") g_files.push_back(v);
			else if (section == "Replacements" && k == "Replace")
			{
				const std::vector<std::string> parts = Split(v, '|');
				if (parts.size() == 2)
					g_replacements.push_back({ parts[0], parts[1].rfind("file:", 0) == 0 && IsRebellionIIIFile(parts[1].substr(5)) ? "ost:RebellionIII" : parts[1] });
			}
			else if (section == "Folders" && k == "SharedLoose")
				g_sharedLoose.insert(v);
			else if (section == "Folders" && k == "Folder")
			{
				std::vector<std::string> parts = Split(v, '|');
				if (!parts.empty())
				{
					Folder fo;
					fo.name = parts[0];
					fo.cds.assign(parts.begin() + 1, parts.end());
					g_folders.push_back(fo);
				}
			}
			else if (section == "Titles" && k == "Title")
			{
				const size_t bar = v.find('|');
				if (bar != std::string::npos && bar + 1 < v.size())
					g_titles[v.substr(0, bar)] = v.substr(bar + 1);
			}
			else if (section == "Pictures" && k == "Picture")
			{
				// One picture and its framing (before 9.0's layers); an Art= line for the same
				// CD wins over it.
				const std::vector<std::string> parts = Split(v, '|');
				if (parts.size() >= 2 && !g_arts.count(parts[0]))
				{
					float zoom = 1.0f, x = 0.0f, y = 0.0f;
					if (parts.size() >= 5)
					{
						zoom = (float)std::atof(parts[2].c_str());
						x = (float)std::atof(parts[3].c_str());
						y = (float)std::atof(parts[4].c_str());
					}
					g_arts[parts[0]] = MakeArt(CdArt::FromPicture(parts[1], zoom, x, y));
				}
			}
			else if (section == "Pictures" && k == "Art")
			{
				const size_t bar = v.find('|');
				CdArt::Design d;
				if (bar != std::string::npos && CdArt::Design::Parse(v.substr(bar + 1), d))
					g_arts[v.substr(0, bar)] = MakeArt(d);
			}
			else if (section == "Window")
			{
				if (k == "Shelf") g_ui.shelf = std::atoi(v.c_str());
				else if (k == "RightTab") g_ui.rightTab = std::atoi(v.c_str());
				else if (k == "Playlist") g_ui.selectedPlaylist = std::atoi(v.c_str());
				else if (k == "Split") g_ui.split = (float)std::atof(v.c_str());
				else if (k == "ListWidth") g_ui.listWidth = (float)std::atof(v.c_str());
				else if (k == "Pinned") g_ui.pinned = v == "1";
				else if (k == "Collapsed") { const auto c = Split(v, '|'); g_ui.collapsed = std::set<std::string>(c.begin(), c.end()); }
			}
			else if (section == "Applied")
				g_applied[std::atoi(k.c_str())] = v;
		}
		if (g_playlists.empty())
			return 0;
		// Before layout 2, playlist 0 was always "Every match" (2026-12-18): with CDs in it, it
		// stays, an ordinary playlist marked as the every-match one (the same songs keep playing
		// every match); empty (the game picked), it goes.
		if (layout < 2 && !g_playlists[0].autoKind)
		{
			g_playlists[0].playsFor.clear();   // it never played for one song
			if (g_playlists[0].items.empty())
			{
				g_playlists.erase(g_playlists.begin());
				g_everyMatch = -1;
			}
			else
			{
				if (g_playlists[0].name.empty()) g_playlists[0].name = "Every match";
				g_everyMatch = 0;
			}
			LOG(1, "[Jukebox] old layout: \"Every match\" %s\n", g_everyMatch == 0 ? "kept as a playlist that plays every match" : "was empty, removed");
			g_saveDue = true;
		}
		if (g_everyMatch >= (int)g_playlists.size()) g_everyMatch = -1;
		g_ui.split = (std::min)(0.85f, (std::max)(0.2f, g_ui.split));
		return version;
	}

	// The CD key for one of the Jukebox's track ids, "" when it is none.
	std::string KeyForTrackId(int id)
	{
		if (id == RebellionIII::kTrackId)
			return kRebellionIIIKey;
		if (MusicManager::IsSharedTrackId(id))
		{
			const char* file = MusicManager::GetBgmFilename(id);
			// The decider's Rebellion III, played from this side's own III file: III, not the
			// Rebellion II its file name and cue say.
			if (file && IsRebellionIIIFile(std::string(file) + ".pac")) return kRebellionIIIKey;
			for (const MusicShare::Song& s : MusicShare::Songs())
				if (file && MusicShare::PacRelNoExt(s.hash) == file) return "shared:" + s.hash;
			// A game song played from its own file (listening along): the game song itself.
			return file && _strnicmp(file, "BBCFIM_Shared/", 14) != 0 ? "ost:" + StemOf(FileNameOf(file)) : std::string();
		}
		if (MusicManager::IsReplacementTrackId(id))
			return "";
		if (MusicManager::IsCustomTrackId(id))
		{
			const std::string src = GetMusicManager().GetCustomTrackSourceName(id);
			if (src.empty()) return "";
			return src.find_first_of("/\\") != std::string::npos ? "file:" + src : "song:" + src;
		}
		const char* file = MusicManager::GetBgmFilename(id);
		if (!file || !file[0])
			return "";
		return "ost:" + StemOf(FileNameOf(file));
	}

	// Made from the old settings: the old Jukebox's ticked tracks become "Every match" (when its
	// rotation was on), and every song the old Music Replacement had in place of tracks becomes
	// a replacement row per track, pointing at the song where it is. A version 1 file (the
	// first build of this window) keeps its playlists except the playlists of one it made
	// from replacements.
	void Migrate()
	{
		std::vector<Playlist> keep;
		int keptEvery = -1;
		if (g_hadV1)
			for (size_t i = 0; i < g_playlists.size(); ++i)
				if ((int)i == g_everyMatch || !(g_playlists[i].items.size() == 1 && !g_playlists[i].playsFor.empty()))
				{
					if ((int)i == g_everyMatch) keptEvery = (int)keep.size();
					keep.push_back(g_playlists[i]);
				}
		Playlist every;
		every.name = "Every match";
		if (!g_hadV1)
		{
			MusicManager& mm = GetMusicManager();
			if (mm.IsEnabled())
			{
				for (const MusicTrack& t : mm.GetEnabledTracks())
				{
					const std::string key = KeyForTrackId(t.id);
					if (!key.empty()) every.items.push_back(key);
				}
				every.order = mm.GetRotationMode() == MusicRotationMode::Sequential ? Order::InOrder : Order::Shuffle;
			}
		}
		g_playlists.clear();
		g_everyMatch = -1;
		// The old rotation, when it had songs: a playlist that plays every match.
		if (!every.items.empty())
		{
			g_playlists.push_back(every);
			g_everyMatch = 0;
		}
		for (Playlist& p : keep) g_playlists.push_back(p);
		if (keptEvery >= 0) g_everyMatch = keptEvery;

		g_replacements.clear();
		g_applied.clear();
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		for (const BgmReplacementManager::LibrarySong& song : brm.GetLibrary())
		{
			std::string key;
			if (song.vanillaTrack >= 0)
			{
				const BgmReplaceableTrack* t = brm.FindTrack(song.vanillaTrack);
				if (!t) continue;
				key = "ost:" + t->baseName;
			}
			else
			{
				key = KeyForPath(song.path);
				if (key.rfind("file:", 0) == 0 && std::find(g_files.begin(), g_files.end(), song.path) == g_files.end())
					g_files.push_back(song.path);
			}
			for (int index : song.replaces)
				if (const BgmReplaceableTrack* t = brm.FindTrack(index))
				{
					// Switched off there: the original plays, and the Jukebox has no "off".
					if (!brm.IsEnabled(index)) continue;
					g_replacements.push_back({ "ost:" + t->baseName, key });
					g_applied[index] = key;   // already in place: not converted again
				}
		}
		LOG(1, "[Jukebox] jukebox.ini made from the old settings: %d replacements, %d playlists, %d CDs every match, %d songs kept where they are\n",
			(int)g_replacements.size(), (int)g_playlists.size(), (int)every.items.size(), (int)g_files.size());
		Save();
	}

	// Builds before 9.0 kept a replacement's volume on the replaced track (bgm_replacements.ini
	// [Gain]), never on the song: the Jukebox, which reads a CD's volume from the song, showed
	// and played those songs at 0 dB (Heythan, 12-18). Each song with no volume of its own takes
	// the volume it had as a replacement - switched-off replacements too - once. Since 12-18 a CD
	// has one volume wherever it plays: an entry left at another one is made again at the CD's
	// (ApplyReplacements), so a song that already had a Jukebox volume plays at it there too.
	void AdoptOldReplacementGains()
	{
		MusicManager& mm = GetMusicManager();
		if (mm.OldReplacementGainsAdopted())
			return;
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		std::vector<std::pair<std::string, float>> gains;
		for (const BgmReplacementManager::LibrarySong& song : brm.GetLibrary())
		{
			if (song.vanillaTrack >= 0)
				continue;   // a game track standing in: its volume stays on the entry it plays in
			const std::string key = KeyForPath(song.path);
			if (!IsMine(key))
				continue;
			float gain = 0.0f;
			for (int t : song.replaces)
			{
				const float g = brm.GetGainDb(t);
				if (g == 0.0f) continue;
				if (gain == 0.0f) gain = g;
				else if (g != gain)
					LOG(1, "[Jukebox] %s had %+.1f dB in entry %d and %+.1f dB elsewhere: the song keeps the first\n",
						key.c_str(), g, t, gain);
			}
			if (gain != 0.0f)
				gains.push_back({ key.substr(5), gain });
		}
		mm.AdoptOldReplacementGains(gains);
	}

	// A game song standing in for another could carry a volume on that entry (bgm_replacements.ini
	// [Gain]: an older build, a pack) that the song itself never had: before 9.0's CD volumes a
	// game song had none, and the entry's was never even heard (its audio was copied as it is).
	// Once (the mark lives in music_preferences.ini, so an older build rewriting it makes this
	// run again, changing nothing then), each game song with no volume of its own takes it: one
	// volume per CD, heard everywhere, its entries made again at it.
	void AdoptGameReplacementGains()
	{
		MusicManager& mm = GetMusicManager();
		if (mm.GameReplacementGainsAdopted())
			return;
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		int taken = 0;
		for (const BgmReplacementManager::LibrarySong& song : brm.GetLibrary())
		{
			if (song.vanillaTrack < 0)
				continue;
			const BgmReplaceableTrack* t = brm.FindTrack(song.vanillaTrack);
			if (!t)
				continue;
			const std::string key = "ost:" + t->baseName;
			float gain = 0.0f;
			for (int index : song.replaces)
			{
				const float g = brm.GetGainDb(index);
				if (g == 0.0f) continue;
				if (gain == 0.0f) gain = g;
				else if (g != gain)
					LOG(1, "[Jukebox] %s had %+.1f dB in entry %d and %+.1f dB elsewhere: the CD keeps the first\n",
						key.c_str(), g, index, gain);
			}
			if (gain == 0.0f || !HasVolume(key))
				continue;
			const float own = SongVolumeDb(key);
			if (own != 0.0f)
			{
				LOG(1, "[Jukebox] %s: the %+.1f dB of its replacement entries not taken, the CD has %+.1f dB of its own\n",
					key.c_str(), gain, own);
				continue;
			}
			SetSongVolumeDb(key, gain);
			// Those entries were copied as they are, whatever they said: made again at it.
			for (int index : song.replaces)
				if (brm.GetGainDb(index) == gain)
					brm.Retry(index);
			LOG(1, "[Jukebox] %s takes %+.1f dB, the volume its replacement entries had\n", key.c_str(), gain);
			++taken;
		}
		mm.MarkGameReplacementGainsAdopted();
		LOG(1, "[Jukebox] %d game song(s) took the volume of their replacement entries\n", taken);
	}

	// bgm_replacements.ini was changed by an older build (a downgrade, then back): what that build
	// put in place or took away wins over what this one last applied, rather than being hidden
	// (added there: playing, but not in the Jukebox) or undone (removed there: put back here).
	// Random and shuffled replacements are left alone (their pick changes by design).
	bool IsRollSource(const std::string& key);

	// The replacements the engine holds that the Jukebox does not show become rows (taking over
	// the game song's row); with `removeMissing`, rows the engine no longer has go. Returns how
	// many were taken in.
	int AdoptEngineReplacements(bool removeMissing, int* removedOut = nullptr)
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		auto isRoll = [](const std::string& v) { return v.find('>') != std::string::npos || IsRollSource(v); };
		auto setRow = [](const std::string& target, const std::string& cd) {
			for (auto& r : g_replacements) if (r.target == target) { r.cd = cd; return; }
			g_replacements.push_back({ target, cd });
		};
		auto dropRow = [](const std::string& target) {
			g_replacements.erase(std::remove_if(g_replacements.begin(), g_replacements.end(),
				[&](const Replacement& r) { return r.target == target; }), g_replacements.end());
		};
		int added = 0, removed = 0;
		std::set<int> there;
		for (const BgmReplacementManager::LibrarySong& song : brm.GetLibrary())
		{
			std::string key;
			if (song.vanillaTrack >= 0)
			{
				const BgmReplaceableTrack* t = brm.FindTrack(song.vanillaTrack);
				if (!t) continue;
				key = "ost:" + t->baseName;
			}
			else
			{
				key = KeyForPath(song.path);
				if (key.rfind("file:", 0) == 0 && std::find(g_files.begin(), g_files.end(), song.path) == g_files.end())
					g_files.push_back(song.path);
			}
			for (int index : song.replaces)
			{
				const BgmReplaceableTrack* t = brm.FindTrack(index);
				if (!t || !brm.IsEnabled(index)) continue;
				there.insert(index);
				auto had = g_applied.find(index);
				if (had != g_applied.end() && (had->second == key || isRoll(had->second))) continue;
				setRow("ost:" + t->baseName, key);
				g_applied[index] = key;
				++added;
			}
		}
		for (auto it = g_applied.begin(); removeMissing && it != g_applied.end();)
		{
			const BgmReplaceableTrack* t = brm.FindTrack(it->first);
			if (!there.count(it->first) && !isRoll(it->second) && t)
			{
				dropRow("ost:" + t->baseName);
				it = g_applied.erase(it);
				++removed;
			}
			else
				++it;
		}
		if (removedOut) *removedOut = removed;
		return added;
	}

	void TakeInOlderBuildsChanges()
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		if (!brm.EditedByOlderBuild())
			return;
		int removed = 0;
		const int added = AdoptEngineReplacements(true, &removed);
		LOG(1, "[Jukebox] bgm_replacements.ini was changed by an older build: %d replacement(s) taken in, %d removed\n", added, removed);
		Save();
		brm.Restamp();
	}

	int TableIndexOf(const std::string& ostKey)
	{
		const Cd* cd = FindCd(ostKey);
		return cd ? cd->tableIndex : -1;
	}

	// What should stand in each table entry's place: the replacements, then the playlists over
	// them (a playlist wins a conflict).
	std::map<int, std::string> Wanted()
	{
		std::map<int, std::string> want;
		std::string allAstral;
		for (const Replacement& r : g_replacements)
		{
			if (r.target == kAllAstralKey) { allAstral = r.cd; continue; }
			const int index = TableIndexOf(r.target);
			if (index >= 0 && r.cd != r.target) want[index] = r.cd;
		}
		// Every astral theme without a replacement of its own plays "All Astral Themes"' one.
		if (!allAstral.empty())
			for (const Cd& c : g_cds)
				if (c.category == "Astral" && c.tableIndex >= 0 && !c.mine && !want.count(c.tableIndex) && c.key != allAstral)
					want[c.tableIndex] = allAstral;
		for (size_t i = 0; i < g_playlists.size(); ++i)
		{
			const Playlist& p = g_playlists[i];
			if (p.items.empty()) continue;
			for (const std::string& target : p.playsFor)
			{
				const int index = TableIndexOf(target);
				if (index < 0) continue;
				if (p.order == Order::Shuffle && p.items.size() > 1)
					want[index] = "shuffle:" + std::to_string(i);   // a shuffled pick each time
				else if (p.items[0] == target) want.erase(index);   // the song playing for itself: its original
				else want[index] = p.items[0];
			}
		}
		return want;
	}

	// Builds a new random game song in place of table entry `index` (one of the music menu's
	// songs, not the song itself nor the one there now).
	// What Random picks from: the music menu's songs (the game's own, as character select's
	// Random does), less one table entry and one CD.
	std::vector<const Cd*> RandomPool(int notIndex, const std::string& notKey)
	{
		std::vector<const Cd*> pool;
		for (const Cd& c : g_cds)
			if (!c.mine && c.exists && c.catalogIndex >= 0 && c.tableIndex >= 0 && c.tableIndex != notIndex
					&& !IsSystem(c.key) && c.key != kRebellionIIIKey && c.key != notKey)
				pool.push_back(&c);
		return pool;
	}

	const Cd* RandomFrom(const std::vector<const Cd*>& pool)
	{
		static std::mt19937 rng((unsigned)GetTickCount());
		return pool.empty() ? nullptr : pool[std::uniform_int_distribution<size_t>(0, pool.size() - 1)(rng)];
	}

	bool IsRollSource(const std::string& key) { return key == kRandomKey || key.rfind("shuffle:", 0) == 0; }

	std::string KeyOfIndex(int index)
	{
		if (g_cdIndexValid)
		{
			auto it = g_cdByTable.find(index);
			return it != g_cdByTable.end() ? g_cds[it->second].key : std::string();
		}
		for (const Cd& c : g_cds)
			if (c.tableIndex == index && !c.mine) return c.key;
		return "";
	}

	// Puts one CD in table entry `index`'s place (any CD; the entry's own song = its original).
	void AssignCd(int index, const Cd& cd)
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		if (cd.tableIndex == index && !cd.mine)
			brm.Unassign(index);
		else if (cd.mine)
		{
			// At the song's own volume: one volume per CD, wherever it plays (2026-12-18).
			const float gain = SongVolumeDb(cd.key);
			brm.AssignSong(index, cd.path, &gain);
		}
		else
		{
			// A game song (Rebellion III too): at its own volume, converted at it when not 0 dB.
			const float gain = SongVolumeDb(cd.key);
			if (cd.tableIndex >= 0 && cd.key != kRebellionIIIKey)
				brm.AssignFromVanilla(index, cd.tableIndex, &gain);
			else
				brm.AssignSong(index, cd.path, &gain);   // Rebellion III: its .pac
		}
	}

	// The next pick of a roll, built in the entry's place.
	void Reroll(int index)
	{
		Roll& roll = g_rolls[index];
		const Cd* pick = nullptr;
		if (roll.source == kRandomKey)
			pick = RandomFrom(RandomPool(index, roll.file));
		else
		{
			const int pl = std::atoi(roll.source.c_str() + 8);
			if (pl < 0 || pl >= (int)g_playlists.size()) return;
			const std::vector<std::string>& items = g_playlists[pl].items;
			for (int guard = 0; !pick && guard < 2; ++guard)
			{
				if (roll.bag.empty())
				{
					// A new pass, shuffled; it does not open on the song the last one ended on.
					static std::mt19937 rng((unsigned)GetTickCount() ^ 0x5bd1e995u);
					roll.bag = items;
					std::shuffle(roll.bag.begin(), roll.bag.end(), rng);
					if (roll.bag.size() > 1 && roll.bag.back() == roll.file)
						std::swap(roll.bag.back(), roll.bag.front());
				}
				while (!roll.bag.empty() && !pick)
				{
					const Cd* c = FindCd(roll.bag.back());
					roll.bag.pop_back();
					if (c && c->exists && !IsSystem(c->key)) pick = c;
				}
			}
		}
		if (!pick)
			return;
		roll.pending = pick->key;
		AssignCd(index, *pick);
		LOG(1, "[Jukebox] %d: %s pick %s\n", index, roll.source.c_str(), pick->key.c_str());
	}

	// A pick that finished building is what the entry plays from now on.
	void PollRolls()
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		for (auto& kv : g_rolls)
		{
			Roll& r = kv.second;
			if (r.pending.empty()) continue;
			const BgmReplacementState st = brm.GetState(kv.first);
			const bool itself = r.pending == KeyOfIndex(kv.first);
			if (st == BgmReplacementState::Active || (itself && st == BgmReplacementState::Original))
			{
				r.file = r.pending;
				r.pending.clear();
				g_applied[kv.first] = r.source + ">" + r.file;
				g_saveDue = true;
				g_dirty = true;   // a shuffled playlist's opening CD (MusicManager)
			}
			else if (st != BgmReplacementState::Converting)
				r.pending.clear();
		}
	}

	// What table entry `index` holds in its song's place right now ("" = its own song).
	std::string HeldNow(int index)
	{
		auto roll = g_rolls.find(index);
		if (roll != g_rolls.end())
		{
			// Mid-build the entry points at the game's own file.
			if (!roll->second.pending.empty()) return "";
			return roll->second.file == KeyOfIndex(index) ? std::string() : roll->second.file;
		}
		if (BgmReplacementManager::GetInstance().GetState(index) != BgmReplacementState::Active) return "";
		auto it = g_applied.find(index);
		return it == g_applied.end() ? std::string() : it->second;
	}

	// The game just loaded table entry `index`'s song (a screen's, or the match's): note what it
	// got, and build a roll's next pick.
	void NoteUse(int index)
	{
		g_loaded[index] = HeldNow(index);
		g_dirty = true;
		auto it = g_rolls.find(index);
		if (it != g_rolls.end() && it->second.pending.empty())
		{
			it->second.fresh = false;
			Reroll(index);
		}
	}

	void ApplyReplacements()
	{
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		if (!brm.IsInitialized())
			return;
		const std::map<int, std::string> want = Wanted();
		for (auto it = g_applied.begin(); it != g_applied.end();)
		{
			if (!want.count(it->first))
			{
				LOG(1, "[Jukebox] %d back to the game's song\n", it->first);
				g_rolls.erase(it->first);
				brm.Unassign(it->first);
				it = g_applied.erase(it);
				g_saveDue = true;
			}
			else
				++it;
		}
		for (const auto& kv : want)
		{
			if (IsRollSource(kv.second))
			{
				// Random, or a shuffled playlist: a pick is built in its place now, and another
				// after each time the game plays it (NoteUse).
				auto had = g_applied.find(kv.first);
				const bool same = had != g_applied.end() && had->second.compare(0, kv.second.size() + 1, kv.second + ">") == 0;
				Roll& r = g_rolls[kv.first];
				if (same || (had != g_applied.end() && had->second == kv.second && !r.pending.empty()))
				{
					r.source = kv.second;
					if (r.file.empty() && same) r.file = had->second.substr(kv.second.size() + 1);
					continue;
				}
				r = Roll();
				r.source = kv.second;
				Reroll(kv.first);
				g_applied[kv.first] = kv.second;
				g_saveDue = true;
				continue;
			}
			g_rolls.erase(kv.first);
			auto had = g_applied.find(kv.first);
			if (had != g_applied.end() && had->second == kv.second && brm.GetState(kv.first) != BgmReplacementState::Original)
			{
				// One volume per CD, wherever it plays: an entry made at another (an older
				// build kept one per replaced song) is made again at the CD's.
				const float want = HasVolume(kv.second) ? SongVolumeDb(kv.second) : 0.0f;
				const float got = brm.GetGainDb(kv.first);
				if (std::fabs(want - got) > 0.001f && brm.GetState(kv.first) != BgmReplacementState::Converting)
				{
					LOG(1, "[Jukebox] %d plays %s at %+.1f dB, the CD's volume is %+.1f dB: made again at it\n",
						kv.first, kv.second.c_str(), got, want);
					brm.SetGainDb(kv.first, want);
				}
				continue;
			}
			const Cd* cd = FindCd(kv.second);
			if (!cd || !cd->exists)
				continue;
			AssignCd(kv.first, *cd);
			LOG(1, "[Jukebox] %d plays %s\n", kv.first, kv.second.c_str());
			g_applied[kv.first] = kv.second;
			g_saveDue = true;
		}
	}

	MusicManager::PlayList ToPlayList(const Playlist& p)
	{
		MusicManager::PlayList out;
		for (const std::string& k : p.items)
		{
			const int id = TrackIdOf(k);
			if (id >= 0) out.ids.push_back(id);
		}
		out.shuffle = p.order == Order::Shuffle;
		out.loop = p.atEnd == AtEnd::Loop;
		return out;
	}

	void ApplyPlayLists()
	{
		std::map<int, MusicManager::PlayList> forSong;
		for (size_t i = 0; i < g_playlists.size(); ++i)
			for (const std::string& target : g_playlists[i].playsFor)
			{
				const int id = TrackIdOf(target);
				if (id < 0) continue;
				MusicManager::PlayList list = ToPlayList(g_playlists[i]);
				// The CD the match opened on (a shuffled pick, or the first): the rest follow it.
				const int index = TableIndexOf(target);
				auto loaded = g_loaded.find(index);
				const std::string opening = loaded != g_loaded.end() ? (loaded->second.empty() ? target : loaded->second) : g_playlists[i].items.empty() ? std::string() : g_playlists[i].items[0];
				list.opening = opening.empty() ? -1 : TrackIdOf(opening);
				forSong[id] = list;
			}
		GetMusicManager().SetPlayLists(g_everyMatch >= 0 && g_everyMatch < (int)g_playlists.size()
			? ToPlayList(g_playlists[g_everyMatch]) : MusicManager::PlayList(), forSong);
	}

	// The user's songs kept elsewhere are converted with the custom folder's, so they can play
	// in a playlist or the rotation.
	// Only the ones a playlist uses: a replacement is converted by the replacement engine, so
	// converting every kept song again for the Jukebox would only cost time and disk.
	void ApplySongPaths()
	{
		// Every song kept elsewhere is converted (once; the result is cached), so any CD can
		// be played through the game's own music player (JukeboxPlayer), which loads .pac files.
		GetMusicManager().SetExtraSongPaths(g_files);
	}

	void Changed()
	{
		g_dirty = true;
		g_saveDue = true;
		ApplySongPaths();   // a playlist may use a kept song now
	}

	void ForgetEverywhere(const std::string& key)
	{
		g_replacements.erase(std::remove_if(g_replacements.begin(), g_replacements.end(),
			[&](const Replacement& r) { return r.cd == key; }), g_replacements.end());
		for (Playlist& p : g_playlists)
			p.items.erase(std::remove(p.items.begin(), p.items.end(), key), p.items.end());
		for (Folder& f : g_folders)
			f.cds.erase(std::remove(f.cds.begin(), f.cds.end(), key), f.cds.end());
		g_arts.erase(key);
		g_titles.erase(key);
	}
}

void Initialize()
{
	if (g_initialized)
		return;
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	if (!brm.IsInitialized())
		return;
	g_initialized = true;
	LOG(1, "[Jukebox] library starting\n");
	const int version = Load();
	g_hadV1 = version == 1;
	if (version >= 2)
		TakeInOlderBuildsChanges();
	// Every CD picture made ready now, in the background: the game's panels (from their cache),
	// then the user's pictures composed over them, so none is drawn empty while it is made.
	// The stage pictures (the F1 menu's stage card) go first, before the user's pictures: the
	// caches are one quick read each, while a picture not composed before can take seconds, and
	// the card used to wait behind it until well after the main menu. (InitManagers has usually
	// asked for all three already; asking again is a no-op.)
	StageCatalog::Preload();
	MusicCatalog::Preload();
	CdArt::PreloadCache();
	for (const auto& kv : g_arts)
		CdArt::Prebuild(kv.second.resolved);
	EnsureAutoPlaylists();
	ApplySongPaths();
	AdoptOldReplacementGains();   // before the songs are converted, so they are at their volume
	// The custom songs need ids before playlists can play them (and before the old ticked
	// tracks can be read as CDs): start converting now rather than when the window opens.
	GetMusicManager().StartCustomMusicDiscovery();
	RebuildCds();
	AdoptGameReplacementGains();   // needs the CDs
	if (version < kIniVersion)
	{
		g_migrationWaiting = true;
		LOG(1, "[Jukebox] jukebox.ini %s: made from the old settings once the songs are read\n",
			version == 0 ? "missing" : "is the first version");
		return;
	}
	g_dirty = true;
}

bool IsInitialized() { return g_initialized; }

// ---- CDs -------------------------------------------------------------------------------------

const std::vector<Cd>& Cds() { return g_cds; }
int CdsRevision() { return g_cdsRevision; }

const Cd* FindCd(const std::string& key)
{
	if (g_cdIndexValid)
	{
		auto it = g_cdByKey.find(key);
		return it != g_cdByKey.end() ? &g_cds[it->second] : nullptr;
	}
	for (const Cd& cd : g_cds)
		if (cd.key == key) return &cd;
	return nullptr;
}

int TrackIdOf(const std::string& cdKey)
{
	if (cdKey.rfind("shared:", 0) == 0)
	{
		const Cd* cd = FindCd(cdKey);
		return cd && cd->exists ? MusicManager::RegisterSharedTrack(MusicShare::PacRelNoExt(cdKey.substr(7))) : -1;
	}
	if (cdKey == kRebellionIIIKey)
		return RebellionIII::kTrackId;
	if (cdKey.rfind("ost:", 0) == 0)
	{
		const std::string stem = cdKey.substr(4);
		if (stem.empty() || !std::isdigit((unsigned char)stem[0]))
			return -1;
		const int id = std::atoi(stem.c_str());
		const char* file = MusicManager::GetBgmFilename(id);
		return file && _strnicmp(FileNameOf(file).c_str(), stem.c_str(), stem.size()) == 0 ? id : -1;
	}
	if (IsMine(cdKey))
	{
		// The custom folder's songs go by file name, the ones kept elsewhere by full path.
		const std::string source = cdKey.substr(5);
		MusicManager& mm = GetMusicManager();
		for (const MusicTrack& t : mm.GetAllTracks())
			if (MusicManager::IsCustomTrackId(t.id) && _stricmp(mm.GetCustomTrackSourceName(t.id).c_str(), source.c_str()) == 0)
				return t.id;
	}
	return -1;
}

std::string CdOfTrackId(int trackId) { return KeyForTrackId(trackId); }

int AddSongs(const std::vector<std::string>& paths)
{
	CreateDirectoryW(W(CustomDir()).c_str(), nullptr);
	int added = 0;
	for (const std::string& src : paths)
	{
		const std::string dst = CustomDir() + "\\" + FileNameOf(src);
		if (SamePath(src, dst) || FileExists(dst))
			continue;
		if (CopyFileW(W(src).c_str(), W(dst).c_str(), TRUE))
			++added;
	}
	if (added > 0)
	{
		GetMusicManager().RescanCustomMusic();
		RebuildCds();
	}
	return added;
}

void DeleteSong(const std::string& cdKey)
{
	if (cdKey.rfind("shared:", 0) == 0)
	{
		ForgetEverywhere(cdKey);
		MusicShare::Delete(cdKey.substr(7));
		RebuildCds();
		Changed();
		return;
	}
	if (!IsMine(cdKey)) return;
	ForgetEverywhere(cdKey);
	if (cdKey.rfind("file:", 0) == 0)
	{
		// The user's own file where they keep it: only forgotten.
		g_files.erase(std::remove(g_files.begin(), g_files.end(), cdKey.substr(5)), g_files.end());
		ApplySongPaths();
	}
	else
	{
		const int id = TrackIdOf(cdKey);
		if (id >= 0)
			GetMusicManager().DeleteCustomTrack(id);
		else
			DeleteFileW(W(PathOfKey(cdKey)).c_str());
	}
	RebuildCds();
	Changed();
}

// ---- Names and copies ------------------------------------------------------------------------

void RenameCd(const std::string& cdKey, const std::string& name)
{
	if (name.empty()) g_titles.erase(cdKey);
	else g_titles[cdKey] = name;
	RebuildCds();
	Save();
}

bool HasCustomTitle(const std::string& cdKey) { return g_titles.count(cdKey) != 0; }

std::string DuplicateSong(const std::string& cdKey)
{
	if (!IsMine(cdKey)) return std::string();
	const std::string src = PathOfKey(cdKey);
	if (!FileExists(src)) return std::string();
	CreateDirectoryW(W(CustomDir()).c_str(), nullptr);
	const std::string name = FileNameOf(src);
	const size_t dot = name.find_last_of('.');
	const std::string stem = dot == std::string::npos ? name : name.substr(0, dot);
	const std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
	std::string copyName;
	for (int n = 1; n < 100; ++n)
	{
		copyName = stem + (n == 1 ? std::string(" (copy)") : " (copy " + std::to_string(n) + ")") + ext;
		if (!FileExists(CustomDir() + "\\" + copyName)) break;
	}
	if (!CopyFileW(W(src).c_str(), W(CustomDir() + "\\" + copyName).c_str(), TRUE))
		return std::string();
	const std::string key = "song:" + copyName;
	// The copy starts as the original is: volume, picture, name, folder.
	const float volume = SongVolumeDb(cdKey);
	auto pic = g_arts.find(cdKey);
	if (pic != g_arts.end()) g_arts[key] = pic->second;
	auto title = g_titles.find(cdKey);
	g_titles[key] = (title != g_titles.end() ? title->second : FindCd(cdKey) ? FindCd(cdKey)->title : stem) + " (copy)";
	const int folder = FolderOf(cdKey);
	if (folder >= 0)
	{
		std::vector<std::string>& cds = g_folders[folder].cds;
		cds.insert(std::find(cds.begin(), cds.end(), cdKey) + 1, key);
	}
	MusicManager& mm = GetMusicManager();
	if (volume != 0.0f) mm.SetCustomVolumeBySource(copyName, volume);
	mm.RescanCustomMusic();
	RebuildCds();
	Save();
	return key;
}

// ---- Volume of the user's songs ----------------------------------------------------------------

namespace
{
	// The game's table entries this CD plays in (a replacement, or the first CD of a playlist
	// that plays for a song).
	std::vector<int> TablesOf(const std::string& cdKey)
	{
		std::vector<int> out;
		for (const auto& kv : g_applied)
			if (kv.second == cdKey) out.push_back(kv.first);
		return out;
	}
}

namespace
{
	bool SourceFor(const std::string& key, JukeboxPlayer::Source& s, bool checkFile = true);   // below
	std::string PlayingCdKey();   // below

	// The catalogue index whose volume copy a game CD has (Rebellion III too), -1 for any other.
	int VolumeIndexOf(const std::string& cdKey)
	{
		if (cdKey.rfind("ost:", 0) != 0 || cdKey == kAllAstralKey) return -1;
		const Cd* cd = FindCd(cdKey);
		if (!cd || cd->mine || cd->tableIndex < 0) return -1;
		return BgmReplacementManager::GetInstance().CanHaveTrackVolume(cd->tableIndex) ? cd->tableIndex : -1;
	}

	// The volume heard now for a CD whose file is being made again at a new one (its old value),
	// until the new file is what plays (Update reloads it there); see PreviewVolume.
	std::map<std::string, float> g_heard;
	struct Preview { std::string key; float draft = 0.0f; DWORD tick = 0; };
	Preview g_preview;
	Preview g_testPreview;   // "jukebox.preview": the slider held for a while (tick = until when)

	// Where the song playing now is, in seconds (wrapped), and its length; false when unknown.
	bool PlayingPosition(double& seconds)
	{
		MusicManager& mm = GetMusicManager();
		if (JukeboxPlayer::IsActive())
		{
			seconds = JukeboxPlayer::PositionSeconds();
			return true;
		}
		if (mm.IsInMatch() && mm.IsControllingBgm())
		{
			const int length = mm.GetCurrentTrackDurationFrames(), played = mm.GetSongPlaybackFrames();
			seconds = (length > 0 ? played % length : played) / 60.0;
			return true;
		}
		std::string cue;
		double played = 0.0, length = 0.0;
		if (!JukeboxPlayer::CurrentGameSong(cue, played, length))
			return false;
		seconds = length > 0.0 ? std::fmod(played, length) : played;
		return true;
	}

	// Starts the CD playing now again from its file (made again at a new volume), where it was.
	// False when that cannot be done here (it plays on as it is).
	bool ReloadPlaying(const std::string& key)
	{
		MusicManager& mm = GetMusicManager();
		double at = 0.0;
		const bool known = PlayingPosition(at);
		if (JukeboxPlayer::IsActive())
		{
			JukeboxPlayer::Source s;
			return SourceFor(key, s) && JukeboxPlayer::ReloadCurrent(s.pacPath);
		}
		if (mm.IsInMatch())
		{
			// Online the match's music is shared with the others' choices: left as it is (the
			// difference stays turned until the song changes).
			if (RebellionIII::OnlineNow())
				return false;
			int id = -1;
			if (mm.IsControllingBgm())
				id = mm.GetCurrentTrackId();
			else if (key.rfind("ost:", 0) == 0)
			{
				std::string cue;
				double played = 0.0, length = 0.0;
				if (!JukeboxPlayer::CurrentGameSong(cue, played, length) || !LoadedInsteadOf("ost:" + cue).empty())
					return false;   // the game's own pick, with something in its place: not this
				id = TrackIdOf(key);
			}
			if (id < 0 || !known)
				return false;
			MusicManager::JoinNextAt(at, JukeboxPlayer::NowClockMs());
			return mm.PlayTrack(id, true, "its volume changed");
		}
		if (!known)
			return false;
		JukeboxPlayer::ReloadScreenSongAt(at);
		return true;
	}

	// Each frame: a CD made again while it played starts again from the new file, and the music
	// is turned by the volume being tried, or by what the file playing lacks until then.
	void UpdateVolumeLive()
	{
		MusicManager& mm = GetMusicManager();
		if (!g_testPreview.key.empty() && (int)(g_testPreview.tick - GetTickCount()) > 0)
		{
			g_preview = g_testPreview;
			g_preview.tick = GetTickCount();
		}
		for (auto it = g_heard.begin(); it != g_heard.end();)
		{
			const std::string key = it->first;
			const bool playing = CdPlayingNow(key);
			const bool made = !IsConverting(key) && !(IsMine(key) && (mm.IsCustomMusicLoading() || TrackIdOf(key) < 0));
			if (!playing)
			{
				it = g_heard.erase(it);   // it stopped: the next time it plays, it is the new file
				continue;
			}
			if (made && ReloadPlaying(key))
			{
				LOG(1, "[Jukebox] %s plays at its new volume (%+.1f dB)\n", key.c_str(), SongVolumeDb(key));
				it = g_heard.erase(it);
				continue;
			}
			++it;
		}
		// What is heard is the file's baked part plus the music's offset: the offset makes it the
		// volume wanted (the slider's while it is moved, else the CD's own), whatever file plays
		// (the old one until the new one is made, g_heard).
		float offset = 0.0f;
		const std::string playing = PlayingCdKey();
		if (IsSharedKey(playing))
		{
			// Another player's song: its sharer's boost beyond its file (Msg_Loudness), played on
			// top of this side's own music volume, so the game's music setting stays the control.
			offset = MusicShare::SharerExtraDb(playing.substr(7));
			static std::string s_shared;
			static float s_extra = 0.0f;
			if (playing != s_shared || offset != s_extra)
			{
				s_shared = playing; s_extra = offset;
				if (offset != 0.0f)
					LOG(1, "[Jukebox] %s (another player's) plays %+.1f dB beyond its file, as its sharer set it\n", playing.c_str(), offset);
			}
		}
		else if (!playing.empty() && HasVolume(playing))
		{
			auto heard = g_heard.find(playing);
			const float fileDb = heard != g_heard.end() ? heard->second : SongVolumeDb(playing);
			const bool previewing = g_preview.key == playing && GetTickCount() - g_preview.tick < 300;
			const float want = previewing ? g_preview.draft : SongVolumeDb(playing);
			const float baked = BakedVolumeDb(playing, fileDb);
			offset = want - baked;
			static std::string s_key;
			static float s_want = 0.0f, s_baked = 0.0f;
			if (playing != s_key || want != s_want || baked != s_baked)
			{
				s_key = playing; s_want = want; s_baked = baked;
				if (offset != 0.0f || fileDb != 0.0f)
					LOG(1, "[Jukebox] %s heard at %+.1f dB: %+.1f dB in its file (made at %+.1f dB), %+.1f dB played%s\n",
						playing.c_str(), want, baked, fileDb, offset, previewing ? " (trying)" : "");
			}
		}
		JukeboxPlayer::SetMusicOffsetDb(offset);
	}
}

namespace
{
	// The CD playing right now (see CdPlayingNow), "" when none.
	std::string PlayingCdKey()
	{
		if (JukeboxPlayer::IsActive()) return JukeboxPlayer::CurrentKey();
		MusicManager& mm = GetMusicManager();
		if (mm.IsInMatch() && mm.IsControllingBgm())
			return CdOfTrackId(mm.GetCurrentTrackId());
		std::string cue;
		double played = 0.0, length = 0.0;
		if (!JukeboxPlayer::CurrentGameSong(cue, played, length)) return std::string();
		std::string game = "ost:" + cue;
		if (game == "ost:000_btl_rg" && RebellionIII::Effective()) game = kRebellionIIIKey;
		const std::string held = LoadedInsteadOf(game);
		return held.empty() ? game : held;
	}
}

bool CdPlayingNow(const std::string& key)
{
	return !key.empty() && PlayingCdKey() == key;
}

float SharedFileVolumeDb(const std::string& cdKey)
{
	const float db = SongVolumeDb(cdKey);
	return BakedVolumeDb(cdKey, db);
}

namespace
{
	// BakedVolumeDb into `out`; `wait` false: false when the measured room is not at hand yet.
	bool BakedVolumeDbOf(const std::string& cdKey, float db, bool wait, float& out)
	{
		if (IsSharedKey(cdKey)) { out = 0.0f; return true; }   // another player's file: nothing of this side's in it
		// The room is the source file's, measured when it was converted (any conversion of it: its
		// own copy, or in place of another song). Not measured yet: all of it was baked, as before.
		const Cd* cd = FindCd(cdKey);
		float room = 0.0f;
		out = db;
		if (db <= 0.0f || !cd || cd->path.empty())
			return true;
		bool known = true;
		const bool found = wait ? FindBakeRoom(cd->path, room) : FindBakeRoomNoWait(cd->path, room, known);
		if (!known) return false;
		if (found) out = BakedGainDb(db, room);
		return true;
	}
}

float BakedVolumeDb(const std::string& cdKey, float db)
{
	float out = db;
	BakedVolumeDbOf(cdKey, db, true, out);
	return out;
}

bool SharedFileVolumeDbNoWait(const std::string& cdKey, float& db)
{
	return BakedVolumeDbOf(cdKey, SongVolumeDb(cdKey), false, db);
}

float MaxHeardVolumeDb(const std::string& cdKey, float limit)
{
	const Cd* cd = FindCd(cdKey);
	float room = 0.0f;
	if (!cd || cd->path.empty() || !FindBakeRoom(cd->path, room))
		room = 0.0f;
	return (std::min)(limit, (std::max)(0.0f, room) + JukeboxPlayer::MaxMusicOffsetDb());
}

void PreviewVolume(const std::string& cdKey, float draftDb)
{
	g_preview.key = cdKey;
	g_preview.draft = draftDb;
	g_preview.tick = GetTickCount();
}

bool HasVolume(const std::string& cdKey)
{
	const Cd* cd = FindCd(cdKey);
	if (!cd || !cd->exists || cd->shared || IsSystem(cdKey)) return false;
	return IsMine(cdKey) || VolumeIndexOf(cdKey) >= 0;
}

std::string VolumeError(const std::string& cdKey)
{
	const int index = VolumeIndexOf(cdKey);
	return index >= 0 ? BgmReplacementManager::GetInstance().TrackVolumeError(index) : std::string();
}

float SongVolumeDb(const std::string& cdKey)
{
	// One number per CD: a game song's with its copy, a user's song's under its file's name
	// (the replacement entries it is in follow it, ApplyReplacements).
	const int index = VolumeIndexOf(cdKey);
	if (index >= 0) return BgmReplacementManager::GetInstance().GetTrackVolume(index);
	return IsMine(cdKey) ? GetMusicManager().GetCustomVolumeBySource(cdKey.substr(5)) : 0.0f;
}

float CdVolumeDb(const Cd& cd)
{
	if (cd.shared) return 0.0f;
	if (cd.mine) return GetMusicManager().GetCustomVolumeBySource(cd.key.substr(5));
	return cd.tableIndex >= 0 ? BgmReplacementManager::GetInstance().GetTrackVolume(cd.tableIndex) : 0.0f;
}

void SetSongVolumeDb(const std::string& cdKey, float db)
{
	if (!HasVolume(cdKey) || !(db > -40.0f && db < 40.0f)) return;
	const float before = SongVolumeDb(cdKey);
	if (before == db) return;
	MusicManager& mm = GetMusicManager();
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	// Playing now: the old file plays on until the new one is made, then it is started again
	// where it was from the new one (Update); meanwhile the music is turned by the difference.
	if (!g_heard.count(cdKey) && CdPlayingNow(cdKey))
		g_heard[cdKey] = before;
	const int index = VolumeIndexOf(cdKey);
	if (index >= 0)
	{
		mm.SetGameSongVolumeDb(cdKey, db);
		brm.SetTrackVolume(index, db);
	}
	else
	{
		const int id = TrackIdOf(cdKey);
		if (id >= 0) mm.SetCustomTrackVolumeDb(id, db);
		else mm.SetCustomVolumeBySource(cdKey.substr(5), db);
	}
	LOG(1, "[Jukebox] %s volume %+.1f dB -> %+.1f dB\n", cdKey.c_str(), before, db);
	// The same volume wherever it plays: in place of other songs too.
	for (int t : TablesOf(cdKey))
		if (brm.GetGainDb(t) != db) brm.SetGainDb(t, db);
}

bool IsConverting(const std::string& cdKey)
{
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	for (int t : TablesOf(cdKey))
		if (brm.GetState(t) == BgmReplacementState::Converting) return true;
	const int volumeIndex = VolumeIndexOf(cdKey);
	if (volumeIndex >= 0 && brm.IsTrackVolumeBuilding(volumeIndex)) return true;
	// A song a playlist uses waits for the Jukebox's own conversion.
	if (IsMine(cdKey) && TrackIdOf(cdKey) < 0)
		for (const Playlist& p : g_playlists)
			if (std::find(p.items.begin(), p.items.end(), cdKey) != p.items.end())
				return GetMusicManager().IsCustomMusicLoading() || !GetMusicManager().HasStartedCustomMusicDiscovery();
	return false;
}

// ---- Replacements --------------------------------------------------------------------------

const std::vector<Replacement>& Replacements() { return g_replacements; }

void SetReplacement(const std::string& target, const std::string& cd)
{
	if (target.rfind("ost:", 0) != 0 || cd == kAutoKey) return;
	g_replacements.erase(std::remove_if(g_replacements.begin(), g_replacements.end(),
		[&](const Replacement& r) { return r.target == target; }), g_replacements.end());
	if (!cd.empty() && cd != target)
		g_replacements.push_back({ target, cd });
	Changed();
}

std::string PlaysInsteadOf(const std::string& target, int* viaPlaylist)
{
	const int p = PlaylistFor(target);
	if (p >= 0 && !g_playlists[p].items.empty())
	{
		if (viaPlaylist) *viaPlaylist = p;
		return g_playlists[p].items[0] == target ? std::string() : g_playlists[p].items[0];
	}
	if (viaPlaylist) *viaPlaylist = -1;
	for (const Replacement& r : g_replacements)
		if (r.target == target) return r.cd;
	// An astral theme with none of its own: the one for all of them.
	if (target != kAllAstralKey)
		if (const Cd* c = FindCd(target))
			if (c->category == "Astral" && c->tableIndex >= 0)
				for (const Replacement& r : g_replacements)
					if (r.target == kAllAstralKey && r.cd != target) return r.cd;
	return "";
}

std::string LoadedInsteadOf(const std::string& target)
{
	const int index = TableIndexOf(target);
	if (index < 0) return "";
	auto it = g_loaded.find(index);
	const std::string held = it != g_loaded.end() ? it->second : HeldNow(index);
	return held == target ? std::string() : held;
}

std::vector<InPlace> CurrentReplacements()
{
	std::vector<InPlace> out;
	for (const auto& kv : g_applied)
	{
		const std::string target = KeyOfIndex(kv.first);
		if (target.empty()) continue;
		const std::string held = HeldNow(kv.first);
		if (held.empty() || held == target) continue;
		const Cd* t = FindCd(target);
		if (!t || t->path.empty()) continue;
		out.push_back({ target, held, FileNameOf(t->path) });
	}
	return out;
}

bool IsSceneSong(const std::string& ostKey)
{
	const Cd* cd = FindCd(ostKey);
	if (!cd || cd->mine || cd->shared || cd->tableIndex < 0) return false;
	// Bang's themes play by themselves in his Fu-Rin-Ka-Zan (over the match's song), even though
	// the music menu also offers them.
	if (ostKey.find("bangthem") != std::string::npos) return true;
	// A song the music menu offers is a match song: the decider's match song and rotation cover it.
	return cd->catalogIndex < 0;
}

std::string NextLoadInsteadOf(const std::string& target)
{
	const int index = TableIndexOf(target);
	if (index < 0) return "";
	const std::string held = HeldNow(index);
	return held == target ? std::string() : held;
}

bool HasConflict(const std::string& target)
{
	if (PlaylistFor(target) < 0) return false;
	for (const Replacement& r : g_replacements)
		if (r.target == target) return true;
	return false;
}

// ---- Playlists -----------------------------------------------------------------------------

const std::vector<Playlist>& Playlists() { return g_playlists; }

int AddPlaylist(const std::string& name)
{
	Playlist p;
	p.name = name;
	g_playlists.push_back(p);
	Changed();
	return (int)g_playlists.size() - 1;
}

void RemovePlaylist(int index)
{
	if (index < 0 || index >= (int)g_playlists.size() || g_playlists[index].autoKind) return;
	g_playlists.erase(g_playlists.begin() + index);
	if (g_everyMatch == index) g_everyMatch = -1;
	else if (g_everyMatch > index) --g_everyMatch;
	Changed();
}

int DuplicatePlaylist(int index)
{
	if (index < 0 || index >= (int)g_playlists.size()) return -1;
	Playlist copy = g_playlists[index];
	copy.autoKind = 0;
	copy.playsFor.clear();   // a game song is in one playlist's "plays in place of" at most
	const std::string base = (g_playlists[index].autoKind ? g_playlists[index].name : copy.name) + " (copy)";
	copy.name = base;
	for (int n = 2; n < 1000; ++n)
	{
		bool taken = false;
		for (const Playlist& p : g_playlists) taken = taken || p.name == copy.name;
		if (!taken) break;
		copy.name = base + " " + std::to_string(n);
	}
	InsertPlaylistAt(index + 1, copy);
	Changed();
	return index + 1;
}

int EveryMatchPlaylist() { return g_everyMatch; }

void SetEveryMatchPlaylist(int index)
{
	if (index >= (int)g_playlists.size()) return;
	g_everyMatch = index < 0 ? -1 : index;
	Changed();
}

void RenamePlaylist(int index, const std::string& name)
{
	if (index < 0 || index >= (int)g_playlists.size() || name.empty() || g_playlists[index].autoKind) return;
	g_playlists[index].name = name;
	g_saveDue = true;
}

void InsertItem(int playlist, int position, const std::string& cdKey)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size() || cdKey.empty() || g_playlists[playlist].autoKind || IsSystem(cdKey)) return;
	auto& items = g_playlists[playlist].items;
	if (position < 0 || position > (int)items.size()) position = (int)items.size();
	items.insert(items.begin() + position, cdKey);
	Changed();
}

void MoveItem(int playlist, int from, int to)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size()) return;   // ready-made ones too: their order is the user's
	auto& items = g_playlists[playlist].items;
	if (from < 0 || from >= (int)items.size()) return;
	const std::string k = items[from];
	items.erase(items.begin() + from);
	if (to > from) --to;
	if (to < 0 || to > (int)items.size()) to = (int)items.size();
	items.insert(items.begin() + to, k);
	Changed();
}

void MoveItems(int playlist, const std::vector<int>& positions, int to)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size()) return;
	auto& items = g_playlists[playlist].items;
	std::vector<int> sorted = positions;
	std::sort(sorted.begin(), sorted.end());
	sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
	std::vector<std::string> moving, rest;
	int at = (std::max)(0, (std::min)(to, (int)items.size()));
	int landing = at;
	for (int i = 0; i < (int)items.size(); ++i)
	{
		if (std::binary_search(sorted.begin(), sorted.end(), i)) { moving.push_back(items[i]); if (i < at) --landing; }
		else rest.push_back(items[i]);
	}
	if (moving.empty()) return;
	rest.insert(rest.begin() + (std::max)(0, (std::min)(landing, (int)rest.size())), moving.begin(), moving.end());
	items = rest;
	Changed();
}

void RemoveItems(int playlist, const std::vector<int>& positions)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size() || g_playlists[playlist].autoKind) return;
	auto& items = g_playlists[playlist].items;
	std::vector<int> sorted = positions;
	std::sort(sorted.begin(), sorted.end(), std::greater<int>());
	sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
	for (int i : sorted)
		if (i >= 0 && i < (int)items.size()) items.erase(items.begin() + i);
	Changed();
}

void RemoveItem(int playlist, int position)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size() || g_playlists[playlist].autoKind) return;
	auto& items = g_playlists[playlist].items;
	if (position < 0 || position >= (int)items.size()) return;
	items.erase(items.begin() + position);
	Changed();
}

void SetOrder(int playlist, Order order)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size()) return;
	g_playlists[playlist].order = order;
	Changed();
}

void SetAtEnd(int playlist, AtEnd atEnd)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size()) return;
	g_playlists[playlist].atEnd = atEnd;
	Changed();
}

void SetPlaysFor(int playlist, const std::string& ostKey, bool on)
{
	if (playlist < 0 || playlist >= (int)g_playlists.size() || ostKey.rfind("ost:", 0) != 0) return;
	for (Playlist& p : g_playlists)
		p.playsFor.erase(std::remove(p.playsFor.begin(), p.playsFor.end(), ostKey), p.playsFor.end());
	if (on)
		g_playlists[playlist].playsFor.push_back(ostKey);
	Changed();
}

int PlaylistFor(const std::string& ostKey)
{
	for (size_t i = 0; i < g_playlists.size(); ++i)
		for (const std::string& k : g_playlists[i].playsFor)
			if (k == ostKey) return (int)i;
	return -1;
}

namespace
{
	// What the Jukebox's own player plays for a CD. `raw` = one of the user's songs as the
	// file is (for the volume preview), not its converted copy.
	// The .pac the game's player loads for a CD (its converted copy for the user's songs).
	bool SourceFor(const std::string& key, JukeboxPlayer::Source& s, bool checkFile)
	{
		const Cd* cd = FindCd(key);
		if (!cd || !cd->exists) return false;
		s = JukeboxPlayer::Source();
		s.key = key;
		s.title = cd->title;
		if (key == kRebellionIIIKey)
		{
			if (!RebellionIII::Ready())
			{
				RebellionIII::Prepare();
				return false;
			}
			s.pacPath = GamePath("data/Sound/BGM/" + RebellionIII::PlayRelPathNoExt() + ".pac");
			return true;
		}
		if (!cd->mine)
		{
			// Its copy at its own volume once made, else the shipped file.
			s.pacPath = cd->tableIndex >= 0 ? BgmReplacementManager::GetInstance().TrackPlayPath(cd->tableIndex) : std::string();
			if (s.pacPath.empty()) s.pacPath = cd->path;
			return !s.pacPath.empty();
		}
		const int id = TrackIdOf(key);
		const char* converted = id >= 0 ? MusicManager::GetBgmFilename(id) : nullptr;
		if (!converted) return false;   // still converting
		s.pacPath = GamePath(std::string("data/Sound/BGM/") + converted + ".pac");
		return !checkFile || FileExists(s.pacPath);
	}
}

std::string PacPathOf(const std::string& cdKey, bool checkFile)
{
	JukeboxPlayer::Source s;
	return SourceFor(cdKey, s, checkFile) ? s.pacPath : std::string();
}

bool PlayPlaylist(int index)
{
	MusicShare::NoteOwnChoice();
	if (index < 0 || index >= (int)g_playlists.size()) return false;
	MusicManager& mm = GetMusicManager();
	const Playlist& p = g_playlists[index];
	g_playingPlaylist = index;
	if (mm.IsInMatch())
	{
		const MusicManager::PlayList list = ToPlayList(p);
		if (list.ids.empty()) return false;
		return mm.PlayPlayListNow(list);
	}
	std::vector<JukeboxPlayer::Source> queue;
	for (const std::string& key : p.items)
	{
		JukeboxPlayer::Source s;
		if (SourceFor(key, s)) queue.push_back(s);
	}
	if (queue.empty()) return false;
	const JukeboxPlayer::Order order = p.order == Order::Shuffle ? JukeboxPlayer::Order::Shuffle : JukeboxPlayer::Order::InOrder;
	const bool loop = p.atEnd == AtEnd::Loop;
	// The first CD picked now (a shuffled one too), so that someone listening along can be
	// made ready for it and both start it together, like a single CD (the plan does the rest).
	static std::mt19937 rng(GetTickCount() ^ 0x5bd1e995u);
	const int start = order == JukeboxPlayer::Order::Shuffle ? (int)(rng() % queue.size()) : 0;
	if (MusicShare::DeferPlay(queue[start].key, [queue, start, order, loop]() { JukeboxPlayer::Play(queue, start, order, loop); }))
		return true;
	JukeboxPlayer::Play(queue, start, order, loop);
	return true;
}

bool PlayCd(const std::string& cdKey)
{
	MusicShare::NoteOwnChoice();
	if (cdKey == kRandomKey)
	{
		// One of the music menu's songs, picked now.
		const Cd* pick = RandomFrom(RandomPool(-1, ""));
		return pick && PlayCd(pick->key);
	}
	// Online, picking the music with someone listening along: it starts on both sides together
	// once they are ready (the song before it plays on meanwhile).
	if (CanPlay(cdKey) && MusicShare::DeferPlay(cdKey, [cdKey]() { PlayCdNow(cdKey); }))
		return true;
	return PlayCdNow(cdKey);
}

bool PlayCdNow(const std::string& cdKey)
{
	MusicManager& mm = GetMusicManager();
	g_playingPlaylist = -1;
	if (mm.IsInMatch())
	{
		const int id = TrackIdOf(cdKey);
		if (id < 0) return false;
		return mm.PlayTrack(id, true, "jukebox window");
	}
	JukeboxPlayer::Source s;
	if (!SourceFor(cdKey, s)) return false;
	JukeboxPlayer::Play({ s }, 0, JukeboxPlayer::Order::InOrder, true);
	return true;
}

bool CanPlay(const std::string& cdKey)
{
	if (cdKey == kRandomKey) return !RandomPool(-1, "").empty() && (GetMusicManager().IsInMatch() || JukeboxPlayer::Available());
	const Cd* cd = FindCd(cdKey);
	if (!cd || !cd->exists || IsSystem(cdKey)) return false;
	if (GetMusicManager().IsInMatch()) return TrackIdOf(cdKey) >= 0;
	JukeboxPlayer::Source s;
	return JukeboxPlayer::Available() && (cdKey == kRebellionIIIKey || (cd->mine ? TrackIdOf(cdKey) >= 0 : !cd->path.empty()));
}

bool PlayerActive() { return JukeboxPlayer::IsActive(); }

int PlayingPlaylist()
{
	MusicManager& mm = GetMusicManager();
	int index = -1;
	if (PlayerActive())
		index = g_playingPlaylist;
	else if (mm.IsInMatch())
	{
		if (mm.IsSongPlaylistActive())
		{
			// The playlist of the song the match started on, or the one a play button started.
			const std::string key = CdOfTrackId(mm.GetGameMusicId());
			index = g_playingPlaylist >= 0 ? g_playingPlaylist : PlaylistFor(key);
		}
		else if (g_everyMatch >= 0 && g_everyMatch < (int)g_playlists.size() && g_playlists[g_everyMatch].items.size() > 1)
			index = g_everyMatch;   // the rotation
	}
	if (index < 0 || index >= (int)g_playlists.size() || g_playlists[index].items.size() < 2)
		return -1;
	return index;
}
void PlayerNext() { MusicShare::NoteOwnChoice(); JukeboxPlayer::Next(); }

void Next()
{
	MusicShare::NoteOwnChoice();
	MusicManager& mm = GetMusicManager();
	// In a match the rotation is this side's own already (the owner's plan is only followed at a
	// song's end, and not after leaving); out of someone's party the player's queue is its own.
	if (mm.IsInMatch() || !MusicShare::LeftByChoice())
	{
		mm.PlayNextTrack();
		return;
	}
	// Left someone's party, in menus: the player may still hold the owner's plan (its upcoming
	// songs). This side's own music instead (Kam 12-29): its own playlist playing, else its
	// "Every match" playlist, else the screen's own song.
	if (g_playingPlaylist >= 0 && g_playingPlaylist < (int)g_playlists.size() && JukeboxPlayer::IsActive())
	{
		LOG(1, "[Jukebox] next (out of the party): playlist \"%s\" moves on\n", g_playlists[g_playingPlaylist].name.c_str());
		JukeboxPlayer::Next();
		return;
	}
	if (g_everyMatch >= 0 && g_everyMatch < (int)g_playlists.size() && !g_playlists[g_everyMatch].items.empty())
	{
		LOG(1, "[Jukebox] next (out of the party): this side's own playlist \"%s\"\n", g_playlists[g_everyMatch].name.c_str());
		if (PlayPlaylist(g_everyMatch)) return;
	}
	if (JukeboxPlayer::IsActive())
	{
		LOG(1, "[Jukebox] next (out of the party): the screen's own song\n");
		JukeboxPlayer::Stop();
		return;
	}
	LOG(1, "[Jukebox] next (out of the party): nothing of the Jukebox's plays here, the screen's own song stays\n");
}
void PlayerStop() { MusicShare::NoteOwnChoice(); JukeboxPlayer::Stop(); }


// ---- Folders -------------------------------------------------------------------------------

const std::vector<Folder>& Folders() { return g_folders; }

int AddFolder(const std::string& name)
{
	Folder f;
	f.name = name;
	g_folders.push_back(f);
	g_saveDue = true;
	return (int)g_folders.size() - 1;
}

void RenameFolder(int index, const std::string& name)
{
	if (index < 0 || index >= (int)g_folders.size() || name.empty()) return;
	g_folders[index].name = name;
	g_saveDue = true;
}

void RemoveFolder(int index)
{
	if (index < 0 || index >= (int)g_folders.size()) return;
	g_folders.erase(g_folders.begin() + index);
	g_saveDue = true;
}

void MoveToFolder(const std::string& cdKey, int folder)
{
	const bool shared = cdKey.rfind("shared:", 0) == 0;
	if (!IsMine(cdKey) && !shared) return;
	for (Folder& f : g_folders)
		f.cds.erase(std::remove(f.cds.begin(), f.cds.end(), cdKey), f.cds.end());
	if (folder >= 0 && folder < (int)g_folders.size())
		g_folders[folder].cds.push_back(cdKey);
	// A shared CD put with the user's songs (no folder) leaves "Shared with you" for good;
	// back in a folder it is simply in that folder.
	if (shared && folder < 0) g_sharedLoose.insert(cdKey);
	g_saveDue = true;
}

bool InSharedWithYou(const std::string& cdKey)
{
	return cdKey.rfind("shared:", 0) == 0 && FolderOf(cdKey) < 0 && !g_sharedLoose.count(cdKey);
}

int FolderOf(const std::string& cdKey)
{
	for (size_t i = 0; i < g_folders.size(); ++i)
		if (std::find(g_folders[i].cds.begin(), g_folders[i].cds.end(), cdKey) != g_folders[i].cds.end())
			return (int)i;
	return -1;
}

// ---- Pictures ------------------------------------------------------------------------------

namespace
{
	const char* const kArtDir = "BBCF_IM/JukeboxArt";

	std::string Resolve(const std::string& rel)
	{
		if (rel.empty()) return rel;
		const bool absolute = rel.size() > 1 && (rel[1] == ':' || (rel[0] == '\\' && rel[1] == '\\'));
		return absolute ? rel : GamePath(rel);
	}

	Art MakeArt(const CdArt::Design& design)
	{
		Art a;
		a.design = design;
		a.resolved = design;
		a.resolved.MapImages(Resolve);
		a.key = a.resolved.Serialize();
		return a;
	}

	// The image as the mod keeps it: copied into JukeboxArt under a name made from its contents
	// (the same picture twice is one file); its path relative to the game's folder. "" when it
	// cannot be read or is over 64 MB.
	std::string StoreImage(const std::string& imagePath)
	{
		if (imagePath.empty()) return std::string();
		// Already one of ours.
		const std::string dir = GamePath(kArtDir);
		if (imagePath.size() > dir.size() + 1 && SamePath(imagePath.substr(0, dir.size()), dir) && FileExists(imagePath))
		{
			std::string rel = std::string(kArtDir) + "/" + imagePath.substr(dir.size() + 1);
			std::replace(rel.begin() + strlen(kArtDir), rel.end(), '\\', '/');
			return rel;
		}
		std::ifstream in(W(imagePath), std::ios::binary);
		if (!in)
			return std::string();
		std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		if (bytes.empty() || bytes.size() > 64u * 1024 * 1024)
			return std::string();
		unsigned long long hash = 1469598103934665603ull;
		for (char ch : bytes) { hash ^= (unsigned char)ch; hash *= 1099511628211ull; }
		const size_t dot = imagePath.find_last_of('.');
		std::string ext = dot == std::string::npos ? std::string() : Lower(imagePath.substr(dot));
		if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp") ext = ".img";
		char name[40];
		sprintf_s(name, "%016llx", hash);
		const std::string rel = std::string(kArtDir) + "/" + name + ext;
		CreateDirectoryW(W(GamePath(kArtDir)).c_str(), nullptr);
		const std::string dst = GamePath(rel);
		if (!FileExists(dst) && !CopyFileW(W(imagePath).c_str(), W(dst).c_str(), TRUE))
			return std::string();
		return rel;
	}
}

bool HasArt(const std::string& cdKey)
{
	return g_arts.count(cdKey) != 0;
}

bool ArtOf(const std::string& cdKey, CdArt::Design& out)
{
	auto it = g_arts.find(cdKey);
	if (it == g_arts.end()) return false;
	out = it->second.resolved;
	return true;
}

bool SetArt(const std::string& cdKey, const CdArt::Design& design)
{
	// Every image copied into JukeboxArt (the same file once, however many layers use it).
	CdArt::Design d = design;
	std::map<std::string, std::string> stored;
	bool failed = false;
	d.MapImages([&](const std::string& path) {
		auto it = stored.find(path);
		if (it != stored.end()) return it->second;
		const std::string rel = StoreImage(path);
		if (rel.empty()) failed = true;
		return stored[path] = rel;
	});
	if (failed) return false;
	g_arts[cdKey] = MakeArt(d);
	CdArt::Prebuild(g_arts[cdKey].resolved);
	g_saveDue = true;
	return true;
}

void ClearPicture(const std::string& cdKey)
{
	g_arts.erase(cdKey);
	g_saveDue = true;
}

bool DrawArt(ImDrawList* draw, const std::string& cdKey, const ImVec2& min, const ImVec2& max)
{
	auto it = g_arts.find(cdKey);
	return it != g_arts.end() && CdArt::Draw(draw, it->second.resolved, it->second.key, cdKey, min, max);
}

// ---- Window state, update, reset -----------------------------------------------------------

UiState& Ui() { return g_ui; }
void SaveSoon() { g_saveDue = true; }

namespace { void RegisterTestCommands(); }

void Update()
{
	if (!g_initialized)
	{
		Initialize();
		if (!g_initialized)
			return;
	}
	MusicManager& mm = GetMusicManager();
	mm.PollCustomMusicDiscovery();
	OverlayProfile::Mark("Jukebox:Discovery");
	// An import or export finishes here too, not only while the Jukebox window is open.
	FileBusy();
	mm.PollPlaylistJobs();   // an old playlist file (its job is otherwise polled only in a match)
	OverlayProfile::Mark("Jukebox:FileBusy+Playlists");
	// Music sharing online; songs received join the shelf.
	MusicShare::Update();
	OverlayProfile::Mark("MusicShare::Update");
	RegisterTestCommands();   // after MusicShare's: "jukebox.everymatch" is redefined here
	// The coming match's first song, for the game's match loader (after music sharing's update:
	// the decider's opening song as last heard of).
	mm.PublishMatchOpener();
	OverlayProfile::Mark("Jukebox:Opener+Tests");
	{
		static int s_shared = -1;
		if (MusicShare::Revision() != s_shared)
		{
			s_shared = MusicShare::Revision();
			RebuildCds();
		}
	}
	// The Jukebox's own player: a match brings the game's music engine back in charge (a
	// volume preview may keep playing over it).
	JukeboxPlayer::Update();
	// A play button's playlist belongs to the screen it was pressed on.
	static bool s_wasInMatch = false;
	if (mm.IsInMatch() != s_wasInMatch)
	{
		s_wasInMatch = mm.IsInMatch();
		g_playingPlaylist = -1;
		// A match loaded its song: a random pick for it was used.
		if (s_wasInMatch)
		{
			const int index = TableIndexOf(KeyForTrackId(mm.GetGameMusicId()));
			if (index >= 0) NoteUse(index);
		}
	}
	// A screen loaded its own song: a random pick for it was used.
	{
		static unsigned s_serial = 0;
		const unsigned serial = JukeboxPlayer::ScreenSongSerial();
		if (serial != s_serial)
		{
			s_serial = serial;
			const int index = TableIndexOf("ost:" + JukeboxPlayer::ScreenSongCue());
			if (index >= 0) NoteUse(index);
		}
	}
	// Character select's resident song started again (a new visit). It was loaded once, at boot:
	// a roll in its place is played over it (a new pick each visit), and so is a replacement made
	// or changed since boot (RefreshScreenSong compares with what the resident song holds).
	{
		static unsigned s_resident = 0;
		const unsigned resident = JukeboxPlayer::ResidentSongSerial();
		if (resident != s_resident)
		{
			s_resident = resident;
			const int index = TableIndexOf("ost:" + JukeboxPlayer::ScreenSongCue());
			if (index >= 0 && g_rolls.count(index))
				JukeboxPlayer::RefreshScreenSong(true);
			else
				JukeboxPlayer::RefreshScreenSong(false);
		}
	}
	PollRolls();
	UpdateVolumeLive();
	if (g_migrationWaiting)
	{
		if (mm.IsCustomMusicLoading() || !mm.HasStartedCustomMusicDiscovery())
			return;
		g_migrationWaiting = false;
		Migrate();
		BgmReplacementManager::GetInstance().Restamp();   // this build's from now on (no "edited by an older build")
		EnsureAutoPlaylists();
		ApplySongPaths();
		RebuildCds();
		g_dirty = true;
	}
	// A song finished converting (it has an id now), or the replacements changed.
	const int customCount = mm.GetCustomTrackCount();
	const unsigned int replacements = BgmReplacementManager::GetInstance().GetActiveSignature();
	if (customCount != g_lastCustomCount || replacements != g_lastReplacementSignature)
	{
		const bool replacementsChanged = replacements != g_lastReplacementSignature;
		g_lastCustomCount = customCount;
		g_lastReplacementSignature = replacements;
		RebuildCds();
		g_dirty = true;
		// A replacement for the song on screen now plays at once (it used to wait for the
		// screen's next visit).
		// A roll's own next pick (built after a use) is for the next load, not this one.
		if (replacementsChanged)
		{
			auto roll = g_rolls.find(TableIndexOf("ost:" + JukeboxPlayer::ScreenSongCue()));
			if (roll == g_rolls.end() || roll->second.fresh)
				JukeboxPlayer::RefreshScreenSong();
		}
	}
	if (g_dirty)
	{
		g_dirty = false;
		ApplyReplacements();
		ApplyPlayLists();
	}
	if (g_saveDue)
	{
		g_saveDue = false;
		Save();
	}
}

void ResetAll()
{
	g_playlists.clear();
	g_everyMatch = -1;
	EnsureAutoPlaylists();
	g_replacements.clear();
	RebuildCds();
	Changed();
}

void AddFromOldFile(bool playlistFile)
{
	// An old music replacement file: its replacements, now in the engine, become rows.
	const int replacements = AdoptEngineReplacements(false);
	int songs = 0;
	if (playlistFile)
	{
		// An old playlist file: the songs it ticked become a playlist of its own.
		const MusicManager::ImportedPlaylist& in = GetMusicManager().LastImportedPlaylist();
		Playlist p;
		p.name = in.name.empty() ? "Imported playlist" : in.name;
		p.order = in.shuffle ? Order::Shuffle : Order::InOrder;
		for (int id : in.trackIds)
		{
			const std::string key = KeyForTrackId(id);
			if (!key.empty() && std::find(p.items.begin(), p.items.end(), key) == p.items.end()) p.items.push_back(key);
		}
		for (const std::string& key : in.ostKeys)
			if (std::find(p.items.begin(), p.items.end(), key) == p.items.end()) p.items.push_back(key);
		for (const std::string& file : in.songFiles)
		{
			const std::string key = "song:" + file;
			if (std::find(p.items.begin(), p.items.end(), key) == p.items.end()) p.items.push_back(key);
		}
		songs = (int)p.items.size();
		if (!p.items.empty()) g_playlists.push_back(p);
	}
	LOG(1, "[Jukebox] old file added: %d replacement(s), a playlist of %d CD(s)\n", replacements, songs);
	EnsureAutoPlaylists();
	ApplySongPaths();
	RebuildCds();
	Changed();
}

void RebuildFromEngines()
{
	g_hadV1 = false;
	g_playlists.clear();
	Migrate();
	EnsureAutoPlaylists();
	ApplySongPaths();
	RebuildCds();
	Changed();
}

bool Busy(std::string* status, float* fraction)
{
	MusicManager& mm = GetMusicManager();
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	if (mm.IsCustomMusicLoading())
	{
		if (status) *status = mm.GetCustomMusicStatus();
		if (fraction) *fraction = mm.GetCustomMusicProgress();
		return true;
	}
	if (brm.IsBusy())
	{
		int done = 0, total = 0;
		brm.GetBatchCounts(done, total);
		if (status)
		{
			char text[96];
			sprintf_s(text, "Converting songs: %d of %d", done, total);
			*status = text;
		}
		if (fraction) *fraction = brm.GetBatchProgress();
		return true;
	}
	return false;
}

// ---- Files -----------------------------------------------------------------------------------

const char* const kFileExtension = "bbcfim-jukebox";

namespace
{
	const char* const kFileKind = "Improvement Mod Jukebox file";
	// Never destroyed: a job still running at exit must not make the exit wait for it.
	std::future<MusicPackage::WriteResult>& g_exportJob = *new std::future<MusicPackage::WriteResult>();
	std::shared_ptr<MusicPackage::Progress> g_fileProgress;
	std::string g_fileMessage;
	bool g_fileMessageOk = true, g_hasFileMessage = false;

	bool AllowedExt(const std::string& name, bool picture)
	{
		const size_t dot = name.find_last_of('.');
		if (dot == std::string::npos) return false;
		const std::string ext = Lower(name.substr(dot + 1));
		if (picture) return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp";
		return AudioDecode::IsSupportedExtension(ext);
	}

	bool ImportWorking();

	void SetFileMessage(const std::string& m, bool ok)
	{
		LOG(1, "[Jukebox] file: %s\n", m.c_str());
		g_fileMessage = m;
		g_fileMessageOk = ok;
		g_hasFileMessage = true;
	}
}

namespace
{
	long long SizeOfFile(const std::string& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA fa = {};
		if (!GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &fa)) return -1;
		return ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
	}

	bool SameContent(const std::string& a, const std::string& b)
	{
		std::ifstream fa(utf8_to_utf16(a), std::ios::binary), fb(utf8_to_utf16(b), std::ios::binary);
		if (!fa || !fb) return false;
		std::vector<char> ba(1 << 16), bb(1 << 16);
		for (;;)
		{
			fa.read(ba.data(), ba.size());
			fb.read(bb.data(), bb.size());
			const std::streamsize na = fa.gcount(), nb = fb.gcount();
			if (na != nb || memcmp(ba.data(), bb.data(), (size_t)na) != 0) return false;
			if (na == 0) return true;
		}
	}
}

bool Export(const std::string& path, FileScope scope, int playlist, const std::string& cdKey)
{
	if (g_exportJob.valid() || ImportWorking()) return false;
	MusicPackage::Manifest m;
	std::vector<MusicPackage::SongFile> files;
	std::map<std::string, std::string> refOf;   // cd key -> its reference in the file
	std::map<long long, std::vector<std::pair<std::string, std::string>>> bySize;   // size -> (path, ref) already in
	int songs = 0, pictures = 0;
	auto ref = [&](const std::string& key) -> std::string {
		if (key.rfind("ost:", 0) == 0) return key;
		if (key.rfind("file:", 0) == 0 && IsRebellionIIIFile(key.substr(5))) return "ost:RebellionIII";
		auto it = refOf.find(key);
		if (it != refOf.end()) return it->second;
		const std::string p = PathOfKey(key);
		if (p.empty() || !FileExists(p)) return std::string();
		// The same song under another name (added twice): one copy in the file.
		const long long size = SizeOfFile(p);
		for (const auto& other : bySize[size])
			if (SameContent(p, other.first))
				return refOf[key] = other.second;
		const std::string n = std::to_string(songs++);
		m.Add("Songs", n, FileNameOf(p));
		const std::string archive = MusicPackage::ArchiveNameFor(std::atoi(n.c_str()), p);
		m.Add("SongFiles", n, archive);
		files.push_back({ p, archive });
		refOf[key] = "pkg:" + n;
		bySize[size].push_back({ p, "pkg:" + n });
		return "pkg:" + n;
	};
	// The reference a CD already has in the file, itself or as the same song under another name
	// (its picture, name and volume follow it); "" when the file does not hold it.
	auto refFor = [&](const std::string& key) -> std::string {
		if (key.rfind("ost:", 0) == 0) return key;
		auto it = refOf.find(key);
		if (it != refOf.end()) return it->second;
		const std::string p = PathOfKey(key);
		if (p.empty() || !FileExists(p)) return std::string();
		auto same = bySize.find(SizeOfFile(p));
		if (same != bySize.end())
			for (const auto& other : same->second)
				if (SameContent(p, other.first)) return other.second;
		return std::string();
	};
	auto refList = [&](const std::vector<std::string>& keys) {
		std::vector<std::string> out;
		for (const std::string& k : keys) { const std::string r = ref(k); if (!r.empty()) out.push_back(r); }
		return Join(out, '|');
	};
	auto addPlaylist = [&](int index, int n, bool every) {
		const Playlist& p = g_playlists[index];
		const std::string sec = "Playlist." + std::to_string(n);
		m.Add(sec, "Name", p.name);
		m.Add(sec, "Items", refList(p.items));
		m.Add(sec, "PlaysFor", Join(p.playsFor, '|'));
		m.Add(sec, "Order", p.order == Order::Shuffle ? "shuffle" : "inorder");
		m.Add(sec, "AtEnd", p.atEnd == AtEnd::Stop ? "repeatlast" : "loop");
		if (every) m.Add(sec, "EveryMatch", "1");
		if (p.autoKind) m.Add(sec, "Auto", std::to_string(p.autoKind));   // a ready-made one (All tracks...)
	};
	std::string name;
	if (scope == FileScope::Playlist)
	{
		if (playlist < 0 || playlist >= (int)g_playlists.size()) return false;
		addPlaylist(playlist, 0, playlist == g_everyMatch);
		name = g_playlists[playlist].name;
	}
	if (scope == FileScope::Replacements || scope == FileScope::Jukebox)
		for (size_t i = 0; i < g_replacements.size(); ++i)
		{
			const std::string r = ref(g_replacements[i].cd);
			if (!r.empty()) m.Add("Replacements", std::to_string(i), g_replacements[i].target + "|" + r);
		}
	if (scope == FileScope::Jukebox)
	{
		for (size_t i = 0; i < g_playlists.size(); ++i)
			addPlaylist((int)i, (int)i, (int)i == g_everyMatch);
		for (const Folder& f : g_folders)
			m.Add("Folders", f.name, refList(f.cds));
		// Every song of the user's, in a playlist or not (a whole Jukebox is the whole library).
		for (const Cd& c : g_cds)
			if (c.mine && !c.shared && c.exists) ref(c.key);
		name = "Jukebox";
	}
	if (scope == FileScope::Replacements) name = "Replacements";
	if (scope == FileScope::Folder)
	{
		if (playlist < 0 || playlist >= (int)g_folders.size()) return false;
		m.Add("Folders", g_folders[playlist].name, refList(g_folders[playlist].cds));
		name = g_folders[playlist].name;
	}
	if (scope == FileScope::Cd)
	{
		if (cdKey.empty()) return false;
		if (cdKey.rfind("ost:", 0) == 0)
		{
			// A game song: what replaces it (and its own picture and name, below).
			for (size_t i = 0; i < g_replacements.size(); ++i)
				if (g_replacements[i].target == cdKey)
				{
					const std::string r = ref(g_replacements[i].cd);
					if (!r.empty()) m.Add("Replacements", std::to_string(i), g_replacements[i].target + "|" + r);
				}
			m.Add("Cds", "0", cdKey);
		}
		else
		{
			const std::string r = ref(cdKey);
			if (r.empty()) return false;
			m.Add("Cds", "0", r);
		}
		name = cdKey;
		for (const Cd& c : g_cds)
			if (c.key == cdKey) { name = c.title; break; }
	}
	// Pictures of every CD in the file (the game's songs too).
	std::set<std::string> osts;
	for (const auto& kv : m.sections)
		if (kv.first == "Replacements" || kv.first == "Cds" || kv.first.rfind("Playlist.", 0) == 0)
			for (const auto& line : kv.second)
				for (const std::string& part : Split(line.second, '|'))
					if (part.rfind("ost:", 0) == 0) osts.insert(part);
	auto inFile = [&](const std::string& key) -> std::string {
		if (key.rfind("ost:", 0) == 0) return osts.count(key) ? key : std::string();
		return refFor(key);
	};
	// Each image once (two CDs can share one); Art holds the whole picture with its images named
	// by where they are in the file, Pictures the main image the way builds before 9.0 read it.
	std::set<std::string> pictured;
	std::map<std::string, std::string> archiveOf;   // full path -> archive name
	auto pack = [&](const std::string& rel) -> std::string {
		const std::string p = Resolve(rel);
		if (p.empty() || !FileExists(p)) return std::string();
		auto it = archiveOf.find(p);
		if (it != archiveOf.end()) return it->second;
		const size_t dot = p.find_last_of('.');
		const std::string archive = "pictures/" + std::to_string(pictures++) + (dot == std::string::npos ? std::string() : Lower(p.substr(dot)));
		files.push_back({ p, archive });
		return archiveOf[p] = archive;
	};
	for (const auto& kv : g_arts)
	{
		const std::string r = inFile(kv.first);
		if (r.empty() || !pictured.insert(r).second) continue;
		CdArt::Design d = kv.second.design;
		d.MapImages(pack);   // every image the layers use, each once in the file
		if (const CdArt::Layer* main = d.mode == CdArt::Mode_Custom ? d.MainImage() : nullptr)
		{
			char fit[64];
			_snprintf_s(fit, _TRUNCATE, "|%.3f|%.3f|%.3f", (std::max)(1.0f, std::fabs(main->t.sx)), main->t.x, main->t.y);
			m.Add("Pictures", r, main->image + fit);
		}
		m.Add("Art", r, d.Serialize());
	}
	// Each CD's own volume (the user's songs and the game's), when it is not 0 dB.
	std::set<std::string> leveled;
	for (const Cd& c : g_cds)
	{
		if (c.shared || !HasVolume(c.key)) continue;
		const float db = SongVolumeDb(c.key);
		if (db == 0.0f) continue;
		const std::string r = refFor(c.key);
		if (r.empty() || !leveled.insert(r).second) continue;
		char v[32];
		_snprintf_s(v, _TRUNCATE, "%.2f", db);
		m.Add("Volumes", r, v);
	}
	// The names the user gave the CDs in the file (the game's songs too).
	std::set<std::string> named;
	for (const auto& kv : g_titles)
	{
		const std::string r = inFile(kv.first);
		if (!r.empty() && named.insert(r).second) m.Add("Titles", r, kv.second);
	}
	m.Add("Package", "Kind", kFileKind);
	m.Add("Package", "Format", "1");
	m.Add("Package", "Scope", scope == FileScope::Playlist ? "playlist" : scope == FileScope::Replacements ? "replacements"
		: scope == FileScope::Cd ? "cd" : scope == FileScope::Folder ? "folder" : "jukebox");
	m.Add("Package", "Name", name);
	g_fileProgress = std::make_shared<MusicPackage::Progress>();
	g_exportJob = MusicPackage::WriteAsync(path, m, files, kFileKind, g_fileProgress);
	return true;
}

// ---- Importing a Jukebox file: read, choose, apply (2026-12-18) ----------------------------------

namespace
{
	const char* const kBackupDir = "BBCF_IM/JukeboxBackups";
	// Outside JukeboxArt: StoreImage takes any file inside it as one of its own (kept, not copied).
	const char* const kIncomingArtDir = "BBCF_IM/JukeboxImport";
	const int kBackupsKept = 10;

	// One of the user's songs, as the reading worker sees it (a copy: the worker never touches the library).
	struct LibSong { std::string key, path; long long size = -1; };
	struct ReadOutcome
	{
		MusicPackage::InspectResult inspect;
		std::map<std::string, std::string> have;   // archive name -> the user's CD with the same content
	};

	struct ImportJob
	{
		ImportStage stage = ImportStage::None;
		ImportPlan plan;
		MusicPackage::Manifest manifest;
		std::shared_ptr<MusicPackage::Progress> progress;
		std::future<ReadOutcome> reading;
		std::future<MusicPackage::ExtractResult> extracting;
		std::string error;
		int revision = 0;
		ImportReport report;
		bool autoApply = false;   // tests: apply the default choices as soon as the file is read
		int oldFormat = 0;        // 1 an old replacement file, 2 an old playlist file (read into the same plan)
		DWORD appliedTick = 0;    // when "Import" was pressed
	};
	// Never destroyed: a worker still running at exit must not make the exit wait for it.
	ImportJob& g_import = *new ImportJob();

	// The conversion after an import, watched from the main thread (MusicManager's scan reports
	// the file it is on; a step that takes long is a real conversion, a quick one a cached song).
	struct ConvertWatch
	{
		bool on = false, finished = false;
		std::vector<std::pair<std::string, std::string>> fresh;   // CD key, name: this import's new songs
		int lastIndex = -1;
		DWORD lastChange = 0, idleSince = 0;
		int slow = 0;             // conversions timed so far
		double slowSecs = 0.0;
		std::string current;
	};
	ConvertWatch g_watch;

	// The old (8.x) files, by the kind their manifest names (BgmReplacementManager's kPackKind,
	// MusicManager's kPlaylistKind).
	const char* const kOldPackKind = "music replacement pack";
	const char* const kOldPlaylistKind = "jukebox playlist";
	const char* const kOldPlaylistSetupPrefix = "Music";   // where an old playlist keeps its replacements

	int OldFormatOf(const std::string& path)
	{
		const size_t dot = path.find_last_of('.');
		const std::string ext = dot == std::string::npos ? std::string() : Lower(path.substr(dot + 1));
		return ext == MusicPackage::kReplacementExtension ? 1 : ext == MusicPackage::kPlaylistExtension ? 2 : 0;
	}

	// The worker: the file's manifest and songs' fingerprints, then the user's songs of the same
	// sizes fingerprinted too (a song of a different size cannot be the same file).
	ReadOutcome ReadNow(const std::string& path, int oldFormat, const std::vector<LibSong>& lib, std::shared_ptr<MusicPackage::Progress> progress)
	{
		ReadOutcome out;
		const char* kind = oldFormat == 1 ? kOldPackKind : oldFormat == 2 ? kOldPlaylistKind : kFileKind;
		out.inspect = MusicPackage::Inspect(path, kind, [oldFormat](const MusicPackage::Manifest& m) {
			std::vector<std::string> names;
			if (oldFormat)
			{
				// An old file names its songs by number; their place in it comes from the number.
				auto add = [&](const std::string& section) {
					for (const auto& kv : m.Section(section))
						names.push_back(MusicPackage::ArchiveNameFor(std::atoi(kv.first.c_str()), kv.second));
				};
				add("Songs");
				if (oldFormat == 2) add(std::string(kOldPlaylistSetupPrefix) + "Songs");
				return names;
			}
			for (const auto& kv : m.Section("Songs"))
			{
				const std::string archive = m.Get("SongFiles", kv.first);
				if (archive.rfind("songs/", 0) == 0) names.push_back(archive);
			}
			return names;
		}, progress);
		if (!out.inspect.ok) return out;
		std::map<std::string, MusicPackage::Print> prints;   // the user's file -> its fingerprint
		std::set<std::string> unreadable;
		for (const auto& kv : out.inspect.entries)
		{
			if (!kv.second.printed) continue;
			for (const LibSong& l : lib)
			{
				if (l.size != kv.second.size || unreadable.count(l.path)) continue;
				auto it = prints.find(l.path);
				if (it == prints.end())
				{
					if (progress) progress->SetCurrent(FileNameOf(l.path));
					MusicPackage::Print p;
					if (!MusicPackage::PrintOfFile(l.path, p)) { unreadable.insert(l.path); continue; }
					it = prints.emplace(l.path, p).first;
				}
				if (it->second == kv.second.print) { out.have[kv.first] = l.key; break; }
			}
		}
		return out;
	}

	bool ImportWorking() { return g_import.stage == ImportStage::Reading || g_import.stage == ImportStage::Applying; }

	std::string NameKey(const std::string& s) { return Lower(s); }

	// A reference in the file -> a CD key, while choosing: the user's own copy, "new:<n>" for a
	// song that would be brought in, "" for one left out.
	std::string PreviewKey(const ImportPlan& plan, const std::string& ref)
	{
		if (ref.rfind("ost:", 0) == 0) return ref;
		for (const ImportSong& s : plan.songs)
			if (s.ref == ref)
			{
				if (!s.have.empty()) return s.have;
				if (s.sameName && s.choice != ImportChoice::KeepBoth) return s.own;   // in place of the user's, or the user's itself
				return (s.take && !s.bad) ? "new:" + ref.substr(4) : std::string();
			}
		return std::string();
	}

	std::vector<std::string> MapAll(const std::vector<std::string>& refs, const std::function<std::string(const std::string&)>& keyOf)
	{
		std::vector<std::string> out;
		for (const std::string& r : refs) { const std::string k = keyOf(r); if (!k.empty()) out.push_back(k); }
		return out;
	}

	bool SameSet(std::vector<std::string> a, std::vector<std::string> b)
	{
		std::sort(a.begin(), a.end());
		std::sort(b.begin(), b.end());
		return a == b;
	}

	// A ready-made playlist holds every CD of its kind, so two match when the CDs they share are
	// in the same order (the rest join at the end on their own).
	bool SameAutoOrder(const std::vector<std::string>& mine, const std::vector<std::string>& theirs)
	{
		const std::set<std::string> t(theirs.begin(), theirs.end());
		std::vector<std::string> common;
		for (const std::string& k : mine) if (t.count(k)) common.push_back(k);
		std::vector<std::string> theirsHere;
		const std::set<std::string> m(mine.begin(), mine.end());
		for (const std::string& k : theirs) if (m.count(k)) theirsHere.push_back(k);
		return common == theirsHere;
	}

	// What each item meets in the user's Jukebox, from the file's references as they map now.
	void FindConflicts(ImportPlan& plan)
	{
		auto keyOf = [&](const std::string& r) { return PreviewKey(plan, r); };
		for (ImportItem& it : plan.playlists)
		{
			it.own = -1; it.same = false; it.sameName = false;
			const std::vector<std::string> items = MapAll(it.items, keyOf);
			if (it.autoKind)
			{
				for (size_t i = 0; i < g_playlists.size(); ++i)
					if (g_playlists[i].autoKind == it.autoKind) { it.own = (int)i; break; }
				if (it.own >= 0)
				{
					const Playlist& o = g_playlists[it.own];
					it.sameName = true;
					it.same = SameAutoOrder(o.items, items) && o.order == it.order && o.atEnd == it.atEnd && SameSet(o.playsFor, it.playsFor);
				}
				continue;
			}
			for (size_t i = 0; i < g_playlists.size() && it.own < 0; ++i)
				if (!g_playlists[i].autoKind && NameKey(g_playlists[i].name) == NameKey(it.name)) { it.own = (int)i; it.sameName = true; }
			for (size_t i = 0; i < g_playlists.size() && it.own < 0; ++i)
				if (!g_playlists[i].autoKind && !items.empty() && g_playlists[i].items == items) it.own = (int)i;
			if (it.own >= 0)
			{
				const Playlist& o = g_playlists[it.own];
				it.same = o.name == it.name && o.items == items && o.order == it.order && o.atEnd == it.atEnd && SameSet(o.playsFor, it.playsFor);
			}
		}
		for (ImportItem& it : plan.replacements)
		{
			it.own = -1; it.same = false;
			const std::string cd = keyOf(it.cd);
			for (const Replacement& r : g_replacements)
				if (r.target == it.name) { it.own = 1; it.same = r.cd == cd; }
		}
		for (ImportItem& it : plan.folders)
		{
			it.own = -1; it.same = false; it.sameName = false;
			for (size_t i = 0; i < g_folders.size(); ++i)
				if (NameKey(g_folders[i].name) == NameKey(it.name)) { it.own = (int)i; it.sameName = true; break; }
			if (it.own >= 0)
			{
				// Merging would add nothing: each of its CDs is in that folder already (or, being
				// the user's, sorted into another of their folders, where it stays).
				bool all = true;
				for (const std::string& k : MapAll(it.items, keyOf))
				{
					bool sorted = false;
					for (const Folder& f : g_folders) sorted = sorted || std::find(f.cds.begin(), f.cds.end(), k) != f.cds.end();
					all = all && sorted;
				}
				it.same = all;
			}
		}
	}

	void DefaultChoices(ImportPlan& plan)
	{
		for (ImportItem& it : plan.playlists)
		{
			if (it.autoKind) it.choice = it.own < 0 || it.same ? ImportChoice::Skip : ImportChoice::Replace;
			else if (plan.replaceMine || it.own < 0) it.choice = ImportChoice::Add;
			else it.choice = it.same ? ImportChoice::Skip : ImportChoice::KeepBoth;
		}
		for (ImportItem& it : plan.replacements)
			it.choice = plan.replaceMine || it.own < 0 ? ImportChoice::Add : it.same ? ImportChoice::Skip : ImportChoice::Replace;
		for (ImportItem& it : plan.folders)
			it.choice = plan.replaceMine || it.own < 0 ? ImportChoice::Add : it.same ? ImportChoice::Skip : ImportChoice::Merge;
		bool fileHasEvery = false;
		for (const ImportItem& it : plan.playlists) fileHasEvery = fileHasEvery || it.everyMatch;
		plan.everyMatch = fileHasEvery && (plan.replaceMine || g_everyMatch < 0);
		plan.theirLooks = plan.replaceMine;
	}

	// The Jukebox's lists, as an import changes them: the real ones, or copies for the preview.
	struct SimState
	{
		std::vector<Playlist> playlists;
		std::vector<Replacement> replacements;
		std::vector<Folder> folders;
		int everyMatch = -1;
		std::vector<std::string> playlistTags, folderTags;   // per playlist / folder: what the import did to it
		std::map<std::string, std::string> replacementTags;  // target -> what the import did
	};

	std::string FreeListName(const std::vector<Playlist>& lists, const std::string& name)
	{
		for (int n = 2; n < 1000; ++n)
		{
			const std::string candidate = name + " (" + std::to_string(n) + ")";
			bool taken = false;
			for (const Playlist& p : lists) taken = taken || NameKey(p.name) == NameKey(candidate);
			if (!taken) return candidate;
		}
		return name + " (2)";
	}

	std::string FreeFolderName(const std::vector<Folder>& folders, const std::string& name)
	{
		for (int n = 2; n < 1000; ++n)
		{
			const std::string candidate = name + " (" + std::to_string(n) + ")";
			bool taken = false;
			for (const Folder& f : folders) taken = taken || NameKey(f.name) == NameKey(candidate);
			if (!taken) return candidate;
		}
		return name + " (2)";
	}

	// The choices made, applied to `st` (one routine for the preview and the real thing, so the
	// preview shows exactly what happens). Counts and lines go to `rep`.
	void Simulate(SimState& st, const ImportPlan& plan, const std::function<std::string(const std::string&)>& keyOf, ImportReport& rep)
	{
		st.playlistTags.assign(st.playlists.size(), std::string());
		st.folderTags.assign(st.folders.size(), std::string());
		auto line = [&](int kind, const std::string& text, const std::string& tag, const std::string& sub) {
			ImportPreviewRow r;
			r.kind = kind; r.text = text; r.tag = tag; r.sub = sub;
			rep.lines.push_back(r);
		};
		if (plan.replaceMine)
		{
			// Yours cleared first; the ready-made playlists stay (they are the shelf's).
			std::vector<Playlist> keep;
			for (const Playlist& p : st.playlists)
				if (p.autoKind) keep.push_back(p);
			st.playlists = keep;
			st.playlistTags.assign(st.playlists.size(), std::string());
			st.replacements.clear();
			st.folders.clear();
			st.folderTags.clear();
			st.everyMatch = -1;
		}
		auto mapped = [&](const ImportItem& it) { return MapAll(it.items, keyOf); };
		// ---- playlists
		for (const ImportItem& it : plan.playlists)
		{
			int own = -1;
			if (it.autoKind)
			{
				for (size_t i = 0; i < st.playlists.size(); ++i)
					if (st.playlists[i].autoKind == it.autoKind) { own = (int)i; break; }
			}
			else if (!plan.replaceMine)
				own = it.own;
			Playlist p;
			p.name = it.name;
			p.items = mapped(it);
			p.playsFor = it.playsFor;
			p.order = it.order;
			p.atEnd = it.atEnd;
			ImportChoice c = it.choice;
			if (own < 0 && c != ImportChoice::Skip) c = ImportChoice::Add;
			int result = -1;
			std::string tag;
			switch (c)
			{
			case ImportChoice::Skip:
				if (it.same && own >= 0) { result = own; ++rep.unchanged; tag = "unchanged"; }
				else { ++rep.skipped; tag = "skipped"; }
				break;
			case ImportChoice::Add:
				if (it.autoKind) { ++rep.skipped; tag = "skipped"; break; }   // a ready-made one the user does not have: nothing to put it in
				st.playlists.push_back(p);
				st.playlistTags.push_back("new");
				result = (int)st.playlists.size() - 1;
				++rep.added; tag = "new";
				break;
			case ImportChoice::KeepBoth:
				p.name = FreeListName(st.playlists, p.name);
				st.playlists.push_back(p);
				st.playlistTags.push_back("kept both");
				result = (int)st.playlists.size() - 1;
				++rep.keptBoth; tag = "kept both";
				break;
			case ImportChoice::Replace:
				p.autoKind = st.playlists[own].autoKind;
				if (p.autoKind) p.name = st.playlists[own].name;
				st.playlists[own] = p;
				st.playlistTags[own] = it.same ? "" : "replaced";
				result = own;
				if (it.same) { ++rep.unchanged; tag = "unchanged"; } else { ++rep.replaced; tag = "replaced"; }
				break;
			case ImportChoice::Merge:
			{
				Playlist& o = st.playlists[own];
				int more = 0;
				for (const std::string& k : p.items)
					if (std::find(o.items.begin(), o.items.end(), k) == o.items.end()) { o.items.push_back(k); ++more; }
				for (const std::string& t : p.playsFor)
					if (std::find(o.playsFor.begin(), o.playsFor.end(), t) == o.playsFor.end()) { o.playsFor.push_back(t); ++more; }
				if (more) st.playlistTags[own] = "merged";
				result = own;
				if (more) { ++rep.merged; tag = "merged"; } else { ++rep.unchanged; tag = "unchanged"; }
				break;
			}
			}
			// What it plays for, it plays for alone (a game song is in one playlist's list at most).
			if (result >= 0 && c != ImportChoice::Skip)
				for (const std::string& target : st.playlists[result].playsFor)
					for (size_t i = 0; i < st.playlists.size(); ++i)
						if ((int)i != result)
						{
							auto& pf = st.playlists[i].playsFor;
							const size_t before = pf.size();
							pf.erase(std::remove(pf.begin(), pf.end(), target), pf.end());
							if (pf.size() != before && st.playlistTags[i].empty()) st.playlistTags[i] = "changed";
						}
			if (plan.everyMatch && it.everyMatch && result >= 0)
				st.everyMatch = result;
			line(0, result >= 0 ? st.playlists[result].name : it.name, tag, std::string());
		}
		// ---- replacements
		for (const ImportItem& it : plan.replacements)
		{
			const std::string cd = keyOf(it.cd);
			if (cd.empty())
			{
				++rep.skipped;
				line(1, it.name, "skipped", "its song is left out");
				continue;
			}
			auto row = std::find_if(st.replacements.begin(), st.replacements.end(), [&](const Replacement& r) { return r.target == it.name; });
			if (it.choice == ImportChoice::Skip || (row != st.replacements.end() && row->cd == cd))
			{
				const bool same = row != st.replacements.end() && row->cd == cd;
				if (same) ++rep.unchanged; else ++rep.skipped;
				line(1, it.name, same ? "unchanged" : "skipped", cd);
				continue;
			}
			if (row != st.replacements.end()) { row->cd = cd; ++rep.replaced; st.replacementTags[it.name] = "replaced"; line(1, it.name, "replaced", cd); }
			else { st.replacements.push_back({ it.name, cd }); ++rep.added; st.replacementTags[it.name] = "new"; line(1, it.name, "new", cd); }
		}
		// ---- folders (a song of the user's already sorted into one of their folders stays there)
		auto inAnyFolder = [&](const std::string& k) {
			for (const Folder& f : st.folders) if (std::find(f.cds.begin(), f.cds.end(), k) != f.cds.end()) return true;
			return false;
		};
		for (const ImportItem& it : plan.folders)
		{
			int own = plan.replaceMine ? -1 : it.own;
			ImportChoice c = it.choice;
			if (own < 0 && c != ImportChoice::Skip) c = ImportChoice::Add;
			std::vector<std::string> cds;
			for (const std::string& k : mapped(it)) if (!inAnyFolder(k) && std::find(cds.begin(), cds.end(), k) == cds.end()) cds.push_back(k);
			if (c == ImportChoice::Skip)
			{
				if (it.same) ++rep.unchanged; else ++rep.skipped;
				line(2, it.name, it.same ? "unchanged" : "skipped", std::string());
			}
			else if (c == ImportChoice::Merge)
			{
				for (const std::string& k : cds) st.folders[own].cds.push_back(k);
				if (!cds.empty()) { st.folderTags[own] = "merged"; ++rep.merged; } else ++rep.unchanged;
				line(2, st.folders[own].name, cds.empty() ? "unchanged" : "merged", std::string());
			}
			else if (cds.empty() && c == ImportChoice::Add && it.items.empty() == false)
			{
				// All of its CDs are in folders of the user's already: an empty folder would be all it adds.
				++rep.unchanged;
				line(2, it.name, "unchanged", std::string());
			}
			else
			{
				Folder f;
				f.name = c == ImportChoice::KeepBoth ? FreeFolderName(st.folders, it.name) : it.name;
				f.cds = cds;
				st.folders.push_back(f);
				st.folderTags.push_back(c == ImportChoice::KeepBoth ? "kept both" : "new");
				if (c == ImportChoice::KeepBoth) ++rep.keptBoth; else ++rep.added;
				line(2, f.name, c == ImportChoice::KeepBoth ? "kept both" : "new", std::string());
			}
		}
	}

	SimState StateNow()
	{
		SimState st;
		st.playlists = g_playlists;
		st.replacements = g_replacements;
		st.folders = g_folders;
		st.everyMatch = g_everyMatch;
		return st;
	}

	// Songs of the file that come in: every new song a chosen item uses; a whole Jukebox, a
	// folder or a CD file brings all of its songs (it is a library).
	std::set<std::string> NeededRefs(const ImportPlan& plan)
	{
		std::set<std::string> refs;
		const bool library = plan.scope == "jukebox" || plan.scope == "folder" || plan.scope == "cd";
		for (const ImportSong& s : plan.songs)
			if (library || s.always) refs.insert(s.ref);
		auto add = [&](const ImportItem& it) {
			if (it.choice == ImportChoice::Skip) return;
			for (const std::string& r : it.items) refs.insert(r);
			if (!it.cd.empty()) refs.insert(it.cd);
		};
		for (const ImportItem& it : plan.playlists) add(it);
		for (const ImportItem& it : plan.replacements) add(it);
		for (const ImportItem& it : plan.folders) add(it);
		return refs;
	}

	// Design text without its images: two pictures alike but for where their images are kept.
	std::string DesignShape(CdArt::Design d)
	{
		d.MapImages([](const std::string&) { return std::string(); });
		return d.Serialize();
	}

	std::string BackupDir() { return GamePath(kBackupDir); }

	std::string Timestamp(bool forFile)
	{
		SYSTEMTIME t;
		GetLocalTime(&t);
		char text[40];
		if (forFile) sprintf_s(text, "%04d%02d%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		else sprintf_s(text, "%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		return text;
	}

	std::vector<std::string> BackupFiles()
	{
		std::vector<std::string> out;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(W(BackupDir() + "\\jukebox_*.ini").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE) return out;
		do out.push_back(utf16_to_utf8(fd.cFileName)); while (FindNextFileW(h, &fd));
		FindClose(h);
		std::sort(out.rbegin(), out.rend());   // newest first (the names are timestamps)
		return out;
	}

	std::string MetaPathOf(const std::string& file) { return BackupDir() + "\\" + StemOf(file) + ".txt"; }

	// A song file put in place of another under the same name: dated now, so the conversion
	// takes it again instead of keeping the other's converted copy (it goes by date).
	void TouchFile(const std::string& path)
	{
		HANDLE h = CreateFileW(W(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		if (h == INVALID_HANDLE_VALUE) return;
		FILETIME now;
		GetSystemTimeAsFileTime(&now);
		SetFileTime(h, nullptr, nullptr, &now);
		CloseHandle(h);
	}

	bool IsManualBackup(const std::string& file)
	{
		std::ifstream meta(W(MetaPathOf(file)), std::ios::binary);
		std::string line;
		while (meta && std::getline(meta, line))
			if (line.rfind("Manual=1", 0) == 0) return true;
		return false;
	}

	// jukebox.ini as it is now, kept as a backup; "" when it could not be made. The newest
	// kBackupsKept automatic ones are kept; one made by hand is never pushed out by them.
	std::string MakeBackup(const std::string& reason, bool manual = false)
	{
		Save();
		CreateDirectoryW(W(GamePath("BBCF_IM")).c_str(), nullptr);
		CreateDirectoryW(W(BackupDir()).c_str(), nullptr);
		std::string file = "jukebox_" + Timestamp(true) + ".ini";
		for (int n = 2; FileExists(BackupDir() + "\\" + file) && n < 100; ++n)
			file = "jukebox_" + Timestamp(true) + "_" + std::to_string(n) + ".ini";
		if (!CopyFileW(W(IniPath()).c_str(), W(BackupDir() + "\\" + file).c_str(), TRUE))
			return std::string();
		{
			std::ofstream meta(W(MetaPathOf(file)), std::ios::binary | std::ios::trunc);
			meta << "When=" << Timestamp(false) << "\nReason=" << reason << "\n";
			if (manual) meta << "Manual=1\n";
		}
		// The newest few automatic ones are kept.
		size_t automatic = 0;
		for (const std::string& f : BackupFiles())
		{
			if (IsManualBackup(f) || ++automatic <= (size_t)kBackupsKept) continue;
			DeleteFileW(W(BackupDir() + "\\" + f).c_str());
			DeleteFileW(W(MetaPathOf(f)).c_str());
		}
		LOG(1, "[Jukebox] backup %s (%s)\n", file.c_str(), reason.c_str());
		return file;
	}

	// An old (8.x) file's manifest, written as the Jukebox file it would be, so it goes through
	// the same plan, choices and apply. On the main thread (it asks the game's song table).
	//   old playlist: its songs (all of them come, as they always did; the ticked ones, the game
	//     songs it ticked and the replaced songs it ticked make one playlist named after the file,
	//     in its order setting), each song's volume, and the replacements it carries;
	//   old replacement file: its replacements (a game song by another, or by a song in it), and
	//     each one's volume onto the song that plays it.
	// A replacement switched off, or for a song this copy of the game does not have, is left out,
	// as the 8.x import left it out. A song the file holds twice (a playlist song that is also a
	// replacement) comes in once.
	MusicPackage::Manifest ConvertOldManifest(const ReadOutcome& r, int oldFormat, const std::string& path)
	{
		const MusicPackage::Manifest& in = r.inspect.manifest;
		MusicPackage::Manifest out;
		const std::string stem = StemOf(FileNameOf(path));
		out.Add("Package", "Kind", kFileKind);
		out.Add("Package", "Name", oldFormat == 2 ? stem : in.Get("Package", "Name", stem));
		out.Add("Package", "Scope", oldFormat == 2 ? "playlist" : "replacements");
		struct First { std::string ref; long long size; MusicPackage::Print print; };
		std::vector<First> firsts;
		int n = 0;
		std::map<std::string, std::string> volumes;   // ref -> dB
		auto addSong = [&](const std::string& number, const std::string& name, bool always) -> std::string {
			const std::string archive = MusicPackage::ArchiveNameFor(std::atoi(number.c_str()), name);
			auto e = r.inspect.entries.find(archive);
			if (e != r.inspect.entries.end() && e->second.printed)
				for (const First& f : firsts)
					if (f.size == e->second.size && f.print == e->second.print)
					{
						if (always) out.Add("Library", f.ref.substr(4), "1");
						return f.ref;
					}
			const std::string id = std::to_string(n++);
			out.Add("Songs", id, FileNameOf(name));
			out.Add("SongFiles", id, archive);
			if (always) out.Add("Library", id, "1");
			if (e != r.inspect.entries.end() && e->second.printed) firsts.push_back({ "pkg:" + id, e->second.size, e->second.print });
			return "pkg:" + id;
		};
		auto volume = [&](const std::string& ref, const std::string& text) {
			const float db = (float)std::atof(text.c_str());
			if (ref.rfind("pkg:", 0) != 0 || text.empty() || db == 0.0f || volumes.count(ref)) return;
			char v[32];
			_snprintf_s(v, _TRUNCATE, "%.2f", db);
			volumes[ref] = v;
		};
		BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
		auto trackNamed = [&](const std::string& baseName) -> const BgmReplaceableTrack* {
			for (const BgmReplaceableTrack& t : brm.GetTracks())
				if (_stricmp(t.baseName.c_str(), baseName.c_str()) == 0) return &t;
			return nullptr;
		};
		if (oldFormat == 2)
		{
			std::vector<std::string> items;
			auto push = [&](const std::string& key) { if (!key.empty() && std::find(items.begin(), items.end(), key) == items.end()) items.push_back(key); };
			std::map<std::string, std::string> songRef;
			for (const auto& kv : in.Section("Songs"))
			{
				const std::string ref = addSong(kv.first, kv.second, true);
				songRef[kv.first] = ref;
				volume(ref, in.Get("SongVolume", kv.first));
			}
			// The order the 8.x import gave it: game songs, replaced songs, then the user's songs.
			for (const auto& kv : in.Section("NativeTracks"))
			{
				const int id = std::atoi(kv.first.c_str());
				if (id < 0 || id >= MusicManager::kCustomTrackIdBase || kv.second != "1") continue;
				const std::string key = KeyForTrackId(id);
				if (key.rfind("ost:", 0) == 0) push(key);
			}
			for (const BgmReplaceableTrack& t : brm.GetTracks())
				if (in.Get("Replacements", t.baseName) == "1") push("ost:" + t.baseName);
			for (const auto& kv : in.Section("Songs"))
				if (in.Get("SongEnabled", kv.first, "1") == "1") push(songRef[kv.first]);
			if (!items.empty())
			{
				std::string joined;
				for (const std::string& k : items) joined += (joined.empty() ? "" : "|") + k;
				out.Add("Playlist.0", "Name", stem.empty() ? std::string("Imported playlist") : stem);
				out.Add("Playlist.0", "Items", joined);
				out.Add("Playlist.0", "Order", in.Get("Settings", "RotationMode", "1") != "1" ? "shuffle" : "inorder");
			}
		}
		if (oldFormat == 1 || in.Get("Package", "HasMusicSetup") == "1")
		{
			const std::string prefix = oldFormat == 2 ? kOldPlaylistSetupPrefix : "";
			std::map<std::string, std::string> setupRef;
			for (const auto& kv : in.Section(prefix + "Songs"))
				setupRef[kv.first] = addSong(kv.first, kv.second, false);
			int i = 0;
			for (const auto& kv : in.Section(prefix + "Replacements"))
			{
				const BgmReplaceableTrack* track = trackNamed(kv.first);
				if (!track || track->originalDir.empty() || !track->everUsed || in.Get(prefix + "Off", kv.first) == "1") continue;
				std::string cd;
				if (kv.second.rfind("vanilla:", 0) == 0)
				{
					const BgmReplaceableTrack* source = trackNamed(kv.second.substr(8));
					if (source && !source->originalDir.empty()) cd = "ost:" + source->baseName;
				}
				else if (kv.second.rfind("song:", 0) == 0)
				{
					auto it = setupRef.find(kv.second.substr(5));
					if (it != setupRef.end()) cd = it->second;
				}
				if (cd.empty() || cd == "ost:" + track->baseName) continue;
				out.Add("Replacements", std::to_string(i++), "ost:" + track->baseName + "|" + cd);
				volume(cd, in.Get(prefix + "Gain", kv.first));
			}
		}
		for (const auto& kv : volumes) out.Add("Volumes", kv.first, kv.second);
		LOG(1, "[Jukebox] import: old %s file \"%s\" read as %d song(s), %d replacement(s), %d playlist(s)\n",
			oldFormat == 2 ? "playlist" : "replacement", stem.c_str(), n, (int)out.Section("Replacements").size(), (int)!out.Section("Playlist.0").empty());
		return out;
	}

	void BuildPlan(const ReadOutcome& r)
	{
		ImportPlan& plan = g_import.plan;
		const MusicPackage::Manifest& m = r.inspect.manifest;
		g_import.manifest = m;
		plan.name = m.Get("Package", "Name", StemOf(FileNameOf(plan.path)));
		plan.scope = m.Get("Package", "Scope", "jukebox");
		plan.oldFormat = g_import.oldFormat;
		for (const auto& kv : m.Section("Songs"))
		{
			ImportSong s;
			s.ref = "pkg:" + kv.first;
			s.name = MusicPackage::SafeFileName(FileNameOf(kv.second));
			s.archive = m.Get("SongFiles", kv.first);
			auto e = r.inspect.entries.find(s.archive);
			if (e != r.inspect.entries.end()) s.size = e->second.size;
			auto have = r.have.find(s.archive);
			if (have != r.have.end()) s.have = have->second;
			if (s.archive.rfind("songs/", 0) != 0 || e == r.inspect.entries.end() || s.size < 0) { s.bad = true; s.why = "not in the file"; }
			else if (!AllowedExt(s.name, false)) { s.bad = true; s.why = "not a kind of song the mod plays"; }
			else if (s.size > 400ll * 1024 * 1024) { s.bad = true; s.why = "too large (over 400 MB)"; }
			if (s.bad) s.take = false;
			s.always = m.Get("Library", kv.first) == "1";
			// A different song under a name the user has: what happens is asked (unpacking never
			// writes over a file; left alone, it would come in as "name (2)").
			if (!s.bad && s.have.empty() && FileExists(CustomDir() + "\\" + s.name))
			{
				s.sameName = true;
				s.own = KeyForPath(CustomDir() + "\\" + s.name);
			}
			plan.songs.push_back(s);
		}
		for (int i = 0; i < 512; ++i)
		{
			const std::string sec = "Playlist." + std::to_string(i);
			if (m.Section(sec).empty()) break;
			ImportItem it;
			it.name = m.Get(sec, "Name", "Imported playlist");
			it.items = Split(m.Get(sec, "Items"), '|');
			for (const std::string& k : Split(m.Get(sec, "PlaysFor"), '|'))
				if (k.rfind("ost:", 0) == 0) it.playsFor.push_back(k);
			it.order = m.Get(sec, "Order") == "shuffle" ? Order::Shuffle : Order::InOrder;
			it.atEnd = m.Get(sec, "AtEnd") == "repeatlast" ? AtEnd::Stop : AtEnd::Loop;
			it.autoKind = std::atoi(m.Get(sec, "Auto", "0").c_str());
			if (it.autoKind < 0 || it.autoKind > 3) it.autoKind = 0;
			it.everyMatch = m.Get(sec, "EveryMatch") == "1";
			// A file from before 2026-12-18 always carried its fixed "Every match" playlist; empty, it was only "off".
			if (it.everyMatch && it.items.empty()) continue;
			if (it.everyMatch) it.playsFor.clear();
			plan.playlists.push_back(it);
		}
		for (const auto& kv : m.Section("Replacements"))
		{
			const std::vector<std::string> parts = Split(kv.second, '|');
			if (parts.size() != 2 || parts[0].rfind("ost:", 0) != 0) continue;
			ImportItem it;
			it.name = parts[0];
			it.cd = parts[1];
			// One row per game song (the last one in the file wins, as it would have before).
			auto same = std::find_if(plan.replacements.begin(), plan.replacements.end(), [&](const ImportItem& o) { return o.name == it.name; });
			if (same != plan.replacements.end()) *same = it; else plan.replacements.push_back(it);
		}
		for (const auto& kv : m.Section("Folders"))
		{
			ImportItem it;
			it.name = kv.first;
			it.items = Split(kv.second, '|');
			auto same = std::find_if(plan.folders.begin(), plan.folders.end(), [&](const ImportItem& o) { return NameKey(o.name) == NameKey(it.name); });
			if (same != plan.folders.end()) { for (const std::string& k : it.items) same->items.push_back(k); }
			else plan.folders.push_back(it);
		}
		plan.pictures = (int)m.Section("Art").size();
		if (!plan.pictures) plan.pictures = (int)m.Section("Pictures").size();
		plan.titles = (int)m.Section("Titles").size();
		plan.volumes = (int)m.Section("Volumes").size();
		FindConflicts(plan);
		DefaultChoices(plan);
		int have = 0;
		for (const ImportSong& s : plan.songs) have += !s.have.empty();
		LOG(1, "[Jukebox] import \"%s\" (%s): %d song(s), %d already here; %d playlist(s), %d replacement(s), %d folder(s)\n",
			plan.name.c_str(), plan.scope.c_str(), (int)plan.songs.size(), have, (int)plan.playlists.size(), (int)plan.replacements.size(), (int)plan.folders.size());
	}

	// Names, pictures and volumes from the file: for CDs that came in with it always; for the
	// user's own CDs and the game's songs only with "theirs", or where the user has none.
	int ApplyLooks(const ImportPlan& plan, const std::function<std::string(const std::string&)>& keyOf,
		const std::set<std::string>& fresh, const std::map<std::string, std::string>& pictures)
	{
		const MusicPackage::Manifest& m = g_import.manifest;
		int changed = 0;
		auto mayTake = [&](const std::string& cd, bool userHasOne) { return fresh.count(cd) || plan.theirLooks || !userHasOne; };
		auto picture = [&](const std::string& archive) -> std::string {
			auto it = pictures.find(archive);
			return it == pictures.end() ? std::string() : StoreImage(it->second);
		};
		std::set<std::string> layered;
		for (const auto& kv : m.Section("Art"))
		{
			const std::string cd = keyOf(kv.first);
			CdArt::Design d;
			if (cd.empty() || !CdArt::Design::Parse(kv.second, d)) continue;
			layered.insert(cd);
			if (!mayTake(cd, g_arts.count(cd) != 0)) continue;
			d.MapImages(picture);
			const Art a = MakeArt(d);
			auto had = g_arts.find(cd);
			if (had != g_arts.end() && had->second.key == a.key) continue;
			g_arts[cd] = a;
			CdArt::Prebuild(g_arts[cd].resolved);
			++changed;
		}
		for (const auto& kv : m.Section("Pictures"))
		{
			const std::vector<std::string> parts = Split(kv.second, '|');
			const std::string cd = keyOf(kv.first);
			if (cd.empty() || parts.empty() || layered.count(cd) || !mayTake(cd, g_arts.count(cd) != 0)) continue;
			const std::string rel = picture(parts[0]);
			if (rel.empty()) continue;
			float zoom = 1.0f, x = 0.0f, y = 0.0f;
			if (parts.size() >= 4)
			{
				zoom = (float)std::atof(parts[1].c_str());
				x = (float)std::atof(parts[2].c_str());
				y = (float)std::atof(parts[3].c_str());
			}
			const Art a = MakeArt(CdArt::FromPicture(rel, zoom, x, y));
			auto had = g_arts.find(cd);
			if (had != g_arts.end() && had->second.key == a.key) continue;
			g_arts[cd] = a;
			CdArt::Prebuild(g_arts[cd].resolved);
			++changed;
		}
		for (const auto& kv : m.Section("Titles"))
		{
			const std::string cd = keyOf(kv.first);
			if (cd.empty() || kv.second.empty() || !mayTake(cd, g_titles.count(cd) != 0)) continue;
			auto had = g_titles.find(cd);
			if (had != g_titles.end() && had->second == kv.second) continue;
			g_titles[cd] = kv.second;
			++changed;
		}
		GetMusicManager().RescanCustomMusic();
		for (const auto& kv : m.Section("Volumes"))
		{
			const std::string cd = keyOf(kv.first);
			const float db = (float)std::atof(kv.second.c_str());
			if (cd.empty() || db < -30.0f || db > 30.0f) continue;
			const float now = SongVolumeDb(cd);
			if (!mayTake(cd, now != 0.0f) || std::fabs(now - db) < 0.01f) continue;
			SetSongVolumeDb(cd, db);
			++changed;
		}
		return changed;
	}

	// The unpacked files are in: the choices made for real.
	void FinishApply(const MusicPackage::ExtractResult& x)
	{
		ImportPlan& plan = g_import.plan;
		ImportReport& rep = g_import.report;
		std::map<std::string, std::string> keyOfRef;   // "pkg:n" -> the CD key here
		std::set<std::string> fresh;                    // CDs this import brought in
		std::vector<std::string> addedFiles;
		const std::set<std::string> needed = NeededRefs(plan);
		std::vector<std::string> replacedFiles;          // "<name>|<the user's old file, kept aside>"
		g_watch = ConvertWatch();
		for (const ImportSong& s : plan.songs)
		{
			if (!s.have.empty()) { keyOfRef[s.ref] = s.have; ++rep.songsReused; continue; }
			if (!needed.count(s.ref)) continue;
			if (s.bad) { rep.failures.push_back(s.name + ": " + s.why); continue; }
			if (!s.take) { ++rep.songsSkipped; continue; }
			if (s.sameName && s.choice == ImportChoice::Skip)
			{
				// Theirs left out; the user's song of that name plays wherever theirs would have.
				keyOfRef[s.ref] = s.own;
				++rep.songsSkipped;
				ImportPreviewRow r;
				r.kind = 3; r.text = s.name; r.tag = "skipped";
				rep.lines.push_back(r);
				continue;
			}
			auto got = x.extracted.find(s.archive);
			if (got == x.extracted.end())
			{
				auto why = x.failed.find(s.archive);
				rep.failures.push_back(s.name + ": " + (why != x.failed.end() ? why->second : x.error.empty() ? std::string("not unpacked") : x.error));
				continue;
			}
			std::string key = "song:" + FileNameOf(got->second);
			ImportPreviewRow r;
			r.kind = 3; r.text = FileNameOf(got->second); r.tag = "new";   // "name (2)" when it was kept next to the user's
			if (s.sameName && s.choice == ImportChoice::Replace)
			{
				// Theirs takes the user's file name; the user's file goes to the backups folder
				// (restoring this import's backup brings it back).
				const std::string mine = PathOfKey(s.own);
				CreateDirectoryW(W(BackupDir() + "\\replaced").c_str(), nullptr);
				const std::string aside = BackupDir() + "\\replaced\\" + StemOf(rep.backup.empty() ? Timestamp(true) : rep.backup) + "_" + FileNameOf(mine);
				if (!mine.empty() && MoveFileExW(W(mine).c_str(), W(aside).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
				{
					if (MoveFileExW(W(got->second).c_str(), W(mine).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
					{
						TouchFile(mine);
						key = s.own;
						replacedFiles.push_back(FileNameOf(mine) + "|" + aside);
						r.text = s.name;
						r.tag = "replaced";
					}
					else MoveFileExW(W(aside).c_str(), W(mine).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);   // put it back; theirs stays as "name (2)"
				}
			}
			keyOfRef[s.ref] = key;
			fresh.insert(key);
			if (r.tag == "new") addedFiles.push_back(FileNameOf(got->second));
			g_watch.fresh.push_back({ key, StemOf(s.name) });
			++rep.songsAdded;
			rep.lines.push_back(r);
		}
		auto keyOf = [&](const std::string& ref) -> std::string {
			if (ref.rfind("ost:", 0) == 0) return ref;
			auto it = keyOfRef.find(ref);
			return it == keyOfRef.end() ? std::string() : it->second;
		};
		// The lists, as chosen.
		SimState st = StateNow();
		ImportReport counts;
		Simulate(st, plan, keyOf, counts);
		g_playlists = st.playlists;
		g_replacements = st.replacements;
		g_folders = st.folders;
		g_everyMatch = st.everyMatch;
		rep.added = counts.added; rep.replaced = counts.replaced; rep.merged = counts.merged;
		rep.keptBoth = counts.keptBoth; rep.skipped = counts.skipped; rep.unchanged = counts.unchanged;
		rep.lines.insert(rep.lines.end(), counts.lines.begin(), counts.lines.end());
		// The volumes of the songs this import brings in go on before their first conversion
		// (set afterwards, each song with one was converted twice).
		for (const auto& kv : g_import.manifest.Section("Volumes"))
		{
			const std::string cd = keyOf(kv.first);
			const float db = (float)std::atof(kv.second.c_str());
			if (!fresh.count(cd) || cd.rfind("song:", 0) != 0 || db == 0.0f || db <= -30.0f || db >= 30.0f) continue;
			GetMusicManager().PresetCustomVolumeBySource(cd.substr(5), db);
		}
		// The new songs join the shelf (and the conversions start), then names, pictures, volumes.
		GetMusicManager().RescanCustomMusic();
		RebuildCds();
		std::map<std::string, std::string> pictures;
		for (const auto& kv : x.extracted)
			if (kv.first.rfind("pictures/", 0) == 0) pictures[kv.first] = kv.second;
		rep.looks = ApplyLooks(plan, keyOf, fresh, pictures);
		rep.pictures = (int)pictures.size();
		for (const auto& kv : pictures) DeleteFileW(W(kv.second).c_str());   // StoreImage keeps its own copy
		RemoveDirectoryW(W(GamePath(kIncomingArtDir)).c_str());
		EnsureAutoPlaylists();
		ApplySongPaths();
		RebuildCds();
		Changed();
		Save();
		// The backup learns which songs this import brought, so undoing it can take them away too.
		if (!rep.backup.empty() && (!addedFiles.empty() || !replacedFiles.empty()))
		{
			std::ofstream meta(W(MetaPathOf(rep.backup)), std::ios::binary | std::ios::app);
			for (const std::string& f : addedFiles) meta << "Added=" << f << "\n";
			for (const std::string& f : replacedFiles) meta << "Replaced=" << f << "\n";
		}
		// The conversion that follows is watched for the progress window.
		g_watch.on = true;
		g_watch.lastChange = GetTickCount();
		LOG(1, "[Jukebox] imported \"%s\" (%s): songs %d new, %d reused, %d left out; %d added, %d replaced, %d merged, %d kept both, %d skipped, %d unchanged; %d look(s); %d failure(s)\n",
			plan.name.c_str(), plan.replaceMine ? "replace mine" : "add to mine", rep.songsAdded, rep.songsReused, rep.songsSkipped,
			rep.added, rep.replaced, rep.merged, rep.keptBoth, rep.skipped, rep.unchanged, rep.looks, (int)rep.failures.size());
		for (const std::string& f : rep.failures) LOG(1, "[Jukebox] import failure: %s\n", f.c_str());
		g_import.stage = ImportStage::Done;
		++g_import.revision;
	}

	void PollImport()
	{
		if (g_import.stage == ImportStage::Reading && g_import.reading.valid() && g_import.reading.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		{
			ReadOutcome r = g_import.reading.get();
			if (!r.inspect.ok)
			{
				g_import.error = r.inspect.error.empty() ? "This file cannot be read" : r.inspect.error;
				LOG(1, "[Jukebox] import: %s\n", g_import.error.c_str());
				g_import.stage = ImportStage::Done;
				g_import.report = ImportReport();
				g_import.report.name = StemOf(FileNameOf(g_import.plan.path));
				g_import.report.failures.push_back(g_import.error);
			}
			else
			{
				if (g_import.oldFormat) r.inspect.manifest = ConvertOldManifest(r, g_import.oldFormat, g_import.plan.path);
				BuildPlan(r);
				g_import.stage = ImportStage::Choosing;
				if (g_import.autoApply) { g_import.autoApply = false; ApplyImport(); }
			}
			++g_import.revision;
		}
		if (g_import.stage == ImportStage::Applying && g_import.extracting.valid() && g_import.extracting.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
			FinishApply(g_import.extracting.get());
	}
}

bool BeginImport(const std::string& path)
{
	if (!g_initialized || ImportWorking() || g_exportJob.valid()) return false;
	g_import.stage = ImportStage::Reading;
	g_import.plan = ImportPlan();
	g_import.plan.path = path;
	g_import.oldFormat = OldFormatOf(path);
	g_watch = ConvertWatch();
	g_import.report = ImportReport();
	g_import.error.clear();
	g_import.manifest = MusicPackage::Manifest();
	g_import.progress = std::make_shared<MusicPackage::Progress>();
	++g_import.revision;
	std::vector<LibSong> lib;
	for (const Cd& c : g_cds)
		if (c.mine && !c.shared && c.exists && !c.path.empty())
			lib.push_back({ c.key, c.path, SizeOfFile(c.path) });
	// Prefer a song in the songs folder over the same file kept elsewhere.
	std::stable_sort(lib.begin(), lib.end(), [](const LibSong& a, const LibSong& b) { return (a.key[0] == 's') > (b.key[0] == 's'); });
	auto progress = g_import.progress;
	const int oldFormat = g_import.oldFormat;
	g_import.reading = std::async(std::launch::async, [path, oldFormat, lib, progress]() {
		try { return ReadNow(path, oldFormat, lib, progress); }
		catch (const std::exception& e)
		{
			ReadOutcome failed;
			failed.inspect.error = std::string("Could not read the file: ") + e.what();
			return failed;
		}
	});
	LOG(1, "[Jukebox] import: reading %s\n", path.c_str());
	return true;
}

ImportStatus GetImportStatus()
{
	ImportStatus s;
	s.stage = g_import.stage;
	s.error = g_import.error;
	if (g_import.progress)
	{
		s.current = g_import.progress->Current();
		s.done = g_import.progress->doneFiles;
		s.total = g_import.progress->totalFiles;
		s.doneBytes = g_import.progress->doneBytes;
		s.totalBytes = g_import.progress->totalBytes;
	}
	return s;
}

ImportPlan* CurrentImport() { return g_import.stage == ImportStage::Choosing ? &g_import.plan : nullptr; }
void ImportChanged() { ++g_import.revision; }
int ImportRevision() { return g_import.revision; }

void SetImportMode(bool replaceMine)
{
	if (g_import.stage != ImportStage::Choosing) return;
	g_import.plan.replaceMine = replaceMine;
	DefaultChoices(g_import.plan);
	++g_import.revision;
}

std::vector<ImportChoice> ChoicesFor(int kind, const ImportItem& item)
{
	const bool meets = item.own >= 0 && (!g_import.plan.replaceMine || (kind == 0 && item.autoKind));
	if (kind == 0 && item.autoKind) return meets ? std::vector<ImportChoice>{ ImportChoice::Replace, ImportChoice::Skip } : std::vector<ImportChoice>{ ImportChoice::Skip };
	if (!meets) return { ImportChoice::Add, ImportChoice::Skip };
	if (kind == 0) return { ImportChoice::KeepBoth, ImportChoice::Replace, ImportChoice::Merge, ImportChoice::Skip };
	if (kind == 1) return { ImportChoice::Replace, ImportChoice::Skip };
	return { ImportChoice::Merge, ImportChoice::KeepBoth, ImportChoice::Skip };
}

std::vector<ImportChoice> SongChoices() { return { ImportChoice::KeepBoth, ImportChoice::Replace, ImportChoice::Skip }; }

void SetAllConflicts(ImportChoice choice)
{
	if (g_import.stage != ImportStage::Choosing) return;
	ImportPlan& plan = g_import.plan;
	const std::vector<ImportChoice> songOk = SongChoices();
	if (std::find(songOk.begin(), songOk.end(), choice) != songOk.end())
		for (ImportSong& s : plan.songs)
			if (s.sameName) s.choice = choice;
	auto set = [&](int kind, std::vector<ImportItem>& items) {
		for (ImportItem& it : items)
		{
			const bool meets = it.own >= 0 && (!plan.replaceMine || (kind == 0 && it.autoKind));
			const std::vector<ImportChoice> ok = ChoicesFor(kind, it);
			if (meets && std::find(ok.begin(), ok.end(), choice) != ok.end())
				it.choice = choice;
		}
	};
	set(0, plan.playlists);
	set(1, plan.replacements);
	set(2, plan.folders);
	++g_import.revision;
}

ImportPreview PreviewImport()
{
	ImportPreview pv;
	if (g_import.stage != ImportStage::Choosing) return pv;
	const ImportPlan& plan = g_import.plan;
	SimState st = StateNow();
	ImportReport rep;
	auto keyOf = [&](const std::string& r) { return PreviewKey(plan, r); };
	Simulate(st, plan, keyOf, rep);
	auto title = [&](const std::string& key) -> std::string {
		if (key.rfind("new:", 0) == 0)
			for (const ImportSong& s : plan.songs) if (s.ref == "pkg:" + key.substr(4)) return StemOf(s.name);
		const Cd* cd = FindCd(key);
		return cd ? cd->title : key;
	};
	for (size_t i = 0; i < st.playlists.size(); ++i)
	{
		const Playlist& p = st.playlists[i];
		ImportPreviewRow r;
		r.kind = 0;
		r.text = p.name;
		r.tag = i < st.playlistTags.size() ? st.playlistTags[i] : std::string();
		r.count = (int)p.items.size();
		r.autoKind = p.autoKind;
		r.everyMatch = (int)i == st.everyMatch;
		if (!p.playsFor.empty()) r.sub = title(p.playsFor[0]) + (p.playsFor.size() > 1 ? " +" + std::to_string(p.playsFor.size() - 1) : std::string());
		pv.playlists.push_back(r);
	}
	for (const Replacement& rr : st.replacements)
	{
		ImportPreviewRow r;
		r.kind = 1;
		r.target = rr.target;
		r.text = title(rr.target);
		r.sub = title(rr.cd);
		r.cd = rr.cd.rfind("new:", 0) == 0 ? std::string() : rr.cd;
		auto tag = st.replacementTags.find(rr.target);
		if (tag != st.replacementTags.end()) r.tag = tag->second;
		pv.replacements.push_back(r);
	}
	for (size_t i = 0; i < st.folders.size(); ++i)
	{
		ImportPreviewRow r;
		r.kind = 2;
		r.text = st.folders[i].name;
		r.count = (int)st.folders[i].cds.size();
		r.tag = i < st.folderTags.size() ? st.folderTags[i] : std::string();
		pv.folders.push_back(r);
	}
	const std::set<std::string> needed = NeededRefs(plan);
	int mine = 0;
	for (const Cd& c : g_cds) mine += c.mine && !c.shared;
	pv.songsBefore = mine;
	int added = 0, replacing = 0;
	for (const ImportSong& s : plan.songs)
	{
		if (!needed.count(s.ref)) continue;
		if (!s.have.empty()) { ++pv.reused; continue; }
		if (!s.take || s.bad) continue;
		if (s.sameName && s.choice == ImportChoice::Skip) { ++pv.reused; continue; }
		++added;
		ImportPreviewRow r;
		r.kind = 3; r.text = StemOf(s.name); r.tag = "new";
		if (s.sameName && s.choice == ImportChoice::Replace) { r.tag = "replaced"; ++replacing; }
		pv.newSongs.push_back(r);
	}
	pv.songsAfter = mine + added - replacing;
	if (plan.replaceMine)
	{
		for (const Playlist& p : g_playlists) pv.cleared += !p.autoKind;
		pv.cleared += (int)g_replacements.size() + (int)g_folders.size();
	}
	pv.changes = added + rep.added + rep.replaced + rep.merged + rep.keptBoth + pv.cleared + (st.everyMatch != g_everyMatch ? 1 : 0);
	// Names, pictures, volumes that would change (pictures compared without where their images are kept).
	{
		const MusicPackage::Manifest& m = g_import.manifest;
		for (const auto& kv : m.Section("Titles"))
		{
			const std::string cd = keyOf(kv.first);
			if (cd.empty()) continue;
			auto had = g_titles.find(cd);
			if (cd.rfind("new:", 0) == 0) continue;   // counted with the song
			if ((had == g_titles.end() || plan.theirLooks) && (had == g_titles.end() || had->second != kv.second)) ++pv.changes;
		}
		for (const auto& kv : m.Section("Art"))
		{
			const std::string cd = keyOf(kv.first);
			CdArt::Design d;
			if (cd.empty() || cd.rfind("new:", 0) == 0 || !CdArt::Design::Parse(kv.second, d)) continue;
			auto had = g_arts.find(cd);
			if (had == g_arts.end() || (plan.theirLooks && DesignShape(had->second.design) != DesignShape(d))) ++pv.changes;
		}
	}
	return pv;
}

bool ApplyImport()
{
	if (g_import.stage != ImportStage::Choosing) return false;
	ImportPlan& plan = g_import.plan;
	ImportReport& rep = g_import.report;
	rep = ImportReport();
	rep.name = plan.name;
	rep.replaceMine = plan.replaceMine;
	g_import.appliedTick = GetTickCount();
	rep.backup = MakeBackup(std::string(plan.replaceMine ? "Before importing (replacing yours): " : "Before importing: ") + plan.name);
	// The new songs this import needs, and every picture in the file (small; kept only if used).
	std::vector<MusicPackage::ExtractJob> jobs;
	const std::set<std::string> needed = NeededRefs(plan);
	CreateDirectoryW(W(CustomDir()).c_str(), nullptr);
	for (const ImportSong& s : plan.songs)
		if (needed.count(s.ref) && s.have.empty() && s.take && !s.bad && !(s.sameName && s.choice == ImportChoice::Skip))
			jobs.push_back({ s.archive, CustomDir() + "\\" + s.name, s.name });
	std::set<std::string> pictures;
	const MusicPackage::Manifest& m = g_import.manifest;
	for (const auto& kv : m.Section("Pictures"))
	{
		const std::vector<std::string> parts = Split(kv.second, '|');
		if (!parts.empty()) pictures.insert(parts[0]);
	}
	for (const auto& kv : m.Section("Art"))
	{
		CdArt::Design d;
		if (CdArt::Design::Parse(kv.second, d))
			for (const std::string& image : d.Images()) pictures.insert(image);
	}
	int n = 0;
	for (const std::string& archive : pictures)
	{
		if (archive.rfind("pictures/", 0) != 0 || !AllowedExt(archive, true)) continue;
		const std::string ext = Lower(archive.substr(archive.find_last_of('.')));
		jobs.push_back({ archive, GamePath(std::string(kIncomingArtDir) + "/" + std::to_string(n++) + ext), FileNameOf(archive) });
	}
	g_import.progress = std::make_shared<MusicPackage::Progress>();
	g_import.extracting = MusicPackage::ExtractAsync(plan.path, jobs, g_import.progress);
	g_import.stage = ImportStage::Applying;
	++g_import.revision;
	LOG(1, "[Jukebox] import \"%s\": applying (%s), %d file(s) to unpack, backup %s\n", plan.name.c_str(),
		plan.replaceMine ? "replace mine" : "add to mine", (int)jobs.size(), rep.backup.empty() ? "FAILED" : rep.backup.c_str());
	return true;
}

const ImportReport& LastImportReport() { return g_import.report; }

void CloseImport()
{
	if (ImportWorking()) return;
	g_watch = ConvertWatch();
	g_import.stage = ImportStage::None;
	g_import.plan = ImportPlan();
	g_import.manifest = MusicPackage::Manifest();
	++g_import.revision;
}

std::vector<Backup> Backups()
{
	std::vector<Backup> out;
	for (const std::string& f : BackupFiles())
	{
		Backup b;
		b.file = f;
		std::ifstream meta(W(MetaPathOf(f)), std::ios::binary);
		std::string line;
		while (meta && std::getline(meta, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.rfind("When=", 0) == 0) b.when = line.substr(5);
			else if (line.rfind("Reason=", 0) == 0) b.reason = line.substr(7);
			else if (line.rfind("Added=", 0) == 0) ++b.addedSongs;
			else if (line.rfind("Manual=1", 0) == 0) b.manual = true;
		}
		if (b.when.empty()) b.when = f;
		out.push_back(b);
	}
	return out;
}

bool RestoreBackup(const std::string& file, bool deleteAdded, std::string* message)
{
	if (ImportWorking() || file.empty() || file.find_first_of("/\\") != std::string::npos)
		return false;
	const std::string path = BackupDir() + "\\" + file;
	if (!FileExists(path))
	{
		if (message) *message = "That backup is not there any more.";
		return false;
	}
	std::vector<std::string> added, replaced;
	{
		std::ifstream meta(W(MetaPathOf(file)), std::ios::binary);
		std::string line;
		while (meta && std::getline(meta, line))
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.rfind("Added=", 0) == 0) added.push_back(line.substr(6));
			else if (line.rfind("Replaced=", 0) == 0) replaced.push_back(line.substr(9));
		}
	}
	// Restoring is undoable too: what is here now is kept first (after taking the backup aside:
	// making a new one can retire the oldest).
	std::string when;
	for (const Backup& b : Backups()) if (b.file == file) when = b.when;
	const std::string aside = IniPath() + ".restore";
	if (!CopyFileW(W(path).c_str(), W(aside).c_str(), FALSE))
	{
		if (message) *message = "The backup could not be read.";
		return false;
	}
	const std::string undo = MakeBackup("Before restoring the backup of " + when);
	if (!MoveFileExW(W(aside).c_str(), W(IniPath()).c_str(), MOVEFILE_REPLACE_EXISTING))
	{
		DeleteFileW(W(aside).c_str());
		if (message) *message = "The backup could not be copied back.";
		return false;
	}
	// What the game's file table holds stays known (the backup's [Applied] is from back then).
	const std::map<int, std::string> applied = g_applied;
	const UiState ui = g_ui;
	Load();
	g_applied = applied;
	g_ui = ui;
	EnsureAutoPlaylists();
	ApplySongPaths();
	RebuildCds();
	// Songs of the user's an import put another song in place of: theirs back (touched, so the
	// conversion takes it again rather than keeping the other's).
	int putBack = 0;
	for (const std::string& r : replaced)
	{
		const size_t bar = r.find('|');
		if (bar == std::string::npos || r.find_first_of("/\\") < bar) continue;
		const std::string mine = CustomDir() + "\\" + r.substr(0, bar), aside = r.substr(bar + 1);
		if (!FileExists(aside) || !MoveFileExW(W(aside).c_str(), W(mine).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) continue;
		TouchFile(mine);
		++putBack;
	}
	if (putBack) GetMusicManager().RescanCustomMusic();
	int deleted = 0;
	if (deleteAdded)
		for (const std::string& name : added)
		{
			const std::string key = "song:" + name;
			bool used = false;
			// (The ready-made playlists hold every song: being in one does not keep it.)
			for (const Playlist& p : g_playlists) used = used || (!p.autoKind && std::find(p.items.begin(), p.items.end(), key) != p.items.end());
			for (const Replacement& r : g_replacements) used = used || r.cd == key;
			if (used || !FileExists(PathOfKey(key))) continue;
			DeleteSong(key);
			++deleted;
		}
	Changed();
	Save();
	LOG(1, "[Jukebox] restored backup %s (%d song(s) it had not deleted: %d); undo backup %s\n", file.c_str(), (int)added.size(), deleted, undo.c_str());
	if (message)
		*message = deleteAdded && deleted ? "Restored the backup from " + when + "; " + std::to_string(deleted) + " song(s) that import brought were deleted."
			: "Restored the backup from " + when + ".";
	return true;
}


// ---- Test commands (TestLink, dev builds; docs/TestLink.md) ----------------------------------

namespace
{
	ImportChoice ChoiceNamed(const std::string& n)
	{
		return n == "skip" ? ImportChoice::Skip : n == "replace" ? ImportChoice::Replace : n == "both" ? ImportChoice::KeepBoth
			: n == "merge" ? ImportChoice::Merge : ImportChoice::Add;
	}

	// Everything the Jukebox holds, one line each, for a test to compare before and after.
	void DumpState(const std::string& tag)
	{
		int mine = 0;
		for (const Cd& c : g_cds) mine += c.mine && !c.shared;
		LOG(1, "[JukeboxDump] %s: %d song(s) of yours, %d playlist(s), every match %d, %d replacement(s), %d folder(s), %d picture(s), %d name(s)\n",
			tag.c_str(), mine, (int)g_playlists.size(), g_everyMatch, (int)g_replacements.size(), (int)g_folders.size(), (int)g_arts.size(), (int)g_titles.size());
		for (size_t i = 0; i < g_playlists.size(); ++i)
			LOG(1, "[JukeboxDump]   playlist %d \"%s\"%s%s: %d CD(s), for %s\n", (int)i, g_playlists[i].name.c_str(), g_playlists[i].autoKind ? " (ready-made)" : "",
				(int)i == g_everyMatch ? " EVERY MATCH" : "", (int)g_playlists[i].items.size(), Join(g_playlists[i].playsFor, '|').c_str());
		for (const Replacement& r : g_replacements)
			LOG(1, "[JukeboxDump]   replace %s -> %s\n", r.target.c_str(), r.cd.c_str());
		for (const Folder& f : g_folders)
			LOG(1, "[JukeboxDump]   folder \"%s\": %d CD(s)\n", f.name.c_str(), (int)f.cds.size());
		for (const Cd& c : g_cds)
			if (c.mine && !c.shared) LOG(1, "[JukeboxDump]   song %s\n", c.key.c_str());
	}

	void RegisterTestCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy()) return;
		s_done = true;
		// "jukebox.dump [tag]": the whole state into the log ([JukeboxDump] lines).
		TestLink::RegisterCommand("jukebox.dump", [](const std::string& tag) { DumpState(tag); });
		// "jukebox.everymatch <key>|<key>|...": a playlist "Every match (test)" made of these, playing every match.
		TestLink::RegisterCommand("jukebox.everymatch", [](const std::string& args) {
			int index = -1;
			for (size_t i = 0; i < g_playlists.size(); ++i) if (g_playlists[i].name == "Every match (test)") index = (int)i;
			if (index < 0) index = AddPlaylist("Every match (test)");
			g_playlists[index].items.clear();
			for (const std::string& k : Split(args, '|')) InsertItem(index, -1, k);
			SetOrder(index, Order::InOrder);
			SetEveryMatchPlaylist(index);
		});
		// "jukebox.volume <cd key> <dB>": the CD's volume, as Apply in its options sets it.
		TestLink::RegisterCommand("jukebox.volume", [](const std::string& a) {
			const size_t sp = a.rfind(' ');
			if (sp == std::string::npos) return;
			const std::string key = a.substr(0, sp);
			const float db = (float)std::atof(a.c_str() + sp + 1);
			LOG(1, "[TestLink] volume %s: %+.1f dB -> %+.1f dB (adjustable %d, playing now %d)\n", key.c_str(),
				SongVolumeDb(key), db, (int)HasVolume(key), (int)CdPlayingNow(key));
			SetSongVolumeDb(key, db);
		});
		// "jukebox.gamevolume <0..100>": the player's music volume, as the game's options menu sets it.
		TestLink::RegisterCommand("jukebox.gamevolume", [](const std::string& a) { JukeboxPlayer::SetPlayerMusicVolumeForTest(std::atoi(a.c_str())); });
		// "jukebox.preview <cd key> <dB> [ms]": the volume slider held at that value (default 4 s).
		TestLink::RegisterCommand("jukebox.preview", [](const std::string& a) {
			const std::vector<std::string> w = Split(a, ' ');
			if (w.size() < 2) return;
			g_testPreview.key = w[0];
			g_testPreview.draft = (float)std::atof(w[1].c_str());
			g_testPreview.tick = GetTickCount() + (w.size() > 2 ? (DWORD)std::atoi(w[2].c_str()) : 4000u);
		});
		// "jukebox.volumes": every CD with a volume, what plays for it and its file, in the log.
		TestLink::RegisterCommand("jukebox.volumes", [](const std::string&) {
			for (const Cd& c : g_cds)
			{
				if (!HasVolume(c.key)) continue;
				const float db = SongVolumeDb(c.key);
				if (db == 0.0f) continue;
				LOG(1, "[TestLink] volume %s %+.1f dB, converting %d, plays %s%s%s\n", c.key.c_str(), db, (int)IsConverting(c.key),
					PacPathOf(c.key).c_str(), VolumeError(c.key).empty() ? "" : " - ", VolumeError(c.key).c_str());
			}
			BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
			for (const auto& kv : g_applied)
				LOG(1, "[TestLink] entry %d plays %s at %+.1f dB (state %d)\n", kv.first, kv.second.c_str(), brm.GetGainDb(kv.first), (int)brm.GetState(kv.first));
		});
		// "jukebox.atend <playlist index> loop|repeatlast": what the playlist does after its last song.
		TestLink::RegisterCommand("jukebox.atend", [](const std::string& a) {
			const std::vector<std::string> w = Split(a, ' ');
			if (w.size() != 2) return;
			const int index = std::atoi(w[0].c_str());
			if (index < 0 || index >= (int)g_playlists.size()) return;
			SetAtEnd(index, w[1] == "repeatlast" ? AtEnd::Stop : AtEnd::Loop);
			LOG(1, "[TestLink] playlist %d (%s) at its end: %s\n", index, g_playlists[index].name.c_str(), w[1].c_str());
		});
		// "jukebox.playsfor <ost key> <key>|<key>|...": a playlist "Plays for (test)" of these, in
		// order, looping, set to play in place of that game song; "jukebox.playsfor <ost key>" alone
		// takes it off again.
		TestLink::RegisterCommand("jukebox.playsfor", [](const std::string& a) {
			const size_t sp = a.find(' ');
			const std::string ost = a.substr(0, sp);
			int index = -1;
			for (size_t i = 0; i < g_playlists.size(); ++i) if (g_playlists[i].name == "Plays for (test)") index = (int)i;
			if (sp == std::string::npos) { if (index >= 0) SetPlaysFor(index, ost, false); return; }
			if (index < 0) index = AddPlaylist("Plays for (test)");
			g_playlists[index].items.clear();
			for (const std::string& k : Split(a.substr(sp + 1), '|')) InsertItem(index, -1, k);
			SetOrder(index, Order::InOrder);
			SetPlaysFor(index, ost, true);
			LOG(1, "[TestLink] playlist %d (%s) plays for %s: %d song(s)\n", index, g_playlists[index].name.c_str(), ost.c_str(), (int)g_playlists[index].items.size());
		});
		// "jukebox.setevery <playlist index | -1>"
		TestLink::RegisterCommand("jukebox.setevery", [](const std::string& a) { SetEveryMatchPlaylist(std::atoi(a.c_str())); });
		// "jukebox.importauto <path> [add|replace]": read it and apply the defaults (no window).
		TestLink::RegisterCommand("jukebox.importauto", [](const std::string& args) {
			std::string path = args, mode;
			const size_t sp = args.rfind(' ');
			if (sp != std::string::npos && (args.substr(sp + 1) == "add" || args.substr(sp + 1) == "replace")) { path = args.substr(0, sp); mode = args.substr(sp + 1); }
			if (!BeginImport(path)) { LOG(1, "[TestLink] importauto: refused\n"); return; }
			g_import.autoApply = true;
			g_import.plan.replaceMine = mode == "replace";
		});
		// The import window's choices: "jukebox.importmode add|replace", "jukebox.importchoice
		// <playlist|replacement|folder> <index|all> <add|skip|replace|both|merge>",
		// "jukebox.importevery 0|1", "jukebox.importlooks 0|1", "jukebox.importapply", "jukebox.importclose".
		TestLink::RegisterCommand("jukebox.importmode", [](const std::string& a) { SetImportMode(a == "replace"); });
		TestLink::RegisterCommand("jukebox.importchoice", [](const std::string& a) {
			ImportPlan* plan = CurrentImport();
			const std::vector<std::string> w = Split(a, ' ');
			if (!plan || w.size() != 3) return;
			if (w[1] == "all") { SetAllConflicts(ChoiceNamed(w[2])); return; }
			if (w[0] == "song")
			{
				const int i = std::atoi(w[1].c_str());
				if (i >= 0 && i < (int)plan->songs.size()) plan->songs[i].choice = ChoiceNamed(w[2]);
				ImportChanged();
				return;
			}
			std::vector<ImportItem>& items = w[0] == "playlist" ? plan->playlists : w[0] == "replacement" ? plan->replacements : plan->folders;
			const int i = std::atoi(w[1].c_str());
			if (i >= 0 && i < (int)items.size()) items[i].choice = ChoiceNamed(w[2]);
			ImportChanged();
		});
		TestLink::RegisterCommand("jukebox.importevery", [](const std::string& a) { if (ImportPlan* p = CurrentImport()) { p->everyMatch = a != "0"; ImportChanged(); } });
		TestLink::RegisterCommand("jukebox.importlooks", [](const std::string& a) { if (ImportPlan* p = CurrentImport()) { p->theirLooks = a != "0"; ImportChanged(); } });
		TestLink::RegisterCommand("jukebox.importapply", [](const std::string&) { const bool started = ApplyImport(); LOG(1, "[TestLink] importapply: %s\n", started ? "started" : "refused"); });
		TestLink::RegisterCommand("jukebox.importclose", [](const std::string&) { CloseImport(); });
		// "jukebox.backups": listed in the log; "jukebox.restore <file|latest> [keep]" (keep: the songs it brought stay).
		TestLink::RegisterCommand("jukebox.backups", [](const std::string&) {
			for (const Backup& b : Backups()) LOG(1, "[TestLink] backup %s: %s, %s, %d song(s) added after it%s\n", b.file.c_str(), b.when.c_str(), b.reason.c_str(), b.addedSongs, b.manual ? ", by hand" : "");
		});
		TestLink::RegisterCommand("jukebox.backupnow", [](const std::string&) {
			const std::string f = MakeBackupNow();
			LOG(1, "[TestLink] backupnow: %s\n", f.empty() ? "failed" : f.c_str());
		});
		TestLink::RegisterCommand("jukebox.restore", [](const std::string& a) {
			const std::vector<std::string> w = Split(a, ' ');
			std::string file = w.empty() ? std::string("latest") : w[0];
			const std::vector<Backup> all = Backups();
			if (file == "latest" && !all.empty()) file = all[0].file;
			std::string message;
			const bool ok = RestoreBackup(file, !(w.size() > 1 && w[1] == "keep"), &message);
			LOG(1, "[TestLink] restore %s: %s (%s)\n", file.c_str(), ok ? "done" : "refused", message.c_str());
		});
	}
}
bool ImportAnyFile(const std::string& path)
{
	const size_t dot = path.find_last_of('.');
	const std::string ext = dot == std::string::npos ? std::string() : Lower(path.substr(dot + 1));
	if (ext == kFileExtension || OldFormatOf(path))
		return BeginImport(path);
	SetFileMessage("Not a music file the Jukebox knows.", false);
	return false;
}

namespace
{
	void PollConvertWatch()
	{
		ConvertWatch& w = g_watch;
		if (!w.on || w.finished) return;
		MusicManager& mm = GetMusicManager();
		const DWORD now = GetTickCount();
		const bool loading = mm.IsCustomMusicLoading();
		if (loading)
		{
			int cur = 0, total = 0;
			mm.GetCustomMusicCounts(cur, total);
			if (cur != w.lastIndex)
			{
				// A step that took a while was a song converted (a cached one takes a moment).
				const double dt = (now - w.lastChange) / 1000.0;
				if (w.lastIndex >= 0 && cur > w.lastIndex && dt > 0.4) { ++w.slow; w.slowSecs += dt; }
				w.lastIndex = cur;
				w.lastChange = now;
			}
			w.current = mm.GetCustomMusicStatus();
		}
		if (loading || BgmReplacementManager::GetInstance().IsBusy()) { w.idleSince = 0; return; }
		if (!w.idleSince) { w.idleSince = now ? now : 1; return; }
		if (now - w.idleSince < 750) return;   // a scan asked for during the last one starts right after it
		w.finished = true;
		// A new song that never became a track could not be converted.
		for (const auto& f : w.fresh)
			if (TrackIdOf(f.first) < 0)
				g_import.report.failures.push_back(f.second + ": could not be converted for the game (DEBUG.txt says why)");
		LOG(1, "[Jukebox] import conversion done: %d new song(s), %d timed conversion(s) in %.1f s\n",
			(int)w.fresh.size(), w.slow, w.slowSecs);
		++g_import.revision;
	}
}

ImportProgress GetImportProgress()
{
	ImportProgress p;
	const DWORD now = GetTickCount();
	if (g_import.stage == ImportStage::Applying)
	{
		p.active = true;
		p.elapsed = (now - g_import.appliedTick) / 1000.0;
		if (g_import.progress)
		{
			p.done = g_import.progress->doneFiles;
			p.total = g_import.progress->totalFiles;
			p.current = g_import.progress->Current();
			p.fraction = g_import.progress->Fraction();
			const long long done = g_import.progress->doneBytes, total = g_import.progress->totalBytes;
			if (done > 0 && total > done && p.elapsed > 0.5) p.left = p.elapsed * (double)(total - done) / (double)done;
			else if (total > 0 && done >= total) p.left = 0.0;
		}
		return p;
	}
	const ConvertWatch& w = g_watch;
	if (!w.on) return p;
	p.converting = true;
	p.active = !w.finished;
	p.elapsed = ((w.finished && w.idleSince ? w.idleSince : now) - g_import.appliedTick) / 1000.0;
	p.total = (int)w.fresh.size();
	p.done = w.finished ? p.total : (std::min)(w.slow, p.total);
	p.current = w.finished ? std::string() : w.current;
	p.failures = g_import.report.failures;
	BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
	if (!w.finished && brm.IsBusy()) brm.GetBatchCounts(p.otherDone, p.otherTotal);
	if (w.finished) { p.fraction = 1.0f; p.left = 0.0; return p; }
	if (p.total > 0)
	{
		double partial = 0.0;
		if (w.slow > 0)
		{
			const double per = w.slowSecs / w.slow;
			const double inThis = (now - w.lastChange) / 1000.0;
			partial = (std::min)(0.95, inThis / per);
			const int remaining = (std::max)(0, p.total - w.slow);
			p.left = (std::max)(0.0, per * remaining - (remaining > 0 ? (std::min)(inThis, per * 0.95) : 0.0));
		}
		p.fraction = (float)(std::min)(1.0, (p.done + (p.done < p.total ? partial : 0.0)) / p.total);
	}
	else if (p.otherTotal > 0)
		p.fraction = brm.GetBatchProgress();
	return p;
}

std::string MakeBackupNow() { return ImportWorking() ? std::string() : MakeBackup("Made by hand", true); }

bool DeleteBackup(const std::string& file)
{
	if (file.empty() || file.find_first_of("/\\") != std::string::npos || !FileExists(BackupDir() + "\\" + file)) return false;
	DeleteFileW(W(BackupDir() + "\\" + file).c_str());
	DeleteFileW(W(MetaPathOf(file)).c_str());
	LOG(1, "[Jukebox] backup %s deleted\n", file.c_str());
	return true;
}

bool FileBusy(float* fraction)
{
	// Finish a job that is done (here, on the main thread).
	if (g_exportJob.valid() && g_exportJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		const MusicPackage::WriteResult r = g_exportJob.get();
		SetFileMessage(r.ok ? "Saved (" + std::to_string(r.songsWritten) + " file(s))." : "Could not save: " + r.error, r.ok);
	}
	PollImport();
	PollConvertWatch();
	const bool busy = g_exportJob.valid() || ImportWorking();
	if (fraction)
		*fraction = g_exportJob.valid() && g_fileProgress ? g_fileProgress->Fraction()
			: ImportWorking() && g_import.progress ? g_import.progress->Fraction() : 0.0f;
	return busy;
}

bool ConsumeFileMessage(std::string& message, bool& ok)
{
	if (!g_hasFileMessage) return false;
	g_hasFileMessage = false;
	message = g_fileMessage;
	ok = g_fileMessageOk;
	return true;
}
}
