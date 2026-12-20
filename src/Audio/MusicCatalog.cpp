#include "MusicCatalog.h"

#include "Audio/BgmReplacementManager.h"
#include "Audio/MusicManager.h"
#include "Audio/RebellionIII.h"
#include "Core/BackgroundIo.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/GameArchive.h"
#include "Overlay/Widget/LabUi.h"
#include "Palette/PaletteThumbnails.h"

#include "stb_image.h"
#include <Windows.h>
#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

#include <algorithm>
#include <cmath>
#include <cstring>
#include <atomic>
#include <map>
#include <set>
#include <mutex>

namespace MusicCatalog
{
namespace
{
	const Track kTracks[] = {
		{ 69, 0, 0, 512, "Auto", "auto", -1, -1, Unlock_Always, false, "" },
		{ 70, 1, 0, 256, "Random", "random", -1, -1, Unlock_Always, false, "" },
		{ 0, 2, 0, 112, "Rebellion", "base", 0, -1, Unlock_Shop, true, "900_btl_rg_old.pac" },
		{ 0, 2, 1, 0, "Rebellion II", "base", 0, -1, Unlock_Always, false, "000_btl_rg.pac" },
		// Mod-only: Rebellion II to the game, the Strive version to the mod (Audio/RebellionIII.h).
		{ 0, 2, 1, RebellionIII::kTrackId, "Rebellion III", "r3", 0, -1, Unlock_Always, false, "000_btl_rg.pac" },
		{ 1, 3, 0, 113, "Lust SIN", "base", 1, -1, Unlock_Shop, true, "901_btl_jn_old.pac" },
		{ 1, 3, 1, 1, "Lust SIN II", "base", 1, -1, Unlock_Always, false, "001_btl_jn.pac" },
		{ 2, 4, 0, 114, "Bullet Dance", "base", 2, -1, Unlock_Shop, true, "902_btl_no_old.pac" },
		{ 2, 4, 1, 2, "Bullet Dance II", "base", 2, -1, Unlock_Always, false, "002_btl_no.pac" },
		{ 3, 5, 0, 115, "Queen of rose", "base", 3, -1, Unlock_Shop, true, "903_btl_rc_old.pac" },
		{ 3, 5, 1, 3, "Queen of rose II", "base", 3, -1, Unlock_Always, false, "003_btl_rc.pac" },
		{ 4, 6, 0, 116, "Catus Carnival", "base", 4, -1, Unlock_Shop, true, "904_btl_tk_old.pac" },
		{ 4, 6, 1, 4, "Catus Carnival II", "base", 4, -1, Unlock_Always, false, "004_btl_tk.pac" },
		{ 5, 7, 0, 117, "MOTOR HEAD", "base", 5, -1, Unlock_Shop, true, "905_btl_tg_old.pac" },
		{ 5, 7, 1, 5, "MOTOR HEAD II", "base", 5, -1, Unlock_Always, false, "005_btl_tg.pac" },
		{ 6, 8, 0, 118, "Oriental Flower", "base", 6, -1, Unlock_Shop, true, "906_btl_lc_old.pac" },
		{ 6, 8, 1, 6, "Oriental Flower II", "base", 6, -1, Unlock_Always, false, "006_btl_lc.pac" },
		{ 7, 9, 0, 119, "Thin RED Line", "base", 7, -1, Unlock_Shop, true, "907_btl_ar_old.pac" },
		{ 7, 9, 1, 7, "Thin RED Line II", "base", 7, -1, Unlock_Always, false, "007_btl_ar.pac" },
		{ 8, 10, 0, 120, "REPPUU", "base", 8, -1, Unlock_Shop, true, "908_btl_bn_old.pac" },
		{ 8, 10, 1, 8, "REPPUU II", "base", 8, -1, Unlock_Always, false, "008_btl_bn.pac" },
		{ 9, 11, 0, 121, "Marionette Purple", "base", 9, -1, Unlock_Shop, true, "909_btl_ca_old.pac" },
		{ 9, 11, 1, 9, "Marionette Purple II", "base", 9, -1, Unlock_Always, false, "009_btl_ca.pac" },
		{ 10, 12, 0, 122, "SUSANOOH", "base", 10, -1, Unlock_Shop, true, "910_btl_ha_old.pac" },
		{ 10, 12, 1, 10, "SUSANOOH II", "base", 10, -1, Unlock_Always, false, "010_btl_ha.pac" },
		{ 11, 13, 1, 11, "Awakening The Chaos II", "base", 11, -1, Unlock_Always, false, "011_btl_ny.pac" },
		{ 12, 14, 0, 124, "Condemnation Wings", "base", 12, -1, Unlock_Shop, true, "912_btl_tb_old.pac" },
		{ 12, 14, 1, 12, "Condemnation Wings II", "base", 12, -1, Unlock_Always, false, "012_btl_tb.pac" },
		{ 13, 15, 0, 125, "Gluttony Fang", "base", 13, -1, Unlock_Shop, true, "913_btl_hz_old.pac" },
		{ 13, 15, 1, 13, "Gluttony Fang II", "base", 13, -1, Unlock_Always, false, "013_btl_hz.pac" },
		{ 14, 16, 0, 126, "Sword of Doom", "base", 14, -1, Unlock_Shop, true, "914_btl_mu_old.pac" },
		{ 14, 16, 1, 14, "Sword of Doom II", "base", 14, -1, Unlock_Always, false, "014_btl_mu.pac" },
		{ 15, 17, 0, 127, "Alexandrite", "base", 15, -1, Unlock_Shop, true, "915_btl_mk_old.pac" },
		{ 15, 17, 1, 15, "Alexandrite-II-", "base", 15, -1, Unlock_Always, false, "015_btl_mk.pac" },
		{ 16, 18, 0, 128, "Howling Moon", "base", 16, -1, Unlock_Shop, true, "916_btl_vh_old.pac" },
		{ 16, 18, 1, 16, "Howling Moon II", "base", 16, -1, Unlock_Always, false, "016_btl_vh.pac" },
		{ 17, 19, 0, 129, "Active Angel", "base", 17, -1, Unlock_Shop, true, "917_btl_pt_old.pac" },
		{ 17, 19, 1, 17, "Active Angel II", "base", 17, -1, Unlock_Always, false, "017_btl_pt.pac" },
		{ 18, 20, 0, 130, "Plastic Night", "base", 18, -1, Unlock_Shop, true, "918_btl_rl_old.pac" },
		{ 18, 20, 1, 18, "Plastic　Night II", "base", 18, -1, Unlock_Always, false, "018_btl_rl.pac" },
		{ 19, 21, 0, 19, "Justice Sword", "base", 19, -1, Unlock_Always, false, "019_btl_iz.pac" },
		{ 20, 22, 0, 20, "BUSIN", "base", 20, -1, Unlock_Always, false, "020_btl_am.pac" },
		{ 21, 23, 0, 21, "Spirit of Fire", "base", 21, -1, Unlock_Always, false, "021_btl_bl.pac" },
		{ 22, 24, 0, 22, "The Tyrant", "base", 22, -1, Unlock_Always, false, "022_btl_az.pac" },
		{ 23, 25, 0, 23, "Black aggression", "base", 23, -1, Unlock_Always, false, "023_btl_kg.pac" },
		{ 24, 26, 0, 24, "Science Fiction", "base", 24, -1, Unlock_Always, false, "024_btl_kk.pac" },
		{ 25, 27, 0, 25, "Silent Scream", "base", 25, -1, Unlock_Always, false, "025_btl_tm.pac" },
		{ 26, 28, 0, 26, "Crystal Forest", "base", 26, -1, Unlock_Always, false, "026_btl_ce.pac" },
		{ 27, 29, 0, 27, "Awakening the Chaos", "base", 27, -1, Unlock_Always, false, "027_btl_rm.pac" },
		{ 28, 30, 0, 28, "in the shadows", "base", 28, -1, Unlock_Always, false, "028_btl_hb.pac" },
		{ 29, 31, 0, 29, "Walpurgisnacht", "base", 29, -1, Unlock_Character, false, "029_btl_ph.pac" },
		{ 30, 32, 0, 30, "Jaeger", "base", 30, -1, Unlock_Always, false, "030_btl_nt.pac" },
		{ 31, 33, 0, 31, "YOMOTSUHIRASAKA", "base", 31, -1, Unlock_Character, false, "031_btl_mi.pac" },
		{ 32, 34, 0, 32, "MUST DIE", "base", 32, -1, Unlock_Character, false, "032_btl_su.pac" },
		{ 33, 35, 0, 33, "conciliation", "base", 33, -1, Unlock_Character, false, "033_btl_es.pac" },
		{ 34, 36, 0, 34, "VARIABLE HEART", "base", 34, -1, Unlock_Character, false, "034_btl_ma.pac" },
		{ 35, 37, 0, 35, "STAND UNRIVALED", "base", 35, -1, Unlock_Character, false, "035_btl_jb.pac" },
		{ 36, 38, 0, 131, "Under Heaven Destruction", "duet", 0, 1, Unlock_Shop, true, "950_btl_rgvsjn_old.pac" },
		{ 36, 38, 1, 36, "Under Heaven Destruction II", "duet", 0, 1, Unlock_Always, false, "050_btl_rgvsjn.pac" },
		{ 37, 39, 0, 132, "Imperial Code", "duet", 2, 1, Unlock_Shop, true, "951_btl_novsjn_old.pac" },
		{ 37, 39, 1, 37, "Imperial Code II", "duet", 2, 1, Unlock_Always, false, "051_btl_novsjn.pac" },
		{ 38, 40, 0, 133, "White Requiem", "duet", 3, 0, Unlock_Shop, true, "952_btl_rcvsrg_old.pac" },
		{ 38, 40, 1, 38, "White Requiem II", "duet", 3, 0, Unlock_Always, false, "052_btl_rcvsrg.pac" },
		{ 39, 41, 0, 134, "Nightmare Fiction", "duet", 0, 13, Unlock_Shop, true, "953_btl_rgvshz_old.pac" },
		{ 39, 41, 1, 39, "Nightmare Fiction II", "duet", 0, 13, Unlock_Always, false, "053_btl_rgvshz.pac" },
		{ 40, 42, 0, 135, "Memory of Tears", "duet", 12, 2, Unlock_Shop, true, "954_btl_tbvsno_old.pac" },
		{ 40, 42, 1, 40, "Memory of Tears II", "duet", 12, 2, Unlock_Always, false, "054_btl_tbvsno.pac" },
		{ 41, 43, 0, 136, "Childish killer", "duet", 12, 1, Unlock_Shop, true, "955_btl_tbvsjn_old.pac" },
		{ 41, 43, 1, 41, "Childish killer II", "duet", 12, 1, Unlock_Always, false, "055_btl_tbvsjn.pac" },
		{ 42, 44, 0, 137, "Weak Executioner", "duet", 7, 6, Unlock_Shop, true, "956_btl_arvslc_old.pac" },
		{ 42, 44, 1, 42, "Weak Executioner II", "duet", 7, 6, Unlock_Always, false, "056_btl_arvslc.pac" },
		{ 43, 45, 0, 138, "X-matic", "duet", 18, 9, Unlock_Shop, true, "957_btl_rlvsca_old.pac" },
		{ 43, 45, 1, 43, "X-matic II", "duet", 18, 9, Unlock_Always, false, "057_btl_rlvsca.pac" },
		{ 44, 46, 0, 44, "Dissonance", "duet", 18, 16, Unlock_Always, false, "058_btl_rlvsvh.pac" },
		{ 45, 47, 0, 45, "in JUSTICE", "duet", 10, 19, Unlock_Always, false, "059_btl_havsiz.pac" },
		{ 46, 48, 0, 46, "Black & White", "duet", 0, 10, Unlock_Always, false, "060_btl_rgvsha.pac" },
		{ 47, 49, 0, 48, "Bloodline", "bloodline", -1, -1, Unlock_Always, false, "062_btl_rgvsmi.pac" },
		{ 48, 50, 0, 47, "Reincarnation", "ninefamily", -1, -1, Unlock_Always, false, "061_btl_phvsXXX.pac" },
		{ 49, 51, 0, 63, "END GAZER", "esvsphce", -1, -1, Unlock_Character, false, "094_btl_esvsXXX.pac" },
		{ 50, 52, 0, 49, "God of War", "duet", 10, 32, Unlock_Character, false, "063_btl_havssu.pac" },
		{ 56, 53, 0, 55, "sector7", "seven", -1, -1, Unlock_Always, false, "085_btl_seven.pac" },
		{ 57, 54, 0, 56, "SIX-HEROES", "sixheroes", -1, -1, Unlock_Always, false, "086_btl_sixheroes.pac" },
		{ 53, 55, 0, 141, "Blood Pain", "douchara", -1, -1, Unlock_Shop, true, "982_btl_douchara_old.pac" },
		{ 53, 55, 1, 52, "Blood Pain II", "douchara", -1, -1, Unlock_Always, false, "082_btl_douchara.pac" },
		{ 52, 56, 0, 140, "Black Onslaught", "bossrg", -1, -1, Unlock_Shop, true, "981_btl_bossrg_old.pac" },
		{ 52, 56, 1, 51, "Black Onslaught II", "bossrg", -1, -1, Unlock_Always, false, "081_btl_bossrg.pac" },
		{ 51, 57, 0, 139, "Endless Despair", "bosshz", -1, -1, Unlock_Shop, true, "980_btl_bosshz_old.pac" },
		{ 51, 57, 1, 50, "Endless Despair II", "bosshz", -1, -1, Unlock_Always, false, "080_btl_bosshz.pac" },
		{ 60, 58, 0, 59, "Fatal Judge", "cmn", -1, -1, Unlock_Always, false, "089_btl_boss.pac" },
		{ 62, 59, 0, 61, "THE WORLD END", "bossmi", -1, -1, Unlock_Progress, false, "091_btl_bossmi.pac" },
		{ 63, 60, 0, 62, "HAKAISHIN", "cmn", -1, -1, Unlock_Progress, false, "092_btl_bosssu.pac" },
		{ 61, 61, 0, 60, "THE HIGHLANDER", "highlander", -1, -1, Unlock_Always, false, "090_btl_highlander.pac" },
		{ 67, 62, 0, 57, "Bang! Bang! Bigbang!", "cmn", -1, -1, Unlock_Always, false, "087_btl_bangthem2.pac" },
		{ 68, 63, 0, 54, "OMAE NO TETTUI NI KUGI WO UTE", "cmn", -1, -1, Unlock_Always, false, "084_btl_bangthem_short.pac" },
		{ 64, 64, 0, 94, "Pandora tears", "cmn", -1, -1, Unlock_Always, false, "500_pandoratears.pac" },
		{ 65, 65, 0, 95, "SHINSOU", "cmn", -1, -1, Unlock_Always, false, "501_shinsou.pac" },
		{ 66, 66, 0, 96, "Stardust Memory", "cmn", -1, -1, Unlock_Always, false, "502_stardust_memory.pac" },
	};
	const int kCount = (int)(sizeof(kTracks) / sizeof(kTracks[0]));

	// FUN_00643670: the panel tint per character, in CharIndex order.
	const unsigned char kTint[36][3] = {
		{ 0xf6, 0x16, 0x16 }, { 0x61, 0xd9, 0xff }, { 0x9b, 0xf1, 0xe6 }, { 0xff, 0x61, 0xbe }, { 0xfe, 0xd9, 0x41 }, { 0xd0, 0x5b, 0x34 },
		{ 0xdf, 0x00, 0x53 }, { 0x81, 0x09, 0xbd }, { 0x67, 0xc2, 0x4d }, { 0x68, 0x59, 0xe4 }, { 0xd8, 0xf8, 0xff }, { 0x02, 0x85, 0xf2 },
		{ 0xfd, 0xf5, 0xb7 }, { 0x02, 0xe5, 0x18 }, { 0x9b, 0xda, 0xff }, { 0xed, 0x76, 0x1f }, { 0x3a, 0x6c, 0xaa }, { 0xff, 0xb9, 0xc5 },
		{ 0xff, 0x24, 0xf0 }, { 0xff, 0xef, 0xc4 }, { 0xdd, 0xb9, 0xec }, { 0xfc, 0xe9, 0x77 }, { 0x58, 0x4f, 0xcf }, { 0x60, 0x71, 0x85 },
		{ 0xc6, 0x00, 0x2b }, { 0x13, 0xd7, 0x2d }, { 0xff, 0x82, 0x64 }, { 0x34, 0x5d, 0x76 }, { 0x1d, 0x29, 0x7e }, { 0xb8, 0x09, 0x80 },
		{ 0x9d, 0x02, 0x0d }, { 0xb5, 0x61, 0xf0 }, { 0x00, 0xbc, 0x0d }, { 0x55, 0x61, 0xff }, { 0xff, 0x71, 0x5e }, { 0xe9, 0xe0, 0x7a },
	};

	// The character asset tags, in CharIndex order (file names: cmn_ch_a_<tag>, cmn_bl_c_<tag>).
	const char* const kTags[36] = { "rg", "jn", "no", "rc", "tk", "tg", "lc", "ar", "bn", "ca", "ha", "ny", "tb", "hz",
		"mu", "mk", "vh", "pt", "rl", "iz", "am", "bl", "az", "kg", "kk", "tm", "ce", "rm", "hb", "ph", "nt", "mi", "su",
		"es", "ma", "jb" };
	// Per-character offsets the panel script adds (FUN_00601780 portrait, FUN_00601330 crest).
	const short kPortraitOfs[36][2] = { {0,-40},{40,-55},{15,-60},{0,-120},{15,-165},{-55,40},{-65,-40},{100,-50},{5,-25},
		{-30,-175},{10,-25},{0,-25},{20,-25},{15,-5},{5,-25},{20,-60},{30,35},{50,-160},{90,0},{-30,-65},{0,-10},{60,-140},
		{50,35},{25,0},{65,-135},{5,-25},{-40,-125},{85,-115},{0,-35},{0,-20},{10,-35},{40,-65},{50,-30},{40,-120},{10,-40},{-10,-200} };
	const short kCrestOfs[36][2] = { {0,-20},{5,-20},{5,-20},{0,0},{0,-15},{0,-10},{-10,-10},{-5,-10},{0,0},{0,0},{0,-20},
		{0,-15},{0,-25},{0,-15},{0,-15},{0,-10},{0,-25},{0,0},{0,0},{-5,-20},{0,-10},{0,-15},{0,-10},{0,-5},{0,-15},{-5,-25},
		{0,-15},{0,0},{0,-10},{0,-10},{0,-30},{0,-5},{0,0},{0,0},{0,0},{0,0} };

	// The panel, as the character select's BGM panel script draws it (docs/Decompilation/
	// MusicSelect.md, "E. How the panel picture is drawn"): 512x256, every image at its own pixel size.
	const int kW = 512, kH = 256;
	using Image = GameArchive::Image;

	struct Rgba { float r, g, b, a; };
	Rgba Unpack(unsigned int p) { return { ((p >> 16) & 0xFF) / 255.0f, ((p >> 8) & 0xFF) / 255.0f, (p & 0xFF) / 255.0f, (p >> 24) / 255.0f }; }

	// "Over" onto the canvas.
	void Blend(std::vector<Rgba>& canvas, int x, int y, Rgba s)
	{
		if (s.a <= 0.0f) return;
		Rgba& d = canvas[(size_t)y * kW + x];
		const float a = s.a + d.a * (1.0f - s.a);
		if (a <= 0.0f) return;
		d.r = (s.r * s.a + d.r * d.a * (1.0f - s.a)) / a;
		d.g = (s.g * s.a + d.g * d.a * (1.0f - s.a)) / a;
		d.b = (s.b * s.a + d.b * d.a * (1.0f - s.a)) / a;
		d.a = a;
	}

	unsigned int At(const Image& img, int x, int y)
	{
		return x >= 0 && y >= 0 && x < img.width && y < img.height ? img.pixels[(size_t)y * img.width + x] : 0;
	}

	Rgba Bilinear(const Image& img, float u, float v)
	{
		const int x = (int)std::floor(u), y = (int)std::floor(v);
		const float fx = u - x, fy = v - y;
		const Rgba c[4] = { Unpack(At(img, x, y)), Unpack(At(img, x + 1, y)), Unpack(At(img, x, y + 1)), Unpack(At(img, x + 1, y + 1)) };
		const float w[4] = { (1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy };
		Rgba o{ 0, 0, 0, 0 };
		for (int k = 0; k < 4; ++k)
		{
			o.r += c[k].r * c[k].a * w[k]; o.g += c[k].g * c[k].a * w[k]; o.b += c[k].b * c[k].a * w[k]; o.a += c[k].a * w[k];
		}
		if (o.a > 0.0f) { o.r /= o.a; o.g /= o.a; o.b /= o.a; }
		return o;
	}

	// The fixed parts, from data/ETC/char_select_simg.pac > fhd_ads.pac.
	const char* const kParts[] = { "base", "waku", "mask_blazon2", "mask_vs_L", "mask_vs_R", "vs", "cmn", "bossrg", "bosshz",
		"sixheroes", "seven", "douchara", "highlander", "ninefamily", "bloodline", "esvsphce", "bossmi", "auto", "random" };
	const int kPartCount = (int)(sizeof(kParts) / sizeof(kParts[0]));

	std::mutex g_mutex;
	std::map<std::string, Image> g_panels;     // composed, by ArtKey
	std::atomic<int> g_state{ 0 };

	std::string ArtKey(const Track& t)
	{
		if (strcmp(t.art, "base") == 0) return "c" + std::to_string(t.charA);
		if (strcmp(t.art, "duet") == 0) return "d" + std::to_string(t.charA) + "_" + std::to_string(t.charB);
		return std::string("f") + t.art;
	}

	// A portrait window: panel pixel (X, Y) is portrait pixel (X + 768 - posX, Y + 896 - posY).
	// `own` is a portrait the mod brings instead of the character's (Rebellion III's).
	bool PortraitWindow(int c, int side, Image& out, const std::vector<unsigned char>* own = nullptr)
	{
		std::vector<unsigned char> hip;
		const std::wstring tag(kTags[c], kTags[c] + 2);
		if (own)
			hip = *own;
		else if (!GameArchive::ReadFile(L"data\\common\\cmn_ch_a_" + tag + L".pac", std::string("cmn_ch_a_") + kTags[c] + ".hip", hip))
			return false;
		const int posX = (side == 0 ? -96 : 96) + kPortraitOfs[c][0], posY = 330 + kPortraitOfs[c][1];
		return GameArchive::DecodeHipRaw(hip, out, 768 - posX, 896 - posY, kW, kH);
	}

	bool Crest(int c, Image& out)
	{
		std::vector<unsigned char> hip;
		const std::wstring tag(kTags[c], kTags[c] + 2);
		return GameArchive::ReadFile(L"data\\common\\cmn_bl\\cmn_bl_c_" + tag + L".pac", std::string("cmn_bl_c_") + kTags[c] + ".hip", hip)
			&& GameArchive::DecodeHipRaw(hip, out);
	}

	Image Shrink(const std::vector<Rgba>& canvas);

	std::vector<Rgba> ComposeCanvas(const Track& t, const std::map<std::string, Image>& parts)
	{
		std::vector<Rgba> canvas((size_t)kW * kH, Rgba{ 0, 0, 0, 0 });
		auto part = [&](const char* n) -> const Image* { auto it = parts.find(n); return it == parts.end() ? nullptr : &it->second; };
		// Rebellion III is Ragna's panel with the mod's portrait, composed like any other.
		const bool r3 = strcmp(t.art, "r3") == 0;
		const bool solo = r3 || strcmp(t.art, "base") == 0, duet = strcmp(t.art, "duet") == 0;
		const int a = t.charA >= 0 && t.charA < 36 ? t.charA : 0;

		// 1. The base: the character's colour multiplied in, or a fixed picture.
		if (const Image* bg = part(solo || duet ? "base" : t.art))
		{
			const bool tinted = solo || duet;
			const float tr = tinted ? kTint[a][0] / 255.0f : 1.0f, tg = tinted ? kTint[a][1] / 255.0f : 1.0f, tb = tinted ? kTint[a][2] / 255.0f : 1.0f;
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					Rgba s = Unpack(At(*bg, x - (bg->width - kW) / 2, y - (bg->height - kH) / 2));
					s.r *= tr; s.g *= tg; s.b *= tb;
					Blend(canvas, x, y, s);
				}
		}
		if (solo || duet)
		{
			// The half-moon the character art is clipped to (stencil 1).
			const Image* moon = part("mask_blazon2");
			auto inMoon = [&](int x, int y) { return moon && (At(*moon, x, y) >> 24) != 0; };
			if (solo)
			{
				// 2. The crest: 1024x1024 at 0.45, centred at (256+130, 128+70) plus the table,
				// half transparent.
				Image crest;
				if (Crest(a, crest))
				{
					const float cx = 256.0f + 130.0f + kCrestOfs[a][0], cy = 128.0f + 70.0f + kCrestOfs[a][1];
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
						{
							if (!inMoon(x, y)) continue;
							Rgba s = Bilinear(crest, (x - cx) / 0.45f + 512.0f, (y - cy) / 0.45f + 512.0f);
							s.a *= 0.5f;
							Blend(canvas, x, y, s);
						}
				}
				// 3. The portrait, 1:1 at 90%.
				Image portrait;
				if (PortraitWindow(a, 0, portrait, r3 ? RebellionIII::PortraitHip() : nullptr))
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
							if (inMoon(x, y))
							{
								Rgba s = Unpack(At(portrait, x, y));
								s.a *= 0.9f;
								Blend(canvas, x, y, s);
							}
			}
			else
			{
				// Duet: charA on the left of the VS line, charB on the right (stencils 2 and 3:
				// mask_vs_L's white part minus mask_vs_R, and mask_vs_R placed from x = 256).
				const Image* maskL = part("mask_vs_L");
				const Image* maskR = part("mask_vs_R");
				auto inR = [&](int x, int y) { return maskR && (At(*maskR, x - 256, y - (128 - maskR->height / 2)) >> 24) != 0; };
				auto inL = [&](int x, int y) {
					if (!maskL) return x < 256;
					const unsigned int p = At(*maskL, x, y);
					const int lum = (int)((((p >> 16) & 0xFF) + ((p >> 8) & 0xFF) + (p & 0xFF)) / 3);
					return lum >= 128 && !inR(x, y);
				};
				const int b = t.charB >= 0 && t.charB < 36 ? t.charB : a;
				Image left, right;
				const bool haveL = PortraitWindow(a, 0, left), haveR = PortraitWindow(b, 1, right);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
					{
						if (!inMoon(x, y)) continue;
						if (haveL && inL(x, y)) { Rgba s = Unpack(At(left, x, y)); s.a *= 0.9f; Blend(canvas, x, y, s); }
						if (haveR && inR(x, y)) { Rgba s = Unpack(At(right, x, y)); s.a *= 0.9f; Blend(canvas, x, y, s); }
					}
				// 4. The VS mark, centred.
				if (const Image* vs = part("vs"))
					for (int y = 0; y < kH; ++y)
						for (int x = 0; x < kW; ++x)
							Blend(canvas, x, y, Unpack(At(*vs, x - (256 - vs->width / 2), y - (128 - vs->height / 2))));
			}
		}
		// 5. The frame, always.
		if (const Image* frame = part("waku"))
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					Blend(canvas, x, y, Unpack(At(*frame, x - (frame->width - kW) / 2, y - (frame->height - kH) / 2)));

		return canvas;
	}

	Image Compose(const Track& t, const std::map<std::string, Image>& parts)
	{
		return Shrink(ComposeCanvas(t, parts));
	}

	// Kept at half size: the picker draws them about 230 px wide.
	Image Shrink(const std::vector<Rgba>& canvas)
	{
		Image out;
		out.width = kW / 2;
		out.height = kH / 2;
		out.pixels.resize((size_t)out.width * out.height);
		const auto to8 = [](float v) { return (unsigned int)(std::min)(255.0f, (std::max)(0.0f, v * 255.0f + 0.5f)); };
		for (int y = 0; y < out.height; ++y)
			for (int x = 0; x < out.width; ++x)
			{
				float r = 0, g = 0, bl = 0, al = 0;
				for (int k = 0; k < 4; ++k)
				{
					const Rgba& c = canvas[(size_t)(y * 2 + k / 2) * kW + x * 2 + k % 2];
					r += c.r * c.a; g += c.g * c.a; bl += c.b * c.a; al += c.a;
				}
				out.pixels[(size_t)y * out.width + x] = al > 0 ? (to8(al / 4) << 24) | (to8(r / al) << 16) | (to8(g / al) << 8) | to8(bl / al) : 0;
			}
		return out;
	}

	// The panel's fixed parts (background, half-moon mask, frame...), read once and kept: custom
	// pictures are composed from them too. Background threads only (reads the archive).
	std::map<std::string, Image> g_parts;
	std::mutex g_partsMutex;
	bool g_partsTried = false, g_partsOk = false;

	bool LoadParts()
	{
		std::lock_guard<std::mutex> lock(g_partsMutex);
		if (g_partsTried)
			return g_partsOk;
		g_partsTried = true;
		std::map<std::string, int> wanted;
		for (int i = 0; i < kPartCount; ++i)
			wanted[std::string("chara_bgm_") + kParts[i] + ".hip"] = i;
		g_partsOk = GameArchive::ReadNested(L"data\\ETC\\char_select_simg.pac", "fhd_ads.pac", wanted,
			[&](int index, std::vector<unsigned char>& bytes) {
				Image img;
				if (GameArchive::DecodeHipRaw(bytes, img))
					g_parts[kParts[index]] = std::move(img);
			});
		return g_partsOk;
	}

	// Decodes a picture with Windows' own decoder (GDI+), not a bundled one: pictures can come in
	// a file from someone else, and the system decoder is the one Windows Update keeps patched.
	// At most 4096 a side. Background threads only.
	bool DecodePicture(const std::string& path, Image& out)
	{
		static ULONG_PTR token = 0;
		static std::once_flag started;
		std::call_once(started, [] {
			Gdiplus::GdiplusStartupInput input;
			Gdiplus::GdiplusStartup(&token, &input, nullptr);
		});
		if (!token)
			return false;
		bool ok = false;
		Gdiplus::Bitmap* bitmap = Gdiplus::Bitmap::FromFile(utf8_to_utf16(path).c_str(), FALSE);
		if (bitmap && bitmap->GetLastStatus() == Gdiplus::Ok)
		{
			const UINT w = bitmap->GetWidth(), h = bitmap->GetHeight();
			Gdiplus::Rect rect(0, 0, (INT)w, (INT)h);
			Gdiplus::BitmapData data = {};
			if (w > 0 && h > 0 && w <= 4096 && h <= 4096 &&
				bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) == Gdiplus::Ok)
			{
				out.width = (int)w;
				out.height = (int)h;
				out.pixels.resize((size_t)w * h);
				for (UINT y = 0; y < h; ++y)
					memcpy(&out.pixels[(size_t)y * w], (const unsigned char*)data.Scan0 + (size_t)y * data.Stride, (size_t)w * 4);   // 0xAARRGGBB, as Image wants
				bitmap->UnlockBits(&data);
				ok = true;
			}
		}
		delete bitmap;
		return ok;
	}

	void LoadPanels()
	{
		const unsigned long long t0 = GetTickCount64();
		// The cache from an earlier session, when every file the pictures come from is the
		// same (the panel archive, each character's portrait and crest).
		std::vector<std::wstring> sources = { L"data\\ETC\\char_select_simg.pac" };
		for (int c = 0; c < 36; ++c)
		{
			const std::wstring tag(kTags[c], kTags[c] + 2);
			sources.push_back(L"data\\common\\cmn_ch_a_" + tag + L".pac");
			sources.push_back(L"data\\common\\cmn_bl\\cmn_bl_c_" + tag + L".pac");
		}
		// Rebellion III's portrait comes with the DLL: a different one is a different cache.
		const std::vector<unsigned char>* r3 = RebellionIII::PortraitHip();
		const unsigned long long key = GameArchive::FilesKey(sources, 0xB62u + kCount + (r3 ? (unsigned)r3->size() * 977u : 0u));
		{
			std::vector<std::pair<std::string, Image>> cached;
			if (GameArchive::LoadImageCache(L"song_pictures.bin", key, cached))
			{
				{
					std::lock_guard<std::mutex> lock(g_mutex);
					for (auto& entry : cached)
						g_panels[entry.first] = std::move(entry.second);
				}
				LOG(1, "[MusicCatalog] %u song pictures from the cache in %llu ms\n", (unsigned)cached.size(), GetTickCount64() - t0);
				g_state = 2;
				return;
			}
		}
		const bool ok = LoadParts();
		const std::map<std::string, Image>& parts = g_parts;
		// One picture per distinct look, in list order, each published as soon as it is done.
		int composed = 0;
		for (int i = 0; i < kCount; ++i)
		{
			const std::string key = ArtKey(kTracks[i]);
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				if (g_panels.count(key))
					continue;
			}
			Image panel = Compose(kTracks[i], parts);
			std::lock_guard<std::mutex> lock(g_mutex);
			g_panels[key] = std::move(panel);
			++composed;
		}
		LOG(1, "[MusicCatalog] %d song pictures built in %llu ms%s\n", composed, GetTickCount64() - t0,
			ok ? "" : " (char_select_simg.pac could not be read)");
		if (ok && composed > 0)
		{
			std::vector<std::pair<std::string, Image>> toCache;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				for (const auto& entry : g_panels)
					toCache.emplace_back(entry.first, entry.second);
			}
			GameArchive::SaveImageCache(L"song_pictures.bin", key, toCache);
		}
		g_state = 2;
	}

	// The music cursor block: X at +0, Y at +4, rows from +0x08.
	unsigned char* Menu()
	{
		unsigned char* base = reinterpret_cast<unsigned char*>(g_gameVals.musicSelect_X);
		if (!base || IsBadReadPtr(base, 0x598))
			return nullptr;
		return base;
	}
	int& Rows(unsigned char* m) { return *reinterpret_cast<int*>(m + 0x594); }
	int* Row(unsigned char* m, int row) { return reinterpret_cast<int*>(m + 0x08 + row * 0x14); } // key, id0, id1, used, defaultCol
	const int kMaxRows = 0x47;
}

void Preload()
{
	int notStarted = 0;   // the init thread and the game thread both start it
	if (g_state.compare_exchange_strong(notStarted, 1))
		BackgroundIo::PostPictures(LoadPanels);
}

int Count() { return kCount; }
const Track& Get(int i) { return kTracks[(std::max)(0, (std::min)(kCount - 1, i))]; }

int FindById(int id)
{
	for (int i = 0; i < kCount; ++i)
		if (kTracks[i].id == id)
			return i;
	return -1;
}

ImTextureID Picture(int i, int* w, int* h)
{
	int notStarted = 0;   // the init thread and the game thread both start it
	if (g_state.compare_exchange_strong(notStarted, 1))
		BackgroundIo::PostPictures(LoadPanels, true);
	if (i < 0 || i >= kCount)
		return 0;
	const std::string key = ArtKey(kTracks[i]);
	std::lock_guard<std::mutex> lock(g_mutex);
	auto it = g_panels.find(key);
	if (it == g_panels.end() || it->second.pixels.empty())
		return 0;
	if (w) *w = it->second.width;
	if (h) *h = it->second.height;
	const std::string texKey = "bgmpanel_" + key;
	if (ImTextureID cached = PaletteThumbnails::FindCached(texKey))
		return cached;
	return PaletteThumbnails::GetFromPixels(texKey, it->second.pixels.data(), it->second.width, it->second.height);
}

bool DrawArt(ImDrawList* draw, int i, const ImVec2& min, const ImVec2& max)
{
	int w = 0, h = 0;
	const ImTextureID tex = Picture(i, &w, &h);
	const float bw = max.x - min.x, bh = max.y - min.y;
	if (tex && w > 0 && h > 0)
	{
		const float scale = (std::min)(bw / w, bh / h);
		const ImVec2 d(w * scale, h * scale);
		const ImVec2 a(min.x + (bw - d.x) * 0.5f, min.y + (bh - d.y) * 0.5f);
		draw->AddImage(ImTextureRef(tex), a, ImVec2(a.x + d.x, a.y + d.y));
		return true;
	}
	draw->AddRectFilled(min, max, LabUi::Field(), 4.0f * LabUi::Em());
	return false;
}

bool MenuReady()
{
	unsigned char* m = Menu();
	return m && Rows(m) > 0 && Rows(m) <= kMaxRows;
}

int SelectedId()
{
	const int id = RawSelectedId();
	return id == RebellionIII::kBaseTrackId && RebellionIII::Chosen() ? RebellionIII::kTrackId : id;
}

int RawSelectedId()
{
	unsigned char* m = Menu();
	if (!m || !MenuReady())
		return -1;
	const int x = *reinterpret_cast<int*>(m), y = *reinterpret_cast<int*>(m + 4);
	if (x < 0 || x >= Rows(m) || y < 0 || y > 1)
		return -1;
	return Row(m, x)[1 + y];
}

bool InMenu(int id)
{
	if (id == RebellionIII::kTrackId)
		id = RebellionIII::kBaseTrackId;
	unsigned char* m = Menu();
	if (!m || !MenuReady())
		return false;
	for (int r = 0; r < Rows(m); ++r)
		if (Row(m, r)[1] == id || Row(m, r)[2] == id)
			return true;
	return false;
}

bool Select(int id, bool addIfMissing)
{
	unsigned char* m = Menu();
	if (!m || !MenuReady())
		return false;
	// Rebellion III is Rebellion II's cell with the mod's flag on.
	if (id == RebellionIII::kTrackId)
	{
		const bool ok = Select(RebellionIII::kBaseTrackId, addIfMissing);
		RebellionIII::SetChosen(ok);
		return ok;
	}
	RebellionIII::SetChosen(false);
	for (int r = 0; r < Rows(m); ++r)
		for (int c = 0; c < 2; ++c)
			if (Row(m, r)[1 + c] == id)
			{
				*reinterpret_cast<int*>(m) = r;
				*reinterpret_cast<int*>(m + 4) = c;
				return true;
			}
	const int i = FindById(id);
	if (!addIfMissing || i < 0)
		return false;
	// Not on this save's menu: put it where the game would. Same key -> that row's other
	// column; otherwise a new row at the end.
	const Track& t = kTracks[i];
	int row = -1;
	for (int r = 0; r < Rows(m); ++r)
		if (Row(m, r)[0] == t.key)
			row = r;
	if (row < 0)
	{
		if (Rows(m) >= kMaxRows)
			return false;
		row = Rows(m);
		int* cells = Row(m, row);
		cells[0] = t.key;
		cells[1] = -1;
		cells[2] = -1;
		cells[3] = 1;
		cells[4] = t.column;
		++Rows(m);
	}
	Row(m, row)[1 + t.column] = id;
	*reinterpret_cast<int*>(m) = row;
	*reinterpret_cast<int*>(m + 4) = t.column;
	LOG(1, "[MusicCatalog] added %s (id %d) to the music menu at row %d column %d\n", t.title, id, row, t.column);
	return true;
}

int DefaultTrack()
{
	return FindById(Settings::settingsIni.defaultMusic) >= 0 ? Settings::settingsIni.defaultMusic : -1;
}

void SetDefaultTrack(int id)
{
	Settings::settingsIni.defaultMusic = id;
	Settings::changeSetting("DefaultMusic", std::to_string(id));
	const int i = FindById(id);
	LOG(1, "[MusicCatalog] default music: %s\n", i >= 0 ? kTracks[i].title : "none");
}

namespace
{
	// The Music replacement window's row for this song, if it is replaced (Active). Rebellion
	// III has a row of its own (named "RebellionIII") although it keeps Rebellion II's file
	// name, so it is matched by that name and every other song by its file.
	const BgmReplaceableTrack* ActiveReplacement(const Track& t)
	{
		if (!t.file[0])
			return nullptr;
		BgmReplacementManager& replacements = BgmReplacementManager::GetInstance();
		if (!replacements.IsInitialized())
			return nullptr;
		const bool r3 = t.id == RebellionIII::kTrackId;
		for (const BgmReplaceableTrack& r : replacements.GetTracks())
		{
			const bool same = r3 ? r.baseName == "RebellionIII"
				: (r.baseName != "RebellionIII" && _stricmp(r.fileName.c_str(), t.file) == 0);
			if (same)
				return replacements.GetState(r.tableIndex) == BgmReplacementState::Active ? &r : nullptr;
		}
		return nullptr;
	}
}

std::string ReplacedWith(int i)
{
	const BgmReplaceableTrack* r = ActiveReplacement(Get(i));
	return r ? BgmReplacementManager::GetInstance().GetSourceName(r->tableIndex) : std::string();
}

int JukeboxTrackId(int i)
{
	const Track& t = Get(i);
	// Rebellion III's Jukebox track already plays its replacement when it has one.
	if (t.id == RebellionIII::kTrackId)
		return t.id;
	// A replaced song plays as the Jukebox's track for that replacement (what the game plays).
	if (const BgmReplaceableTrack* r = ActiveReplacement(t))
	{
		const int id = MusicManager::kReplacementTrackIdBase + r->tableIndex;
		if (MusicManager::GetBgmFilename(id) != nullptr)
			return id;
	}
	// Otherwise the shipped file, which the Jukebox names by its number ("090_..." is 90).
	return (t.file[0] >= '0' && t.file[0] <= '9') ? atoi(t.file) : -1;
}

bool IsLocked(int i)
{
	if (Get(i).id == RebellionIII::kTrackId)
		return !InMenu(RebellionIII::kBaseTrackId);
	return !InMenu(Get(i).id);
}


// ---- What CD pictures are made of (Audio/CdArt composes the Jukebox's own, 2026-12-17) ------
namespace Parts
{
namespace
{
	std::mutex g_cacheMutex;
	std::map<int, std::shared_ptr<const Image>> g_full, g_crests;
	std::vector<int> g_fullOrder;   // oldest first; a handful kept

	Image ToImage(const std::vector<Rgba>& canvas)
	{
		Image out;
		out.width = kW;
		out.height = kH;
		out.pixels.resize((size_t)kW * kH);
		const auto to8 = [](float v) { return (unsigned int)(std::min)(255.0f, (std::max)(0.0f, v * 255.0f + 0.5f)); };
		for (size_t i = 0; i < out.pixels.size(); ++i)
		{
			const Rgba& c = canvas[i];
			out.pixels[i] = c.a > 0.0f ? (to8(c.a) << 24) | (to8(c.r) << 16) | (to8(c.g) << 8) | to8(c.b) : 0;
		}
		return out;
	}
}

const Image* Fixed(const char* name)
{
	if (!LoadParts())
		return nullptr;
	auto it = g_parts.find(name);
	return it == g_parts.end() ? nullptr : &it->second;
}

std::shared_ptr<const Image> FullPanel(int index)
{
	if (index < 0 || index >= kCount)
		return nullptr;
	{
		std::lock_guard<std::mutex> lock(g_cacheMutex);
		auto it = g_full.find(index);
		if (it != g_full.end())
			return it->second;
	}
	if (!LoadParts())
		return nullptr;
	auto panel = std::make_shared<const Image>(ToImage(ComposeCanvas(kTracks[index], g_parts)));
	std::lock_guard<std::mutex> lock(g_cacheMutex);
	g_full[index] = panel;
	g_fullOrder.erase(std::remove(g_fullOrder.begin(), g_fullOrder.end(), index), g_fullOrder.end());
	g_fullOrder.push_back(index);
	while (g_fullOrder.size() > 8)
	{
		g_full.erase(g_fullOrder.front());
		g_fullOrder.erase(g_fullOrder.begin());
	}
	return panel;
}

std::shared_ptr<const Image> CrestImage(int c)
{
	if (c < 0 || c >= 36)
		return nullptr;
	{
		std::lock_guard<std::mutex> lock(g_cacheMutex);
		auto it = g_crests.find(c);
		if (it != g_crests.end())
			return it->second;
	}
	// The emblem as the game ships it (1024x1024); null when it cannot be read.
	Image crest;
	std::shared_ptr<const Image> layer;
	if (Crest(c, crest) && crest.width > 0 && crest.height > 0)
		layer = std::make_shared<const Image>(std::move(crest));
	std::lock_guard<std::mutex> lock(g_cacheMutex);
	g_crests[c] = layer;
	return layer;
}

void CrestPlacement(int c, float* cx, float* cy, float* scale)
{
	// As a character CD places it (ComposeCanvas, step 2): at 0.45, centred at (256+130, 128+70)
	// plus the character's offset.
	const int a = c >= 0 && c < 36 ? c : 0;
	if (cx) *cx = 256.0f + 130.0f + kCrestOfs[a][0];
	if (cy) *cy = 128.0f + 70.0f + kCrestOfs[a][1];
	if (scale) *scale = 0.45f;
}

unsigned int Tint(int c)
{
	if (c < 0 || c >= 36)
		return 0xFFFFFFFFu;
	return 0xFF000000u | ((unsigned)kTint[c][0] << 16) | ((unsigned)kTint[c][1] << 8) | kTint[c][2];
}

bool DecodePicture(const std::string& path, Image& out)
{
	return MusicCatalog::DecodePicture(path, out);
}
}
}
