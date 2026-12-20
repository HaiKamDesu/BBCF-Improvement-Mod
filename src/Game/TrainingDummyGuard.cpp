#include "TrainingDummyGuard.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/TrainingTools.h"

#include <Windows.h>
#include <cstdint>
#include <cstring>

namespace
{
	// FUN_006D0490: returns the training manager (a static, 0x1792D10).
	constexpr uintptr_t kTrainingManagerRva = 0x002D0490;
	// FUN_006CC4C0: thiscall(trainingManager, side) -> 1 when that side is driven by the
	// training menu's dummy settings (training mode, dummy mode 0 for the non-local side, or
	// the local side while recording).
	constexpr uintptr_t kIsTrainingDummyRva = 0x002CC4C0;
	// FUN_0057E640: fastcall(CharData) -> nonzero for a CPU-controlled character.
	constexpr uintptr_t kIsCpuRva = 0x0017E640;

	// Site A, FUN_005B87D0 (the guard state change, arg 0 = normal guard), 0x5B88AC:
	//   push [ebx+30h] / call FUN_006D0490 / mov ecx,eax / call FUN_006CC4C0 / test eax,eax
	//   jne <return 0>
	// The training dummy is turned away here before the game ever looks at whether it wants to
	// guard, so it never enters CmnAct*GuardPre while an attack is near.
	constexpr uintptr_t kSiteDummyExclusionRva = 0x001B88AC;
	// Site B, FUN_005BF1D0 (the *GuardPre/*GuardLoop handler), 0x5BF437:
	//   call FUN_0057E640 / test eax,eax / je / or ebx, [esi+254h] & 0x800000
	// Staying in the guard state needs "holding back" (input 0xDD), or for a CPU its guard
	// intent bit. The dummy holds no direction, so without this it would leave the guard on
	// the next frame.
	constexpr uintptr_t kSiteGuardHoldRva = 0x001BF437;

	typedef int(__thiscall* IsTrainingDummyFn)(void* manager, int side);
	typedef int(__fastcall* IsCpuFn)(void* chr);
	typedef void*(__cdecl* TrainingManagerFn)();

	IsTrainingDummyFn g_isTrainingDummy = nullptr;
	IsCpuFn g_isCpu = nullptr;
	TrainingManagerFn g_trainingManager = nullptr;
	bool g_proximityInstalled = false;

	bool InTraining()
	{
		return g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
	}

	bool IsTrainingDummyChar(void* chr)
	{
		if (!chr || !g_isTrainingDummy || !g_trainingManager) { return false; }
		const int side = *reinterpret_cast<const int*>(reinterpret_cast<const char*>(chr) + 0x30);
		return g_isTrainingDummy(g_trainingManager(), side) != 0;
	}

	// Replaces the call at site A. Same convention as FUN_006CC4C0 (ecx = manager, one stack
	// argument, callee pops it).
	int __fastcall DummyExclusion(void* manager, void* /*edx*/, int side)
	{
		const int isDummy = g_isTrainingDummy(manager, side);
		if (isDummy && TrainingDummyGuard::ProximityBlockActive())
		{
			// Treated as a player from here on: it guards when its guard intent (set every frame
			// from the training menu's Guard option, CharData+0x254 bit 0x800000) is on and an
			// attack is near, exactly the test a player holding back passes.
			return 0;
		}
		return isDummy;
	}

	// Replaces the call at site B. Same convention as FUN_0057E640 (ecx = character).
	int __fastcall GuardHoldUsesIntent(void* chr)
	{
		const int isCpu = g_isCpu(chr);
		if (!isCpu && TrainingDummyGuard::ProximityBlockActive() && IsTrainingDummyChar(chr))
		{
			return 1;
		}
		return isCpu;
	}

	bool Retarget(uintptr_t site, uintptr_t expectedTarget, void* newTarget)
	{
		unsigned char* p = reinterpret_cast<unsigned char*>(site);
		__try
		{
			if (p[0] != 0xE8 || site + 5 + *reinterpret_cast<int32_t*>(p + 1) != expectedTarget)
			{
				return false;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		DWORD old = 0;
		if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) { return false; }
		*reinterpret_cast<volatile int32_t*>(p + 1) =
			static_cast<int32_t>(reinterpret_cast<uintptr_t>(newTarget) - (site + 5));
		VirtualProtect(p, 5, old, &old);
		FlushInstructionCache(GetCurrentProcess(), p, 5);
		return true;
	}
}

namespace TrainingDummyGuard
{
	bool ProximityBlockInstalled() { return g_proximityInstalled; }

	bool ProximityBlockActive()
	{
		return g_proximityInstalled && Settings::settingsIni.trainingDummyProximityBlock && InTraining() && TrainingTools::Enabled();
	}

	void InstallGamePatches()
	{
		static bool tried = false;
		if (tried) { return; }
		tried = true;
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (!base) { return; }
		g_trainingManager = reinterpret_cast<TrainingManagerFn>(base + kTrainingManagerRva);
		g_isTrainingDummy = reinterpret_cast<IsTrainingDummyFn>(base + kIsTrainingDummyRva);
		g_isCpu = reinterpret_cast<IsCpuFn>(base + kIsCpuRva);

		const bool a = Retarget(base + kSiteDummyExclusionRva, base + kIsTrainingDummyRva, (void*)&DummyExclusion);
		const bool b = a && Retarget(base + kSiteGuardHoldRva, base + kIsCpuRva, (void*)&GuardHoldUsesIntent);
		if (a && !b)
		{
			// Put A back: half the fix would put the dummy into a guard it drops a frame later.
			Retarget(base + kSiteDummyExclusionRva, reinterpret_cast<uintptr_t>(&DummyExclusion), (void*)(base + kIsTrainingDummyRva));
		}
		g_proximityInstalled = a && b;
		LOG(1, "[DummyGuard] proximity block %s\n",
			g_proximityInstalled ? "installed" : "NOT installed (call sites differ)");
	}
}
