#pragma once

// Santa hat editor (developer builds only, BBCF_DEV_TOOLS): every sprite one character's
// scripts draw, put together from the game's own archives the way the game does (jonbin chunks
// cut out of HIP images), for the editor to show. Read-only: nothing is ever written back.
#ifdef BBCF_DEV_TOOLS

#include <string>
#include <vector>

namespace HatSprites
{
	struct Sprite
	{
		std::string name;    // "kk000_00": what CharData+0x1338 holds while it is drawn
		std::string group;   // "kk000": the animation it belongs to (the name up to '_')
		int w = 0, h = 0;              // the opaque part of the sprite
		int originX = 0, originY = 0;  // where sprite space (0, 0), the entity's position, is in it
		std::vector<unsigned char> rle;   // palette indices as (value, count) pairs, 0 = transparent
		bool hasHead = false;          // the topmost hurtbox (usually the head), sprite space
		float headX = 0.0f, headTop = 0.0f;
		// The first jonbin chunk's rectangle as the game draws it (sprite space): its destination,
		// cut down to the part of the image the HIP file stores. HatRenderer finds that chunk among a
		// fighter's draw commands to see whether the game drew the sprite somewhere else (a sprite
		// offset, see docs/Decompilation/SpriteRendering.md) and moves the hat with it.
		float chunkX0 = 0.0f, chunkY0 = 0.0f, chunkX1 = 0.0f, chunkY1 = 0.0f;
	};

	struct Character
	{
		std::string tag;
		std::vector<Sprite> sprites;   // sorted by name, so an animation's frames are together
		unsigned int palette[256] = {};   // 0xAARRGGBB, colour 1 of the game's own palettes
		unsigned int loadMs = 0;
		std::string error;
		int Find(const std::string& name) const;   // -1 when it is not one of them
	};

	// Starts loading the character's sprites on BackgroundIo (once). Returns the loaded
	// character, or nullptr while it loads. A failed load has no sprites and says why in error.
	const Character* Get(const std::string& tag);
	bool Loading(const std::string& tag);

	// The sprite's palette indices, w * h, row by row.
	void Decode(const Sprite& sprite, std::vector<unsigned char>& out);
}

#endif
