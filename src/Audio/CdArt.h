#pragma once

#include "imgui.h"

#include <functional>
#include <string>
#include <vector>

// The Jukebox's own CD pictures (2026-12-17; a layer editor since 2026-12-18, Kam: "an actual
// image editor that is easy to use, with orderable layers... the frame is always there for
// every cd, can't turn it off").
//
// A CD picture is the game's music-menu panel (512x256, see MusicCatalog). It is either
//   - a vanilla CD: one of the game's CD pictures as it is, or
//   - custom: any number of layers, bottom to top, with the game's frame (chara_bgm_waku)
//     always drawn over them (not a layer; every CD has it, so they all belong together).
// Layer types: a solid colour, a gradient (linear or radial, 2+ stops), a character's crest, the
// duets' VS mark, an image of the user's (a PNG keeps its see-through parts), one of the game's
// CD pictures, and the game's disc (chara_bgm_base). Each has a place (move, scale, turn, slant,
// flip), an opacity, a colour (a tint for the pictures) and can be clipped to the disc's
// half-moon (mask_blazon2; a game CD to the disc's outline, so its own rim stays).
//
// Composed on a background thread into the same 256x128 picture every place draws (the shelf,
// Now playing, the CD's options), and kept. What other players get with a shared song is that
// one flat picture, never the layers (MusicShare: a small JPEG + its see-through mask).
namespace CdArt
{
	// Where a layer sits, from where its type puts it (all zero / one = there): x / y move its
	// centre by a fraction of the panel's width / height, sx / sy scale it (negative = flipped),
	// angle turns it (degrees, clockwise), skew slants it (degrees, its top to the left).
	struct Transform
	{
		float x = 0.0f, y = 0.0f, sx = 1.0f, sy = 1.0f, angle = 0.0f, skew = 0.0f;
		bool IsDefault() const { return x == 0.0f && y == 0.0f && sx == 1.0f && sy == 1.0f && angle == 0.0f && skew == 0.0f; }
		bool operator==(const Transform& o) const { return x == o.x && y == o.y && sx == o.sx && sy == o.sy && angle == o.angle && skew == o.skew; }
	};

	enum LayerType { Layer_Solid = 0, Layer_Gradient, Layer_Crest, Layer_Vs, Layer_Image, Layer_GameCd, Layer_Disc, Layer_Count };

	struct Stop
	{
		float pos = 0.0f;              // 0..1 along the gradient
		unsigned int colour = 0xFFFFFFFFu;   // 0xAARRGGBB (alpha: see-through)
		bool operator==(const Stop& o) const { return pos == o.pos && colour == o.colour; }
	};

	struct Layer
	{
		int type = Layer_Solid;
		std::string name;              // "" = its type's name
		bool visible = true, locked = false;
		float opacity = 1.0f;
		bool clip = true;              // only inside the disc
		Transform t;
		unsigned int colour = 0xFFFFFFFFu;   // Solid: the colour; the rest: a tint multiplied in
		int gradient = 0;              // 0 linear (along the box's width), 1 radial (from its centre)
		std::vector<Stop> stops;       // Gradient, sorted by pos
		int character = 0;             // Crest: CharIndex
		int song = -1;                 // GameCd: the song's id (MusicCatalog::Track::id)
		std::string image;             // Image: the file

		bool operator==(const Layer& o) const
		{
			return type == o.type && name == o.name && visible == o.visible && locked == o.locked && opacity == o.opacity && clip == o.clip
				&& t == o.t && colour == o.colour && gradient == o.gradient && stops == o.stops && character == o.character && song == o.song
				&& image == o.image;
		}
		bool operator!=(const Layer& o) const { return !(*this == o); }
		// Of what it draws (not its name, not locked): equal hashes draw the same.
		unsigned long long Hash() const;
		// Whether it has a place to move (a solid colour fills everything).
		bool HasTransform() const { return type != Layer_Solid; }
	};

	// A new layer of that type as the editor adds it (for the CD of `charIndex`).
	Layer NewLayer(int type, int charIndex);
	const char* TypeName(int type);   // English, for L()

	enum Mode { Mode_Custom = 0, Mode_Vanilla = 1 };

	struct Design
	{
		int mode = Mode_Custom;
		int vanilla = -1;              // Mode_Vanilla: the game CD's song id
		std::vector<Layer> layers;     // bottom first

		// "v=2;k=v;...": what jukebox.ini and the Jukebox files keep. Version 1 texts (the
		// composer of 12-17: fixed layers) and their keys are read into the same layers.
		// Unknown keys are skipped, so a later version can add some.
		std::string Serialize() const;
		static bool Parse(const std::string& text, Design& out);
		bool operator==(const Design& o) const { return mode == o.mode && vanilla == o.vanilla && layers == o.layers; }
		bool operator!=(const Design& o) const { return !(*this == o); }
		// The image files it draws ("" left out), bottom first. Hidden layers too (they are
		// kept, copied and exported with it).
		std::vector<std::string> Images() const;
		// Changes every image path (copying into the mod's folder, packing into a file...). An
		// image `fn` returns "" for is left empty: the layer draws nothing.
		void MapImages(const std::function<std::string(const std::string&)>& fn);
		// The image the picture shows most: the topmost visible image layer ("" for none).
		const Layer* MainImage() const;
	};

	// A picture and its framing as the Jukebox kept them before layers (one picture in the
	// half-moon, over the disc): the same CD.
	Design FromPicture(const std::string& image, float zoom, float x, float y);
	// The game's CD picture for that song id, as it is (a vanilla CD).
	Design LikeGame(int songId);
	// Laid out like Rebellion III's CD (a character CD): the disc in the character's colour,
	// their crest, the picture in front.
	Design LikeCharacter(int charIndex, const std::string& image);

	// ---- Where a layer is drawn --------------------------------------------------------------
	// The layer's own picture size (source pixels) and the 2x3 matrix from it (its centre at
	// 0, 0) to the panel at full size (kW x kH); false while its source is not there yet (a
	// crest or an image being read). For a gradient: the panel's size. Background threads (it
	// may read the game's archive or decode the image); the editor asks LayerFrameCached.
	struct Frame { float w = 0, h = 0; float m[6] = { 1, 0, 0, 1, 0, 0 }; };   // x' = m0 x + m1 y + m4, y' = m2 x + m3 y + m5
	bool LayerFrame(const Layer& layer, Frame& out);
	// The same from what has been read already (never reads): the drawing thread. False until
	// the layer's picture has been composed once.
	bool LayerFrameCached(const Layer& layer, Frame& out);
	// The matrix for `t` given the layer's base placement (what LayerFrame uses).
	void MakeMatrix(const Transform& t, float baseScale, float baseX, float baseY, float m[6]);
	// Its base placement (scale, centre on the panel), for the transform tools.
	bool LayerBase(const Layer& layer, float* w, float* h, float* scale, float* cx, float* cy, bool cachedOnly);

	// ---- Composed pictures -----------------------------------------------------------------
	// `design`'s images as full paths. `owner` names what it is for (a CD key): while a new
	// design for it is being composed, its last picture is drawn. False while there is none.
	// `key` is design.Serialize() (kept by the caller: it is asked for every frame).
	bool Draw(ImDrawList* draw, const Design& design, const std::string& key, const std::string& owner, const ImVec2& min, const ImVec2& max);
	// Composes it now (background), so it is there the first time it is drawn.
	void Prebuild(const Design& design);
	// Reads the pictures composed in earlier sessions (cache\cd_art.bin) on the background I/O
	// thread, ahead of any Prebuild. Once per session; later calls do nothing.
	void PreloadCache();
	// The picture as it is sent with a shared song (256x128). Composes on the calling thread:
	// call off the game thread.
	bool ComposeShare(const Design& design, std::vector<unsigned int>& out);
	// At full size (512x256, 0xAARRGGBB), for saving as a PNG. Calling thread: off the game's.
	bool ComposeFull(const Design& design, std::vector<unsigned int>& out, int* w, int* h);

	// ---- The flat picture that travels with a shared song ----------------------------------
	// 256x128 0xAARRGGBB -> a JPEG of its colours and its see-through mask, deflated, at most
	// kShareMaxBytes (the JPEG's quality steps down until it fits). False when it cannot be
	// made to fit. Background threads (GDI+).
	constexpr size_t kShareMaxBytes = 24 * 1024;
	bool EncodeShare(const std::vector<unsigned int>& pixels, int w, int h, std::vector<unsigned char>& out);
	bool DecodeShare(const unsigned char* data, size_t size, int w, int h, std::vector<unsigned int>& out);
	// 0xAARRGGBB pixels as a PNG file.
	bool WritePng(const std::string& path, const std::vector<unsigned int>& pixels, int w, int h);

	// ---- The editor's preview ----------------------------------------------------------------
	// The latest design asked for is composed on a thread of its own (older ones are skipped),
	// at full size for the canvas and at the size every place draws. `focus` is the layer being
	// edited (-1 none): the layers under it and over it are kept composed, so moving it only
	// composes it. Call when the design changed (`generation` counts changes; asking again with
	// the same one does nothing). `upToDate` is false while a newer design is being composed.
	void PreviewRequest(const Design& design, unsigned int generation, int focus);
	ImTextureID PreviewPicture(bool full, int* w, int* h, bool* upToDate = nullptr);
	// How long the last preview took to compose (ms), and with how many layers composed.
	void PreviewStats(unsigned int* ms, int* composedLayers);
}
