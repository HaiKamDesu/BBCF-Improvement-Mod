#pragma once

// A fix to the vanilla training dummy (setting TrainingDummyProximityBlock, a switch on the
// Training page's dummy card). Training mode only,
// with the page's Training tools switch on; the reverse engineering is in the .cpp.
namespace TrainingDummyGuard
{
	// Retargets the two game calls the fix needs. Once, at hook placement.
	void InstallGamePatches();

	// Whether the game code the fix needs was found and patched.
	bool ProximityBlockInstalled();

	// Whether the fix is acting right now (setting on, training mode, Training tools on).
	bool ProximityBlockActive();
}
