#include "RebellionIII.h"

#include "Audio/BgmReplacementManager.h"
#include "Audio/CustomMusicConverter.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicManager.h"
#include "Core/BackgroundIo.h"
#include "Core/EmbeddedResources.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Hooks/HookManager.h"
#include "Network/Packet.h"
#include "Network/RoomManager.h"

#include "stb_image.h"
#include "imgui.h"

#include <Windows.h>

#include <atomic>
#include <mutex>
#include <cstdlib>
#include <fstream>

namespace RebellionIII
{
namespace
{
	std::atomic<int> g_prepare{ 0 };   // 0 not checked, 1 making it, 2 ready, 3 failed
	bool g_chosen = false;
	bool g_chosenByOpponent = false;
	std::string g_relPath;             // relative to Rebellion II's folder, for the file table
	bool g_effective = false;          // III is the song (this player's choice, or the chooser's)
	// RANDOM: when the game's roll lands on Rebellion II, a coin flip makes it III half the
	// time, so III is in the rotation as if it shipped. Our own RNG - the game's select RNG is
	// shared online and must not be touched.
	bool g_randomPicked = false;       // the song choice is the game's RANDOM
	bool g_randomDecided = false;      // this match's flip is done
	bool g_randomIII = false;          // and it came up III

	// ---- The game's own music menu (docs/Decompilation/MusicSelect.md, "Rebellion III") ----
	// All addresses are VAs of BBCF.exe (image base 0x400000), rebased to where it loaded. The
	// list is the music cursor block (css+0x2450): L[0] = X (row), L[1] = Y (column), then rows
	// of { key, id col0, id col1, used, defaultCol } from L[2].
	uintptr_t g_base = 0;
	uintptr_t Va(uintptr_t va)
	{
		if (!g_base) g_base = (uintptr_t)GetModuleHandleA(nullptr);
		return g_base + (va - 0x400000);
	}
	typedef int (__fastcall* ListFn)(int* list);
	ListFn g_origUp = nullptr, g_origDown = nullptr, g_origGetSelected = nullptr;
	bool g_menuHooks = false, g_titleSlot = false;
	// The id the game's own panel shows for III (a free slot of its song table, 0x95ADE0).
	constexpr int kDisplayId = 0x7E03;
	// The BGM title font is a sprite sheet (char_select_simg.pac > chsele_font.hip) whose
	// roman numerals sit on punctuation: ':' I, ';' II, '<' III, '=' IV. So '<' is the game's
	// own III glyph, as wide as II, and the title centres like Rebellion II's.
	const char kTitle[] = "Rebellion <";
	constexpr int kDisplaySlot = 97;   // the song-table slot that record is written to

	// ---- The game's own portrait on the panel (docs/Decompilation/MusicSelect.md, F) ----
	// The panel's portrait comes from bgm_select_char01, an AADX_CDynamicTextureList: one
	// 2048x2048 texture plus a frame object per character that only points at that
	// character's HIP bytes; the list decodes a frame into the texture when a different one is
	// asked for. Its last frame (cmn_ch_a_no2) is never shown by the BGM panel, so it gets
	// III's portrait, and the one instruction that loads the panel's portrait frame
	// (0x601722) asks for it while slot 97 is on show. The game then decodes, uploads, spins,
	// masks and fades it exactly as any portrait - and Ragna's duets are untouched.
	const std::vector<unsigned char>* g_portraitHip = nullptr;   // kept for the process: device resets re-decode it
	bool g_portraitPatched = false;
	DWORD g_portraitFrame = 0;          // the spare frame's index while armed, 0 = not armed
	DWORD g_portraitBack = 0;

	void __declspec(naked) PortraitFrameStub()
	{
		__asm
		{
			mov ecx, [edi + ebx * 4 + 0x13E0]   // the original: frame = the panel's charA / charB
			test ebx, ebx                       // ebx 0 = the main portrait, 1 = a duet's right side
			jnz back
			cmp dword ptr[edi + 0x13DC], 97     // the panel shows III's record (kDisplaySlot)
			jne back
			mov eax, g_portraitFrame
			test eax, eax
			jz back
			mov ecx, eax
		back:
			jmp[g_portraitBack]
		}
	}

	// The portrait as the game stores one: HIP, 2048x2048, BGRA runs ({b,g,r,a,count}),
	// flags 0x110, same as data/common/cmn_ch_a_rg.pac > cmn_ch_a_rg.hip. The embedded PNG is
	// only the box around what the panel shows; it sits at (800, 542) in portrait space.
	const std::vector<unsigned char>* BuildPortraitHip()
	{
		std::string png;
		if (!LoadEmbeddedResource(L"Rebellion_III_portrait.png", png))
			return nullptr;
		int bw = 0, bh = 0, channels = 0;
		stbi_uc* box = stbi_load_from_memory((const stbi_uc*)png.data(), (int)png.size(), &bw, &bh, &channels, 4);
		if (!box)
			return nullptr;
		const int W = 2048, H = 2048, X0 = 864 - 64, Y0 = 606 - 64;
		auto* hip = new std::vector<unsigned char>(32);
		hip->reserve(1 << 20);
		auto pixel = [&](int i) -> unsigned int {
			const int x = i % W - X0, y = i / W - Y0;
			if (x < 0 || y < 0 || x >= bw || y >= bh)
				return 0;
			const stbi_uc* p = box + (y * bw + x) * 4;
			return p[3] == 0 ? 0 : (unsigned)p[2] | (unsigned)p[1] << 8 | (unsigned)p[0] << 16 | (unsigned)p[3] << 24;   // BGRA in memory
		};
		for (int i = 0; i < W * H; )
		{
			const unsigned int px = pixel(i);
			int run = 1;
			while (run < 255 && i + run < W * H && pixel(i + run) == px)
				++run;
			const unsigned char* b = (const unsigned char*)&px;
			hip->insert(hip->end(), { b[0], b[1], b[2], b[3], (unsigned char)run });
			i += run;
		}
		stbi_image_free(box);
		const unsigned int header[8] = { 0x00504948 /* "HIP\0" */, 0x125, (unsigned)hip->size(), 0, (unsigned)W, (unsigned)H, 0x110, 0 };
		memcpy(hip->data(), header, sizeof(header));
		return hip;
	}

	void InstallPortraitPatch()
	{
		const uintptr_t site = Va(0x601722);
		const unsigned char expected[] = { 0x8B, 0x8C, 0x9F, 0xE0, 0x13, 0x00, 0x00 };   // mov ecx,[edi+ebx*4+13E0h]
		bool match = false;
		__try { match = memcmp((const void*)site, expected, sizeof(expected)) == 0; }
		__except (EXCEPTION_EXECUTE_HANDLER) { match = false; }
		if (!match || !(g_portraitHip = PortraitHip()))
		{
			LOG(1, "[RebellionIII] portrait: %s; the overlay draws it instead\n", match ? "embedded picture unreadable" : "patch site differs");
			return;
		}
		g_portraitBack = HookManager::SetHook("RebellionIIIPortrait", (DWORD)site, 7, PortraitFrameStub);
		g_portraitPatched = g_portraitBack != 0;
		LOG(1, "[RebellionIII] portrait: native (%u-byte HIP), patch %s\n", (unsigned)g_portraitHip->size(), g_portraitPatched ? "ok" : "FAILED");
	}

	// At character select: finds bgm_select_char01 and points its spare frame at III's HIP.
	// Looked up again each time, because the list is rebuilt on every character select.
	void ArmPortraitFrame()
	{
		g_portraitFrame = 0;
		if (!g_portraitPatched || !g_titleSlot || !g_gameVals.pGameState || !isOnCharacterSelectionScreen())
			return;
		typedef char(__fastcall* LookupFn)(void* self, void* edx, const char* name, DWORD* handle, DWORD* frame, void*, void*);
		__try
		{
			DWORD handle = 0, frame = 0;
			if (!((LookupFn)Va(0x643EA0))((void*)Va(0x12F1ED0), nullptr, "bgm_select_char01.hip", &handle, &frame, nullptr, nullptr))
				return;
			const DWORD* registry = (const DWORD*)Va(0xA23674);   // { array, capacity, count }
			if (handle >= registry[2])
				return;
			unsigned char* list = ((unsigned char**)registry[0])[handle];
			if (!list || *(uintptr_t*)list != Va(0x898C2C) || *(int*)(list + 0x30) != 1)
				return;
			const int n = *(int*)(list + 0x0C);
			if (n < 37)
				return;
			unsigned char* f = (*(unsigned char***)(list + 4))[n - 1];
			if (!f || *(uintptr_t*)f != Va(0x8994C0) || *(int*)(f + 0x2C) != 2048 || *(int*)(f + 0x30) != 2048)
				return;
			if (*(const unsigned char**)(f + 4) != g_portraitHip->data())
			{
				// What the frame's own Load (0x454380) does: the bytes, and a copy of the header.
				*(const unsigned char**)(f + 4) = g_portraitHip->data();
				memcpy(f + 0x1C, g_portraitHip->data(), 0x40);
				if (*(int*)(list + 0x40) == n - 1)
					*(int*)(list + 0x40) = -1;
				LOG(1, "[RebellionIII] portrait frame %d armed\n", n - 1);
			}
			g_portraitFrame = (DWORD)(n - 1);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			g_portraitFrame = 0;
		}
	}

	bool IsRagnaRow(const int* L, int x) { return x >= 0 && L[2 + x * 5] == 0 && L[4 + x * 5] == 0; }

	// Up and Down on Ragna's row: Rebellion (if bought) -> Rebellion II -> Rebellion III.
	// The game's own function still runs first, for its sound and the arrow bounce; then the
	// cursor is put where the three-way cycle says. III is Rebellion II's cell plus our flag.
	int Cycle(int* L, bool down)
	{
		const int x = L[0];
		if (!Ready() || !IsRagnaRow(L, x))
			return (down ? g_origDown : g_origUp)(L);
		const bool oldOwned = L[3 + x * 5] != -1;
		const int state = L[1] == 0 ? 0 : (g_chosen ? 2 : 1);   // 0 old, 1 II, 2 III
		int next = down ? (state + 1) % 3 : (state + 2) % 3;
		if (!oldOwned && next == 0)
			next = down ? 1 : 2;
		const int result = (down ? g_origDown : g_origUp)(L);
		L[1] = next == 0 ? 0 : 1;
		SetChosen(next == 2);
		return result;
	}
	int __fastcall Mod_MusicUp(int* L) { return Cycle(L, false); }
	int __fastcall Mod_MusicDown(int* L) { return Cycle(L, true); }

	// The selected id as the panel, title and spin see it: III's own while III is shown.
	int __fastcall Mod_SelectedForDisplay(int* L)
	{
		const int id = g_origGetSelected(L);
		if (g_titleSlot && g_effective && id == 0 && L[1] == 1 && IsRagnaRow(L, L[0]))
			return kDisplayId;
		return id;
	}

	// ---- Rebellion III in replays ----------------------------------------------------------
	// A replay stores the song as the game's id (file 0x3A4), and III is Rebellion II's id. So
	// the mod marks III matches in the replay itself, at file offset 0x390: a block of the
	// header (file 0x31D-0x397) that Desc_CaptureFromLiveSlots never writes and that is zero in
	// every replay checked (183, online/offline/ranked, 2026-12-14). The mark travels with the
	// file (the game's list, the archive, the replay database, links); a player without the mod
	// ignores it and hears Rebellion II. The replay manager (0x0155B470) holds the image the game
	// saves at +8 and, in the replay theater, the file as read from disk at +0x54ED8.
	constexpr uintptr_t kReplayManagerVa = 0x0155B470;
	constexpr uintptr_t kReplaySavedVa = kReplayManagerVa + 8;
	constexpr uintptr_t kReplayLoadedVa = kReplayManagerVa + 0x54ED8;
	constexpr uintptr_t kReplayMarkOffset = 0x390;
	constexpr uint32_t kReplayMarkMagic = 0x33494D42;   // "BMI3"

	// The song of the match being played (or just played, until the next character select),
	// so the replay saved after it carries the mark.
	bool g_matchIII = false;

	void WriteReplayMark(bool iii)
	{
		__try
		{
			uint32_t* mark = (uint32_t*)Va(kReplaySavedVa + kReplayMarkOffset);
			const uint32_t want0 = iii ? kReplayMarkMagic : 0, want1 = iii ? 1 : 0;
			if (mark[0] != want0 || mark[1] != want1)
			{
				mark[0] = want0;
				mark[1] = want1;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}

	bool ReadReplayMark()
	{
		__try
		{
			const uint32_t* mark = (const uint32_t*)Va(kReplayLoadedVa + kReplayMarkOffset);
			return mark[0] == kReplayMarkMagic && mark[1] == 1;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// The game's "this side picks the stage and song" (0x60B450): cdecl, no arguments, the
	// answer in al, esi/edi saved. Online only - it asks the net manager.
	bool GameSaysThisSideDecides()
	{
		typedef bool(__cdecl* DecidesFn)();
		__try { return ((DecidesFn)Va(0x60B450))(); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// Points a call instruction (E8 rel32) at `target`, after checking it calls `calleeVa`.
	bool Retarget(uintptr_t siteVa, uintptr_t calleeVa, void* target, ListFn* original)
	{
		unsigned char* site = (unsigned char*)Va(siteVa);
		__try
		{
			if (site[0] != 0xE8 || (uintptr_t)site + 5 + *(int*)(site + 1) != Va(calleeVa))
				return false;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		if (original)
			*original = (ListFn)Va(calleeVa);
		DWORD old = 0;
		if (!VirtualProtect(site + 1, 4, PAGE_EXECUTE_READWRITE, &old))
			return false;
		*(int*)(site + 1) = (int)((uintptr_t)target - ((uintptr_t)site + 5));
		VirtualProtect(site + 1, 4, old, &old);
		FlushInstructionCache(GetCurrentProcess(), site, 5);
		return true;
	}

	void InstallMenuHooks()
	{
		static bool tried = false;
		if (tried)
			return;
		tried = true;
		g_base = (uintptr_t)GetModuleHandleA(nullptr);

		// The song table's slot 97 (0x95B574) gets III's record { id, title, artType 0, Ragna,
		// none }, so the game's own title and panel code can show it. Only into an empty slot.
		struct Record { int id; const char* title; int artType, charA, charB; };
		Record* slot = (Record*)Va(0x95B574);
		bool empty = false;
		__try { empty = slot->id == 0 && slot->title == nullptr; }
		__except (EXCEPTION_EXECUTE_HANDLER) { empty = false; }
		if (empty)
		{
			DWORD old = 0;
			if (VirtualProtect(slot, sizeof(Record), PAGE_READWRITE, &old))
			{
				*slot = Record{ kDisplayId, kTitle, 0, 0, 0xFF };
				VirtualProtect(slot, sizeof(Record), old, &old);
				g_titleSlot = slot->id == kDisplayId && slot->title == kTitle;
			}
		}
		// The three display reads of the selected song (panel art, title, panel spin), and
		// Up / Down in the music menu. Confirm and the network keep reading the real cell.
		bool display = g_titleSlot;
		ListFn getSelected = nullptr;
		display = display && Retarget(0x600FCB, 0x4E92F0, (void*)&Mod_SelectedForDisplay, &getSelected);
		g_origGetSelected = getSelected;
		display = display && Retarget(0x601FA7, 0x4E92F0, (void*)&Mod_SelectedForDisplay, nullptr);
		display = display && Retarget(0x602224, 0x4E92F0, (void*)&Mod_SelectedForDisplay, nullptr);
		if (display)
			InstallPortraitPatch();
		const bool up = Retarget(0x60BA47, 0x4E9520, (void*)&Mod_MusicUp, &g_origUp);
		const bool down = Retarget(0x60BA63, 0x4E91C0, (void*)&Mod_MusicDown, &g_origDown);
		g_menuHooks = up && down;
		LOG(1, "[RebellionIII] music menu: title slot %s, display %s, up/down %s\n",
			g_titleSlot ? "ok" : "NO", display ? "ok" : "NO", g_menuHooks ? "ok" : "NO");
	}

	const BgmReplaceableTrack* BaseTrack()
	{
		for (const BgmReplaceableTrack& t : BgmReplacementManager::GetInstance().GetTracks())
			if (_stricmp(t.fileName.c_str(), kBaseFile) == 0)
				return &t;
		return nullptr;
	}

	// The .pac lives next to the user's own replacements, under its own folder, keeping
	// Rebellion II's file name (the game finds a song by its cue, which is that base name).
	void Make()
	{
		const BgmReplaceableTrack* base = BaseTrack();
		if (!base || base->originalDir.empty())
		{
			LOG(1, "[RebellionIII] Rebellion II is not installed; Rebellion III is not offered\n");
			g_prepare = 3;
			return;
		}
		std::string ogg;
		if (!LoadEmbeddedResource(L"Rebellion_III.ogg", ogg) || ogg.empty())
		{
			g_prepare = 3;
			return;
		}
		const std::string dir = base->originalDir + "/BBCFIM_Music/RebellionIII";
		const std::string pac = GamePath(dir + "/" + kBaseFile);
		const std::string marker = GamePath(dir + "/source_size.txt");
		g_relPath = std::string("BBCFIM_Music/RebellionIII/") + kBaseFile;

		// Made already, from this same Ogg.
		{
			std::ifstream in(marker);
			size_t size = 0;
			if (in >> size && size == ogg.size() && GetFileAttributesA(pac.c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				g_prepare = 2;
				return;
			}
		}
		const unsigned long long t0 = GetTickCount64();
		CreateDirectoryA(GamePath(base->originalDir + "/BBCFIM_Music").c_str(), nullptr);
		CreateDirectoryA(GamePath(dir).c_str(), nullptr);
		const std::string src = GamePath(dir + "/Rebellion_III.ogg");
		{
			std::ofstream out(src, std::ios::binary);
			out.write(ogg.data(), (std::streamsize)ogg.size());
		}
		std::string error;
		const bool ok = ConvertAudioToReplacementPac(src, 0.0f, GamePath(base->originalDir + "/" + kBaseFile), pac, &error);
		DeleteFileA(src.c_str());
		if (ok)
		{
			std::ofstream(marker) << ogg.size();
			g_prepare = 2;
		}
		else
		{
			g_prepare = 3;
		}
		LOG(1, "[RebellionIII] made %s in %llu ms%s%s\n", pac.c_str(), GetTickCount64() - t0,
			ok ? "" : " - FAILED: ", ok ? "" : error.c_str());
	}

	// Rebellion III's entry in the replacement catalogue (its volume is kept there too).
	int CatalogueIndex()
	{
		for (const BgmReplaceableTrack& t : BgmReplacementManager::GetInstance().GetTracks())
			if (t.baseName == "RebellionIII")
				return t.tableIndex;
		return -1;
	}

	void SetOverride(bool on)
	{
		BgmReplacementManager& replacements = BgmReplacementManager::GetInstance();
		// The user's own replacement of Rebellion III (Music replacement window) plays for it;
		// else the copy made at its own volume (the Jukebox's CD volume), else the file as made.
		const std::string replaced = replacements.RebellionIIIReplacementRelPath();
		const std::string copy = replacements.VolumeCopyRelNoExt(CatalogueIndex());
		const std::string path = !replaced.empty() ? replaced : !copy.empty() ? copy + ".pac" : g_relPath;
		const std::string now = replacements.OverrideOf(kBaseFile);
		// Every file of Rebellion III's lives in its folder; any other override is music sharing's.
		const std::string ours = "BBCFIM_Music/RebellionIII/";
		if (on && Ready() && !path.empty())
			replacements.SetOverride(kBaseFile, path);
		else if (!now.empty() && _strnicmp(now.c_str(), ours.c_str(), ours.size()) == 0)
			replacements.ClearOverride(kBaseFile);   // its own only (music sharing points this entry too)
	}
}

bool Ready() { return g_prepare == 2; }

std::string PlayRelPathNoExt()
{
	std::string path = BgmReplacementManager::GetInstance().RebellionIIIReplacementRelPath();
	if (path.empty())
	{
		const std::string copy = BgmReplacementManager::GetInstance().VolumeCopyRelNoExt(CatalogueIndex());
		return copy.empty() ? std::string(kRelPathNoExt) : copy;
	}
	const size_t dot = path.rfind('.');
	return dot == std::string::npos ? path : path.substr(0, dot);
}

void Prepare()
{
	int expected = 0;
	if (!BgmReplacementManager::GetInstance().IsInitialized() || !g_prepare.compare_exchange_strong(expected, 1))
		return;
	BackgroundIo::Post(Make);
}

bool Chosen() { return g_chosen; }

void SetChosen(bool chosen)
{
	if (g_chosen != chosen)
		LOG(1, "[RebellionIII] %s\n", chosen ? "chosen" : "no longer chosen");
	g_chosen = chosen;
}

void SetChosenByOpponent(bool chosen) { g_chosenByOpponent = chosen; }

void Tick()
{
	Prepare();
	InstallMenuHooks();
	ArmPortraitFrame();
	// The choice holds only while the menu's cursor is on Rebellion II itself.
	if (g_chosen && MusicCatalog::MenuReady() && MusicCatalog::RawSelectedId() != kBaseTrackId)
		SetChosen(false);
	// A replay of a III match: its file carries the mod's mark (WriteReplayMark).
	const bool replay = g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater;
	if (replay)
		g_chosenByOpponent = false;
	// Each character select is a new choice: without this, a III picked by one decider stayed
	// on after the room's next decider (an 8.9.x player, who never sends one) picked II. A 9.0
	// decider sends its choice again within a second.
	{
		static bool wasCss = false;
		const bool css = g_gameVals.pGameState && isOnCharacterSelectionScreen();
		if (css && !wasCss)
			g_chosenByOpponent = false;
		wasCss = css;
	}
	// RANDOM's coin flip. The cursor tells whether RANDOM is the choice while the menu is up;
	// the game has rolled by the versus screen (engine+0x1690 = the song id it will load).
	if (MusicCatalog::MenuReady() && g_gameVals.pGameState && isOnCharacterSelectionScreen())
	{
		g_randomPicked = MusicCatalog::RawSelectedId() == 0x100;
		g_randomDecided = false;
		g_randomIII = false;
	}
	if (g_gameVals.pGameState && *g_gameVals.pGameState == GameState_MainMenu)
		g_randomPicked = g_randomDecided = g_randomIII = false;
	{
		static bool wasVersus = false;
		const bool versus = g_gameVals.pGameState && isOnVersusScreen();
		if (versus && !wasVersus)
			g_randomDecided = false;   // each versus screen is a new roll (a rematch re-rolls too)
		wasVersus = versus;
		if (versus && g_randomPicked && !g_randomDecided && Ready())
		{
			int rolled = -1;
			__try { rolled = *(const int*)Va(0x00C903B0 + 0x1690) & ~0x300; }
			__except (EXCEPTION_EXECUTE_HANDLER) { rolled = -1; }
			if (rolled >= 0)
			{
				g_randomDecided = true;
				g_randomIII = rolled == kBaseTrackId && (std::rand() & 1) != 0;
				LOG(1, "[RebellionIII] RANDOM rolled song %d%s\n", rolled,
					rolled == kBaseTrackId ? (g_randomIII ? ": coin flip says Rebellion III" : ": coin flip says Rebellion II") : "");
			}
		}
	}

	// Online, the side that decides the song decides for everyone; its mod tells the others
	// and the rest follow what it said. Which side that is comes from the game's own test
	// (FUN_0060B450: the side-0 seat in a lobby room, otherwise the host - not necessarily P1),
	// the one that lets only that side's character select move the music cursor.
	RoomManager* room = g_interfaces.pRoomManager;
	const bool online = OnlineNow();
	bool iChoose = !online;
	if (online && !room->IsThisPlayerSpectator())
	{
		iChoose = GameSaysThisSideDecides();
		static int logged = -1;
		if (logged != (int)iChoose)
		{
			logged = (int)iChoose;
			LOG(1, "[RebellionIII] online: this side %s the song (seat %d)\n",
				iChoose ? "decides" : "does not decide", room->GetThisPlayerMatchPlayerIndex());
		}
	}
	if (!online)
		g_chosenByOpponent = false;
	if (online && iChoose)
	{
		static bool sent = false;
		static unsigned long long lastSend = 0;
		const unsigned long long now = GetTickCount64();
		// On a change, and once a second meanwhile (someone joining, a packet lost).
		const bool mine = g_chosen || g_randomIII;
		if (sent != mine || now - lastSend > 1000)
		{
			unsigned char value = mine ? 1 : 0;
			Packet packet = Packet::Tagged(TaggedTag_SongVariant, &value, 1, room->GetThisPlayerMatchPlayerIndex());
			room->SendPacketToSameMatchIMPlayersWithFeature(&packet, ModFeature_SongVariant);
			sent = mine;
			lastSend = now;
		}
	}
	// A replay plays III when the file says its match did (see WriteReplayMark).
	const bool effective = replay ? ReadReplayMark()
		: iChoose ? (g_chosen || g_randomIII) : g_chosenByOpponent;
	g_effective = effective;
	SetOverride(effective);
	if (!replay)
	{
		if (g_gameVals.pGameState && isOnCharacterSelectionScreen())
			g_matchIII = false;
		else if (g_gameVals.pGameState && isInMatch())
			g_matchIII = effective;
		WriteReplayMark(g_matchIII);
	}
	else
	{
		static int loggedMark = -1;
		if (loggedMark != (int)effective)
		{
			loggedMark = (int)effective;
			LOG(1, "[RebellionIII] replay theater: replay %s Rebellion III\n", effective ? "marked" : "not marked");
		}
	}

	// Once per match: what the game really loaded for the song (DEBUG.txt), so a report can
	// tell Rebellion III from Rebellion II and from a user's replacement.
	static bool logged = false;
	if (!g_gameVals.pGameState || !isInMatch())
	{
		logged = false;
	}
	else if (!logged)
	{
		const int frames = MusicManager::GameSlotDurationFrames();
		if (frames > 0)
		{
			logged = true;
			LOG(1, "[RebellionIII] match song loaded by the game: %d:%02d long (III: %s)\n",
				frames / 3600, (frames / 60) % 60, effective ? "yes" : "no");
		}
	}
}

bool Effective() { return g_effective; }

bool OnlineNow()
{
	RoomManager* room = g_interfaces.pRoomManager;
	if (!room || !room->IsRoomFunctional())
		return false;
	if (!g_gameVals.pGameMode)
		return true;
	switch (*g_gameVals.pGameMode)
	{
	case GameMode_Arcade: case GameMode_Story: case GameMode_Versus: case GameMode_Training:
	case GameMode_Tutorial: case GameMode_Challenge: case GameMode_ReplayTheater: case GameMode_Abyss:
		return false;
	default:
		return true;
	}
}

bool ThisSideDecides() { return OnlineNow() ? GameSaysThisSideDecides() : true; }

const std::vector<unsigned char>* PortraitHip()
{
	static std::once_flag once;
	static const std::vector<unsigned char>* hip = nullptr;
	std::call_once(once, [] { hip = BuildPortraitHip(); });
	return hip;
}

void DrawOverGamePanel()
{
	// Only when the game's own portrait could not be used (InstallPortraitPatch).
	if (g_portraitPatched || !g_effective || !g_menuHooks || !g_gameVals.musicSelect_X || !g_gameVals.pGameState || !isOnCharacterSelectionScreen())
		return;
	// Only while the music menu is up: the deciding side's character select mode is 3 (music).
	__try
	{
		const int side = *(const int*)Va(0x00C903B0 + 0x1688);
		const int mode = *(const int*)Va(0x0123EF70 + 0xAA8 + side * 4);
		if (side < 0 || side > 1 || mode != 3)
			return;
	}
	__except (EXCEPTION_EXECUTE_HANDLER) { return; }
	const int* L = g_gameVals.musicSelect_X;
	if (L[1] != 1 || !IsRagnaRow(L, L[0]))
		return;
	const int i = MusicCatalog::FindById(kTrackId);
	int w = 0, h = 0;
	const ImTextureID tex = MusicCatalog::Picture(i, &w, &h);
	if (!tex)
		return;
	// The game's panel: 512x256 centred at (960, 394) on a 1080p screen, scaled with it. Only
	// its top 172 px: below that the title bar ("BGM SELECT") is drawn over the panel.
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float s = display.y / 1080.0f;
	const float cx = display.x * 0.5f, top = (394.0f - 128.0f) * s;
	const float visible = 172.0f / 256.0f;
	ImGui::GetBackgroundDrawList()->AddImage(ImTextureRef(tex), ImVec2(cx - 256.0f * s, top),
		ImVec2(cx + 256.0f * s, top + 256.0f * s * visible), ImVec2(0, 0), ImVec2(1, visible));
}
}
