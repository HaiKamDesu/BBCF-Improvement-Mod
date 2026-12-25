#include "NetColourBadgeGuard.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Hooks/HookManager.h"

#include <Windows.h>
#include <cstdint>
#include <cstring>

namespace
{
	// FUN_00655260 (cdecl, plain `ret`), after the name table is built and DCodeDlcHolder returned:
	//   0x6552B4  8B 4D 18      mov ecx, [ebp+18h]          ; the colour
	//   0x6552B7  FF 74 8D DC   push [ebp+ecx*4-24h]        ; table[colour] <- unchecked
	//   0x6552BB  8B C8         mov ecx, eax
	// eax holds DCodeDlcHolder's result across the seven bytes; ecx is overwritten right after.
	// The function is straight-line code: no branch lands inside them.
	constexpr uintptr_t kSiteRva = 0x002552B4;
	const uint8_t kSiteBytes[] = { 0x8B, 0x4D, 0x18, 0xFF, 0x74, 0x8D, 0xDC };

	DWORD g_back = 0;

	// FUN_004A1110, fastcall(profile) -> the player's net colour (the square colour others see):
	// 0 under 30 matches played (+0xC6), else the raw byte +0xC4 with no range check. It feeds what
	// this player PUBLISHES (HOST_NETCOLOR in the lobby data, the own room-member row +0x5A) and
	// FUN_00533D10's 8-name table, which reads a stray stack slot at 8 or more. The game's own update
	// keeps the colour 1..7, so only a damaged profile goes past 7 - and every vanilla player who
	// sees it then crashes in their badge drawer. Rewritten in place to answer 0 past 7.
	// Branch scan: only its own jae lands inside; 16 callers, all at the entry; no pointer to the
	// interior. 20 bytes of code + 12 of int3 padding; the new code is 24.
	constexpr uintptr_t kGetterRva = 0x000A1110;
	const uint8_t kGetterBytes[32] = {
		0x80, 0xB9, 0xC6, 0x00, 0x00, 0x00, 0x1E,   // cmp byte ptr [ecx+0C6h],1Eh
		0x73, 0x03,                                 // jae +3
		0x33, 0xC0, 0xC3,                           // xor eax,eax / ret
		0x0F, 0xB6, 0x81, 0xC4, 0x00, 0x00, 0x00,   // movzx eax,byte ptr [ecx+0C4h]
		0xC3,                                       // ret
		0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
	const uint8_t kGetterClamped[24] = {
		0x80, 0xB9, 0xC6, 0x00, 0x00, 0x00, 0x1E,   // cmp byte ptr [ecx+0C6h],1Eh
		0x72, 0x0C,                                 // jb zero
		0x0F, 0xB6, 0x81, 0xC4, 0x00, 0x00, 0x00,   // movzx eax,byte ptr [ecx+0C4h]
		0x83, 0xF8, 0x07,                           // cmp eax,7
		0x76, 0x02,                                 // jbe done
		0x33, 0xC0,                                 // zero: xor eax,eax
		0xC3 };                                     // done: ret

	bool ClampNetColourGetter(uintptr_t base)
	{
		uint8_t* const site = reinterpret_cast<uint8_t*>(base + kGetterRva);
		if (IsBadReadPtr(site, sizeof(kGetterBytes)) || std::memcmp(site, kGetterBytes, sizeof(kGetterBytes)) != 0)
			return false;
		DWORD old = 0;
		if (!VirtualProtect(site, sizeof(kGetterClamped), PAGE_EXECUTE_READWRITE, &old))
			return false;
		std::memcpy(site, kGetterClamped, sizeof(kGetterClamped));
		VirtualProtect(site, sizeof(kGetterClamped), old, &old);
		FlushInstructionCache(GetCurrentProcess(), site, sizeof(kGetterClamped));
		return true;
	}

	void __declspec(naked) BadgeIndexHook()
	{
		__asm
		{
			mov ecx, [ebp + 18h]
			cmp ecx, 8              // unsigned: a negative colour is out of range too
			jbe inRange
			xor ecx, ecx            // net_col_def.hip
		inRange:
			push dword ptr [ebp + ecx * 4 - 24h]
			jmp[g_back]
		}
	}
}

void InstallNetColourBadgeGuard()
{
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	const bool getterClamped = ClampNetColourGetter(base);   // outside LOG: LOG skips its arguments with logs off
	LOG(1, "[NetColourBadge] %s\n", getterClamped ? "Own net colour clamped to 0..7 (a damaged profile can no longer crash other players)"
		: "Net colour getter did not match the expected BBCF.exe; not clamped");
	const uintptr_t site = base + kSiteRva;
	if (IsBadReadPtr(reinterpret_cast<const void*>(site), sizeof(kSiteBytes)) ||
		std::memcmp(reinterpret_cast<const void*>(site), kSiteBytes, sizeof(kSiteBytes)) != 0)
	{
		LOG(0, "[NetColourBadge] Badge site did not match the expected BBCF.exe; not patched.\n");
		return;
	}
	g_back = HookManager::SetHook("NetColourBadgeGuard", static_cast<DWORD>(site), sizeof(kSiteBytes),
		reinterpret_cast<void*>(BadgeIndexHook));
	LOG(1, "[NetColourBadge] %s\n", g_back ? "Out-of-range room colour guard installed" : "Could not install the room colour guard");
}
