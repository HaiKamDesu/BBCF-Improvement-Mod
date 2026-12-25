#pragma once

#include <string>
#include <utility>
#include <vector>

// The Training page's master switch, "Training tools" (2026-12-13, Kam).
//
// The lab setup is remembered across sessions: the dummy actions (BBCF_IM\dummy_actions.ini), and
// now the rest of the page too - swap sides on reset, the wake-up override with its delay, skew
// and types, and the snapshot setup time (BBCF_IM\training_state.ini, written when it changes).
// So a setup left on would act at the next start, in a training session that never asked for it.
// The switch turns itself off whenever you leave training mode, and each visit starts it the way
// you last left it ("Remember the switch" in the page's "..." menu, on by default; turned off,
// every visit starts with it off - the clean slate), and while it is
// off the dummy actions, the wake-up override, swap-sides-on-reset and the training input delay
// all stand still - the dummy behaves as in the plain game - without clearing anything. Turning it
// on picks the whole saved setup back up.
//
// The buttons you press yourself (save / load a snapshot, swap sides now, play an action now, the
// TAS tool, the playback slots) work either way: they only ever do something when you ask.
namespace TrainingTools
{
	// Whether the tools act (the switch, or dev automation, whose runs rely on them).
	bool Enabled();
	// The switch as the player set it (what the page shows).
	bool SwitchOn();
	void SetEnabled(bool on);
	// Once per frame: leaving training mode turns the switch off, so every visit starts with
	// the setup paused until you ask for it (Kam, 2026-12-13: most people do not want their lab
	// acting until they need it). With RememberSwitch on, entering training turns it back on if
	// that is how the player last left it (also across restarts, TrainingToolsSwitchLastOn).
	void TrackGameMode(bool inTraining);

	// "Remember the switch" (TrainingToolsRememberSwitch, on by default; off = the clean slate).
	bool RememberSwitch();
	void SetRememberSwitch(bool remember);

	// The page's remembered state, as the training file's key/value pairs (the same keys, so a
	// training file and the saved state read alike).
	using Pairs = std::vector<std::pair<std::string, std::string>>;

	// Once per frame: loads the saved state the first time the page's owner can take it, and
	// writes it whenever it changed. collect: the current state; apply: puts a loaded one back.
	void Update(const Pairs& current, void (*apply)(const Pairs& saved));
}
