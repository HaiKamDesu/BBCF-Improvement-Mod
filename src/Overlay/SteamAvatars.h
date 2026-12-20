#pragma once

#include "imgui.h"
#include <cstdint>

struct IDirect3DDevice9;

// Steam profile pictures for the overlay's lists of people (replay browser, bot wizard).
//
// Steam keeps the 64x64 avatar of friends and of anyone it was asked about; each is uploaded
// to a texture the first time it is drawn and kept until the device is reset. D3DPOOL_DEFAULT
// (the game's Ex device allows nothing else), so a reset drops them and they are uploaded
// again when next drawn.
namespace SteamAvatars
{
	void Initialize(IDirect3DDevice9* device);
	// Device reset: every texture is released (never mid-frame; WindowManager calls this from
	// its reset handling).
	void ReleaseAll();

	// The picture, or ImTextureID_Invalid while Steam has none yet (asked for in the background).
	ImTextureID Get(uint64_t steamId);

	// A picture drawn into the rectangle, rounded; a grey square with no picture.
	void Draw(ImDrawList* draw, uint64_t steamId, const ImVec2& min, const ImVec2& max);
}
