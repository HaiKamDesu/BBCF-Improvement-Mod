#pragma once

#include <string>
#include <utility>
#include <vector>

struct settingsIni_t;

// The Settings window's "Interface" page. Three things to set: the game's resolution (its own
// option, grouped by shape), how its picture fits the window, and how big the mod's own windows
// are - with a preview of this screen. Everything else (scaling filter, V-sync, anti-alias, bloom,
// screen mode, the game's 5:3 Keep Aspect Ratio and fixed render sizes...) is under Advanced.
// The game's values are a second view onto its Display Options > Screen Option, applied and saved
// the way that menu does it; nothing changes until the window's Save.
namespace InterfaceSettingsPage
{
	// When the Settings window opens: the game's current values become the draft.
	void OnOpen();

	// Returns true when something that needs a restart changed this frame.
	bool Draw(settingsIni_t& draft);

	// On Save: applies the game-side draft (as the game's menu would) and the live picture
	// settings, and returns the values they replaced for the keep-or-go-back check ("Game.*" keys
	// for the game's own values). Empty if nothing live changed.
	std::vector<std::pair<std::string, std::string>> CommitGame(const settingsIni_t& draft);

	// The GUI scale being previewed on the open page (the slider let go of), or <= 0.
	float PreviewGuiScale();

	// The ini keys this page owns that only take effect after a restart.
	extern const char* const kRestartKeys[];
}
