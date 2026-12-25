# Stage select: names and pictures

How the mod's stage picker (`src/Game/StageCatalog.*`, `src/Overlay/Widget/StageSelectWidget.cpp`) knows the name and picture of each stage-select cell. Worked out 2026-12-13 from BBCF.exe and the shipped archives; the extraction scripts live outside the repo.

## How (X, Y) maps to a stage (proven from code and data)
1. The CSS stage table is `css+0x1290`. It has 49 rows of 0x50 bytes: `u32 used, u32 key`, then 6 x `{u32 used, u32 stageId, u32 col}`. The cursor is `css+0x21E0` (X = row) and `css+0x21E4` (Y = column). `CssUi_GetChosenStage` (0x60A340) and `FUN_0060a310` read `table + X*0x50 + (Y+1)*0xC`, which is the stageId.
2. The mod hook `GetStageSelectAddr` takes ECX = table base. It sets `stageListMemory = ECX+0xA0` (row 2), `X = ECX+0xF50` and `Y = ECX+0xF54`, and 0x1290+0xF50 = 0x21E0. In Online, Training and Versus, `allStagesUnlockedMemoryBlock` overwrites rows 2..46.
3. `CssUi_Setup` (0x60A3F0) fills the table with 83 calls to `AddStage(stageId, rowKey, _)` (0x609150). A new key takes the next free row. Rows 0 and 1 are AUTO (0x200) and RANDOM (0x100), and the mod never overwrites them. The script replays those 83 calls with every unlock condition taken and compares the result with the mod's block. All 47 rows (X 0..46) match exactly.
4. Stage definitions are in the static table in BBCF.exe at 0x8A6940, stride 0x18: `{id, name, BG_KEY, CODE4, code4, displayName}`, ended by id -1. `FUN_004859c0` copies it to 0xC92AA0 as 0xA0-byte records, at +0x00/+0x20/+0x40/+0x60/+0x80.
5. Thumbnail: `FUN_00608a30` formats `"chsele_stg_%s.hip"` with record+0x60 (code4). For 0x100 it uses `chsele_stg_random.hip`, for 0x200 `chsele_stg_auto.hip`, and for 0x5E/0x5F it uses stage 6. All of these are in `data/ETC/char_select_stage.pac` -> `fhd_hds.pac` -> `chsele_stg_<code4>.hip`. That archive holds 80 HIPs: the stage thumbnails plus auto and random, and `ama2` is an unused "BB4新規 仮" placeholder.
6. Name: `FUN_006069c0` draws record+0x80 of the stage under the cursor. For 0x200/0x100 it draws the literals "AUTO"/"RANDOM".

## Formats
- HIP header: magic `HIP\0`, version 0x125 @0x04, file size @0x08, palette count @0x0C, width @0x10, height @0x14, encoding byte @0x18. Pixel data starts @0x20.
- All the thumbnails use encoding 0x10: 5-byte records `B G R A runLength`. Clamp each run to w*h and stop at the end of the input.
- `hip.py` also handles 0x01: the palette (BGRA x count) at 0x20, then `(index, run)` pairs. No thumbnail uses it.
- The C++ port needs: zlib inflate of the DFASFPAC wrapper, an FPAC directory lookup (outer pac, then the `fhd_hds.pac` entry, then the hip), and the run-length expansion. The archive is 39 MB on disk, so it is better to cache the decoded thumbnails or decode them lazily than to inflate the archive every time the CSS opens.

## Names / language
- The displayed name comes from BBCF.exe, not from localisation. The same string is used in every language, so `name_jp` is null: the game has no Japanese stage names on this screen.
- `data/localize/*_idlist.txt` lists `BG_*` keys, but jpn has the same English strings. It also has placeholders for late stages (NIGHTMARE, SHRINE, TANKER, PLANT, BLUEGATE_2, BLUESPHERE, "Lessons 2"), so do not use it.
- `name_raw` is the exact exe string. `name_en` replaces `|` with `'` and `^` with `:`: "Magister|s City", "Kagutsuchi PORT AM 10^30" / "PM 9^00" / "PM 4^45", "re^idol". These are inferred stagefont glyph mappings and have not been checked on screen.
- Duplicate names are real. "Sight of Gods" appears 3x (amat/ama3/ama5) and "Grave Marker Of Bases" 2x (gbrk/gbr2). Tell them apart by image or code.

## Uncertain / open
- **Index 78 = {47,0}**: there is no row 47. The game builds 47 rows (X 0..46), and the mod's block ends inside row 46 (3536 bytes = 44.2 rows from row 2). Row 47 is zeroed by `FUN_0060b6d0`, so confirming it would select stage id 0 (`BG_BASE`, "Base", data/BG/cmn/bg_base.pac). It has no thumbnail, so the panel would probably look blank. It looks like an off-by-one in `stages[]` (79 entries vs 78 real cells).
  In-game check: in Versus, set X=47, Y=0 from the F1 stage picker, screenshot the stage select, confirm, and see which stage loads. Expect Base or a blank/odd panel. The likely fix is to drop that entry.
  Separate from that entry: the mod's hidden stages use row 47 too. `StageCatalog::Pick` writes it (row used, key 0x7F, cell 0 used with the stage id), so Base is picked there as a used cell holding id 0, never as a zeroed row. The game (`CssUi_GetChosenStage`, `CSS_FinishToMatch`, Msg 0x16, `Battle_SetupOnline`) has no special case for stage 0; only 0x100/0x200 are special.
- In vanilla, without the mod's overwrite, locked conditional rows/columns are missing. Then rows after X=29 shift (the conditional keys 0x2C/0x2F/0x2E/0x27/0x2D/0x2A/0x2B), and row 30 can lose 0x2F/0x31. The mapping above assumes the mod's block is applied, which happens in Online, Training and Versus.
- The 0x5E/0x5F "Downtown" BB/GS variants cannot be reached through X/Y. Stage 6 picks them from css+0xA48.

## Hidden stages, checked in game (2026-12-16)
Each id was loaded with bbcfctl's teleport (`teleport:versus:...:<stage id>`) on the test copy, and photographed with the dev command `stage.clean 1` (src/Overlay/TestUi.cpp: HUD hidden, both characters at scale 0, so only the stage shows). File evidence = md5 of `data/BG/<dir>/bg_<name>{,_img,_vtx}.pac`; the load path is `FUN_00485640` (directory by id range; 0x5F, and 0x5E unless its last argument is set, load stage 6's `downtown` files).

| id | name | verdict | evidence |
|---|---|---|---|
| 0x00 | Base | distinct, offered since 2026-12-23 as "Base (developer stage)" | developer grid with old placeholder art; players reskin `data/BG/cmn/bg_base.pac`. The hidden row is empty by its used flags (row +0x00, cell +0x08), not by id 0, and the catalogue marks normal stages with hiddenStageId -1. Checked in game 2026-12-23: picked from the F1 picker at the training character select (the game's panel reads "Base"), match, F2 card "this match's stage"; versus round 2 and rematch stay on it; the versus replay (header stage 0) plays on Base in vanilla BBCF (mod DLL removed), the same descriptor path an online match takes |
| 0x15 | Takemikazuchi | distinct | own files; the game ships its thumbnail (`chsele_stg_take`) |
| 0x16 / 0x17 | Master Unit / gate_open_3 | not offered | crash at match load (BBCF.exe+0x57b5a) |
| 0x27 | Sight of Gods (2) | near-copy of 0x26 | same textures as 0x30 (`_img` md5 equal), different from 0x26; differs from 0x26 in the side pillars and clouds |
| 0x30 | Sight of Gods (4) | near-copy of 0x27 | `_img` identical to 0x27, own `.pac`/`_vtx`; screenshot nearly the same as 0x27 (mean pixel diff 3/255) |
| 0x29 | Forbidden Gate | near-copy of 0x33 | own files; the monolith's lines are dark (0x33's glow blue) |
| 0x35 | Embryo (open) | variant of 0x26 | own files; the Sight of Gods scene, different sky/clouds |
| 0x37 | test_1 | distinct | an early Hidden Field (day, candles) |
| 0x38 | test_2 | distinct | a globe arena (prototype) |
| 0x39-0x3B | test_3..5 | not offered | untextured or broken geometry |
| 0x59 | Lessons (old) | distinct | the blue grid training room (main_old); 0x36 Lessons is the orange one |
| 0x5A | gate_open | not offered | crashed the game at match load (no `_vtx`); 0x5B / 0x5D have no `_vtx` either and were not tried |
| 0x5C | station | not offered | `main_old/bg_station` not shipped |
| 0x5E | Downtown (BB) | near-copy of 0x06 | `bg_downtownbb*` differ slightly from `bg_downtown*`; screenshot differs in lantern/neon animation only |
| 0x5F | Downtown (GS) | duplicate of 0x06 | loads `bg_downtown`; screenshot pixel-identical to 0x06 at the same frame. Dropped |

The pictures for the hidden stages without a game thumbnail are in `resource/stages/` (embedded): 1920x719 band at y=180 of a 1920x1080 shot, scaled to 684x256, masked with the game thumbnails' octagon, then 456x171.
