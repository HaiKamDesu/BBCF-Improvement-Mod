#pragma once

// The false "DESYNC DETECTED" after a burst into a combo (Karren's report: burst, the victim stays
// down, blue beat combo - the warning every time, gone a few seconds later).
//
// On a burst's first hit the game sets bit 0x80000 in the defender's flags (+0x260), but only when
// the burster is this machine's human player (0x005C1FEF, Engine_IsLocalHumanSide), and clears it
// when the combo ends. +0x260 is in the 90-frame desync checksum, and the checksum's fix-up of each
// object's copy already masks the other local-only bit of that field (0x80) but not this one
// (0x0055D0D9: `and [edi+0x260], 0xFFFFFF7F`). So during a burst combo the burster's machine hashes
// a different value and the checker reports a mismatch at every checkpoint until the combo ends.
//
// The fix changes that mask to 0xFFF7FF7F (one byte, 0x0055D0E1). The instruction edits only the
// checksum stream's copy - the live character is never touched, and the stream is never read back
// on a rollback load - so the game plays exactly the same. Full reasoning:
// docs/Decompilation/DesyncChecker.md.
//
// Mod against mod only (Kam, 2026-12-13). Applied on its own it would also hide the warning from a
// mod user bursting a vanilla opponent, while a vanilla player bursting them still gets it: an edge
// for using the mod, which the mod never gives (see the tournament-legal rule). So it is applied
// only in an online match, as a player, against an opponent whose acknowledge advertised
// ModFeature_BurstDesyncFix (the same fix, setting on). Everywhere else the game hashes as vanilla.
namespace DesyncChecksumFix
{
	// Finds and byte-checks the instruction. Call once the executable is unpacked (hook placement).
	void Locate();

	// Applies or removes the change. Idempotent; writes only on a real change.
	void SetEnabled(bool enabled);

	// True in an online match where this player and the opponent both have the fix
	// (ModFeature_BurstDesyncFix). Cheap enough to ask every frame.
	bool BothSidesHaveFix();
}
