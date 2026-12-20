#pragma once

#include <string>
#include <utility>
#include <vector>

// "Keep these display settings?" - the Windows-style safety net for the Interface page.
//
// Saving display settings that need a restart writes the values they replaced to
// BBCF_IM\display_confirm.txt. On the next start a window asks whether to keep the new ones; Keep
// deletes the file, and Revert - or 15 seconds with no answer, as when the picture came out
// unusable - writes the old values back and restarts the game. A file older than 10 minutes (the
// game was closed instead of restarted) is dropped without asking.
namespace DisplayConfirm
{
	// Before the restart: ini key -> the value it had ("Game.*" keys: the game's own Screen Option
	// values, put back through the game).
	void SavePending(const std::vector<std::pair<std::string, std::string>>& previous);
	// Only live game options changed (no restart): ask now; going back re-applies them live.
	void StartLive(const std::vector<std::pair<std::string, std::string>>& previous);
	// Restart once the game has finished saving its display options.
	void RestartWhenSaved();

	// Inside the overlay's ImGui frame, every frame.
	void Draw();
	bool PromptOpen();
}
