#pragma once

// Fixes the vanilla crash for players whose Steam name is 32 bytes or longer in UTF-8.
//
// LobbyData_SendChat (0x0046B840) sends the player's own persona name to a lobby peer (packet
// 0x2E002E, the "name" message) the moment a peer shows up in the lobby. It copies the name with
//   strncpy_s(buf, 0x20, GetPersonaName(), 0x21)
// i.e. up to 33 bytes into a 32-byte destination without _TRUNCATE. Any name of 32 bytes or more
// makes the secure CRT call its invalid-parameter handler, which fast-fails the game (c0000409,
// no crash report, the log just stops). Steam allows 32 characters, so a 32-character ASCII
// name, 16 Cyrillic letters or 11 Japanese characters are already enough.
//
// The guard points that one call (0x0046B8D4) at our own copy: the same bytes for every name
// that fits, otherwise the longest whole-UTF-8-character prefix that fits in 31 bytes, always
// terminated inside the 32-byte buffer. Display only: the peer just shows the shortened name
// (its name ring already cuts names to 14 characters). Nothing else changes.
void InstallLongNameCopyGuard();

// Dev test (automation command 15): runs sample names through the exact call the game makes at
// 0x0046B8D4 (same arguments, the same buffer size) and logs what lands in the buffer.
// sample -1 = all. vanilla = 1 calls the game's original strncpy_s instead (a long sample then
// reproduces the vanilla fast-fail - the game quits).
int LongNameCopyGuard_RunSample(int sample, int vanilla);
