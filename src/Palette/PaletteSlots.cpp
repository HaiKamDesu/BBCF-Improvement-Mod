#include "PaletteSlots.h"

#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Hooks/HookManager.h"
#ifdef BBCF_DEV_TOOLS
#include "Network/TestLink.h"
#include <cstdio>
#endif

#include <Windows.h>
#include <cstdint>
#include <cstring>

namespace
{
	// 0 until ApplyAtBoot decided; then 24, 48 or 100.
	volatile int g_count = 0;
	bool g_extended = false;
	// The setting asked for more than 24 and the boot patch said no (see DEBUG.txt).
	bool g_refused = false;

	// Online: the extra colour this client picked for each side, before the char-select message
	// sent colour 1 in its place (-1 = none). Only this client's own side is ever set.
	int g_sentColour[2] = { -1, -1 };
	bool g_matchIsOnline = false;

	int Requested()
	{
		// enum: 24 = the game's own, 48, 100 (same order as the Settings window and the F1 menu).
		const int v = Settings::settingsIni.paletteSlotCount;
		return (v == 48 || v == 100) ? v : PaletteSlots::kVanillaCount;
	}

	// One site of the boot patch: `expected` must be at base+rva, then `size` bytes at
	// base+rva+writeOffset become `bytes`.
	struct Site
	{
		const char* name;
		uintptr_t rva;
		uint8_t expected[16];
		size_t expectedLen;
		size_t writeOffset;
		uint8_t bytes[4];
		size_t size;
	};

	bool Matches(const Site& site)
	{
		const uint8_t* const p = reinterpret_cast<const uint8_t*>(GetBbcfBaseAdress() + site.rva);
		__try
		{
			return memcmp(p, site.expected, site.expectedLen) == 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	bool Write(const Site& site)
	{
		uint8_t* const p = reinterpret_cast<uint8_t*>(GetBbcfBaseAdress() + site.rva + site.writeOffset);
		DWORD oldProtect = 0;
		if (!VirtualProtect(p, site.size, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		memcpy(p, site.bytes, site.size);
		VirtualProtect(p, site.size, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), p, site.size);
		return true;
	}

	void PutDword(uint8_t* out, uint32_t v)
	{
		memcpy(out, &v, 4);
	}

	// PlayerResSlot index (0 = P1, 1 = P2) of a battle owner, or -1.
	int BattleOwnerSlot(const char* owner)
	{
		const uintptr_t slots = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) +
			ADDR_BattleSceneSingleton + OFFSET_BattleScene_PlayerResSlots;
		const uintptr_t o = reinterpret_cast<uintptr_t>(owner);
		if (o < slots || (o - slots) % SIZE_PlayerResSlot != 0)
			return -1;
		const uintptr_t slot = (o - slots) / SIZE_PlayerResSlot;
		return slot <= 1 ? (int)slot : -1;
	}

	// Game functions, thiscall through the __fastcall shape (ECX, unused EDX, then the stack).
	typedef void(__fastcall* AddEntry_t)(void* owner, void* edx, const char* name, const void* hpal, int flag);
	typedef const char*(__fastcall* FpacIndex_t)(void* reader, void* edx, unsigned index);

	// --- Hooks ---------------------------------------------------------------------------------

	// SCENE_CBattle::LoadCharResources, right after the loop that adds every pal.pac entry to a
	// player's palette container (VA 0x00567F83). EDI = owner, [ebp-2DCh] = the pal.pac reader,
	// still open (the story override loop after this uses it).
	DWORD g_fillJmpBack = 0;
	void __declspec(naked) FillExtraEntriesHook()
	{
		static char* owner = nullptr;
		static void* reader = nullptr;
		__asm
		{
			pushad
			mov owner, edi
			lea eax, [ebp - 2DCh]
			mov reader, eax
		}
		PaletteSlots::FillExtraEntries(owner, reader);
		__asm
		{
			popad
			lea ecx, [ebp - 2E4h]
			jmp [g_fillJmpBack]
		}
	}

	// Room_SendCharSelect entry (VA 0x0049DD90, `push ebp / mov ebp,esp / sub esp,18h`), stdcall:
	// [esp+4] side, [esp+0Ch] colour. Every online char-select message goes out through here, so
	// this is where an extra colour becomes colour 1 on the wire (see OnSendCharSelect).
	DWORD g_sendJmpBack = 0;
	void __declspec(naked) SendCharSelectHook()
	{
		static int* colourArg = nullptr;
		static int sideArg = 0;
		__asm
		{
			pushad
			lea eax, [esp + 20h + 0Ch]
			mov colourArg, eax
			mov eax, [esp + 20h + 4]
			mov sideArg, eax
		}
		PaletteSlots::OnSendCharSelect(sideArg & 0xFF, colourArg);
		__asm
		{
			popad
			push ebp
			mov ebp, esp
			sub esp, 18h
			jmp [g_sendJmpBack]
		}
	}
}

#ifdef BBCF_DEV_TOOLS
namespace
{
	// "pal.sendcs <side> <colour>" (TestLink copies): calls the game's Room_SendCharSelect through
	// its entry, i.e. through the hook. Offline it returns before sending anything (no room), so this
	// proves the hook end to end (argument rewritten, stack balanced, the game's code runs on) and
	// leaves the pick for the next match init, as a real online confirm would.
	typedef void(__stdcall* RoomSendCharSelect_t)(int side, int character, int colour, int option, int p5,
		int p6, int p7, int p8, int p9, int p10, int p11);
	void RegisterDevCommands()
	{
		if (!TestLink::TestCopy())
			return;
		TestLink::RegisterCommand("pal.sendcs", [](const std::string& a) {
			int side = 0, colour = 0;
			if (sscanf_s(a.c_str(), "%d %d", &side, &colour) != 2)
				return;
			const RoomSendCharSelect_t send = reinterpret_cast<RoomSendCharSelect_t>(GetBbcfBaseAdress() + ADDR_RoomSendCharSelect);
			__try
			{
				send(side, 0, colour, 0, 0, 0, 0, 0, 0, 0, 0);
				LOG(1, "[PaletteSlots] pal.sendcs %d %d: Room_SendCharSelect returned; remembered picks P1 %d, P2 %d\n",
					side, colour, g_sentColour[0], g_sentColour[1]);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				LOG(1, "[PaletteSlots] pal.sendcs: exception in Room_SendCharSelect\n");
			}
		});
	}
}
#endif

namespace PaletteSlots
{
	int Count()
	{
		const int decided = g_count;
		return decided != 0 ? decided : Requested();
	}

	bool IsExtended()
	{
		return g_extended;
	}

	bool WasRefused()
	{
		return g_refused;
	}

	void ApplyAtBoot()
	{
		if (g_count != 0)
			return;

		const int n = Requested();
		if (n == kVanillaCount)
		{
			g_count = kVanillaCount;
			LOG(1, "[PaletteSlots] 24 colour slots (the game's own), nothing patched\n");
			return;
		}

		Site sites[] = {
			{ "colour cursor wrap up",   ADDR_CssColourCursorUpWrap,   { 0x83, 0xF8, 0x17 }, 3, 2, {}, 1 },
			{ "colour cursor wrap down", ADDR_CssColourCursorDownWrap, { 0xC7, 0x84, 0xBE, 0x14, 0x0A, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00 }, 11, 7, {}, 4 },
			{ "preview bake count",      ADDR_CssDotBakeColourCount,   { 0x6A, 0x18 }, 2, 1, {}, 1 },
			{ "preview bake loop end",   ADDR_CssDotBakeLoopEnd,       { 0x81, 0xFF, 0xC0, 0x00, 0x00, 0x00 }, 6, 2, {}, 4 },
			{ "colour unlock past 24",   ADDR_ColourUnlockPast24,      { 0x33, 0xC0, 0x5E, 0x5D, 0xC2, 0x0C, 0x00 }, 7, 0, { 0xB0, 0x01 }, 2 },
		};
		sites[0].bytes[0] = (uint8_t)(n - 1);
		PutDword(sites[1].bytes, (uint32_t)(n - 1));
		sites[2].bytes[0] = (uint8_t)n;            // push imm8: 48 and 100 are both < 0x80
		PutDword(sites[3].bytes, (uint32_t)(n * 8));

		// The two hook sites, with the instructions around them that make EDI/EBX/EAX mean what
		// the hooks assume. Patched last, and only if everything else matched.
		const Site fillSite = { "battle container fill", ADDR_LoadCharRes_AfterPalLoop - 4,
			{ 0x3B, 0xF0, 0x72, 0xCD, 0x8D, 0x8D, 0x1C, 0xFD, 0xFF, 0xFF }, 10, 0, {}, 0 };
		const Site sendSite = { "online char-select send", ADDR_RoomSendCharSelect,
			{ 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x18, 0x56, 0xC7, 0x45, 0xE8, 0x18, 0x00, 0x13, 0x00 }, 14, 0, {}, 0 };

		for (const Site& site : sites)
		{
			if (!Matches(site))
			{
				g_count = kVanillaCount;
				g_refused = true;
				LOG(1, "[PaletteSlots] refused: %d colour slots asked for, but the bytes at BBCF+0x%X (%s) are not the ones this build knows; nothing patched, 24 colours\n",
					n, (unsigned)site.rva, site.name);
				return;
			}
		}
		if (!Matches(fillSite) || !Matches(sendSite))
		{
			g_count = kVanillaCount;
			g_refused = true;
			LOG(1, "[PaletteSlots] refused: %d colour slots asked for, but a battle hook site does not match this build; nothing patched, 24 colours\n", n);
			return;
		}

		const DWORD base = reinterpret_cast<DWORD>(GetBbcfBaseAdress());
		g_fillJmpBack = HookManager::SetHook("PaletteSlotsFillExtra", base + ADDR_LoadCharRes_AfterPalLoop, 6, FillExtraEntriesHook);
		if (g_fillJmpBack == 0)
		{
			g_count = kVanillaCount;
			g_refused = true;
			LOG(1, "[PaletteSlots] refused: could not hook the battle palette load; nothing patched, 24 colours\n");
			return;
		}

		// Online the extra colours must never reach the wire (see OnSendCharSelect). Without this
		// hook character select would send them raw, so it is required, like the fill.
		g_sendJmpBack = HookManager::SetHook("PaletteSlotsSendCharSelect", base + ADDR_RoomSendCharSelect, 6, SendCharSelectHook);
		if (g_sendJmpBack == 0)
		{
			g_count = kVanillaCount;
			g_refused = true;
			LOG(1, "[PaletteSlots] refused: could not hook the online char-select message; nothing patched, 24 colours\n");
			return;
		}

		// The battle side must be in place before character select can offer colour 25+.
		g_count = n;
		g_extended = true;
#ifdef BBCF_DEV_TOOLS
		RegisterDevCommands();
#endif

		int written = 0;
		for (const Site& site : sites)
		{
			if (Write(site))
				++written;
			else
				LOG(1, "[PaletteSlots] VirtualProtect failed at BBCF+0x%X (%s)\n", (unsigned)site.rva, site.name);
		}

		LOG(1, "[PaletteSlots] patched %d colour slots per character (%d/%d sites, container fill + char-select send hooks on)\n",
			n, written, (int)(sizeof(sites) / sizeof(sites[0])));
	}

	unsigned ContainerCapacity(unsigned requested)
	{
		if (!g_extended)
			return requested;
		const unsigned wanted = (unsigned)g_count * 8u;
		// A character's pal.pac: whole colours, at least the game's 24. The shared effects owner
		// and anything else are left alone (they never get here with a battle slot anyway).
		if (requested % 8u != 0 || requested < (unsigned)kVanillaCount * 8u || requested >= wanted)
			return requested;
		return wanted;
	}

	void FillExtraEntries(char* owner, void* fpacReader)
	{
		if (!g_extended || owner == nullptr || fpacReader == nullptr)
			return;
		const int slot = BattleOwnerSlot(owner);
		if (slot < 0)
			return;

		const AddEntry_t addEntry = reinterpret_cast<AddEntry_t>(GetBbcfBaseAdress() + ADDR_PaletteContainerAddEntry);
		const FpacIndex_t entryPtr = reinterpret_cast<FpacIndex_t>(GetBbcfBaseAdress() + ADDR_FpacGetEntryPtr);
		const FpacIndex_t entryName = reinterpret_cast<FpacIndex_t>(GetBbcfBaseAdress() + ADDR_FpacGetEntryName);
		const unsigned wanted = (unsigned)g_count * 8u;

		unsigned before = 0, after = 0;
		__try
		{
			char* const container = *reinterpret_cast<char**>(owner + OFFSET_PlayerRes_PaletteContainer);
			if (container == nullptr ||
				*reinterpret_cast<uintptr_t*>(container) != reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) + ADDR_DynamicTextureListVtable)
				return;

			unsigned* const count = reinterpret_cast<unsigned*>(owner + OFFSET_PlayerRes_PaletteCount);
			const unsigned* const subCount = reinterpret_cast<const unsigned*>(container + OFFSET_Resource_SubObjectCount);
			const unsigned* const capacity = reinterpret_cast<const unsigned*>(container + OFFSET_Container_SubCapacity);
			before = *count;
			// Same shape test as ContainerCapacity: whole colours, at least 24 of them.
			if (before % 8u != 0 || before < (unsigned)kVanillaCount * 8u || before >= wanted)
				return;

			for (unsigned sub = before; sub < wanted; ++sub)
			{
				// AddEntry takes sub owner+0x18 out of the container right after asking for it,
				// so a full container would hand it a null palette: stop before that.
				if (*subCount >= *capacity || *subCount != *count)
					break;
				const unsigned file = sub % 8u;   // colour 1, file for file
				const char* const hpal = entryPtr(fpacReader, nullptr, file);
				if (hpal == nullptr)
					break;
				addEntry(owner, nullptr, entryName(fpacReader, nullptr, file), hpal, 1);
				if (*count != sub + 1)
					break;
			}
			after = *count;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			LOG(1, "[PaletteSlots] P%d: exception while adding the extra colours (%u entries so far)\n", slot + 1, after);
			return;
		}

		if (after == wanted)
		{
			LOG(1, "[PaletteSlots] P%d palette container: %u colours from pal.pac, %u extra filled with colour 1\n",
				slot + 1, before / 8u, (after - before) / 8u);
		}
		else
		{
			LOG(1, "[PaletteSlots] P%d palette container: stopped at %u of %u entries (colours past %u fall back to colour 1)\n",
				slot + 1, after, wanted, after / 8u);
		}
	}

	void OnSendCharSelect(int side, int* colourArg)
	{
		if (colourArg == nullptr || side < 0 || side > 1)
			return;
		const int picked = *colourArg & 0xFF;
		if (picked < kVanillaCount)
		{
			g_sentColour[side] = -1;
			return;
		}
		// Exactly what a vanilla player who picked colour 1 sends: the authority's mirror check
		// then sees colour 1 (and bumps whichever side it bumps, as it would for two colour 1s),
		// and no peer, vanilla or not, ever reads a colour it does not have. The pick stays here
		// for this client's own match init; mod opponents get its palette through the palette sync.
		*colourArg = (*colourArg & ~0xFF);
		g_sentColour[side] = picked < g_count ? picked : -1;
		LOG(1, "[PaletteSlots] online P%d picked extra colour %d: sent as colour %d (its palette goes to mod players)\n",
			side + 1, picked + 1, (*colourArg & 0xFF) + 1);
	}

	void BeginMatch(bool online)
	{
		g_matchIsOnline = online;
	}

	void OnCharacterSelect()
	{
		g_sentColour[0] = g_sentColour[1] = -1;
	}

	int IniSlotFor(int side, int nativeColour)
	{
		if (!g_extended || !g_matchIsOnline || side < 0 || side > 1 || nativeColour != 0)
			return nativeColour;
		// colour 1 here and an extra colour sent: ours. Anything else (the mirror check moved us to
		// colour 2, or we never picked an extra colour) plays as the game says.
		const int picked = g_sentColour[side];
		if (picked < kVanillaCount || picked >= g_count)
			return nativeColour;
		return picked;
	}
}
