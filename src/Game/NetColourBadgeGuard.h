#pragma once

// Guards the net colour badge of the player room list against an out-of-range colour.
//
// FUN_00655260 draws a room row's colour square from an 8-name table on its stack
// (net_col_def/A..G.hip) indexed by the room's colour (its 5th argument) without a range check.
// Index 8 lands on a zero and the game skips the draw; 9 and up read past the table, and the
// garbage taken as a file name is read as a string: an access violation in FUN_00407f20
// (BBCF.exe+0x7f30) for everyone whose room list shows that room (TempestTim, 2026-12-21:
// read at 0x0000000A). The colour comes from the room's Steam lobby data, which the host's
// game writes, so one bad room crashes every viewer, mod or not.
//
// The patch treats a colour above 8 as 0, the default square.
void InstallNetColourBadgeGuard();
