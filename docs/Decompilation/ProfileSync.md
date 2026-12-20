# Network-entry profile sync

Boundary: the D-Code sync task (outer network task 3) and the own-profile helpers it drives.
RE and design: `docs/Research/ProfileResetPromptInvestigation.md`. Rewrite:
`src/Network/ProfileSync.cpp`. Addresses are VAs at image base 0x00400000.

Functions the rewrite calls instead of replacing are L2 by design: they are shared with the
rest of the network code and behave correctly.

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x004B0970 | ProfileSyncTask | 1975 | L3 | Whole task, every state; fastcall(task). Single caller 0x4A70BF. |
| 0x004A96D0 | UploadOwnProfile | 162 | L2 | Guarded at entry by the rewrite (upload guard); returns 0 when latched. |
| 0x0049A940 | OwnProfileFetchPoll | 32 | L2 | Tick + poll: -100 pending, 0 ok, 100 failed. |
| 0x004A25C0 | DCodeFetchTick | 210 | L2 | Loader tick; any failure -> cc 6. Shared with room rows. |
| 0x004A0B80 | ProfileLoaderPoll | 42 | L2 | cc 3/4 -> 0, cc 6 -> 100, else -100. |
| 0x004A1DD0 | DCodePayloadValidator | 150 | L2 | Checksum + post-load fix-ups, sets cc 3. |
| 0x004A0CF0 | ProfileLoaderReset | 93 | L2 | Blob reset + loader cc 0. |
| 0x004A0D50 | DCodeBlobReset | 105 | L2 | memset 0x6800 + defaults. |
| 0x004A1F70 | ProfileBuildDefault | 31 | L2 | Reset + cc 4. |
| 0x0049A230 | OwnProfileFetchStart | 179 | L2 | Arms the download (cc 1). |
| 0x004A2740 | (seal with save time) | 133 | L2 | Writes +0x08, the +0x0C save time, then seals. |
| 0x0040DF10 | ProfileChecksum16 | 56 | L2 | Ones'-complement sum, valid iff 0xFFFF. |
| 0x0040DEC0 | ProfileChecksumSeal | 68 | L2 | Writes stamp and checksum. |
| 0x004B8D30 | OwnProfileUploadPoll | 31 | L2 | thiscall(transfer, blob), ret 4. |
| 0x004A9D20 | NetTaskClearRequests | 138 | L2 | Clears task +0x24..+0xA8. |
| 0x004A7F90 | NetTaskDialogBusy | 27 | L2 | +0xAC or +0xB8 set. |
| 0x004A7C30 | NetTaskSwitch | 36 | L2 | thiscall(task, id), ret 4. |
| 0x00778FE0 | (file exists) | 51 | L2 | Used by the dead Save/bbdc.dat path. |
| 0x00779020 | (bbdc.dat reader) | 395 | L2 | SHA-512 + RC4, SteamID key. Reimplemented in ProfileSync. |
| 0x007791B0 | (bbdc.dat writer) | 400 | L2 | Leaks 0x6800 per call. Reimplemented in ProfileSync. |
| 0x00778D00 | (SHA-512) | 243 | L2 | CryptoAPI. |
| 0x00778E00 | (RC4 decrypt) | 222 | L2 | CryptDeriveKey(CALG_RC4) over SHA-512. |
| 0x00778EE0 | (RC4 encrypt) | 223 | L2 | Same, encrypt. |
| 0x004A9DE0 | ProfileRecordMatchResult | 2249 | L1 | After an online match: picks the writer below by match kind and updates the own blob. |
| 0x004A1CA0 | ProfileAddRankedResult | 293 | L2 | Kind 0 (ranked): row+0x24[opp]++, win: row+0xA4[opp]++, streaks, +0xC8 score; rank up/down. |
| 0x004A1C60 | ProfileAddPlayerResult | 59 | L2 | Kinds 1/4: row+0x0C++, win: row+0x10++. |
| 0x004A1C20 | ProfileAddOtherResult | 59 | L2 | Kind 3: row+0x14++, win: row+0x18++. |
| 0x004BDFB0 | (ranked score gain) | 25 | L2 | 100 x n, at most 20000. |
| 0x004A11F0 / 0x004A1310 | (ranked matches / wins of a character) | 58 | L2 | Sums of the two u16[64] arrays; the D-Code card's ranked numbers. |

## Profile blob progress counters (mapped 2026-12-16)

Used by the rollback check in `ProfileSync.cpp` (offsets in `GhidraDefs.h`, `OFFSET_ProfileCharRows`).
64 character rows of 0x180 bytes from blob+0xD4, indexed by the game's character id.

| Offset | Type | Meaning | Only grows? |
|---|---|---|---|
| +0xC0 | i32 | disconnect points (charged before each match, refunded after) | no |
| +0xC8 | u32 | ranked score, + on each ranked win, capped 999,999,999 | yes |
| +0xCC / +0xD0 | u32 | ranked win streak / best | streak no, best yes |
| row+0x00 | packed | rank (FUN_004BE4B0 up, FUN_004BE320 down) | no |
| row+0x0C / +0x10 | u32 | player matches / wins (kinds 1, 4) | yes |
| row+0x14 / +0x18 | u32 | other online matches / wins (kind 3) | yes |
| row+0x1C / +0x20 | u32 | ranked win streak / best, per character | streak no, best yes |
| row+0x24 / +0xA4 | u16[64] | ranked matches / wins against each opponent | yes |

Nothing in the exe lowers the "yes" fields except the whole-blob reset or a download.
Checked on a real profile (Kokonoe row 24: ranked 3353 / 1502, the D-Code's 3,353 matches), and
the mod's reads were compared against an independent Python reader of the same files.
The meaning of kind 3 (vs 1/4) is not named yet; the UI calls it "other online matches".
