#pragma once
#include <d3d9.h>

struct settingsIni_t;

// How the game's picture fills the window (GameFit, GameScaleFilter; the Interface page).
//
// The game asks for a backbuffer the size of its own resolution. Borderless at another resolution
// than the monitor's (1440x1080 on a 1080p screen, say), Windows then stretches that backbuffer over
// the whole window - the only thing the game can do. With a fit or the sharp filter chosen, the mod
// gives the device a backbuffer the size of the window instead, and places the game's picture in
// it itself: stretched, centered at its own size, or as large as fits keeping its aspect ratio
// (bars around it), with the game's smooth filter or nearest-neighbour. The game still draws at its
// own resolution and lays its HUD out for it - a 4:3 resolution is a real 4:3 game - only the last
// copy (scene -> backbuffer, docs/Decompilation/Display.md "Render pipeline") is placed by the mod.
// The overlay draws at the window's size, so the mod's windows stay sharp whatever the game's
// resolution. Nothing the game simulates changes, online included.
namespace ScreenScaling
{
	enum Fit { Fit_Stretch = 0, Fit_Center = 1, Fit_KeepAspect = 2 };

	struct Options
	{
		int fit = Fit_Stretch;
		bool sharp = false;
		bool IsDefault() const { return fit == Fit_Stretch && !sharp; }
	};
	Options FromSettings(const settingsIni_t& settings);

	// Where a picture of the game's resolution (gameW x gameH) goes in a window.
	RECT Place(int fit, int gameW, int gameH, int windowW, int windowH);

	// Settings::applySettingsIni, for every device creation and reset: notes the game's resolution
	// and, when a fit or the sharp filter is chosen and the window is another size, makes the
	// backbuffer the window's size. Reads the settings again each time (so a change applies at the
	// next reset).
	void OnPresentParams(D3DPRESENT_PARAMETERS* pp);
	bool Active();

	// The device wrapper's StretchRect: true when it was the final copy, handled here (hr set).
	bool StretchRect(IDirect3DDevice9* device, IDirect3DSurface9* src, const RECT* srcRect,
		IDirect3DSurface9* dst, const RECT* dstRect, D3DTEXTUREFILTERTYPE filter, HRESULT& hr);

	// For overlays that work out positions in the game's own resolution (hitboxes): the game's
	// size, and a point moved from it onto the window. False when the mod does not place the picture.
	bool GameSize(float& width, float& height);
	bool MapToScreen(float& x, float& y);
}
