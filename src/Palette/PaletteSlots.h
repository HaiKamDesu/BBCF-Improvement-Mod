#pragma once

// More colour slots per character (setting PaletteSlotCount: 24 = the game's own, 48 or 100).
//
// The game offers 24 colours. The limit lives in a handful of immediates in character select
// (the colour cursor's wrap, the preview bake's colour count and loop end) and in the colour
// unlock check, which says "locked" for anything past 24. Geo's "Increase Palette Limit" exe patch
// changes exactly those; this does the same in memory at boot, byte-checked, so the user's exe is
// never modified. docs/Decompilation/Palettes.md, "More colour slots", has the sites.
//
// The extra colours need palettes. char_XX_pal.pac holds 26 colours (x 8 files); a battle lookup
// past the container's entries falls back to sub 0 for every file. So at every battle load the
// player containers are made big enough for N colours and every entry past the pac's own is filled
// with a copy of colour 1 (file for file, through the game's own PaletteContainerAddEntry). The
// mod's custom-palette machinery then writes a palettes.ini palette into colour 30 exactly as it
// does into colour 5. Unassigned extra colours look like colour 1.
//
// Online: an extra colour never goes on the wire. The char-select message (Room_SendCharSelect)
// carries colour 1 in its place, exactly what a vanilla player who picked colour 1 sends, so every
// peer and spectator (vanilla, any mod version, any slot count) plays it as colour 1, and the room
// authority's mirror check sees colour 1 too (a vanilla opponent on colour 1 of the same character
// gets colour 2 instead of an identical-looking twin). This client remembers the pick and puts its
// palettes.ini palette on top at match init; the palette sync sends that palette's data (never an
// index) to mod players. (Even raw, the game clamps colours >= 24 to colour 1 in
// Desc_ApplyToLiveSlots on every client, so an older build that sent one could not desync anyone.)
// Replays play extra colours as colour 1.
namespace PaletteSlots
{
	const int kVanillaCount = 24;
	const int kMaxCount = 100;

	// Writes the character select / unlock immediates and installs the two battle hooks when the
	// setting asks for more than 24. Every original byte is checked first; any mismatch leaves the
	// game untouched (24 colours) and says why once. Call once, after the other hooks are placed.
	void ApplyAtBoot();

	// Colour slots per character this session: 24, or 48/100 once the boot patch went in. Before
	// ApplyAtBoot it reports what the setting asks for (so palettes.ini read at boot keeps them).
	int Count();
	bool IsExtended();
	// More than 24 was asked for, but this game build's bytes did not match (DEBUG.txt says where).
	bool WasRefused();

	// GetPalBaseAddresses (PaletteContainerLoad): the capacity to give a player's palette
	// container. Unchanged unless extended and the request looks like a character's pal.pac.
	unsigned ContainerCapacity(unsigned requested);

	// After LoadCharResources added the pac's entries to a player container: fills the rest up to
	// Count() colours with copies of colour 1. `fpacReader` is the loop's pal.pac reader.
	void FillExtraEntries(char* owner, void* fpacReader);

	// Online char-select message about to be sent for `side`: an extra colour in *colourArg is
	// replaced with colour 1 and remembered for this client's match init.
	void OnSendCharSelect(int side, int* colourArg);
	// Before every match init: only an online match may use the colours captured above.
	void BeginMatch(bool online);
	// Character select: forget the last online match's pick.
	void OnCharacterSelect();

	// The palettes.ini slot (0-based) to use for this side's native colour. Online, colour 1 maps
	// back to the extra colour this client picked and sent as colour 1.
	int IniSlotFor(int side, int nativeColour);
}
