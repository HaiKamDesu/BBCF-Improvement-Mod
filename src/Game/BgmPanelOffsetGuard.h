#pragma once

// Fixes an out-of-bounds read in the character select music panel (BBCF.exe+0x201aad).
//
// FUN_00601780 (script callback 0x286D) adds a per-character offset to a panel portrait. Its
// table is a local array of 36 {x, y} pairs, indexed by the panel's charA (+0x13E0) for the
// main portrait or charB (+0x13E4) for a duet's right side. It only checks charA against 0xFF
// ("no character"). The right-side portrait runs that callback every frame for every song,
// and a solo song has charB = 0xFF, so it reads 0x7F8 bytes past the array: 0x5F4 bytes
// above its own frame, which is past the top of the main thread's stack. That is harmless
// while the memory there is committed, and an access violation when the next region is not
// (the main thread stack ending where another thread's reserved stack begins) - which is
// why it struck after the music cursor had sat on RANDOM for a while and then moved.
//
// The patch checks the index that is actually used, unsigned, against the table size, and
// takes the game's own "no character" exit (offset 0,0) otherwise. In place, no stub.
void InstallBgmPanelOffsetGuard();
