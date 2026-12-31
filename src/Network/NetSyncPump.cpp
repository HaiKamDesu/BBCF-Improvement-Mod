#include "NetSyncPump.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"

#include <Windows.h>

#include <cstdint>
#include <cstring>

namespace NetSyncPump
{
namespace
{
	// RollbackMgr_Idle, thiscall(wrapper, int timeout), ret 4 (VA 0x00783430).
	constexpr uintptr_t kIdleRva = 0x00383430;
	const unsigned char kIdleBytes[] = { 0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x83, 0x3E, 0x00, 0x75, 0x0A };
	constexpr uintptr_t kBackendSynchronizing = 0x21768;   // u8, Peer2PeerBackend

	typedef int(__thiscall* Idle_t)(void* wrapper, int timeout);

	int g_ready = -1;            // -1 not checked, 0 off (bytes differ), 1 on
	uintptr_t g_session = 0;     // the backend being synchronized, 0 when none
	DWORD g_startMs = 0;
	int g_frames = 0, g_slowFrames = 0, g_pumps = 0;
	LARGE_INTEGER g_lastFrame = {};

	bool Check(uintptr_t base)
	{
		__try
		{
			return memcmp(reinterpret_cast<const void*>(base + kIdleRva), kIdleBytes, sizeof(kIdleBytes)) == 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	// The wrapper and its backend while a player session is synchronizing, else 0.
	uintptr_t Synchronizing(uintptr_t base, uintptr_t* wrapperOut)
	{
		__try
		{
			const uintptr_t wrapper = *reinterpret_cast<const uintptr_t*>(base + ADDR_RollbackSessionManagerPtr);
			if (!wrapper)
				return 0;
			const uintptr_t backend = *reinterpret_cast<const uintptr_t*>(wrapper + OFF_GgpoMgrBackend);
			if (!backend || *reinterpret_cast<const uintptr_t*>(backend) != base + ADDR_GgpoPeer2PeerBackendVtable)
				return 0;
			if (*reinterpret_cast<const uint8_t*>(backend + kBackendSynchronizing) == 0)
				return 0;
			*wrapperOut = wrapper;
			return backend;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return 0;
		}
	}

	bool Pump(uintptr_t base, uintptr_t wrapper)
	{
		__try
		{
			reinterpret_cast<Idle_t>(base + kIdleRva)(reinterpret_cast<void*>(wrapper), 0);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	void Finish(const char* how)
	{
		LOG(1, "[NetSyncPump] GGPO session %s after %.1f s: %d frames, %d of them over 17.5 ms (the frame limiter pumps GGPO only when a frame is quicker), %d extra pumps\n",
			how, (GetTickCount() - g_startMs) / 1000.0, g_frames, g_slowFrames, g_pumps);
		g_session = 0;
	}
}

void OnFrame()
{
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (!base)
		return;
	if (g_ready < 0)
	{
		g_ready = Check(base) ? 1 : 0;
		if (!g_ready)
			LOG(1, "[NetSyncPump] RollbackMgr_Idle bytes differ from this build's: left off\n");
	}
	if (!g_ready)
		return;

	LARGE_INTEGER now, freq;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&freq);
	const double frameMs = g_lastFrame.QuadPart ? (now.QuadPart - g_lastFrame.QuadPart) * 1000.0 / freq.QuadPart : 0.0;
	g_lastFrame = now;

	uintptr_t wrapper = 0;
	const uintptr_t backend = Synchronizing(base, &wrapper);
	if (!backend)
	{
		if (g_session)
			Finish("synchronized (or closed)");
		return;
	}
	if (backend != g_session)
	{
		if (g_session)
			Finish("replaced");
		g_session = backend;
		g_startMs = GetTickCount();
		g_frames = g_slowFrames = g_pumps = 0;
		LOG(1, "[NetSyncPump] GGPO session synchronizing: pumping it every frame until it runs\n");
	}
	++g_frames;
	if (frameMs > 17.5)
		++g_slowFrames;
	if (Pump(base, wrapper))
		++g_pumps;
}
}
