#include "BgmReplacementManager.h"
#include <vector>
#include "CustomMusicConverter.h"
#include "PacFile.h"
#include "MusicManager.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Overlay/Logger/ImGuiLogger.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <atomic>
#include <memory>
#include <thread>
#include <unordered_map>
#include <objbase.h>

namespace
{
	// VA 0x9DC650 with the exe's 0x400000 image base. Must be computed from the module
	// base at runtime - the game relocates (observed loading at 0x470000).
	const uintptr_t kTableRva = 0x005DC650;

	const int kEntryCount = 175;
	// Rebellion III (Audio/RebellionIII.h) is listed and replaceable like a shipped song, but
	// it is no slot of the game's table: its "original" is the file the mod makes, and its
	// replacement is what the mod plays for it. An entry number past the table.
	const int kRebellionIIIIndex = kEntryCount;
	const char* kRebellionIIIDir = "BBCFIM_Music/RebellionIII";   // under the BGM folder

	// The file's name without .pac: the cue a .pac carries.
	std::string Stem(const std::string& fileName)
	{
		const size_t dot = fileName.rfind('.');
		return dot == std::string::npos ? fileName : fileName.substr(0, dot);
	}
	const int kBgmEntryCount = 160;

	// Replacements live in a subfolder of whichever directory holds the original, so no
	// shipped file is ever touched and Steam's file verification has nothing to restore.
	const char* kReplacementDir = "BBCFIM_Music";
	// A game song's own volume (SetTrackVolume): a copy made at that volume, beside it.
	const char* kVolumeDir = "BBCFIM_Volume";

	// A .pac source means the audio is transplanted rather than transcoded. The extension
	// carries that distinction on its own, which is why nothing extra has to be written to
	// the saved assignments for it to survive a restart.
	bool IsPacPath(const std::string& path)
	{
		if (path.size() < 4)
			return false;
		std::string tail = path.substr(path.size() - 4);
		for (char& c : tail) c = (char)tolower((unsigned char)c);
		return tail == ".pac";
	}

	// The two entries the game loads during its own boot, verified in the disassembly:
	// both are read from the function that also carries InitParticle / InitFade /
	// InitSystemFont / InitGameSystem, and are registered into fixed audio slots (6 and 7)
	// for the rest of the process. A table pointer written after that is never consulted,
	// so a swap to either only takes effect on the next launch.
	const int kCharaSelectIndex  = 72;   // 201_charaselect.pac, read only at 0x00483B55
	const int kRandomSelectIndex = 85;   // 251_rannyu.pac,      read only at 0x00483ACF

	// Only two prefixes are used for BGM; a track's original tells us which one applies.
	// These are relative to the GAME FOLDER, never to the working directory - see
	// GetGameDirectory() for why that distinction matters.
	const char* kBgmDir = "data/Sound/BGM";
	const char* kBgmEndDir = "data/sound/bgm_End";

	const char* kSettingsRelPath = "BBCF_IM/bgm_replacements.ini";


	// Astral Heat music is the one place where "replace the file" is not the whole story,
	// so the browser spells out where each of these is actually heard.
	//
	// Established from the disassembly (docs/Research/BgmReplacementFeasibility.md):
	// the per-match audio loader FUN_00555A20 reads a saved option (global 0x16BB0B0,
	// the Astral Heat BGM setting, menu id MOGO_AstralHeatBGM) and loads ONE set of three
	// according to its value - 0 -> the 603/604/605 set, 1 -> 600/601/602, 2 -> 606/607/608.
	// All three of the chosen set are loaded together and one is picked when the Astral
	// actually fires, so replacing all three of a set is the only way to be certain.
	//
	// 609/610/611 are referenced NOWHERE in the executable and are byte-identical copies
	// of 600/601/602 - dead weight, replacing them can never do anything.
	struct AstralInfo { const char* base; const char* name; const char* note; bool used; };
	const AstralInfo kAstralInfo[] = {
		{ "603_cs_astral_a", "Astral Finish - set 1, variant A", "Astral Heat BGM: 1st option", true },
		{ "604_cs_astral_b", "Astral Finish - set 1, variant B", "Astral Heat BGM: 1st option", true },
		{ "605_cs_astral_c", "Astral Finish - set 1, variant C", "Astral Heat BGM: 1st option", true },
		{ "600_astral_a",    "Astral Finish - set 2, variant A", "Astral Heat BGM: 2nd option", true },
		{ "601_astral_b",    "Astral Finish - set 2, variant B", "Astral Heat BGM: 2nd option", true },
		{ "602_astral_c",    "Astral Finish - set 2, variant C", "Astral Heat BGM: 2nd option", true },
		{ "606_v2_astral_a", "Astral Finish - set 3, variant A", "Astral Heat BGM: 3rd option", true },
		{ "607_v2_astral_b", "Astral Finish - set 3, variant B", "Astral Heat BGM: 3rd option", true },
		{ "608_v2_astral_c", "Astral Finish - set 3, variant C", "Astral Heat BGM: 3rd option", true },
		{ "609_cs_astral_a", "Astral Finish - unused copy A",    "", false },
		{ "610_cs_astral_b", "Astral Finish - unused copy B",    "", false },
		{ "611_cs_astral_c", "Astral Finish - unused copy C",    "", false },
	};

	void LogRepl(const char* fmt, ...)
	{
		char buf[512];
		va_list args;
		va_start(args, fmt);
		vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
		va_end(args);

		LOG(1, "[BgmReplace] %s", buf);
		if (g_imGuiLogger)
			g_imGuiLogger->Log("[BgmReplace] %s", buf);
	}

	// What the startup check costs (Initialize, on the mod's init thread, racing the game's boot
	// audio init). Only counts while Initialize runs; one summary line at its end. Every stat
	// and open here is a seek on a cold hard disk, so those are counted next to the time.
	struct StartupProbe
	{
		bool on = false;
		LARGE_INTEGER freq = {}, start = {};
		int stats = 0, opens = 0, listings = 0;
		unsigned long long bytes = 0;
		double catalogueMs = 0, loadMs = 0, volumesMs = 0, entriesMs = 0;
		double usableMs = 0, cueMs = 0, headroomMs = 0;
	};
	StartupProbe g_probe;

	double ProbeNow()
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		return g_probe.freq.QuadPart ? (double)now.QuadPart * 1000.0 / (double)g_probe.freq.QuadPart : 0.0;
	}

	// Adds the time of its scope to one of the probe's totals, while the probe is on.
	struct ProbeScope
	{
		double* total;
		double t0;
		explicit ProbeScope(double& into) : total(g_probe.on ? &into : nullptr), t0(g_probe.on ? ProbeNow() : 0.0) {}
		~ProbeScope() { if (total) *total += ProbeNow() - t0; }
	};

	void ProbeStat() { if (g_probe.on) ++g_probe.stats; }
	void ProbeOpen(unsigned long long bytes) { if (g_probe.on) { ++g_probe.opens; g_probe.bytes += bytes; } }
	// A text file read whole through an ifstream.
	void ProbeOpenWhole(std::ifstream& file)
	{
		if (!g_probe.on || !file.is_open())
			return;
		const std::streampos here = file.tellg();
		file.seekg(0, std::ios::end);
		ProbeOpen((unsigned long long)(long long)file.tellg());
		file.seekg(here);
	}

	// While Initialize runs, one directory read per folder stands in for a stat per file. On a
	// cold hard disk every stat is a seek to that file's MFT record (and the game is loading from
	// the same disk at the same time); a folder's index already carries every name and size, so
	// the BGM folder's ~200 files and every replacement in BBCFIM_Music cost one read each.
	// Outside Initialize every check is a fresh stat, as before.
	struct FolderListing
	{
		bool ok = false;
		std::unordered_map<std::wstring, unsigned long long> files;   // lower-case name -> size
	};
	bool g_useListings = false;
	std::unordered_map<std::wstring, FolderListing> g_listings;   // by lower-case folder path

	std::wstring LowerPathW(std::wstring s)
	{
		for (wchar_t& c : s)
			if (c == L'/')
				c = L'\\';
		if (!s.empty())
			CharLowerBuffW(&s[0], (DWORD)s.size());
		return s;
	}

	// Whether the folder holding `path` could be listed; if so, `listed` says whether `path` is
	// a file in it (not a folder) and `size` is its size.
	bool ListedFile(const std::string& path, bool& listed, unsigned long long& size)
	{
		listed = false;
		size = 0;
		std::wstring wide = utf8_to_utf16(path);
		for (wchar_t& c : wide)
			if (c == L'/')
				c = L'\\';
		const size_t slash = wide.find_last_of(L'\\');
		if (slash == std::wstring::npos || slash + 1 >= wide.size())
			return false;
		const std::wstring dir = wide.substr(0, slash);
		const std::wstring dirKey = LowerPathW(dir);
		auto at = g_listings.find(dirKey);
		if (at == g_listings.end())
		{
			FolderListing listing;
			WIN32_FIND_DATAW fd = {};
			HANDLE find = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
				FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
			if (g_probe.on)
				++g_probe.listings;
			if (find != INVALID_HANDLE_VALUE)
			{
				listing.ok = true;
				do
				{
					if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						continue;
					listing.files[LowerPathW(fd.cFileName)] =
						((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
				} while (FindNextFileW(find, &fd));
				FindClose(find);
			}
			at = g_listings.emplace(dirKey, std::move(listing)).first;
		}
		if (!at->second.ok)
			return false;
		auto file = at->second.files.find(LowerPathW(wide.substr(slash + 1)));
		if (file != at->second.files.end())
		{
			listed = true;
			size = file->second;
		}
		return true;
	}

	bool FileExists(const std::string& path)
	{
		bool listed = false;
		unsigned long long size = 0;
		if (g_useListings && ListedFile(path, listed, size))
			return listed;
		ProbeStat();
		WIN32_FILE_ATTRIBUTE_DATA info = {};
		// Wide: a source path can be any filename the user picked, including one outside
		// the system codepage.
		return GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &info) != 0 &&
			!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
	}

	std::string FileNameOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("/\\");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	// What a cue check found, in the words the log has always used.
	std::string CueVerdict(int tableIndex, const std::string& pacPath, const std::string& cue,
		const std::string& expected)
	{
		char buf[512];
		if (cue.empty())
			_snprintf_s(buf, _TRUNCATE, "Entry %d: WARNING could not read a cue name out of \"%s\" - if this "
				"track stays silent, that file is not a usable .pac\n", tableIndex, pacPath.c_str());
		else if (_stricmp(cue.c_str(), expected.c_str()) != 0)
			_snprintf_s(buf, _TRUNCATE, "Entry %d: WARNING cue mismatch - the file carries cue \"%s\" but the "
				"game will ask for \"%s\". It will load and play nothing. Rebuild this replacement.\n",
				tableIndex, cue.c_str(), expected.c_str());
		else
			_snprintf_s(buf, _TRUNCATE, "Entry %d: cue \"%s\" verified\n", tableIndex, cue.c_str());
		return buf;
	}

	// Kept free of anything needing unwinding so __try is legal here (C2712).
	bool ReadPointers(uintptr_t table, const char** out, int count)
	{
		__try
		{
			for (int i = 0; i < count; ++i)
				out[i] = *(const char**)(table + i * sizeof(char*));
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}
}


namespace
{
	// At process exit the static manager is destroyed after ExitProcess has already ended every
	// other thread, so a std::async future still running would wait in its destructor for a
	// thread that no longer exists - for ever (2026-12-14: the game stayed alive after closing
	// mid-conversion, main thread in ~MusicManager -> ~future -> condition_variable::wait).
	// A job still running is abandoned instead: moved into a future that is never destroyed.
	template <class T>
	void AbandonIfRunning(std::future<T>& f)
	{
		if (f.valid() && f.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			new std::future<T>(std::move(f));
	}
}

BgmReplacementManager::~BgmReplacementManager()
{
	AbandonIfRunning(m_inFlight);
	AbandonIfRunning(m_exportJob);
	AbandonIfRunning(m_importJob);
}

BgmReplacementManager& BgmReplacementManager::GetInstance()
{
	static BgmReplacementManager instance;
	return instance;
}

// ---------------------------------------------------------------------------------------
// Table access
// ---------------------------------------------------------------------------------------

bool BgmReplacementManager::SnapshotTable()
{
	HMODULE hMod = GetModuleHandleA(nullptr);
	if (!hMod)
	{
		LogRepl("BBCF.exe module not found - replacements unavailable\n");
		return false;
	}

	m_tableAddr = (uintptr_t)hMod + kTableRva;
	if (!ReadPointers(m_tableAddr, m_original, kEntryCount))
	{
		LogRepl("Could not read the filename table at 0x%p\n", (void*)m_tableAddr);
		m_tableAddr = 0;
		return false;
	}

	LogRepl("Filename table at 0x%p ([0]=\"%s\")\n", (void*)m_tableAddr,
		m_original[0] ? m_original[0] : "(null)");
	return true;
}

// Every table index carrying the same original filename as this one.
//
// The table is not one-entry-per-track: 205_abyss.pac occupies BOTH index 76 and index 109.
// Patching only the selected index means whichever one the game happens to read decides
// whether the replacement is heard, which is why Grim of Abyss reported as replaced and
// played the original. Nothing else in the table is duplicated, but keying off the filename
// rather than a hardcoded pair keeps this correct if that ever changes.
namespace
{
	// Where a track's folder is, relative to the BGM folder the game prefixes table strings
	// with: "" for the shipped songs, "BBCFIM_Music/RebellionIII/" for Rebellion III, and
	// "\x01" for one that cannot be described that way (the bgm_End folder).
	std::string RelDir(const BgmReplaceableTrack& track)
	{
		const std::string bgm = kBgmDir;
		if (track.originalDir == bgm)
			return std::string();
		if (track.originalDir.compare(0, bgm.size() + 1, bgm + "/") == 0)
			return track.originalDir.substr(bgm.size() + 1) + "/";
		return "\x01";
	}
}

std::vector<int> BgmReplacementManager::IndicesSharingFile(int tableIndex) const
{
	std::vector<int> out;
	if (tableIndex < 0 || tableIndex >= kEntryCount || !m_original[tableIndex])
		return out;

	for (int i = 0; i < kEntryCount; ++i)
	{
		if (m_original[i] && _stricmp(m_original[i], m_original[tableIndex]) == 0)
			out.push_back(i);
	}
	return out;
}

bool BgmReplacementManager::WritePointer(int tableIndex, const char* value)
{
	if (!m_tableAddr || tableIndex < 0 || tableIndex >= kEntryCount)
		return false;

	const uintptr_t slot = m_tableAddr + tableIndex * sizeof(char*);
	DWORD oldProtect = 0;
	if (!VirtualProtect((void*)slot, sizeof(char*), PAGE_READWRITE, &oldProtect))
	{
		LogRepl("VirtualProtect failed on entry %d (error %lu)\n", tableIndex, GetLastError());
		return false;
	}
	*(const char**)slot = value;
	DWORD ignored = 0;
	VirtualProtect((void*)slot, sizeof(char*), oldProtect, &ignored);
	return true;
}

// An override (SetOverride: the match's first song, a listening party's scene songs) stands
// above the entry's own replacement: whatever writes the entry while one is set - a conversion
// finishing, a replacement switched on or off, a random pick rebuilt - puts the override back
// over it. Before 12-15 those writes silently undid it (and SetOverride, seeing its path
// unchanged, never wrote it again).
bool BgmReplacementManager::ReassertOverride(int tableIndex)
{
	if (tableIndex < 0 || tableIndex >= kEntryCount || m_override[tableIndex].empty())
		return false;
	for (int other : IndicesSharingFile(tableIndex))
		WritePointer(other, m_override[tableIndex].c_str());
	WritePointer(tableIndex, m_override[tableIndex].c_str());
	return true;
}

bool BgmReplacementManager::ApplyPointer(int tableIndex)
{
	const bool applied = ApplyPointerOwn(tableIndex);
	ReassertOverride(tableIndex);
	return applied;
}

bool BgmReplacementManager::ApplyPointerOwn(int tableIndex)
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
		return false;

	// Switched off: the file is kept, the game keeps its own.
	if (!it->second.enabled)
	{
		RestorePointer(tableIndex);
		const bool usable = LooksLikeUsablePac(it->second.pacPath);
		it->second.state = usable ? BgmReplacementState::Off : BgmReplacementState::Missing;
		if (!usable)
			it->second.error = "The converted file is gone - use Rebuild to make it again";
		return false;
	}

	// The one rule that must never be broken: a table entry pointing at a file that isn't
	// there hangs the game during match load rather than falling back to silence.
	bool usableNow;
	{
		ProbeScope t(g_probe.usableMs);
		usableNow = LooksLikeUsablePac(it->second.pacPath);
	}
	if (!usableNow)
	{
		it->second.state = BgmReplacementState::Missing;
		it->second.error = "The converted file is missing - the original is being used instead";
		LogRepl("REFUSING to point entry %d at missing file \"%s\"\n",
			tableIndex, it->second.pacPath.c_str());
		RestorePointer(tableIndex);
		return false;
	}

	// Rebellion III has no table slot: being Active is what makes RebellionIII play it.
	if (tableIndex >= kEntryCount)
	{
		it->second.state = BgmReplacementState::Active;
		it->second.error.clear();
		return true;
	}

	// Point the entry back at the shipped string before touching the buffer it may
	// currently reference - reassigning m_owned frees that memory.
	// Verify the cue before trusting the file. A mismatch here is the difference between
	// "replaced" and "replaced and audible", and it is invisible at every other layer.
	//
	// It only ever warns - the entry is applied either way - so the saved replacements applied
	// at startup leave it to StartupFollowUp, off the init thread: opening every replacement
	// there was most of a cold boot's 16 s (2026-12-28, 54 replacements on a hard disk).
	const BgmReplaceableTrack* const verifyTrack = FindTrack(tableIndex);
	if (verifyTrack != nullptr)
	{
		if (m_applyingSavedAtStartup)
			QueueStartupCueCheck(tableIndex, it->second.pacPath, verifyTrack->baseName);
		else
			LogRepl("%s", CueVerdict(tableIndex, it->second.pacPath,
				ReadPacCueName(it->second.pacPath), verifyTrack->baseName).c_str());
	}

	it->second.appliedBeforeBoot = m_applyingSavedAtStartup;

	RestorePointer(tableIndex);
	m_owned[tableIndex] = it->second.relPath;

	// Duplicate entries share the primary's buffer; m_owned[tableIndex] outlives them
	// because it is a fixed array slot that only RestorePointer above ever reassigns.
	const std::vector<int> shared = IndicesSharingFile(tableIndex);
	for (int other : shared)
	{
		if (other == tableIndex)
			continue;
		if (WritePointer(other, m_owned[tableIndex].c_str()))
			LogRepl("Entry %d also carries \"%s\"; pointed it at the same replacement\n",
				other, m_original[other] ? m_original[other] : "(null)");
	}

	if (!WritePointer(tableIndex, m_owned[tableIndex].c_str()))
	{
		it->second.state = BgmReplacementState::Failed;
		it->second.error = "Could not write to the game's filename table";
		return false;
	}

	it->second.state = BgmReplacementState::Active;
	it->second.error.clear();
	LogRepl("Entry %d: \"%s\" -> \"%s\"\n", tableIndex,
		m_original[tableIndex] ? m_original[tableIndex] : "(null)", it->second.relPath.c_str());
	return true;
}

bool BgmReplacementManager::RestorePointer(int tableIndex)
{
	const bool restored = RestorePointerOwn(tableIndex);
	ReassertOverride(tableIndex);
	return restored;
}

bool BgmReplacementManager::RestorePointerOwn(int tableIndex)
{
	if (tableIndex < 0 || tableIndex >= kEntryCount)
		return false;

	// Restore the duplicates too, or undoing a replacement leaves the other entry pointing
	// at a buffer that is about to be reassigned.
	for (int other : IndicesSharingFile(tableIndex))
	{
		if (other != tableIndex)
			WritePointer(other, DefaultPointer(other));
	}
	return WritePointer(tableIndex, DefaultPointer(tableIndex));
}

int BgmReplacementManager::CatalogueIndexOf(int tableIndex) const
{
	if (FindTrack(tableIndex))
		return tableIndex;
	for (int other : IndicesSharingFile(tableIndex))
		if (FindTrack(other))
			return other;
	return -1;
}

const char* BgmReplacementManager::DefaultPointer(int tableIndex) const
{
	if (tableIndex < 0 || tableIndex >= kEntryCount)
		return nullptr;
	const int own = CatalogueIndexOf(tableIndex);
	auto v = own >= 0 ? m_trackVolume.find(own) : m_trackVolume.end();
	if (v != m_trackVolume.end() && v->second.ready && !m_volumeRel[own].empty())
		return m_volumeRel[own].c_str();
	return m_original[tableIndex];
}

bool BgmReplacementManager::AssignmentHoldsEntry(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it != m_assignments.end() && it->second.enabled && it->second.state == BgmReplacementState::Active;
}

// ---------------------------------------------------------------------------------------
// Catalogue
// ---------------------------------------------------------------------------------------

void BgmReplacementManager::BuildCatalogue()
{
	m_tracks.clear();

	// MusicManager already carries human-readable names and categories for the shipped
	// tracks; match them up by filename so the browser reads like a track list rather
	// than a list of .pac files.
	const auto& known = MusicManager::GetInstance().GetAllTracks();

	for (int i = 0; i < kBgmEntryCount; ++i)
	{
		const char* raw = m_original[i];
		if (!raw)
			continue;

		std::string fileName(raw);
		if (fileName.size() < 5)
			continue;
		// Voice entries are format strings, not real filenames; they never reach here
		// because they live past kBgmEntryCount, but guard anyway.
		if (fileName.find('%') != std::string::npos)
			continue;

		BgmReplaceableTrack track;
		track.tableIndex = i;
		track.fileName = fileName;
		track.baseName = fileName.substr(0, fileName.size() - 4);

		for (const auto& k : known)
		{
			const char* f = MusicManager::GetBgmFilename(k.id);
			if (f && _stricmp(f, track.baseName.c_str()) == 0)
			{
				track.displayName = k.name;
				track.category = k.category;
				break;
			}
		}
		for (const auto& info : kAstralInfo)
		{
			if (_stricmp(info.base, track.baseName.c_str()) != 0)
				continue;
			track.displayName = info.name;
			track.everUsed = info.used;
			track.usageNote = info.used
				? std::string("Plays on an Astral Finish. Used only when your ") + info.note +
				  " is selected in the game's Sound settings, and only one of the three "
				  "variants plays - replace all three of a set to be sure."
				: "The game never loads this file, so replacing it does nothing. It is a "
				  "leftover duplicate of set 2.";
			break;
		}

		// Load timing. Only two entries are genuinely boot-loaded, and they are the reason
		// this field exists: 201_charaselect and 251_rannyu are both read from the game's
		// boot init (the function carrying InitParticle / InitFade / InitSystemFont /
		// InitGameSystem) into fixed audio slots, and stay there for the whole process.
		// Everything else is loaded when the game next needs it, so the only question is
		// whether that is a match or a screen.
		if (i == kCharaSelectIndex || i == kRandomSelectIndex)
		{
			track.timing = BgmLoadTiming::GameRestart;
		}
		else if (_stricmp(track.category.c_str(), "btl") == 0 ||
			_stricmp(track.category.c_str(), "boss") == 0 ||
			_stricmp(track.category.c_str(), "old") == 0 ||
			_stricmp(track.category.c_str(), "astral") == 0)
		{
			track.timing = BgmLoadTiming::NextMatch;
		}
		else
		{
			track.timing = BgmLoadTiming::NextScreen;
		}

		if (track.displayName.empty())
			track.displayName = track.baseName;
		if (track.category.empty())
			track.category = "other";

		// Which folder ships this track decides where its replacement has to live, since
		// the game prefixes the table string differently for the two BGM directories.
		if (FileExists(GamePath(std::string(kBgmDir) + "/" + fileName)))
			track.originalDir = kBgmDir;
		else if (FileExists(GamePath(std::string(kBgmEndDir) + "/" + fileName)))
			track.originalDir = kBgmEndDir;

		// A duplicated filename is one track to the user, not two rows with the same name
		// that behave differently depending on which the game reads. ApplyPointer patches
		// every index sharing the file, so the first one stands for all of them.
		bool alreadyListed = false;
		for (const auto& existing : m_tracks)
		{
			if (_stricmp(existing.fileName.c_str(), track.fileName.c_str()) == 0)
			{
				alreadyListed = true;
				break;
			}
		}
		if (alreadyListed)
		{
			LogRepl("Entry %d duplicates \"%s\" (already listed); it will be patched "
			        "together with the first entry\n", i, fileName.c_str());
			continue;
		}

		m_tracks.push_back(track);
	}

	// Rebellion III, listed right after Rebellion II as if shipped. Its "original" is the file
	// the mod makes (RebellionIII::Prepare); its name keys the settings, its file name stays
	// Rebellion II's because the game finds a song by that cue.
	{
		BgmReplaceableTrack r3;
		r3.tableIndex = kRebellionIIIIndex;
		r3.fileName = "000_btl_rg.pac";
		r3.baseName = "RebellionIII";
		r3.displayName = "Rebellion III (Ragna)";
		r3.category = "btl";
		r3.timing = BgmLoadTiming::NextMatch;
		r3.originalDir = std::string(kBgmDir) + "/" + kRebellionIIIDir;
		auto at = std::find_if(m_tracks.begin(), m_tracks.end(), [](const BgmReplaceableTrack& t) { return t.tableIndex == 0; });
		m_tracks.insert(at == m_tracks.end() ? at : at + 1, r3);
	}

	int installed = 0;
	for (const auto& t : m_tracks)
		if (!t.originalDir.empty()) ++installed;
	LogRepl("Catalogue: %d tracks, %d installed and replaceable\n",
		(int)m_tracks.size(), installed);
}

const BgmReplaceableTrack* BgmReplacementManager::FindTrack(int tableIndex) const
{
	for (const auto& t : m_tracks)
		if (t.tableIndex == tableIndex)
			return &t;
	return nullptr;
}

// ---------------------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------------------

namespace
{
	// The startup work that never decides what the game reads, so Initialize does not wait for it
	// on the init thread (where it raced the game's boot audio init and held back settings,
	// language and palettes). The first Update starts it on its own thread and acts on the result:
	//   - every applied replacement's cue check (a warning only: the entry is applied either way);
	//   - every boosted replacement's and game-song volume copy's source check: a source changed or
	//     never measured since it was converted (FindBakeRoom), or one made before only part of a
	//     boost was baked (BakeRoomDb, 2026-12-20), is made again. Its file plays meanwhile, as it
	//     always did until the first Update queued the rebuild.
	struct StartupFollowUp
	{
		struct Cue { int index; std::string pac, expected; };
		struct Source { int index; std::string path; float db; };
		std::vector<Cue> cues;
		std::vector<Source> replacements;   // boosted replacements: their source song
		std::vector<Source> volumes;        // game songs' own volume copies: the shipped .pac
		// Results, read once `done` is set.
		std::vector<std::string> messages;
		std::vector<int> rebuild;
		std::vector<Source> remakeVolumes;
		double ms = 0.0;
		std::atomic<bool> done{ false };
	};
	StartupFollowUp g_followUpPending;            // filled by Initialize
	std::shared_ptr<StartupFollowUp> g_followUp;  // running, until Update has acted on it
	bool g_followUpStarted = false;
	bool g_followUpConsumed = false;
}

void BgmReplacementManager::QueueStartupCueCheck(int tableIndex, const std::string& pacPath, const std::string& expected)
{
	g_followUpPending.cues.push_back({ tableIndex, pacPath, expected });
}

void BgmReplacementManager::QueueStartupVolumeCheck(int tableIndex, const std::string& sourcePath, float db)
{
	g_followUpPending.volumes.push_back({ tableIndex, sourcePath, db });
}

void BgmReplacementManager::Initialize()
{
	if (m_initialized)
		return;
	QueryPerformanceFrequency(&g_probe.freq);
	g_probe.on = true;
	g_useListings = true;
	const double probeStart = ProbeNow();
	if (!SnapshotTable())
	{
		g_probe.on = false;
		g_useListings = false;
		return;
	}

	{
		ProbeScope t(g_probe.catalogueMs);
		BuildCatalogue();
	}
	m_initialized = true;

	{
		ProbeScope t(g_probe.loadMs);
		Load();
	}

	// Re-validate every saved assignment against disk before touching a single pointer.
	m_applyingSavedAtStartup = true;
	// The game songs' own volumes first: their copies are what an entry with no replacement
	// points at, so they must be in place before the game's boot reads 201_charaselect.
	{
		ProbeScope t(g_probe.volumesMs);
		LoadTrackVolumes();
	}
	const double entriesStart = ProbeNow();
	for (auto& entry : m_assignments)
	{
		bool usable;
		{
			ProbeScope t(g_probe.usableMs);
			usable = LooksLikeUsablePac(entry.second.pacPath);
		}
		if (usable)
		{
			ApplyPointer(entry.first);
			// Whether it has to be made again (its source changed, or it predates split boosts)
			// is StartupFollowUp's question: it never changes what the game reads now.
			if (entry.second.gainDb > 0.0f)
				g_followUpPending.replacements.push_back({ entry.first, entry.second.sourcePath, entry.second.gainDb });
		}
		else
		{
			entry.second.state = BgmReplacementState::Missing;
			entry.second.error = FileExists(entry.second.sourcePath)
				? "The converted file is gone - use Rebuild to make it again"
				: "Both the converted file and the original MP3 are gone";
			LogRepl("Entry %d assignment is stale (\"%s\")\n",
				entry.first, entry.second.pacPath.c_str());
		}
	}

	m_applyingSavedAtStartup = false;
	g_probe.entriesMs = ProbeNow() - entriesStart;
	g_useListings = false;
	g_listings.clear();

	LogRepl("Initialized: %d assignment(s), %d active\n",
		GetAssignedCount(), GetActiveCount());
	g_probe.on = false;
	LogRepl("Startup check: %.0f ms on the init thread (catalogue %.0f, saved lists %.0f, volumes %.0f, "
		"entries %.0f: file checks %.0f, cue reads %.0f, source checks %.0f); %d stats, %d folder reads, %d opens, "
		"%llu bytes read; %d cue check(s) and %d source check(s) left for after boot\n",
		ProbeNow() - probeStart, g_probe.catalogueMs, g_probe.loadMs, g_probe.volumesMs, g_probe.entriesMs,
		g_probe.usableMs, g_probe.cueMs, g_probe.headroomMs, g_probe.stats, g_probe.listings, g_probe.opens, g_probe.bytes,
		(int)g_followUpPending.cues.size(), (int)(g_followUpPending.replacements.size() + g_followUpPending.volumes.size()));
}

bool BgmReplacementManager::LooksLikeUsablePac(const std::string& path)
{
	// Only a yes is taken from the folder listing: anything it calls missing or too small is
	// asked again with a stat, so the listing can never make the startup refuse a file the
	// stat would have accepted.
	{
		bool listed = false;
		unsigned long long size = 0;
		if (g_useListings && ListedFile(path, listed, size) && listed && size >= 1024)
			return true;
	}
	ProbeStat();
	WIN32_FILE_ATTRIBUTE_DATA info = {};
	if (!GetFileAttributesExW(utf8_to_utf16(path).c_str(), GetFileExInfoStandard, &info))
		return false;
	if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		return false;
	// A real BGM .pac is hundreds of KB; anything tiny is a truncated or bogus write.
	return info.nFileSizeHigh > 0 || info.nFileSizeLow >= 1024;
}

// Reads the cue name out of a .pac's FPAC file table.
//
// This is the one property a replacement must get right and the only one nothing checked.
// The game asks XACT for a cue named exactly the original base filename, so a .pac whose
// internal name is anything else loads without error and then silently plays nothing - or
// leaves whatever was already registered playing, which reads as "the replacement did not
// apply" with no failure anywhere to point at.
//
// Layout (see BuildFpacContainer, verified against all 186 shipped files), after
// PacFile has taken off the DFASFPAC envelope a repacked .pac may be wearing:
//   +0x00 "FPAC"; +0x04 dataStart; +0x08 totalSize; +0x0C fileCount; +0x10 = 1;
//   +0x14 nameField; file table at +0x20, first entry's name is "<cue>.xsb".
std::string BgmReplacementManager::ReadPacCueName(const std::string& path)
{
	std::ifstream file(utf8_to_utf16(path).c_str(), std::ios::binary);
	if (!file)
		return std::string();

	char header[0x20] = {};
	file.read(header, sizeof(header));
	ProbeOpen((unsigned long long)file.gcount());
	if (file.gcount() != (std::streamsize)sizeof(header))
		return std::string();

	// A compressed .pac tells us nothing until it is inflated, so that one goes the long
	// way round: read the whole file and unwrap it. Only files a music mod (or a repack
	// tool) produced land here; the mod's own output is always bare FPAC.
	std::vector<unsigned char> inflated;
	if (PacFile::IsCompressed(header, sizeof(header)))
	{
		file.close();
		if (!PacFile::Read(path, inflated, nullptr) || inflated.size() < sizeof(header))
			return std::string();
		if (g_probe.on) g_probe.bytes += (unsigned long long)inflated.size();
		memcpy(header, inflated.data(), sizeof(header));
	}
	if (memcmp(header, "FPAC", 4) != 0)
		return std::string();

	unsigned int nameField = 0;
	memcpy(&nameField, header + 0x14, sizeof(nameField));
	if (nameField == 0 || nameField > 256)
		return std::string();

	std::vector<char> name(nameField + 1, '\0');
	if (!inflated.empty())
	{
		if (inflated.size() < sizeof(header) + nameField)
			return std::string();
		memcpy(name.data(), inflated.data() + sizeof(header), nameField);
	}
	else
	{
		file.read(name.data(), nameField);
		if (g_probe.on) g_probe.bytes += (unsigned long long)file.gcount();
		if (file.gcount() <= 0)
			return std::string();
	}

	std::string sub(name.data());
	const size_t dot = sub.rfind('.');
	return (dot == std::string::npos) ? sub : sub.substr(0, dot);
}

// ---------------------------------------------------------------------------------------
// Conversion queue
// ---------------------------------------------------------------------------------------

void BgmReplacementManager::StartNextJob()
{
	if (m_inFlight.valid() || m_pending.empty())
		return;

	const Job job = m_pending.front();
	m_pending.pop_front();
	m_inFlightJob = job;
	m_convertingIndex = job.volumeCopy ? -1 : job.tableIndex;

	if (job.volumeCopy)
		LogRepl("Making \"%s\" at %+.1f dB (its own volume)...\n", FileNameOf(job.mp3Path).c_str(), job.gainDb);
	else
		LogRepl("Converting \"%s\" for entry %d%s...\n",
			FileNameOf(job.mp3Path).c_str(), job.tableIndex,
			IsPacPath(job.mp3Path) && job.gainDb != 0.0f ? " at its volume" : "");

	// Off the game thread: a full-length transcode takes seconds and would otherwise
	// stall the render loop.
	m_inFlight = std::async(std::launch::async, [job]() {
		JobResult result;
		result.tableIndex = job.tableIndex;
		result.volumeCopy = job.volumeCopy;
		result.gainDb = job.gainDb;
		std::string error;
		// The converters catch everything themselves; this is the last line. Anything
		// thrown here would come out of m_inFlight.get() on the game's main thread, where
		// BBCF's WinMain catch(...) ends the game.
		try {

		if (IsPacPath(job.mp3Path) && job.gainDb == 0.0f)
		{
			// A .pac source is transplanted whole: no decode, no gain, and so no headroom
			// or tag to report. It is also near-instant, but it still goes through the job
			// queue so it shares one state machine with everything else. One with a volume
			// (a game song's own, 2026-12-18) is decoded and converted at it instead, below:
			// AudioDecode reads the game's .pac files.
			result.ok = BuildReplacementPacFromPac(job.mp3Path, job.originalPac, job.outPac, &error);
		}
		else
		{
			float tagGain = 0.0f;
			result.ok = ConvertAudioToReplacementPac(job.mp3Path, job.gainDb, job.originalPac, job.outPac,
				&error, &result.headroomDb, &tagGain);
			result.tagGainDb = tagGain;
			result.hasTagGain = (tagGain != 0.0f);
		}
		} catch (const std::bad_alloc&) {
			result.ok = false;
			error = kConvertOutOfMemory;
		} catch (...) {
			result.ok = false;
			error = "The conversion failed";
		}

		result.error = error;
		return result;
	});
}

void BgmReplacementManager::Update()
{
	if (!m_initialized)
		return;

	// Initialize's follow-up (StartupFollowUp): on its own thread from the first frame, so the
	// game thread only acts on what it found.
	if (!g_followUpStarted)
	{
		g_followUpStarted = true;
		auto job = std::make_shared<StartupFollowUp>();
		job->cues.swap(g_followUpPending.cues);
		job->replacements.swap(g_followUpPending.replacements);
		job->volumes.swap(g_followUpPending.volumes);
		g_followUp = job;
		// Detached, owning its own copy: never joined, so a quit while it runs cannot wait on it.
		std::thread([job]() {
			LARGE_INTEGER freq, t0, t1;
			QueryPerformanceFrequency(&freq);
			QueryPerformanceCounter(&t0);
			try
			{
				for (const auto& c : job->cues)
					job->messages.push_back(CueVerdict(c.index, c.pac, ReadPacCueName(c.pac), c.expected));
				float room = 0.0f;
				for (const auto& r : job->replacements)
					if (!FindBakeRoom(r.path, room))
						job->rebuild.push_back(r.index);
				for (const auto& v : job->volumes)
					if (!FindBakeRoom(v.path, room))
						job->remakeVolumes.push_back(v);
			}
			catch (...)
			{
				// Out of memory at worst: what was found so far is acted on.
			}
			QueryPerformanceCounter(&t1);
			job->ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
			job->done = true;
		}).detach();
	}
	if (g_followUp && g_followUp->done)
	{
		const std::shared_ptr<StartupFollowUp> job = g_followUp;
		g_followUp.reset();
		g_followUpConsumed = true;
		for (const auto& m : job->messages)
			LogRepl("%s", m.c_str());
		LogRepl("Startup follow-up: %d cue check(s), %d source check(s) in %.0f ms off the game thread\n",
			(int)job->cues.size(), (int)(job->replacements.size() + job->volumes.size()), job->ms);
		// Boosted replacements made before only part of a boost was baked (BakeRoomDb, 2026-12-20),
		// or whose source changed since: made again, so the rest can be played on top.
		for (int index : job->rebuild)
		{
			auto it = m_assignments.find(index);
			if (it == m_assignments.end() || !(it->second.gainDb > 0.0f))
				continue;   // removed, or no longer boosted, since boot
			LogRepl("Entry %d was made at %+.1f dB before boosts were split: made again\n", index, GetGainDb(index));
			Retry(index);
		}
		for (const auto& v : job->remakeVolumes)
		{
			auto it = m_trackVolume.find(v.index);
			const BgmReplaceableTrack* track = FindTrack(v.index);
			if (it == m_trackVolume.end() || it->second.gainDb != v.db || !track)
				continue;   // its volume changed since boot: that change already queued its copy
			LogRepl("Track %d (%s) was made at %+.1f dB before boosts were split: made again\n", v.index, track->baseName.c_str(), v.db);
			QueueVolumeCopy(v.index);
		}
	}

	// Rebellion III's volume copy waits for its own file, which the mod makes on first use.
	{
		static DWORD s_lastLook = 0;
		const DWORD now = GetTickCount();
		if (now - s_lastLook > 2000)
		{
			s_lastLook = now;
			std::vector<int> ready;
			for (const auto& kv : m_trackVolume)
				if (kv.second.waitingForSource)
				{
					const BgmReplaceableTrack* track = FindTrack(kv.first);
					if (track && LooksLikeUsablePac(GamePath(track->originalDir + "/" + track->fileName)))
						ready.push_back(kv.first);
				}
			for (int index : ready)
				QueueVolumeCopy(index);
		}
	}

	// Replacements converted while conversions wrote PCM (the Linux format, or the setting
	// forcing it) are ~10 times the size of WMA ones, and a 32-bit game holds a whole song in
	// memory: once per session, those are converted again in the format used now.
	//
	// The check itself runs on its own thread: asking Media Foundation for its encoders (the
	// first use loads it) and reading the header of every replacement took ~150-250 ms of the
	// game thread on the first frame after the title appeared. The game thread only retries
	// what it found, and only entries still pointing at the file that was checked.
	struct FormatCheck
	{
		std::vector<std::pair<int, std::string>> candidates;   // table index, pac path
		std::vector<std::pair<int, std::string>> stale;
		std::atomic<bool> done{ false };
	};
	static bool s_formatChecked = false;
	static std::shared_ptr<FormatCheck> s_formatCheck;
	// After the startup follow-up has queued its rebuilds, so one stale file is not converted twice.
	if (!s_formatChecked && g_followUpConsumed && m_pending.empty() && !m_inFlight.valid())
	{
		s_formatChecked = true;
		auto check = std::make_shared<FormatCheck>();
		for (const auto& kv : m_assignments)
			if (kv.second.state == BgmReplacementState::Active && !kv.second.sourcePath.empty() && !IsPacPath(kv.second.sourcePath))
				check->candidates.emplace_back(kv.first, kv.second.pacPath);
		s_formatCheck = check;
		// Detached, owning its own copy: never joined, so a quit while it runs cannot wait on it.
		std::thread([check]() {
			// Media Foundation wants COM on the thread that asks it.
			const bool com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
			if (ConverterWritesWma())
				for (const auto& c : check->candidates)
					if (PacWaveFormatTag(c.second) == 0)
						check->stale.push_back(c);
			if (com)
				CoUninitialize();
			check->done = true;
		}).detach();
	}
	if (s_formatCheck && s_formatCheck->done)
	{
		std::vector<int> stale;
		for (const auto& c : s_formatCheck->stale)
		{
			auto it = m_assignments.find(c.first);
			if (it != m_assignments.end() && it->second.state == BgmReplacementState::Active && it->second.pacPath == c.second)
				stale.push_back(c.first);
		}
		s_formatCheck.reset();
		if (!stale.empty())
			LogRepl("%d replacement(s) were converted as PCM; converting them again as WMA\n", (int)stale.size());
		for (int index : stale)
			Retry(index);
	}

	if (m_inFlight.valid() &&
		m_inFlight.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
	{
		const JobResult result = m_inFlight.get();
		m_convertingIndex = -1;

		if (result.volumeCopy)
		{
			auto v = m_trackVolume.find(result.tableIndex);
			if (!result.ok && result.error == kConvertOutOfMemory && m_inFlightJob.attempts < 2 &&
				v != m_trackVolume.end() && v->second.gainDb == result.gainDb)
			{
				Job again = m_inFlightJob;
				++again.attempts;
				m_pending.push_back(again);
				LogRepl("Track %d's volume copy ran out of memory; trying it again later\n", result.tableIndex);
			}
			else
			{
				++m_batchDone;
				FinishVolumeJob(result);
			}
			StartNextJob();
			FinishPackJobs();
			if (!IsBusy() && m_batchTotal != 0)
			{
				m_batchTotal = 0;
				m_batchDone = 0;
			}
			return;
		}

		// Out of memory is a moment, not a verdict: the song goes to the back of the queue
		// and is tried again once the others are done and their buffers are gone.
		auto waiting = m_assignments.find(result.tableIndex);
		if (!result.ok && result.error == kConvertOutOfMemory && m_inFlightJob.attempts < 2 &&
			waiting != m_assignments.end() && waiting->second.state == BgmReplacementState::Converting)
		{
			Job again = m_inFlightJob;
			++again.attempts;
			m_pending.push_back(again);
			LogRepl("Entry %d ran out of memory converting; trying it again later (attempt %d)\n",
				result.tableIndex, again.attempts + 1);
			StartNextJob();
			FinishPackJobs();
			return;
		}
		++m_batchDone;

		auto it = m_assignments.find(result.tableIndex);
		if (it != m_assignments.end() && result.headroomDb > -1000.0f)
		{
			it->second.headroomDb = result.headroomDb;
			it->second.tagGainDb = result.tagGainDb;
			it->second.hasTagGain = result.hasTagGain;
		}

		if (it == m_assignments.end())
		{
			// Unassigned while it was converting - clean up what the worker wrote.
			const BgmReplaceableTrack* track = FindTrack(result.tableIndex);
			if (result.ok && track && !track->originalDir.empty())
			{
				const std::string stray =
					GamePath(track->originalDir + "/" + kReplacementDir + "/" + track->fileName);
				DeleteFileA(stray.c_str());
				LogRepl("Entry %d was undone mid-conversion; removed \"%s\"\n",
					result.tableIndex, stray.c_str());
			}
		}
		else
		{
			if (result.ok)
			{
				ApplyPointer(result.tableIndex);
			}
			else
			{
				it->second.state = BgmReplacementState::Failed;
				it->second.error = result.error.empty()
					? "Could not convert that file" : result.error;
				LogRepl("Entry %d conversion FAILED: %s\n",
					result.tableIndex, it->second.error.c_str());
			}
		}
		Save();
	}

	StartNextJob();
	FinishPackJobs();

	if (!IsBusy() && m_batchTotal != 0)
	{
		m_batchTotal = 0;
		m_batchDone = 0;
	}
}

int BgmReplacementManager::GetQueueLength() const
{
	return (int)m_pending.size() + (m_inFlight.valid() ? 1 : 0);
}

float BgmReplacementManager::GetBatchProgress() const
{
	if (m_batchTotal <= 0)
		return 1.0f;
	const float p = (float)m_batchDone / (float)m_batchTotal;
	return p < 0.0f ? 0.0f : (p > 1.0f ? 1.0f : p);
}

// ---------------------------------------------------------------------------------------
// Assignment
// ---------------------------------------------------------------------------------------

void BgmReplacementManager::Assign(int tableIndex, const std::string& mp3Path, const float* gainDb)
{
	if (!m_initialized)
		return;

	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (!track)
		return;

	if (!track->everUsed)
	{
		Assignment bad;
		bad.sourcePath = mp3Path;
		bad.state = BgmReplacementState::Unavailable;
		bad.error = "The game never loads this track, so replacing it would do nothing";
		m_assignments[tableIndex] = bad;
		return;
	}

	if (track->originalDir.empty())
	{
		Assignment bad;
		bad.sourcePath = mp3Path;
		bad.state = BgmReplacementState::Unavailable;
		bad.error = "This track isn't installed, so there's nothing to replace";
		m_assignments[tableIndex] = bad;
		return;
	}

	if (!FileExists(mp3Path))
	{
		Assignment bad;
		bad.sourcePath = mp3Path;
		bad.state = BgmReplacementState::Failed;
		bad.error = "That file no longer exists";
		m_assignments[tableIndex] = bad;
		return;
	}

	const std::string outDir = GamePath(track->originalDir + "/" + kReplacementDir);
	CreateDirectoryA(outDir.c_str(), NULL);

	// Whatever a track is given, the song stays in the library for reuse.
	RememberInLibrary(mp3Path);

	// Carry the gain over when this is a re-conversion of the same file - that is what
	// SetGain and Retry both go through. A genuinely new song starts on auto again.
	float carriedGain = 0.0f;
	if (gainDb)
	{
		carriedGain = *gainDb;
	}
	else
	{
		auto prior = m_assignments.find(tableIndex);
		if (prior != m_assignments.end() && prior->second.sourcePath == mp3Path)
			carriedGain = prior->second.gainDb;
	}

	Assignment assignment;
	assignment.sourcePath = mp3Path;
	assignment.gainDb = carriedGain;
	{
		// A volume change or rebuild of a switched-off replacement leaves it off.
		auto prior = m_assignments.find(tableIndex);
		if (prior != m_assignments.end() && prior->second.sourcePath == mp3Path)
			assignment.enabled = prior->second.enabled;
	}
	assignment.pacPath = outDir + "/" + track->fileName;
	assignment.relPath = RelDir(*track) + kReplacementDir + "/" + track->fileName;
	assignment.state = BgmReplacementState::Converting;
	m_assignments[tableIndex] = assignment;

	// Put the shipped filename back while the new file is being written, so the entry is
	// never pointing at a half-written .pac.
	RestorePointer(tableIndex);

	Job job;
	job.tableIndex = tableIndex;
	job.mp3Path = mp3Path;
	job.originalPac = GamePath(track->originalDir + "/" + track->fileName);
	job.outPac = assignment.pacPath;
	job.gainDb = assignment.gainDb;
	m_pending.push_back(job);

	if (m_batchTotal == 0)
		m_batchDone = 0;
	++m_batchTotal;

	Save();
	StartNextJob();
}

float BgmReplacementManager::GetHeadroomDb(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it == m_assignments.end() ? -1000.0f : it->second.headroomDb;
}

bool BgmReplacementManager::GetTagGainDb(int tableIndex, float& outGainDb) const
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end() || !it->second.hasTagGain)
		return false;
	outGainDb = it->second.tagGainDb;
	return true;
}

float BgmReplacementManager::GetGainDb(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it == m_assignments.end() ? 0.0f : it->second.gainDb;
}

void BgmReplacementManager::SetGainDb(int tableIndex, float gainDb)
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
		return;
	if (it->second.gainDb == gainDb)
		return; // nothing to re-encode for

	it->second.gainDb = gainDb;
	const std::string source = it->second.sourcePath;
	if (source.empty())
	{
		Save();
		return;
	}
	// Assign() carries the gain we just stored forward into the new job.
	Assign(tableIndex, source);
}

void BgmReplacementManager::AssignFromVanilla(int tableIndex, int sourceTableIndex, const float* gainDb)
{
	if (!m_initialized)
		return;

	const BgmReplaceableTrack* source = FindTrack(sourceTableIndex);
	const BgmReplaceableTrack* target = FindTrack(tableIndex);
	if (!source || !target)
		return;

	// Compared by filename rather than by index: a couple of entries share one file
	// (205_abyss.pac has two), and standing a track in for itself would build a copy of the
	// original and call it a replacement.
	if (source->fileName == target->fileName)
		return;

	if (source->originalDir.empty())
	{
		// Nothing on disk to take the audio from. Assign() reports the mirror of this for
		// the target, so say it about the source here rather than failing a job later.
		Assignment bad;
		bad.state = BgmReplacementState::Failed;
		bad.error = "\"" + source->displayName + "\" isn't installed, so its music can't be copied";
		m_assignments[tableIndex] = bad;
		return;
	}

	Assign(tableIndex, GamePath(source->originalDir + "/" + source->fileName), gainDb);
}

bool BgmReplacementManager::IsPacSource(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it != m_assignments.end() && IsPacPath(it->second.sourcePath);
}

void BgmReplacementManager::Retry(int tableIndex)
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
		return;
	const std::string source = it->second.sourcePath;
	if (!source.empty())
		Assign(tableIndex, source);
}

void BgmReplacementManager::Unassign(int tableIndex)
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
		return;

	RestorePointer(tableIndex);

	// Cancel any queued conversion for this track, or the worker would write the file
	// back out after we deleted it. A job already in flight can't be cancelled, but
	// Update() drops results whose assignment has gone.
	for (auto it2 = m_pending.begin(); it2 != m_pending.end(); )
		it2 = (it2->tableIndex == tableIndex && !it2->volumeCopy) ? m_pending.erase(it2) : it2 + 1;

	// Drop the converted file too, so removing a replacement really does leave the game
	// folder as it was.
	if (!it->second.pacPath.empty())
		DeleteFileA(it->second.pacPath.c_str());

	LogRepl("Entry %d restored to \"%s\"\n", tableIndex,
		tableIndex < kEntryCount && m_original[tableIndex] ? m_original[tableIndex] : "(original)");

	m_assignments.erase(it);
	Save();
}

bool BgmReplacementManager::IsEnabled(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it != m_assignments.end() && it->second.enabled;
}

void BgmReplacementManager::SetEnabled(int tableIndex, bool enabled)
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end() || it->second.enabled == enabled)
		return;
	it->second.enabled = enabled;
	// Mid-conversion the finished job applies (or not) by the flag; nothing to do now.
	if (it->second.state != BgmReplacementState::Converting &&
		it->second.state != BgmReplacementState::Failed &&
		it->second.state != BgmReplacementState::Unavailable)
	{
		ApplyPointer(tableIndex); // restores the original instead while switched off
	}
	LogRepl("Entry %d switched %s\n", tableIndex, enabled ? "on" : "off");
	Save();
}

void BgmReplacementManager::UnassignAll()
{
	std::vector<int> indices;
	for (const auto& entry : m_assignments)
		indices.push_back(entry.first);
	for (int index : indices)
		Unassign(index);
	// Every song is now replacing nothing, so none of them stays in the list.
	m_library.clear();
	Save();
}

// ---------------------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------------------

BgmReplacementState BgmReplacementManager::GetState(int tableIndex) const
{
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
	{
		if (track && (track->originalDir.empty() || !track->everUsed))
			return BgmReplacementState::Unavailable;
		return BgmReplacementState::Original;
	}
	return it->second.state;
}

std::string BgmReplacementManager::GetSourceName(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end())
		return std::string();

	const std::string fileName = FileNameOf(it->second.sourcePath);

	// A shipped track standing in for another was chosen by its name in the picker, so
	// report it that way rather than as "012_btl_xx.pac", which is not what the user picked
	// and not something they can recognise. Foreign .pacs have no catalogue entry and keep
	// their filename, which is the best label available for them.
	if (IsPacPath(fileName))
	{
		for (const BgmReplaceableTrack& track : m_tracks)
		{
			if (track.fileName == fileName && !track.displayName.empty())
				return track.displayName;
		}
	}

	return fileName;
}

std::string BgmReplacementManager::GetSourcePath(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it == m_assignments.end() ? std::string() : it->second.sourcePath;
}

std::string BgmReplacementManager::GetError(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	return it == m_assignments.end() ? std::string() : it->second.error;
}

int BgmReplacementManager::GetActiveCount() const
{
	int n = 0;
	for (const auto& entry : m_assignments)
		if (entry.second.state == BgmReplacementState::Active) ++n;
	return n;
}

std::string BgmReplacementManager::GetActiveReplacementPlayPath(const std::string& baseName,
	bool mustBeWhatTheGameLoaded) const
{
	if (!m_initialized || baseName.empty())
		return std::string();

	for (const auto& track : m_tracks)
	{
		if (_stricmp(track.baseName.c_str(), baseName.c_str()) != 0)
			continue;

		// The path returned here is relative to kBgmDir, so a track shipped in the other
		// BGM folder cannot be described by it. Those are menu/ending tracks the jukebox
		// does not play, and answering with a path into the wrong folder would be worse
		// than answering with nothing.
		if (RelDir(track) == "\x01")
			return std::string();

		// An override (Rebellion III standing in for Rebellion II) is what plays while it is
		// set, the user's own replacement or not.
		if (track.tableIndex < kEntryCount && !m_override[track.tableIndex].empty())
		{
			std::string path = m_override[track.tableIndex];
			const size_t dot = path.rfind('.');
			return dot == std::string::npos ? path : path.substr(0, dot);
		}

		// The song's own volume copy, when nothing stands in for it (or the replacement is
		// switched off): what the table holds for it then.
		auto volumeCopy = [&]() -> std::string {
			auto v = m_trackVolume.find(track.tableIndex);
			if (v == m_trackVolume.end() || !v->second.ready)
				return std::string();
			if (mustBeWhatTheGameLoaded && track.timing == BgmLoadTiming::GameRestart && !v->second.appliedBeforeBoot)
				return std::string();
			return RelDir(track) + kVolumeDir + "/" + Stem(track.fileName);
		};
		const auto it = m_assignments.find(track.tableIndex);
		if (it == m_assignments.end() || it->second.state != BgmReplacementState::Active || !it->second.enabled)
			return volumeCopy();
		if (mustBeWhatTheGameLoaded && !IsLiveNow(track.tableIndex))
			return volumeCopy();

		return RelDir(track) + kReplacementDir + "/" + Stem(track.fileName);
	}
	return std::string();
}

bool BgmReplacementManager::HasActiveReplacement(const std::string& baseName,
	bool mustBeWhatTheGameLoaded) const
{
	return !GetActiveReplacementPlayPath(baseName, mustBeWhatTheGameLoaded).empty();
}

std::vector<BgmReplacementManager::ActiveReplacement>
BgmReplacementManager::GetActiveReplacements() const
{
	std::vector<ActiveReplacement> result;
	if (!m_initialized)
		return result;

	for (const auto& track : m_tracks)
	{
		// Same restriction as GetActiveReplacementPlayPath: the path is relative to kBgmDir,
		// so a track shipped in the other folder cannot be described by one.
		if (RelDir(track) == "\x01")
			continue;
		const auto it = m_assignments.find(track.tableIndex);
		if (it == m_assignments.end())
			continue;
		// Converting counts as listable, on one condition. A gain change re-converts, and
		// dropping the row for those few seconds would take it out from under the volume
		// popup that started it - and out from under the player, if it was playing. The
		// converter writes a .tmp and moves it into place, so the file already there stays
		// whole and playable the entire time. Requiring the file is what keeps a
		// first-time conversion, which has nothing on disk yet, from being offered.
		const bool listable = it->second.state == BgmReplacementState::Active ||
			it->second.state == BgmReplacementState::Converting;
		if (!listable || !FileExists(it->second.pacPath))
			continue;

		ActiveReplacement entry;
		entry.tableIndex = track.tableIndex;
		entry.baseName = track.baseName;
		entry.relPathNoExt = RelDir(track) + kReplacementDir + "/" + Stem(track.fileName);
		entry.trackName = track.displayName;
		entry.sourceName = GetSourceName(track.tableIndex);
		result.push_back(std::move(entry));
	}
	return result;
}

unsigned int BgmReplacementManager::GetActiveSignature() const
{
	if (!m_initialized)
		return 0;

	// Order-independent would be enough, but the walk is in table order anyway, so this
	// also catches a swap that keeps the count the same.
	unsigned int signature = 2166136261u;
	for (const auto& entry : m_assignments)
	{
		if (entry.second.state != BgmReplacementState::Active &&
			entry.second.state != BgmReplacementState::Converting)
			continue;
		// The state is mixed in as well as the index, so a first-time conversion finishing
		// is seen (its row could not be listed while it had no file yet). A gain change
		// therefore also re-publishes, which costs one rebuild and changes nothing about
		// the row - the point is only that it does not disappear.
		signature = (signature ^ static_cast<unsigned int>(entry.first)) * 16777619u;
		signature = (signature ^ static_cast<unsigned int>(entry.second.state)) * 16777619u;
	}
	// A game song's volume copy made or made again (a new volume) is a change too: the screen
	// playing that song takes it, and the Jukebox's lists point at it.
	for (const auto& entry : m_trackVolume)
	{
		if (!entry.second.ready)
			continue;
		unsigned int bits = 0;
		memcpy(&bits, &entry.second.builtDb, sizeof(bits));
		signature = (signature ^ static_cast<unsigned int>(0x40000 + entry.first)) * 16777619u;
		signature = (signature ^ bits) * 16777619u;
	}
	return signature;
}

bool BgmReplacementManager::IsLiveNow(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	if (it == m_assignments.end() || it->second.state != BgmReplacementState::Active)
		return false;

	const BgmReplaceableTrack* const track = FindTrack(tableIndex);
	if (track == nullptr)
		return false;

	// Everything except the boot-loaded pair is read fresh each time the game needs it, so
	// the pointer being set is enough; the row's timing line says when that next happens.
	if (track->timing != BgmLoadTiming::GameRestart)
		return true;

	return it->second.appliedBeforeBoot;
}

int BgmReplacementManager::GetAssignedCount() const
{
	return (int)m_assignments.size();
}

std::string BgmReplacementManager::GetOriginalPreviewPath(int tableIndex) const
{
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (!track || track->originalDir.empty())
		return std::string();
	// MusicManager's preview builds "data/Sound/BGM/<rel>.pac", so bgm_End tracks would
	// need a different prefix than it supports; only offer BGM-folder originals.
	if (RelDir(*track) == "\x01")
		return std::string();
	return RelDir(*track) + Stem(track->fileName);
}

std::string BgmReplacementManager::GetReplacementPreviewPath(int tableIndex) const
{
	auto it = m_assignments.find(tableIndex);
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (it == m_assignments.end() || !track || RelDir(*track) == "\x01")
		return std::string();
	if (!LooksLikeUsablePac(it->second.pacPath))
		return std::string();
	return RelDir(*track) + kReplacementDir + "/" + Stem(track->fileName);
}

// ---------------------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------------------

void BgmReplacementManager::Save()
{
	CreateDirectoryA(GamePath("BBCF_IM").c_str(), NULL); // absent on a fresh install

	std::ofstream file(GamePath(kSettingsRelPath));
	if (!file.is_open())
	{
		LogRepl("Could not write %s\n", GamePath(kSettingsRelPath).c_str());
		return;
	}

	file << "# BGM replacements. Each line is a shipped track and the song standing in\n";
	file << "# for it. Delete a line to put that track back to normal.\n";
	file << "[Replacements]\n";
	for (const auto& entry : m_assignments)
	{
		const BgmReplaceableTrack* track = FindTrack(entry.first);
		if (!track || entry.second.sourcePath.empty())
			continue;
		file << track->baseName << "=" << entry.second.sourcePath << "\n";
	}

	// Kept in its own section so that an ini written by an older build - which had no
	// concept of gain - still loads, and so a hand-edited file can drop the section
	// entirely to go back to automatic levelling.
	file << "\n";
	file << "# Playback gain per track. \"auto\" levels the song against the rest of the\n";
	file << "# game's music; a number is a manual offset in dB.\n";
	file << "[Gain]\n";
	for (const auto& entry : m_assignments)
	{
		const BgmReplaceableTrack* track = FindTrack(entry.first);
		if (!track || entry.second.sourcePath.empty())
			continue;
		file << track->baseName << "=" << entry.second.gainDb << "\n";
	}

	// Replacements switched off. An older build does not know the section and plays them.
	file << "\n";
	file << "# Replacements that are switched off: kept, but the original plays.\n";
	file << "[Off]\n";
	for (const auto& entry : m_assignments)
	{
		const BgmReplaceableTrack* track = FindTrack(entry.first);
		if (track && !entry.second.sourcePath.empty() && !entry.second.enabled)
			file << track->baseName << "=1\n";
	}

	// Songs brought in, used or not. Older builds skip a section they do not know, so
	// this file still loads in them, minus the songs that replace nothing.
	file << "\n";
	file << "# Every song in the library, in the order it was added.\n";
	file << "[Library]\n";
	for (const std::string& song : m_library)
		file << "song=" << song << "\n";

	// Builds before 9.0 rewrite this file without sections they do not know: when this one is
	// missing, the replacements were changed by such a build and the Jukebox takes them in.
	file << "\n";
	file << "# Written by Improvement Mod 9.0 or later (the Jukebox).\n";
	file << "[Jukebox]\n";
	file << "Written=1\n";
}

void BgmReplacementManager::Load()
{
	std::ifstream file(GamePath(kSettingsRelPath));
	if (!file.is_open())
		return;
	ProbeOpenWhole(file);
	m_fileLoaded = true;

	std::string line;
	std::string section;
	bool sawLibrary = false;
	while (std::getline(file, line))
	{
		if (line.empty() || line[0] == '#' || line[0] == ';')
			continue;
		if (line.front() == '[' && line.back() == ']')
		{
			section = line.substr(1, line.size() - 2);
			sawLibrary = sawLibrary || section == "Library";
			m_stampSeen = m_stampSeen || section == "Jukebox";
			continue;
		}
		if (section == "Library")
		{
			if (line.compare(0, 5, "song=") == 0 && line.size() > 5)
				RememberInLibrary(line.substr(5));
			continue;
		}
		if (section != "Replacements" && section != "Gain" && section != "Off")
			continue;

		const size_t eq = line.find('=');
		if (eq == std::string::npos)
			continue;

		const std::string baseName = line.substr(0, eq);
		const std::string source = line.substr(eq + 1);

		const BgmReplaceableTrack* track = nullptr;
		for (const auto& t : m_tracks)
		{
			if (_stricmp(t.baseName.c_str(), baseName.c_str()) == 0) { track = &t; break; }
		}
		if (!track || track->originalDir.empty())
		{
			LogRepl("Saved replacement for unknown or missing track \"%s\" - ignored\n",
				baseName.c_str());
			continue;
		}

		if (section == "Off")
		{
			auto existing = m_assignments.find(track->tableIndex);
			if (existing != m_assignments.end())
				existing->second.enabled = source != "1" ? true : false;
			continue;
		}

		if (section == "Gain")
		{
			// [Gain] is written after [Replacements], so the assignment already exists.
			auto existing = m_assignments.find(track->tableIndex);
			if (existing == m_assignments.end())
				continue;
			// "auto" is what an older build wrote for the automatic levelling that no
			// longer exists; treat it as no adjustment rather than failing to load.
			existing->second.gainDb = (_stricmp(source.c_str(), "auto") == 0)
				? 0.0f : (float)atof(source.c_str());
			continue;
		}

		Assignment assignment;
		assignment.sourcePath = source;
		assignment.pacPath = GamePath(track->originalDir + "/" + kReplacementDir + "/" + track->fileName);
		assignment.relPath = RelDir(*track) + kReplacementDir + "/" + track->fileName;
		assignment.state = BgmReplacementState::Missing;
		m_assignments[track->tableIndex] = assignment;
	}

	// Every song in use is in the library: a file from before the library existed starts it
	// from its assignments, and one from before game tracks could be songs gains those.
	const size_t listed = m_library.size();
	for (const auto& entry : m_assignments)
		RememberInLibrary(entry.second.sourcePath);
	if (m_library.size() != listed)
		LogRepl("Added %d song(s) in use to the library%s\n", (int)(m_library.size() - listed),
			sawLibrary ? "" : " (first load since the library existed)");
	// And only songs in use: an earlier build kept songs that replace nothing.
	const size_t inUse = std::count_if(m_library.begin(), m_library.end(), [&](const std::string& song) {
		for (const auto& entry : m_assignments)
		{
			if (_stricmp(entry.second.sourcePath.c_str(), song.c_str()) == 0)
				return true;
		}
		return false;
	});
	if (inUse != m_library.size())
	{
		LogRepl("Dropped %d song(s) that replace nothing from the list\n", (int)(m_library.size() - inUse));
		m_library.erase(std::remove_if(m_library.begin(), m_library.end(), [&](const std::string& song) {
			for (const auto& entry : m_assignments)
			{
				if (_stricmp(entry.second.sourcePath.c_str(), song.c_str()) == 0)
					return false;
			}
			return true;
		}), m_library.end());
	}
}

// ---------------------------------------------------------------------------------------
// Song library
// ---------------------------------------------------------------------------------------

int BgmReplacementManager::VanillaTrackForSource(const std::string& path) const
{
	if (!IsPacPath(path))
		return -1;
	// Either slash: a game file picked in a file dialog comes with backslashes, the mod's own
	// with GamePath's forward ones (2026-12-15: such a source read as a song of the user's).
	auto flat = [](std::string p) { std::replace(p.begin(), p.end(), '/', '\\'); return p; };
	const std::string wanted = flat(path);
	for (const auto& track : m_tracks)
	{
		if (!track.originalDir.empty() &&
			_stricmp(flat(GamePath(track.originalDir + "/" + track.fileName)).c_str(), wanted.c_str()) == 0)
			return track.tableIndex;
	}
	return -1;
}

void BgmReplacementManager::RememberInLibrary(const std::string& path)
{
	if (path.empty())
		return;
	for (const std::string& song : m_library)
	{
		if (_stricmp(song.c_str(), path.c_str()) == 0)
			return;
	}
	m_library.push_back(path);
}

std::vector<BgmReplacementManager::LibrarySong> BgmReplacementManager::GetLibrary() const
{
	std::vector<LibrarySong> songs;
	for (const std::string& path : m_library)
	{
		LibrarySong song;
		song.path = path;
		song.vanillaTrack = VanillaTrackForSource(path);
		const BgmReplaceableTrack* vanilla = song.vanillaTrack >= 0 ? FindTrack(song.vanillaTrack) : nullptr;
		song.name = vanilla ? vanilla->displayName : FileNameOf(path);
		song.exists = FileExists(path);
		for (const auto& entry : m_assignments)
		{
			if (_stricmp(entry.second.sourcePath.c_str(), path.c_str()) == 0)
				song.replaces.push_back(entry.first);
		}
		songs.push_back(song);
	}
	return songs;
}

int BgmReplacementManager::AddToLibrary(const std::vector<std::string>& paths)
{
	const size_t before = m_library.size();
	for (const std::string& path : paths)
		RememberInLibrary(path);
	const int added = (int)(m_library.size() - before);
	if (added > 0)
	{
		LogRepl("Added %d song(s) to the library\n", added);
		Save();
	}
	return added;
}

std::string BgmReplacementManager::AddVanillaToLibrary(int sourceTableIndex)
{
	const BgmReplaceableTrack* track = FindTrack(sourceTableIndex);
	if (!track || track->originalDir.empty())
		return std::string();
	const std::string path = GamePath(track->originalDir + "/" + track->fileName);
	AddToLibrary({ path });
	return path;
}

void BgmReplacementManager::AssignSong(int tableIndex, const std::string& path, const float* gainDb)
{
	const int vanilla = VanillaTrackForSource(path);
	if (vanilla >= 0)
		AssignFromVanilla(tableIndex, vanilla, gainDb);
	else
		Assign(tableIndex, path, gainDb);
}

int BgmReplacementManager::PruneLibrary(const std::vector<std::string>& keep)
{
	const size_t before = m_library.size();
	m_library.erase(std::remove_if(m_library.begin(), m_library.end(), [&](const std::string& song) {
		for (const std::string& k : keep)
		{
			if (_stricmp(k.c_str(), song.c_str()) == 0)
				return false;
		}
		for (const auto& entry : m_assignments)
		{
			if (_stricmp(entry.second.sourcePath.c_str(), song.c_str()) == 0)
				return false;
		}
		return true;
	}), m_library.end());
	const int removed = (int)(before - m_library.size());
	if (removed > 0)
	{
		LogRepl("Took %d song(s) that replace nothing out of the list\n", removed);
		Save();
	}
	return removed;
}

std::vector<int> BgmReplacementManager::GetRebuildableTracks() const
{
	std::vector<int> tracks;
	for (const auto& entry : m_assignments)
	{
		const BgmReplacementState state = entry.second.state;
		if ((state == BgmReplacementState::Missing || state == BgmReplacementState::Failed) &&
			!entry.second.sourcePath.empty() && FileExists(entry.second.sourcePath))
			tracks.push_back(entry.first);
	}
	return tracks;
}

void BgmReplacementManager::RemoveFromLibrary(const std::string& path)
{
	std::vector<int> users;
	for (const auto& entry : m_assignments)
	{
		if (_stricmp(entry.second.sourcePath.c_str(), path.c_str()) == 0)
			users.push_back(entry.first);
	}
	for (int index : users)
		Unassign(index);
	m_library.erase(std::remove_if(m_library.begin(), m_library.end(),
		[&](const std::string& song) { return _stricmp(song.c_str(), path.c_str()) == 0; }), m_library.end());
	LogRepl("Removed \"%s\" from the library (%d replacement(s) undone)\n", path.c_str(), (int)users.size());
	Save();
}

// ---------------------------------------------------------------------------------------
// Packs
// ---------------------------------------------------------------------------------------

namespace
{
	const char* const kPackKind = "music replacement pack";

	std::string LowerKey(std::string p)
	{
		for (char& c : p) c = (char)tolower((unsigned char)c);
		return p;
	}
}

void BgmReplacementManager::WriteSetup(MusicPackage::Manifest& manifest, std::vector<MusicPackage::SongFile>& songs,
	const std::string& prefix) const
{
	std::map<std::string, int> songNumber;   // lower-cased path -> its number in the file
	for (const std::string& song : m_library)
	{
		// A game track is on every copy of the game; the file only names it.
		const int vanilla = VanillaTrackForSource(song);
		if (vanilla >= 0)
		{
			manifest.Add(prefix + "GameTracks", FindTrack(vanilla)->baseName, "1");
			continue;
		}
		const int n = (int)songs.size() + 1;
		songs.push_back({ song, MusicPackage::ArchiveNameFor(n, song) });
		songNumber[LowerKey(song)] = n;
		manifest.Add(prefix + "Songs", std::to_string(n), FileNameOf(song));
	}
	for (const auto& entry : m_assignments)
	{
		const BgmReplaceableTrack* track = FindTrack(entry.first);
		if (!track || entry.second.sourcePath.empty())
			continue;
		const int vanilla = VanillaTrackForSource(entry.second.sourcePath);
		std::string value;
		if (vanilla >= 0)
		{
			value = "vanilla:" + FindTrack(vanilla)->baseName;
		}
		else
		{
			auto it = songNumber.find(LowerKey(entry.second.sourcePath));
			if (it == songNumber.end())
				continue; // cannot happen: every assigned song is in the library
			value = "song:" + std::to_string(it->second);
		}
		manifest.Add(prefix + "Replacements", track->baseName, value);
		manifest.Add(prefix + "Gain", track->baseName, std::to_string(entry.second.gainDb));
		if (!entry.second.enabled)
			manifest.Add(prefix + "Off", track->baseName, "1");
	}
}

void BgmReplacementManager::AddSetupDestinations(const MusicPackage::Manifest& manifest, const std::string& prefix,
	const std::string& fileStem, std::map<std::string, std::string>& destinations)
{
	std::string dir = GamePath("BBCF_IM\\MusicPacks\\" + MusicPackage::SafeFileName(fileStem));
	std::replace(dir.begin(), dir.end(), '/', '\\');
	for (const auto& entry : manifest.Section(prefix + "Songs"))
	{
		destinations[MusicPackage::ArchiveNameFor(atoi(entry.first.c_str()), entry.second)] =
			dir + "\\" + MusicPackage::SafeFileName(entry.second);
	}
}

BgmReplacementManager::SetupResult BgmReplacementManager::ApplySetup(const MusicPackage::ReadResult& result,
	const std::string& prefix, bool replaceEverything)
{
	SetupResult out;
	const MusicPackage::Manifest& manifest = result.manifest;
	const auto trackNamed = [&](const std::string& baseName) -> const BgmReplaceableTrack* {
		for (const auto& t : m_tracks)
		{
			if (_stricmp(t.baseName.c_str(), baseName.c_str()) == 0)
				return &t;
		}
		return nullptr;
	};

	std::map<std::string, std::string> songPath;   // song number -> extracted file
	for (const auto& entry : manifest.Section(prefix + "Songs"))
	{
		auto it = result.extracted.find(MusicPackage::ArchiveNameFor(atoi(entry.first.c_str()), entry.second));
		if (it != result.extracted.end())
			songPath[entry.first] = it->second;
	}
	out.songs = (int)songPath.size();

	// What the file asks for, track by track.
	struct Wanted
	{
		std::string source;
		float gain = 0.0f;
		bool on = true;
	};
	std::map<int, Wanted> wanted;
	for (const auto& entry : manifest.Section(prefix + "Replacements"))
	{
		const BgmReplaceableTrack* track = trackNamed(entry.first);
		if (!track || track->originalDir.empty() || !track->everUsed)
		{
			++out.skipped;
			continue;
		}
		Wanted want;
		const std::string& value = entry.second;
		if (value.compare(0, 8, "vanilla:") == 0)
		{
			const BgmReplaceableTrack* source = trackNamed(value.substr(8));
			if (!source || source->originalDir.empty())
			{
				++out.skipped;
				continue;
			}
			want.source = GamePath(source->originalDir + "/" + source->fileName);
		}
		else if (value.compare(0, 5, "song:") == 0)
		{
			auto it = songPath.find(value.substr(5));
			if (it == songPath.end())
			{
				++out.skipped;
				continue;
			}
			want.source = it->second;
		}
		else
		{
			++out.skipped;
			continue;
		}
		want.gain = (float)atof(manifest.Get(prefix + "Gain", entry.first, "0").c_str());
		want.on = manifest.Get(prefix + "Off", entry.first) != "1";
		wanted[track->tableIndex] = want;
	}

	if (replaceEverything)
	{
		std::vector<int> stale;
		for (const auto& entry : m_assignments)
		{
			if (wanted.find(entry.first) == wanted.end())
				stale.push_back(entry.first);
		}
		for (int index : stale)
			Unassign(index);
		m_library.clear();
	}

	for (const auto& entry : manifest.Section(prefix + "Songs"))
	{
		auto it = songPath.find(entry.first);
		if (it != songPath.end())
			RememberInLibrary(it->second);
	}
	for (const auto& entry : manifest.Section(prefix + "GameTracks"))
	{
		const BgmReplaceableTrack* track = trackNamed(entry.first);
		if (track && !track->originalDir.empty())
			RememberInLibrary(GamePath(track->originalDir + "/" + track->fileName));
	}

	for (const auto& entry : wanted)
	{
		const Wanted& want = entry.second;
		RememberInLibrary(want.source);
		auto current = m_assignments.find(entry.first);
		const bool alreadyThere = current != m_assignments.end() &&
			_stricmp(current->second.sourcePath.c_str(), want.source.c_str()) == 0 &&
			current->second.gainDb == want.gain &&
			(current->second.state == BgmReplacementState::Active || current->second.state == BgmReplacementState::Off ||
			 current->second.state == BgmReplacementState::Converting);
		if (!alreadyThere)
			Assign(entry.first, want.source, &want.gain);
		SetEnabled(entry.first, want.on);
		++out.applied;
	}
	// A file can list songs that replace nothing; the list only holds songs in use.
	PruneLibrary();
	Save();
	return out;
}

bool BgmReplacementManager::ExportPack(const std::string& path)
{
	if (!m_initialized || IsPackBusy())
		return false;

	MusicPackage::Manifest manifest;
	manifest.Add("Package", "Kind", kPackKind);
	manifest.Add("Package", "Format", "1");
	manifest.Add("Package", "Name", MusicPackage::StemOf(path));

	std::vector<MusicPackage::SongFile> songs;
	WriteSetup(manifest, songs, "");

	m_packPath = path;
	m_packProgress = std::make_shared<MusicPackage::Progress>();
	m_exportJob = MusicPackage::WriteAsync(path, manifest, songs, kPackKind, m_packProgress);
	LogRepl("Exporting %d song(s) and %d replacement(s) to \"%s\"\n",
		(int)songs.size(), (int)manifest.Section("Replacements").size(), path.c_str());
	return true;
}

bool BgmReplacementManager::ImportPack(const std::string& path, bool replaceEverything)
{
	if (!m_initialized || IsPackBusy())
		return false;
	m_packPath = path;
	m_importReplace = replaceEverything;
	// Each pack gets a folder of its own, so two packs with a song of the same name keep
	// both, and importing the same pack again reuses what is already there.
	const std::string stem = MusicPackage::StemOf(path);
	m_packProgress = std::make_shared<MusicPackage::Progress>();
	m_importJob = MusicPackage::ReadAsync(path, kPackKind, [stem](const MusicPackage::Manifest& manifest) {
		std::map<std::string, std::string> destinations;
		AddSetupDestinations(manifest, "", stem, destinations);
		return destinations;
	}, m_packProgress);
	LogRepl("Importing \"%s\" (%s)\n", path.c_str(), replaceEverything ? "replacing everything" : "added on top");
	return true;
}

bool BgmReplacementManager::GetPackProgress(bool& exporting, int& done, int& total, float& fraction) const
{
	if (!IsPackBusy() || !m_packProgress)
		return false;
	exporting = m_exportJob.valid();
	done = m_packProgress->doneFiles.load();
	total = m_packProgress->totalFiles.load();
	fraction = m_packProgress->Fraction();
	return true;
}

void BgmReplacementManager::FinishPackJobs()
{
	if (m_exportJob.valid() && m_exportJob.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
	{
		const MusicPackage::WriteResult result = m_exportJob.get();
		if (!result.ok)
			SetPackMessage("Could not export: " + result.error, false);
		else if (!result.missingSongs.empty())
			SetPackMessage("Exported " + std::to_string(result.songsWritten) + " song(s) to " + FileNameOf(m_packPath) +
				". Left out " + std::to_string(result.missingSongs.size()) + " that are no longer on disk.", false);
		else
			SetPackMessage("Exported " + std::to_string(result.songsWritten) + " song(s) to " + FileNameOf(m_packPath) + ".", true);
	}

	if (!m_importJob.valid() || m_importJob.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
		return;
	const MusicPackage::ReadResult result = m_importJob.get();
	if (!result.ok)
	{
		SetPackMessage("Could not import " + FileNameOf(m_packPath) + ": " + result.error, false);
		return;
	}

	const SetupResult applied = ApplySetup(result, "", m_importReplace);
	std::string message = "Imported " + FileNameOf(m_packPath) + ": " + std::to_string(applied.songs) +
		" song(s), " + std::to_string(applied.applied) + " replacement(s)";
	if (applied.skipped > 0)
		message += ", " + std::to_string(applied.skipped) + " skipped (tracks not on this copy of the game)";
	SetPackMessage(message + ".", applied.skipped == 0);
}

void BgmReplacementManager::SetPackMessage(const std::string& message, bool ok)
{
	LogRepl("%s\n", message.c_str());
	m_packMessage = message;
	m_packMessageOk = ok;
	m_hasPackMessage = true;
}

bool BgmReplacementManager::ConsumePackMessage(std::string& message, bool& ok)
{
	if (!m_hasPackMessage)
		return false;
	message = m_packMessage;
	ok = m_packMessageOk;
	m_hasPackMessage = false;
	return true;
}

namespace
{
	int TableIndexOf(const std::vector<BgmReplaceableTrack>& tracks, const std::string& fileName)
	{
		for (const BgmReplaceableTrack& t : tracks)
			if (_stricmp(t.fileName.c_str(), fileName.c_str()) == 0)
				return t.tableIndex;
		return -1;
	}
}

bool BgmReplacementManager::SetOverride(const std::string& fileName, const std::string& relPath)
{
	const int index = TableIndexOf(m_tracks, fileName);
	if (index < 0 || index >= kEntryCount)
		return false;
	if (m_override[index] == relPath)
		return true;
	m_override[index] = relPath;
	for (int other : IndicesSharingFile(index))
		WritePointer(other, m_override[index].c_str());
	WritePointer(index, m_override[index].c_str());
	LogRepl("Entry %d: override -> \"%s\"\n", index, relPath.c_str());
	return true;
}

void BgmReplacementManager::ClearOverride(const std::string& fileName)
{
	const int index = TableIndexOf(m_tracks, fileName);
	if (index < 0 || index >= kEntryCount || m_override[index].empty())
		return;
	// What applies normally goes back first, then the string the entry pointed at is freed
	// (taken out of m_override first, so putting the entry back does not reassert it).
	std::string old;
	old.swap(m_override[index]);
	if (m_assignments.count(index))
		ApplyPointer(index);
	else
		RestorePointer(index);
	old.clear();
	LogRepl("Entry %d: override cleared\n", index);
}

std::string BgmReplacementManager::OverrideOf(const std::string& fileName) const
{
	const int index = TableIndexOf(m_tracks, fileName);
	return index < 0 || index >= kEntryCount ? std::string() : m_override[index];
}

std::string BgmReplacementManager::CurrentTablePath(const std::string& fileName) const
{
	const int index = TableIndexOf(m_tracks, fileName);
	if (index < 0 || index >= kEntryCount || !m_tableAddr) return std::string();
	const char* p = *(const char**)(m_tableAddr + index * sizeof(char*));
	return p ? std::string(p) : std::string();
}

bool BgmReplacementManager::HasOverride(const std::string& fileName) const
{
	const int index = TableIndexOf(m_tracks, fileName);
	return index >= 0 && index < kEntryCount && !m_override[index].empty();
}

std::string BgmReplacementManager::RebellionIIIReplacementRelPath() const
{
	auto it = m_assignments.find(kRebellionIIIIndex);
	if (it == m_assignments.end() || it->second.state != BgmReplacementState::Active || !it->second.enabled)
		return std::string();
	if (!LooksLikeUsablePac(it->second.pacPath))
		return std::string();
	return it->second.relPath;
}

// ---------------------------------------------------------------------------------------
// A game song's own volume (2026-12-18)
// ---------------------------------------------------------------------------------------

namespace
{
	std::string GainFileOf(const std::string& pacPath)
	{
		const size_t dot = pacPath.rfind('.');
		return (dot == std::string::npos ? pacPath : pacPath.substr(0, dot)) + ".gain";
	}

	bool ReadMadeGain(const std::string& gainPath, float& out)
	{
		std::ifstream in(gainPath);
		ProbeOpenWhole(in);
		double v = 0.0;
		if (!(in >> v))
			return false;
		out = (float)v;
		return true;
	}
}

bool BgmReplacementManager::CanHaveTrackVolume(int tableIndex) const
{
	const BgmReplaceableTrack* track = m_initialized ? FindTrack(tableIndex) : nullptr;
	// The copy is described relative to the BGM folder like a replacement: a track of the other
	// folder (bgm_End) cannot be pointed at one.
	return track && track->everUsed && !track->originalDir.empty() && RelDir(*track) != "\x01";
}

std::string BgmReplacementManager::VolumeCopyPath(const BgmReplaceableTrack& track) const
{
	return GamePath(track.originalDir + "/" + kVolumeDir + "/" + track.fileName);
}

float BgmReplacementManager::GetTrackVolume(int tableIndex) const
{
	auto it = m_trackVolume.find(tableIndex);
	return it == m_trackVolume.end() ? 0.0f : it->second.gainDb;
}

bool BgmReplacementManager::IsTrackVolumeBuilding(int tableIndex) const
{
	auto it = m_trackVolume.find(tableIndex);
	if (it == m_trackVolume.end())
		return false;
	if (it->second.waitingForSource)
		return true;
	if (m_inFlight.valid() && m_inFlightJob.volumeCopy && m_inFlightJob.tableIndex == tableIndex)
		return true;
	for (const Job& job : m_pending)
		if (job.volumeCopy && job.tableIndex == tableIndex)
			return true;
	return false;
}

std::string BgmReplacementManager::TrackVolumeError(int tableIndex) const
{
	auto it = m_trackVolume.find(tableIndex);
	return it == m_trackVolume.end() ? std::string() : it->second.error;
}

std::string BgmReplacementManager::TrackPlayPath(int tableIndex) const
{
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (!track || track->originalDir.empty())
		return std::string();
	auto it = m_trackVolume.find(tableIndex);
	if (it != m_trackVolume.end() && it->second.ready)
		return VolumeCopyPath(*track);
	return GamePath(track->originalDir + "/" + track->fileName);
}

std::string BgmReplacementManager::VolumeCopyRelNoExt(int tableIndex) const
{
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	auto it = m_trackVolume.find(tableIndex);
	if (!track || it == m_trackVolume.end() || !it->second.ready || RelDir(*track) == "\x01")
		return std::string();
	return RelDir(*track) + kVolumeDir + "/" + Stem(track->fileName);
}

void BgmReplacementManager::QueueVolumeCopy(int tableIndex)
{
	auto it = m_trackVolume.find(tableIndex);
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (it == m_trackVolume.end() || !track)
		return;
	// One copy per track in the queue: only the latest volume is worth making.
	for (auto job = m_pending.begin(); job != m_pending.end(); )
		job = (job->volumeCopy && job->tableIndex == tableIndex) ? m_pending.erase(job) : job + 1;
	const std::string source = GamePath(track->originalDir + "/" + track->fileName);
	if (!LooksLikeUsablePac(source))
	{
		// Rebellion III's own file is made the first time it is needed (RebellionIII::Prepare).
		it->second.waitingForSource = true;
		return;
	}
	it->second.waitingForSource = false;
	CreateDirectoryA(GamePath(track->originalDir + "/" + kVolumeDir).c_str(), NULL);
	Job job;
	job.tableIndex = tableIndex;
	job.volumeCopy = true;
	job.mp3Path = source;
	job.originalPac = source;   // its own sound bank (cue) is kept
	job.outPac = VolumeCopyPath(*track);
	job.gainDb = it->second.gainDb;
	m_pending.push_back(job);
	if (m_batchTotal == 0)
		m_batchDone = 0;
	++m_batchTotal;
}

void BgmReplacementManager::SetTrackVolume(int tableIndex, float gainDb)
{
	if (!CanHaveTrackVolume(tableIndex) || !(gainDb > -40.0f && gainDb < 40.0f))
		return;
	auto it = m_trackVolume.find(tableIndex);
	if ((it == m_trackVolume.end() ? 0.0f : it->second.gainDb) == gainDb)
		return;
	const BgmReplaceableTrack& track = *FindTrack(tableIndex);

	if (gainDb == 0.0f)
	{
		// Back to the shipped file: the table stops pointing at the copy before it goes.
		it->second.ready = false;
		if (tableIndex < kEntryCount)
		{
			if (!AssignmentHoldsEntry(tableIndex))
				RestorePointer(tableIndex);
			// An override at the copy (music sharing plays this side's own file of a song)
			// would point at a file about to be deleted, and a missing file hangs the game's
			// load: such an override plays the shipped file instead.
			const std::string copyRel = m_volumeRel[tableIndex];
			for (int i = 0; i < kEntryCount && !copyRel.empty(); ++i)
				if (_stricmp(m_override[i].c_str(), copyRel.c_str()) == 0)
				{
					m_override[i] = RelDir(track) + track.fileName;
					ReassertOverride(i);
					LogRepl("Entry %d: override moved off the volume copy to \"%s\"\n", i, m_override[i].c_str());
				}
		}
		for (auto job = m_pending.begin(); job != m_pending.end(); )
			job = (job->volumeCopy && job->tableIndex == tableIndex) ? m_pending.erase(job) : job + 1;
		m_trackVolume.erase(it);
		const std::string pac = VolumeCopyPath(track);
		DeleteFileA(pac.c_str());
		DeleteFileA(GainFileOf(pac).c_str());
		LogRepl("Track %d (%s): volume back to 0 dB, the shipped file plays\n", tableIndex, track.baseName.c_str());
		return;
	}

	// The copy made at the old volume (if any) keeps playing until the new one replaces it:
	// the converter writes a temporary file and moves it into place.
	TrackVolume& v = m_trackVolume[tableIndex];
	v.gainDb = gainDb;
	v.error.clear();
	LogRepl("Track %d (%s): volume %+.1f dB, making its copy\n", tableIndex, track.baseName.c_str(), gainDb);
	QueueVolumeCopy(tableIndex);
	StartNextJob();
}

void BgmReplacementManager::FinishVolumeJob(const JobResult& result)
{
	const int tableIndex = result.tableIndex;
	const BgmReplaceableTrack* track = FindTrack(tableIndex);
	if (!track)
		return;
	const std::string pac = VolumeCopyPath(*track);
	auto it = m_trackVolume.find(tableIndex);
	if (it == m_trackVolume.end())
	{
		// Set back to 0 dB while it was being made.
		if (result.ok)
		{
			DeleteFileA(pac.c_str());
			DeleteFileA(GainFileOf(pac).c_str());
		}
		LogRepl("Track %d's volume copy finished after its volume went back to 0 dB; removed\n", tableIndex);
		return;
	}
	TrackVolume& v = it->second;
	if (v.gainDb != result.gainDb)
	{
		LogRepl("Track %d's copy was made at %+.1f dB, it is %+.1f dB now: made again\n", tableIndex, result.gainDb, v.gainDb);
		return;   // the newer one is queued
	}
	if (!result.ok)
	{
		v.error = result.error.empty() ? "Could not make the song at this volume" : result.error;
		LogRepl("Track %d's volume copy FAILED: %s\n", tableIndex, v.error.c_str());
		if (v.ready && !LooksLikeUsablePac(pac))
		{
			v.ready = false;
			if (tableIndex < kEntryCount && !AssignmentHoldsEntry(tableIndex))
				RestorePointer(tableIndex);
		}
		return;
	}
	{
		std::ofstream out(GainFileOf(pac));
		out << result.gainDb << "\n";
	}
	v.ready = true;
	v.builtDb = result.gainDb;
	v.error.clear();
	// The same text every time: a string the table may be pointing at is never rewritten.
	if (m_volumeRel[tableIndex].empty())
		m_volumeRel[tableIndex] = RelDir(*track) + kVolumeDir + "/" + track->fileName;
	if (tableIndex < kEntryCount && !AssignmentHoldsEntry(tableIndex))
		RestorePointer(tableIndex);
	LogRepl("Track %d (%s) plays at %+.1f dB: \"%s\"\n", tableIndex, track->baseName.c_str(), result.gainDb, m_volumeRel[tableIndex].c_str());
}

void BgmReplacementManager::LoadTrackVolumes()
{
	// The Jukebox keeps every CD's volume in music_preferences.ini [CustomTrackVolume]; a game
	// song's is "ost:<its file name>". Read here, before MusicManager exists, because the copies
	// must be in the table before the game's boot loads character select's song.
	std::ifstream file(GamePath("BBCF_IM/music_preferences.ini"));
	if (!file.is_open())
		return;
	ProbeOpenWhole(file);
	std::string line, section;
	int ready = 0, queued = 0;
	while (std::getline(file, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty() || line[0] == ';' || line[0] == '#')
			continue;
		if (line.front() == '[' && line.back() == ']')
		{
			section = line.substr(1, line.size() - 2);
			continue;
		}
		if (section != "CustomTrackVolume" || line.compare(0, 4, "ost:") != 0)
			continue;
		const size_t eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		const std::string name = line.substr(4, eq - 4);
		const float db = (float)atof(line.c_str() + eq + 1);
		if (db == 0.0f || !(db > -40.0f && db < 40.0f))
			continue;
		const BgmReplaceableTrack* track = nullptr;
		for (const auto& t : m_tracks)
			if (_stricmp(t.baseName.c_str(), name.c_str()) == 0) { track = &t; break; }
		if (!track || !CanHaveTrackVolume(track->tableIndex))
			continue;
		const int index = track->tableIndex;
		TrackVolume& v = m_trackVolume[index];
		v.gainDb = db;
		const std::string pac = VolumeCopyPath(*track);
		float made = 0.0f;
		if (LooksLikeUsablePac(pac) && ReadMadeGain(GainFileOf(pac), made) && std::fabs(made - db) < 0.005f)
		{
			v.ready = true;
			v.builtDb = db;
			v.appliedBeforeBoot = m_applyingSavedAtStartup;
			m_volumeRel[index] = RelDir(*track) + kVolumeDir + "/" + track->fileName;
			if (index < kEntryCount)
				RestorePointer(index);
			++ready;
			// A boost made before only part of one was baked (BakeRoomDb, 2026-12-20): made again
			// (the copy in place plays until then), so the rest can be played on top.
			// Checked by StartupFollowUp, after boot.
			if (db > 0.0f)
				QueueStartupVolumeCheck(index, GamePath(track->originalDir + "/" + track->fileName), db);
		}
		else
		{
			QueueVolumeCopy(index);   // started by the first Update, not during the game's boot
			++queued;
		}
	}
	if (ready || queued)
		LogRepl("Game songs with a volume of their own: %d in place, %d to make\n", ready, queued);
}
