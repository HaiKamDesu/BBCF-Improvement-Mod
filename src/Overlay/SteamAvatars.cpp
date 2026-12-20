#include "SteamAvatars.h"
#include "Seasonal.h"

#include "Core/interfaces.h"
#include "Core/logger.h"

#include <Windows.h>
#include <d3d9.h>
#include <map>
#include <vector>

namespace SteamAvatars
{
namespace
{
	IDirect3DDevice9* g_device = nullptr;

	struct Entry
	{
		IDirect3DTexture9* texture = nullptr;
		ULONGLONG nextTryMs = 0;   // when to ask Steam again (it had no picture yet)
		bool asked = false;        // RequestUserInformation sent
		ULONGLONG askedMs = 0;     // when (Steam is asked again after a while: a request can be lost)
	};
	std::map<uint64_t, Entry> g_entries;
	int g_uploadsThisFrame = 0;
	int g_frame = -1;

	IDirect3DTexture9* Upload(const unsigned char* rgba, int width, int height)
	{
		IDirect3DTexture9* texture = nullptr;
		if (!g_device || g_device->CreateTexture(width, height, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &texture, NULL) != D3D_OK)
			return nullptr;
		D3DLOCKED_RECT locked;
		if (texture->LockRect(0, &locked, NULL, 0) != D3D_OK)
		{
			texture->Release();
			return nullptr;
		}
		for (int y = 0; y < height; ++y)
		{
			const unsigned char* src = rgba + (size_t)y * width * 4;
			unsigned char* dst = static_cast<unsigned char*>(locked.pBits) + (size_t)y * locked.Pitch;
			for (int x = 0; x < width; ++x, src += 4, dst += 4)
			{
				dst[0] = src[2];
				dst[1] = src[1];
				dst[2] = src[0];
				dst[3] = src[3];
			}
		}
		texture->UnlockRect(0);
		return texture;
	}
}

void Initialize(IDirect3DDevice9* device)
{
	g_device = device;
}

void ReleaseAll()
{
	for (auto& kv : g_entries)
		if (kv.second.texture)
			kv.second.texture->Release();
	g_entries.clear();
}

ImTextureID Get(uint64_t steamId)
{
	if (!steamId || !g_device || !g_interfaces.pSteamFriendsWrapper || !g_interfaces.pSteamUtilsWrapper)
		return ImTextureID_Invalid;
	Entry& e = g_entries[steamId];
	if (e.texture)
		return (ImTextureID)(uintptr_t)e.texture;
	const ULONGLONG now = GetTickCount64();
	if (now < e.nextTryMs)
		return ImTextureID_Invalid;
	// A long list must not upload dozens of pictures in one frame.
	if (ImGui::GetFrameCount() != g_frame)
	{
		g_frame = ImGui::GetFrameCount();
		g_uploadsThisFrame = 0;
	}
	if (g_uploadsThisFrame >= 6)
		return ImTextureID_Invalid;
	++g_uploadsThisFrame;
	const CSteamID id(steamId);
	// Steam's picture of someone it has not loaded yet is its default one, a "?": taking that
	// kept a "?" for good for most players who are not friends. So first ask for their
	// information (true = it is not here yet, the request is on its way) and take the picture
	// only once it is.
	if (g_interfaces.pSteamFriendsWrapper->RequestUserInformation(id, false))
	{
		if (!e.asked)
		{
			e.asked = true;
			e.askedMs = now;
		}
		e.nextTryMs = now + 500;
		return ImTextureID_Invalid;
	}
	const int image = g_interfaces.pSteamFriendsWrapper->GetMediumFriendAvatar(id);
	uint32 w = 0, h = 0;
	if (image <= 0 || !g_interfaces.pSteamUtilsWrapper->GetImageSize(image, &w, &h) || w == 0 || h == 0 || w > 512 || h > 512)
	{
		// 0: no picture (yet), -1: on its way.
		e.nextTryMs = now + 1000;
		return ImTextureID_Invalid;
	}
	std::vector<unsigned char> rgba((size_t)w * h * 4);
	if (!g_interfaces.pSteamUtilsWrapper->GetImageRGBA(image, rgba.data(), (int)rgba.size()))
	{
		e.nextTryMs = now + 1000;
		return ImTextureID_Invalid;
	}
	e.texture = Upload(rgba.data(), (int)w, (int)h);
	if (!e.texture)
	{
		e.nextTryMs = now + 5000;
		return ImTextureID_Invalid;
	}
	return (ImTextureID)(uintptr_t)e.texture;
}

void Draw(ImDrawList* draw, uint64_t steamId, const ImVec2& min, const ImVec2& max)
{
	const float rounding = (max.x - min.x) * 0.12f;
	const ImTextureID tex = Get(steamId);
	if (tex != ImTextureID_Invalid)
		draw->AddImageRounded(tex, min, max, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, rounding);
	else
		draw->AddRectFilled(min, max, IM_COL32(60, 66, 78, 255), rounding);
	Seasonal::HatOnSquare(draw, min, max);   // December only
}
}
