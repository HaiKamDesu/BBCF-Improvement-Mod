#pragma once
#include <cstdint>

// Offline versus helpers for setups where the same people play many games in a row (meetups,
// tournament stations, a friend on the couch). Every part is a setting, off by default, and only
// acts in offline versus (game mode 5): online, ladders, training and replays are never touched.
// Plan and research: docs/OfflineMode.md. Game side: docs/Decompilation/Scenes.md.
namespace OfflineMode
{
	// Byte-checked patch of the battle scene's Leave slot, applied once at hook time.
	void InstallGamePatches();

	// Once per rendered frame (D3D EndScene, main thread), between two game ticks.
	void OnFrame();

	// Versus character intros: cut them the way Start does, without the fade. Call between ticks
	// while the battle scene runs; does nothing outside the intro. Shared with automation hurry.
	void SkipVersusIntros(uintptr_t rebase);

	// Round end: the winner's pose and the result announce, cut the way Start cuts them.
	void SkipRoundEnd(uintptr_t rebase);

	// What happens after an offline versus match (setting OfflineAfterMatch, same order in
	// SettingsIniWindow's kOfflineAfterMatchOptions).
	enum AfterMatch
	{
		AfterMatch_Results = 0,      // vanilla: winner quote, then the result menu
		AfterMatch_CharSelect = 1,   // straight to character select (the result menu's own choice)
		AfterMatch_Rematch = 2,      // straight into the same match again, no VS screen
	};
}
