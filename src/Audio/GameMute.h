#pragma once

// The mute-the-whole-game hotkey (Hotkey_MuteGame, Ctrl+F12 by default): every sound the game
// makes - effects, voices, the BGM and the Jukebox, which plays through the game's own BGM
// player - goes through BBCF's one XAudio2 engine, so muting this process's audio session in
// the Windows mixer silences all of it at once, and nothing inside the game changes.
//
// Not saved: a fresh game always starts with sound. If a game was closed (or crashed) while
// muted, the next one unmutes the session at boot, because Windows can remember a program's
// mixer state from one run to the next.
namespace GameMute
{
	void Toggle();
	bool IsMuted();
	// Once per rendered frame (WindowManager): the boot-time unmute check.
	void Tick();
}
