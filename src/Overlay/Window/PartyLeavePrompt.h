#pragma once

#include <string>

// "Leave the listening party?" (Kam 2026-12-29: "every action that means leaving a party has that
// warning"). In someone else's listening party, anything that would change the song on this side
// asks first, with the same question as playing a CD there: do it just for me (leave the party),
// ask the owner (a CD only), or cancel. The owner (deciding) and anyone not in a party are never
// asked: the action runs at once, as before. Pausing is not leaving and never asks.
//
// The Next hotkey in a match, with no overlay window using the mouse, does not open the question
// (a modal there needs the mouse in the middle of a fight, and muting the game's input for it
// would leave the player standing still online): the first press says on the toast "press again
// to leave", a second press within 3 s leaves and skips. Anywhere else the question opens; with
// it open for Next, the hotkey again answers "skip it just for me".
namespace PartyLeavePrompt
{
	void NextHotkey();                   // the Next hotkey (F11) and TestLink "jukebox.next"
	void Next();                         // the Now playing widget's Next button
	void Stop();                         // its Stop button
	void PlayCd(const std::string& key); // the Jukebox: double-click, play icons, "Listen"
	void PlayPlaylist(int index);

	// Inside the overlay's ImGui frame, every frame.
	void Draw();
	bool PromptOpen();
	// The game's input is muted while the question is open out of a match (its Esc must not back
	// out of the game's menus); in a match the fight goes on under it.
	bool MutesGame();
}
