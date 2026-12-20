#include "DesyncChecksumFix.h"

#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/PerformanceMonitor.h"
#include "Network/Packet.h"
#include "Network/RoomManager.h"

#include <Windows.h>
#include <cstring>

namespace DesyncChecksumFix
{
namespace
{
	// Entity_ChecksumFixup 0x0055D060: `and dword ptr [edi+0x260], 0xFFFFFF7F` at 0x0055D0D9.
	const uintptr_t kInstructionRva = 0x0015D0D9;
	const unsigned char kExpected[10] = { 0x81, 0xA7, 0x60, 0x02, 0x00, 0x00, 0x7F, 0xFF, 0xFF, 0xFF };
	const int kMaskByte = 8;                  // the third immediate byte (0x0055D0E1): bits 16-23
	const unsigned char kVanilla = 0xFF;
	const unsigned char kFixed = 0xF7;        // also clears bit 0x80000

	unsigned char* g_site = nullptr;
	bool g_applied = false;

	bool WriteByte(unsigned char* at, unsigned char value)
	{
		DWORD oldProtect = 0;
		if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &oldProtect))
		{
			LOG(1, "[DesyncFix] VirtualProtect failed (%lu)\n", GetLastError());
			return false;
		}
		*at = value;
		DWORD ignored = 0;
		VirtualProtect(at, 1, oldProtect, &ignored);
		FlushInstructionCache(GetCurrentProcess(), at, 1);
		return true;
	}
}

void Locate()
{
	const uintptr_t base = (uintptr_t)GetBbcfBaseAdress();
	if (!base)
		return;
	unsigned char* site = reinterpret_cast<unsigned char*>(base + kInstructionRva);
	if (memcmp(site, kExpected, sizeof(kExpected)) != 0)
	{
		LOG(1, "[DesyncFix] checksum mask not found at BBCF+0x%X (another game build?); the burst desync fix stays off\n",
			(unsigned)kInstructionRva);
		return;
	}
	g_site = site;
	LOG(1, "[DesyncFix] checksum mask found at BBCF+0x%X\n", (unsigned)kInstructionRva);
}

void SetEnabled(bool enabled)
{
	if (!g_site || enabled == g_applied)
		return;
	const unsigned char want = enabled ? kFixed : kVanilla;
	if (g_site[kMaskByte] != (enabled ? kVanilla : kFixed))
	{
		LOG(1, "[DesyncFix] unexpected mask byte 0x%02X; leaving it alone\n", g_site[kMaskByte]);
		g_site = nullptr;
		return;
	}
	if (WriteByte(g_site + kMaskByte, want))
	{
		g_applied = enabled;
		LOG(1, "[DesyncFix] burst desync fix %s (checksum mask 0x%s)\n", enabled ? "ON" : "off",
			enabled ? "FFF7FF7F" : "FFFFFF7F");
	}
}

bool BothSidesHaveFix()
{
	// Not the live setting: the peer decides from the BDSF this side last advertised, so this
	// side's own entry below is read instead (one side hashing differently = a false DESYNC).
	// A change of the setting reaches both entries together, between matches only, and the peer
	// holds one that arrives mid-match until it ends (RoomManager::SyncOwnFeatures), so it
	// applies from the next match and never changes during one.
	if (!PerformanceMonitor::IsOnlineMatchAsPlayer())
		return false;
	RoomManager* room = g_interfaces.pRoomManager;
	if (!room || !room->IsRoomFunctional() || room->IsThisPlayerSpectator())
		return false;
	// Player 1 and player 2 must both be found and both have it on. The list is the mod users
	// in this match, this side included; a vanilla player is not in it, so "everyone in it
	// agrees" alone would turn it on against a vanilla opponent (this side alone). Spectators
	// (match index 2 and up) never count either way.
	bool seatAgrees[2] = { false, false };
	for (const IMPlayer& p : room->GetIMPlayersInCurrentMatchNonSpec())
	{
		if (p.matchPlayerIndex < 0 || p.matchPlayerIndex > 1)
			continue;
		if (!p.versionKnown || (p.features & ModFeature_BurstDesyncFix) == 0)
			return false;
		seatAgrees[p.matchPlayerIndex] = true;
	}
	return seatAgrees[0] && seatAgrees[1];
}
}
