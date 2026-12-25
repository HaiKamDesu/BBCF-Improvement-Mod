#include "StageCatalog.h"

#include "Audio/RebellionIII.h"
#include "Core/BackgroundIo.h"
#include "Core/EmbeddedResources.h"
#include "Game/GameArchive.h"
#include "Game/gamestates.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Network/RoomManager.h"
#include "Palette/PaletteThumbnails.h"

#include "miniz.h"
#include "stb_image.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace StageCatalog
{
namespace
{
	const Stage kStages[] = {
		{ 0, 0, 0, "Auto", "chsele_stg_auto.hip" },
		{ 1, 1, 0, "Random", "chsele_stg_random.hip" },
		{ 2, 2, 0, "Kagutsuchi PORT AM 10:30", "chsele_stg_mdlt.hip" },
		{ 3, 2, 1, "Kagutsuchi PORT PM 9:00", "chsele_stg_mngt.hip" },
		{ 4, 2, 2, "Kagutsuchi PORT PM 4:45", "chsele_stg_mrin.hip" },
		{ 5, 3, 0, "Cathedral", "chsele_stg_chrc.hip" },
		{ 6, 3, 1, "Cathedral -Silent-", "chsele_stg_chr2.hip" },
		{ 7, 3, 2, "Symbolic Domination -Cathedral-", "chsele_stg_chr3.hip" },
		{ 8, 3, 3, "Cathedral -Layer-", "chsele_stg_chr4.hip" },
		{ 9, 4, 0, "Lost Town", "chsele_stg_vllg.hip" },
		{ 10, 4, 1, "Postprandial Happy -Lost Town-", "chsele_stg_vlg2.hip" },
		{ 11, 5, 0, "Orient Town", "chsele_stg_cntn.hip" },
		{ 12, 5, 1, "Rest Time -Orient Town-", "chsele_stg_ctnt.hip" },
		{ 13, 5, 2, "Homecoming -Orient Town-", "chsele_stg_ctw3.hip" },
		{ 14, 6, 0, "AREA 28", "chsele_stg_pipe.hip" },
		{ 15, 6, 1, "Cocoon -AREA 28-", "chsele_stg_pip2.hip" },
		{ 16, 7, 0, "RONIN-Gai", "chsele_stg_brdg.hip" },
		{ 17, 7, 1, "RONIN-Gai -Night-", "chsele_stg_bdnt.hip" },
		{ 18, 8, 0, "the Gate", "chsele_stg_gat1.hip" },
		{ 19, 8, 1, "Sheol Gate", "chsele_stg_gat2.hip" },
		{ 20, 8, 2, "Closed world -The GATE-", "chsele_stg_gat3.hip" },
		{ 21, 8, 3, "CONTINUUM", "chsele_stg_gat4.hip" },
		{ 22, 8, 4, "the Gate -Not Possible-", "chsele_stg_gat5.hip" },
		{ 23, 9, 0, "Monorail", "chsele_stg_town.hip" },
		{ 24, 10, 0, "Circus", "chsele_stg_crcs.hip" },
		{ 25, 10, 1, "Grand Guignol -Circus-", "chsele_stg_crc2.hip" },
		{ 26, 11, 0, "Hanging Gardens", "chsele_stg_grdn.hip" },
		{ 27, 11, 1, "Hanging Gardens -After-", "chsele_stg_gdn2.hip" },
		{ 28, 12, 0, "Bascule", "chsele_stg_bscl.hip" },
		{ 29, 12, 1, "Bascule -Twilight-", "chsele_stg_bsc2.hip" },
		{ 30, 13, 0, "Adventus", "chsele_stg_mnls.hip" },
		{ 31, 13, 1, "Altar", "chsele_stg_mnl2.hip" },
		{ 32, 14, 0, "Heritage Museum", "chsele_stg_msem.hip" },
		{ 33, 15, 0, "Backstage", "chsele_stg_bstg.hip" },
		{ 34, 16, 0, "Rail Station", "chsele_stg_stat.hip" },
		{ 35, 16, 1, "Last Train -Rail Station-", "chsele_stg_sta2.hip" },
		{ 36, 17, 0, "Blockaded District", "chsele_stg_crat.hip" },
		{ 37, 17, 1, "Judgment Day", "chsele_stg_cra2.hip" },
		{ 38, 18, 0, "WADATSUMI-J~", "chsele_stg_zpng.hip" },
		{ 39, 19, 0, "Lakeside Port", "chsele_stg_lake.hip" },
		{ 40, 20, 0, "Colosseum", "chsele_stg_colo.hip" },
		{ 41, 20, 1, "Colosseum -Silent-", "chsele_stg_col2.hip" },
		{ 42, 21, 0, "Downtown", "chsele_stg_down.hip" },
		{ 43, 22, 0, "Snow Town", "chsele_stg_snow.hip" },
		{ 44, 23, 0, "Grave Marker Of Bases", "chsele_stg_gbrk.hip" },
		{ 45, 23, 1, "Grave Marker Of Bases", "chsele_stg_gbr2.hip" },
		{ 46, 24, 0, "Sealed Space", "chsele_stg_mfld.hip" },
		{ 47, 25, 0, "Varubtuke Source", "chsele_stg_hots.hip" },
		{ 48, 26, 0, "Yggdrasill Seed", "chsele_stg_crdr.hip" },
		{ 49, 27, 0, "Fetal Movement", "chsele_stg_wdg1.hip" },
		{ 50, 27, 1, "Asphyxia", "chsele_stg_wdg2.hip" },
		{ 51, 27, 2, "Disappearance", "chsele_stg_wdg3.hip" },
		{ 52, 28, 0, "Soulless Monument", "chsele_stg_blcr.hip" },
		{ 53, 29, 0, "Old Gate", "chsele_stg_oldg.hip" },
		{ 54, 30, 0, "Sight of Gods", "chsele_stg_amat.hip" },
		{ 55, 30, 1, "Sight of Gods", "chsele_stg_ama3.hip" },
		{ 56, 30, 2, "Sight of Gods", "chsele_stg_ama5.hip" },
		{ 57, 31, 0, "Moonlight Castle -Another-", "chsele_stg_hlw4.hip" },
		{ 58, 31, 1, "Requiem", "chsele_stg_hlw5.hip" },
		{ 59, 31, 2, "Halloween -Origin-", "chsele_stg_hlwn.hip" },
		{ 60, 31, 3, "Requiem -Origin-", "chsele_stg_hlw2.hip" },
		{ 61, 31, 4, "Moonlight Castle -Halloween-", "chsele_stg_hlw3.hip" },
		{ 62, 32, 0, "Crimson Throne", "chsele_stg_cstl.hip" },
		{ 63, 33, 0, "Factory", "chsele_stg_fctr.hip" },
		{ 64, 34, 0, "Magister's City -ISHANA-", "chsele_stg_isha.hip" },
		{ 65, 34, 1, "ISHANA -Silent-", "chsele_stg_ish2.hip" },
		{ 66, 35, 0, "Purgatorium", "chsele_stg_cave.hip" },
		{ 67, 36, 0, "Skyship", "chsele_stg_skys.hip" },
		{ 68, 37, 0, "Drainage Facility", "chsele_stg_wtrw.hip" },
		{ 69, 38, 0, "Duel Field", "chsele_stg_stdm.hip" },
		{ 70, 39, 0, "Apocalypse", "chsele_stg_nigh.hip" },
		{ 71, 40, 0, "Sacrifice", "chsele_stg_shri.hip" },
		{ 72, 41, 0, "Road of Glacier", "chsele_stg_tank.hip" },
		{ 73, 42, 0, "hidden field", "chsele_stg_bamb.hip" },
		{ 74, 43, 0, "re:idol", "chsele_stg_plan.hip" },
		{ 75, 44, 0, "Forbidden Gate -Altar-", "chsele_stg_blu2.hip" },
		{ 76, 45, 0, "BLUE", "chsele_stg_blus.hip" },
		{ 77, 46, 0, "Lessons", "chsele_stg_trn3.hip" },
		// Not on the game's stage select (docs/Decompilation/StageSelect.md, "Hidden stages").
		// Every one has its stage files in data/ and loads in a match (checked 2026-12-16 with a
		// screenshot of each). Only Takemikazuchi has a picture in the game's archive; the others
		// had borrowed or missing ones, and now have their own: screenshots of the stage with the
		// characters and the HUD hidden (resource/stages/). Base (id 0, the developer grid) was
		// added 2026-12-23 for players who reskin bg_base.pac; "not hidden" is hiddenStageId -1.
		// Left out: test_3..5 (untextured or broken), gate_open 1/2 and
		// Adventus -12- (no vertex data; gate_open crashes at load), the old station (files not
		// shipped), Master Unit (0x16) and gate_open_3 (0x17) (crash at match load,
		// BBCF.exe+0x57b5a), and Downtown GS (0x5F), which loads Downtown's own files and is
		// pixel-identical to it.
		{ -1, 47, 0, "Takemikazuchi", "chsele_stg_take.hip", 0x15, "h_take" },
		{ -1, 47, 0, "Sight of Gods (2)", "chsele_stg_amat.hip", 0x27, "h_ama2", L"stage_ama2.png" },
		{ -1, 47, 0, "Sight of Gods (4)", "chsele_stg_amat.hip", 0x30, "h_ama4", L"stage_ama4.png" },
		{ -1, 47, 0, "Forbidden Gate", "chsele_stg_blu2.hip", 0x29, "h_blug", L"stage_blug.png" },
		{ -1, 47, 0, "Embryo (open)", "chsele_stg_amat.hip", 0x35, "h_embo", L"stage_embo.png" },
		{ -1, 47, 0, "Lessons (old)", "chsele_stg_trn3.hip", 0x59, "h_trn2", L"stage_trn2.png" },
		{ -1, 47, 0, "Downtown (BB version)", "chsele_stg_down.hip", 0x5E, "h_downbb", L"stage_downbb.png" },
		{ -1, 47, 0, "Hidden Field (prototype)", "chsele_stg_bamb.hip", 0x37, "h_test1", L"stage_test1.png" },
		{ -1, 47, 0, "Globe (prototype)", "chsele_stg_blus.hip", 0x38, "h_test2", L"stage_test2.png" },
		{ -1, 47, 0, "Base (developer stage)", "chsele_stg_base.hip", 0x00, "h_base", L"stage_base.png" },
	};
	const int kCount = (int)(sizeof(kStages) / sizeof(kStages[0]));

	const int kHiddenRow = 47;
	// The stage table: rows of 0x50 bytes ({used, key} then 6 x {used, stageId, column}),
	// starting 0xF50 before the cursor (GetStageSelectAddr: X = table + 0xF50).
	int* HiddenRow()
	{
		if (!g_gameVals.stageSelect_X)
			return nullptr;
		unsigned char* table = reinterpret_cast<unsigned char*>(g_gameVals.stageSelect_X) - 0xF50;
		return reinterpret_cast<int*>(table + kHiddenRow * 0x50);
	}

	// The pictures are shown at about 230 px wide; the game's art is ~686 px. A third keeps
	// all 78 at about 6 MB.
	const int kShrink = 3;

	using Thumb = GameArchive::Image;

	std::mutex g_mutex;
	std::vector<Thumb> g_pictures;        // by catalogue index, filled by the loader
	std::atomic<int> g_state{ 0 };          // 0 not started, 1 loading, 2 done

	// The pictures shipped in the DLL (Stage::embedded): JPEGs, decoded to the same 0xAARRGGBB
	// pixels as the game's own.
	void FillEmbedded(std::vector<Thumb>& pictures)
	{
		for (int i = 0; i < kCount; ++i)
		{
			if (!kStages[i].embedded)
				continue;
			std::string bytes;
			if (!LoadEmbeddedResource(kStages[i].embedded, bytes))
				continue;
			int w = 0, h = 0, channels = 0;
			stbi_uc* rgba = stbi_load_from_memory((const stbi_uc*)bytes.data(), (int)bytes.size(), &w, &h, &channels, 4);
			if (!rgba)
				continue;
			Thumb t;
			t.width = w;
			t.height = h;
			t.pixels.resize((size_t)w * h);
			for (size_t p = 0; p < t.pixels.size(); ++p)
			{
				const stbi_uc* c = rgba + p * 4;
				t.pixels[p] = ((unsigned)c[3] << 24) | ((unsigned)c[0] << 16) | ((unsigned)c[1] << 8) | c[2];
			}
			stbi_image_free(rgba);
			pictures[i] = std::move(t);
		}
	}

	void LoadPictures()
	{
		const unsigned long long t0 = GetTickCount64();
		std::vector<Thumb> pictures(kCount);

		// The cache from an earlier session, when the stage archive is the same file.
		const unsigned long long key = GameArchive::FilesKey({ L"data\\ETC\\char_select_stage.pac" }, 0x5701u + kCount * 16 + kShrink);
		{
			std::vector<std::pair<std::string, Thumb>> cached;
			if (GameArchive::LoadImageCache(L"stage_pictures.bin", key, cached))
			{
				for (int i = 0; i < kCount; ++i)
					for (const auto& entry : cached)
						if (entry.first == kStages[i].image)
							pictures[i] = entry.second;
				FillEmbedded(pictures);
				LOG(1, "[StageCatalog] %u stage pictures from the cache in %llu ms\n", (unsigned)cached.size(), GetTickCount64() - t0);
				std::lock_guard<std::mutex> lock(g_mutex);
				g_pictures.swap(pictures);
				g_state = 2;
				return;
			}
		}

		std::map<std::string, int> wanted;
		for (int i = 0; i < kCount; ++i)
			wanted[kStages[i].image] = i;
		int decoded = 0;
		const bool ok = GameArchive::ReadNested(L"data\\ETC\\char_select_stage.pac", "fhd_hds.pac", wanted,
			[&](int index, std::vector<unsigned char>& bytes) {
				if (GameArchive::DecodeHip(bytes, pictures[index], kShrink))
					++decoded;
			});
		// Stages that share a picture file (the Downtown variants, the Sight of Gods ones) were
		// only handed to the first of them; give the rest a copy.
		for (int i = 0; i < kCount; ++i)
			for (int j = 0; j < kCount && pictures[i].pixels.empty(); ++j)
				if (j != i && !pictures[j].pixels.empty() && strcmp(kStages[i].image, kStages[j].image) == 0)
					pictures[i] = pictures[j];
		LOG(1, "[StageCatalog] %d of %d stage pictures read in %llu ms%s\n", decoded, kCount,
			GetTickCount64() - t0, ok ? "" : " (the archive could not be read)");
		if (ok && decoded > 0)
		{
			std::vector<std::pair<std::string, Thumb>> toCache;
			for (int i = 0; i < kCount; ++i)
			{
				bool seen = false;
				for (const auto& entry : toCache)
					seen = seen || entry.first == kStages[i].image;
				if (!seen && !pictures[i].pixels.empty())
					toCache.emplace_back(kStages[i].image, pictures[i]);
			}
			GameArchive::SaveImageCache(L"stage_pictures.bin", key, toCache);
		}
		// After the cache is written: an embedded picture replaces a borrowed archive file's.
		FillEmbedded(pictures);
		std::lock_guard<std::mutex> lock(g_mutex);
		g_pictures.swap(pictures);
		g_state = 2;
	}
}

int Count() { return kCount; }

const Stage& Get(int i) { return kStages[(std::max)(0, (std::min)(kCount - 1, i))]; }

namespace
{
	// The stage id the match loads (engine+0x168C, written by character select; see
	// docs/Decompilation/Menus.md), and the 4-letter code the exe's stage table gives it (the
	// picture file's name; table at 0x8A6940, 0x18-byte records {id, name, BG_KEY, CODE4, code4,
	// displayName}, ended by id -1). Plain reads under SEH: no objects in here.
	bool ReadMatchStage(int* outId, const char** outCode)
	{
		const uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
		__try
		{
			const int id = *reinterpret_cast<const int*>(base + 0x891A3C);
			*outId = id;
			*outCode = nullptr;
			const int* rec = reinterpret_cast<const int*>(base + 0x4A6940);
			for (int n = 0; n < 256 && rec[0] != -1; ++n, rec += 6)
			{
				if (rec[0] == id)
				{
					*outCode = reinterpret_cast<const char*>(rec[4]);
					break;
				}
			}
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
	// The 4-letter code the exe's stage table gives a stage id, under SEH (a plain read).
	bool CodeOfStageId(int id, const char** outCode)
	{
		const uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
		*outCode = nullptr;
		__try
		{
			const int* rec = reinterpret_cast<const int*>(base + 0x4A6940);
			for (int n = 0; n < 256 && rec[0] != -1; ++n, rec += 6)
			{
				if (rec[0] == id)
				{
					*outCode = reinterpret_cast<const char*>(rec[4]);
					break;
				}
			}
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}
}

int FindByStageId(int id)
{
	if (id < 0 || id >= 0x100)   // 0 is Base, a hidden stage
		return -1;
	for (int i = 0; i < kCount; ++i)
		if (kStages[i].hiddenStageId >= 0 && kStages[i].hiddenStageId == id)
			return i;
	if (id == 0x5F)
		id = 6;   // Downtown (GS) loads Downtown's own files and picture
	const char* code = nullptr;
	if (!CodeOfStageId(id, &code) || !code || !code[0] || strlen(code) > 8)
		return -1;
	const std::string image = std::string("chsele_stg_") + code + ".hip";
	for (int i = 0; i < kCount; ++i)
		if (kStages[i].hiddenStageId < 0 && image == kStages[i].image)
			return i;
	return -1;
}

int MatchStage()
{
	int id = 0;
	const char* code = nullptr;
	if (!ReadMatchStage(&id, &code))
		return -1;
	for (int i = 0; i < kCount; ++i)
		if (kStages[i].hiddenStageId >= 0 && kStages[i].hiddenStageId == id)
			return i;
	if (!code || !code[0] || strlen(code) > 8)
		return -1;
	const std::string image = std::string("chsele_stg_") + code + ".hip";
	for (int i = 0; i < kCount; ++i)
		if (kStages[i].hiddenStageId < 0 && image == kStages[i].image)
			return i;
	return -1;
}

int Find(int x, int y)
{
	if (x == kHiddenRow)
	{
		int* row = HiddenRow();
		// Nothing there unless the row's and the cell's used flags are set (the game zeroes this
		// row); the id itself can be 0 (Base), so -1 is the empty value.
		const int id = row && row[0] == 1 && row[2] == 1 ? row[3] : -1;
		for (int i = 0; i < kCount; ++i)
			if (kStages[i].hiddenStageId >= 0 && kStages[i].hiddenStageId == id)
				return i;
		return -1;
	}
	for (int i = 0; i < kCount; ++i)
		if (kStages[i].hiddenStageId < 0 && kStages[i].x == x && kStages[i].y == y)
			return i;
	return -1;
}

bool IsHidden(int i)
{
	return Get(i).hiddenStageId >= 0;
}

void Pick(int i)
{
	if (!g_gameVals.stageSelect_X || !g_gameVals.stageSelect_Y || i < 0 || i >= kCount)
		return;
	const Stage& s = kStages[i];
	if (s.hiddenStageId >= 0)
	{
		int* row = HiddenRow();
		if (!row)
			return;
		row[0] = 1;              // row used
		row[1] = 0x7F;           // its key: one no real row uses
		row[2] = 1;              // cell 0: used, stage id, column 0
		row[3] = s.hiddenStageId;
		row[4] = 0;
		LOG(1, "[StageCatalog] hidden stage %s (id 0x%X) put in stage table row %d\n", s.name, s.hiddenStageId, kHiddenRow);
	}
	*g_gameVals.stageSelect_X = s.x;
	*g_gameVals.stageSelect_Y = s.y;
}

ImTextureID Picture(int i, int* outW, int* outH)
{
	int notStarted = 0;   // the init thread and the game thread both start it
	if (g_state.compare_exchange_strong(notStarted, 1))
		BackgroundIo::PostPictures(LoadPictures, true);
	if (g_state != 2 || i < 0 || i >= kCount)
		return 0;
	std::lock_guard<std::mutex> lock(g_mutex);
	if (i >= (int)g_pictures.size() || g_pictures[i].pixels.empty())
		return 0;
	const Thumb& p = g_pictures[i];
	if (outW) *outW = p.width;
	if (outH) *outH = p.height;
	char key[64];
	if (kStages[i].embedded)
		sprintf_s(key, "stage_emb_%s", Code(i).c_str());
	else
		sprintf_s(key, "stage_%s", kStages[i].image);
	if (ImTextureID cached = PaletteThumbnails::FindCached(key))
		return cached;
	return PaletteThumbnails::GetFromPixels(key, p.pixels.data(), p.width, p.height);
}

bool PicturesSettled() { return g_state == 2; }

void Preload()
{
	int notStarted = 0;   // the init thread and the game thread both start it
	if (g_state.compare_exchange_strong(notStarted, 1))
		BackgroundIo::PostPictures(LoadPictures);
}

std::string Code(int i)
{
	if (Get(i).code)
		return Get(i).code;
	std::string image = Get(i).image;                 // chsele_stg_<code>.hip
	const size_t start = image.find("stg_");
	const size_t dot = image.rfind('.');
	if (start == std::string::npos || dot == std::string::npos || dot <= start + 4)
		return image;
	return image.substr(start + 4, dot - start - 4);
}

int FindByCode(const std::string& code)
{
	if (code.empty())
		return -1;
	for (int i = 0; i < kCount; ++i)
		if (Code(i) == code)
			return i;
	return -1;
}

int DefaultStage()
{
	return FindByCode(Settings::settingsIni.defaultStage);
}

void SetDefaultStage(int i)
{
	const std::string code = i >= 0 && i < kCount ? Code(i) : std::string();
	Settings::settingsIni.defaultStage = code;
	Settings::changeSetting("DefaultStage", code);
	LOG(1, "[StageCatalog] default stage: %s\n", code.empty() ? "none" : Get(i).name);
}

int RowFirst(int i)
{
	const Stage& s = Get(i);
	if (s.hiddenStageId >= 0)
		return i;
	const int first = Find(s.x, 0);
	return first >= 0 ? first : i;
}

int RowSize(int i)
{
	const Stage& s = Get(i);
	if (s.hiddenStageId >= 0)
		return 1;
	int n = 0;
	for (int j = 0; j < kCount; ++j)
		n += kStages[j].hiddenStageId < 0 && kStages[j].x == s.x;
	return n;
}

// ---- BBCF_IM\stage_select.ini: the picker's view and the usage counts ----
//   [View]  Grouped=1
//   [Usage] <stage code>=<times decided>
namespace
{
	bool g_prefsLoaded = false;
	bool g_grouped = true;
	std::map<std::string, int> g_usage;   // by Code()

	std::string PrefsPath() { return GamePath("BBCF_IM/stage_select.ini"); }

	void LoadPrefs()
	{
		if (g_prefsLoaded)
			return;
		g_prefsLoaded = true;
		std::ifstream file(PrefsPath());
		std::string line, section;
		while (std::getline(file, line))
		{
			while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
				line.pop_back();
			if (line.empty() || line[0] == ';')
				continue;
			if (line[0] == '[')
			{
				section = line;
				continue;
			}
			const size_t eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
			if (section == "[View]" && key == "Grouped")
				g_grouped = atoi(value.c_str()) != 0;
			else if (section == "[Usage]" && FindByCode(key) >= 0 && atoi(value.c_str()) > 0)
				g_usage[key] = atoi(value.c_str());
		}
	}

	void SavePrefs()
	{
		std::ofstream file(PrefsPath(), std::ios::trunc);
		if (!file)
		{
			LOG(1, "[StageCatalog] could not write stage_select.ini\n");
			return;
		}
		file << "; The stage picker: its view, and how many times you decided each stage at character select.\n";
		file << "[View]\nGrouped=" << (g_grouped ? 1 : 0) << "\n[Usage]\n";
		for (const auto& entry : g_usage)
			file << entry.first << "=" << entry.second << "\n";
	}

	void RecordDecision(int i)
	{
		LoadPrefs();
		const std::string code = Code(i);
		const int count = ++g_usage[code];
		SavePrefs();
		LOG(1, "[StageCatalog] stage decided: %s (%s), %d time(s) so far\n", Get(i).name, code.c_str(), count);
	}

	// Offline the local player always decides; online the side the game takes the stage from
	// (RebellionIII asks the game, FUN_0060B450), never a spectator.
	bool ThisSideDecidesStage()
	{
		RoomManager* room = g_interfaces.pRoomManager;
		if (!RebellionIII::OnlineNow())
			return true;   // also a local match played while a ranked entry waits
		if (!room->GetThisPlayerRoomMemberEntry() || room->IsThisPlayerSpectator())
			return false;
		return RebellionIII::ThisSideDecides();
	}
}

int UsageCount(int i)
{
	LoadPrefs();
	const auto it = g_usage.find(Code(i));
	return it == g_usage.end() ? 0 : it->second;
}

std::vector<int> FrequentStages()
{
	LoadPrefs();
	std::vector<int> out;
	for (int i = 0; i < kCount; ++i)
		if (UsageCount(i) > 0)
			out.push_back(i);
	std::stable_sort(out.begin(), out.end(), [](int a, int b) { return UsageCount(a) > UsageCount(b); });
	return out;
}

void ForgetUsage(int i)
{
	LoadPrefs();
	if (g_usage.erase(Code(i)))
		SavePrefs();
}

void ClearUsage()
{
	LoadPrefs();
	g_usage.clear();
	SavePrefs();
}

bool GroupedView()
{
	LoadPrefs();
	return g_grouped;
}

void SetGroupedView(bool grouped)
{
	LoadPrefs();
	if (g_grouped == grouped)
		return;
	g_grouped = grouped;
	SavePrefs();
}

void TickDecisions()
{
	// While character select is up (in a mode with a stage select: the mod's hook only finds
	// the table there), remember the stage under the cursor and whether this side decides it.
	// When it ends, the stage counts once the versus screen or the match comes up; going back
	// to a menu instead drops it.
	static bool onCss = false;
	static int lastStage = -1;
	static bool lastDecides = false;
	static int pending = -1;
	static unsigned long long pendingSince = 0;
	if (!g_gameVals.pGameState || !g_gameVals.pGameMode)
		return;
	const int state = *g_gameVals.pGameState;
	const int mode = *g_gameVals.pGameMode;
	const bool stageModes = mode == GameMode_Versus || mode == GameMode_Training || mode == GameMode_Online;
	if (state == GameState_CharacterSelectionScreen && stageModes && g_gameVals.stageSelect_X && g_gameVals.stageSelect_Y)
	{
		onCss = true;
		lastStage = Find(*g_gameVals.stageSelect_X, *g_gameVals.stageSelect_Y);
		lastDecides = ThisSideDecidesStage();
		pending = -1;
		return;
	}
	if (onCss)
	{
		onCss = false;
		if (lastStage >= 0 && lastDecides)
		{
			pending = lastStage;
			pendingSince = GetTickCount64();
		}
	}
	if (pending < 0)
		return;
	if (state == GameState_VersusScreen || state == GameState_InMatch)
	{
		RecordDecision(pending);
		pending = -1;
	}
	else if (state == GameState_MainMenu || state == GameState_Lobby || GetTickCount64() - pendingSince > 60000)
		pending = -1;
}
}
