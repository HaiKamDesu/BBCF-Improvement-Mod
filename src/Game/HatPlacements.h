#pragma once

// Where the in-game hats sit: one skeleton (Hat::Placement) per sprite.
//
// Release builds draw only the placements the mod ships: Kokonoe's, reviewed in the developer
// hat editor and compiled in (src/Game/HatShipped_kk.inc, made by tools/hat/make_shipped_hats.py
// from resource/hats/kk.txt). Only "done" hats ship; a "hidden" sprite (no head showing) or one
// nobody reviewed has no row, so nothing is drawn on it.
//
// Developer builds (BBCF_DEV_TOOLS): a local BBCF_IM\HatPlacements\<tag>.txt, the file the editor
// edits, overrides the shipped table for that character ("done" hats only, as edited live), so the
// editor keeps working and other characters can be done later. Without a local file they draw
// exactly what a release draws.
#include "Overlay/Window/HatEditor/HatModel.h"

#include <functional>
#include <string>

namespace HatPlacements
{
	// The hat to draw on the sprite ("kk000_00", character tag "kk"); false = no hat.
	bool Find(const std::string& tag, const char* sprite, Hat::Placement* out);

	// The rectangle the game draws the sprite's first jonbin chunk in (sprite space x0, y0, x1, y1,
	// cut down to the part of the image the HIP stores). HatRenderer looks for that chunk among the
	// game's draw commands. False = not known.
	bool FirstChunk(const std::string& tag, const char* sprite, float rect[4]);

	// Where the sprite's image canvas (0, 0) lands in sprite space, and the size of the first chunk's
	// source rectangle (drawn at its own size): the character select draws that chunk of the idle
	// frames (char_select_dot.pac has the same HIPs). False = not known.
	bool CanvasOrigin(const std::string& tag, const char* sprite, float* x, float* y, float* w, float* h);

	// Every shipped placement of a character, in sprite order; returns how many.
	int ForEachShipped(const std::string& tag, const std::function<void(const char* sprite, const Hat::Placement& p)>& fn);
}
