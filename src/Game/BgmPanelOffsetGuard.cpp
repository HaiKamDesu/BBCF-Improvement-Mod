#include "BgmPanelOffsetGuard.h"

#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <cstdint>
#include <cstring>

namespace
{
	// FUN_00601780, after edx = the panel and ecx = (side != 0):
	//   0x601A9A  81 BA E0 13 00 00 FF 00 00 00  cmp dword ptr [edx+13E0h], 0FFh   ; charA only
	//   0x601AA4  74 47                          je  0x601AED                      ; offset 0,0
	//   0x601AA6  8B 84 8A E0 13 00 00           mov eax, [edx+ecx*4+13E0h]        ; charA/charB
	//   0x601AAD  cvtsi2ss xmm0, [ebp+eax*8-204h]                                  ; <- the crash
	// becomes
	//   0x601A9A  8B 84 8A E0 13 00 00           mov eax, [edx+ecx*4+13E0h]
	//   0x601AA1  83 F8 24                       cmp eax, 36                       ; table size
	//   0x601AA4  73 47                          jae 0x601AED                      ; also 0xFF, negatives
	//   0x601AA6  0F 1F 80 00 00 00 00           nop
	// Nothing jumps into these bytes (checked against every rel8/rel32 branch in the exe), and
	// 0x601AED uses neither eax nor ecx. The second read at 0x601AC1 reloads the same index.
	constexpr uintptr_t kSiteRva = 0x00201A9A;
	const uint8_t kOriginal[19] = {
		0x81, 0xBA, 0xE0, 0x13, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00,
		0x74, 0x47,
		0x8B, 0x84, 0x8A, 0xE0, 0x13, 0x00, 0x00 };
	const uint8_t kPatched[19] = {
		0x8B, 0x84, 0x8A, 0xE0, 0x13, 0x00, 0x00,
		0x83, 0xF8, 0x24,
		0x73, 0x47,
		0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 };
}

void InstallBgmPanelOffsetGuard()
{
	uint8_t* site = reinterpret_cast<uint8_t*>(GetBbcfBaseAdress()) + kSiteRva;
	bool match = false;
	__try { match = std::memcmp(site, kOriginal, sizeof(kOriginal)) == 0; }
	__except (EXCEPTION_EXECUTE_HANDLER) { match = false; }
	if (!match)
	{
		LOG(1, "[BgmPanelOffsetGuard] patch site differs; not installed\n");
		return;
	}
	DWORD old = 0;
	if (!VirtualProtect(site, sizeof(kPatched), PAGE_EXECUTE_READWRITE, &old))
	{
		LOG(1, "[BgmPanelOffsetGuard] VirtualProtect failed (%lu); not installed\n", GetLastError());
		return;
	}
	std::memcpy(site, kPatched, sizeof(kPatched));
	VirtualProtect(site, sizeof(kPatched), old, &old);
	FlushInstructionCache(GetCurrentProcess(), site, sizeof(kPatched));
	LOG(1, "[BgmPanelOffsetGuard] installed: music panel portrait offset checks the side it reads\n");
}
