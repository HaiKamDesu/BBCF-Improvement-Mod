#include "MusicManager.h"
#include "Audio/JukeboxPlayer.h"
#include <set>
#include "BgmReplacementManager.h"
#include "RebellionIII.h"
#include "CustomMusicConverter.h"
#include "PacFile.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Core/interfaces.h"
#include "Game/DesyncDiagnostics.h"
#include "Network/RoomManager.h"
#include "Overlay/Logger/ImGuiLogger.h"

#include <windows.h>
#include <algorithm>
#include <random>
#include <map>
#include <fstream>
#include <cstdio>
#include <psapi.h>
#include <sstream>
#include <cstdarg>
#include <cstdlib>
#include <iomanip>
#pragma comment(lib, "psapi.lib")

// Helper to log to both file (debug) and ImGui log (release)
static void LogMusic(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    
    // The overlay logger copies every line into DEBUG.txt itself ("[Overlay] [music] ..."), so
    // writing it here too put each music line in the file twice.
    if (!g_imGuiLogger || !g_imGuiLogger->IsLogEnabled()) {
        LOG(1, "%s", buf);
        return;
    }
    {
        std::ostringstream oss;
        oss << "[music] ";
        oss << buf;
        g_imGuiLogger->Log("%s", oss.str().c_str());
    }
}

// Static member initialization
int* MusicManager::s_musicSelectX = nullptr;
int* MusicManager::s_musicSelectY = nullptr;
std::vector<std::pair<int, std::string>> MusicManager::s_customTrackFiles;
std::vector<MusicManager::ReplacementTrackFile> MusicManager::s_replacementTrackFiles;
std::vector<MusicManager::ReplacementTrackFile> MusicManager::s_sharedTrackFiles;

int MusicManager::RegisterSharedTrack(const std::string& pacRelNoExt, const std::string& cue) {
	for (const auto& entry : s_sharedTrackFiles)
		if (entry.pacPath == pacRelNoExt) return entry.id;
	ReplacementTrackFile f;
	f.id = kSharedTrackIdBase + (int)s_sharedTrackFiles.size();
	f.pacPath = pacRelNoExt;
	f.cueName = cue;   // a received song: built like a custom song (WriteAdpcmPac), cue 000_btl_rg
	s_sharedTrackFiles.push_back(f);
	return f.id;
}

namespace {
	// The match song's slot buffer as the last load left it (streaming, see WritePlaying).
	// slot: 0x3E (the mod's PlayTrack) or 0x3F (the match's first song, loaded by the game's match
	// loader in place of the game's song, see MatchSongEntry: 2026-12-28, a shared song that opens
	// the match while it still arrives is filled in there).
	struct PlayingBuffer { int trackId = -1; unsigned serial = 0; unsigned char* data = nullptr; size_t size = 0; uintptr_t slotMgr = 0; uintptr_t getSoundObj = 0; int slot = 0x3E; };
	PlayingBuffer g_playing;
	unsigned g_playingSerial = 0;

	void* CurrentSlotObject() {
		typedef void* (__thiscall *Fn)(void*, int);
		__try { return g_playing.getSoundObj ? ((Fn)g_playing.getSoundObj)((void*)g_playing.slotMgr, g_playing.slot) : nullptr; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
	}
}

// GetSoundObj (0x47CA50) is *(slotMgr + slot * 8): the file slots are {data, size} pairs.
static void NotePlayingFromLoaderSlot(int trackId) {
	const uintptr_t modBase = (uintptr_t)GetModuleHandleA(nullptr);
	const uintptr_t slotMgr = modBase + 0x0088E4C8;   // SOUND_SLOT_MGR_RVA
	constexpr int kMatchSongSlot = 0x3F;
	unsigned char* data = nullptr;
	uint32_t size = 0;
	__try {
		data = *(unsigned char* const*)(slotMgr + kMatchSongSlot * 8);
		size = *(const uint32_t*)(slotMgr + kMatchSongSlot * 8 + 4);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { data = nullptr; size = 0; }
	if (!data || !size) return;
	g_playing.trackId = trackId;
	g_playing.serial = ++g_playingSerial;
	g_playing.data = data;
	g_playing.size = size;
	g_playing.slotMgr = slotMgr;
	g_playing.getSoundObj = modBase + 0x0007CA50;     // GET_SOUND_OBJ_RVA
	g_playing.slot = kMatchSongSlot;
}

unsigned MusicManager::PlayingSerial(int trackId) {
	MusicManager& mm = GetMusicManager();
	if (!mm.IsInMatch() || mm.m_currentTrackId != trackId || g_playing.trackId != trackId || !g_playing.data) return 0;
	// The loader's slot: once the match's load is done (the game reads the file into it meanwhile).
	if (g_playing.slot != 0x3E && !mm.MatchStarted()) return 0;
	return CurrentSlotObject() == g_playing.data ? g_playing.serial : 0;
}

bool MusicManager::PlayingHolds(int trackId, unsigned serial, size_t offset, const void* data, size_t size) {
	if (!serial || PlayingSerial(trackId) != serial || offset > g_playing.size || size > g_playing.size - offset) return false;
	__try { return memcmp(g_playing.data + offset, data, size) == 0; }
	__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool MusicManager::WritePlaying(int trackId, unsigned serial, size_t offset, const void* data, size_t size) {
	if (!serial || PlayingSerial(trackId) != serial || offset > g_playing.size || size > g_playing.size - offset) return false;
	memcpy(g_playing.data + offset, data, size);
	return true;
}

// Custom tracks are numbered from here up, so they can never collide with a native id -
// and so they can be told apart from native ones when a rescan replaces them.
// Track id ranges live on MusicManager itself; see MusicManager.h.

// Audio engine constants (from reverse engineering BBCF.exe)
// Not an audio manager: this is the object GetCharSelectStruct (0x47E860) returns. Only +0x1690
// (the selected BGM id) is audio. +0x118 onward is the per-player setup blocks the battle reads,
// so never write there - see the note in PlayTrackPhysically STEP 1.
static constexpr uintptr_t AUDIO_MGR_RVA = 0x008903B0;
static void FormatPlayerSetupBlocks(char* buf, size_t size); // defined by DescribeForDiagnostics
static constexpr uintptr_t BGM_ID_OFFSET = 0x1690;
static constexpr uintptr_t LOADER_RVA = 0x0014FEE0;
static constexpr uintptr_t REGISTER_RVA = 0x0007C930;
static constexpr uintptr_t PLAY_SOUND_OBJECT_RVA = 0x00008E70;
static constexpr uintptr_t PLAY_CONTROLLER_RVA = 0x006128BC;
static constexpr uintptr_t GET_SOUND_OBJ_RVA = 0x0007CA50;
static constexpr uintptr_t SOUND_ENGINE_RVA = 0x00623630;  // CSoundEngine_XACT singleton
static constexpr uintptr_t BANK_STOP_RVA = 0x00051CF0;     // CSoundBank_XACT::vtable[0x1C] - Stop by index
static constexpr uintptr_t SOUND_SLOT_MGR_RVA = 0x0088E4C8; // Sound slot manager (returned by RVA 0x7CA90)
static constexpr uintptr_t PLAYBGM_RVA = 0x0007FF60;       // Native PlayBgm function
static constexpr uintptr_t XACT_REGISTER_RVA = 0x0014FF30; // Native BGM registration function
static constexpr uintptr_t ADD_SLOT_TO_QUEUE_RVA = 0x00050270; // Method 5 of AAWin_CFileReader_Thread vtable

// Forward declaration (defined below, near PlayTrackPhysically): read a track's
// true length in frames (60fps) from its .pac wave bank. Needed by
// UpdateMusicState, which runs earlier in this translation unit.
static int GetTrackDurationFramesFromPac(int trackId);

// Function pointer types — LoaderFunc returns loaded file pointer in EAX
typedef void* (__cdecl *LoaderFuncType)(const char* path, int flag);
typedef int (__thiscall *RegisterFuncType)(void* audioMgr, int index, void* loadedFilePtr);
// The game's "string" type is a simple 256-byte (0x100) fixed char buffer, NOT std::string.
// PlaySoundObject's path arg is a pointer to this 256-byte buffer.
typedef int (__thiscall *PlaySoundObjectFuncType)(void* playController, void* soundObject, const char* pathBuf256, int arg3, int arg4, int arg5, int* voiceHandleOut);
typedef void* (__thiscall *GetSoundObjFuncType)(void* audioMgr, int slotIndex);
typedef void (__thiscall *BankStopFuncType)(int* indexPtr);  // ecx = bank, push &index
typedef int (__cdecl *XactRegisterFnType)(void* loadedFilePtr, const char* path, int arg3, int arg4, int arg5, int* voiceHandleOut);

// Singleton instance
MusicManager& MusicManager::GetInstance() {
    static MusicManager instance;
    return instance;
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

MusicManager::~MusicManager()
{
	AbandonIfRunning(m_customMusicFuture);
	AbandonIfRunning(m_playlistExport);
	AbandonIfRunning(m_playlistImport);
}

MusicManager& GetMusicManager() {
    return MusicManager::GetInstance();
}

MusicManager::MusicManager() {
    m_pendingPlay = false;
    m_pendingSoundObj = nullptr;
    m_pendingCueName = "";
    m_pendingPlayRetries = 0;
    BuildTrackList();
}

// Filename lookup for unknown tracks (BGM files are .pac archives)
static std::pair<int, const char*> UNKNOWN_TRACK_FILES[] = {
    { 0,   "000_btl_rg" },      { 1,   "001_btl_jn" },      { 2,   "002_btl_no" },
    { 3,   "003_btl_rc" },      { 4,   "004_btl_tk" },      { 5,   "005_btl_tg" },
    { 6,   "006_btl_lc" },      { 7,   "007_btl_ar" },      { 8,   "008_btl_bn" },
    { 9,   "009_btl_ca" },      { 10,  "010_btl_ha" },      { 11,  "011_btl_ny" },
    { 12,  "012_btl_tb" },      { 13,  "013_btl_hz" },      { 14,  "014_btl_mu" },
    { 15,  "015_btl_mk" },      { 16,  "016_btl_vh" },      { 17,  "017_btl_pt" },
    { 18,  "018_btl_rl" },      { 19,  "019_btl_iz" },      { 20,  "020_btl_am" },
    { 21,  "021_btl_bl" },      { 22,  "022_btl_az" },      { 23,  "023_btl_kg" },
    { 24,  "024_btl_kk" },      { 25,  "025_btl_tm" },      { 26,  "026_btl_ce" },
    { 27,  "027_btl_rm" },      { 28,  "028_btl_hb" },      { 29,  "029_btl_ph" },
    { 30,  "030_btl_nt" },      { 31,  "031_btl_mi" },      { 32,  "032_btl_su" },
    { 33,  "033_btl_es" },      { 34,  "034_btl_ma" },      { 35,  "035_btl_jb" },
    { 50,  "050_btl_rgvsjn" },  { 51,  "051_btl_novsjn" },  { 52,  "052_btl_rcvsrg" },
    { 53,  "053_btl_rgvshz" },  { 54,  "054_btl_tbvsno" },  { 55,  "055_btl_tbvsjn" },
    { 56,  "056_btl_arvslc" },  { 57,  "057_btl_rlvsca" },  { 58,  "058_btl_rlvsvh" },
    { 59,  "059_btl_havsiz" },  { 60,  "060_btl_rgvsha" },  { 61,  "061_btl_phvsXXX" },
    { 62,  "062_btl_rgvsmi" },  { 63,  "063_btl_havssu" },
    { 80,  "080_btl_bosshz" },  { 81,  "081_btl_bossrg" },  { 82,  "082_btl_douchara" },
    { 83,  "083_btl_bangthem" },{ 84,  "084_btl_bangthem_short" },
    { 85,  "085_btl_seven" },   { 86,  "086_btl_sixheroes" },{ 87,  "087_btl_bangthem2" },
    { 88,  "088_btl_bangthem2_short" },
    { 89,  "089_btl_boss" },    { 90,  "090_btl_highlander" },{ 91,  "091_btl_bossmi" },
    { 92,  "092_btl_bosssu" },  { 94,  "094_btl_esvsXXX" },
    { 100, "100_opening" },     { 101, "101_staffroll" },   { 102, "102_ending" },
    { 103, "103_opening2" },    { 104, "104_staffroll2" },
    { 150, "150_cs_opening" },  { 152, "152_cs_staffroll" },
    { 200, "200_title" },       { 201, "201_charaselect" }, { 202, "202_introduction" },
    { 203, "203_continue" },    { 204, "204_mainmenu" },    { 205, "205_abyss" },
    { 206, "206_mainmenu2" },   { 207, "207_Lobby" },       { 208, "208_Lobby2" },
    { 209, "209_Lobby3" },      { 210, "210_Lobby4" },      { 211, "211_Lobby5" },
    { 212, "212_Lobby6" },      { 250, "250_vsinfo" },      { 251, "251_rannyu" },
    { 252, "252_winner" },      { 253, "253_gameover" },
    { 900, "900_btl_rg_old" },  { 901, "901_btl_jn_old" },  { 902, "902_btl_no_old" },
    { 903, "903_btl_rc_old" },  { 904, "904_btl_tk_old" },  { 905, "905_btl_tg_old" },
    { 906, "906_btl_lc_old" },  { 907, "907_btl_ar_old" },  { 908, "908_btl_bn_old" },
    { 909, "909_btl_ca_old" },  { 910, "910_btl_ha_old" },  { 911, "911_btl_ny_old" },
    { 912, "912_btl_tb_old" },  { 913, "913_btl_hz_old" },  { 914, "914_btl_mu_old" },
    { 915, "915_btl_mk_old" },  { 916, "916_btl_vh_old" },  { 917, "917_btl_pt_old" },
    { 918, "918_btl_rl_old" },
    { 950, "950_btl_rgvsjn_old" },{ 951, "951_btl_novsjn_old" },
    { 952, "952_btl_rcvsrg_old" },{ 953, "953_btl_rgvshz_old" },
    { 954, "954_btl_tbvsno_old" },{ 955, "955_btl_tbvsjn_old" },
    { 956, "956_btl_arvslc_old" },{ 957, "957_btl_rlvsca_old" },
    { 980, "980_btl_bosshz_old" },{ 981, "981_btl_bossrg_old" },
    { 982, "982_btl_douchara_old" },
    { 300, "300_smop" },         { 301, "301_nichijo" },     { 302, "302_btl_tbvsjn" },
    { 303, "303_memory" },       { 304, "304_btl_no" },      { 305, "305_fuan" },
    { 306, "306_inaka" },        { 307, "307_dorama" },      { 308, "308_nichijo_b" },
    { 309, "309_nichijo_e" },    { 310, "310_bgm_ar" },      { 311, "311_hurry" },
    { 312, "312_horror" },       { 313, "313_btl_sixheroes" },{ 314, "314_god" },
    { 315, "315_gothic" },       { 316, "316_Techno" },      { 317, "317_nichijo_a" },
    { 318, "318_nichijo_d" },    { 319, "319_btl_am" },      { 320, "320_wafuu" },
    { 321, "321_btl_az" },       { 322, "322_kinpaku" },
    { 400, "400_nichijo_a" },    { 401, "401_nichijo_b" },   { 403, "403_nichijo_d" },
    { 404, "404_nichijo_e" },    { 405, "405_nichijo_f" },   { 406, "406_dorama" },
    { 407, "407_horror" },       { 408, "408_hurry" },       { 409, "409_gothic" },
    { 410, "410_pop" },          { 411, "411_techno" },      { 412, "412_gyagu" },
    { 413, "413_kinpaku" },      { 414, "414_memory" },      { 415, "415_shissou" },
    { 416, "416_god" },          { 417, "417_shinpi" },      { 418, "418_sad" },
    { 419, "419_inaka" },        { 420, "420_fuan" },        { 421, "421_wafuu" },
    { 422, "422_sougen" },       { 423, "423_kuroki" },
    { 450, "450_smop" },         { 451, "451_smop" },        { 452, "452_mkd_appear" },
    { 453, "453_noelpoem" },     { 454, "454_tsubakisasayaki" },{ 455, "455_mkd_highlander" },
    { 456, "456_masterunit" },
    { 500, "500_pandoratears" }, { 501, "501_shinsou" },     { 502, "502_stardust_memory" },
    { 600, "600_astral_a" },     { 601, "601_astral_b" },    { 602, "602_astral_c" },
    { 603, "603_cs_astral_a" },  { 604, "604_cs_astral_b" }, { 605, "605_cs_astral_c" },
    { 606, "606_v2_astral_a" },  { 607, "607_v2_astral_b" }, { 608, "608_v2_astral_c" },
    { 609, "609_cs_astral_a" },  { 610, "610_cs_astral_b" }, { 611, "611_cs_astral_c" },
};

const char* MusicManager::GetBgmFilename(int trackId) {
	for (const auto& entry : UNKNOWN_TRACK_FILES) {
		if (entry.first == trackId) {
			return entry.second;
		}
	}
	// Custom tracks (IDs >= 10000, discovered at startup). Returning a non-null
	// filename here is what marks an id as "valid" everywhere it is checked.
	for (const auto& entry : s_customTrackFiles) {
		if (entry.first == trackId) {
			return entry.second.c_str();
		}
	}
	// BGM replacements published as tracks of their own. The path carries a subdirectory,
	// which the loader already supports - that is how PreviewPac auditions one.
	for (const auto& entry : s_replacementTrackFiles) {
		if (entry.id == trackId) {
			return entry.pacPath.c_str();
		}
	}
	for (const auto& entry : s_sharedTrackFiles) {
		if (entry.id == trackId) {
			return entry.pacPath.c_str();
		}
	}
	return nullptr;
}

const char* MusicManager::GetBgmCueName(int trackId) {
	if (IsReplacementTrackId(trackId)) {
		for (const auto& entry : s_replacementTrackFiles) {
			if (entry.id == trackId) {
				return entry.cueName.c_str();
			}
		}
		return nullptr;
	}
	// Custom Jukebox tracks are built from the complete native 000_btl_rg bank and keep its
	// cue; only their outer .pac filename is their own.
	if (IsCustomTrackId(trackId)) {
		return "000_btl_rg";
	}
	if (IsSharedTrackId(trackId)) {
		for (const auto& entry : s_sharedTrackFiles)
			if (entry.id == trackId) return entry.cueName.c_str();
		return nullptr;
	}
	// Native track: the cue is the base filename.
	return GetBgmFilename(trackId);
}

// True for an id the GAME itself can name: a shipped track. The Jukebox's dynamic ids
// (custom songs from kCustomTrackIdBase, replacements from kReplacementTrackIdBase) are ours
// alone and the game knows nothing about them, so a value read out of the game's own fields
// that lands in one of those ranges can only be garbage. That distinction is load-bearing:
// such a value can otherwise become m_anchorTrackId, and the anchor is written straight back
// into musicSelect_X on scene exit - presenting a non-selectable id there is exactly what
// errors Character Select into the red debug screen.
static bool IsNativeGameTrackId(int trackId) {
	return trackId >= 0 && trackId < MusicManager::kCustomTrackIdBase &&
		MusicManager::GetBgmFilename(trackId) != nullptr;
}

// The Character Select BGM menu - the object GetMusicSelectAddr hooks (0x004E9300 is its
// reset). musicSelect_X/_Y are that menu's CURSOR: X is a row and Y a column. Neither is a
// track id. This was read and written as one, and the two only agree for rows 0-35:
//
//   - Rows are built at runtime by 0x004E6990, one per song the player has, so a row number
//     depends on what is unlocked and bought. Up to 0x47 rows of 0x14 bytes from +0x08:
//     {+0x08 song key, +0x0C/+0x10 track id for column 0/1 (-1 = none), +0x14 in use}. The
//     second column is a bought older version. The row count is at +0x594.
//   - 0x004E9200 resolves the pick as id = [base + (X*5 + Y)*4 + 0x0C] and stores it at
//     +0x5AC.
//
// With every song available Fatal Judge (track 89) is row 59, and 59 is in JUSTICE's track
// id: picking Fatal Judge and hearing in JUSTICE (2026-10) is that confusion.
// The game names a song by its slot in its file table (BBCF.exe 0x9DC650: slot 60 is
// "090_btl_highlander.pac"); the Jukebox names it by the file's number (90). The two agree
// only up to 35 (Rebellion II to Jubei's theme), so every id read from or written to the
// game goes through these. A game value can also carry 0x100 (RANDOM) or 0x200 (AUTO), which
// the game keeps there so a rematch re-rolls; the song is what is under them. Before
// 2026-12-13 nothing translated, so SHINSOU (slot 95) was no Jukebox track and the Jukebox
// kept showing the song before it, and THE HIGHLANDER (slot 60) showed as Black & White.
static const int kGameSongSlots = 175;
static int GameSongToTrackId(int gameValue) {
	if (gameValue < 0) return -1;
	const int slot = gameValue & ~0x300;
	if (slot >= kGameSongSlots) return -1;
	const char* name = nullptr;
	__try {
		name = reinterpret_cast<const char* const*>((uintptr_t)GetModuleHandleA(nullptr) + 0x005DC650)[slot];
		if (!name) return -1;
		// A replacement points the slot at another folder; the file name is the same.
		const char* base = name;
		for (const char* c = name; *c; ++c)
			if (*c == '/' || *c == '\\') base = c + 1;
		if (base[0] < '0' || base[0] > '9') return -1;
		return atoi(base);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}
int MusicManager::TrackIdOfGameSong(int gameValue) { return GameSongToTrackId(gameValue); }

// netData (FUN_004A0FE0 returns its static at 0xCAD0C0): +0x6A20 is the match's BGM id as
// Battle_SetupOnline 0x69C3B0 reads it (docs/Decompilation/MusicSelect.md, "Online sync").
// +0x6A66 is its "decided" flag: Msg16_Handler 0x49BE10 stores the id only while it is 0 and
// then sets it.
static bool ReadOnlineMatchSetting(int& raw, bool& decided) {
	constexpr uintptr_t kNetDataRva = 0x008AD0C0;   // 0xCAD0C0 - 0x400000
	raw = -1;
	decided = false;
	__try {
		const uintptr_t net = (uintptr_t)GetModuleHandleA(nullptr) + kNetDataRva;
		raw = *reinterpret_cast<const unsigned short*>(net + 0x6A20);
		decided = *reinterpret_cast<const unsigned char*>(net + 0x6A66) != 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		raw = -1;
		decided = false;
	}
	return raw >= 0;
}

// The flag is not cleared when a match ends: a set flag after a match is that match's song until
// the game clears it for the next one (a ranked match's flow start, a rematch). Kam vs Creigh,
// 12-28 ranked: the coming match was announced as the last one's song (024, Science Fiction)
// 3 s before the game cleared the flag and 4 s before the real one (010) was decided. So once
// a match ran with the flag set, it counts only after the game has cleared it (or stored
// another id).
static bool g_onlineSettingStale = false;
static int g_onlineSettingStaleRaw = -1;

void MusicManager::TrackOnlineMatchSetting() {
	int raw;
	bool decided;
	if (!ReadOnlineMatchSetting(raw, decided)) return;
	if (GetMusicManager().IsInMatch()) {
		if (decided) {
			if (!g_onlineSettingStale)
				LogMusic("MusicManager: online song setting 0x%X belongs to this match from now on\n", raw);
			g_onlineSettingStale = true;
			g_onlineSettingStaleRaw = raw;
		}
		return;
	}
	if (g_onlineSettingStale && (!decided || raw != g_onlineSettingStaleRaw)) {
		LogMusic("MusicManager: online song setting %s (0x%X, was 0x%X): the next match's counts again\n",
			decided ? "changed" : "cleared by the game", raw, g_onlineSettingStaleRaw);
		g_onlineSettingStale = false;
	}
}

bool MusicManager::OnlineMatchSettingStale() { return g_onlineSettingStale; }

bool MusicManager::TestWriteOnlineMatchSetting(int raw, bool decided) {
	constexpr uintptr_t kNetDataRva = 0x008AD0C0;
	__try {
		const uintptr_t net = (uintptr_t)GetModuleHandleA(nullptr) + kNetDataRva;
		*reinterpret_cast<unsigned short*>(net + 0x6A20) = (unsigned short)raw;
		*reinterpret_cast<unsigned char*>(net + 0x6A66) = decided ? 1 : 0;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
	LogMusic("MusicManager: test: online song setting 0x%X%s written\n", raw, decided ? " decided" : "");
	return true;
}

int MusicManager::OnlineMatchGameSong(int* rawOut) {
	TrackOnlineMatchSetting();
	int raw = -1;
	bool decided = false;
	ReadOnlineMatchSetting(raw, decided);
	if (rawOut) *rawOut = raw;
	if (raw < 0 || !decided || g_onlineSettingStale) return -1;
	const int slot = raw & ~0x300;
	return slot < kGameSongSlots && GameSongToTrackId(slot) >= 0 ? slot : -1;
}

static int TrackIdToGameSong(int trackId) {
	if (trackId < 0) return -1;
	for (int slot = 0; slot < kGameSongSlots; ++slot)
		if (GameSongToTrackId(slot) == trackId) return slot;
	return -1;
}

namespace MusicSelectMenu {
	constexpr int kMaxRows = 0x47;
	constexpr int kColumns = 2;
	constexpr int kRowStride = 0x14;
	constexpr int kFirstCell = 0x0C;
	constexpr int kRowCount = 0x594;

	const unsigned char* Base() {
		const unsigned char* base = reinterpret_cast<const unsigned char*>(MusicManager::s_musicSelectX);
		if (!base || IsBadReadPtr(base, kRowCount + 4)) return nullptr;
		return base;
	}

	int RowCount(const unsigned char* base) {
		const int rows = *reinterpret_cast<const int*>(base + kRowCount);
		return (rows > 0 && rows <= kMaxRows) ? rows : 0;
	}

	int TrackAt(const unsigned char* base, int row, int column) {
		return *reinterpret_cast<const int*>(base + kFirstCell + row * kRowStride + column * 4);
	}

	// The track under the cursor, or -1 when the menu has not been built or the cursor is
	// off it (it is reset to 0,0 before the rows exist).
	int SelectedTrackId() {
		const unsigned char* base = Base();
		if (!base) return -1;
		const int x = MusicManager::s_musicSelectX ? *MusicManager::s_musicSelectX : -1;
		const int y = MusicManager::s_musicSelectY ? *MusicManager::s_musicSelectY : 0;
		if (x < 0 || x >= RowCount(base) || y < 0 || y >= kColumns) return -1;
		return GameSongToTrackId(TrackAt(base, x, y));
	}

	// Puts the cursor on the row and column holding this track. Leaves it alone when the
	// track is not in the menu - a cursor past the rows is what the game cannot handle.
	bool SelectTrack(int trackId) {
		const unsigned char* base = Base();
		if (!base || trackId < 0 || !MusicManager::s_musicSelectX) return false;
		const int song = TrackIdToGameSong(trackId);
		const int rows = RowCount(base);
		for (int row = 0; row < rows; ++row) {
			for (int column = 0; column < kColumns; ++column) {
				if (song < 0 || TrackAt(base, row, column) != song) continue;
				*MusicManager::s_musicSelectX = row;
				if (MusicManager::s_musicSelectY) *MusicManager::s_musicSelectY = column;
				return true;
			}
		}
		LogMusic("MusicManager: track %d is not in the Character Select BGM menu (%d rows); cursor left as is\n",
			trackId, rows);
		return false;
	}
}

// Precomputed EXACT track durations in seconds, generated offline from the
// game's own audio data (tools/validate_durations.py: parse each .pac's FPAC
// table -> wave bank -> Duration field). Used as a fallback when a track's
// length can't be read live from the loaded wave bank. Covers every known BGM.
static std::pair<int, int> TRACK_DURATIONS_SEC[] = {
	{ 0, 259 }, { 1, 318 }, { 2, 258 }, { 3, 262 }, { 4, 180 },
	{ 5, 324 }, { 6, 259 }, { 7, 229 }, { 8, 280 }, { 9, 227 },
	{ 10, 221 }, { 11, 369 }, { 12, 339 }, { 13, 267 }, { 14, 307 },
	{ 15, 307 }, { 16, 266 }, { 17, 254 }, { 18, 319 }, { 19, 221 },
	{ 20, 280 }, { 21, 209 }, { 22, 260 }, { 23, 231 }, { 24, 294 },
	{ 25, 246 }, { 26, 293 }, { 27, 306 }, { 28, 314 }, { 29, 278 },
	{ 30, 284 }, { 31, 247 }, { 32, 253 }, { 33, 254 }, { 34, 212 },
	{ 35, 313 }, { 50, 301 }, { 51, 354 }, { 52, 286 }, { 53, 276 },
	{ 54, 328 }, { 55, 321 }, { 56, 242 }, { 57, 323 }, { 58, 259 },
	{ 59, 266 }, { 60, 274 }, { 61, 351 }, { 62, 346 }, { 63, 292 },
	{ 80, 343 }, { 81, 252 }, { 82, 255 }, { 83, 117 }, { 84, 97 },
	{ 85, 262 }, { 86, 249 }, { 87, 248 }, { 88, 65 }, { 89, 256 },
	{ 90, 297 }, { 91, 313 }, { 92, 439 }, { 94, 272 }, { 100, 104 },
	{ 101, 333 }, { 102, 16 }, { 103, 106 }, { 104, 317 }, { 150, 259 },
	{ 152, 620 }, { 200, 36 }, { 201, 142 }, { 202, 24 }, { 203, 25 },
	{ 204, 103 }, { 205, 226 }, { 206, 106 }, { 207, 97 }, { 208, 97 },
	{ 209, 136 }, { 210, 97 }, { 211, 136 }, { 212, 847 }, { 250, 12 },
	{ 251, 9 }, { 252, 12 }, { 253, 14 }, { 300, 274 }, { 301, 262 },
	{ 302, 320 }, { 303, 130 }, { 304, 258 }, { 305, 127 }, { 306, 125 },
	{ 307, 82 }, { 308, 104 }, { 309, 159 }, { 310, 249 }, { 311, 88 },
	{ 312, 84 }, { 313, 249 }, { 314, 121 }, { 315, 42 }, { 316, 74 },
	{ 317, 137 }, { 318, 126 }, { 319, 280 }, { 320, 123 }, { 321, 260 },
	{ 322, 147 }, { 400, 137 }, { 401, 104 }, { 403, 126 }, { 404, 159 },
	{ 405, 262 }, { 406, 82 }, { 407, 84 }, { 408, 88 }, { 409, 42 },
	{ 410, 49 }, { 411, 74 }, { 412, 128 }, { 413, 147 }, { 414, 130 },
	{ 415, 130 }, { 416, 121 }, { 417, 123 }, { 418, 129 }, { 419, 125 },
	{ 420, 127 }, { 421, 123 }, { 422, 147 }, { 423, 139 }, { 450, 274 },
	{ 451, 41 }, { 452, 36 }, { 453, 119 }, { 454, 119 }, { 455, 143 },
	{ 456, 72 }, { 500, 243 }, { 501, 103 }, { 502, 295 }, { 600, 44 },
	{ 601, 24 }, { 602, 16 }, { 603, 24 }, { 604, 19 }, { 605, 19 },
	{ 606, 30 }, { 607, 22 }, { 608, 22 }, { 609, 44 }, { 610, 24 },
	{ 611, 16 }, { 900, 241 }, { 901, 239 }, { 902, 286 }, { 903, 229 },
	{ 904, 207 }, { 905, 278 }, { 906, 217 }, { 907, 249 }, { 908, 234 },
	{ 909, 236 }, { 910, 219 }, { 911, 306 }, { 912, 347 }, { 913, 272 },
	{ 914, 311 }, { 915, 263 }, { 916, 228 }, { 917, 247 }, { 918, 296 },
	{ 950, 247 }, { 951, 313 }, { 952, 222 }, { 953, 265 }, { 954, 318 },
	{ 955, 275 }, { 956, 230 }, { 957, 276 }, { 980, 314 }, { 981, 237 },
	{ 982, 230 },
};

int MusicManager::GetTrackDuration(int trackId) {
	for (const auto& entry : TRACK_DURATIONS_SEC) {
		if (entry.first == trackId) {
			return entry.second > 0 ? entry.second * 60 : 0; // seconds -> frames @60fps; 0 = unknown
		}
	}
	return 0; // unknown -> caller falls back
}

std::string MusicManager::GetSongTimeString() const {
	int totalSec = m_songPlaybackFrames / 60;
	int mins = totalSec / 60;
	int secs = totalSec % 60;
	std::ostringstream oss;
	oss << std::setfill('0') << std::setw(2) << mins << ":"
		<< std::setfill('0') << std::setw(2) << secs;
	return oss.str();
}

// The battle tracks' titles as the game itself shows them on Character Select, keyed by
// track id. The game names only these (ids 0-94); system and story tracks have no title
// anywhere in its data, so those labels below are ours, set by ear.
//
// Source: data/localize/<lang>_idlist.txt, UTF-16LE, one string per line, where a line
// "BGM_<id>_<FILE>" is followed by that track's title (the keys are BBCF.exe's table at
// 0x9DC4D0). English is read because the Jukebox UI is not in the game's languages and the
// titles are English in every one of them anyway.
// Runs on the mod's init thread (BgmReplacementManager builds its catalogue from this list
// before the game's boot audio init), so it reads the file in one go and walks the UTF-16 text
// in place: through a char-by-char istreambuf_iterator and a wistringstream, the 700 KB file
// took ~390 ms there in a Debug build.
static std::map<int, std::string> ReadGameBattleTrackTitles() {
    std::map<int, std::string> titles;
    const std::wstring path = GetGameDirectoryW() + L"\\data\\localize\\eng_idlist.txt";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    LARGE_INTEGER size = {};
    std::vector<wchar_t> text;
    bool ok = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &size) && size.QuadPart < 64ll * 1024 * 1024;
    if (ok) {
        // UTF-16LE, read straight into wchar_t (x86 is little-endian); a trailing odd byte is dropped.
        text.resize((size_t)(size.QuadPart / 2));
        DWORD read = 0;
        ok = text.empty() || (ReadFile(file, text.data(), (DWORD)(text.size() * 2), &read, NULL) && read == text.size() * 2);
    }
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
    if (!ok) {
        LogMusic("MusicManager: eng_idlist.txt not readable; keeping built-in track titles\n");
        return titles;
    }

    const size_t start = (!text.empty() && text[0] == 0xFEFF) ? 1 : 0;
    int pendingId = -1;
    for (size_t at = start; at < text.size(); ) {
        size_t endOfLine = at;
        while (endOfLine < text.size() && text[endOfLine] != L'\n') ++endOfLine;
        const size_t next = endOfLine + 1;
        if (endOfLine > at && text[endOfLine - 1] == L'\r') --endOfLine;
        const wchar_t* line = text.data() + at;
        const size_t length = endOfLine - at;
        at = next;
        if (pendingId >= 0) {
            // A full-width space sits in "Plastic Night II"; the overlay font has no glyph.
            std::wstring title(line, length);
            std::replace(title.begin(), title.end(), L'\x3000', L' ');
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, title.c_str(), (int)title.size(), nullptr, 0, nullptr, nullptr);
            std::string utf8(bytes, '\0');
            if (bytes > 0)
                WideCharToMultiByte(CP_UTF8, 0, title.c_str(), (int)title.size(), &utf8[0], bytes, nullptr, nullptr);
            if (!utf8.empty()) titles[pendingId] = utf8;
            pendingId = -1;
            continue;
        }
        if (length > 8 && wcsncmp(line, L"BGM_", 4) == 0 && iswdigit(line[4])) {
            pendingId = (int)wcstol(line + 4, nullptr, 10);
        }
    }
    LogMusic("MusicManager: read %d battle track titles from the game\n", (int)titles.size());
    return titles;
}

// Replaces the title part of each battle track's label with the game's, keeping our
// "(who it belongs to)" suffix - unless the game's title already has a parenthesis of its
// own, like "Bang! Bang! Bigbang! (short)".
static void ApplyGameBattleTrackTitles(std::vector<MusicTrack>& tracks) {
    const std::map<int, std::string> titles = ReadGameBattleTrackTitles();
    for (MusicTrack& track : tracks) {
        if (track.id >= 100) continue;
        const auto found = titles.find(track.id);
        if (found == titles.end()) continue;
        const size_t suffixAt = track.name.rfind(" (");
        const std::string suffix = (suffixAt != std::string::npos && found->second.find('(') == std::string::npos)
            ? track.name.substr(suffixAt) : std::string();
        track.name = found->second + suffix;
    }
}

void MusicManager::BuildTrackList() {
    // BBCF Central Fiction BGM tracks
    // Track IDs match the numeric prefix of BGM filenames:
    // ...\Steam\steamapps\common\BlazBlue Centralfiction\data\Sound\BGM\{ID}_name.pac
    m_tracks.push_back({ 0,  "Rebellion II (Ragna)", "btl" });
    m_tracks.push_back({ 1,  "Lust SIN II (Jin)", "btl" });
    m_tracks.push_back({ 2,  "Bullet Dance II (Noel)", "btl" });
    m_tracks.push_back({ 3,  "Queen of rose II (Rachel)", "btl" });
    m_tracks.push_back({ 4,  "Catus Carnival II (Taokaka)", "btl" });
    m_tracks.push_back({ 5,  "MOTOR HEAD II (Tager)", "btl" });
    m_tracks.push_back({ 6,  "Oriental Flower II (Litchi)", "btl" });
    m_tracks.push_back({ 7,  "Thin RED Line II (Arakune)", "btl" });
    m_tracks.push_back({ 8,  "REPPUU II (Bang)", "btl" });
    m_tracks.push_back({ 9,  "Marionette Purple II (Carl)", "btl" });
    m_tracks.push_back({ 10, "SUSANOOH II (Hakumen)", "btl" });
    m_tracks.push_back({ 11, "Awakening The Chaos II (Nu-13)", "btl" });
    m_tracks.push_back({ 12, "Condemnation Wings II (Tsubaki)", "btl" });
    m_tracks.push_back({ 13, "Gluttony Fang II (Hazama)", "btl" });
    m_tracks.push_back({ 14, "Sword of Doom II (Mu-12)", "btl" });
    m_tracks.push_back({ 15, "Alexandrite-II- (Makoto)", "btl" });
    m_tracks.push_back({ 16, "Howling Moon II (Valkenhayn)", "btl" });
    m_tracks.push_back({ 17, "Active Angel II (Platinum)", "btl" });
    m_tracks.push_back({ 18, "Plastic Night II (Relius)", "btl" });
    m_tracks.push_back({ 19, "Justice Sword (Izayoi)", "btl" });
    m_tracks.push_back({ 20, "BUSIN (Amane)", "btl" });
    m_tracks.push_back({ 21, "Spirit of Fire (Bullet)", "btl" });
    m_tracks.push_back({ 22, "The Tyrant (Azrael)", "btl" });
    m_tracks.push_back({ 23, "Black aggression (Kagura)", "btl" });
    m_tracks.push_back({ 24, "Science Fiction (Kokonoe)", "btl" });
    m_tracks.push_back({ 25, "Silent Scream (Terumi)", "btl" });
    m_tracks.push_back({ 26, "Crystal Forest (Celica)", "btl" });
    m_tracks.push_back({ 27, "Awakening The Chaos (Nu-13 / Lambda-11)", "btl" });
    m_tracks.push_back({ 28, "in the shadows (Hibiki)", "btl" });
    m_tracks.push_back({ 29, "Walpurgisnacht (Nine)", "btl" });
    m_tracks.push_back({ 30, "Jaeger (Naoto)", "btl" });
    m_tracks.push_back({ 31, "YOMOTSUHIRASAKA (Izanami)", "btl" });
    m_tracks.push_back({ 32, "MUST DIE (Susano'o)", "btl" });
    m_tracks.push_back({ 33, "conciliation (Es)", "btl" });
    m_tracks.push_back({ 34, "VARIABLE HEART (Mai)", "btl" });
    m_tracks.push_back({ 35, "STAND UNRIVALED (Jubei)", "btl" });
    m_tracks.push_back({ 50, "Under Heaven Destruction II (Ragna vs Jin)", "vs" });
    m_tracks.push_back({ 51, "Imperial Code II (Noel vs Jin)", "vs" });
    m_tracks.push_back({ 52, "White Requiem II (Rachel vs Ragna)", "vs" });
    m_tracks.push_back({ 53, "Nightmare Fiction II (Ragna vs Hazama)", "vs" });
    m_tracks.push_back({ 54, "Memory of Tears II (Tsubaki vs Noel)", "vs" });
    m_tracks.push_back({ 55, "Childish killer II (Tsubaki vs Jin)", "vs" });
    m_tracks.push_back({ 56, "Weak Executioner II (Arakune vs Litchi)", "vs" });
    m_tracks.push_back({ 57, "X-matic II (Relius vs Carl)", "vs" });
    m_tracks.push_back({ 58, "Dissonance (Relius vs Valkenhayn)", "vs" });
    m_tracks.push_back({ 59, "in JUSTICE (Hakumen vs Izayoi)", "vs" });
    m_tracks.push_back({ 60, "Black & White (Ragna vs Hakumen)", "vs" });
    m_tracks.push_back({ 61, "Reincarnation (Nine vs Celica/Kokonoe/Jubei)", "vs" });
    m_tracks.push_back({ 62, "Bloodline (Ragna/Jin vs Izanami)", "vs" });
    m_tracks.push_back({ 63, "God of War (Hakumen vs Susano'o)", "vs" });
    m_tracks.push_back({ 80, "Endless Despair II (Boss Hazama)", "boss" });
    m_tracks.push_back({ 81, "Black Onslaught II (Boss Ragna)", "boss" });
    m_tracks.push_back({ 82, "Blood Pain II (Mirror Match)", "boss" });
    m_tracks.push_back({ 83, "OMAE NO TETTUI NI KUGI WO UTE (Bang)", "boss" });
    m_tracks.push_back({ 84, "OMAE NO TETTUI NI KUGI WO UTE (Short)", "boss" });
    m_tracks.push_back({ 85, "sector7 (Sector Seven)", "boss" });
    m_tracks.push_back({ 86, "SIX-HEROES (Six Heroes)", "boss" });
    m_tracks.push_back({ 87, "Bang! Bang! Bigbang! (Bang)", "boss" });
    m_tracks.push_back({ 88, "Bang! Bang! Bigbang! (short)", "boss" });
    m_tracks.push_back({ 89, "Fatal Judge (Arcade Boss)", "boss" });
    m_tracks.push_back({ 90, "THE HIGHLANDER (Takemikazuchi)", "boss" });
    m_tracks.push_back({ 91, "THE WORLD END (Boss Izanami)", "boss" });
    m_tracks.push_back({ 92, "HAKAISHIN (Boss Susano'o)", "boss" });
    m_tracks.push_back({ 94, "END GAZER (Es vs Celica/Nine)", "boss" });
    m_tracks.push_back({ 100, "CENTRALFICTION (Arcade Opening)", "sys" });
    m_tracks.push_back({ 101, "Twilight tear (Credits)", "sys" });
    m_tracks.push_back({ 102, "Ending (Astral Finish C jingle)", "sys" });
    m_tracks.push_back({ 103, "CHRONORISE Ver 2.0 (Opening 2)", "sys" });
    m_tracks.push_back({ 104, "Staffroll 2", "sys" });
    m_tracks.push_back({ 150, "TRUE-BLUE (CS Opening)", "sys" });
    m_tracks.push_back({ 152, "CS Credits", "sys" });
    m_tracks.push_back({ 200, "a drop (Title Screen)", "sys" });
    m_tracks.push_back({ 201, "Next force (Character Select)", "sys" });
    m_tracks.push_back({ 202, "CF interlude (Introduction)", "sys" });
    m_tracks.push_back({ 203, "CF continue (Continue Screen)", "sys" });
    m_tracks.push_back({ 204, "CF Field 1 (Main Menu)", "sys" });
    m_tracks.push_back({ 205, "Neo ABYSS (Abyss Mode)", "sys" });
    m_tracks.push_back({ 206, "CF Field 2 (Main Menu V2)", "sys" });
    m_tracks.push_back({ 207, "Online Lobby 1", "sys" });
    m_tracks.push_back({ 208, "Online Lobby 2", "sys" });
    m_tracks.push_back({ 209, "Online Lobby 3", "sys" });
    m_tracks.push_back({ 210, "Online Lobby 4", "sys" });
    m_tracks.push_back({ 211, "Online Lobby 5", "sys" });
    m_tracks.push_back({ 212, "Online Lobby 6", "sys" });
    m_tracks.push_back({ 250, "CF VS (Versus Screen)", "sys" });
    m_tracks.push_back({ 251, "Story Event", "sys" });
    m_tracks.push_back({ 252, "CF winner (Victory Screen)", "sys" });
    m_tracks.push_back({ 253, "CF gameover (Game Over Screen)", "sys" });
    m_tracks.push_back({ 900, "Rebellion (Ragna)", "old" });
    m_tracks.push_back({ 901, "Lust SIN (Jin)", "old" });
    m_tracks.push_back({ 902, "Bullet Dance (Noel)", "old" });
    m_tracks.push_back({ 903, "Queen of rose (Rachel)", "old" });
    m_tracks.push_back({ 904, "Catus Carnival (Taokaka)", "old" });
    m_tracks.push_back({ 905, "MOTOR HEAD (Tager)", "old" });
    m_tracks.push_back({ 906, "Oriental Flower (Litchi)", "old" });
    m_tracks.push_back({ 907, "Thin RED Line (Arakune)", "old" });
    m_tracks.push_back({ 908, "REPPUU (Bang)", "old" });
    m_tracks.push_back({ 909, "Marionette Purple (Carl)", "old" });
    m_tracks.push_back({ 910, "SUSANOOH (Hakumen)", "old" });
    m_tracks.push_back({ 911, "Awakening The Chaos (Nu-13)", "old" });
    m_tracks.push_back({ 912, "Condemnation Wings (Tsubaki)", "old" });
    m_tracks.push_back({ 913, "Gluttony Fang (Hazama)", "old" });
    m_tracks.push_back({ 914, "Sword of Doom (Mu-12)", "old" });
    m_tracks.push_back({ 915, "Alexandrite (Makoto)", "old" });
    m_tracks.push_back({ 916, "Howling Moon (Valkenhayn)", "old" });
    m_tracks.push_back({ 917, "Active Angel (Platinum)", "old" });
    m_tracks.push_back({ 918, "Plastic Night (Relius)", "old" });
    m_tracks.push_back({ 950, "Under Heaven Destruction (Ragna vs Jin)", "old" });
    m_tracks.push_back({ 951, "Imperial Code (Noel vs Jin)", "old" });
    m_tracks.push_back({ 952, "White Requiem (Rachel vs Ragna)", "old" });
    m_tracks.push_back({ 953, "Nightmare Fiction (Ragna vs Hazama)", "old" });
    m_tracks.push_back({ 954, "Memory of Tears (Tsubaki vs Noel)", "old" });
    m_tracks.push_back({ 955, "Childish killer (Tsubaki vs Jin)", "old" });
    m_tracks.push_back({ 956, "Weak Executioner (Arakune vs Litchi)", "old" });
    m_tracks.push_back({ 957, "X-matic (Relius vs Carl)", "old" });
    m_tracks.push_back({ 980, "Endless Despair (Boss Hazama)", "old" });
    m_tracks.push_back({ 981, "Black Onslaught (Boss Ragna)", "old" });
    m_tracks.push_back({ 982, "Blood Pain (Mirror Match)", "old" });

    m_tracks.push_back({ 300, "Story Mode OP", "story" });
    m_tracks.push_back({ 301, "Story: Everyday", "story" });
    m_tracks.push_back({ 302, "Childish killer II", "story" });
    m_tracks.push_back({ 303, "Story: Memory", "story" });
    m_tracks.push_back({ 304, "Bullet Dance", "story" });
    m_tracks.push_back({ 305, "Story: Unease", "story" });
    m_tracks.push_back({ 306, "Story: Countryside", "story" });
    m_tracks.push_back({ 307, "Story: Drama", "story" });
    m_tracks.push_back({ 308, "Story: Everyday B", "story" });
    m_tracks.push_back({ 309, "Story: Everyday E", "story" });
    m_tracks.push_back({ 310, "Thin RED Line", "story" });
    m_tracks.push_back({ 311, "Story: Hurry", "story" });
    m_tracks.push_back({ 312, "Story: Horror", "story" });
    m_tracks.push_back({ 313, "SIX-HEROES", "story" });
    m_tracks.push_back({ 314, "Story: God", "story" });
    m_tracks.push_back({ 315, "Story: Gothic", "story" });
    m_tracks.push_back({ 316, "Story: Techno", "story" });
    m_tracks.push_back({ 317, "Story: Everyday A", "story" });
    m_tracks.push_back({ 318, "Story: Everyday D", "story" });
    m_tracks.push_back({ 319, "BUSHIN", "story" });
    m_tracks.push_back({ 320, "Story: Japanese Style", "story" });
    m_tracks.push_back({ 321, "The Tyrant", "story" });
    m_tracks.push_back({ 322, "Story: Tension", "story" });
    m_tracks.push_back({ 400, "Story: Everyday A", "story" });
    m_tracks.push_back({ 401, "Story: Everyday B", "story" });
    m_tracks.push_back({ 403, "Story: Everyday D", "story" });
    m_tracks.push_back({ 404, "Story: Everyday E", "story" });
    m_tracks.push_back({ 405, "Story: Everyday F", "story" });
    m_tracks.push_back({ 406, "Story: Drama", "story" });
    m_tracks.push_back({ 407, "Story: Horror", "story" });
    m_tracks.push_back({ 408, "Story: Hurry", "story" });
    m_tracks.push_back({ 409, "Story: Gothic", "story" });
    m_tracks.push_back({ 410, "Story: Pop", "story" });
    m_tracks.push_back({ 411, "Story: Techno", "story" });
    m_tracks.push_back({ 412, "Story: Gag", "story" });
    m_tracks.push_back({ 413, "Story: Tension", "story" });
    m_tracks.push_back({ 414, "Story: Memory", "story" });
    m_tracks.push_back({ 415, "Story: Sprint", "story" });
    m_tracks.push_back({ 416, "Story: God", "story" });
    m_tracks.push_back({ 417, "Story: Mystery", "story" });
    m_tracks.push_back({ 418, "Story: Sad", "story" });
    m_tracks.push_back({ 419, "Story: Countryside", "story" });
    m_tracks.push_back({ 420, "Story: Unease", "story" });
    m_tracks.push_back({ 421, "Story: Japanese Style", "story" });
    m_tracks.push_back({ 422, "Story: Grassland", "story" });
    m_tracks.push_back({ 423, "Story: Dark", "story" });
    m_tracks.push_back({ 450, "Story Mode OP", "story" });
    m_tracks.push_back({ 451, "Story Mode OP", "story" });
    m_tracks.push_back({ 452, "Story: Mikado Appears", "story" });
    m_tracks.push_back({ 453, "Story: Noel's Poem", "story" });
    m_tracks.push_back({ 454, "Story: Tsubaki's Whisper", "story" });
    m_tracks.push_back({ 455, "Story: Mikado Highlander", "story" });
    m_tracks.push_back({ 456, "Story: Master Unit", "story" });
    m_tracks.push_back({ 500, "Pandora Tears", "story" });
    m_tracks.push_back({ 501, "SHINSOU", "story" });
    m_tracks.push_back({ 502, "Stardust Memory", "story" });

    m_tracks.push_back({ 600, "Astral Finish (A)", "astral" });
    m_tracks.push_back({ 601, "Astral Finish (B)", "astral" });
    m_tracks.push_back({ 602, "Astral Finish (C)", "astral" });
    m_tracks.push_back({ 603, "Astral Finish (A)", "astral" });
    m_tracks.push_back({ 604, "Astral Finish (B)", "astral" });
    m_tracks.push_back({ 605, "Astral Finish (C)", "astral" });
    m_tracks.push_back({ 606, "Astral Finish (A)", "astral" });
    m_tracks.push_back({ 607, "Astral Finish (B)", "astral" });
    m_tracks.push_back({ 608, "Astral Finish (C)", "astral" });
    m_tracks.push_back({ 609, "Astral Finish (A)", "astral" });
    m_tracks.push_back({ 610, "Astral Finish (B)", "astral" });
    m_tracks.push_back({ 611, "Astral Finish (C)", "astral" });

    ApplyGameBattleTrackTitles(m_tracks);

    for (auto& track : m_tracks) {
        m_trackEnabled[track.id] = true;
    }
}

// Discover and register custom tracks. Runs the MP3 -> PAC conversion pipeline
// (idempotent: cached .pac files are reused) and appends each converted track to
// the track list under the "custom" category, which the Jukebox renders below
// "astral". Called once from Initialize(), after LoadPreferences() so the user's
// saved enabled/disabled state for previously-seen custom track IDs applies.
void MusicManager::DiscoverCustomTracks() {
    StartCustomMusicDiscovery();
}

void MusicManager::RegisterCustomTracks(const std::vector<CustomTrackInfo>& customTracks) {
    // Discovery can run more than once now (importing a file rescans), and it returns
    // every custom track each time - not just the new one. Drop what a previous run
    // registered first, or the same track is added twice, which shows up as duplicate
    // ids and an ImGui "conflicting ID" complaint over the track list.
    // Ranges, not ">= base": replacements live past kReplacementTrackIdBase and are owned by
    // SyncReplacementTracks. Dropping them here would delete the other feature's rows every
    // time a song was imported.
    m_customTrackRows.clear();
    s_customTrackFiles.erase(std::remove_if(s_customTrackFiles.begin(), s_customTrackFiles.end(),
        [](const std::pair<int, std::string>& entry) { return IsCustomTrackId(entry.first); }),
        s_customTrackFiles.end());

    if (customTracks.empty()) {
        LogMusic("MusicManager: No custom tracks found\n");
        m_customTrackCount = 0;
        RebuildDynamicTracks();
        return;
    }

    LogMusic("MusicManager: Registering %d custom track(s)\n", (int)customTracks.size());

    m_customTrackSource.clear();
    m_customTrackTagGain.clear();

    for (const auto& ct : customTracks) {
        // Add to the track list with "custom" category (appears below "astral")
        m_customTrackRows.push_back({ ct.id, ct.displayName, "custom" });
        m_customTrackSource[ct.id] = ct.sourceName;
        if (ct.hasTagGain)
            m_customTrackTagGain[ct.id] = ct.tagGainDb;

        // Register in the custom filename lookup table
        s_customTrackFiles.push_back({ ct.id, ct.pacFilename });

        // Enable by default unless the user's saved preferences already have an
        // entry for this id (LoadPreferences ran first).
        if (m_trackEnabled.find(ct.id) == m_trackEnabled.end()) {
            m_trackEnabled[ct.id] = true;
        }

        LogMusic("MusicManager: Registered custom track ID=%d name=\"%s\" pac=\"%s\"\n",
            ct.id, ct.displayName.c_str(), ct.pacFilename.c_str());
    }

    m_customTrackCount = (int)customTracks.size();
    RebuildDynamicTracks();
    LogMusic("MusicManager: Total tracks after custom: %d\n", (int)m_tracks.size());
}

void MusicManager::RebuildDynamicTracks() {
    m_tracks.erase(std::remove_if(m_tracks.begin(), m_tracks.end(),
        [](const MusicTrack& track) { return track.id >= kCustomTrackIdBase; }), m_tracks.end());

    // Custom first, then replacements. The Jukebox groups the list by walking it and
    // starting a new header whenever the category changes, so each has to arrive as one
    // unbroken run.
    for (const auto& row : m_customTrackRows) {
        m_tracks.push_back(row);
    }
    for (const auto& row : m_replacementTrackRows) {
        m_tracks.push_back(row);
    }
    // Rebellion III: among the game's own battle songs, after Rebellion II, as if shipped.
    if (RebellionIII::Ready()) {
        auto at = std::find_if(m_tracks.begin(), m_tracks.end(), [](const MusicTrack& t) { return t.id == RebellionIII::kBaseTrackId; });
        m_tracks.insert(at == m_tracks.end() ? at : at + 1, MusicTrack{ RebellionIII::kTrackId, "Rebellion III (Ragna)", "btl" });
        if (m_trackEnabled.find(RebellionIII::kTrackId) == m_trackEnabled.end()) m_trackEnabled[RebellionIII::kTrackId] = true;
    }

    // Enable a newly-seen dynamic track unless the user's saved preferences already have an
    // opinion about it (LoadPreferences runs before any of this).
    for (const auto& row : m_customTrackRows) {
        if (m_trackEnabled.find(row.id) == m_trackEnabled.end()) m_trackEnabled[row.id] = true;
    }
    for (const auto& row : m_replacementTrackRows) {
        if (m_trackEnabled.find(row.id) == m_trackEnabled.end()) m_trackEnabled[row.id] = true;
    }

    // m_currentTrack points INTO m_tracks, and the push_backs above can reallocate it -
    // which leaves that pointer dangling for every reader (the Jukebox and the main menu
    // both dereference it every frame). Re-resolve it from the id, which is the field that
    // actually survives.
    m_currentTrack = nullptr;
    for (const auto& t : m_tracks) {
        if (t.id == m_currentTrackId) { m_currentTrack = &t; break; }
    }
}

void MusicManager::SyncReplacementTracks() {
    auto& replacements = BgmReplacementManager::GetInstance();
    if (!replacements.IsInitialized()) {
        return;
    }

    // The signature allocates nothing, which is what makes this safe to call every frame.
    // Rebellion III joins the list once its file has been made, so that counts as a change.
    const unsigned int signature = replacements.GetActiveSignature() ^ (RebellionIII::Ready() ? 0x9E3779B9u : 0u);
    if (m_replacementsSynced && signature == m_replacementSignature) {
        return;
    }
    m_replacementSignature = signature;
    m_replacementsSynced = true;

    m_replacementTrackRows.clear();
    s_replacementTrackFiles.clear();

    // Rebellion III plays from its own file like a published replacement, but is listed as
    // one of the game's own songs, right after Rebellion II (RebuildDynamicTracks).
    if (RebellionIII::Ready()) {
        s_replacementTrackFiles.push_back({ RebellionIII::kTrackId, RebellionIII::PlayRelPathNoExt(), RebellionIII::kCue });
    }

    for (const auto& entry : replacements.GetActiveReplacements()) {
        // Derived from the table index, so a track keeps the same id across launches and its
        // enabled state in music_preferences.ini keeps applying to it.
        const int id = kReplacementTrackIdBase + entry.tableIndex;

        // Named after the song the user chose, because that is what they are looking for in
        // the list; the shipped track it stands in for is what disambiguates two rows built
        // from the same file.
        std::string name = entry.sourceName.empty() ? entry.baseName : entry.sourceName;
        if (!entry.trackName.empty()) {
            name += " (replaces " + entry.trackName + ")";
        }

        m_replacementTrackRows.push_back({ id, name, "replacements" });
        s_replacementTrackFiles.push_back({ id, entry.relPathNoExt, entry.baseName });
    }

    RebuildDynamicTracks();
    LogMusic("MusicManager: Published %d BGM replacement(s) as Jukebox tracks\n",
        (int)m_replacementTrackRows.size());
}

void MusicManager::StartCustomMusicDiscovery() {
    if (m_customMusicStarted.exchange(true)) return;
    m_customTracksDiscovered = true;
    m_customMusicLoading = true;
    m_customMusicCurrent = 0;
    m_customMusicTotal = 0;
    {
        std::lock_guard<std::mutex> lock(m_customMusicStatusMutex);
        m_customMusicStatus = "Scanning custom music";
    }
    LogMusic("MusicManager: Starting custom music discovery\n");
    const std::vector<std::string> extras = m_extraSongPaths;
    m_customMusicFuture = std::async(std::launch::async, [this, extras]() {
        // Background CPU and disk priority while it runs. It starts as the title appears and
        // its first pass opens every custom song (tags, sizes) while the game is loading the
        // main menu from the same disk; nothing waits on it (Update polls the result). Lifted
        // again before the thread goes back to the pool the runtime runs std::async on.
        struct BackgroundMode {
            const bool on = SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != 0;
            ~BackgroundMode() { if (on) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END); }
        } backgroundMode;
        // Each song's conversion already catches its own failures. This is the last line:
        // whatever escapes here comes out of get() on the game's main thread, and BBCF's
        // WinMain catch(...) closes the game for it - a 224 MB playlist did exactly that.
        try {
            return ConvertCustomMusicOnStartup([this](int current, int total, const std::string& status) {
                m_customMusicCurrent = current;
                m_customMusicTotal = total;
                std::lock_guard<std::mutex> lock(m_customMusicStatusMutex);
                m_customMusicStatus = status;
            },
            [this](const std::string& sourceName) {
                auto it = m_customTrackVolume.find(sourceName);
                return it == m_customTrackVolume.end() ? 0.0f : it->second;
            }, extras);
        } catch (const std::exception& e) {
            LogMusic("MusicManager: custom music scan stopped: %s\n", e.what());
        } catch (...) {
            LogMusic("MusicManager: custom music scan stopped by an unknown exception\n");
        }
        return std::vector<CustomTrackInfo>();
    });
}

std::string MusicManager::GetCustomTrackSourceName(int trackId) const {
    auto it = m_customTrackSource.find(trackId);
    return it == m_customTrackSource.end() ? std::string() : it->second;
}

bool MusicManager::GetCustomTrackTagGainDb(int trackId, float& outGainDb) const {
    auto it = m_customTrackTagGain.find(trackId);
    if (it == m_customTrackTagGain.end())
        return false;
    outGainDb = it->second;
    return true;
}

float MusicManager::GetCustomTrackVolumeDb(int trackId) const {
    const std::string source = GetCustomTrackSourceName(trackId);
    if (source.empty()) return 0.0f;
    auto it = m_customTrackVolume.find(source);
    return it == m_customTrackVolume.end() ? 0.0f : it->second;
}

float MusicManager::GetCustomVolumeBySource(const std::string& source) const {
    for (const auto& kv : m_customTrackVolume)
        if (_stricmp(kv.first.c_str(), source.c_str()) == 0) return kv.second;
    return 0.0f;
}

void MusicManager::PresetCustomVolumeBySource(const std::string& source, float volumeDb) {
    if (source.empty() || GetCustomVolumeBySource(source) == volumeDb) return;
    for (auto it = m_customTrackVolume.begin(); it != m_customTrackVolume.end(); )
        it = _stricmp(it->first.c_str(), source.c_str()) == 0 ? m_customTrackVolume.erase(it) : std::next(it);
    m_customTrackVolume[source] = volumeDb;
    SavePreferences();
}

void MusicManager::SetCustomVolumeBySource(const std::string& source, float volumeDb) {
    if (source.empty() || GetCustomVolumeBySource(source) == volumeDb) return;
    for (auto it = m_customTrackVolume.begin(); it != m_customTrackVolume.end(); )
        it = _stricmp(it->first.c_str(), source.c_str()) == 0 ? m_customTrackVolume.erase(it) : std::next(it);
    m_customTrackVolume[source] = volumeDb;
    SavePreferences();
    RescanCustomMusic();
}

void MusicManager::SetCustomTrackVolumeDb(int trackId, float volumeDb) {
    const std::string source = GetCustomTrackSourceName(trackId);
    if (source.empty()) return;
    if (GetCustomTrackVolumeDb(trackId) == volumeDb) return;

    m_customTrackVolume[source] = volumeDb;
    SavePreferences();

    // The volume lives inside the converted .pac, so the file has to be rebuilt. The
    // scan notices the recorded gain no longer matches and reconverts just this one.
    RescanCustomMusic();
}

bool MusicManager::AdoptOldReplacementGains(const std::vector<std::pair<std::string, float>>& gains) {
    if (m_oldGainsAdopted) return false;
    int taken = 0;
    for (const auto& g : gains) {
        if (g.first.empty() || g.second == 0.0f) continue;
        const float own = GetCustomVolumeBySource(g.first);
        if (own != 0.0f) {
            LogMusic("MusicManager: old replacement volume %+.1f dB for \"%s\" not taken: the song has %+.1f dB of its own\n",
                g.second, g.first.c_str(), own);
            continue;
        }
        m_customTrackVolume[g.first] = g.second;
        LogMusic("MusicManager: old replacement volume taken onto the song: \"%s\" %+.1f dB\n", g.first.c_str(), g.second);
        ++taken;
    }
    m_oldGainsAdopted = true;
    SavePreferences();
    LogMusic("MusicManager: %d old replacement volume(s) taken onto their songs\n", taken);
    // Songs converted already (at 0 dB) are converted again at their volume.
    if (taken > 0 && m_customMusicStarted) RescanCustomMusic();
    return true;
}

void MusicManager::SetGameSongVolumeDb(const std::string& cdKey, float volumeDb) {
    if (cdKey.rfind("ost:", 0) != 0 || GetCustomVolumeBySource(cdKey) == volumeDb) return;
    for (auto it = m_customTrackVolume.begin(); it != m_customTrackVolume.end(); )
        it = _stricmp(it->first.c_str(), cdKey.c_str()) == 0 ? m_customTrackVolume.erase(it) : std::next(it);
    if (volumeDb != 0.0f) m_customTrackVolume[cdKey] = volumeDb;
    SavePreferences();
    LogMusic("MusicManager: %s volume %+.1f dB\n", cdKey.c_str(), volumeDb);
}

void MusicManager::MarkGameReplacementGainsAdopted() {
    if (m_gameGainsAdopted) return;
    m_gameGainsAdopted = true;
    SavePreferences();
}

void MusicManager::RescanCustomMusic() {
    // A scan is running: ask again when it ends (PollCustomMusicDiscovery). Dropping the
    // request left a song added or a volume changed during a scan unconverted - its CD showed
    // "converting..." until the game was restarted (2026-12-14).
    if (m_customMusicLoading) { m_customRescanQueued = true; return; }
    m_customMusicStarted = false;
    StartCustomMusicDiscovery();
}

void MusicManager::PollCustomMusicDiscovery() {
    if (!m_customMusicLoading) return;

    // Update() and JukeboxWindow::Draw() can both reach this method. Serialize
    // completion so the future is consumed and custom tracks are registered once.
    std::lock_guard<std::mutex> completionLock(m_customMusicPollMutex);
    if (!m_customMusicLoading || !m_customMusicFuture.valid()) return;
    if (m_customMusicFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
    std::vector<CustomTrackInfo> customTracks = m_customMusicFuture.get();
    RegisterCustomTracks(customTracks);
    m_customMusicLoading = false;
    if (m_customRescanQueued) {
        m_customRescanQueued = false;
        LogMusic("MusicManager: running the rescan asked for during the last scan\n");
        m_customMusicStarted = false;
        StartCustomMusicDiscovery();
    }
    if (m_playlistWaitingForSongs && !m_playlistRescanQueued) {
        ApplyPendingPlaylistSongs();
    }
    {
        std::lock_guard<std::mutex> lock(m_customMusicStatusMutex);
        m_customMusicStatus = customTracks.empty()
            ? "No custom MP3 files found"
            : "Custom music ready: " + std::to_string(customTracks.size()) + " track(s)";
    }
}

float MusicManager::GetCustomMusicProgress() const {
    int total = m_customMusicTotal.load();
    if (total <= 0) return m_customMusicLoading ? 0.0f : 1.0f;
    float progress = (float)m_customMusicCurrent.load() / (float)total;
    return progress < 0.0f ? 0.0f : (progress > 1.0f ? 1.0f : progress);
}

std::string MusicManager::GetCustomMusicStatus() const {
    std::lock_guard<std::mutex> lock(m_customMusicStatusMutex);
    return m_customMusicStatus;
}

void MusicManager::Initialize() {
    if (m_initialized) return;

    LogMusic("MusicManager::Initialize\n");

    s_musicSelectX = g_gameVals.musicSelect_X;
    s_musicSelectY = g_gameVals.musicSelect_Y;

    const int selectedId = MusicSelectMenu::SelectedTrackId();
    if (IsNativeGameTrackId(selectedId)) {
        m_gameMusicId = selectedId;
        m_currentTrackId = m_gameMusicId;

        for (const auto& track : m_tracks) {
            if (track.id == m_gameMusicId) {
                m_currentTrack = &track;
                break;
            }
        }

        LogMusic("MusicManager: Initial game music ID = %d\n", m_gameMusicId);
        if (m_currentTrack) {
            LogMusic("MusicManager: Initial track = \"%s\"\n", m_currentTrack->name.c_str());
        }
    } else {
        LogMusic("MusicManager: no track picked in the Character Select BGM menu yet\n");
    }

    LoadPreferences();

    m_initialized = true;
    LogMusic("MusicManager initialized with %d tracks, enabled=%d\n", (int)m_tracks.size(), m_enabled);
}

// How long the song the game itself plays has been playing (its cue's clock), in ms; 0 when
// unknown or implausible (over 30 s: not one that just started).
static long long GameSongPlayedMs() {
    std::string cue;
    double played = 0.0, length = 0.0;
    if (JukeboxPlayer::CurrentGameSong(cue, played, length) && played > 0.0 && played < 30.0)
        return (long long)(played * 1000.0);
    return 0;
}

namespace {
    int (*g_followOpener)() = nullptr;
    bool (*g_sharingNow)() = nullptr;
    bool SharingNow() { return g_sharingNow && g_sharingNow(); }
}

void MusicManager::SetSharingNow(bool (*provider)()) { g_sharingNow = provider; }

double MusicManager::MatchElapsedMs() const {
    return m_matchInitSeen && IsInMatch() ? JukeboxPlayer::NowClockMs() - m_matchStartMs : -1.0;
}

void MusicManager::AdoptGameSong(int trackId) {
    m_currentTrackId = trackId;
    m_currentTrack = nullptr;
    for (const auto& t : m_tracks)
        if (t.id == trackId) { m_currentTrack = &t; break; }
    m_currentTrackDurationFrames = GetTrackDurationFramesFromPac(trackId);
    m_durationProbedTrackId = trackId;
    m_framesSinceLastChange = 0;
    m_songPlaybackFrames = 0;
    m_songStartTime = std::chrono::steady_clock::now();
    m_adoptClock = true;
    LogMusic("MusicManager: the match's song is track %d, loaded by the game (%d frames)\n", trackId, m_currentTrackDurationFrames);
}

void MusicManager::SetFollowOpener(int (*provider)()) { g_followOpener = provider; }

// ---- The match's first song, loaded by the game ------------------------------------------------
// The match loader (0x555A20) builds the match song's path from its table entry at 0x5566E4,
// `push [0x9DC650 + esi*4]` with esi = engine+0x1690 (docs/Decompilation/MusicSelect.md, "option
// A2"). The game then loads that file into file slot 0x3F and starts cue 0 of it with the round
// intro (online, on the same netplay frame on both sides). Until 2026-12-24 the mod let it load
// the game's song and replaced it with PlayTrack once the match was running: once the match's
// song list was decided (20 frames) or, with music shared, once the intro was over - so the
// game's song (or this side's replacement of it) was heard first, for a fraction of a second to
// a whole intro (Kam vs Heythan 12-24, Rayan 12-24 on 9.0: "the first second or so of the vanilla
// track plays before the replacement track"). The hook hands the loader the opening song's own
// file instead; every file the Jukebox plays is a BGM .pac whose cue 0 is the song (custom songs
// carry the 000_btl_rg template, replacements the original's sound bank), so the game plays it
// as it would its own. engine+0x1690 keeps the game's song id, so nothing the game checks later
// sees a different song. Published on the game thread, read where the loader runs.
namespace {
    int (*g_peekFollowOpener)() = nullptr;

    constexpr uintptr_t kMatchSongPushRva = 0x001566E4;   // push dword [esi*4 + 0x9DC650] (7 bytes)
    constexpr uintptr_t kMatchSongBackRva = 0x001566EB;   // mov ecx, edi; call 0x45F8D0 (string append)
    constexpr uintptr_t kBgmTableRva = 0x005DC650;

    struct MatchOpenerShared {
        int track = -1;                     // -1: the game's own song
        char entry[200] = {};               // relative to data/sound/BGM/, with .pac
        char fullPath[MAX_PATH] = {};       // to check it is still there
        uint8_t skip[kGameSongSlots] = {};  // game songs with a playlist of their own: those stay
    };
    SRWLOCK g_openerLock = SRWLOCK_INIT;
    MatchOpenerShared g_openerShared;
    char g_openerEntry[200] = {};          // what the loader was handed (it copies it at once)
    volatile LONG g_openerLoaded = -1;     // the track the loader took for the coming match
    volatile LONG g_openerLoadedFor = -1;  // the game song slot it stood in for
    volatile LONG g_openerLoadedTick = 0;
    volatile LONG g_loaderSlot = -1;       // the game song the loader was last asked for (any match)
    volatile LONG g_loaderSlotTick = 0;
    uintptr_t g_matchSongBack = 0;
    bool g_matchSongHooked = false;

    // On the loader's thread: the entry the game reads, or the opening song's in its place.
    const char* __cdecl MatchSongEntry(int slot) {
        const char* original = nullptr;
        __try {
            original = reinterpret_cast<const char* const*>((uintptr_t)GetModuleHandleA(nullptr) + kBgmTableRva)[slot];
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            original = nullptr;
        }
        InterlockedExchange(&g_openerLoaded, -1);
        InterlockedExchange(&g_loaderSlot, slot);
        InterlockedExchange(&g_loaderSlotTick, (LONG)GetTickCount());
        if (slot < 0 || slot >= kGameSongSlots) return original;
        int track = -1;
        AcquireSRWLockShared(&g_openerLock);
        if (g_openerShared.track >= 0 && !g_openerShared.skip[slot] && g_openerShared.entry[0] &&
            GetFileAttributesA(g_openerShared.fullPath) != INVALID_FILE_ATTRIBUTES) {
            track = g_openerShared.track;
            strcpy_s(g_openerEntry, g_openerShared.entry);
        }
        ReleaseSRWLockShared(&g_openerLock);
        if (track < 0) return original;
        InterlockedExchange(&g_openerLoadedFor, slot);
        InterlockedExchange(&g_openerLoadedTick, (LONG)GetTickCount());
        InterlockedExchange(&g_openerLoaded, track);
        LogMusic("MusicManager: the match loader takes track %d (%s) in place of game song %d (%s)\n",
            track, g_openerEntry, slot, original ? original : "?");
        return g_openerEntry;
    }

    void __declspec(naked) MatchSongStub() {
        __asm {
            push ecx
            push edx
            push esi
            call MatchSongEntry
            add esp, 4
            pop edx
            pop ecx
            push eax
            jmp dword ptr [g_matchSongBack]
        }
    }

    void InstallMatchSongHook() {
        static bool s_tried = false;
        if (s_tried) return;
        uint8_t* base = (uint8_t*)GetBbcfBaseAdress();
        if (!base) return;
        s_tried = true;
        bool expected = false;
        __try {
            // push dword [esi*4 + table]; mov ecx, edi; call rel32 - the table address relocated.
            const uint8_t* site = base + kMatchSongPushRva;
            const uint32_t table = (uint32_t)(uintptr_t)(base + kBgmTableRva);
            expected = site[0] == 0xFF && site[1] == 0x34 && site[2] == 0xB5 && memcmp(site + 3, &table, 4) == 0 &&
                site[7] == 0x8B && site[8] == 0xCF && site[9] == 0xE8;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            expected = false;
        }
        if (!expected) {
            LogMusic("MusicManager: the match loader's code is not what was expected; the match's first song replaces the game's once the match runs\n");
            return;
        }
        g_matchSongBack = (uintptr_t)(base + kMatchSongBackRva);
        uint8_t patch[7] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
        const int32_t rel = (int32_t)((uintptr_t)&MatchSongStub - (uintptr_t)(base + kMatchSongPushRva + 5));
        memcpy(patch + 1, &rel, 4);
        DWORD old = 0;
        uint8_t* at = base + kMatchSongPushRva;
        if (!VirtualProtect(at, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
            LogMusic("MusicManager: the match loader hook could not be placed\n");
            return;
        }
        memcpy(at, patch, sizeof(patch));
        VirtualProtect(at, sizeof(patch), old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, sizeof(patch));
        g_matchSongHooked = true;
        LogMusic("MusicManager: the match loader loads the match's first song itself\n");
    }

    // OnMatchInit: what the loader took for this match (-1: the game's own song). A load more
    // than a minute old, or for another song than the match's, was not this match's.
    int TakeLoadedOpener(int* gameSlot) {
        const int track = (int)InterlockedExchange(&g_openerLoaded, -1);
        *gameSlot = (int)g_openerLoadedFor;
        if (track < 0) return -1;
        if (GetTickCount() - (DWORD)g_openerLoadedTick > 60000) {
            LogMusic("MusicManager: the match loader took track %d over a minute ago: not this match's\n", track);
            return -1;
        }
        int now = -1;
        __try {
            now = *(int*)((uintptr_t)GetModuleHandleA(nullptr) + AUDIO_MGR_RVA + BGM_ID_OFFSET);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            now = -1;
        }
        if ((now & ~0x300) != *gameSlot) {
            LogMusic("MusicManager: the match loader took track %d for game song %d, but the match's is %d\n", track, *gameSlot, now);
            return -1;
        }
        return track;
    }
}

void MusicManager::SetPeekFollowOpener(int (*provider)()) { g_peekFollowOpener = provider; }

int MusicManager::LastMatchLoaderSlot(unsigned* tick) {
    if (tick) *tick = (unsigned)g_loaderSlotTick;
    return (int)g_loaderSlot;
}

void MusicManager::ClearPublishedOpener() {
    AcquireSRWLockExclusive(&g_openerLock);
    g_openerShared.track = -1;
    g_openerShared.entry[0] = 0;
    g_openerShared.fullPath[0] = 0;
    memset(g_openerShared.skip, 0, sizeof(g_openerShared.skip));
    ReleaseSRWLockExclusive(&g_openerLock);
}

bool MusicManager::OnVictoryScreen() const {
    return g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_VictoryScreen;
}

// The song OnMatchInit would open the coming match on, as far as it can be told now; -1 for the
// game's own song (or one the loader should not be handed).
int MusicManager::MatchOpenerToLoad() {
    if (!IsTrackOverrideMode()) return -1;   // versus, online and training only (replays keep theirs)
    if (g_peekFollowOpener) {
        const int follow = g_peekFollowOpener();
        if (follow == -3) return -1;    // listening along, and not by the loader
        if (follow >= 0) return follow; // the decider's, which OnMatchInit will follow
    }
    // This side's own: as OnMatchInit decides it (it takes this very draw).
    return PredictOpener();
}

void MusicManager::PublishMatchOpener() {
    if (!m_initialized) return;
    InstallMatchSongHook();
    // Outside a match, and on its victory screen: an offline rematch loads the next match from
    // there without leaving the match scene.
    if (!g_matchSongHooked || (IsInMatch() && !OnVictoryScreen())) return;
    MatchOpenerShared next;
    memset(&next, 0, sizeof(next));   // compared and copied whole, padding included
    next.track = -1;
    const int track = MatchOpenerToLoad();
    const char* name = track >= 0 ? GetBgmFilename(track) : nullptr;
    if (name && strlen(name) + 5 <= sizeof(next.entry) - 16) {
        next.track = track;
        _snprintf_s(next.entry, _TRUNCATE, "%s.pac", name);
        if (_snprintf_s(next.fullPath, _TRUNCATE, "%s\\data\\Sound\\BGM\\%s.pac", GetGameDirectory().c_str(), name) < 0)
            next.track = -1;
        // A game song with a playlist of its own opens on that (DecideSongList): left to it.
        if (m_listsSet) {
            for (int slot = 0; slot < kGameSongSlots; ++slot) {
                int song = GameSongToTrackId(slot);
                if (song < 0) continue;
                if (song == RebellionIII::kBaseTrackId && RebellionIII::Effective()) song = RebellionIII::kTrackId;
                const auto it = m_songLists.find(song);
                next.skip[slot] = it != m_songLists.end() && it->second.ids.size() >= 2;
            }
        }
    }
    if (next.track < 0) { next.entry[0] = 0; next.fullPath[0] = 0; memset(next.skip, 0, sizeof(next.skip)); }
    AcquireSRWLockShared(&g_openerLock);
    const bool same = memcmp(&next, &g_openerShared, sizeof(next)) == 0;
    ReleaseSRWLockShared(&g_openerLock);
    if (same) return;
    AcquireSRWLockExclusive(&g_openerLock);
    memcpy(&g_openerShared, &next, sizeof(next));
    ReleaseSRWLockExclusive(&g_openerLock);
    if (next.track >= 0)
        LogMusic("MusicManager: the next match's first song, for the game to load: track %d (%s)\n", next.track, next.entry);
    else
        LogMusic("MusicManager: the next match opens on the game's own song\n");
}

// OnMatchInit, the loader having loaded `trackId` in place of game song slot `gameSong`: the mod
// keeps track of it as if it had played it (the playlist, the Jukebox, music sharing), and leaves
// the banks to the game.
void MusicManager::AdoptLoadedOpener(int trackId, int gameSong) {
    const int gameTrack = GameSongToTrackId(gameSong);
    if (IsNativeGameTrackId(gameTrack)) {
        m_gameMusicId = gameTrack;
        m_anchorTrackId = gameTrack;
    }
    AdoptGameSong(trackId);
    m_reclockGameSong = false;
    // The file the loader read sits in the match song's file slot (0x3F): a shared song still
    // arriving is filled in there as it comes (WritePlaying), as it is in the mod's own slot.
    NotePlayingFromLoaderSlot(trackId);
    // The song playing is this track, whatever the game's song id reads; but the banks are the
    // game's own (m_modControllingBgm / m_customBgmLoaded stay false: nothing to clear at the
    // match's end, the confirm dialog or a scene exit, exactly as for the game's own song).
    m_openerLoaded = true;
    if (IsTrackOverrideMode())
        m_lastPlaylistTrackId = trackId;
    const char* bgmName = GetBgmFilename(trackId);
    char blocks[96];
    FormatPlayerSetupBlocks(blocks, sizeof(blocks));
    char diag[320];
    sprintf_s(diag, sizeof(diag),
        "track %d (%s, %s) reason=match opener, loaded by the game online=%d matchState=%d sessionFrame=%d %s",
        trackId, bgmName ? bgmName : "?", TrackKind(trackId, bgmName ? bgmName : ""),
        (g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional()) ? 1 : 0,
        m_lastMatchState, DesyncDiagnostics::GetSessionFrame(), blocks);
    LogMusic("[Jukebox] changed to %s\n", diag);
    DesyncDiagnostics::NoteMusicChange(diag);
}

int MusicManager::PredictOpener() {
    if (IsInMatch() && !OnVictoryScreen()) return -1;
    // The same question OnMatchInit will ask, asked now. The mode is the match's to be (online
    // or versus), not the menu's, so it is not checked here; OnMatchInit only uses the draw
    // when the match does override its song.
    const bool isRematch = m_rematchPending;
    const MatchTrackChoice choice = isRematch ? m_rematchTrackChoice : m_matchStartTrackChoice;
    if (!m_enabled || choice == MatchTrackChoice::CharacterSelectTrack) { m_predictedOpener = -1; return -1; }
    // Drawn once and kept until the match plays it, for as long as the question stays the same.
    // Keyed on the choice, not on the rematch flag (Scumplank 2026-12-22): switching "Play the
    // last one" to "Next song" kept the last one's draw, so the match opened on the same song
    // again; and the flag flipping on the way back to character select drew a second time,
    // skipping a song of an in-order playlist.
    // Also keyed on the last song played: going back to character select forgets it, and the
    // match then starts the list as OnMatchInit would (not "the last one" of the set before).
    if (m_predictedOpener >= 0 && m_predictedChoice == choice && m_predictedLast == m_lastPlaylistTrackId) return m_predictedOpener;
    int pick = -1;
    const int last = m_lastPlaylistTrackId;
    UndoPeek();   // the last match's "next song" never played: the list goes on from before it
    // A draw for the other question (the rematch's, then back to character select) never
    // played either. Asked only while someone listened along before; asked before every match
    // now (the match loader hook), so this keeps an in-order list from skipping a song.
    if (m_predictHeld) { RestoreListState(m_prePredict); m_predictHeld = false; }
    // The match is over (or this is a menu): drawn the way OnMatchInit draws, from "Every match"
    // with a fresh deck, not from the last match song's own playlist, which stays active until
    // the next OnMatchInit (asked from the victory screen now, and after it by music sharing).
    m_songListActive = false;
    m_songPos = -1;
    m_listDeck.clear();
    m_listDeckUsed = false;
    m_listDone = false;
    if (choice == MatchTrackChoice::LastPlayedTrack && last >= 0 && GetBgmFilename(last) && IsTrackEnabled(last))
        pick = last;
    else {
        int startFrom = last >= 0 ? last : m_anchorTrackId;
        if (!GetBgmFilename(startFrom)) startFrom = -1;
        m_prePredict = SaveListState();
        m_predictHeld = true;
        pick = OpenerAfter(startFrom);
    }
    m_predictedOpener = pick;
    m_predictedChoice = choice;
    m_predictedLast = last;
    return pick;
}

int MusicManager::OpenerAfter(int startFrom) {
    const int pick = SelectNextTrackAfter(startFrom);
    if (pick >= 0 || !m_listsSet || m_songListActive || !m_listDone)
        return pick;
    // "Every match" set to "then repeat the last" has played to its end: the match opens on that
    // last song. NextFromList's -1 means "the song goes on" inside a match, but at a match start
    // it left the game's own song, for every match after the list's end until the game was
    // restarted (Scumplank 2026-12-22: "it plays the game OST", queuedTrack=-1 with choice=1).
    const std::vector<int>& ids = m_everyList.ids;
    if (m_everyPos >= 0 && m_everyPos < (int)ids.size()) {
        LogMusic("MusicManager: \"Every match\" has played to its end: the match opens on its last song (track %d)\n", ids[m_everyPos]);
        return ids[m_everyPos];
    }
    return pick;
}

void MusicManager::OnMatchInit() {
    // Which of the two questions this match is answering. A rematch is only ever a thing
    // in VS/Online, where the victory screen sets m_rematchPending; everything else,
    // Training included, is a match start.
    const bool isRematch = m_rematchPending && IsVersusMode();
    const MatchTrackChoice choice = isRematch ? m_rematchTrackChoice : m_matchStartTrackChoice;
    const bool overrideTrack = IsTrackOverrideMode() && choice != MatchTrackChoice::CharacterSelectTrack;
    const int lastPlaylistTrack = m_lastPlaylistTrackId;
    UndoPeek();   // a draw told ahead in the last match whose song never played
    // PredictOpener's draw for another question (or for a match that plays no opening song)
    // never plays: the list goes on from before it.
    const bool predictionFits = overrideTrack && m_predictedOpener >= 0 && m_predictedChoice == choice && m_predictedLast == lastPlaylistTrack;
    if (m_predictHeld && !predictionFits) {
        RestoreListState(m_prePredict);
        m_predictHeld = false;
    }
    m_matchInitSeen = true;
    m_matchStartMs = JukeboxPlayer::NowClockMs();
    m_rematchPending = false;
    m_pendingRematchTrackId = -1;
    m_pendingTrackAttempts = 0;
    m_songListActive = false;
    m_songListDecided = false;
    m_framesInMatch = 0;
    m_songPos = -1;
    m_listDeck.clear();
    m_listDeckUsed = false;
    m_listDone = false;

    LogMusic("MusicManager: OnMatchInit - resetting BGM state (current=%d anchor=%d controlling=%d loaded=%d mode=%d rematch=%d lastPlaylist=%d)\n",
        m_currentTrackId, m_anchorTrackId, m_modControllingBgm ? 1 : 0, m_customBgmLoaded ? 1 : 0,
        g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1, isRematch ? 1 : 0, lastPlaylistTrack);
    if (m_customBgmLoaded || m_modControllingBgm) {
        ClearBgmForSceneExit();
    }

    // Every match initially loads the Character Select track (the anchor).
    // Re-sync bookkeeping to that native track first; the user's choice for this
    // match, if it is not that track, is queued below and applied only after the
    // fight's audio bank finishes initializing.
    m_customBgmLoaded = false;
    m_modControllingBgm = false;
    m_openerLoaded = false;
    // Its id may be the last match's (a rematch: the same characters' song), which the
    // detection below would take for no change and leave on the last match's clock.
    m_reclockGameSong = true;
    if (GetBgmFilename(m_anchorTrackId) != nullptr) {
        m_currentTrackId = m_anchorTrackId;
        m_gameMusicId = m_anchorTrackId;
        m_currentTrack = nullptr;
        for (const auto& t : m_tracks) {
            if (t.id == m_anchorTrackId) { m_currentTrack = &t; break; }
        }
    }

    if (overrideTrack) {
        if (choice == MatchTrackChoice::LastPlayedTrack &&
            lastPlaylistTrack >= 0 &&
            GetBgmFilename(lastPlaylistTrack) &&
            IsTrackEnabled(lastPlaylistTrack)) {
            m_pendingRematchTrackId = lastPlaylistTrack;
        }

        // Everything else advances through the playlist. "Play the last one" lands here
        // too when there is no last one to play - on the first match of a session there
        // never is, and doing nothing there would leave exactly the game track the user
        // asked not to hear.
        //
        // The starting point is only a position in the playlist: -1 is a valid answer
        // meaning "from the top", which is what SelectNextTrackAfter does with a track it
        // cannot find. That matters because the anchor is not always known yet - entering
        // Training directly, the game's track has not been observed even once.
        // Drawn ahead already (music sharing told the listeners): that one, not a new draw.
        if (m_pendingRematchTrackId < 0 && predictionFits && GetBgmFilename(m_predictedOpener)) {
            m_pendingRematchTrackId = m_predictedOpener;
            LogMusic("MusicManager: the match opens on track %d, drawn ahead\n", m_predictedOpener);
        }
        if (m_pendingRematchTrackId < 0) {
            int startFrom = lastPlaylistTrack >= 0 ? lastPlaylistTrack : m_anchorTrackId;
            if (!GetBgmFilename(startFrom)) {
                startFrom = -1;
            }
            m_pendingRematchTrackId = OpenerAfter(startFrom);
        }
    }

    m_predictedOpener = -1;
    m_predictHeld = false;   // the draw is this match's now
    ClearPublishedOpener();  // this match's is loaded; the next one's is published from its victory screen
    // Listening along: the decider's opening song, made ready before the match.
    m_followingOpener = false;
    if (g_followOpener) {
        const int follow = g_followOpener();
        if (follow == -3) {
            // The game's own song, already pointed at the decider's: it plays as loaded.
            m_pendingRematchTrackId = -1;
            m_followingOpener = true;
            LogMusic("MusicManager: the match opens on the game's song, as the decider hears it\n");
        } else if (follow >= 0) {
            m_pendingRematchTrackId = follow;
            m_followingOpener = true;
            LogMusic("MusicManager: the match opens on the decider's song (track %d)\n", follow);
        }
    }

    // The match loader took this match's first song itself (the hook at 0x5566E4): it is what
    // the game plays from the first moment, so nothing is queued to replace it.
    {
        int loadedFor = -1;
        const int loaded = TakeLoadedOpener(&loadedFor);
        if (loaded >= 0) {
            if (m_pendingRematchTrackId < 0 || m_pendingRematchTrackId == loaded) {
                if (m_pendingRematchTrackId < 0)
                    LogMusic("MusicManager: the game loaded track %d for this match, which now opens on its own song: track %d stays\n", loaded, loaded);
                m_pendingRematchTrackId = -1;
                AdoptLoadedOpener(loaded, loadedFor);
            } else {
                LogMusic("MusicManager: the game loaded track %d for this match, but it opens on track %d: that one follows\n",
                    loaded, m_pendingRematchTrackId);
            }
        }
    }

    LogMusic("MusicManager: Match track choice=%d (rematch=%d) queuedTrack=%d anchor=%d enabled=%d\n",
        (int)choice, isRematch ? 1 : 0, m_pendingRematchTrackId, m_anchorTrackId, m_enabled ? 1 : 0);

    // The queued track is applied from Update(), which does nothing at all while rotation
    // is switched off - so say so here rather than leaving a silent "it just played the
    // game's song" to be worked out from behaviour.
    if (m_pendingRematchTrackId >= 0 && !m_enabled) {
        LogMusic("MusicManager: Rotation is off, so the queued track %d will NOT be played\n",
            m_pendingRematchTrackId);
    }
}

namespace { int (*g_followNext)() = nullptr; }

void MusicManager::Update() {
    if (!m_initialized) return;
    if (m_matchInitSeen && !IsInMatch()) { m_matchInitSeen = false; m_openerLoaded = false; }

    PollCustomMusicDiscovery();
    PollPlaylistJobs();

    if (m_pendingPlay) {
        m_pendingPlayRetries++;
        if (m_pendingPlayRetries > 300) {
            LogMusic("MusicManager: Pending play TIMEOUT for cue %s\n", m_pendingCueName.c_str());
            m_pendingPlay = false;
            m_pendingSoundObj = nullptr;
        } else {
            __try {
                HMODULE hMod = GetModuleHandleA(nullptr);
                if (hMod) {
                    uintptr_t modBase = (uintptr_t)hMod;
                    void* audioSingleton = *(void**)(modBase + 0x8929C8);
                    if (audioSingleton) {
                        void* bgmPlayer = *(void**)((uintptr_t)audioSingleton + 0x2C);
                        if (bgmPlayer) {
                            void* vtable = *(void**)bgmPlayer;
                            typedef int (__thiscall *PlayBgmFuncType)(void* thisPtr, void* soundObj, const char* path);
                            PlayBgmFuncType playBgm = (PlayBgmFuncType)*(uintptr_t*)((uintptr_t)vtable + 0x30);
                            
                            int state = *(int*)((uintptr_t)bgmPlayer + 0x40);
                            if (state == 1) {
                                playBgm(bgmPlayer, m_pendingSoundObj, m_pendingCueName.c_str());
                            }
                            state = *(int*)((uintptr_t)bgmPlayer + 0x40);
                            if (state == 2) {
                                int success = playBgm(bgmPlayer, m_pendingSoundObj, m_pendingCueName.c_str());
                                if (success) {
                                    LogMusic("MusicManager: Pending play succeeded for cue %s on try %d!\n", 
                                        m_pendingCueName.c_str(), m_pendingPlayRetries);
                                    m_pendingPlay = false;
                                    m_pendingSoundObj = nullptr;
                                }
                            }
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                LogMusic("MusicManager: Exception in pending play retry! Code 0x%08X\n", GetExceptionCode());
                m_pendingPlay = false;
                m_pendingSoundObj = nullptr;
            }
        }
    }

    // Acquire hook addresses if not yet set
    if (!s_musicSelectX && g_gameVals.musicSelect_X) {
        s_musicSelectX = g_gameVals.musicSelect_X;
        s_musicSelectY = g_gameVals.musicSelect_Y;
        LogMusic("MusicManager: Acquired musicSelect_X at frame level\n");

        if (s_musicSelectX) {
            const int startupId = MusicSelectMenu::SelectedTrackId();
            if (IsNativeGameTrackId(startupId)) { // the menu may not be built yet
                m_gameMusicId = startupId;
                m_currentTrackId = startupId;
                for (const auto& track : m_tracks) {
                    if (track.id == startupId) {
                        m_currentTrack = &track;
                        break;
                    }
                }
            }
        }
    }

    // Detect leaving the match scene (e.g. Training -> Character Select / Main
    // Menu) and soft-reset our custom BGM. A non-selectable leftover track
    // otherwise errors Character Select (red debug screen / lock-up). Runs even
    // if rotation was toggled off mid-match, so a loaded track still gets cleaned
    // up; gated on m_customBgmLoaded so it only fires when we actually took over.
    DetectSceneExitAndUnload();

    // Replacements and Rebellion III as Jukebox tracks, whatever the screen and whether
    // rotation is on: the Jukebox list and the music picker's preview play them. Before
    // 2026-12-13 this ran only during a match with rotation on, so with rotation off neither
    // existed (the preview played the vanilla song, and Rebellion III's would not play).
    SyncReplacementTracks();

    // A match whose song has a playlist: decided once the game's song is known.
    if (m_listsSet && IsInMatch() && !m_songListDecided) {
        if (++m_framesInMatch >= 20) {
            UpdateMusicState();
            DecideSongList();
        }
    }

    if (!m_enabled && !m_songListActive) {
        // Rotation off: still follow what the game plays, so the Jukebox names the song
        // that is on (it showed its first entry, Rebellion II, for every match before
        // 2026-12-13). UpdateMusicState only reads, apart from undoing a song the Jukebox
        // itself loaded, which it cannot have done while off.
        if (IsInMatch()) UpdateMusicState();
        // The decider applies its queued opening song only once the match's song list is
        // decided (Update's main path): the same rule here, so both start it on the same frame.
        if (IsInMatch() && m_followingOpener && (!m_listsSet || m_songListDecided || SharingNow())) ApplyPendingRematchTrack();
        // Listening along: the decider's next song still starts at the end of this one.
        if (IsInMatch() && g_followNext && !m_confirmDialogActive && g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_Fight)
            ChangeMusicIfNeeded(true);
        return;
    }
    if (!IsInMatch()) return;

    // --- "Return to Character Select?" confirm-dialog handling ---
    // While this dialog is up, restore the initially-selected (selectable) anchor
    // track so the game's exit-to-Character-Select validation reads a supported
    // track (this is what avoids the red debug Character Select screen). Rotation
    // is suspended while the dialog is up; if the user cancels, the interrupted
    // track is re-played.
    {
        bool dialogUp = CheckConfirmDialogUp();
        if (dialogUp && !m_confirmDialogActive) {
            if (m_customBgmLoaded) {
                m_preDialogTrackId = m_currentTrackId;
                LogMusic("MusicManager: Confirm dialog opened -> restoring anchor track %d (interrupting %d)\n",
                    m_anchorTrackId, m_preDialogTrackId);
                RestoreAnchorForSceneExit();
            }
            m_confirmDialogActive = true;
            m_dialogClosedTimer = 0;
        } else if (!dialogUp && m_confirmDialogActive) {
            // Dialog just closed: begin a debounce to distinguish cancel vs confirm.
            m_confirmDialogActive = false;
            m_dialogClosedTimer = 1;
        }

        if (m_dialogClosedTimer > 0) {
            bool stillInMatch = g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch;
            if (!stillInMatch) {
                m_dialogClosedTimer = 0;   // confirmed: we moved to another scene
            } else if (++m_dialogClosedTimer >= 45) { // ~0.75s still in match => cancelled
                if (m_preDialogTrackId >= 0 && m_preDialogTrackId != m_currentTrackId) {
                    LogMusic("MusicManager: Confirm dialog cancelled -> re-playing track %d\n", m_preDialogTrackId);
                    PlayTrack(m_preDialogTrackId, false, "confirm-dialog-cancelled");
                }
                m_preDialogTrackId = -1;
                m_dialogClosedTimer = 0;
            }
        }
    }

    // Log current state periodically
    static int logTimer = 0;
    logTimer++;
    if (logTimer % 600 == 0) {
        LogMusic("MusicManager: BGM menu cursor=(%d,%d) -> track %d, currentTrackId=%d\n",
            s_musicSelectX ? *s_musicSelectX : -1, s_musicSelectY ? *s_musicSelectY : -1,
            MusicSelectMenu::SelectedTrackId(), m_currentTrackId);
    }

    UpdateMusicState();

    // With playlists, the match's opening track waits until it is known whether the match's
    // song has a playlist of its own (which then wins over the rotation's pick).
    if (!m_listsSet || m_songListDecided || SharingNow())
        ApplyPendingRematchTrack();

    // Only auto-rotate when actively fighting and the confirm dialog isn't open.
    if (!m_confirmDialogActive && g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_Fight) {
        ChangeMusicIfNeeded();
    }
}

// The confirm dialog's message id (format 'e' + 3 digits, e.g. "e144"/"e384") is
// only present in the game's render-phase UI buffer at this slot — it reads as
// zero from the logic phase (MusicManager::Update). So the render path calls
// PollDialogRenderPhase() each frame to latch whether the dialog is visible, and
// Update() consumes that via CheckConfirmDialogUp().
bool MusicManager::CheckConfirmDialogUp() {
    return m_dialogSeenInRender;
}

void MusicManager::PollDialogRenderPhase() {
    HMODULE hMod = GetModuleHandleA(nullptr);
    if (!hMod) { m_dialogSeenInRender = false; return; }
    uintptr_t base = (uintptr_t)hMod;

    auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    auto isMsgId = [&](const char* p) {
        return p[0] == 'e' && isDigit(p[1]) && isDigit(p[2]) && isDigit(p[3]);
    };

    bool seen = false;
    bool sig1 = false, sig2 = false; // diagnostic: which signal identified it
    int sig2Slot = -1;                 // diagnostic: which element slot matched
    __try {
        // Signal 1: the dialog's message id (e.g. "e144") at this slot. It's
        // transient, so also check the button-element colors below.
        const char* slot = (const char*)(base + 0x613900);
        if (isMsgId(slot)) {
            sig1 = true;
        } else {
            const char* region = (const char*)(base + 0x6138E0);
            for (int off = 0; off < 0x40; off++) {
                if (isMsgId(region + off)) { sig1 = true; break; }
            }
        }

        // Signal 2: the confirm dialog's button elements live in this UI array and
        // carry the colors 0x4effffff / 0x2effffff (highlighted / non-highlighted).
        // These specific colors appear only while this dialog is up (the pause
        // menu uses different element colors), so they identify the dialog itself.
        if (!sig1) {
            int slotIndex = 0;
            for (uintptr_t off = 0x613884; off <= 0x61398c; off += 0x18, slotIndex++) {
                unsigned int color = *(const unsigned int*)(base + off);
                if (color == 0x4effffffu || color == 0x2effffffu) {
                    sig2 = true;
                    sig2Slot = slotIndex;
                    break;
                }
            }
        }
        seen = sig1 || sig2;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        seen = false;
    }

    // The "return to character select?" confirm dialog lives in the pause menu,
    // which is only reachable during an active fight (MatchState_Fight). It can
    // NOT appear during the pre-fight intro (MatchState_NotStarted), the
    // round-sign / countdown (MatchState_RebelActionRoundSign) or match
    // initialization (MatchState_Initialization). However, the countdown overlay
    // briefly paints one of the UI slots scanned by Signal 2 with the dialog's
    // button colors, producing a single-frame false positive while MatchState==2
    // (observed in DEBUG.txt). That false latch then runs the close-debounce
    // window which blanks the jukebox display. Suppressing the detection in the
    // pre-fight states removes the false positive entirely and cannot affect the
    // real pause-menu dialog. If MatchState is unreadable, fall back to accepting
    // the detection so a transient read failure can never break the real dialog.
    if (seen) {
        int matchState = -1;
        __try {
            if (g_gameVals.pMatchState) matchState = *g_gameVals.pMatchState;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            matchState = -1;
        }
        if (matchState == MatchState_NotStarted ||
            matchState == MatchState_RebelActionRoundSign ||
            matchState == MatchState_Initialization) {
            seen = false;
        }
    }

    // Hysteresis: expose the detection only after the (gated) signal has been
    // continuously present for a short run. The real dialog stays on screen
    // until the user answers it, so a 50 ms latch delay is imperceptible and
    // can't make a real dialog miss its anchor restore in time; but transient
    // single-frame UI flashes (like the countdown overlay hit above) never
    // latch the "dialog is up" state at all.
    const bool gatedSeen = seen;
    {
        auto now = std::chrono::steady_clock::now();
        if (seen) {
            if (!m_dialogSeenRunActive) {
                m_dialogSeenRunActive = true;
                m_dialogSeenRunStart = now;
            }
            seen = (now - m_dialogSeenRunStart) >= std::chrono::milliseconds(50);
        } else {
            m_dialogSeenRunActive = false;
        }
    }

    m_dialogSeenInRender = seen;

    // Diagnostic: trace the dialog state machine (which signal fired, the
    // gated/exposed state, and the latch/debounce transitions). Kept because
    // this detector is heuristic and this area has proven fragile.
    {
        static bool s_lastGated = false;
        static bool s_lastSeen = false;
        static bool s_lastActive = false;
        static bool s_lastDebounce = false;
        bool debounce = (m_dialogClosedTimer > 0);
        if (gatedSeen != s_lastGated || seen != s_lastSeen ||
            m_confirmDialogActive != s_lastActive || debounce != s_lastDebounce) {
            int gs = -1, ms = -1;
            __try {
                if (g_gameVals.pGameState) gs = *g_gameVals.pGameState;
                if (g_gameVals.pMatchState) ms = *g_gameVals.pMatchState;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            LogMusic("MusicManager: DialogState gated=%d seen=%d (sig1=%d sig2=%d slot=%d) active=%d debounce=%d(timer=%d) GameState=%d MatchState=%d track=%d\n",
                gatedSeen ? 1 : 0, seen ? 1 : 0, sig1 ? 1 : 0, sig2 ? 1 : 0, sig2Slot,
                m_confirmDialogActive ? 1 : 0, debounce ? 1 : 0, m_dialogClosedTimer,
                gs, ms, m_currentTrackId);
            s_lastGated = gatedSeen;
            s_lastSeen = seen;
            s_lastActive = m_confirmDialogActive;
            s_lastDebounce = debounce;
        }
    }

    // Update wall-clock timers in the render loop so they keep ticking even when paused.
    //
    // Re-arm the wall-clock anchor ONLY while truly outside the match scene
    // (menus / character select / loading), so the next match starts clean. Do
    // NOT re-arm during the in-match post-dialog debounce (ShouldShowPlayback()
    // false while m_dialogClosedTimer > 0): that window is also entered when the
    // confirm-dialog detector false-positives on the versus/online intro /
    // round-countdown overlay, and re-arming there desyncs the timer from the
    // BGM that is still playing (the jukebox UI resets to 0:00 and rotation
    // fires late by the whole intro+countdown duration). While in the match,
    // m_songStartTime is owned by track detection (UpdateMusicState) and by
    // PlayTrackPhysically; leaving it untouched here keeps it correct.
    if (!IsInMatch()) {
        m_clockPaused = false;
        m_songStartTime = std::chrono::steady_clock::now();
        m_songPlaybackFrames = 0;
        m_framesSinceLastChange = 0;
    } else if (m_currentTrackId >= 0 && !m_confirmDialogActive && !(m_gameMusicId >= 600 && m_gameMusicId <= 611)) {
        auto now = m_clockPaused ? m_clockPausedAt : std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - m_songStartTime).count();
        int elapsedFrames = (int)(elapsed * 60.0);
        m_songPlaybackFrames = elapsedFrames;
        m_framesSinceLastChange = elapsedFrames;
    }
}

void MusicManager::SetClockPaused(bool paused) {
    if (paused == m_clockPaused) return;
    const auto now = std::chrono::steady_clock::now();
    if (paused)
        m_clockPausedAt = now;
    else
        m_songStartTime += now - m_clockPausedAt;   // the paused time was not heard
    m_clockPaused = paused;
}

bool MusicManager::IsInMatch() const {
	// "In a match" = the match SCENE is active (stage intro, the fight, and round
	// results), i.e. GameState_InMatch — covers Training / Challenge / local VS /
	// online. Using the scene (not just MatchState_Fight) means the song timer
	// starts when the stage BGM actually begins during the intro, not a few
	// seconds late at the fight countdown.
	return g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch;
}

bool MusicManager::ShouldShowPlayback() const {
	// Show playback info while in the match scene, but NOT while we're in the
	// post-dialog debounce (m_dialogClosedTimer > 0) — that window covers the
	// exit transition to Character Select / Main Menu, where the track is no
	// longer playing, so the UI should read "None" / 00:00 there.
	return IsInMatch() && m_dialogClosedTimer == 0;
}

void MusicManager::UpdateMusicState() {
	// Log match-state transitions and, the moment the match transitions to the
	// victory screen (WinLoseSign(5) -> VictoryScreen(7)), clear the mod's BGM
	// footprint WHILE THE AUDIO ENGINE IS STILL ALIVE. The game's own teardown
	// starts right after this transition, and by the time the victory-screen
	// entry hook (OnMatchRematch) fires, Bank[13] is already mid-teardown:
	// destroying our direct-XACT state there (foreign banks + cue arrays over
	// native structures) halts the game's audio clock, and the main thread then
	// waits on that clock forever -> black screen instead of the match summary.
	// Clearing early (the same proven cleanup as the Character-Select exit)
	// leaves the teardown nothing foreign to choke on; the summary's scene init
	// then rebuilds Bank[13] natively and reloads the originally-selected song.
	{
		int ms = (g_gameVals.pMatchState) ? *g_gameVals.pMatchState : -1;
		if (ms != m_lastMatchState) {
			LogMusic("MusicManager: MatchState %d -> %d (currentTrack=%d, modControlling=%d, customLoaded=%d)\n",
				m_lastMatchState, ms, m_currentTrackId, m_modControllingBgm ? 1 : 0, m_customBgmLoaded ? 1 : 0);
			if (ms == MatchState_VictoryScreen) {
				m_rematchPending = IsVersusMode();
				LogMusic("MusicManager: Victory screen; VS/Online rematch pending=%d lastPlaylist=%d\n",
					m_rematchPending ? 1 : 0, m_lastPlaylistTrackId);
				if (m_customBgmLoaded || m_modControllingBgm) {
					LogMusic("MusicManager: Match end (-> VictoryScreen) with custom BGM active: clearing footprint before teardown\n");
					ClearBgmForSceneExit();
				}
			}
			m_lastMatchState = ms;
		}
	}

	// Read the ACTUAL playing BGM ID from the audio engine, not the menu cursor
	int gameMusicId = -1;

	HMODULE hMod = GetModuleHandleA(nullptr);
	if (hMod) {
		__try {
			gameMusicId = GameSongToTrackId(*(int*)((uintptr_t)hMod + AUDIO_MGR_RVA + BGM_ID_OFFSET));
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			return;
		}
	}

	if (gameMusicId < 0) return;

	// Yield control to the game's native Astral Finish BGM if detected (IDs 600-611)
	if (gameMusicId >= 600 && gameMusicId <= 611) {
		if (m_customBgmLoaded || m_modControllingBgm) {
			LogMusic("MusicManager: Astral Finish BGM %d detected. Yielding control.\n", gameMusicId);
			ClearBgmForSceneExit();
		}
		return;
	}

	// audioMgr+0x1690 doesn't always hold a BGM track id: in some menus the game
	// reuses it. (96 and 112, once taken for such values, were Stardust Memory and the
	// old Rebellion: game slots, read before GameSongToTrackId translated them.) Only accept values that map to a real BGM
	// file, so a bogus read can't become the "anchor" we present to the game
	// on scene exit (presenting a nonexistent BGM id to Character Select is
	// exactly what makes its validation blow up).
	bool validTrackId = IsNativeGameTrackId(gameMusicId);
	if (!validTrackId && gameMusicId != m_currentTrackId) {
		static int s_lastIgnoredBgmId = -1;
		if (gameMusicId != s_lastIgnoredBgmId) {
			LogMusic("MusicManager: Ignoring non-track BGM id %d from audioMgr+0x1690\n", gameMusicId);
			s_lastIgnoredBgmId = gameMusicId;
		}
	}

	// Detect if the game changed the music. Only while the mod is NOT in control:
	// once we're rotating (m_modControllingBgm), m_currentTrackId is authoritative
	// (set by PlayTrack) and audioMgr+0x1690 holds our supported "anchor" id, so we
	// must not let it override the real track.
	// The song's clock, for a song adopted before it started (AdoptGameSong).
	if (m_adoptClock) {
		const long long played = GameSongPlayedMs();
		if (played > 0) {
			m_songStartTime = std::chrono::steady_clock::now() - std::chrono::milliseconds(played);
			m_adoptClock = false;
		} else if (MatchElapsedMs() >= 0.0 && MatchElapsedMs() < 15000.0) {
			// Not started yet (online it waits for the other side): it is at its start, not
			// counting the wait, so the Jukebox and music sharing do not read it as further on.
			m_songStartTime = std::chrono::steady_clock::now();
		} else {
			m_adoptClock = false;   // no clock to read: counted from here
		}
	}
	if (m_modControllingBgm || m_followingOpener || m_openerLoaded) m_reclockGameSong = false;
	if (validTrackId && !m_modControllingBgm && !m_followingOpener && !m_openerLoaded && (gameMusicId != m_currentTrackId || m_reclockGameSong)) {
		m_reclockGameSong = false;
		m_gameMusicId = gameMusicId;
		m_currentTrackId = gameMusicId;

		// The game loaded this track itself (e.g. on entering training). It's a
		// normally-selectable track, so remember it as the safe "anchor" we present
		// back to the game while we play non-selectable tracks via XACT.
		m_anchorTrackId = gameMusicId;

		// Restart our playback timer and discover the track's true length from disk
		// so rotation still advances at end-of-song. The clock starts where the song did
		// (its cue's own clock), not when this noticed it: noticing takes a few frames more on
		// one PC than another, and two sides sharing music must reach its end together.
		m_framesSinceLastChange = 0;
		m_songPlaybackFrames = 0;
		m_songStartTime = std::chrono::steady_clock::now();
		m_songStartTime -= std::chrono::milliseconds(GameSongPlayedMs());
		m_currentTrackDurationFrames = GetTrackDurationFramesFromPac(gameMusicId);
		m_durationProbedTrackId = gameMusicId;

		m_currentTrack = nullptr;
		for (const auto& track : m_tracks) {
			if (track.id == gameMusicId) {
				m_currentTrack = &track;
				break;
			}
		}

		if (m_currentTrack) {
			int durSec = m_currentTrackDurationFrames / 60;
			LogMusic("MusicManager: Audio engine playing ID %d = \"%s\" (duration %d frames ~%02d:%02d)\n",
				gameMusicId, m_currentTrack->name.c_str(), m_currentTrackDurationFrames, durSec / 60, durSec % 60);
		}
	}

	// The block above is the ONLY place a game-loaded track's length was ever read, and it
	// runs on a CHANGE of track. The track the game is already playing when we start
	// watching never changes: m_currentTrackId is latched from musicSelect_X at startup and
	// re-synced to the anchor by OnMatchInit, so for that track no length is ever read.
	// That went unnoticed while the precomputed table covered the gap, but the table
	// describes shipped audio and is deliberately skipped for a replaced track - which then
	// has no length from either source and holds rotation for ever. Read it here instead,
	// once per track, so "no length" means the file could not be read rather than that
	// nothing asked.
	if (!m_modControllingBgm && m_currentTrackId >= 0 &&
		m_currentTrackDurationFrames <= 0 && m_durationProbedTrackId != m_currentTrackId) {
		m_durationProbedTrackId = m_currentTrackId;
		m_currentTrackDurationFrames = GetTrackDurationFramesFromPac(m_currentTrackId);
		const int durSec = m_currentTrackDurationFrames / 60;
		LogMusic("MusicManager: Read length of the already-playing track %d from disk: %d frames (~%02d:%02d)\n",
			m_currentTrackId, m_currentTrackDurationFrames, durSec / 60, durSec % 60);
	}
}

int MusicManager::GetRotationThresholdFrames() const {
	// Advance at the END OF THE SONG, using the live duration read from the wave bank of
	// whichever file is actually playing. What to do when that is missing depends on
	// whether the track has been replaced, which is what the two branches below decide.
	constexpr int MIN_PLAUSIBLE = 60; // 1s guard against a corrupt/short parse
	if (m_currentTrackDurationFrames > MIN_PLAUSIBLE) {
		return m_currentTrackDurationFrames;
	}
	// Nothing live to go on. The precomputed table was generated from the game's own audio,
	// so it only answers for a shipped track whose shipped audio is what is playing. Two
	// cases where it is not:
	//   - a replacement the Jukebox is playing as its own track: not in the table at all
	//   - a shipped track the GAME loaded while a replacement was live: the audio is the
	//     replacement's, so the table's number would cut it short - the original bug
	const char* bgmName = GetBgmFilename(m_currentTrackId);
	const bool gameIsPlayingAReplacement = !m_modControllingBgm && bgmName != nullptr &&
		BgmReplacementManager::GetInstance().HasActiveReplacement(bgmName, true);
	if (!IsReplacementTrackId(m_currentTrackId) && !gameIsPlayingAReplacement) {
		// Shipped track: the table is generated from the game's own audio and covers every
		// one of them, so the constant past it is only a safety net.
		int precomputed = GetTrackDuration(m_currentTrackId);
		if (precomputed > MIN_PLAUSIBLE) {
			return precomputed;
		}
		return MIN_FRAMES_BETWEEN_CHANGES;
	}

	// A replacement whose length is not known yet. 0 says "length unknown" -
	// ChangeMusicIfNeeded holds the song on it rather than advancing on a guess, and the
	// Jukebox's own "is there a total to show" check already renders that as no total.
	// That hold is only correct while the answer is still coming: the probe in
	// UpdateMusicState reads the length off disk once per track, and until it has run there
	// is a real length to wait for. Once it has run and come back empty the file cannot be
	// read at all, and holding for ever would strand the rotation on one song - which is
	// exactly what stranded a session on the replaced Ragna theme for twelve minutes. Fall
	// back the way this function did before replacements existed: the shipped track's own
	// length if we have it, else the two-minute net.
	if (m_durationProbedTrackId != m_currentTrackId) {
		// Warned once per track, because this runs every frame from ChangeMusicIfNeeded and
		// again from the Jukebox window.
		static int s_lastHeldTrackId = -1;
		if (s_lastHeldTrackId != m_currentTrackId) {
			s_lastHeldTrackId = m_currentTrackId;
			LogMusic("MusicManager: no duration yet for replaced track %d; holding rotation "
				"until its length has been read\n", m_currentTrackId);
		}
		return 0;
	}

	static int s_lastUnreadableTrackId = -1;
	if (s_lastUnreadableTrackId != m_currentTrackId) {
		s_lastUnreadableTrackId = m_currentTrackId;
		LogMusic("MusicManager: WARNING - could not read a length for replaced track %d; "
			"falling back to the original's length so rotation still advances\n",
			m_currentTrackId);
	}
	const int precomputed = GetTrackDuration(m_currentTrackId);
	return (precomputed > MIN_PLAUSIBLE) ? precomputed : MIN_FRAMES_BETWEEN_CHANGES;
}


void MusicManager::SetFollowNext(int (*provider)()) { g_followNext = provider; }

int MusicManager::PeekNextTrack() {
	if (m_repeatSingle) return m_currentTrackId;
	if (m_peekedNext == -3 || m_peekedFor != m_currentTrackId) {
		// The last draw told ahead was for a song that is no longer on (picked over by hand,
		// or the match ended): it never played, so the list does not move past it.
		UndoPeek();
		m_prePeek = SaveListState();
		m_peekHeld = true;
		m_peekedNext = SelectNextTrack();
		m_peekedFor = m_currentTrackId;
	}
	return m_peekedNext;
}

// Music sharing tells listeners the next song while the current one plays (PeekNextTrack), and
// that draw moves the playlist on. Online, every song change in a match (the game's song at
// load, the opening track, a pick by hand) drew one, so the songs drawn for songs that never
// ended were skipped: an in-order playlist jumped ahead each match, and one set to "then repeat
// the last" ran out after a couple of matches (Scumplank 2026-12-22). A draw only counts once
// its song plays.
MusicManager::ListState MusicManager::SaveListState() const {
	ListState st;
	st.everyPos = m_everyPos;
	st.songPos = m_songPos;
	st.deck = m_listDeck;
	st.deckUsed = m_listDeckUsed;
	st.done = m_listDone;
	st.shuffled = m_shuffledPlaylist;
	st.shuffleIndex = m_shuffleIndex;
	st.sequentialIndex = m_sequentialIndex;
	return st;
}

// The song after this one: the draw told ahead for it (which now counts), else a new draw.
int MusicManager::TakeNextTrack() {
	if (m_peekedNext != -3 && m_peekedFor == m_currentTrackId) {
		const int next = m_peekedNext;
		m_peekHeld = false;
		m_peekedNext = -3;
		return next;
	}
	UndoPeek();
	return SelectNextTrack();
}

void MusicManager::RestoreListState(const ListState& st) {
	m_everyPos = st.everyPos;
	m_songPos = st.songPos;
	m_listDeck = st.deck;
	m_listDeckUsed = st.deckUsed;
	m_listDone = st.done;
	m_shuffledPlaylist = st.shuffled;
	m_shuffleIndex = st.shuffleIndex;
	m_sequentialIndex = st.sequentialIndex;
}

void MusicManager::UndoPeek() {
	if (m_peekHeld) {
		RestoreListState(m_prePeek);
		m_peekHeld = false;
	}
	m_peekedNext = -3;
}

void MusicManager::ChangeMusicIfNeeded(bool followOnly) {
	// Advance at the end of the current song (its true duration). A threshold of 0 means
	// that length is unknown, in which case the song is held rather than advanced on a guess.
	const int threshold = GetRotationThresholdFrames();

	if (threshold <= 0 || m_framesSinceLastChange < threshold) {
		return;
	}

	// Listening along: the decider's next song, at the same moment the decider's starts.
	if (g_followNext) {
		const int follow = g_followNext();
		if (follow != -1)
			LogMusic("MusicManager: song %d ended (%d frames): listening along says %d\n", m_currentTrackId, m_framesSinceLastChange, follow);
		// The decider's next is this same song (its plan repeats it): it goes on looping here as
		// there. PlayTrack would answer "already playing" without starting the clock over, so the
		// end fired again every frame (Heythan 12-20: 3,169 "the song ended" lines in 53 s).
		if (follow == -2 || (follow >= 0 && follow == m_currentTrackId)) {   // the song goes on (loops), like the decider's: its clock starts over
			m_songStartTime += std::chrono::milliseconds((long long)threshold * 1000 / 60);
			m_framesSinceLastChange = 0;
			return;
		}
		if (follow >= 0) {
			UndoPeek();
			if (PlayTrack(follow, false, "listen along: the decider's next song"))
				return;
		}
	}
	if (followOnly) {   // no rotation of this side's own: the song loops, its clock starts over
		m_songStartTime += std::chrono::milliseconds((long long)threshold * 1000 / 60);
		m_framesSinceLastChange = 0;
		return;
	}

	// Repeat Single: restart the current track instead of advancing.
	if (m_repeatSingle) {
		int current = m_currentTrackId;
		if (current >= 0) {
			m_currentTrackId = -1;          // bypass the "already playing" guard
			PlayTrack(current, false, "repeat-single"); // replay the same track
		}
		return;
	}

	// Select the next track. A track that cannot be played at all - its .pac renamed,
	// deleted or otherwise unreadable, which is easy to arrange in a folder people mod -
	// must not stop the rotation: SelectNextTrack keys off m_currentTrackId, and a failed
	// PlayTrack leaves that untouched, so in Sequential the same unplayable id would be
	// chosen again on the very next frame, for ever. The song already playing just keeps
	// looping and rotation looks dead. Step over the bad track instead, bounded by the
	// size of the playlist so a folder full of broken files still costs one frame.
	const PlayList* list = m_listsSet ? ActiveList() : nullptr;
	int candidates = m_listsSet ? (list ? (int)list->ids.size() : 0) : (int)GetEnabledTracks().size();
	// The pick told ahead (PeekNextTrack) is the one that plays.
	int nextTrackId = TakeNextTrack();
	while (nextTrackId >= 0 && candidates-- > 0) {
		if (PlayTrack(nextTrackId, false, "rotation-track-ended"))
			return;
		LogMusic("MusicManager: Track %d could not be played; skipping it in the rotation\n",
			nextTrackId);
		nextTrackId = SelectNextTrackAfter(nextTrackId);
	}
}

int MusicManager::SelectNextTrack() {
    return SelectNextTrackAfter(m_currentTrackId);
}

int MusicManager::SelectNextTrackAfter(int trackId) {
    if (m_listsSet)
        return NextFromList(trackId);
    std::vector<MusicTrack> enabledTracks = GetEnabledTracks();
    if (enabledTracks.empty()) return -1;

    // Find current index in enabled tracks
    int currentIndex = -1;
    for (size_t i = 0; i < enabledTracks.size(); i++) {
        if (enabledTracks[i].id == trackId) {
            currentIndex = (int)i;
            break;
        }
    }

    if (m_rotationMode == MusicRotationMode::Sequential) {
        // Play in order, wrapping back to the start at the end of the playlist —
        // the music never stops on its own (Repeat Single covers looping one
        // track; there's no "end of playlist" state).
        int nextIndex = currentIndex + 1;
        if (nextIndex >= (int)enabledTracks.size()) {
            nextIndex = 0;
        }
        m_sequentialIndex = nextIndex + 1;
        return enabledTracks[nextIndex].id;

    } else {
        // Shuffle (the old "Random" mode is folded in here): play enabled tracks
        // in a shuffled order without repeating until all have played, then
        // reshuffle and carry on.
        bool shuffledPlaylistMatches =
            (int)m_shuffledPlaylist.size() == (int)enabledTracks.size();
        if (shuffledPlaylistMatches) {
            for (const auto& enabledTrack : enabledTracks) {
                if (std::find(m_shuffledPlaylist.begin(), m_shuffledPlaylist.end(), enabledTrack.id) == m_shuffledPlaylist.end()) {
                    shuffledPlaylistMatches = false;
                    break;
                }
            }
        }
        if (m_shuffledPlaylist.empty() || !shuffledPlaylistMatches ||
            m_shuffleIndex >= (int)m_shuffledPlaylist.size()) {
            ShufflePlaylist();
            // Start just after the current track in the shuffled order so we don't
            // immediately replay it.
            for (size_t i = 0; i < m_shuffledPlaylist.size(); i++) {
                if (m_shuffledPlaylist[i] == trackId) {
                    m_shuffleIndex = (int)i + 1;
                    if (m_shuffleIndex >= (int)m_shuffledPlaylist.size()) {
                        m_shuffleIndex = 0;
                    }
                    break;
                }
            }
        }

        int nextTrackId = m_shuffledPlaylist[m_shuffleIndex];
        m_shuffleIndex++;
        return nextTrackId;
    }

    return -1;
}

bool MusicManager::IsVersusMode() const {
    if (!g_gameVals.pGameMode) return false;
    int mode = -1;
    __try {
        mode = *g_gameVals.pGameMode;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return mode == GameMode_Versus || mode == GameMode_Online;
}

bool MusicManager::IsTrackOverrideMode() const {
    if (!g_gameVals.pGameMode) return false;
    int mode = -1;
    __try {
        mode = *g_gameVals.pGameMode;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return mode == GameMode_Versus || mode == GameMode_Online || mode == GameMode_Training;
}

void MusicManager::ApplyPendingRematchTrack() {
    if (m_pendingRematchTrackId < 0 || !g_gameVals.pMatchState) {
        return;
    }

    const int matchState = *g_gameVals.pMatchState;
    // Shared: from the round intro's first frame, on both sides alike (see SetSharingNow).
    if (SharingNow() && matchState == MatchState_NotStarted)
        return;
    if (matchState != MatchState_NotStarted &&
        matchState != MatchState_RebelActionRoundSign &&
        matchState != MatchState_Fight) {
        return;
    }

    const int trackId = m_pendingRematchTrackId;
    if (!m_followingOpener && (!IsTrackOverrideMode() || !GetBgmFilename(trackId) || !IsTrackEnabled(trackId))) {
        LogMusic("MusicManager: Dropping invalid/out-of-mode match track %d\n", trackId);
        m_pendingRematchTrackId = -1;
        m_pendingTrackAttempts = 0;
        return;
    }

    // Keep asking until it takes. The match's audio bank is not necessarily up on the frame
    // the match state first reads as started, and a PlayTrack that fails for that reason
    // used to drop the choice on the floor - the match then ran on the game's own song,
    // which is the whole thing the user asked not to happen. Bounded so a track that can
    // never play (file deleted mid-session) costs a few seconds of retries, not the match.
    if (PlayTrack(trackId, false, "queued-match-track")) {
        LogMusic("MusicManager: Applied queued match track %d after %d attempt(s)\n",
            trackId, m_pendingTrackAttempts + 1);
        m_pendingRematchTrackId = -1;
        m_pendingTrackAttempts = 0;
        return;
    }

    if (++m_pendingTrackAttempts >= kPendingTrackMaxAttempts) {
        LogMusic("MusicManager: Giving up on queued match track %d after %d attempts\n",
            trackId, m_pendingTrackAttempts);
        m_pendingRematchTrackId = -1;
        m_pendingTrackAttempts = 0;
    }
}

static int CallPlaySoundObject(uintptr_t playSoundObjAddr, void* playController, void* soundObj, const char* path, int* voiceHandleOut) {
	PlaySoundObjectFuncType playSoundObj = (PlaySoundObjectFuncType)playSoundObjAddr;
	// Build a 256-byte (0x100) fixed char buffer matching the game's internal string type.
	// The game's StringInit copies bytes into the object base, zero-fills the rest to 0x100.
	char pathBuf[0x100];
	memset(pathBuf, 0, sizeof(pathBuf));
	strncpy(pathBuf, path, 0xFF);
	pathBuf[0xFF] = '\0';
	return playSoundObj(playController, soundObj, pathBuf, 0, 0, 0, voiceHandleOut);
}

// SEH exception filter that logs the crash address for diagnostics.
static int FilterException(unsigned int code, struct _EXCEPTION_POINTERS* ep) {
	if (ep && ep->ExceptionRecord) {
		LogMusic("MusicManager: CRASH at address %p (code 0x%08X)\n", ep->ExceptionRecord->ExceptionAddress, code);
	} else {
		LogMusic("MusicManager: CRASH with code 0x%08X\n", code);
	}
	return EXCEPTION_EXECUTE_HANDLER;
}

// ============================================================================
// Track-length discovery — parse the XACT wave bank (.xwb / "WBND")
// ============================================================================
//
// Each BGM .pac is an FPAC container holding an .xsb (sound bank) and an .xwb
// (wave bank). The wave bank stores the true length of the audio, so we can
// advance to the next track at the END OF THE SONG instead of on a fixed timer.
//
// Verified XACT 2.x WBND layout (from BBCF BGM files, see tools/parse_wbnd.py):
//   +0x00 "WBND" signature, +0x04 version, +0x08 header version
//   +0x0C.. five (offset,length) segment pairs:
//       seg0=BankData, seg1=EntryMetaData, seg2=SeekTables,
//       seg3=EntryNames, seg4=EntryWaveData
//   BankData: +0x00 dwFlags, +0x04 dwEntryCount, +0x08 szBankName[64],
//             +0x48 entryMetaDataElementSize, ...
//   Each EntryMetaData entry (24 bytes):
//       +0x00 d0 = flags (low 4 bits) | Duration (high 28 bits, in SAMPLES)
//       +0x04 d1 = WAVEBANKMINIWAVEFORMAT (sampleRate = bits 5..22)
//       +0x08 PlayRegion {offset,length}
//       +0x10 LoopRegion {start,total}   (BBCF BGM = 0,0 -> does not loop)
//
// BBCF BGM audio is WMA, so PCM byte-count math is invalid; the duration comes
// from the Duration field divided by the per-entry sample rate (which varies:
// some tracks are 44100 Hz, others 48000 Hz). Returns the length in game frames
// (60 fps), or 0 on any failure so the caller falls back to the fixed interval.
static int ParseWbndDurationFrames(const char* xwb, int xwbSize) {
	if (!xwb || xwbSize < 0x34) return 0;
	if (memcmp(xwb, "WBND", 4) != 0) return 0;

	auto rd = [&](int off) -> unsigned int {
		if (off < 0 || off + 4 > xwbSize) return 0;
		return *(const unsigned int*)(xwb + off);
	};

	unsigned int bankDataOff = rd(0x0C); // seg0 offset
	unsigned int entryMdOff  = rd(0x14); // seg1 offset
	if (bankDataOff == 0 || bankDataOff + 8 > (unsigned int)xwbSize) return 0;
	if (entryMdOff  == 0 || entryMdOff + 8 > (unsigned int)xwbSize) return 0;

	unsigned int entryCount = rd((int)bankDataOff + 4);
	if (entryCount < 1) return 0;

	unsigned int d0 = rd((int)entryMdOff);     // flags | Duration(samples)
	unsigned int d1 = rd((int)entryMdOff + 4); // miniwaveformat
	unsigned int durationSamples = d0 >> 4;          // high 28 bits
	unsigned int sampleRate = (d1 >> 5) & 0x3FFFF;   // bits 5..22
	if (durationSamples == 0 || sampleRate == 0) return 0;

	unsigned long long frames = (unsigned long long)durationSamples * 60ULL / sampleRate;
	if (frames > 0x7FFFFFFFULL) return 0;
	return (int)frames;
}

// Case-insensitive compare of a name's last 4 chars against a lowercase ".ext".
static bool EndsWithExt(const char* name, int nameLen, const char* dotExt) {
	if (nameLen < 4) return false;
	const char* e = name + nameLen - 4;
	for (int i = 0; i < 4; i++) {
		char c = e[i];
		if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
		if (c != dotExt[i]) return false;
	}
	return true;
}

// ============================================================================
// FPAC container parse — locate the .xsb and .xwb sub-files
// ============================================================================
//
// Each BGM .pac is an FPAC archive. The OLD code assumed fixed offsets
// (.xsb size @+0x38, .xwb offset/size @+0x54/+0x58, data @+0x60) that only hold
// for SHORT filenames ("002_btl_no"). Files with longer names ("050_btl_rgvsjn",
// "950_btl_rgvsjn_old") shift the file table, so those reads returned garbage ->
// "vs" tracks failed to play and "old" tracks CRASHED (CreateWaveBank handed a
// ~2GB size). This walks the table properly for ANY filename length.
//
// Verified FPAC layout (see tools/validate_durations.py):
//   +0x00 "FPAC"; +0x04 dataStart; +0x08 totalSize; +0x0C fileCount; +0x14 nameField
//   stride = (dataStart - 0x20) / fileCount ; file table starts at +0x20
//   entry[i] @ 0x20 + i*stride:
//       name[nameField]  (null-terminated, padded)
//       index  u32 @ entry + nameField + 0
//       offset u32 @ entry + nameField + 4   (relative to dataStart)
//       size   u32 @ entry + nameField + 8
//   sub-file data @ dataStart + offset
//
// Validates that the table (names + meta fields) lies within bufSize and returns
// the sub-files' absolute offsets (from buf start) and sizes. It does NOT require
// the sub-file DATA to be in the buffer — the caller checks that before use (so
// this works both on a fully-loaded file and on just the header read from disk).
// `xsbBaseName` (optional) receives the .xsb sub-file's name minus the extension, which
// is the cue name the file actually carries. Every .pac the game ships and every one the
// mod generates names its sub-files after its own cue, so this is how to ask a file what
// it answers to instead of assuming it answers to its filename.
static bool ParseFpacTable(const char* buf, int bufSize,
                           int* xsbOff, int* xsbSize, int* xwbOff, int* xwbSize,
                           char* xsbBaseName = nullptr, int xsbBaseNameSize = 0) {
	if (xsbBaseName && xsbBaseNameSize > 0) xsbBaseName[0] = '\0';
	if (!buf || bufSize < 0x20) return false;
	if (memcmp(buf, "FPAC", 4) != 0) return false;

	auto rd = [&](int off) -> unsigned int {
		if (off < 0 || off + 4 > bufSize) return 0;
		return *(const unsigned int*)(buf + off);
	};

	unsigned int dataStart = rd(0x04);
	unsigned int fileCount = rd(0x0C);
	unsigned int nameField = rd(0x14);
	if (dataStart < 0x20 || dataStart > (unsigned int)bufSize) return false;
	if (fileCount < 1 || fileCount > 8) return false;
	if (nameField < 4 || nameField > 256) return false;
	if (dataStart < 0x20 + fileCount) return false;
	unsigned int stride = (dataStart - 0x20) / fileCount;
	if (stride < nameField + 12) return false;

	bool gotXsb = false, gotXwb = false;
	for (unsigned int i = 0; i < fileCount; i++) {
		int e = (int)(0x20 + i * stride);
		if (e + (int)nameField + 12 > bufSize) return false;

		// Read the (null-terminated, padded) name within the nameField region.
		const char* nm = buf + e;
		int nl = 0;
		while (nl < (int)nameField && nm[nl] != '\0') nl++;

		unsigned int off = rd(e + (int)nameField + 4);
		unsigned int size = rd(e + (int)nameField + 8);
		if (size == 0) return false;
		// Absolute data offset, with overflow guard.
		if (off > 0x7FFFFFFFu || dataStart + off > 0x7FFFFFFFu) return false;
		int aoff = (int)(dataStart + off);

		if (EndsWithExt(nm, nl, ".xsb")) {
			*xsbOff = aoff; *xsbSize = (int)size; gotXsb = true;
			if (xsbBaseName && xsbBaseNameSize > 0) {
				int base = nl - 4;                    // strip ".xsb"
				if (base > xsbBaseNameSize - 1) base = xsbBaseNameSize - 1;
				if (base < 0) base = 0;
				memcpy(xsbBaseName, nm, (size_t)base);
				xsbBaseName[base] = '\0';
			}
		}
		else if (EndsWithExt(nm, nl, ".xwb")) { *xwbOff = aoff; *xwbSize = (int)size; gotXwb = true; }
	}
	return gotXsb && gotXwb;
}

// Read the true length (frames @60fps) of a track straight from its .pac file on
// disk. Used when the GAME loads a track itself (e.g. on match start/reset) so
// rotation still advances at end-of-song. Only the FPAC header/table and the WBND
// header are read (a few hundred bytes), not the whole audio file. Returns 0 on
// any failure.
// The path, relative to data/Sound/BGM and without the extension, of the file the GAME will
// have opened for this track: the replacement when one is live, otherwise the shipped file.
// This is a question about the game's own loads only - the Jukebox always plays what its
// track id names. Written into a caller-supplied buffer rather than returned as a
// std::string because the caller uses __try, which MSVC will not accept in a function
// holding an unwindable local (C2712).
static void ResolveBgmLoadName(const char* bgmName, bool mustBeWhatTheGameLoaded,
	char* out, size_t outSize) {
	const std::string replacement = BgmReplacementManager::GetInstance()
		.GetActiveReplacementPlayPath(bgmName, mustBeWhatTheGameLoaded);
	// The replacement path is the user's own folder and file names: one too long for the
	// buffer leaves it empty (the caller then finds no file) instead of ending the process.
	if (strncpy_s(out, outSize, replacement.empty() ? bgmName : replacement.c_str(), _TRUNCATE) == STRUNCATE)
		out[0] = '\0';
}

// Load a .pac off disk as the plain FPAC bytes everything below expects, taking off the
// DFASFPAC zlib envelope when the file has one. The game reads both shapes, so anyone
// running a music mod may well have a compressed .pac sitting where a shipped track was,
// and refusing to read it would leave the Jukebox unable to play a track the game plays
// fine. Returns a malloc'd buffer the caller frees, or null.
//
// malloc rather than std::vector because the callers sit inside __try, which MSVC will
// not accept in a function holding an unwindable local (C2712).
static unsigned char* LoadPacBytes(const char* path, DWORD* sizeOut) {
	if (sizeOut) *sizeOut = 0;

	// Never lets an exception out: callers run on the game's main thread, where BBCF's
	// WinMain catch(...) closes the game for one.
	try {
		std::string error;
		std::vector<unsigned char> bytes;
		if (!PacFile::Read(path, bytes, &error)) {
			LogMusic("MusicManager: %s\n", error.c_str());
			return nullptr;
		}

		unsigned char* buf = (unsigned char*)malloc(bytes.size());
		if (!buf) return nullptr;
		memcpy(buf, bytes.data(), bytes.size());
		if (sizeOut) *sizeOut = (DWORD)bytes.size();
		return buf;
	} catch (const std::exception& e) {
		LogMusic("MusicManager: could not load %s: %s\n", path, e.what());
		return nullptr;
	}
}

// The FPAC size of a .pac without reading it: the file's own size, or for a DFASFPAC
// envelope the uncompressed size its header records.
static bool PeekPacSize(const char* path, DWORD* sizeOut, bool* compressedOut) {
	*sizeOut = 0;
	*compressedOut = false;
	HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (file == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER size = {};
	unsigned char head[16] = {};
	DWORD got = 0;
	const bool ok = GetFileSizeEx(file, &size) && ReadFile(file, head, sizeof(head), &got, NULL);
	CloseHandle(file);
	if (!ok || size.QuadPart <= 0 || size.QuadPart > (LONGLONG)PacFile::kMaxUncompressedSize) return false;
	if (got >= 16 && PacFile::IsCompressed(head, got)) {
		*compressedOut = true;
		*sizeOut = *(const DWORD*)(head + 0x08);
		return *sizeOut > 0 && *sizeOut <= PacFile::kMaxUncompressedSize;
	}
	*sizeOut = (DWORD)size.QuadPart;
	return true;
}

// Fills `dest` (exactly `size` bytes, from PeekPacSize) with the .pac's FPAC bytes. A plain
// .pac is read straight into it: a converted PCM song is ~50 MB, and holding it a second
// and third time on the way in is what ran the 32-bit game out of address space when the
// Jukebox played one. Only an envelope needs a temporary buffer to inflate into.
static bool ReadPacInto(const char* path, bool compressed, unsigned char* dest, DWORD size) {
	try {
		if (compressed) {
			std::string error;
			std::vector<unsigned char> bytes;
			if (!PacFile::Read(path, bytes, &error) || bytes.size() != size) {
				LogMusic("MusicManager: could not inflate %s: %s\n", path, error.c_str());
				return false;
			}
			memcpy(dest, bytes.data(), size);
			return true;
		}
		HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (file == INVALID_HANDLE_VALUE) return false;
		DWORD done = 0;
		bool ok = true;
		while (ok && done < size) {
			const DWORD chunk = (std::min)(size - done, (DWORD)(8u << 20));
			DWORD got = 0;
			ok = ReadFile(file, dest + done, chunk, &got, NULL) && got == chunk;
			done += got;
		}
		CloseHandle(file);
		return ok;
	} catch (const std::exception& e) {
		LogMusic("MusicManager: could not load %s: %s\n", path, e.what());
		return false;
	}
}

// The duration read below only touches a few hundred bytes of a normal .pac. A compressed
// one has to be inflated whole before anything in it can be read, so it takes this path.
static int DurationFramesFromCompressedPac(const char* path) {
	DWORD size = 0;
	unsigned char* pac = LoadPacBytes(path, &size);
	if (!pac) return 0;

	int frames = 0;
	int xsbOff, xsbSize, xwbOff, xwbSize;
	if (ParseFpacTable((const char*)pac, (int)size, &xsbOff, &xsbSize, &xwbOff, &xwbSize) &&
		xwbOff > 0 && xwbSize >= 0x34 && (DWORD)xwbOff + (DWORD)xwbSize <= size) {
		frames = ParseWbndDurationFrames((const char*)pac + xwbOff, xwbSize);
	}
	free(pac);
	return frames;
}

static int GetTrackDurationFramesFromPac(int trackId) {
	const char* bgmName = MusicManager::GetBgmFilename(trackId);
	if (!bgmName) return 0;

	// Rotation advances at this number, so for a replaced track it has to come from the
	// file the game actually opened. Reading the shipped .pac instead is what cut a longer
	// replacement off at the original song's length.
	char loadName[MAX_PATH];
	ResolveBgmLoadName(bgmName, true, loadName, sizeof(loadName));

	// Anchored to the game folder: CreateFileA resolves a relative path against the working
	// directory, which is not reliably the install folder (see PlayTrackPhysically).
	char path[MAX_PATH];
	if (!loadName[0] || _snprintf_s(path, _TRUNCATE, "%s\\data\\Sound\\BGM\\%s.pac", GetGameDirectory().c_str(), loadName) < 0)
		return 0; // longer than MAX_PATH: CreateFileA could not open it anyway

	HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile == INVALID_HANDLE_VALUE) return 0;

	// Peek at the envelope before committing to the cheap path.
	char magic[0x10] = {};
	DWORD magicGot = 0;
	const bool compressed =
		ReadFile(hFile, magic, sizeof(magic), &magicGot, NULL) &&
		magicGot == sizeof(magic) &&
		PacFile::IsCompressed(magic, sizeof(magic));
	if (compressed) {
		CloseHandle(hFile);
		return DurationFramesFromCompressedPac(path);
	}
	SetFilePointer(hFile, 0, NULL, FILE_BEGIN);

	int frames = 0;
	__try {
		DWORD fileSize = GetFileSize(hFile, NULL);
		// Read enough for the FPAC header + file table (dataStart <= 0x80 for all
		// known files; 0x100 leaves margin). ParseFpacTable bounds-checks the table.
		char hdr[0x100];
		DWORD got = 0;
		int hdrSize = (fileSize < sizeof(hdr)) ? (int)fileSize : (int)sizeof(hdr);
		if (ReadFile(hFile, hdr, hdrSize, &got, NULL) && got >= 0x20) {
			int xsbOff, xsbSize, xwbOff, xwbSize;
			if (ParseFpacTable(hdr, (int)got, &xsbOff, &xsbSize, &xwbOff, &xwbSize) &&
				xwbOff > 0 && xwbSize >= 0x34 &&
				(DWORD)xwbOff + (DWORD)xwbSize <= fileSize) {
				// Read just the WBND header (the entry metadata we need is within
				// the first ~0xAC bytes of the wave bank).
				char xwb[0x100];
				int chunk = (xwbSize < (int)sizeof(xwb)) ? xwbSize : (int)sizeof(xwb);
				if (SetFilePointer(hFile, xwbOff, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
					ReadFile(hFile, xwb, chunk, &got, NULL) && got >= 0x34) {
					frames = ParseWbndDurationFrames(xwb, (int)got);
				}
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		frames = 0;
	}
	CloseHandle(hFile);
	return frames;
}

// ============================================================================
// PlayTrackPhysically — Mid-match BGM change via direct XACT manipulation
// ============================================================================
//
// WORKING PIPELINE (discovered 2026-07-19 after 10+ patches of reverse engineering):
//
//   STEP 1: Stop current BGM
//     - Deactivate audioManager BGM slot 0 flags
//     - Call CSoundBank_XACT::Stop (vtable[0x1C]) on Bank[13] source[0]
//     - Call CSoundBank_XACT::Clear (RVA 0x051890) to release XACT SB/WB handles
//     - Re-init cues array via InitCues (RVA 0x0510D0) and zero-fill it
//     - Null out playController slot referencing old BGM sound object
//     - Null out soundSlotMgr slot 0x3F to bypass RegisterBgm's free()
//
//   STEP 2: Load new BGM from disk
//     - RegisterBgm (RVA 0x7C930) to allocate slot buffer of file size
//     - Win32 ReadFile to copy .pac data directly into the slot buffer
//     - Parse FPAC header: .xsb at +0x60, .xwb at +0x190
//     - Register Wave Bank via CSoundBank_XACT wrapper (RVA 0x050DD0)
//       which calls IXACTEngine::CreateInMemoryWaveBank (COM vtable[0x28])
//     - Register Sound Bank via CSoundBank_XACT wrapper (RVA 0x050D40)
//       which calls IXACTEngine::CreateSoundBank (COM vtable[0x24])
//
//   STEP 3: Play new BGM
//     - Call CSoundBank_XACT::Play (RVA 0x0515B0) with cue name string
//     - CRITICAL: 4th argument (param3) must be a valid pointer to a
//       zero-initialized struct, NOT null. The function dereferences
//       param3+0x04, +0x08, +0x0C internally. Passing 0 crashes at
//       RVA 0x051361.
//     - Play iterates registered IXACTSoundBank COM objects (bank13+0x08
//       array), calls IXACTSoundBank::GetCueIndex (COM vtable[0]) with
//       the cue name, then calls internal RVA 0x051340 to create a
//       CSoundCue_XACT and start XACT playback.
//
//   STEP 4: Synchronize game state
//     - Write trackId to audioManager+0x1690
//     - Update musicSelect_X/Y pointers for UI sync
//
// Key discoveries that made this work:
//   - The game's XACT engine (xactengine2_10.dll) is version 2.x, NOT 3.x
//   - IXACTSoundBank COM vtable[0] = GetCueIndex (returns XACTINDEX in ax)
//   - IXACTSoundBank COM vtable[5] = Play (ret 0xC, 3 stack args)
//   - CSoundBank_XACT at bank13+0x08 stores registered IXACTSoundBank* array
//   - Bank[13] of CSoundEngine_XACT singleton is the BGM bank
//   - CSoundEngine_XACT singleton at modBase + 0x623630 (accessor RVA 0x00E1A0)
// ============================================================================

// Bank[13] layout (CSoundBank_XACT):
//   +0x08: IXACTSoundBank* array (fixed 16 entries), count at +0x48
//   +0x4C: wave-bank handle array (fixed 16 entries), count at +0x8C
//   +0x90: cue array pointer (0x98-byte CSoundCue_XACT elements)
// InitCues (RVA 0x0510D0) = Clear (vtable[0x08], RVA 0x051890) + fresh cue
// array allocation; Clear releases all SBs (vtable[0x18]) and WB handles
// (engine refcount table) and zeroes the counts. So after InitCues the bank
// is empty and ready for exactly one custom SB/WB pair (registered below).
// Diagnostic: the length of the song the game itself has loaded in its match BGM slot (0x3F),
// read from the wave bank in memory. Tells which file a match is really playing (Rebellion III
// vs Rebellion II share an entry). 0 when nothing readable is there.
int MusicManager::GameSlotDurationFrames() {
	const uintptr_t modBase = (uintptr_t)GetModuleHandleA(nullptr);
	__try {
		GetSoundObjFuncType getSoundObj = (GetSoundObjFuncType)(modBase + GET_SOUND_OBJ_RVA);
		const char* obj = (const char*)getSoundObj((void*)(modBase + SOUND_SLOT_MGR_RVA), 0x3F);
		if (!obj || memcmp(obj, "FPAC", 4) != 0)
			return 0;
		// The table bounds itself; the size only caps the reads, and __try catches the rest.
		const int size = 0x8000000;
		int xsbOff = 0, xsbSize = 0, xwbOff = 0, xwbSize = 0;
		char cue[128] = {};
		if (size <= 0 || !ParseFpacTable(obj, size, &xsbOff, &xsbSize, &xwbOff, &xwbSize, cue, (int)sizeof(cue)))
			return 0;
		return ParseWbndDurationFrames(obj + xwbOff, xwbSize);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		return 0;
	}
}

bool MusicManager::PlayTrackPhysicallyGuarded(uintptr_t modBase, int trackId, const char* bgmName, int* outDurationFrames, int presentedId, const char* cueOverride) {
	try {
		// A game song with a volume of its own plays from the copy made at it (2026-12-18), the
		// same file the game's table points at for it: a native id names the song itself, not
		// what replaces it, so only the copy, never a replacement, takes its place here.
		std::string volumeCopy;
		if (bgmName && trackId >= 0 && trackId < kCustomTrackIdBase && GetBgmFilename(trackId) == bgmName) {
			const BgmReplacementManager& brm = BgmReplacementManager::GetInstance();
			for (const BgmReplaceableTrack& t : brm.GetTracks()) {
				if (_stricmp(t.baseName.c_str(), bgmName) == 0) {
					volumeCopy = brm.VolumeCopyRelNoExt(t.tableIndex);
					break;
				}
			}
			if (!volumeCopy.empty()) {
				LogMusic("MusicManager: %s plays at its own volume (%s)\n", bgmName, volumeCopy.c_str());
				bgmName = volumeCopy.c_str();
			}
		}
		return PlayTrackPhysically(modBase, trackId, bgmName, outDurationFrames, presentedId, cueOverride);
	} catch (const std::exception& e) {
		LogMusic("MusicManager: playing %s failed: %s\n", bgmName ? bgmName : "(null)", e.what());
	} catch (...) {
		LogMusic("MusicManager: playing %s failed with an unknown exception\n", bgmName ? bgmName : "(null)");
	}
	if (outDurationFrames) *outDurationFrames = 0;
	return false;
}

namespace {
    struct MmJoin { bool valid = false; double seconds = 0.0, atMs = 0.0; };
    MmJoin g_mmJoin;
}

void MusicManager::JoinNextAt(double seconds, double clockMs) {
    g_mmJoin.valid = true;
    g_mmJoin.seconds = seconds;
    g_mmJoin.atMs = clockMs;
}

bool MusicManager::PlayTrackPhysically(uintptr_t modBase, int trackId, const char* bgmName, int* outDurationFrames, int presentedId, const char* cueOverride) {
	if (outDurationFrames) *outDurationFrames = 0;
	uintptr_t audioMgrAddr = modBase + AUDIO_MGR_RVA;
	uintptr_t playControllerAddr = modBase + PLAY_CONTROLLER_RVA;
	uintptr_t soundSlotMgrAddr = modBase + SOUND_SLOT_MGR_RVA;
	uintptr_t soundEngineAddr = modBase + SOUND_ENGINE_RVA;

	// Slot 0x3F is the game's active-BGM slot (the milestone's proven approach).
	// Use a SCRATCH slot (0x3E) for the mod's track and leave slot 0x3F (the
	// game's active-BGM slot) holding the game's original track. Character Select
	// validates slot 0x3F, so keeping the original there avoids the red debug
	// screen that appeared whenever the mod overwrote it with a different track.
	constexpr int BGM_SLOT_INDEX = 0x3E;

	// Build the path strings
	char physicalPath[260];
	char logicalPath[260];
	// bgmName is used verbatim: a native track id means the SHIPPED file, deliberately, so
	// that selecting a replaced track in the Jukebox still plays the original. A replacement
	// is reached by picking its own row in the list, whose id resolves to the replacement's
	// path here. Either way the loader takes a subdirectory happily - that is how PreviewPac
	// auditions one.
	//
	// Anchored to the game folder: this one is opened with CreateFileA, so a moved working
	// directory would make it miss. The logical path below stays relative - that one is
	// handed to the game, which resolves it its own way.
	//
	// Both are bounded: bgmName can be a custom song or a replacement in the user's own
	// folders, and sprintf_s on one too long for the buffer ends the process with no log.
	if (_snprintf_s(physicalPath, _TRUNCATE, "%s\\data\\Sound\\BGM\\%s.pac", GetGameDirectory().c_str(), bgmName) < 0 ||
		_snprintf_s(logicalPath, _TRUNCATE, "data/sound/BGM/%s.pac", bgmName) < 0) {
		LogMusic("MusicManager: BGM path too long to load (over %u characters): %s\n",
			(unsigned)sizeof(physicalPath) - 1, bgmName);
		return false;
	}
	LogMusic("MusicManager: Loading BGM file: %s (logical: %s)\n", physicalPath, logicalPath);

	// --- STEP 1: Stop the current BGM audio and clear playController references ---
	__try {
		// Nothing at AUDIO_MGR_RVA + 0x118 is touched. That is not a BGM slot: it is P1's
		// player-setup block (0x710 bytes per player, ctor 0x47CBC0), +0 is IsPlayerActive
		// (0x47DF90) read by battle char setup, and the character it feeds is in the GGPO
		// checksum. Writing it here (and "restoring" it from a once-per-process capture)
		// desynced online matches whenever that capture came from outside a match.

		// Stop the BGM audio in XACT Bank[13]
		void** bankArray = *(void***)(soundEngineAddr + 0x04);
		int bankCount = *(int*)(soundEngineAddr + 0x10);
		if (bankArray && bankCount > 13) {
			void* bank13 = bankArray[13];
			if (bank13) {
				int stopIndex = 0;
				typedef void (__thiscall *BankStopWrapperType)(void* bank, int* idx);
				BankStopWrapperType stopWrapper = (BankStopWrapperType)(modBase + BANK_STOP_RVA);
				stopWrapper(bank13, &stopIndex);
				LogMusic("MusicManager: Stopped BGM source[0] via Bank[13]->vtable[0x1C]\n");

				// Re-init the cue array. Verified by disassembly: InitCues (RVA
				// 0x0510D0) calls CSoundBank_XACT::vtable[0x08] = Clear (RVA
				// 0x051890) FIRST: it destroys the playing cues, releases every
				// registered sound bank (SB objects via their vtable[0x18], WB
				// handles via the engine's refcount table) and zeroes the bank
				// arrays, THEN allocates the fresh cue array the registration
				// functions need. So this one call resets Bank[13] to empty the
				// same way the game's own scene transitions do (no bank objects
				// leak across rotations).
				//
				// Releasing the previous custom wave bank here is also what makes
				// it safe for RegisterBgm (STEP 2) to free the previous slot
				// buffer: that wave bank was the buffer's only remaining user,
				// so recycling it ends the ~3 MB-per-rotation buffer leak that
				// degraded long sessions (heap growth -> freezes/crashes).
				typedef void (__thiscall *BankInitCuesFuncType)(void* bank, int cueCount);
				BankInitCuesFuncType initCues = (BankInitCuesFuncType)(modBase + 0x0510D0); // Method 1
				initCues(bank13, 1);

				// Zero-initialize the cue array structure past the vtable pointer to avoid dereferencing garbage on play failures
				void* cues_ptr = *(void**)((char*)bank13 + 0x90);
				if (cues_ptr) {
					memset((char*)cues_ptr + 4, 0, 0x98 - 4);
				}

				// MOD-LOADED TRACKS ONLY: belt-and-suspenders reset of the registered
				// sound/wave bank count fields and slot arrays so the registration
				// below lands deterministically in slot 0. InitCues already zeroes
				// these (see above), so for native tracks this is a no-op — it is
				// deliberately gated to the dynamic id ranges (custom Jukebox songs and
				// published BGM replacements, both of which are a .pac of ours loaded
				// out of a subdirectory) to guarantee the native rotation path is
				// byte-for-byte unchanged. A preview passes id -1 and keeps the native
				// path it has always taken.
				if (trackId >= kCustomTrackIdBase) {
					*(int*)((char*)bank13 + 0x48) = 0;   // sound bank count
					*(int*)((char*)bank13 + 0x8C) = 0;   // wave bank count
					memset((char*)bank13 + 0x08, 0, 16 * sizeof(void*)); // SB pointer array
					memset((char*)bank13 + 0x4C, 0, 16 * sizeof(void*)); // WB handle array
				}

				LogMusic("MusicManager: Cleared Bank[13] and re-initialized cues\n");
			}
		}

		// Find and clear any playController slots referencing the current BGM
		// soundObj — must happen BEFORE RegisterBgm (STEP 2) frees that buffer.
		void* currentBgmObj = nullptr;
		__try {
			currentBgmObj = *(void**)(soundSlotMgrAddr + BGM_SLOT_INDEX * 8);
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			LogMusic("MusicManager: Failed to read BGM sound object from slot 0x%X\n", BGM_SLOT_INDEX);
		}

		if (currentBgmObj) {
			__try {
				void** slotsPtr = *(void***)(playControllerAddr + 0);
				int maxSlots = *(int*)(playControllerAddr + 4);
				if (slotsPtr) {
					for (int i = 0; i < maxSlots; i++) {
						uintptr_t slotAddr = (uintptr_t)slotsPtr + i * 0x124;
						void* slotSoundObj = *(void**)(slotAddr + 0x00);
						if (slotSoundObj == currentBgmObj) {
							// Found active slot pointing to BGM sound object!
							// Clear status to 0 (inactive) and nullify pointer to prevent crashes
							*(int*)(slotAddr + 0x118) = 0;
							*(void**)(slotAddr + 0x00) = nullptr;
							LogMusic("MusicManager: Cleared playController slot %d referencing BGM soundObj %p\n", i, currentBgmObj);
						}
					}
				}
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				LogMusic("MusicManager: Exception while clearing playController slots\n");
			}

			// NOTE: the slot is deliberately LEFT in place. RegisterBgm (STEP 2)
			// frees the previous buffer itself — safe now, because the Clear
			// above released the wave bank that referenced it (this is the same
			// stop -> release -> free ordering the game's native scene cleanup
			// uses). The old "null the slot to bypass the free" trick leaked
			// ~3 MB per rotation.
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		LogMusic("MusicManager: Stop exception 0x%08X (continuing)\n", GetExceptionCode());
	}

	// --- STEP 2: Read physical BGM file synchronously and allocate slot buffer ---
	// Loaded before the slot is allocated, because a compressed .pac inflates to a size
	// the file itself does not tell you, and the slot has to be allocated for the bytes
	// XACT will actually be handed.
	DWORD fileSize = 0;
	bool pacCompressed = false;
	if (!PeekPacSize(physicalPath, &fileSize, &pacCompressed) || fileSize == 0) {
		LogMusic("MusicManager: FAIL - Cannot read physical BGM file: %s\n", physicalPath);
		return false;
	}

	// Register BGM to allocate the slot buffer of fileSize (arg3 is fileSize)
	RegisterFuncType registerBgm = (RegisterFuncType)(modBase + REGISTER_RVA);
	int regResult = 0;
	__try {
		regResult = registerBgm((void*)soundSlotMgrAddr, BGM_SLOT_INDEX, (void*)fileSize);
		LogMusic("MusicManager: RegisterBgm allocated slot=0x%X size=%d, result=%d\n", BGM_SLOT_INDEX, fileSize, regResult);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		LogMusic("MusicManager: RegisterBgm CRASHED! Exception 0x%08X\n", GetExceptionCode());
		return false;
	}

	GetSoundObjFuncType getSoundObj = (GetSoundObjFuncType)(modBase + GET_SOUND_OBJ_RVA);
	void* soundObj = getSoundObj((void*)soundSlotMgrAddr, BGM_SLOT_INDEX);
	if (!soundObj) {
		LogMusic("MusicManager: FAIL - GetSoundObjectPtr returned null\n");
		return false;
	}

	if (!ReadPacInto(physicalPath, pacCompressed, (unsigned char*)soundObj, fileSize)) {
		LogMusic("MusicManager: FAIL - Could not read %s into the slot buffer\n", physicalPath);
		return false;
	}
	LogMusic("MusicManager: Read %d BGM bytes into slot buffer %p\n", fileSize, soundObj);
	g_playing.trackId = trackId;
	g_playing.serial = ++g_playingSerial;
	g_playing.data = (unsigned char*)soundObj;
	g_playing.size = fileSize;
	g_playing.slotMgr = soundSlotMgrAddr;
	g_playing.getSoundObj = (uintptr_t)getSoundObj;
	g_playing.slot = BGM_SLOT_INDEX;

	// Parse the FPAC container to locate the .xsb (Sound Bank) and .xwb (Wave
	// Bank) streams. Walks the file table so it works for ANY filename length
	// (short "btl" names AND long "vs"/"old" names — the old fixed offsets broke
	// those and crashed on "old" tracks), and bounds-checks the data so a
	// malformed .pac fails gracefully instead of crashing.
	int xsbOff = 0, xsbSize = 0, xwbOff = 0, xwbSize = 0;
	char fileCue[128] = {};
	if (!ParseFpacTable((const char*)soundObj, (int)fileSize, &xsbOff, &xsbSize, &xwbOff, &xwbSize,
			fileCue, (int)sizeof(fileCue))) {
		LogMusic("MusicManager: FAIL - Could not parse FPAC file table for %s\n", bgmName);
		return false;
	}
	if (xsbOff < 0 || xsbSize <= 0 || (DWORD)xsbOff + (DWORD)xsbSize > fileSize ||
		xwbOff < 0 || xwbSize <= 0 || (DWORD)xwbOff + (DWORD)xwbSize > fileSize) {
		LogMusic("MusicManager: FAIL - FPAC sub-file out of bounds (xsb %d+%d, xwb %d+%d, fileSize %u)\n",
			xsbOff, xsbSize, xwbOff, xwbSize, (unsigned)fileSize);
		return false;
	}

	char* soundObjBytes = (char*)soundObj;
	void* xsbData = soundObjBytes + xsbOff;
	void* xwbData = soundObjBytes + xwbOff;

	LogMusic("MusicManager: Parsed FPAC: .xsb at offset 0x%X (size=%d), .xwb at offset 0x%X (size=%d)\n",
		xsbOff, xsbSize, xwbOff, xwbSize);

	// Discover the true track length from the loaded wave bank so rotation can
	// advance at end-of-song instead of on a fixed timer.
	if (outDurationFrames) {
		*outDurationFrames = ParseWbndDurationFrames((const char*)xwbData, xwbSize);
		int durSec = *outDurationFrames / 60;
		LogMusic("MusicManager: Parsed BGM duration from wave bank: %d frames (~%02d:%02d)\n",
			*outDurationFrames, durSec / 60, durSec % 60);
	}

	// Register the new Wave Bank and Sound Bank into CSoundBank_XACT (Bank[13])
	// Wave Bank MUST be registered first — the Sound Bank references it.
	// These wrapper functions call IXACTEngine::CreateInMemoryWaveBank (COM vtable[0x28])
	// and IXACTEngine::CreateSoundBank (COM vtable[0x24]) respectively.
	__try {
		void** bankArray = *(void***)(soundEngineAddr + 0x04);
		int bankCount = *(int*)(soundEngineAddr + 0x10);
		if (bankArray && bankCount > 13) {
			void* bank13 = bankArray[13];
			if (bank13) {
				// vtable[0x10] = CreateWaveBank wrapper (RVA 0x050DD0)
				// Calls IXACTEngine::CreateInMemoryWaveBank, stores WB handle at bank13+0x4C[n]
				typedef int (__thiscall *CreateWaveBankFuncType)(void* bank, void* data, int size);
				CreateWaveBankFuncType createWB = (CreateWaveBankFuncType)(modBase + 0x050DD0);
				int wbResult = createWB(bank13, xwbData, xwbSize);
				LogMusic("MusicManager: Registered Wave Bank, HRESULT = 0x%08X\n", wbResult);

				// vtable[0x0C] = CreateSoundBank wrapper (RVA 0x050D40)
				// Calls IXACTEngine::CreateSoundBank, stores SB handle at bank13+0x08[n]
				typedef int (__thiscall *CreateSoundBankFuncType)(void* bank, void* data, int size);
				CreateSoundBankFuncType createSB = (CreateSoundBankFuncType)(modBase + 0x050D40);
				int sbResult = createSB(bank13, xsbData, xsbSize);
				LogMusic("MusicManager: Registered Sound Bank, HRESULT = 0x%08X\n", sbResult);
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		LogMusic("MusicManager: CRASH during XACT bank registration! Exception 0x%08X\n", GetExceptionCode());
		return false;
	}

	// Joining part way in (music sharing): where the song is now on the side being joined.
	double joinAt = 0.0;
	if (g_mmJoin.valid && JukeboxPlayer::NowClockMs() - g_mmJoin.atMs < 15000.0) {
		joinAt = g_mmJoin.seconds + (JukeboxPlayer::NowClockMs() - g_mmJoin.atMs) / 1000.0;
		const int durFrames = ParseWbndDurationFrames((const char*)xwbData, xwbSize);
		if (durFrames > 60) joinAt = fmod(joinAt, durFrames / 60.0);
		if (joinAt < 0.05) joinAt = 0.0;   // three frames: anything later is heard
	}
	g_mmJoin.valid = false;

	// --- STEP 3: Play BGM via CSoundBank_XACT::Play (vtable[0x14], RVA 0x0515B0) ---
	// This wrapper iterates all registered IXACTSoundBank COM objects in bank13,
	// calls IXACTSoundBank::GetCueIndex (COM vtable[0]) to resolve the cue name,
	// then calls internal function RVA 0x051340 to create a CSoundCue_XACT and
	// start XACT playback through the per-frame CSoundBank_XACT::Run tick.
	__try {
		void** bankArray = *(void***)(soundEngineAddr + 0x04);
		int bankCount = *(int*)(soundEngineAddr + 0x10);
		if (bankArray && bankCount > 13) {
			void* bank13 = bankArray[13];
			if (bank13) {
				// Get the registered Sound Bank pointer at bank13 + 8
				void* registeredSB = *(void**)((char*)bank13 + 8);
				if (!registeredSB) {
					LogMusic("MusicManager: FAIL - registeredSB pointer is null! Cannot play BGM\n");
					return false;
				}

				// CRITICAL: param3 must be a valid pointer, NOT null/zero.
				// CSoundBank_XACT::Play dereferences param3->fields at +0x04, +0x08, +0x0C
				// internally (at RVA 0x051361). Passing 0 causes access violation 0xC0000005.
				// A zero-initialized struct satisfies all reads safely.
				int dummyParams[4] = { 0, 0, 0, 0 };
				int playResult = -1;
				typedef void (__thiscall *BankPlayFuncType)(void* bank, int* resultOut, const char* cueName, void* param3);
				BankPlayFuncType playCue = (BankPlayFuncType)(modBase + 0x0515B0);
				// Jukebox custom tracks use the complete native 000_btl_rg XACT bank
				// template; only their outer .pac filename is custom. Replacement
				// previews supply their real cue explicitly, while native tracks use
				// their normal filename.
				// Previews supply their real cue explicitly. Otherwise the id decides:
				// a replacement's cue is the original base filename, not its own path,
				// and a custom track's is the native template's.
				const char* resolvedCue = MusicManager::GetBgmCueName(trackId);
				const char* expectedCue = cueOverride
					? cueOverride
					: (resolvedCue ? resolvedCue : bgmName);
				// ...but what the sound bank answers to is decided by the file, not by the
				// id, and the two part company as soon as a .pac is not the one its name
				// says it is - most simply, a user who renamed one track's file over
				// another's. GetCueIndex then finds nothing and the Jukebox plays silence
				// while the file itself is perfectly good. So ask the file: every shipped
				// .pac and every one the mod builds names its sub-files after its own cue,
				// so for a file that IS what it claims this resolves to exactly the same
				// string and nothing changes.
				const char* playCueName = expectedCue;
				if (fileCue[0] != '\0') {
					playCueName = fileCue;
					if (!expectedCue || _stricmp(fileCue, expectedCue) != 0) {
						LogMusic("MusicManager: \"%s\" carries cue \"%s\", not \"%s\" - playing "
							"the cue the file actually has\n",
							bgmName, fileCue, expectedCue ? expectedCue : "(none)");
					}
				}
				// Armed for this one call only (the engine's Prepare runs inside it).
				if (joinAt > 0.0 && !JukeboxPlayer::StartNextAt(joinAt)) joinAt = 0.0;
				playCue(bank13, &playResult, playCueName, dummyParams);
				LogMusic("MusicManager: Direct CSoundBank_XACT::Play(\"%s\") returned %d\n", playCueName, playResult);
				if (joinAt > 0.0) {
					const double used = JukeboxPlayer::DisarmStart();
					LogMusic("MusicManager: joined part way in: %.2f s asked, %.2f s taken\n", joinAt, used);
					joinAt = used;
				}
			}
		}
	}
	__except (FilterException(GetExceptionCode(), GetExceptionInformation())) {
		JukeboxPlayer::DisarmStart();
		return false;
	}

	// --- STEP 4: Synchronize game state ---
	// IMPORTANT: present a SUPPORTED "anchor" track id to the game (presentedId),
	// NOT the real trackId. Non-selectable tracks (vs/old/sys/...) left in
	// audioMgr+0x1690 / musicSelect_X make the game error (red debug screen) when
	// it next processes the BGM — e.g. on exiting Training to Character Select.
	// The real track still plays via the XACT manipulation above; this only keeps
	// the game-facing state valid.
	__try {
		if (TrackIdToGameSong(presentedId) >= 0)
			*(int*)(audioMgrAddr + 0x1690) = TrackIdToGameSong(presentedId);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		LogMusic("MusicManager: Failed to write presentedId to audioManager + 0x1690\n");
	}

	// Sync the game's menu cursor to the supported anchor (never a raw vs/old id). The
	// cursor is a row/column, so it is moved to wherever that track sits.
	MusicSelectMenu::SelectTrack(presentedId);

	m_songStartTime = std::chrono::steady_clock::now() - std::chrono::milliseconds((long long)(joinAt * 1000.0));
	LogMusic("MusicManager: PlayTrackPhysically completed\n");
	return true;
}

bool MusicManager::PlayTrack(int trackId, bool force, const char* reason) {
	LogMusic("MusicManager: PlayTrack(%d) reason=%s\n", trackId, reason ? reason : "other");

	HMODULE hMod = GetModuleHandleA(nullptr);
	if (!hMod) {
		LogMusic("MusicManager: PlayTrack(%d) - FAIL: BBCF.exe module not found\n", trackId);
		return false;
	}

	uintptr_t modBase = (uintptr_t)hMod;

	// The match is over (its victory screen): the game is tearing the match's sound down, and
	// UpdateMusicState has just cleared the mod's banks out of Bank[13] so that teardown finds
	// nothing of ours. A song loaded now (listening along re-syncing to the decider, the Jukebox
	// window) puts foreign banks back under it: Heythan 2026-12-20 19:47:43, a listen-along
	// PlayTrack one frame after the clear, then STATUS_HEAP_CORRUPTION in the game's
	// CSoundBank_XACT destructor (0x471E30 -> 0x451890 -> cue destroy 0x4519C0). The next
	// match's scene loads its own song; nothing is played until then.
	if (IsInMatch() && g_gameVals.pMatchState && *g_gameVals.pMatchState == MatchState_VictoryScreen) {
		LogMusic("MusicManager: PlayTrack(%d) refused: the match is over, the game is tearing its sound down\n", trackId);
		return false;
	}

	// Skip if this is already the current track (compare against our tracked
	// track, not audioMgr+0x1690 which holds the selectable "anchor" id) - unless the
	// caller needs it reloaded because the file behind it has been rewritten.
	if (m_currentTrackId == trackId && !force) {
		LogMusic("MusicManager: Track %d already playing, skipping\n", trackId);
		return true;
	}

	// Determine BGM filename
	const char* bgmName = GetBgmFilename(trackId);
	if (!bgmName) {
		LogMusic("MusicManager: PlayTrack(%d) - FAIL: Unknown BGM filename\n", trackId);
		return false;
	}

	LogMusic("MusicManager: Changing BGM from %d to %d (%s)\n", m_currentTrackId, trackId, bgmName);

	if (!PlayTrackPhysicallyGuarded(modBase, trackId, bgmName, &m_currentTrackDurationFrames, m_anchorTrackId)) {
		LogMusic("MusicManager: PlayTrackPhysically failed\n");
		return false;
	}

	LogMusic("MusicManager: Successfully changed BGM to track %d (%s)\n", trackId, bgmName);

	m_currentTrackId = trackId;
	m_framesSinceLastChange = 0;
	m_songPlaybackFrames = 0;
	m_modControllingBgm = true; // the mod is now the authority on the current track
	m_customBgmLoaded = true;   // we've taken over BGM; needs soft-reset on scene exit
	m_openerLoaded = false;
	if (IsTrackOverrideMode()) {
		m_lastPlaylistTrackId = trackId;
	}

	m_currentTrack = nullptr;
	for (const auto& t : m_tracks) {
		if (t.id == trackId) { m_currentTrack = &t; break; }
	}

	if (m_currentTrack) {
		LogMusic("MusicManager: Track = \"%s\"\n", m_currentTrack->name.c_str());
	}

	// Everything a desync report needs about this change in one line, and handed to the
	// desync log so a checksum mismatch can name the last change before it.
	char blocks[96];
	FormatPlayerSetupBlocks(blocks, sizeof(blocks));
	char diag[320];
	sprintf_s(diag, sizeof(diag),
		"track %d (%s, %s) reason=%s online=%d matchState=%d sessionFrame=%d %s",
		trackId, bgmName, TrackKind(trackId, bgmName), reason ? reason : "other",
		(g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional()) ? 1 : 0,
		m_lastMatchState, DesyncDiagnostics::GetSessionFrame(), blocks);
	LogMusic("[Jukebox] changed to %s\n", diag);
	DesyncDiagnostics::NoteMusicChange(diag);
	return true;
}

// The "BGM slot 0" fields at AUDIO_MGR_RVA + 0x118 are really the start of the per-player
// setup blocks (0x710 bytes each, ctor 0x47CBC0): +0 is read by IsPlayerActive (0x47DF90,
// == 1) during battle char setup, +4 by script-VM queries. The mod writes P1's, so the
// values go in every Jukebox log line, both players, as active/state/+0x10.
static void FormatPlayerSetupBlocks(char* buf, size_t size) {
	int v[6] = { -99, -99, -99, -99, -99, -99 };
	__try {
		const uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr) + AUDIO_MGR_RVA + 0x118;
		for (int p = 0; p < 2; p++) {
			const uintptr_t block = base + (uintptr_t)p * 0x710;
			v[p * 3 + 0] = *(int*)(block + 0x00);
			v[p * 3 + 1] = *(int*)(block + 0x04);
			v[p * 3 + 2] = *(int*)(block + 0x10);
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
	sprintf_s(buf, size, "p1Setup=%d/%d/%d p2Setup=%d/%d/%d", v[0], v[1], v[2], v[3], v[4], v[5]);
}

const char* MusicManager::TrackKind(int trackId, const char* bgmName) const {
	if (bgmName && strncmp(bgmName, "BBCFIM_Music/", 13) == 0) return "replacement";
	if (m_customTrackSource.count(trackId)) return "custom";
	return "game";
}

std::string MusicManager::DescribeForDiagnostics() const {
	static const char* kRotation[] = { "random", "sequential", "shuffle" };
	static const char* kChoice[] = { "charselect-track", "next-playlist-track", "last-played-track" };
	const int rotation = (int)m_rotationMode;
	const int start = (int)m_matchStartTrackChoice;
	const int rematch = (int)m_rematchTrackChoice;
	const char* currentName = GetBgmFilename(m_currentTrackId);

	char blocks[96];
	FormatPlayerSetupBlocks(blocks, sizeof(blocks));
	char buf[480];
	sprintf_s(buf, sizeof(buf),
		"rotation=%s (%s) repeatSingle=%d matchStart=%s rematch=%s enabledTracks=%d customTracks=%d "
		"replacementsActive=%d playing=%d (%s, %s) controlling=%d %s",
		m_enabled ? "on" : "off",
		(rotation >= 0 && rotation < 3) ? kRotation[rotation] : "?",
		m_repeatSingle ? 1 : 0,
		(start >= 0 && start < 3) ? kChoice[start] : "?",
		(rematch >= 0 && rematch < 3) ? kChoice[rematch] : "?",
		(int)GetEnabledTracks().size(), m_customTrackCount.load(),
		BgmReplacementManager::GetInstance().GetActiveCount(),
		m_currentTrackId, currentName ? currentName : "?",
		currentName ? TrackKind(m_currentTrackId, currentName) : "?",
		IsControllingBgm() ? 1 : 0, blocks);
	return buf;
}

bool MusicManager::PreviewPac(const std::string& relPathNoExt, const std::string& cueName) {
	if (!IsInMatch()) {
		LogMusic("MusicManager: PreviewPac(%s) ignored - only works inside a match\n",
			relPathNoExt.c_str());
		return false;
	}

	HMODULE hMod = GetModuleHandleA(nullptr);
	if (!hMod) return false;
	const uintptr_t modBase = (uintptr_t)hMod;

	LogMusic("MusicManager: PreviewPac path=\"%s\" cue=\"%s\"\n",
		relPathNoExt.c_str(), cueName.c_str());

	int durationFrames = 0;
	if (!PlayTrackPhysicallyGuarded(modBase, -1, relPathNoExt.c_str(), &durationFrames,
			m_anchorTrackId, cueName.c_str())) {
		LogMusic("MusicManager: PreviewPac FAILED for \"%s\"\n", relPathNoExt.c_str());
		return false;
	}

	// The mod is now driving BGM, so the scene-exit cleanup has to know - otherwise
	// leaving the match with a preview loaded errors Character Select.
	m_currentTrackDurationFrames = durationFrames;
	m_currentTrackId = -1;
	m_currentTrack = nullptr;
	m_modControllingBgm = true;
	m_customBgmLoaded = true;
	m_framesSinceLastChange = 0;
	m_songPlaybackFrames = 0;
	m_songStartTime = std::chrono::steady_clock::now();
	return true;
}

void MusicManager::PlayNextTrack() {
    // Only inside a match, like PreviewPac. Out of one (main menu, character select) this
    // takes the game's BGM slot over with a non-native track, and the next character select
    // is built on that state: it comes up with no cursor and takes no input (2026-10-08,
    // main menu -> Training). The button and F11 are the only callers.
    if (!IsInMatch()) {
        // Out of a match the Jukebox's own player may be playing: F11 moves it on.
        if (JukeboxPlayer::IsActive()) {
            JukeboxPlayer::Next();
            return;
        }
        LogMusic("MusicManager: PlayNextTrack ignored - nothing of the Jukebox's plays here\n");
        return;
    }
    // Pick the next track according to the current rotation mode (the one told ahead, if any).
    int nextTrackId = TakeNextTrack();
    if (nextTrackId < 0) {
        LogMusic("MusicManager: PlayNextTrack - no enabled tracks\n");
        return;
    }
    PlayTrack(nextTrackId, false, "next-track");
}

void MusicManager::ShufflePlaylist() {
    m_shuffledPlaylist.clear();

    std::vector<MusicTrack> enabledTracks = GetEnabledTracks();
    for (const auto& track : enabledTracks) {
        m_shuffledPlaylist.push_back(track.id);
    }

    static std::mt19937 rng(static_cast<unsigned int>(std::time(nullptr)));
    std::shuffle(m_shuffledPlaylist.begin(), m_shuffledPlaylist.end(), rng);
    m_shuffleIndex = 0;
}

std::vector<MusicTrack> MusicManager::GetEnabledTracks() const {
    std::vector<MusicTrack> enabled;
    for (const auto& track : m_tracks) {
        auto it = m_trackEnabled.find(track.id);
        if (it != m_trackEnabled.end() && it->second) {
            enabled.push_back(track);
        }
    }
    return enabled;
}

void MusicManager::ToggleTrackEnabled(int trackId) {
    auto it = m_trackEnabled.find(trackId);
    if (it != m_trackEnabled.end()) {
        it->second = !it->second;
        SavePreferences();
    }
}

bool MusicManager::IsTrackEnabled(int trackId) const {
    auto it = m_trackEnabled.find(trackId);
    if (it != m_trackEnabled.end()) {
        return it->second;
    }
    return true;
}

void MusicManager::SetCategoryEnabled(const std::string& category, bool enabled) {
    for (const auto& track : m_tracks) {
        if (track.category == category) {
            m_trackEnabled[track.id] = enabled;
        }
    }
    SavePreferences();
}

// Returns 1 = all enabled, 0 = all disabled, -1 = mixed (or no tracks in category).
int MusicManager::GetCategoryEnabledState(const std::string& category) const {
    bool anyOn = false, anyOff = false;
    for (const auto& track : m_tracks) {
        if (track.category == category) {
            if (IsTrackEnabled(track.id)) anyOn = true; else anyOff = true;
        }
    }
    if (anyOn && !anyOff) return 1;
    if (anyOff && !anyOn) return 0;
    return -1;
}

// Called every frame. When the game transitions out of the match scene (e.g.
// Training -> Character Select / Main Menu) while a custom BGM is loaded,
// soft-reset the audio state so the game loads its normal scene BGM cleanly.
void MusicManager::DetectSceneExitAndUnload() {
    int gameState = -1;
    __try {
        if (g_gameVals.pGameState) gameState = *g_gameVals.pGameState;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        gameState = -1;
    }
    if (gameState < 0) {
        return; // state unreadable this frame; keep last known, retry next frame
    }

    if (gameState == GameState_CharacterSelectionScreen ||
        gameState == GameState_MainMenu || gameState == GameState_Lobby) {
        m_rematchPending = false;
        m_pendingRematchTrackId = -1;
        m_lastPlaylistTrackId = -1;
    }

    if (m_lastGameState == GameState_InMatch && gameState != GameState_InMatch && m_customBgmLoaded) {
        LogMusic("MusicManager: Leaving match scene (GameState %d -> %d); soft-resetting custom BGM\n",
            m_lastGameState, gameState);
        UnloadCustomBgm();
    }
    m_lastGameState = gameState;
}

// Soft-reset: stop + clear the BGM bank, null the BGM slot, and reset the
// track-id / music-select cursors to a safe, selectable default. Mirrors the
// proven-safe stop/clear sequence in PlayTrackPhysically STEP 1. Does NOT
// register or play anything — the game's own scene loader takes over from here.
void MusicManager::UnloadCustomBgm() {
    if (!m_customBgmLoaded) return; // nothing we took over; safe no-op

    HMODULE hMod = GetModuleHandleA(nullptr);
    if (hMod) {
        uintptr_t modBase = (uintptr_t)hMod;
        uintptr_t audioMgrAddr = modBase + AUDIO_MGR_RVA;
        uintptr_t soundSlotMgrAddr = modBase + SOUND_SLOT_MGR_RVA;
        uintptr_t soundEngineAddr = modBase + SOUND_ENGINE_RVA;
        constexpr int BGM_SLOT_INDEX = 0x3E; // scratch slot the mod played from

        __try {
            void** bankArray = *(void***)(soundEngineAddr + 0x04);
            int bankCount = *(int*)(soundEngineAddr + 0x10);
            if (bankArray && bankCount > 13) {
                void* bank13 = bankArray[13];
                if (bank13) {
                    int stopIndex = 0;
                    typedef void (__thiscall* BankStopWrapperType)(void* bank, int* idx);
                    ((BankStopWrapperType)(modBase + BANK_STOP_RVA))(bank13, &stopIndex);
                    typedef void (__thiscall* BankClearFuncType)(void* bank);
                    ((BankClearFuncType)(modBase + 0x051890))(bank13);
                }
            }
            // Null the SCRATCH slot so the game's next RegisterBgm/free() is clean.
            // (Slot 0x3F, the game's active-BGM slot, is intentionally left holding
            // the selectable anchor track.)
            *(void**)(soundSlotMgrAddr + BGM_SLOT_INDEX * 8) = nullptr;
            *(int*)(soundSlotMgrAddr + BGM_SLOT_INDEX * 8 + 4) = 0;
            // Present the initially-selected (selectable) anchor track to the game.
            if (TrackIdToGameSong(m_anchorTrackId) >= 0)
                *(int*)(audioMgrAddr + 0x1690) = TrackIdToGameSong(m_anchorTrackId);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            LogMusic("MusicManager: Exception during UnloadCustomBgm (continuing)\n");
        }
    }

    // Put the music-select cursor back on the initially-selected anchor track.
    MusicSelectMenu::SelectTrack(m_anchorTrackId);

    // Reset internal rotation state so re-entering the match re-arms cleanly.
    m_customBgmLoaded = false;
    m_modControllingBgm = false;
    m_currentTrackId = m_anchorTrackId;
    m_currentTrack = nullptr;
    for (const auto& t : m_tracks) {
        if (t.id == m_anchorTrackId) { m_currentTrack = &t; break; }
    }
    m_currentTrackDurationFrames = 0;
    m_durationProbedTrackId = -1;
    m_framesSinceLastChange = 0;
    m_songPlaybackFrames = 0;
    LogMusic("MusicManager: Custom BGM unloaded; restored anchor track %d for scene change\n", m_anchorTrackId);
}

void MusicManager::RestoreAnchorForSceneExit() {
    if (!m_customBgmLoaded) return; // nothing we took over; safe no-op

    HMODULE hMod = GetModuleHandleA(nullptr);
    if (!hMod) return;
    uintptr_t modBase = (uintptr_t)hMod;

    const char* anchorName = GetBgmFilename(m_anchorTrackId);
    if (!anchorName) {
        // No known anchor track; fall back to a plain unload.
        UnloadCustomBgm();
        return;
    }

    // Re-load the anchor (initially-selected) track through the normal pipeline.
    // This stops/clears the non-selectable track and puts a valid, selectable
    // track into the BGM slot / Bank[13] / audioMgr+0x1690 / musicSelect_X, so
    // the game's Character Select transition reads a supported track and shows
    // the original song pre-selected (as if the playlist never cycled).
    int anchorDuration = 0;
    bool restored = PlayTrackPhysicallyGuarded(modBase, m_anchorTrackId, anchorName, &anchorDuration, m_anchorTrackId);
    if (restored) {
        LogMusic("MusicManager: Restored anchor track %d (%s) for scene exit\n",
            m_anchorTrackId, anchorName);
    } else {
        // The audible restore failed, but the bookkeeping MUST still fall back to
        // the anchor: the control flags are cleared unconditionally below, and if
        // m_currentTrackId kept pointing at the interrupted playlist track, every
        // later cleanup (all guarded on those flags) would no-op and the stale
        // "last played" track would leak into the next match's jukebox display.
        LogMusic("MusicManager: Anchor restore FAILED; resetting bookkeeping to anchor %d anyway\n",
            m_anchorTrackId);
    }
    m_currentTrackId = m_anchorTrackId;
    m_currentTrackDurationFrames = restored ? anchorDuration : 0;
    m_durationProbedTrackId = restored ? m_anchorTrackId : -1;
    m_gameMusicId = m_anchorTrackId;
    m_currentTrack = nullptr;
    for (const auto& t : m_tracks) {
        if (t.id == m_anchorTrackId) { m_currentTrack = &t; break; }
    }

    // The mod is no longer playing a custom (non-selectable) track.
    m_customBgmLoaded = false;
    m_modControllingBgm = false;
    m_framesSinceLastChange = 0;
    m_songPlaybackFrames = 0;
}

void MusicManager::RestoreNativeBgmForMatchEnd() {
    // Only when the mod actually took over BGM; the non-deviated (native) case
    // is left untouched so match end behaves exactly like vanilla.
    if (!m_customBgmLoaded && !m_modControllingBgm) return;

    // Backup cleanup for match-end flows that reach the victory screen WITHOUT
    // the MatchState -> VictoryScreen transition cleanup in UpdateMusicState
    // (that early cleanup is the primary fix for the match-summary black
    // screen). Runs the same proven cleanup as the Character Select exit:
    // Clear Bank[13] while the engine is still reachable (its bank ops no-op
    // if the engine is already mid-teardown), restore audioMgr slot 0 to its
    // native state, and present the selectable anchor everywhere.
    //
    // The scratch slot is orphaned FIRST so the scene-exit cleanup can't free
    // the wave buffer out from under a live XACT wave bank (in-memory wave
    // banks reference their data; freeing it underneath a live bank is what
    // killed the audio clock and black-screened the summary). One buffer is
    // leaked per such scene exit — acceptable; rotations recycle theirs.
    HMODULE hMod = GetModuleHandleA(nullptr);
    if (!hMod) return;
    uintptr_t soundSlotMgrAddr = (uintptr_t)hMod + SOUND_SLOT_MGR_RVA;
    __try {
        *(void**)(soundSlotMgrAddr + 0x3E * 8) = nullptr;
        *(int*)(soundSlotMgrAddr + 0x3E * 8 + 4) = 0;
        LogMusic("MusicManager: Match end: orphaned scratch slot 0x3E buffer (protects XACT wave bank)\n");
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        LogMusic("MusicManager: Exception orphaning scratch slot (continuing)\n");
    }

    ClearBgmForSceneExit();
}

void MusicManager::ClearBgmForSceneExit() {
    if (!m_customBgmLoaded && !m_modControllingBgm) {
        return;
    }

    HMODULE hMod = GetModuleHandleA(nullptr);
    if (!hMod) return;
    uintptr_t modBase = (uintptr_t)hMod;
    uintptr_t audioMgrAddr = modBase + AUDIO_MGR_RVA;
    uintptr_t soundSlotMgrAddr = modBase + SOUND_SLOT_MGR_RVA;
    uintptr_t soundEngineAddr = modBase + SOUND_ENGINE_RVA;
    constexpr int SCRATCH_SLOT = 0x3E;

    // Stop + clear Bank[13] so it is EMPTY when the game's Character Select
    // XACT-init / BGM loader runs, letting the game rebuild the bank natively
    // instead of tripping over banks we registered via direct COM.
    __try {
        void** bankArray = *(void***)(soundEngineAddr + 0x04);
        int bankCount = *(int*)(soundEngineAddr + 0x10);
        if (bankArray && bankCount > 13) {
            void* bank13 = bankArray[13];
            if (bank13) {
                int stopIndex = 0;
                typedef void (__thiscall* BankStopWrapperType)(void* bank, int* idx);
                ((BankStopWrapperType)(modBase + BANK_STOP_RVA))(bank13, &stopIndex);
                typedef void (__thiscall* BankClearFuncType)(void* bank);
                ((BankClearFuncType)(modBase + 0x051890))(bank13);
            }
        }
        // Null the scratch slot; slot 0x3F (the game's active slot) is left
        // holding the selectable anchor for the game's validation.
        *(void**)(soundSlotMgrAddr + SCRATCH_SLOT * 8) = nullptr;
        *(int*)(soundSlotMgrAddr + SCRATCH_SLOT * 8 + 4) = 0;
        // Present the selectable anchor id to the game-facing state.
        if (TrackIdToGameSong(m_anchorTrackId) >= 0)
            *(int*)(audioMgrAddr + 0x1690) = TrackIdToGameSong(m_anchorTrackId);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        LogMusic("MusicManager: Exception during ClearBgmForSceneExit (continuing)\n");
    }

    MusicSelectMenu::SelectTrack(m_anchorTrackId);

    m_customBgmLoaded = false;
    m_modControllingBgm = false;
    m_currentTrackId = m_anchorTrackId;
    m_currentTrackDurationFrames = 0;
    m_durationProbedTrackId = -1;
    m_framesSinceLastChange = 0;
    m_songPlaybackFrames = 0;
    LogMusic("MusicManager: ClearBgmForSceneExit: Bank[13] cleared for native char-select reload (anchor=%d)\n",
        m_anchorTrackId);
}

bool MusicManager::DeleteCustomTrack(int trackId) {
    if (!IsCustomTrackId(trackId)) {
        return false;
    }

    // Wide deletes throughout: an imported song keeps the name it arrived with, which the
    // import path already goes out of its way not to mangle.
    bool pacGone = true;
    if (const char* pac = GetBgmFilename(trackId)) {
        const std::string pacPath = GamePath(std::string("data/Sound/BGM/") + pac + ".pac");
        pacGone = DeleteFileW(utf8_to_utf16(pacPath).c_str()) != 0 ||
            GetLastError() == ERROR_FILE_NOT_FOUND;
        if (!pacGone) {
            LogMusic("MusicManager: Could not delete \"%s\" (error %lu)\n",
                pacPath.c_str(), GetLastError());
        }
    }

    const std::string sourceName = GetCustomTrackSourceName(trackId);
    if (!sourceName.empty()) {
        // The source has to go as well. Discovery scans the custom folder, so leaving it
        // there would convert the track straight back on the rescan below.
        // A song kept elsewhere (its name is a full path) is the user's own file: never deleted.
        const bool external = sourceName.find_first_of("\\/") != std::string::npos;
        const std::string sourcePath = GamePath("data/Sound/BGM/custom/" + sourceName);
        if (!external && DeleteFileW(utf8_to_utf16(sourcePath).c_str()) == 0 &&
            GetLastError() != ERROR_FILE_NOT_FOUND) {
            LogMusic("MusicManager: Could not delete \"%s\" (error %lu)\n",
                sourcePath.c_str(), GetLastError());
        }
        // Volume is keyed by file name, so a different song imported under the same name
        // later would otherwise inherit this one's level.
        m_customTrackVolume.erase(sourceName);
    }

    m_trackEnabled.erase(trackId);
    SavePreferences();
    LogMusic("MusicManager: Deleted custom track %d (source \"%s\")\n",
        trackId, sourceName.c_str());

    // Rediscovery is what actually drops the row. Ids are derived from the file name, so
    // nothing else is renumbered by this.
    RescanCustomMusic();
    return pacGone;
}

bool MusicManager::IsCategoryExpanded(const std::string& category) const {
    auto it = m_categoryExpanded.find(category);
    return it == m_categoryExpanded.end() ? true : it->second;
}

void MusicManager::SetCategoryExpanded(const std::string& category, bool expanded) {
    if (IsCategoryExpanded(category) == expanded) {
        return;
    }
    m_categoryExpanded[category] = expanded;
    SavePreferences();
}

void MusicManager::SavePreferences() {
    // BBCF_IM/ only exists once some other feature has written into it, and on a
    // fresh install nothing has yet - without this the ofstream below silently
    // fails and every Jukebox setting is lost on restart.
    CreateDirectoryA(GamePath("BBCF_IM").c_str(), NULL); // no-op if it already exists

    std::ofstream file(GamePath("BBCF_IM/music_preferences.ini"));
    if (!file.is_open()) {
        LOG(2, "MusicManager: Could not open music_preferences.ini for writing\n");
        return;
    }

    file << "[MusicTracks]\n";
    for (const auto& track : m_tracks) {
        auto it = m_trackEnabled.find(track.id);
        bool enabled = (it != m_trackEnabled.end()) ? it->second : true;
        file << track.id << "=" << (enabled ? "1" : "0") << "\n";
    }

    file << "\n[CustomTrackVolume]\n";
    file << "; Per-song volume for custom Jukebox tracks, in decibels, by file name.\n";
    for (const auto& entry : m_customTrackVolume) {
        if (entry.second != 0.0f)
            file << entry.first << "=" << entry.second << "\n";
    }

    file << "\n[CategoryExpanded]\n";
    file << "; Jukebox categories the user has collapsed. Anything not listed is open.\n";
    for (const auto& entry : m_categoryExpanded) {
        if (!entry.second)
            file << entry.first << "=0\n";
    }

    file << "\n[RecentPlaylists]\n";
    for (size_t i = 0; i < m_recentPlaylists.size(); ++i)
        file << i << "=" << m_recentPlaylists[i] << "\n";

    file << "\n[Settings]\n";
    file << "Enabled=" << (m_enabled ? "1" : "0") << "\n";

    int modeInt = 0;
    if (m_rotationMode == MusicRotationMode::Sequential) modeInt = 1;
    else if (m_rotationMode == MusicRotationMode::Shuffle) modeInt = 2;
    file << "RotationMode=" << modeInt << "\n";
	file << "RepeatSingle=" << (m_repeatSingle ? "1" : "0") << "\n";
	if (m_oldGainsAdopted) file << "OldGainsAdopted=1\n";
	if (m_gameGainsAdopted) file << "GameGainsAdopted=1\n";
	file << "MatchStartTrack=" << (int)m_matchStartTrackChoice << "\n";
	file << "RematchTrack=" << (int)m_rematchTrackChoice << "\n";

	file.close();
    LOG(2, "MusicManager: Saved preferences\n");
}

// One of the three answers by its stored number, falling back to what is already set for
// anything unrecognised - a config file written by a newer build must not silently become
// "Character Select track" here.
static MatchTrackChoice ParseMatchTrackChoice(const std::string& value, MatchTrackChoice fallback) {
    switch (atoi(value.c_str())) {
    case 0: return MatchTrackChoice::CharacterSelectTrack;
    case 1: return MatchTrackChoice::NextPlaylistTrack;
    case 2: return MatchTrackChoice::LastPlayedTrack;
    default: return fallback;
    }
}

void MusicManager::LoadPreferences() {
    std::ifstream file(GamePath("BBCF_IM/music_preferences.ini"));
    if (!file.is_open()) {
        LOG(2, "MusicManager: No preferences file found, using defaults\n");
        return;
    }

    // std::stoi threw on a hand-edited or cut-off file ("RotationMode=" or a non-number key),
    // and nothing catches it on the way to BBCF's WinMain catch(...), which closes the game.
    // Same numbers as stoi for every value it accepted; false where it threw.
    auto parseInt = [](const std::string& text, int& out) {
        const char* begin = text.c_str();
        char* end = nullptr;
        const long v = strtol(begin, &end, 10);
        if (end == begin) return false;
        out = (int)v;
        return true;
    };

    std::string line;
    std::string section;
    while (std::getline(file, line)) {
        if (line.empty()) continue;

        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }

        size_t eqPos = line.find('=');
        if (eqPos == std::string::npos) continue;

        std::string key = line.substr(0, eqPos);
        std::string value = line.substr(eqPos + 1);

        if (section == "RecentPlaylists") {
            if (!value.empty() && std::find(m_recentPlaylists.begin(), m_recentPlaylists.end(), value) == m_recentPlaylists.end())
                m_recentPlaylists.push_back(value);
        } else if (section == "CategoryExpanded") {
            if (!key.empty() && key[0] != ';')
                m_categoryExpanded[key] = (value == "1");
        } else if (section == "CustomTrackVolume") {
            if (!key.empty() && key[0] != ';')
                m_customTrackVolume[key] = (float)atof(value.c_str());
        } else if (section == "MusicTracks") {
            int trackId = 0;
            if (parseInt(key, trackId))
                m_trackEnabled[trackId] = (value == "1");
        } else if (section == "Settings") {
            if (key == "Enabled") {
                m_enabled = (value == "1");
            } else if (key == "RotationMode") {
                int modeInt = 2;
                parseInt(value, modeInt);
                if (modeInt == 1) m_rotationMode = MusicRotationMode::Sequential;
                else m_rotationMode = MusicRotationMode::Shuffle; // 2 (and legacy 0 "Random")
            } else if (key == "RepeatSingle") {
				m_repeatSingle = (value == "1");
			} else if (key == "OldGainsAdopted") {
				m_oldGainsAdopted = (value == "1");
			} else if (key == "GameGainsAdopted") {
				m_gameGainsAdopted = (value == "1");
			} else if (key == "MatchStartTrack") {
				m_matchStartTrackChoice = ParseMatchTrackChoice(value, m_matchStartTrackChoice);
			} else if (key == "RematchTrack") {
				m_rematchTrackChoice = ParseMatchTrackChoice(value, m_rematchTrackChoice);
			} else if (key == "RematchTrackMode") {
				// Legacy key: one setting, covering rematches only, whose values were
				// 0 = Character Select, 1 = resume the last one, 2 = play the next one.
				int legacy = 0;
				parseInt(value, legacy);
				switch (legacy) {
				case 1: m_rematchTrackChoice = MatchTrackChoice::LastPlayedTrack; break;
				case 2: m_rematchTrackChoice = MatchTrackChoice::NextPlaylistTrack; break;
				default: m_rematchTrackChoice = MatchTrackChoice::CharacterSelectTrack; break;
				}
			}
		}
    }

    file.close();
    LOG(2, "MusicManager: Loaded preferences (enabled=%d, mode=%d)\n", m_enabled, (int)m_rotationMode);
}

void MusicManager::ResetPreferences() {
    m_trackEnabled.clear();
    m_categoryExpanded.clear();
    for (auto& track : m_tracks) {
        m_trackEnabled[track.id] = true;
    }
    // Matches the shipped default; see m_enabled's declaration for why rotation is off.
    m_enabled = false;
	m_rotationMode = MusicRotationMode::Sequential;
	m_repeatSingle = false;
	m_matchStartTrackChoice = MatchTrackChoice::CharacterSelectTrack;
	m_rematchTrackChoice = MatchTrackChoice::CharacterSelectTrack;
	SavePreferences();
    LOG(2, "MusicManager: Preferences reset - all tracks enabled\n");
}


// ---------------------------------------------------------------------------------------
// Playlists
// ---------------------------------------------------------------------------------------

namespace {
    const char* const kPlaylistKind = "jukebox playlist";
    // The replacement setup a playlist carries lives in sections with this prefix, apart
    // from the playlist's own "Replacements" (which of them are ticked in the Jukebox).
    const char* const kPlaylistSetupPrefix = "Music";
}

bool MusicManager::ExportPlaylist(const std::string& path) {
    if (IsPlaylistBusy()) return false;

    MusicPackage::Manifest manifest;
    manifest.Add("Package", "Kind", kPlaylistKind);
    manifest.Add("Package", "Format", "1");
    manifest.Add("Package", "Name", MusicPackage::StemOf(path));

    manifest.Add("Settings", "Enabled", m_enabled ? "1" : "0");
    manifest.Add("Settings", "RotationMode", m_rotationMode == MusicRotationMode::Sequential ? "1" : "2");
    manifest.Add("Settings", "RepeatSingle", m_repeatSingle ? "1" : "0");
    manifest.Add("Settings", "MatchStartTrack", std::to_string((int)m_matchStartTrackChoice));
    manifest.Add("Settings", "RematchTrack", std::to_string((int)m_rematchTrackChoice));
    for (const auto& entry : m_categoryExpanded) {
        if (!entry.second) manifest.Add("CollapsedCategories", entry.first, "1");
    }

    std::vector<MusicPackage::SongFile> songs;
    auto& replacements = BgmReplacementManager::GetInstance();
    for (const auto& track : m_tracks) {
        const bool enabled = IsTrackEnabled(track.id);
        if (track.id < kCustomTrackIdBase) {
            manifest.Add("NativeTracks", std::to_string(track.id), enabled ? "1" : "0");
        } else if (IsCustomTrackId(track.id)) {
            const std::string source = GetCustomTrackSourceName(track.id);
            if (source.empty()) continue;
            const int n = (int)songs.size() + 1;
            songs.push_back({ GamePath("data/Sound/BGM/custom/" + source), MusicPackage::ArchiveNameFor(n, source) });
            manifest.Add("Songs", std::to_string(n), source);
            manifest.Add("SongEnabled", std::to_string(n), enabled ? "1" : "0");
            const float volume = GetCustomTrackVolumeDb(track.id);
            if (volume != 0.0f) manifest.Add("SongVolume", std::to_string(n), std::to_string(volume));
        } else if (const BgmReplaceableTrack* replaced = replacements.FindTrack(GetReplacementTableIndex(track.id))) {
            manifest.Add("Replacements", replaced->baseName, enabled ? "1" : "0");
        }
    }

    // The music replacements, songs and all: a Jukebox track that is a replacement has no
    // audio of its own, so without them a playlist would play the originals anywhere else.
    const int customSongs = (int)songs.size();
    manifest.Add("Package", "HasMusicSetup", "1");
    replacements.WriteSetup(manifest, songs, kPlaylistSetupPrefix);

    m_playlistPath = path;
    m_playlistProgress = std::make_shared<MusicPackage::Progress>();
    m_playlistExport = MusicPackage::WriteAsync(path, manifest, songs, kPlaylistKind, m_playlistProgress);
    LogMusic("MusicManager: Saving playlist \"%s\" with %d custom song(s) and %d replacement song(s)\n",
        path.c_str(), customSongs, (int)songs.size() - customSongs);
    return true;
}

bool MusicManager::ImportPlaylist(const std::string& path, bool addOnly) {
    if (IsPlaylistBusy()) return false;
    m_playlistPath = path;
    m_playlistAddOnly = addOnly;
    std::string customDir = GamePath("data/Sound/BGM/custom");
    std::replace(customDir.begin(), customDir.end(), '/', '\\');
    const std::string stem = MusicPackage::StemOf(path);
    m_playlistProgress = std::make_shared<MusicPackage::Progress>();
    m_playlistImport = MusicPackage::ReadAsync(path, kPlaylistKind, [customDir, stem](const MusicPackage::Manifest& manifest) {
        // Jukebox songs into the custom folder; replacement songs into a folder of their
        // own, where the custom-folder scan does not turn them into Jukebox songs as well.
        std::map<std::string, std::string> destinations;
        for (const auto& entry : manifest.Section("Songs"))
            destinations[MusicPackage::ArchiveNameFor(atoi(entry.first.c_str()), entry.second)] =
                customDir + "\\" + MusicPackage::SafeFileName(entry.second);
        BgmReplacementManager::AddSetupDestinations(manifest, kPlaylistSetupPrefix, stem, destinations);
        return destinations;
    }, m_playlistProgress);
    LogMusic("MusicManager: Loading playlist \"%s\"\n", path.c_str());
    return true;
}

MusicManager::PlaylistProgress MusicManager::GetPlaylistProgress() const {
    PlaylistProgress progress;
    const bool packageRunning = m_playlistExport.valid() || m_playlistImport.valid();
    if (packageRunning && m_playlistProgress) {
        progress.stage = m_playlistExport.valid() ? PlaylistProgress::Saving : PlaylistProgress::Unpacking;
        progress.done = m_playlistProgress->doneFiles.load();
        progress.total = m_playlistProgress->totalFiles.load();
        progress.fraction = m_playlistProgress->Fraction();
        return progress;
    }
    if (m_playlistWaitingForSongs) {
        progress.stage = PlaylistProgress::CustomSongs;
        progress.done = m_customMusicCurrent.load();
        progress.total = m_customMusicTotal.load();
        progress.fraction = GetCustomMusicProgress();
        return progress;
    }
    auto& replacements = BgmReplacementManager::GetInstance();
    if (m_playlistConvertingReplacements && replacements.IsBusy()) {
        progress.stage = PlaylistProgress::Replacements;
        replacements.GetBatchCounts(progress.done, progress.total);
        progress.fraction = replacements.GetBatchProgress();
    }
    return progress;
}

void MusicManager::PollPlaylistJobs() {
    if (m_playlistConvertingReplacements && !BgmReplacementManager::GetInstance().IsBusy())
        m_playlistConvertingReplacements = false;

    if (m_playlistExport.valid() &&
        m_playlistExport.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        const MusicPackage::WriteResult result = m_playlistExport.get();
        const std::string name = MusicPackage::FileNameOf(m_playlistPath);
        if (!result.ok) {
            SetPlaylistMessage("Could not save the playlist: " + result.error, false);
        } else {
            RememberRecentPlaylist(m_playlistPath);
            SavePreferences();
            SetPlaylistMessage(result.missingSongs.empty()
                ? "Saved " + name + " (" + std::to_string(result.songsWritten) + " song file(s) included)."
                : "Saved " + name + ", leaving out " + std::to_string(result.missingSongs.size()) + " song(s) no longer on disk.",
                result.missingSongs.empty());
        }
    }

    // A rescan asked for while another was still running: start it once that one is done.
    if (m_playlistRescanQueued && !m_customMusicLoading) {
        m_playlistRescanQueued = false;
        RescanCustomMusic();
    }

    if (!m_playlistImport.valid() ||
        m_playlistImport.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        return;
    }
    const MusicPackage::ReadResult result = m_playlistImport.get();
    const std::string name = MusicPackage::FileNameOf(m_playlistPath);
    if (!result.ok) {
        SetPlaylistMessage("Could not load " + name + ": " + result.error, false);
        return;
    }
    const MusicPackage::Manifest& manifest = result.manifest;

    if (m_playlistAddOnly) {
        // 9.0's Jukebox: an old playlist file adds a playlist and its replacements, nothing more.
        m_lastImported = ImportedPlaylist();
        m_lastImported.name = MusicPackage::StemOf(m_playlistPath);
        m_lastImported.shuffle = manifest.Get("Settings", "RotationMode", "1") != "1";
        for (const auto& entry : manifest.Section("NativeTracks")) {
            const int id = atoi(entry.first.c_str());
            if (id >= 0 && id < kCustomTrackIdBase && entry.second == "1") m_lastImported.trackIds.push_back(id);
        }
        // A replaced song it ticked: the game song (which plays the replacement).
        auto& brm = BgmReplacementManager::GetInstance();
        for (const auto& track : brm.GetTracks())
            if (manifest.Get("Replacements", track.baseName) == "1")
                m_lastImported.ostKeys.push_back("ost:" + track.baseName);
        std::string setupNote;
        if (manifest.Get("Package", "HasMusicSetup") == "1") {
            const BgmReplacementManager::SetupResult setup = brm.ApplySetup(result, kPlaylistSetupPrefix, false);
            m_playlistConvertingReplacements = brm.IsBusy();
            setupNote = std::to_string(setup.applied) + " music replacement(s)";
        }
        m_playlistSetupNote = setupNote;
        m_pendingPlaylistSongs.clear();
        for (const auto& entry : manifest.Section("Songs")) {
            auto it = result.extracted.find(MusicPackage::ArchiveNameFor(atoi(entry.first.c_str()), entry.second));
            if (it == result.extracted.end()) continue;
            const std::string fileName = MusicPackage::FileNameOf(it->second);
            if (manifest.Get("SongEnabled", entry.first, "1") == "1") m_lastImported.songFiles.push_back(fileName);
            const std::string volume = manifest.Get("SongVolume", entry.first);
            if (!volume.empty()) m_customTrackVolume[fileName] = (float)atof(volume.c_str());
        }
        SavePreferences();
        m_playlistWaitingForSongs = true;
        if (m_customMusicLoading) m_playlistRescanQueued = true;
        else RescanCustomMusic();
        LogMusic("MusicManager: old playlist \"%s\" read: %d game song(s), %d song(s)\n",
            m_playlistPath.c_str(), (int)m_lastImported.trackIds.size(), (int)m_lastImported.songFiles.size());
        return;
    }

    m_enabled = manifest.Get("Settings", "Enabled", m_enabled ? "1" : "0") == "1";
    m_rotationMode = manifest.Get("Settings", "RotationMode", "1") == "1" ? MusicRotationMode::Sequential : MusicRotationMode::Shuffle;
    m_repeatSingle = manifest.Get("Settings", "RepeatSingle", "0") == "1";
    m_matchStartTrackChoice = ParseMatchTrackChoice(manifest.Get("Settings", "MatchStartTrack", "0"), m_matchStartTrackChoice);
    m_rematchTrackChoice = ParseMatchTrackChoice(manifest.Get("Settings", "RematchTrack", "0"), m_rematchTrackChoice);
    m_categoryExpanded.clear();
    for (const auto& entry : manifest.Section("CollapsedCategories")) {
        if (entry.second == "1") m_categoryExpanded[entry.first] = false;
    }

    // Native tracks: only ids this build knows, so a playlist from a newer build cannot
    // invent rows.
    for (const auto& entry : manifest.Section("NativeTracks")) {
        const int id = atoi(entry.first.c_str());
        if (id >= 0 && id < kCustomTrackIdBase)
            m_trackEnabled[id] = entry.second == "1";
    }

    // The music replacements the playlist was saved with, exactly. A playlist from before
    // they were carried leaves the current ones alone.
    auto& replacements = BgmReplacementManager::GetInstance();
    std::string setupNote;
    if (manifest.Get("Package", "HasMusicSetup") == "1") {
        const BgmReplacementManager::SetupResult setup = replacements.ApplySetup(result, kPlaylistSetupPrefix, true);
        m_playlistConvertingReplacements = replacements.IsBusy();
        setupNote = std::to_string(setup.applied) + " music replacement(s)";
        if (setup.skipped > 0)
            setupNote += " (" + std::to_string(setup.skipped) + " skipped: tracks not on this copy of the game)";
    }
    m_playlistSetupNote = setupNote;

    // Replacements are named by the track they stand in for. Every replacement id gets an
    // answer, listed or not, so one assigned after this load also follows the playlist.
    for (const auto& track : replacements.GetTracks()) {
        const std::string listed = manifest.Get("Replacements", track.baseName);
        m_trackEnabled[kReplacementTrackIdBase + track.tableIndex] = listed == "1";
    }

    // Custom songs: the file name each landed under (it can differ from the one in the
    // playlist when the custom folder already had another song by that name).
    m_pendingPlaylistSongs.clear();
    for (const auto& entry : manifest.Section("Songs")) {
        auto it = result.extracted.find(MusicPackage::ArchiveNameFor(atoi(entry.first.c_str()), entry.second));
        if (it == result.extracted.end()) continue;
        const std::string fileName = MusicPackage::FileNameOf(it->second);
        m_pendingPlaylistSongs[fileName] = manifest.Get("SongEnabled", entry.first, "1") == "1";
        const std::string volume = manifest.Get("SongVolume", entry.first);
        if (!volume.empty()) m_customTrackVolume[fileName] = (float)atof(volume.c_str());
        else m_customTrackVolume.erase(fileName);
    }

    RememberRecentPlaylist(m_playlistPath);
    SavePreferences();

    // The songs only get ids once the custom folder has been scanned again.
    m_playlistWaitingForSongs = true;
    if (m_customMusicLoading) {
        m_playlistRescanQueued = true;
    } else {
        RescanCustomMusic();
    }
    LogMusic("MusicManager: Playlist \"%s\" applied; %d custom song(s) waiting for the rescan\n",
        m_playlistPath.c_str(), (int)m_pendingPlaylistSongs.size());
}

void MusicManager::ApplyPendingPlaylistSongs() {
    m_playlistWaitingForSongs = false;
    int ticked = m_playlistAddOnly ? (int)m_lastImported.songFiles.size() : 0;
    for (const auto& row : m_customTrackRows) {
        if (m_playlistAddOnly) break;   // the Jukebox makes a playlist of them instead
        auto it = m_pendingPlaylistSongs.find(GetCustomTrackSourceName(row.id));
        const bool enabled = it != m_pendingPlaylistSongs.end() && it->second;
        m_trackEnabled[row.id] = enabled;
        if (enabled) ++ticked;
    }
    m_pendingPlaylistSongs.clear();
    if (m_rotationMode == MusicRotationMode::Shuffle) ShufflePlaylist();
    SavePreferences();
    // No count of ticked tracks: replacements still converting join the list a moment
    // later, so any total taken now is short.
    std::string message = "Loaded " + MusicPackage::FileNameOf(m_playlistPath) + ": " +
        std::to_string(ticked) + " custom song(s)";
    if (!m_playlistSetupNote.empty())
        message += " and " + m_playlistSetupNote;
    m_playlistSetupNote.clear();
    SetPlaylistMessage(message + ".", true);
}

void MusicManager::RememberRecentPlaylist(const std::string& path) {
    m_recentPlaylists.erase(std::remove_if(m_recentPlaylists.begin(), m_recentPlaylists.end(),
        [&](const std::string& p) { return _stricmp(p.c_str(), path.c_str()) == 0; }), m_recentPlaylists.end());
    m_recentPlaylists.insert(m_recentPlaylists.begin(), path);
    if (m_recentPlaylists.size() > 10) m_recentPlaylists.resize(10);
}

void MusicManager::ForgetRecentPlaylist(const std::string& path) {
    m_recentPlaylists.erase(std::remove(m_recentPlaylists.begin(), m_recentPlaylists.end(), path), m_recentPlaylists.end());
    SavePreferences();
}

void MusicManager::SetPlaylistMessage(const std::string& message, bool ok) {
    LogMusic("MusicManager: %s\n", message.c_str());
    m_playlistMessage = message;
    m_playlistMessageOk = ok;
    m_hasPlaylistMessage = true;
}

bool MusicManager::ConsumePlaylistMessage(std::string& message, bool& ok) {
    if (!m_hasPlaylistMessage) return false;
    message = m_playlistMessage;
    ok = m_playlistMessageOk;
    m_hasPlaylistMessage = false;
    return true;
}


// ---- Playlists (JukeboxLibrary) -------------------------------------------------------------

// The song id at engine+0x1690, untranslated; -1 when it cannot be read. A function of its own:
// __try cannot share a function with objects that need unwinding.
static int ReadGameSongRaw() {
    HMODULE hMod = GetModuleHandleA(NULL);
    __try {
        return *(int*)((uintptr_t)hMod + AUDIO_MGR_RVA + BGM_ID_OFFSET);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void MusicManager::SetPlayLists(const PlayList& everyMatch, const std::map<int, PlayList>& forSong) {
    const bool everyChanged = m_everyList.ids != everyMatch.ids || m_everyList.shuffle != everyMatch.shuffle;
    m_everyList = everyMatch;
    m_songLists = forSong;
    m_listsSet = true;
    if (everyChanged) {
        m_peekedNext = -3;
        m_peekHeld = false;
        m_predictedOpener = -1;   // drawn from the list as it was
        m_predictHeld = false;
        m_everyPos = -1;
        if (!m_songListActive) { m_listDeck.clear(); m_listDeckUsed = false; m_listDone = false; }
    }
    // The rotation is on exactly when the "Every match" playlist has something in it.
    m_enabled = !m_everyList.ids.empty();
    // The old per-track ticks follow "Every match", so a build before 9.0 (a downgrade) rotates
    // through the same songs, not through whatever was ticked before 9.0 or every track.
    if (everyChanged) {
        const std::set<int> every(m_everyList.ids.begin(), m_everyList.ids.end());
        for (auto& kv : m_trackEnabled) kv.second = every.count(kv.first) != 0;
        for (const MusicTrack& t : m_tracks) m_trackEnabled[t.id] = every.count(t.id) != 0;
        for (int id : m_everyList.ids) m_trackEnabled[id] = true;
        SavePreferences();
    }
}

const MusicManager::PlayList* MusicManager::ActiveList() const {
    if (m_songListActive) return &m_songList;
    return m_everyList.ids.empty() ? nullptr : &m_everyList;
}

void MusicManager::DecideSongList() {
    // The song the game loaded for this match, read now: m_gameMusicId can still hold the last
    // match's for a while (it follows the game only when the id it reads changes).
    int song = ReadGameSongRaw();
    if (song >= 0)
        song = GameSongToTrackId(song);
    // Not loaded yet (or a value that is not a song): ask again next frame.
    if (song < 0 || !IsNativeGameTrackId(song) || MusicManager::GameSlotDurationFrames() <= 0)
        return;
    m_songListDecided = true;
    if (m_followingOpener) return;   // listening along: the decider's songs, not this side's playlists
    if (song == RebellionIII::kBaseTrackId && RebellionIII::Effective())
        song = RebellionIII::kTrackId;
    auto it = m_songLists.find(song);
    if (it == m_songLists.end() || it->second.ids.size() < 2) {
        LogMusic("MusicManager: match song %d has no playlist of its own\n", song);
        return;
    }
    UndoPeek();   // before the list it was drawn from is set aside
    m_songList = it->second;
    m_songListActive = true;
    // The CD the game loaded is where the list stands (a shuffled playlist opens on a random
    // pick of its own, so it is not always the first).
    m_songPos = 0;
    for (int i = 0; i < (int)m_songList.ids.size(); ++i)
        if (m_songList.ids[i] == m_songList.opening) { m_songPos = i; break; }
    m_listDeck.clear();
    m_listDeckUsed = false;
    m_listDone = false;
    // The rotation's pick for the match start would take the song away: the playlist wins.
    if (m_pendingRematchTrackId >= 0) {
        LogMusic("MusicManager: dropping the rotation's opening track %d for the song's playlist\n",
            m_pendingRematchTrackId);
        m_pendingRematchTrackId = -1;
    }
    m_framesSinceLastChange = 0;
    LogMusic("MusicManager: match song %d plays its playlist (%d CDs, %s)\n", song,
        (int)m_songList.ids.size(), m_songList.shuffle ? "shuffled" : "in order");
}

int MusicManager::NextFromList(int fromTrackId) {
    const PlayList* list = ActiveList();
    if (!list || list->ids.empty() || m_listDone) return -1;
    const int n = (int)list->ids.size();
    int& pos = m_songListActive ? m_songPos : m_everyPos;
    if (pos < 0 || pos >= n) {
        // Not placed yet: after the track that is playing, if it is in the list.
        pos = -1;
        for (int i = 0; i < n; ++i)
            if (list->ids[i] == fromTrackId) { pos = i; break; }
    }
    if (list->shuffle) {
        if (m_listDeck.empty()) {
            // A list that does not loop ends after one full pass; the game keeps the last
            // song going (it loops a song by itself).
            if (m_listDeckUsed && !list->loop) { m_listDone = true; return -1; }
            for (int i = 0; i < n; ++i)
                if (i != pos || n == 1) m_listDeck.push_back(i);
            static std::mt19937 rng(static_cast<unsigned int>(std::time(nullptr)));
            std::shuffle(m_listDeck.begin(), m_listDeck.end(), rng);
            m_listDeckUsed = true;
        }
        pos = m_listDeck.back();
        m_listDeck.pop_back();
        return list->ids[pos];
    }
    if (pos + 1 >= n) {
        if (!list->loop) { m_listDone = true; return -1; }
        pos = 0;
    } else {
        ++pos;
    }
    return list->ids[pos];
}

void MusicManager::SetExtraSongPaths(const std::vector<std::string>& paths) {
    if (paths == m_extraSongPaths) return;
    m_extraSongPaths = paths;
    // Converted on the next scan (one runs now unless one is already running; then the
    // library asks again when it has finished).
    if (m_customMusicStarted) RescanCustomMusic();
}

bool MusicManager::PlayPlayListNow(const PlayList& list) {
    if (!IsInMatch() || list.ids.empty()) return false;
    UndoPeek();   // before the list it was drawn from is set aside
    m_songList = list;
    m_songListActive = true;
    m_songListDecided = true;
    m_listDeck.clear();
    m_listDeckUsed = false;
    m_listDone = false;
    m_songPos = -1;
    m_pendingRematchTrackId = -1;
    // Shuffled: a random first CD; in order: the first one.
    const int first = NextFromList(-1);
    if (first < 0) return false;
    LogMusic("MusicManager: playing a playlist now (%d CDs)\n", (int)list.ids.size());
    return PlayTrack(first, true, "playlist play button");
}
