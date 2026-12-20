#pragma once

// Connection badges as milliseconds (setting ConnectionBadgeShowsMs).
//
// The game shows a player's connection as a 0-4 badge: an image from icon.hip (cells 0x30..0x34)
// chosen by Net_RttToDelayTier from the lobby ping in ms. With the setting on, each badge is
// drawn as the ping itself ("45ms") in the badge's colour, with the game's own text routine, so
// it fades and scrolls with the screen like the badge did.
//
// How: at each badge site the rel32 of the tier call is redirected to a stub that remembers the
// ping, and the rel32 of the following Icon_Draw call to a stub that draws the text instead.
// The functions themselves are untouched, so the tier keeps driving the automatch filter and
// the join requirement checks exactly as in vanilla. Display only: nothing is sent or changed
// in any game state. See docs/Decompilation/Lobby_F_MatchmakingUI.md "Connection (Delay) badges".
namespace ConnectionBadgeMs
{
	// Byte-checked, once at hook time. A site that does not match this build stays vanilla.
	void InstallGamePatches();
}
