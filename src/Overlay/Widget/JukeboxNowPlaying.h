#pragma once

#include "Audio/JukeboxLibrary.h"
#include "imgui.h"

#include <string>

// What the Jukebox shows in more than one place (2026-12-14): a CD's picture, and the "now
// playing" control, the same in the Jukebox, the mod menu's Music card, the game page and the
// in-game window, so every progress bar reads the same clock.
namespace JukeboxUi
{
	// A CD's picture (the user's own, else its music-menu panel), into min..max.
	// True when a picture was drawn (false: the plain panel while it is made).
	bool DrawCdArt(ImDrawList* draw, const JukeboxLibrary::Cd* cd, const ImVec2& min, const ImVec2& max);
	// The same, as the party sees it: a game song in character select's music menu shows the
	// picture the owner gave it while this side listens along (MusicShare::PartyArtState). For
	// the places that show what plays (character select, Now playing), not the shelf.
	bool DrawCdArtAsShared(ImDrawList* draw, const JukeboxLibrary::Cd* cd, const ImVec2& min, const ImVec2& max);
	// The music-menu panel a CD is drawn with (its own, else the Auto panel), -1 none.
	int PanelOf(const JukeboxLibrary::Cd* cd);

	// What is playing now and how far along. `inPlaceOf` is the game song a replacement or a
	// playlist stands in for.
	struct NowState
	{
		std::string key, inPlaceOf;
		double played = 0.0, length = 0.0;
		bool player = false;      // the Jukebox's own playback (out of a match)
		bool random = false;      // key is the song a Random replacement picked for inPlaceOf
		// Bang's theme / an Astral played per player (MusicShare's overlay): the performer's song.
		// title/by name it when it is not a CD here (key empty then).
		bool overlay = false;
		std::string title, by;
		bool Is(const std::string& cd) const { return !cd.empty() && (cd == key || cd == inPlaceOf); }
	};
	NowState NowPlayingState();

	// "1:23" from seconds.
	std::string Time(double seconds);
	// A bar of `width` with "0:42 / 4:19" at its right end, `height` tall (the bar is centred).
	void ProgressBar(const NowState& s, bool active, float width, float height);

	// The control: picture, title and what it is, the buttons (next and shuffle only while a
	// playlist plays; stop while the Jukebox plays in the menus; repeat), the progress bar under
	// all of them, and, with `openJukebox`, a big Jukebox button at the right end.
	// `height` is the picture's height (the control is that tall); 0 = the default.
	// `pin`: a pin button that pins it to (or unpins it from) the bottom of the F1 menu.
	void NowPlaying(const char* id, bool openJukebox, float height = 0.0f, bool pin = false);

	// Opens the Jukebox; `pickForCss` opens it in character select's pick mode (double-click
	// picks the song character select will play).
	void OpenJukebox(bool pickForCss);
}
