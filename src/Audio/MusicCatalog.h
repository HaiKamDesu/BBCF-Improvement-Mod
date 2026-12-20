#pragma once

#include "imgui.h"

#include "Game/GameArchive.h"

#include <memory>
#include <string>
#include <vector>

// The songs character select's music menu can offer, with the titles and panel art the game's
// own menu uses (2026-12-13). Worked out from BBCF.exe (docs/Decompilation/MusicSelect.md):
// - The menu is a list of rows { key, id column 0, id column 1, in use, default column }
//   (stride 0x14 from +0x08 of the music cursor block; row count at +0x594). Column 1 is the
//   CF version, column 0 the older version bought in the shop.
// - Which rows exist depends on unlocks: shop purchases (old versions), owning a character
//   (their theme), and a story progress flag (THE WORLD END, HAKAISHIN). Every song's audio
//   ships with the game regardless.
// - Art: no per-song jackets. The panel is drawn by the character select's UI script: a
//   half-moon tinted in the character's colour with their crest and their select portrait
//   cropped to the moon, a duet split between two portraits with a VS mark, everything else a
//   fixed picture (data/ETC/char_select_simg.pac > fhd_ads.pac, chara_bgm_<name>.hip). The mod
//   composes the same picture from the same files with the script's numbers.
namespace MusicCatalog
{
	enum Unlock { Unlock_Always, Unlock_Shop, Unlock_Character, Unlock_Progress, Unlock_Other };

	struct Track
	{
		int key;            // the menu row's song key
		int row, column;    // where it sits with everything unlocked
		int id;             // BGM track id (0x200 = Auto, 0x100 = Random)
		const char* title;
		const char* art;    // panel: "base" (character theme), "duet", or a chara_bgm_<art> panel
		int charA, charB;   // CharIndex of the character(s) on the panel, -1 = none
		Unlock unlock;
		bool oldVersion;
		const char* file;   // .pac in data/Sound/BGM, "" for Auto / Random
	};

	// Starts building / reading the pictures now (background), so they are there when a
	// picker opens.
	void Preload();

	int Count();

	// The Jukebox track that plays this song as the game would: its replacement's when it is
	// replaced, else the shipped file's (or Rebellion III's own). -1 for Auto / Random.
	int JukeboxTrackId(int i);
	const Track& Get(int i);
	int FindById(int id);

	// The song's picture exactly as the character select's BGM panel draws it (0 until built;
	// the first call starts building them all, in the background). Only while drawing.
	ImTextureID Picture(int i, int* w, int* h);
	// Draws it into a box (a plain panel while it is being built).
	// True when the picture itself was drawn (false: the plain panel while it loads).
	bool DrawArt(ImDrawList* draw, int i, const ImVec2& min, const ImVec2& max);

	// Music sharing: a CD's picture as sent, at half the panel's size (0xAARRGGBB).
	constexpr int kShareArtW = 256, kShareArtH = 128;

	// The character select music menu, while it is built.
	bool MenuReady();
	int SelectedId();         // -1 when not built; Rebellion III's mod id when that is the choice
	int RawSelectedId();      // the id in the game's cell under the cursor
	bool InMenu(int id);
	// Moves the cursor to the song. When the menu does not have it (not unlocked on this save)
	// and addIfMissing is set, the song's row is added first, the way the game adds a row.
	bool Select(int id, bool addIfMissing);

	// The default song (setting DefaultMusic), -1 when there is none.
	int DefaultTrack();
	void SetDefaultTrack(int id);

	// The file playing instead of this song through Music replacement, "" when none.
	std::string ReplacedWith(int i);
	// Not on this save's music menu (not unlocked); picking it adds it.
	bool IsLocked(int i);

	// What CD pictures are made of, for the Jukebox's own CD pictures (Audio/CdArt). Every
	// function reads the game's archive the first time: background threads only.
	namespace Parts
	{
		constexpr int kW = 512, kH = 256;   // the panel, at its full size
		// A fixed part of data/ETC/char_select_simg.pac > fhd_ads.pac, by its name without
		// "chara_bgm_": "base" (the disc), "waku" (the frame), "mask_blazon2" (the half-moon
		// pictures are clipped to), "vs" (the duets' VS mark). Centred on the panel when drawn.
		// Null when missing. Lives for the process.
		const GameArchive::Image* Fixed(const char* name);
		// A song's panel exactly as the game draws it, at full size (kW x kH). A few are kept.
		std::shared_ptr<const GameArchive::Image> FullPanel(int index);
		// The character's crest as the game ships it (1024x1024), at full alpha; null when it
		// cannot be read. CrestPlacement: where the character CDs put its centre on the panel
		// (kW x kH) and at what scale.
		std::shared_ptr<const GameArchive::Image> CrestImage(int charIndex);
		void CrestPlacement(int charIndex, float* cx, float* cy, float* scale);
		// The colour the character's CD is tinted with (0xFFRRGGBB).
		unsigned int Tint(int charIndex);
		// A png/jpg/bmp with Windows' own decoder, at most 4096 a side.
		bool DecodePicture(const std::string& path, GameArchive::Image& out);
	}
}
