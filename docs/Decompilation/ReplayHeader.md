# The replay file header

Mapped 2026-12-17 for the replay database (server branch `local/header-and-sets`, migration 009).
Static work on the decompile archive (build 11073075) plus statistics over real files: Kam's 266
saved replays (`Save/Replay`, `archive/`, `favorites/`) and the first 26,000 files of the local copy
of the database's upload folder (1.47 M files; the full table was then backfilled, numbers at the
end). Nothing was run in-game for this doc; the in-game checks it cites are older ones.

## What the file is

A replay is 64 KiB: a **0x8CC-byte header**, then the inputs run-length encoded (pairs of u16 input,
u16 count; see `src/Game/ReplayFiles/ReplayFile.h`). The header is the game's replay manager
`CBattleReplayDataManager` (static 0x0155B470, getter `FUN_0069D2E0`) **from +8**: the save
(`ReplayFile_Encode` 0x0069BC90) copies the first 0x8CC bytes of `manager+8` as they are, and the
theater's load (`Battle_CopyInputBuffer` 0x0069C930) copies them back. So every offset below is
`manager offset - 8`. Code that holds `Obj_PtrPlus8()` (0x0069D2D0) uses file offsets directly.

Who writes it, in match order:

1. **Battle setup.** Offline local versus: `Desc_CaptureFromLiveSlots` 0x0069C690 (from the live
   character slots and options). Online (ranked, rooms, lobby, spectators): `Battle_SetupOnline`
   0x0069C3B0 (from the room record and the two side records of message 0x13). Both write the
   match rules, stage, music, the two per-side blocks and the per-round seeds.
2. **Every round start.** `ReplayRound_Begin` 0x0069D3E0 (called from `BattleEvents_Drain` with
   the round index): copies the burst stocks and both burst gauges into the round record. On
   playback it copies them back instead.
3. **Every frame.** `ReplayRecorder_SampleInput` 0x0069DB60 stores the inputs;
   `ReplayRound_CountFrame` 0x0069E2E0 increments the round's frame count.
4. **Round end.** `Round_RecordResult` 0x0055E990 writes the round's winner (or 2 for a draw).
5. **Match end.** `ReplayHeader_Finish` 0x0069C150: round count, both time stamps, the winner,
   the character copies at 0x230, names and Steam ids, the netplay flags, then seals the header
   (16-bit checksum) with `ProfileChecksumSeal`.

The playback side, `Desc_ApplyToLiveSlots` 0x0069DE70 (replay theater mode 0xB and online), reads
the per-side blocks, stage and music back into the live slots; that confirms the per-side layout.

## Layout

Confidence: **high** = writer and reader both read in the code and the statistics agree with the
meaning; **medium** = writer read, meaning partly inferred; **low** = only seen in data.
"Valid" = share of files whose value is inside what the game can write (26,000 database files /
266 of Kam's). Fields marked **DB** are columns of migration 009.

### Integrity, identity and time

| Offset | Size | Field | Conf. | Validated | Valid |
|---|---|---|---|---|---|
| 0x000 | u16 | checksum of the whole in-memory manager image (0x54ED0 bytes; cannot be checked from the file) | high | code (`ProfileChecksumSeal(manager+8, 0x54ED0)`) | n/a |
| 0x004 | u32 | stamp written by the sealer (`ProfileStampSource`) | high | code | n/a |
| 0x008 | u16 | **header checksum**: ones'-complement 16-bit sum of 0x008..0x397 is 0xFFFF | high | code + recomputed | 99.98% / 100% (the 4 failures are hand-edited files) |
| 0x00C | u32 | stamp of that seal | high | code | n/a |
| 0x010 | u32 | valid = 1 (0 = empty slot in `replay_list.dat`) | high | code (`+0x18 = 1` in the finisher) | 100% |
| 0x018 | u32 | **match end, Unix time (UTC)** from the PC clock | high | 0x018 and 0x020 always describe the same instant at a whole time zone | 100% / 100% |
| 0x020 | 6 x u32 | match end as the recorder's local year, month, day, hour, minute, second | high | equals the text at 0x038 in every file | 100% |
| 0x038 | char[0x18] | the same local time as text (`ctime` format; the server's `date1`) | high | existing server field | 100% |
| 0x058 | u32 | save time, Unix (UTC) | high | same minute as 0x018 in every file | 100% |
| 0x060 / 0x078 | 6 x u32 / char[0x18] | save time, local (date2) | high | as above | 100% |
| 0x050, 0x090 | u32 | always 10 | low | data | |
| 0x098 | u32 | match winner: 0 side 1, 1 side 2, 2 draw (BattleScene+0x62BC0) | high | code; agrees with the last round's winner in 99.99% | existing |
| 0x09C / 0x166 | u64 | side 1 / side 2 Steam id | high | existing | existing |
| 0x0A4 / 0x16E | wchar[0x12] | side 1 / side 2 name | high | existing | existing |
| 0x230 / 0x234 | u32 | side 1 / side 2 character (copied from 0x3B0 / 0x41C at the match end) | high | code; equal to the per-side block in 100% | existing |
| 0x238 / 0x240 | u64 / wchar[0x12] | recorder Steam id / name | high | existing | existing |

**The exact UTC offset of every replay.** 0x018 minus 0x020 is the recorder's offset from UTC,
exactly, in every one of the 26,266 files checked. Migration 006 estimates it from the upload time
instead; of the 26,000 files, the stored estimate agreed with the file for 13,820, **differed for
4,501** (mostly by 60 min: summer time; or 15 min: the round-up) and was unknown for 7,497. The
server branch now takes the time from the file on upload (`replay_header.match_time`), and
`tools/backfill_header.py --times-only` corrects the stored rows from the files (run on the local copy 2026-12-18: 684,462 of 1.6 M rows corrected; production procedure in the server repo's deploy/README.md, "Exact match times").

### Match rules and per-match settings

| Offset | Size | Field | Conf. | Validated | Valid |
|---|---|---|---|---|---|
| 0x304 | u32 | **netplay**: 1 online, 0 local versus on one PC (finisher: 0 when mode 5 with both sides human) | high | code; 0 in 190 of 26,000 files and 6 of Kam's: exactly the 196 files with the extra 1-frame round record that only an offline recording has | 100% (**DB** `netplay`) |
| 0x308 | u32 | 6 (round record slots) | medium | code | constant |
| 0x30C | u32 | room/match value from the room record (`netData+0x22CE4`, offline `FUN_0047C210`) | low | code; 0 in every file | |
| 0x310 | u32 | favourite (star in the replay list) | high | `ReplayFile.h` | |
| 0x314 / 0x318 | u32 | side 1 / side 2 ranked level - 1 (0 = none) | high | existing (server `p1_level`) | existing |
| 0x31C | u32 | second netplay flag, same value as 0x304 | high | code | 100% |
| 0x320..0x397 | | zeroed by the finisher; the mod's "BMI3" Rebellion III mark lives at 0x390 (MusicSelect.md) | high | code | |
| 0x398 | u32 | **rounds to win** (option +0x1C + 1) | high | code (`FUN_00478660`); the winner has this many rounds (draws count for both) in 99.93% | 100% (**DB** `rounds_to_win`; 2 in 98.99%, 3 in 1.0%, 1 in 3 files) |
| 0x39C | u32 | **round timer** in seconds: 30/45/60/75/99, 0 = none (`FUN_004785E0`) | high | code | 100% (**DB** `round_time`; 99 in 99.97%) |
| 0x3A0 | u32 | **stage id** (engine+0x168C; ids in StageSelect.md) | high | read back by `Desc_ApplyToLiveSlots` into engine+0x168C; the mod's bot builder found it against 29 logged battles and loads replays' stages from it | 100% (**DB** `stage`; 77 ids seen) |
| 0x3A4 | u32 | **music id** (engine+0x1690, `Engine_SetBgm` on playback) | high | code | 100% (**DB** `bgm`; 94 ids, max 141) |

### The two per-side blocks: side 1 at 0x3A8, side 2 at 0x414 (stride 0x6C)

Offsets are for side 1; add 0x6C for side 2. Slot = the live character slot `select+0x1648+side*0x20`.

| Offset (s1 / s2) | Size | Field | Conf. | Validated | Valid |
|---|---|---|---|---|---|
| 0x3A8 / 0x414 | u8 | **flags**: 0x02 Stylish (`css+0xA24`, player block +0x538), 0x04 Type B button layout (`CharSel_IsTypeB`, player block +0x534), bits 6-7 the character's own option (slot +0xC; only Noel has one) | medium (bit meanings come from the CSS fields; not checked in-game) | code both ways; 0x02 on 2.1% of files, 0x04 on 83%, 0x40 only with character 2 | 100% (**DB** `p1_flags`/`p2_flags`) |
| 0x3A9 / 0x415 | u8 | health / handicap percent (slot +0x1C): 100, or the 2D lobby cabinet's value (room type 0x50, room +0x42/+0x43) | medium | code; 100 in every file | |
| 0x3AC / 0x418 | u32 | slot +0x18 (offline: option data +0x64; online: side record +0x6A6E) | low | code; 1 in 5 files of 26,000 | |
| 0x3B0 / 0x41C | u32 | character (slot +0) | high | code; equals 0x230/0x234 in 100% | 100% |
| 0x3B4 / 0x420 | u32 | style (slot +0x14) | low | code; 1 in 8 files | |
| 0x3B8 / 0x424 | u32 | variant (slot +4): the shared-seed 0/1 roll at character select | medium | code; 50/50 | 100% |
| 0x3BC / 0x428 | u32 | **colour slot** 0..23 (slot +8; playback clamps anything above 23 to 0) | high | 7 of 7 matches of 2026-12-16 against the mod's `[OnlinePalette] ... (native colour N)` log lines (Hitoshyura 10, GuillotineD 9, Barzhad 3 on side 2); 151 of 151 files of one player (2026-11-14, BotData.h) | 100% (**DB** `p1_color`/`p2_color`) |
| 0x3C0..0x413 / 0x42C..0x47F | | zero in every file | | data | |

### Round records: 6 x 0xA0 bytes from 0x480

Round r (0-based) starts at `0x480 + r*0xA0`.

| Offset in record | Size | Field | Conf. | Validated |
|---|---|---|---|---|
| +0x00 / +0x04 | u32 | the round's two random seeds (MT19937; online from the room record, offline from a timer xor stamp) | high | code |
| +0x08 | u32 | **frames** of the round (incremented per recorded frame, capped by the recorder at 0x3840) | high | code (`ReplayRound_CountFrame`, and the save loops over exactly these counts); sums match the input stream | 
| +0x0C | u32 | **winner** of the round: 0 side 1, 1 side 2, 2 draw | high | code (`Round_RecordResult`); the last round's winner equals the match winner at 0x098 in 99.99%, and the winner holds the rounds to win in 99.93% |
| +0x10, +0x14 / +0x18, +0x1C | u32 x 2 per side | burst stocks at the round start (BattleScene+0x83E48, two per side; 1 = available) | medium | code (`ReplayRound_Begin`, consumed in `FUN_005C0E00`); round 1 is always 1,0,1,0; a stock is 1 exactly when that side's gauge below is full |
| +0x20 / +0x24 | u32 | side 1 / side 2 burst gauge at the round start (CharData+0x5AE4, 0..100000; the mod calls it `overdriveMeter`) | medium | code; always 100000 in round 1 |
| +0x28..+0x9F | | zero in every file | | data |

| Offset | Size | Field | Conf. | Validated | Valid |
|---|---|---|---|---|---|
| 0x840 | u32 | **rounds played** (BattleScene round number at the match end - 1) | high | code; equals the number of round records with frames in 99.99% | 99.99% (**DB** `rounds_played`) |
| 0x844 | u32 | 0 | | | |
| 0x848 | u32 | written to both player blocks +4 on playback (`netData+0x22CE8` online; 2 in every file) | low | code | |

**Offline recordings** have one more round record after the last round, with 1 frame and winner
0: the recorder runs one tick of the next round before the match ends. It is past the count at
0x840, so readers must use that count, not "records with frames".

**What is not in the file**: how a round was won (KO, time out, Astral, Distortion finish), the
health left, the game mode beyond online/offline, the room type (ranked / player room / lobby),
or anything about the set. A draw round (both KO'd or equal health at time out) is the only
finish kind recorded.

## The database columns (server migration 009)

`stage`, `bgm`, `rounds_to_win`, `round_time`, `netplay`, `p1_color`, `p2_color`, `p1_flags`,
`p2_flags`, `rounds_played` (TINYINT UNSIGNED), `round_winners` (SMALLINT UNSIGNED, 2 bits per
round, round 1 lowest), `round_frames` (VARBINARY(12), u16 per round), `match_frames` (MEDIUMINT
UNSIGNED). NULL = file missing or a value outside what the game writes. Parser:
`backend/replay_header.py`; backfill: `tools/backfill_header.py`.

### The whole local copy (1,461,586 rows, backfilled 2026-12-17)

Every row's file was found and read (30 min at ~800 files/s). NULL after the backfill: stage 0,
colours 21, rounds to win 2, round timer 0, round data 37 (corrupt or edited files: a round count
of 0, a frame count past 14400, a winner other than 0/1/2). Rounds to win: 2 in 98.94%, 3 in
1.04%, 1 in 357 rows. Rounds played: 2 in 57.9%, 3 in 41.4%, 4-6 in 0.7%. Local versus (netplay
0): 11,644 rows (0.8%). A Stylish side: 29,649 rows (2.0%). The new columns took the table's data
from 374.1 MB to 409.7 MB (+35.6 MB, 24 bytes a row); indexes unchanged; the .ibd file did not
grow (it had free pages).

## Ledger

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0069D2E0 | ReplayManager_Get | 95 | L1 | Returns the replay manager 0x0155B470 (`CBattleReplayDataManager`), constructing it once. File = manager + 8. |
| 0x0069D2D0 | Obj_PtrPlus8 | 4 | L2 | Returns this + 8: the replay file image of the manager. |
| 0x0069C690 | Desc_CaptureFromLiveSlots | 668 | L1 | fastcall(manager). Offline header: rules 0x3A0/0x3A4 (file 0x398/0x39C), stage/BGM, both per-side blocks from the slots, Stylish/TypeB/option flags, seeds of the 6 round records, frames = 0. |
| 0x0069C3B0 | Battle_SetupOnline | 729 | L1 | fastcall(manager). Online header from netData: rules from the room (+0x34 low nibble rounds, +0x35 timer) or netData+0x22CE0/1, stage/BGM masked ~0x300, per-side blocks from the msg 0x13 records at netData+0x6A68+side*0x10, handicap from a type 0x50 room, round seeds netData+0x6A24../0x6A3C... |
| 0x0069D3E0 | ReplayRound_Begin | 1429 | L1 | thiscall(manager, round). Recording: burst stocks (BattleScene+0x83E48..54) and both burst gauges (CharData+0x5AE4) into round record +0x10..+0x24; playback (online / theater): copies them back, seeds the two MT streams from the record, sets manager+0x64EDC = round, +0x64ED8 = 0. |
| 0x0069E2E0 | ReplayRound_CountFrame | 469 | L1 | Increments the current round's frame count (manager+0x490+round*0xA0, file +0x08); round index from DAT_015C034C. |
| 0x0055E990 | Round_RecordResult | 217 | L1 | (roundState, winnerSide, isDraw) as Ghidra shows it; convention not checked in the assembly. Writes the round's winner (file 0x48C+r*0xA0): winnerSide, or 2 for a draw. |
| 0x0069C150 | ReplayHeader_Finish | 597 | L1 | fastcall(manager). Match end: rounds played (file 0x840), date1 (0x18..0x50), characters to 0x230/0x234, winner 0x98 from BattleScene+0x62BC0, netplay flags 0x304/0x31C, 6 at 0x308, zeroes 0x320..0x393, date2, valid = 1, seals 0x8..0x397 and the whole image. |
| 0x0069BC90 | ReplayFile_Encode | 450 | L1 | thiscall(image, out, size). Zeroes the 64 KiB buffer, copies 0x8CC header bytes, RLE-encodes each round's two input streams for exactly the recorded frame counts. Called through 0x0069BE60 with manager+0x54ED8. |
| 0x0069DE70 | Desc_ApplyToLiveSlots | 671 | L1 | fastcall(manager). Playback: per-side blocks -> slots (char, colour clamped to 0..23, option = flags>>6, variant, style, +0x18, handicap), flags 0x04 -> player block +0x534, 0x02 -> +0x538; stage -> engine+0x168C; `Engine_SetBgm`; file 0x848 -> both player blocks +4. |
| 0x005C0E00 | Burst_StockChange | 227 | L1 | thiscall(char, gain). gain >= 1 sets the side's first empty stock (BattleScene+0x83E48+side*8) to 1; otherwise clears the first full one and, when BattleScene+0x62BAC == 3, takes 100000 from CharData+0x5AE4. |
| 0x004785E0 | Option_RoundTimeSeconds | 103 | L2 | Round timer for the mode: option 0..4 -> 30/45/60/75/99, else 0. |
| 0x00478660 | Option_RoundsToWin | 10 | L2 | Option data +0x1C + 1. |

## Open questions

- Bit 0x04 of the per-side flags is set in 83% of files. It is `CharSel_IsTypeB`, but whether
  Type B is really the common choice (or the default for pads) was not checked in-game.
- The character option in bits 6-7 is only ever set for character 2: what it selects.
- 0x3AC/0x418 (slot +0x18), 0x3B4/0x420 (style), 0x30C and 0x848 are near-constant; their meaning
  would need a match where they differ.
- The burst naming (stocks and gauge) follows the code paths; a capture of a match with a burst
  used would confirm which record fields move.
