#pragma once

// The game's own Display Options > Screen Option values, read and written in the game's option
// data, applied and saved exactly the way that menu does it (docs/Decompilation/Display.md). The
// mod's Interface page is a second view onto these same values: change one there or in the game's
// menu and you end up in the same place, saved in the same bbsave.dat.
namespace GameDisplayOptions
{
	struct Values
	{
		int resolutionIndex = -1;   // into the game's display-mode table
		int width = 0, height = 0;  // that mode
		int renderingMode = 0;      // 0 the resolution, 1 1280x768, 2 2560x1536, 3 3840x2304
		int screenMode = 0;         // 0 windowed, 1 borderless, 2 fullscreen
		int keepAspect = 0;         // the game's Keep Aspect Ratio (keeps 5:3), 0/1
		int vsync = 0;              // 0/1
		int antiAlias = 0;          // 0 off, 1 2x, 2 4x (3/4: other game modes)
		int displayFps = 0;         // 0/1
		int bloom = 1;              // Light Bloom Effect, 0/1 (stored inverted in the game)
		int blur = 0;               // Blur Filter, 0/1
		bool operator==(const Values& o) const;
		bool operator!=(const Values& o) const { return !(*this == o); }
	};

	// False before the game has its option data.
	bool Read(Values& out);
	int ModeCount();
	bool Mode(int index, int& width, int& height);
	int FindMode(int width, int height);

	// Writes them, applies them (App_ApplyDisplayOptions, as the menu does) and saves them with the
	// game's background save (only once the main menu has been up, never in a battle), on the game
	// thread at the next Tick. forceReset: re-apply even if no game value changed (the mod's fit or
	// filter did - they take effect at the device reset this causes); then nothing is saved.
	void RequestApply(const Values& values, bool forceReset = false);
	bool ApplyPending();

	// The per-frame step (game thread, from EndScene).
	void Tick();
}
