#include "ScreenScaling.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ScreenScaling
{
namespace
{
	Options g_options;
	bool g_active = false;            // the backbuffer is the window's and the mod places the picture
	int g_gameW = 0, g_gameH = 0;     // the game's resolution (what it asked the backbuffer to be)
	int g_winW = 0, g_winH = 0;       // the backbuffer the device got
	RECT g_place = {};                // where the game's full picture goes
	bool g_logged = false;
}

Options FromSettings(const settingsIni_t& settings)
{
	Options o;
	o.fit = (settings.gameFit >= Fit_Stretch && settings.gameFit <= Fit_KeepAspect) ? settings.gameFit : Fit_Stretch;   // enum: Fit
	o.sharp = settings.gameScaleFilter == 1;   // enum: 0 = smooth, 1 = sharp
	return o;
}

RECT Place(int fit, int gameW, int gameH, int windowW, int windowH)
{
	RECT r = { 0, 0, windowW, windowH };
	if (gameW <= 0 || gameH <= 0 || windowW <= 0 || windowH <= 0 || fit == Fit_Stretch)
		return r;
	double scale = 1.0;
	if (fit == Fit_KeepAspect)
		scale = (std::min)((double)windowW / gameW, (double)windowH / gameH);
	else if (gameW > windowW || gameH > windowH)
		scale = (std::min)((double)windowW / gameW, (double)windowH / gameH);   // centered, but never cut off
	const LONG w = (LONG)std::lround(gameW * scale), h = (LONG)std::lround(gameH * scale);
	r.left = (windowW - w) / 2;
	r.top = (windowH - h) / 2;
	r.right = r.left + w;
	r.bottom = r.top + h;
	return r;
}

void OnPresentParams(D3DPRESENT_PARAMETERS* pp)
{
	if (!pp)
		return;
	g_options = FromSettings(Settings::settingsIni);
	g_active = false;
	g_logged = false;
	g_gameW = (int)pp->BackBufferWidth;
	g_gameH = (int)pp->BackBufferHeight;
	// Only when the game shows a window (borderless or windowed) whose size is not its resolution:
	// exclusive fullscreen switches the monitor to the resolution, windowed sizes the window to it.
	if (g_options.IsDefault() || Settings::settingsIni.viewport != 1 || !pp->Windowed || g_gameW <= 0 || g_gameH <= 0)
		return;
	HWND window = pp->hDeviceWindow ? pp->hDeviceWindow : g_gameProc.hWndGameWindow;
	RECT client = {};
	if (!window || !GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
		return;
	g_winW = client.right;
	g_winH = client.bottom;
	if (g_winW == g_gameW && g_winH == g_gameH && !g_options.sharp)
		return;   // nothing to place: the picture already is the window
	pp->BackBufferWidth = (UINT)g_winW;
	pp->BackBufferHeight = (UINT)g_winH;
	g_place = Place(g_options.fit, g_gameW, g_gameH, g_winW, g_winH);
	g_active = true;
	LOG(1, "[ScreenScaling] game %dx%d in a %dx%d window: backbuffer made the window's size, picture at (%ld,%ld)-(%ld,%ld), fit %d, %s\n",
		g_gameW, g_gameH, g_winW, g_winH, g_place.left, g_place.top, g_place.right, g_place.bottom,
		g_options.fit, g_options.sharp ? "sharp" : "smooth");
}

bool Active()
{
	return g_active;
}

bool StretchRect(IDirect3DDevice9* device, IDirect3DSurface9* src, const RECT* srcRect,
	IDirect3DSurface9* dst, const RECT* dstRect, D3DTEXTUREFILTERTYPE filter, HRESULT& hr)
{
	if (!g_active)
		return false;
	IDirect3DSurface9* bb = nullptr;
	if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb)
		return false;
	const bool final = bb == dst;
	bb->Release();
	if (!final)
		return false;

	// The game thinks the backbuffer is its resolution: its destination (all of it, or its own
	// Keep Aspect Ratio box) is in those coordinates. Moved onto where the mod puts the picture.
	const RECT gd = dstRect ? *dstRect : RECT{ 0, 0, g_gameW, g_gameH };
	const double sx = (double)(g_place.right - g_place.left) / g_gameW, sy = (double)(g_place.bottom - g_place.top) / g_gameH;
	RECT to;
	to.left = g_place.left + (LONG)std::lround(gd.left * sx);
	to.top = g_place.top + (LONG)std::lround(gd.top * sy);
	to.right = g_place.left + (LONG)std::lround(gd.right * sx);
	to.bottom = g_place.top + (LONG)std::lround(gd.bottom * sy);
	device->ColorFill(dst, nullptr, D3DCOLOR_XRGB(0, 0, 0));
	hr = device->StretchRect(src, srcRect, dst, &to, g_options.sharp ? D3DTEXF_POINT : filter);
	if (!g_logged)
	{
		g_logged = true;
		LOG(1, "[ScreenScaling] final copy -> (%ld,%ld)-(%ld,%ld) (the game's (%ld,%ld)-(%ld,%ld) of %dx%d), hr=0x%08lX\n",
			to.left, to.top, to.right, to.bottom, gd.left, gd.top, gd.right, gd.bottom, g_gameW, g_gameH, (unsigned long)hr);
	}
	return true;
}

bool GameSize(float& width, float& height)
{
	if (!g_active)
		return false;
	width = (float)g_gameW;
	height = (float)g_gameH;
	return true;
}

bool MapToScreen(float& x, float& y)
{
	if (!g_active || g_gameW <= 0 || g_gameH <= 0)
		return false;
	x = g_place.left + x * (g_place.right - g_place.left) / g_gameW;
	y = g_place.top + y * (g_place.bottom - g_place.top) / g_gameH;
	return true;
}
}
