#include "CssCdArt.h"

#include "Audio/CdArt.h"
#include "Audio/JukeboxLibrary.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicShare.h"
#include "Audio/RebellionIII.h"
#include "Core/logger.h"
#include "Game/gamestates.h"
#include "Core/interfaces.h"
#include "Network/TestLink.h"

#include <Windows.h>
#include <d3d9.h>

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// How the game draws the music panel (docs/Decompilation/MusicSelect.md, E): the panel's
// background picture is set by callback 0x286E (FUN_00601040) from the song's artType, read
// through FUN_00608AC0(slot) - which only the panel's four callbacks call. artType 2 means
// "chara_bgm_cmn.hip, white, no crest, no portrait": a flat picture with the game's frame
// (chara_bgm_waku) drawn over it, exactly what a composed CD picture is.
//
// So a song whose CD has a picture of its own is given artType 2 while it is on show, and the
// texture behind chara_bgm_cmn.hip (its own AADX_CStaticTextureList: one 512x256 DEFAULT
// texture at list+0x18) gets the picture's pixels (UpdateTexture from a SYSTEMMEM copy). When
// a song without one is shown, the image's own pixels (decoded from its HIP) go back. The
// game then flips, slides, fades and layers it like any vanilla CD.
namespace CssCdArt
{
namespace
{
	constexpr int kW = 512, kH = 256;
	constexpr int kFlatArtType = 2;   // chara_bgm_cmn.hip, white, no crest or portrait
	constexpr int kSlots = 0x80;      // the song table 0x95ADE0

	uintptr_t g_base = 0;
	uintptr_t Va(uintptr_t va)
	{
		if (!g_base) g_base = (uintptr_t)GetModuleHandleA(nullptr);
		return g_base + (va - 0x400000);
	}

	struct Record { int id; const char* title; int artType, charA, charB; };
	const Record* Table() { return (const Record*)Va(0x95ADE0); }

	bool g_patched = false;

	// ---- Pictures ------------------------------------------------------------------------------
	struct Pic { std::string source; std::shared_ptr<std::atomic<int>> state; std::shared_ptr<std::vector<unsigned int>> px; };   // 0 making, 1 made, 2 failed
	std::map<std::string, Pic> g_pics;   // CD key -> its picture at the panel's size

	std::vector<unsigned int> Upscale(const std::vector<unsigned int>& src, int w, int h)
	{
		std::vector<unsigned int> out((size_t)kW * kH);
		for (int y = 0; y < kH; ++y)
			for (int x = 0; x < kW; ++x)
			{
				// Bilinear, per channel.
				const float fx = (x + 0.5f) * w / kW - 0.5f, fy = (y + 0.5f) * h / kH - 0.5f;
				const int x0 = (std::max)(0, (int)fx), y0 = (std::max)(0, (int)fy);
				const int x1 = (std::min)(w - 1, x0 + 1), y1 = (std::min)(h - 1, y0 + 1);
				const float ax = (std::max)(0.0f, fx - x0), ay = (std::max)(0.0f, fy - y0);
				const unsigned int p00 = src[y0 * w + x0], p01 = src[y0 * w + x1], p10 = src[y1 * w + x0], p11 = src[y1 * w + x1];
				unsigned int r = 0;
				for (int c = 0; c < 32; c += 8)
				{
					const float v = ((p00 >> c) & 0xFF) * (1 - ax) * (1 - ay) + ((p01 >> c) & 0xFF) * ax * (1 - ay)
						+ ((p10 >> c) & 0xFF) * (1 - ax) * ay + ((p11 >> c) & 0xFF) * ax * ay;
					r |= (unsigned int)(v + 0.5f) << c;
				}
				out[(size_t)y * kW + x] = r;
			}
		return out;
	}

	// The picture this side shows for that CD now (null: the game's own, or not made yet).
	const std::vector<unsigned int>* PictureFor(const std::string& key)
	{
		if (key.empty()) return nullptr;
		const int party = MusicShare::PartyArtState(key);
		if (party == 1) return nullptr;   // listening along: the owner has none of its own for it
		std::string source;
		CdArt::Design design;
		std::vector<unsigned int> shared;
		if (party == 2)
		{
			if (!MusicShare::PartyArtPixels(key, shared, &source)) return nullptr;
			source = "party:" + source;
		}
		else
		{
			if (!JukeboxLibrary::IsInitialized() || !JukeboxLibrary::HasArt(key) || !JukeboxLibrary::ArtOf(key, design)) return nullptr;
			source = "own:" + design.Serialize();
		}
		Pic& pic = g_pics[key];
		if (pic.source != source || !pic.state)
		{
			pic.source = source;
			pic.state = std::make_shared<std::atomic<int>>(0);
			pic.px = std::make_shared<std::vector<unsigned int>>();
			if (party == 2)
			{
				*pic.px = Upscale(shared, MusicCatalog::kShareArtW, MusicCatalog::kShareArtH);
				*pic.state = 1;
			}
			else
			{
				auto state = pic.state;
				auto px = pic.px;
				try
				{
					std::thread([design, state, px]() {
						int w = 0, h = 0;
						std::vector<unsigned int> out;
						const bool ok = CdArt::ComposeFull(design, out, &w, &h) && w > 0 && h > 0 && out.size() == (size_t)w * h;
						if (ok) *px = (w == kW && h == kH) ? std::move(out) : Upscale(out, w, h);
						*state = ok ? 1 : 2;
					}).detach();
				}
				catch (...) { *pic.state = 2; }
			}
		}
		return *pic.state == 1 ? pic.px.get() : nullptr;
	}

	// The Jukebox CD of a song-table slot ("" for none, AUTO, RANDOM...).
	int SlotId(int slot)
	{
		__try { return Table()[slot].id; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}

	std::string KeyOfSlot(int slot)
	{
		if (slot < 0 || slot >= kSlots || !JukeboxLibrary::IsInitialized()) return "";
		int id = SlotId(slot);
		if (slot == 97) id = RebellionIII::kTrackId;   // III's record (RebellionIII.cpp kDisplaySlot)
		const int i = MusicCatalog::FindById(id);
		if (i < 0) return "";
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
			if (!cd.mine && !cd.shared && cd.catalogIndex == i)
				return cd.key.rfind("ost:", 0) == 0 ? cd.key : std::string();
		return "";
	}

	// ---- The texture behind chara_bgm_cmn.hip --------------------------------------------------
	unsigned char* g_list = nullptr;
	IDirect3DTexture9* g_tex = nullptr;          // the list's texture (the game's; never released here)
	IDirect3DTexture9* g_staging = nullptr;      // ours, SYSTEMMEM
	std::vector<unsigned int> g_original;        // the image's own pixels
	std::string g_shown;                         // the CD whose picture the texture holds ("" = its own)

	bool LookupList(unsigned char*& list, IDirect3DTexture9*& tex, const unsigned char*& hip)
	{
		typedef char(__fastcall* LookupFn)(void* self, void* edx, const char* name, DWORD* handle, DWORD* frame, DWORD*, DWORD*);
		__try
		{
			DWORD handle = 0, frame = 0;
			if (!((LookupFn)Va(0x643EA0))((void*)Va(0x12F1ED0), nullptr, "chara_bgm_cmn.hip", &handle, &frame, nullptr, nullptr) || frame != 0)
				return false;
			const DWORD* registry = (const DWORD*)Va(0xA23674);   // { array, capacity, count }
			if (handle >= registry[2]) return false;
			list = ((unsigned char**)registry[0])[handle];
			// AADX_CStaticTextureList (vtable 0x898CBC), one frame, 512x256.
			if (!list || *(uintptr_t*)list != Va(0x898CBC) || *(int*)(list + 0x0C) != 1 || *(int*)(list + 0x1C) != kW || *(int*)(list + 0x20) != kH)
				return false;
			const unsigned char* f = (*(unsigned char***)(list + 4))[0];
			if (!f || *(uintptr_t*)f != Va(0x8994C0)) return false;
			hip = *(const unsigned char**)(f + 4);
			tex = *(IDirect3DTexture9**)(list + 0x18);
			return tex != nullptr;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// The image's own pixels, from its HIP: "HIP\0", 0x125, size, 0, w, h, 0x110 (BGRA runs
	// {b,g,r,a,count}), 0.
	bool DecodeHip(const unsigned char* hip, unsigned int* out, size_t count)
	{
		__try
		{
			const DWORD* h = (const DWORD*)hip;
			if (h[0] != 0x00504948 || h[4] != (DWORD)kW || h[5] != (DWORD)kH || h[6] != 0x110) return false;
			const unsigned char* p = hip + 0x20;
			const unsigned char* end = hip + h[2];
			size_t at = 0;
			while (at < count && p + 5 <= end)
			{
				const unsigned int px = p[0] | p[1] << 8 | p[2] << 16 | (unsigned int)p[3] << 24;
				for (int k = 0; k < p[4] && at < count; ++k) out[at++] = px;
				p += 5;
			}
			return at == count;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	bool FindTexture()
	{
		unsigned char* list = nullptr;
		IDirect3DTexture9* tex = nullptr;
		const unsigned char* hip = nullptr;
		if (!LookupList(list, tex, hip)) return false;
		if (list == g_list && tex == g_tex) return true;
		// A new list, or the same one after a device reset (a new texture, its own pixels again).
		g_list = nullptr; g_tex = nullptr; g_shown.clear();
		D3DSURFACE_DESC d = {};
		if (FAILED(tex->GetLevelDesc(0, &d)) || d.Width != kW || d.Height != kH || d.Format != D3DFMT_A8R8G8B8 || tex->GetLevelCount() != 1)
		{
			LOG(1, "[CssCdArt] chara_bgm_cmn's texture is not 512x256 A8R8G8B8 (%ux%u fmt %d, %u levels): left alone\n", d.Width, d.Height, (int)d.Format, tex->GetLevelCount());
			return false;
		}
		std::vector<unsigned int> original((size_t)kW * kH);
		if (!DecodeHip(hip, original.data(), original.size()))
		{
			LOG(1, "[CssCdArt] chara_bgm_cmn's HIP could not be read: left alone\n");
			return false;
		}
		if (!g_staging)
		{
			IDirect3DDevice9* device = nullptr;
			if (FAILED(tex->GetDevice(&device)) || !device) return false;
			const HRESULT hr = device->CreateTexture(kW, kH, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_staging, nullptr);
			device->Release();
			if (FAILED(hr)) { g_staging = nullptr; return false; }
		}
		g_original = std::move(original);
		g_list = list;
		g_tex = tex;
		LOG(1, "[CssCdArt] the music panel's flat picture found (list %p, texture %p)\n", list, tex);
		return true;
	}

	bool Upload(const std::vector<unsigned int>& px)
	{
		D3DLOCKED_RECT r = {};
		if (!g_staging || !g_tex || FAILED(g_staging->LockRect(0, &r, nullptr, 0))) return false;
		for (int y = 0; y < kH; ++y)
			memcpy((unsigned char*)r.pBits + (size_t)y * r.Pitch, px.data() + (size_t)y * kW, kW * 4);
		g_staging->UnlockRect(0);
		IDirect3DDevice9* device = nullptr;
		if (FAILED(g_tex->GetDevice(&device)) || !device) return false;
		const HRESULT hr = device->UpdateTexture(g_staging, g_tex);
		device->Release();
		return SUCCEEDED(hr);
	}

	// Puts that CD's picture (or, for "", the image's own) into the texture. False: it is not.
	bool Show(const std::string& key, const std::vector<unsigned int>* px)
	{
		if (!FindTexture()) return false;
		if (g_shown == key) return true;
		if (!Upload(key.empty() ? g_original : *px)) return false;
		g_shown = key;
		LOG(1, "[CssCdArt] music panel: %s\n", key.empty() ? "the game's own flat picture back" : key.c_str());
		return true;
	}

	// ---- The artType read ------------------------------------------------------------------------
	// The four panel callbacks ask for the shown slot's artType; the answer is decided once per
	// slot shown (they must all agree), and the texture is filled before the game draws it.
	// The artTypes FUN_00601040 draws with chara_bgm_cmn.hip (Fatal Judge, Pandora, SHINSOU,
	// Stardust, Bang, Omae, HAKAISHIN).
	bool UsesFlatImage(int artType)
	{
		return artType == 2 || (artType >= 8 && artType <= 0xC) || artType == 0x12;
	}

	int g_decidedSlot = -1;
	bool g_decidedFlat = false;

	int __cdecl Mod_ArtType(int slot)
	{
		const int original = (slot >= 0 && slot < kSlots) ? Table()[slot].artType : 0;
		if (slot != g_decidedSlot)
		{
			g_decidedSlot = slot;
			const std::string key = KeyOfSlot(slot);
			const std::vector<unsigned int>* px = PictureFor(key);
			g_decidedFlat = px && Show(key, px);
			if (!g_decidedFlat && UsesFlatImage(original))
				Show("", nullptr);   // a vanilla song on the same image: its own pixels
		}
		return g_decidedFlat ? kFlatArtType : original;
	}

	void Install()
	{
		if (g_patched) return;
		unsigned char* site = (unsigned char*)Va(0x608AC0);
		const unsigned char expected[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8D, 0x04, 0x80, 0x8B, 0x04, 0x85 };
		bool match = false;
		__try { match = memcmp(site, expected, sizeof(expected)) == 0 && *(uintptr_t*)(site + 12) == Va(0x95ADE8); }
		__except (EXCEPTION_EXECUTE_HANDLER) { match = false; }
		DWORD old = 0;
		if (!match || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old))
		{
			LOG(1, "[CssCdArt] the panel's artType read differs: CD pictures stay the game's\n");
			g_patched = true;   // (tried)
			return;
		}
		site[0] = 0xE9;
		*(int*)(site + 1) = (int)((uintptr_t)&Mod_ArtType - ((uintptr_t)site + 5));
		VirtualProtect(site, 5, old, &old);
		FlushInstructionCache(GetCurrentProcess(), site, 5);
		g_patched = true;
		LOG(1, "[CssCdArt] the music panel draws CDs' own pictures\n");
	}

	// ---- Titles ----------------------------------------------------------------------------------
	// The panel's title is the game's own text too (FUN_00601F90 reads table[slot].title), so a
	// game song renamed in the Jukebox gets its name there the way Rebellion III does: the
	// record's title pointer points at the new name while it has one. The game keeps that
	// pointer (panel +0xCDC) until another song is shown, so every name made stays alive.
	// The title font (chsele_font.hip, FUN_00608BA0) has A-Z, a-z, 0-9, space, '-' and '|',
	// plus '&' on '$' and '!' on '%'; anything else would draw as "A", so it is left out
	// (accented letters lose the accent).
	constexpr size_t kTitleMax = 32;   // "OMAE NO TETTUI NI KUGI WO UTE" (29) is the longest the game has

	std::string PanelTitle(const std::string& utf8)
	{
		static const char* const kLatin1 =   // U+00C0..U+00FF without their accents ('\0' = left out)
			"AAAAAAACEEEEIIII" "DNOOOOO\0OUUUUY\0s" "aaaaaaaceeeeiiii" "dnooooo\0ouuuuy\0y";
		std::string out;
		for (size_t i = 0; i < utf8.size();)
		{
			unsigned int cp = (unsigned char)utf8[i];
			size_t len = cp < 0x80 ? 1 : (cp >> 5) == 6 ? 2 : (cp >> 4) == 14 ? 3 : (cp >> 3) == 30 ? 4 : 1;
			if (len == 2 && i + 1 < utf8.size())
				cp = ((cp & 0x1F) << 6) | ((unsigned char)utf8[i + 1] & 0x3F);
			i += len;
			char c = 0;
			if (cp < 0x80)
			{
				if (isalnum((int)cp) || cp == '-' || cp == '|') c = (char)cp;
				else if (cp == ' ' || cp == '_' || cp == '\t') c = ' ';
				else if (cp == '&') c = '$';
				else if (cp == '!') c = '%';
			}
			else if (len == 2 && cp >= 0xC0 && cp <= 0xFF)
				c = kLatin1[cp - 0xC0];
			if (!c || (c == ' ' && (out.empty() || out.back() == ' '))) continue;
			out += c;
		}
		while (!out.empty() && out.back() == ' ') out.pop_back();
		if (out.size() > kTitleMax)
		{
			out.resize(kTitleMax);
			while (!out.empty() && out.back() == ' ') out.pop_back();
		}
		return out;
	}

	std::map<int, const char*> g_gameTitles;   // slot -> the game's own title, for slots renamed
	int g_titlesRevision = -1;

	bool ReadRecord(int slot, int& id, const char*& title)
	{
		__try { id = Table()[slot].id; title = Table()[slot].title; return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	void SetTitle(int slot, const char* title)
	{
		Record* r = (Record*)Table() + slot;
		DWORD old = 0;
		if (!VirtualProtect(&r->title, sizeof(r->title), PAGE_READWRITE, &old)) return;
		__try { r->title = title; }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
		VirtualProtect(&r->title, sizeof(r->title), old, &old);
	}

	void ApplyTitles()
	{
		if (!JukeboxLibrary::IsInitialized()) return;
		// Again when the CDs change, and once Rebellion III's record is in slot 97 (RebellionIII.cpp)
		int id97 = 0;
		const char* title97 = nullptr;
		const int revision = JukeboxLibrary::CdsRevision() * 2 + (ReadRecord(97, id97, title97) && title97 ? 1 : 0);
		if (revision == g_titlesRevision) return;
		g_titlesRevision = revision;
		static std::map<std::string, std::unique_ptr<std::string>> s_names;   // never freed (see above)
		int renamed = 0;
		for (int slot = 0; slot < kSlots; ++slot)
		{
			const char* current = nullptr;
			int id = -1;
			if (!ReadRecord(slot, id, current) || !current || id == 0x100 || id == 0x200) continue;   // empty, RANDOM, AUTO
			const std::string key = KeyOfSlot(slot);
			const JukeboxLibrary::Cd* cd = key.empty() || !JukeboxLibrary::HasCustomTitle(key) ? nullptr : JukeboxLibrary::FindCd(key);
			const std::string name = cd ? PanelTitle(cd->title) : std::string();
			const auto had = g_gameTitles.find(slot);
			if (name.empty())
			{
				if (had != g_gameTitles.end())
				{
					SetTitle(slot, had->second);
					g_gameTitles.erase(had);
				}
				continue;
			}
			std::unique_ptr<std::string>& kept = s_names[name];
			if (!kept) kept.reset(new std::string(name));
			if (had == g_gameTitles.end()) g_gameTitles[slot] = current;
			if (current != kept->c_str())
			{
				SetTitle(slot, kept->c_str());
				int idNow = 0;
				const char* now = nullptr;
				ReadRecord(slot, idNow, now);
				LOG(1, "[CssCdArt] music panel: slot %d (%s) titled \"%s\"%s\n", slot, key.c_str(), kept->c_str(), now == kept->c_str() ? "" : " - the write did not hold");
			}
			++renamed;
		}
		LOG(1, "[CssCdArt] music panel titles: %d song(s) renamed in the Jukebox\n", renamed);
	}

	// A device reset rebuilds the texture with the image's own pixels (a new texture).
	bool TextureReplaced()
	{
		__try { return *(IDirect3DTexture9**)(g_list + 0x18) != g_tex; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return true; }
	}
}

void Tick()
{
	Install();
	ApplyTitles();   // before the panel first draws (the game keeps the title it drew)
	if (!g_gameVals.pGameState || !isOnCharacterSelectionScreen() || !MusicCatalog::MenuReady())
	{
		// Decided again on the next character select. The list may be rebuilt by then or be the
		// same one: what its texture holds is not known, so the next picture is uploaded anyway.
		g_decidedSlot = -1;
		if (g_tex) g_shown = "?";
		return;
	}
	if (g_tex && TextureReplaced())
	{
		g_list = nullptr; g_tex = nullptr; g_shown.clear(); g_decidedSlot = -1;
	}
	// The pictures made ahead, so the first look at a song already has it.
	static int s_frame = 0;
	if (++s_frame % 30 == 0 && JukeboxLibrary::IsInitialized())
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
			if (!cd.mine && !cd.shared && cd.catalogIndex >= 0 && cd.key.rfind("ost:", 0) == 0)
				PictureFor(cd.key);
}
}
