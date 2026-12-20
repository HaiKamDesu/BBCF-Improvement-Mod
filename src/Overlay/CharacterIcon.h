#pragma once

#include "imgui.h"

// A character's idle sprite (the palette editor's thumbnails, in the default colours), fitted
// into a box and standing on its bottom edge; a plain tile with the character's initials when
// this build has no sprite for it. The art faces left; flipped mirrors it (facing right).
namespace CharacterIcon
{
	// hatMinWidth: the seasonal hat at least this wide (Seasonal::HatOnSprite), 0 = only when it fits.
	void Draw(ImDrawList* draw, int character, ImVec2 min, ImVec2 max, bool flipped = false, float hatMinWidth = 0.0f);
}
