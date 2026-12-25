#pragma once

// Remember room settings: the player match "Create room" menu opens with the options the
// player last created a room with, across game restarts, instead of the game's defaults.
//
// It only pre-fills the menu the player then confirms by hand, so nothing goes over the wire
// that the player could not have picked themselves. Ranked never goes through this menu.
// Map and evidence: docs/Decompilation/Lobby_F_MatchmakingUI.md, "Create room menu".
namespace RoomCreationMemory
{
	// Byte-checked: replaces two call instructions in the create-settings screen handler
	// (0x00713150). Does nothing when the game build differs.
	void InstallGamePatches();
}
