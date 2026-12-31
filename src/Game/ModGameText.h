#pragma once

#include <string>

// The mod's own text in the game's own UI (message windows and anything else that draws a
// localize id).
//
// The game turns a text id into UTF-16 through Localize_Helper (0x006B2070), a binary search of
// its loaded text table. One hook on it answers ids that start with "BBCFIM_" from a small table
// the mod fills; every other id goes to the game's lookup unchanged.
namespace ModGameText
{
	// Hooks Localize_Helper once; later calls do nothing. Returns false (and leaves the game
	// vanilla) if the function is not the code this was written against.
	bool Install();

	// Sets the text the game gets for `key` (must start with "BBCFIM_", at most 63 characters,
	// as a message window copies the id into a char[64]). `utf8` is folded to what the English
	// game font can draw: accented Latin letters lose the accent, other non-ASCII characters are
	// dropped. "^n;" is the game's line break. Up to 16 keys; the buffer of a key never moves,
	// so text already on screen stays valid when it is set again. Game thread only.
	void Set(const char* key, const std::string& utf8);
}
