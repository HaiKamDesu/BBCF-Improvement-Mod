#include "ConnectionBadgeMs.h"

#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"

#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ConnectionBadgeMs
{
namespace
{
	// RVA of the font/atlas object every badge call pushes (`push 1463EC8h`).
	constexpr uintptr_t kIconFontRva = 0x01063EC8;
	constexpr int kBadgeIconBase = 0x30;
	constexpr float kTextScale = 0.85f;

	typedef int(__thiscall* RttToTierFn)(void* task, int rttMs);
	typedef void(__cdecl* IconDrawFn)(void* font, int index, float x, float y, float z, int layer,
		uint32_t argb, int visible, void* xform, int a10, int a11);
	typedef void(__cdecl* TextDrawFn)(float x, float y, float z, int layer, const char* text,
		uint32_t argb, int a7, int a8, int a9, float scaleX, float scaleY, int a12);

	RttToTierFn g_rttToTier = nullptr;
	IconDrawFn g_iconDraw = nullptr;
	TextDrawFn g_textDraw = nullptr;

	// The ping the last redirected tier call saw. Every redirected draw follows its own tier
	// call on the same thread within the same draw pass; the age check keeps a value left over
	// from another screen (a row whose tier was -1 and so drew nothing) from ever being used.
	struct Stash
	{
		int rttMs = -1;
		int tier = -1;
		unsigned long long atMs = 0;
		bool valid = false;
	};
	Stash g_stash;
	constexpr unsigned long long kStashMaxAgeMs = 100;

	bool Enabled()
	{
		return Settings::settingsIni.connectionBadgeShowsMs;
	}

	int __fastcall RttToTierRemember(void* task, void* /*edx*/, int rttMs)
	{
		const int tier = g_rttToTier(task, rttMs);
		g_stash.rttMs = rttMs;
		g_stash.tier = tier;
		g_stash.atMs = GetTickCount64();
		g_stash.valid = true;
		return tier;
	}

	// The badge plate colours, so a glance still reads the same: 0 red, 1 purple, 2 orange,
	// 3 green, 4 white (sampled from icon.hip cells 48..52).
	uint32_t TierRgb(int tier)
	{
		switch (tier)
		{
		case 0: return 0xFF5050;
		case 1: return 0xD070FF;
		case 2: return 0xFFA040;
		case 3: return 0x60F060;
		default: return 0xFFFFFF;
		}
	}

	// Takes the remembered ping when it belongs to this draw. `anyIndex` accepts any icon
	// (the match-found popup draws a named glyph, not 0x30 + tier).
	bool TakeStash(int index, bool anyIndex, Stash* out)
	{
		const Stash s = g_stash;
		g_stash.valid = false;
		if (!s.valid || s.tier < 0 || s.tier > 4 || s.rttMs < 0)
			return false;
		if (GetTickCount64() - s.atMs > kStashMaxAgeMs)
			return false;
		if (!anyIndex && index != kBadgeIconBase + s.tier)
			return false;
		*out = s;
		return true;
	}

	void DrawLabel(const Stash& s, float x, float y, float z, int layer, uint32_t argb)
	{
		char text[16];
		const int ms = s.rttMs > 9999 ? 9999 : s.rttMs;
		snprintf(text, sizeof(text), "%dms", ms);
		const uint32_t color = (argb & 0xFF000000u) | TierRgb(s.tier);
		// Arguments copied from the ranked row's own level label (0x00661B4B), at 0.85 scale:
		// at full size "316ms" ran into the ranked row's cursor arrow (checked in-game). The
		// text scales about its top-left corner, so it moves down 2 px to stay centred, and 6 px
		// left so a 5-character label clears the highlighted ranked row's arrow.
		g_textDraw(x - 6.0f, y + 2.0f, z, layer, text, color, 1, 0, 0, kTextScale, kTextScale, 0);
	}

	void DrawBadgeOrLabel(bool anyIndex, void* font, int index, float x, float y, float z, int layer,
		uint32_t argb, int visible, void* xform, int a10, int a11)
	{
		Stash s;
		if (TakeStash(index, anyIndex, &s) && Enabled() && visible && xform == nullptr)
		{
			DrawLabel(s, x, y, z, layer, argb);
			return;
		}
		g_iconDraw(font, index, x, y, z, layer, argb, visible, xform, a10, a11);
	}

	void __cdecl IconDrawBadge(void* font, int index, float x, float y, float z, int layer,
		uint32_t argb, int visible, void* xform, int a10, int a11)
	{
		DrawBadgeOrLabel(false, font, index, x, y, z, layer, argb, visible, xform, a10, a11);
	}

	void __cdecl IconDrawMatchFound(void* font, int index, float x, float y, float z, int layer,
		uint32_t argb, int visible, void* xform, int a10, int a11)
	{
		DrawBadgeOrLabel(true, font, index, x, y, z, layer, argb, visible, xform, a10, a11);
	}

	struct Site
	{
		const char* name;
		uintptr_t tierCallRva;
		uintptr_t drawCallRva;
		bool matchFound;
	};

	const Site kSites[] = {
		{ "PlayerRooms", ADDR_BadgeTierCall_PlayerRooms, ADDR_BadgeDrawCall_PlayerRooms, false },
		{ "RankedList",  ADDR_BadgeTierCall_RankedList,  ADDR_BadgeDrawCall_RankedList,  false },
		{ "LobbyPlate",  ADDR_BadgeTierCall_LobbyPlate,  ADDR_BadgeDrawCall_LobbyPlate,  false },
		{ "Lobby745EC0", ADDR_BadgeTierCall_Lobby745EC0, ADDR_BadgeDrawCall_Lobby745EC0, false },
		{ "Lobby7486E0", ADDR_BadgeTierCall_Lobby7486E0, ADDR_BadgeDrawCall_Lobby7486E0, false },
		{ "MatchFound",  ADDR_BadgeTierCall_MatchFound,  ADDR_BadgeDrawCall_MatchFound,  true },
	};

	// The E8 at `call` must go to `expected` and be preceded by `guard`.
	bool CallMatches(const unsigned char* call, const unsigned char* guard, size_t guardLength, uintptr_t expected)
	{
		if (IsBadReadPtr(call - guardLength, guardLength + 5))
			return false;
		if (memcmp(call - guardLength, guard, guardLength) != 0 || call[0] != 0xE8)
			return false;
		int32_t rel = 0;
		memcpy(&rel, call + 1, 4);
		return (uintptr_t)call + 5 + rel == expected;
	}

	bool WriteRel32(unsigned char* call, const void* target)
	{
		const int32_t rel = (int32_t)((uintptr_t)target - ((uintptr_t)call + 5));
		DWORD oldProtect = 0;
		if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		memcpy(call + 1, &rel, 4);
		VirtualProtect(call + 1, 4, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), call, 5);
		return true;
	}
}

void InstallGamePatches()
{
	char* const base = GetBbcfBaseAdress();
	if (!base)
	{
		LOG(1, "[ConnectionBadgeMs] no module base; badges stay vanilla\n");
		return;
	}
	g_rttToTier = (RttToTierFn)(base + ADDR_Net_RttToDelayTier);
	g_iconDraw = (IconDrawFn)(base + ADDR_Icon_Draw);
	g_textDraw = (TextDrawFn)(base + ADDR_Text_DrawTemp);

	// mov ecx,eax (the task getter's result) right before every tier call.
	const unsigned char kTierGuard[] = { 0x8B, 0xC8 };
	// push <icon font> right before every badge draw.
	unsigned char drawGuard[5] = { 0x68 };
	const uint32_t fontVa = (uint32_t)(uintptr_t)(base + kIconFontRva);
	memcpy(drawGuard + 1, &fontVa, 4);

	int patched = 0;
	for (const Site& site : kSites)
	{
		unsigned char* const tierCall = (unsigned char*)(base + site.tierCallRva);
		unsigned char* const drawCall = (unsigned char*)(base + site.drawCallRva);
		// Both or neither: a draw stub without its tier stub would never see a fresh ping
		// (harmless, it falls back), a tier stub alone would only waste a store.
		if (!CallMatches(tierCall, kTierGuard, sizeof(kTierGuard), (uintptr_t)g_rttToTier) ||
			!CallMatches(drawCall, drawGuard, sizeof(drawGuard), (uintptr_t)g_iconDraw))
		{
			LOG(1, "[ConnectionBadgeMs] %s site does not match this build; left vanilla\n", site.name);
			continue;
		}
		const void* const drawStub = site.matchFound ? (const void*)&IconDrawMatchFound : (const void*)&IconDrawBadge;
		if (!WriteRel32(tierCall, (const void*)&RttToTierRemember) || !WriteRel32(drawCall, drawStub))
		{
			LOG(1, "[ConnectionBadgeMs] VirtualProtect failed (%lu) at %s\n", GetLastError(), site.name);
			continue;
		}
		++patched;
	}
	LOG(1, "[ConnectionBadgeMs] installed on %d of %d badge sites (setting %s)\n",
		patched, (int)(sizeof(kSites) / sizeof(kSites[0])), Enabled() ? "on" : "off");
}
}
