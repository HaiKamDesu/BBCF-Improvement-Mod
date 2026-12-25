#pragma once

#include <string>

// 4 GB mode: the large-address-aware flag set in BBCF.exe itself.
//
// BBCF is a 32-bit game and gets 2 GB of memory; with the flag Windows gives it 4 GB (64-bit
// Windows only). The flag is one bit of the exe's header and Windows reads it when the process
// starts, so it has to be in the file on disk before the game starts.
//
// Why BBCF.exe itself, and not a separate copy (2026-12-13). Until 9.0 the mod kept a flagged copy,
// BBCF_IM_4GB.exe, and the stock BBCF.exe started it and waited. That left BBCF.exe untouched, but
// Steam then saw two game processes. Since Steam's client update of 2026-11-24, background
// recording and clips of the game came out silent: the audio is captured from the process Steam
// started (BBCF.exe), which plays no sound, while the copy did. The two processes also made the
// overlay, OBS capture, firewall rules, NVIDIA profiles and Windows' per-exe settings each need
// their own workaround. With the flag in BBCF.exe there is one process again, and all of that
// works as in the plain game.
//
// What it costs, and why that is acceptable:
//   - BBCF.exe on disk differs from Steam's by that one bit (its header checksum is 0, unused).
//   - Steam's "Verify integrity of game files" and game updates put the stock exe back. The mod
//     then sets the flag again at the next start and restarts the game once through Steam.
//   - Settings > Uninstall clears the flag: BBCF.exe is then byte-identical to Steam's.
//   - Removing dinput8.dll by hand leaves the flag on. A flagged BBCF.exe without the mod was
//     tested on 2026-12-13 (intro, title, menus, a training match with effects): it plays like
//     the stock game. The game only goes above 2 GB where the stock exe would already have run
//     out of memory, and that is where the fixes in LargeAddressAware.h matter. Verify in Steam
//     restores the stock exe in any case.
//
// A running exe cannot be overwritten, but it can be renamed: the flag is written by moving the
// running BBCF.exe aside (BBCF.exe.bbcfim-old, deleted at the next start) and putting the changed
// file in its place, then the game restarts once so Windows reads the new header.
//
// Updating from a version that had the copy: the first start deletes BBCF_IM_4GB.exe and the
// registry values and NVIDIA profile entry that were made for it, then sets the flag in BBCF.exe
// (LargeAddressSpace=1 carries over). Firewall rules made for the copy need admin rights to
// remove; they name a file that no longer exists and do nothing. Uninstall removes them.
//
// On by default since 9.0.1: a player who never chose (LargeAddressSpace missing or -1) gets it
// turned on by the first start, which flags BBCF.exe and restarts once, with no question. It is
// still a setting (Settings > 4 GB mode) and 0 is kept. Under Wine/Proton the old behaviour stays
// (Proton already gives 4 GB; plain Wine is asked).
//
// Fallbacks, all ending in the stock 2 GB game with the mod: turned off, 32-bit Windows, BBCF.exe
// cannot be written, or a 4 GB start died before it showed a window (then LargeAddressSpace is
// set to 0 and the flag cleared). Every decision goes to BBCF_IM\LargeAddressSpace.log.
namespace LaaExe
{
	// From DllMain, once GameBuildGuard accepted the build. True when this process only restarts
	// the game (BBCF.exe was just switched to or from 4 GB): DllMain then skips the rest of the
	// mod's init, and the game's WinMain returns at once.
	bool OnProcessAttach();

	// True in the process that only restarts the game (OnProcessAttach returned true).
	bool IsRestartingProcess();

	// Once the log is open: how this process came to be running. Also finishes cleaning up after
	// the old BBCF_IM_4GB.exe (its NVIDIA profile entry: nvapi.dll cannot load from DllMain).
	void LogSummary();

	// The in-game question: only under plain Wine (a stock exe without 4 GB from the platform on
	// 64-bit, LargeAddressSpace still -1). Everywhere else a missing choice means on.
	bool ShouldAsk();

	// Accept: set the flag in BBCF.exe, save LargeAddressSpace=1, and close the game so the updater
	// can start it again through Steam. Does not return on success.
	bool AcceptAndRestart(std::string& error);

	// 4 GB mode is possible at all here (64-bit Windows: a 32-bit game gets 4 GB only there).
	bool IsPossible();
}
