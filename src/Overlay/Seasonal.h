#pragma once
#include "imgui.h"

// Seasonal looks for the mod's own windows, by the PC's date:
//   Easter            Good Friday - Easter Monday (worked out for each year)
//   BBCF anniversary  Apr 24 - 28 (BBCF came out on Steam on Apr 26, 2017)
//   Halloween         Oct 24 - Nov 2
//   Christmas         Dec 15 - 26
//   New Year          Dec 27 - Jan 15 (the Christmas look plus the coming year, confetti, fireworks)
//
// Everything is drawn with shapes at run time - no images, no files - so all of it costs a few
// tens of KB of code. It never touches what belongs to the game (rank colours, palettes,
// character colours, the HUD overlays drawn over a match): only the mod's window chrome, its
// accent colour and decorations placed where they cover nothing.
//
// The date is read once, when the mod loads. The only thing that runs on a clock is the
// one-time greeting on the day itself, armed at load when its midnight falls within the
// session and checked with a single tick comparison per frame.
//
// Setting SeasonalThemes: 0 = automatic (by the date), 1 = off, 1 + Theme = always that look
// (2 Christmas, 3 New Year, 4 Easter, 5 BBCF anniversary, 6 Halloween).
// SeasonalSnow: the falling snow / petals / leaves / confetti and the fireworks and bats.
namespace Seasonal
{
	enum Theme
	{
		Theme_None = 0,
		Theme_Christmas,
		Theme_NewYear,
		Theme_Easter,
		Theme_Anniversary,
		Theme_Halloween,
		Theme_Count
	};

	// Once per frame, before any window draws: applies the setting (swapping the ImGui colours
	// when the look changes) and fires the greeting when its moment comes.
	void NewFrame();

	// The look on this frame, and whether there is one.
	Theme Current();
	bool Active();
	// What the PC's date asks for, whatever the setting says.
	Theme DateTheme();
	// The English name of a look ("Christmas", "BBCF anniversary"...), a localization key.
	const char* ThemeName(Theme theme);
	// The look's accent colour (what is blue in the mod's usual look).
	ImVec4 ThemeAccent(Theme theme);
	// The look's window background, for surfaces drawn by hand (the replay database).
	ImVec4 ThemeSurface(Theme theme);
	// The year the New Year look celebrates (next year in December, this year in January).
	int CelebratedYear();
	// How many years BBCF has been out on Steam this year.
	int AnniversaryYears();

	// A blue UI accent (buttons, headings, selection) turned into the look's accent while one is
	// on; any other colour comes back unchanged. For hard-coded accents only - never for colours
	// that mean something (ranks, win rates, character colours, frame data).
	ImVec4 Accent(const ImVec4& normal);
	ImU32 Accent(ImU32 normal);

	// Around a window's contents: Back right after Begin (falling things, under the widgets),
	// Front right before End (the roof decoration and the corner hat). IWindow calls them for
	// every window; windows with their own Begin call them by hand. Small untitled windows (HUD
	// pieces) are left alone.
	void WindowBack();
	// cornerHat false: the roof only (the replay database's window: its logo wears the hat).
	void WindowFront(bool cornerHat = true);

	// ImGui::ProgressBar, with moving stripes on the filled part while a look is on.
	void ProgressBar(float fraction, const ImVec2& size = ImVec2(-FLT_MIN, 0), const char* overlay = nullptr);

	// The look's head piece (Santa hat, bunny ears, party hat, witch hat) on a character sprite
	// drawn into [min, max] (the sprite's uv0-uv1 part of its thumbnail; uv0.x > uv1.x when
	// mirrored). Placed per character, by hand. Under 5 px wide it is left off, unless minWidth
	// is given: then it is drawn at least that wide (the replay database's small list sprites,
	// which should wear one too), grown around its brim so it stays on the head.
	void HatOnSprite(ImDrawList* draw, int character, ImVec2 min, ImVec2 max,
		ImVec2 uv0 = ImVec2(0, 0), ImVec2 uv1 = ImVec2(1, 1), float minWidth = 0.0f);
	// The same, on the full-size sprite PaletteThumbnails::GetLarge drew with uv0-uv1 (its own
	// texture's uv, as GetLarge returned them).
	void HatOnLargeSprite(ImDrawList* draw, int character, ImVec2 min, ImVec2 max, ImVec2 uv0, ImVec2 uv1);
	// The head piece on a square picture (a Steam avatar), on its top-left corner.
	void HatOnSquare(ImDrawList* draw, ImVec2 min, ImVec2 max);
	// A big head piece on the BlazBlue Centralfiction logo (resource/branding/ReplayDb_Logo.png,
	// drawn into [min, max]): on the logo's circle, top middle (the website's logo wears the same).
	void HatOnLogo(ImDrawList* draw, ImVec2 min, ImVec2 max);

	// The main window: fireworks or bats behind its contents, and the nav column's centrepiece
	// (tree, egg basket, cake, pumpkins) in the space under the page list.
	void MainWindowBack();
	void NavDecoration();

	// The one-time greeting: a decorated popup when nothing is being played, a top-bar
	// notification otherwise. Called once per frame after the windows.
	void DrawGreeting();
	// Whether the greeting popup is up (it needs the mouse cursor).
	bool GreetingOpen();

	// The pieces, for anything that wants to place one by hand.
	void DrawSantaHat(ImDrawList* draw, ImVec2 brimCentre, float width, float tilt, bool tipRight = false);
	void DrawPartyHat(ImDrawList* draw, ImVec2 baseCentre, float width, float tilt);
	void DrawWitchHat(ImDrawList* draw, ImVec2 brimCentre, float width, float tilt, bool tipRight = false);
	void DrawBunnyEars(ImDrawList* draw, ImVec2 brimCentre, float width, float tilt, bool backRight = false);
	void DrawCentrepiece(ImDrawList* draw, Theme theme, ImVec2 bottomCentre, float height);
	void DrawParticles(ImDrawList* draw, ImVec2 min, ImVec2 max, unsigned seed, float density = 1.0f);
}
