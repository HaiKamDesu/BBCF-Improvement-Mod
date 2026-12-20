#include "OfflineMode.h"

#include "Settings.h"
#include "logger.h"
#include "utils.h"

#include "Game/MatchState.h"

#include <Windows.h>
#include <cstdint>

namespace OfflineMode
{
namespace
{
	// docs/Decompilation/Scenes.md. Engine/scene object: +0x104 flags, +0x108 game mode,
	// +0x10C scene id, +0x110 next scene, +0x2600 scene step; player block s at +0x118 + s*0x710.
	constexpr uintptr_t kEngine = 0x00C903B0;
	constexpr uintptr_t kMatchPhase = 0x0121968C;    // ms+0x30 phase, ms+0x34 sub-phase
	constexpr uintptr_t kBattleIntro = 0x0123A9D8;   // FUN_00565FA0 static; +0xD4 bit 0x10 = intros playing
	constexpr uintptr_t kBattleVtableLeave = 0x0094FC64 + 6 * 4;   // SCENE_CBattle vtable, slot 6
	constexpr uintptr_t kBattleLeave = 0x00568E90;                 // SCENE_CBattle_Leave, thiscall, ret
	constexpr uintptr_t kResumeSaveKind3 = 0x004A2BF0;             // stdcall(sceneId), ret 4

	constexpr int kModeVersus = 5;
	constexpr int kSceneCharSelect = 6;
	constexpr int kSceneBattle = 0xF;
	constexpr int kSceneWinner = 0x10;

	typedef int(__fastcall* BattleLeaveFn)(void* scene, void* edx);
	typedef void(__stdcall* ResumeSaveKind3Fn)(int sceneId);
	typedef void(__cdecl* FadeStartOutFn)(int frames);
	constexpr uintptr_t kFadeStartOut = 0x004C97B0;

	uintptr_t g_rebase = 0;
	BattleLeaveFn g_origLeave = nullptr;

	template <typename T> T& At(uintptr_t va, uintptr_t off = 0) { return *(T*)(va + g_rebase + off); }

	// Runs right after the game's battle Leave chose the next scene (engine+0x110). In offline
	// versus that is 0x10 (Winner: quote + result menu) after a win, 6 after a draw. Replaces
	// that choice with what the result menu would do (Result_Resolve 0x00628760), and runs the
	// mod hooks the skipped scenes would have fired.
	void AfterBattleLeave()
	{
		const int setting = Settings::settingsIni.offlineAfterMatch;
		if (setting != AfterMatch_CharSelect && setting != AfterMatch_Rematch)
			return;
		if (At<int32_t>(kEngine, 0x108) != kModeVersus)
			return;
		int32_t& next = At<int32_t>(kEngine, 0x110);
		const int chosen = next;
		if (chosen != kSceneWinner && chosen != kSceneCharSelect)
			return;

		// Result_Resolve clears this on every path; the Winner scene is skipped, so do it here.
		At<uint32_t>(kEngine, 0x104) &= ~1u;
		if (setting == AfterMatch_CharSelect)
		{
			if (chosen == kSceneCharSelect)
				return;   // a draw already goes there
			// The result menu's "Character select": both sides pick again.
			At<int32_t>(kEngine, 0x118 + 0x5E4) = 0;
			At<int32_t>(kEngine, 0x118 + 0x710 + 0x5E4) = 0;
			next = kSceneCharSelect;
		}
		else
		{
			// The result menu's "Rematch" is 0xE (VS screen, then the battle). Go to the battle
			// directly: the VS Init's resume save is what fires the mod's palette-index hook,
			// so run it as the VS Init does in mode 5 (Scenes.md "Teleport design", target 2).
			((ResumeSaveKind3Fn)(kResumeSaveKind3 + g_rebase))(0xE);
			next = kSceneBattle;
		}
		// The Winner scene's Init is where the mod hooks the end of a match (Jukebox BGM restore,
		// palette index restore, online palette queue); it never runs now.
		MatchState::OnMatchRematch();
		LOG(1, "[OfflineMode] after the match: scene 0x%X -> 0x%X\n", chosen, next);
	}

	int __fastcall BattleLeaveHook(void* scene, void* edx)
	{
		const int result = g_origLeave(scene, edx);
		__try
		{
			AfterBattleLeave();
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			LOG(1, "[OfflineMode] after-match routing faulted; the game's own choice stands\n");
		}
		return result;
	}
}

void SkipVersusIntros(uintptr_t rebase)
{
	// MatchPhase_Intro 0x0055EFE0 (Scenes.md "Target 3"). Writing the sub-phase the Start press
	// would lead to, with ms+0 bit 0x20000 left clear so the next sub does not wait for a fade:
	// - sub 0 while the intros play: -> sub 2, which clears the intro bit, puts both actors in
	//   stance, fades in and returns to sub 1, which enters the round call on the next tick;
	// - sub 1 with an intro still running: -> sub 3 (camera cut, round call).
	if (*(int32_t*)(kEngine + rebase + 0x10C) != kSceneBattle || *(int32_t*)(kEngine + rebase + 0x2600) != 9)
		return;
	int32_t* phase = (int32_t*)(kMatchPhase + rebase);
	const uint32_t introFlags = *(uint32_t*)(kBattleIntro + rebase + 0xD4);
	if (phase[0] == 0 && phase[1] == 0 && (introFlags & 0x10))
		phase[1] = 2;
	else if (phase[0] == 0 && phase[1] == 1)
		phase[1] = 3;
}

void SkipRoundEnd(uintptr_t rebase)
{
	// The two round-end waits the game lets Start skip (Scenes.md "Round end"), skipped as the
	// press would. ms = 0x0121965C: +0 flags, +0x30 phase, +0x34 sub, +0x48 frame counter.
	if (*(int32_t*)(kEngine + rebase + 0x10C) != kSceneBattle || *(int32_t*)(kEngine + rebase + 0x2600) != 9)
		return;
	uint32_t* ms = (uint32_t*)(kMatchPhase - 0x30 + rebase);
	int32_t& phase = *(int32_t*)&ms[0x30 / 4];
	int32_t& sub = *(int32_t*)&ms[0x34 / 4];
	int32_t& counter = *(int32_t*)&ms[0x48 / 4];
	if ((ms[0] & 0xC00) != 0)
		return;   // tutorial / challenge
	if (phase == 4 && sub == 3)
	{
		// MatchPhase_RoundEnd 0x00563860 sub 3: the winner's pose; Start -> sub 4 (31 frames,
		// fade out, phase 5).
		counter = 0;
		sub = 4;
	}
	else if (phase == 5 && sub == 0 && counter > 30 && (ms[0] & 0x20000) == 0)
	{
		// MatchPhase_RoundResult 0x00563370 sub 0: the result announce; Start after 30 frames
		// -> fade out 30, sub 4 (next round, or phase 7 when the match is over).
		ms[0] |= 0x20000;
		((FadeStartOutFn)(kFadeStartOut + rebase))(30);
		sub = 4;
	}
}

void InstallGamePatches()
{
	const uintptr_t base = (uintptr_t)GetBbcfBaseAdress();
	if (!base)
		return;
	g_rebase = base - 0x400000;
	uintptr_t* slot = (uintptr_t*)(kBattleVtableLeave + g_rebase);
	if (*slot != kBattleLeave + g_rebase)
	{
		LOG(1, "[OfflineMode] battle Leave slot holds 0x%X, expected 0x%X; after-match routing off\n",
			(unsigned)*slot, (unsigned)(kBattleLeave + g_rebase));
		return;
	}
	DWORD old = 0;
	if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old))
		return;
	g_origLeave = (BattleLeaveFn)*slot;
	*slot = (uintptr_t)&BattleLeaveHook;
	VirtualProtect(slot, sizeof(*slot), old, &old);
	LOG(1, "[OfflineMode] battle Leave slot hooked (after match %d, skip intros %d)\n",
		Settings::settingsIni.offlineAfterMatch, Settings::settingsIni.offlineSkipIntros ? 1 : 0);
}

void OnFrame()
{
	if (!g_rebase || (!Settings::settingsIni.offlineSkipIntros && !Settings::settingsIni.offlineSkipRoundEnd))
		return;
	__try
	{
		if (*(int32_t*)(kEngine + g_rebase + 0x108) != kModeVersus)
			return;
		if (Settings::settingsIni.offlineSkipIntros)
			SkipVersusIntros(g_rebase);
		if (Settings::settingsIni.offlineSkipRoundEnd)
			SkipRoundEnd(g_rebase);
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {}
}
}
