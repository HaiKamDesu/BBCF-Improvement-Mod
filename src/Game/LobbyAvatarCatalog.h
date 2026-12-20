#pragma once

#include "imgui.h"

#include <string>
#include <vector>

// The network lobby avatar (the chibi you walk around the lobby with) as the game itself draws
// it: the 48 characters, their 4 colours, and the accessories, by the game's own pictures and
// names, for the Online page's avatar maker (2026-12-16).
//
// Where everything comes from (docs/Decompilation/LobbyAvatar.md has the reverse engineering):
// - Bodies: data/ETC/lobby_dot.pac > palimg_fhd_hds.pac > lobbyav_<tag>_<pose>.hip, 256x256
//   palette HIPs (encoding 0x01) whose art is a crop inside the canvas. <tag> is the exe's icon
//   table (0x9F1EB0, icon 0 = "rg" ... 47 = "cj"), <pose> its pose table (0xA0A3A0).
// - Colours: lobby_dot.pac > paldata_fhd_hds.pac > pal_<tag>0<colour>.hpl (256 BGRA entries;
//   entry 0 is the transparent key).
// - Accessories: data/ETC/lobby_acc.pac > fhd_hds.pac > <id + 1000>_avtacc.hip (BGRA runs).
// - Where an accessory sits: data/ETC/lobby_acc_bin.pac > accbin.pac > AvtAccPoint/Base/Info.bin,
//   read the way AvatarAccessoryDraw (0x73C2C0) reads them.
// - Names: data/dcc/eng/dccdat.pac > dcc.dcc (the D-Code item tables: avatars are category 2,
//   accessories category 3) keyed into data/dcc/eng/dcc_text1.pac > string.atf, the text the
//   game's own Avatar Select and Accessories Select screens show.
// Read once, in the background, the first time something asks; nothing is ever written.
namespace LobbyAvatarCatalog
{
	constexpr int kCharacters = 48;   // icon 0..47 (MAX_AvatarIcon + 1)
	constexpr int kColours = 4;       // colour 0..3 (MAX_AvatarColor + 1)

	// The poses the maker uses, as indices into the game's pose table (they also index the
	// accessory placement tables, one entry per pose).
	enum Pose
	{
		Pose_Stand = 1,    // def00: the one the game's own select screens draw
		Pose_Blink = 2,    // def01
		Pose_Smile = 7,    // smile00
		Pose_Win = 11,     // win00
	};

	// Starts the background load (once). Everything below returns empty/0 until it is done.
	void Preload();
	bool Settled();      // the load has finished, whether or not it worked
	bool Available();    // it worked: pictures and placement tables are there

	// The game's names. Empty when the names could not be read (the pictures may still be there).
	std::string CharacterName(int icon);
	std::string AccessoryName(int id);
	// Every accessory the game has, in its own order (id 0, "Not Shown", first).
	const std::vector<int>& AccessoryIds();

	// The colour that most stands for a character's palette (its outfit's main colour), for
	// swatches. 0 when unknown.
	ImU32 ColourSwatch(int icon, int colour);

	// One picture of the composed avatar, in the body's 256x256 canvas (pixels; the game draws
	// the canvas centred on the avatar's position).
	enum Part { Part_None = -1, Part_Body = 0, Part_Accessory1 = 1, Part_Accessory2 = 2 };
	struct Layer
	{
		ImTextureID texture = 0;
		ImVec2 min, max;     // canvas pixels
		Part part = Part_None;
	};
	// The layers in draw order (accessories flagged "behind" first, then the body, then the rest),
	// textures made as needed: call only while drawing. Returns how many (0..3).
	int Compose(int icon, int colour, int accessory1, int accessory2, int pose, Layer out[3]);
	// Which part is drawn at canvas pixel (x, y): the topmost one that is not transparent there.
	Part HitTest(int icon, int accessory1, int accessory2, int pose, float x, float y);

	// One body or one accessory on its own (the picker's tiles), cropped to the art. Call only
	// while drawing. 0 while loading or when there is no such picture.
	ImTextureID BodyPicture(int icon, int colour, int pose, int* width, int* height);
	ImTextureID AccessoryPicture(int id, int* width, int* height);
}
