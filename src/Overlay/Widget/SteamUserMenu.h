#pragma once

#include <cstdint>
#include <string>

// The one right-click menu of a Steam user, wherever the mod shows a player: their Steam profile,
// add friend, copy ID / name; their replay database profile, their replays, the replays against
// you; a Ghost Bot of them; blocking their palettes; bringing them back into the ranked / room
// list when the list's filters hid them. Only what applies is shown; what applies but cannot be
// done now is greyed out with the reason on hover. For yourself, only what makes sense.
//
// Every action is one the mod already has (the Steam overlay, the replay database window, the
// Ghost Bots page, the palette block list): the menu asks nothing new of any server.
//
// Usage: draw the name / avatar / row as an item, then call Attach right after it. A row drawn
// with the draw list only can use AttachWhen with its own hover test.
namespace SteamUserMenu
{
	enum Flags
	{
		Flags_None = 0,
		Flags_NoProfile = 1 << 0,   // already on their replay database profile
		Flags_CharacterReplays = 1 << 1,   // "Their replays" of `character` only (the database's pages)
	};

	// Opens the menu on a right-click of the last item. Also draws it while it is open (any
	// Attach / Open call of the same popup level does, once a frame).
	void Attach(uint64_t steamId, const std::string& name, int character = -1, int flags = Flags_None);
	// Same, with the caller's own hover test (part of a row, a rect drawn with the draw list).
	void AttachWhen(bool hovered, uint64_t steamId, const std::string& name, int character = -1, int flags = Flags_None);
	// Opens the menu now (a "..." button, a left click).
	void Open(uint64_t steamId, const std::string& name, int character = -1, int flags = Flags_None);
	// A small "..." button that opens the menu. True when it was clicked.
	bool MoreButton(const char* id, uint64_t steamId, const std::string& name, int character = -1, float side = 0.0f);
	// Draws the menu if it is open at this popup level (Attach and Open do it already).
	void Draw();

	// Only the items, inside a popup or menu the caller already has open.
	void Items(uint64_t steamId, const std::string& name, int character = -1, int flags = Flags_None);

	// This PC's Steam ID, 0 without Steam.
	uint64_t SelfId();
}
