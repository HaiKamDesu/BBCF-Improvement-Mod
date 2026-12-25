#pragma once
#include "imgui.h"
#include "Palette/PaletteSlots.h"

// A character in one of the game's own colours, by colour slot: the number the character select
// picks and the replay header stores (0x3BC / 0x428, 0..23, or up to 99 with more colour slots; docs/Decompilation/ReplayHeader.md).
// For showing what colour someone plays (replay database, profiles, match history).
//
// The picture is the palette thumbnail sprite (PaletteThumbnails, the same idle pose CharacterIcon
// draws in colour 1) run through file 0 of entry "<tag>NN_00.hpl" in data\Char\char_<tag>_pal.pac.
// The replay database website ships the same pictures (its tools/make_colour_sprites.py), so the
// two match.
//
// The archive is read on BackgroundIo the first time a character is asked for (all its colours at
// once, ~10-30 KB each) and kept; until then the calls below return nothing / draw colour 1.
// Render thread only (the texture calls are PaletteThumbnails', with its rules).
namespace ColourSlotArt
{
	// Any slot a replay header can name with more colour slots (PaletteSlots): the archive holds
	// 26, and a slot it does not have draws colour 1, which is also what a replay plays it as.
	const int kSlotCount = PaletteSlots::kMaxCount;

	// The colour's 1024 bytes of BGRA (a palette's file0, what PaletteThumbnails::Get takes);
	// nullptr while the archive loads, or when the slot or the archive is not there.
	const char* Palette(int character, int slot);

	// The texture of `character` in colour `slot`, sized via outWidth/outHeight; 0 while loading
	// or when this build has no sprite for the character. Only call while drawing.
	ImTextureID Get(int character, int slot, int* outWidth, int* outHeight);

	// CharacterIcon::Draw in colour `slot`: fitted into the box, standing on its bottom edge,
	// facing left (flipped: right). Draws colour 1 while the colour loads.
	void Draw(ImDrawList* draw, int character, int slot, ImVec2 min, ImVec2 max, bool flipped = false);

#ifdef BBCF_DEV_TOOLS
	// TestLink "ui.colours <character> [slot]": a window with every colour of the character (or
	// just that slot), for checking the pictures in game; "ui.colours -1" closes it. Call once a
	// frame between NewFrame and Render.
	void DrawTestPreview();
#endif
}
