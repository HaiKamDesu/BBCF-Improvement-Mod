# Character select music menu and the stage/BGM choice online

How the mod's music picker (`src/Audio/MusicCatalog.*`, `src/Overlay/Widget/MusicSelectWidget.cpp`), the default stage/song (`src/Game/DefaultSelections.*`) and the hidden stages work. Worked out 2026-12-13 from BBCF.exe, the UI script and the shipped archives; the extraction scripts live outside the repo.

In-game results (2026-12-13, training through character select): a song not unlocked on the save (HAKAISHIN) added to the menu by the mod plays in the match; the default stage and song are applied when character select opens; hidden stages 0x15, 0x27, 0x29, 0x30, 0x35, 0x59, 0x5E, 0x5F load; 0x16 (Master Unit) and 0x17 (gate_open_3) crash at match load (BBCF.exe+0x57b5a). Not yet tried: a hidden stage or a locked song against an opponent without the mod.

## A. CSS music select

### Menu object
The menu object is `css+0x2450`. The mod's `musicSelect_X` points to its base. The mod's hook sits in `MusicList_Reset` (0x4E9300). (H)

| offset | meaning |
|---|---|
| +0 | X (row) |
| +4 | Y (column) |
| +8 + row*0x14 | `{key, id col0, id col1, used, defaultCol}`, 0x47 rows max |
| +0x594 | row count |
| +0x5AC | last confirmed id |

- Reset fills key and both ids with -1. (H)
- **Column 1 holds the CF arrangement and is the default column for those rows. Column 0 holds the bought "old" version (ids 112-141, `9xx_*_old.pac`).** (H)
- Up and Down change the row and jump to that row's default column (`FUN_004e9490`, `FUN_004e93c0`). Left and Right toggle the column and skip -1 cells (`FUN_004e91c0`, `FUN_004e9520`). (H)
- Confirming runs `FUN_004e9200`: `+0x5AC = cell[X][Y]`. (H)

### How the list is built
`FUN_0060B590` builds the list in this order (H):
1. `MusicList_Clear`
2. `AddDefault` (key 0x45, id 0x200 = AUTO)
3. `AddRandom` (key 0x46, id 0x100)
4. `MusicList_AddAll(unlockAll)` (0x4E6A90)
5. `FUN_004E8280(unlockAll)`
6. Fixed rows for keys 0x43, 0x44, 0x40, 0x41 and 0x42, holding ids 57, 54, 94, 95 and 96.
7. `FUN_004E93F0`, which places the cursor.

A row's number is the order in which its key first appears. With everything unlocked there are 67 rows (0-66) and 4 rows to spare. Fatal Judge is then row 58. The repo comment says 59; check that on screen.

`unlockAll` is true when the match is online and `FUN_0060B450()` is false, that is, on the **non-deciding** side. (H)

### What gates each track (H)
- **Always present:** AUTO, RANDOM, CF themes ids 0-28 and 30, the duets 36-48, Sector7, SIX-HEROES, Fatal Judge, THE HIGHLANDER, Bang/Omae, Pandora tears, SHINSOU and Stardust Memory.
- **Old versions (column 0):** shop item 475-503 bought. The check is `FUN_004B9890`: `save+0x1CC[item] > 1`, or a global unlock bit or mode. The unlockAll flag overrides it. **Awakening The Chaos (NY, id 11) has no old cell.** `911_btl_ny_old.pac` (id 123) ships, but the game never offers it.
- **Character themes:**
  - Ids 29 (PH) and 31 (MI) need `MessageQueuePost(char)`, which is really "character selectable/owned". **unlockAll does not override this check.**
  - Ids 32-35 (SU, ES, MA, JB) use the same check, plus the unlockAll override.
  - END GAZER (id 63) needs ES and GOD OF WAR (id 49) needs SU, both with the override.
- **THE WORLD END (61) and HAKAISHIN (62):** need `DAT_00D02B38 & 1` (`FUN_004B9900`), with the override. This is a save-progress bit, not a Steam DLC check. The same bit gates CSS stages bluegate_2, BLUE and amaterasu_3. It is probably a story-clear flag (L).
- **Never in the menu, although the audio ships:** ids 53 (`083_bangthem`), 58 (`088_bangthem2_short`), 123, and 64-111 (opening, menus, astral, and so on).

### Title text (H)
- `FUN_00601F90` draws the title. It looks the id up in the exe table **0x95ADE0**, which has 0x80 slots of `{id, char* title, artType, charA, charB}`. AUTO and RANDOM are literals.
- The titles are not localized. The CSS does not read `*_idlist.txt`.
- `;` in a title is the "II" glyph (M). The exe has "Rebellion ;" where the idlist has "Rebellion II".

### Image per track (H)
There are no jackets. `FUN_00601040` picks the art by `artType`:
- **0, character theme:** `chara_bgm_base.hip` tinted with the character's colour (`FUN_00643670`), plus that character's CSS portrait `cmn_ch_a_<cc>.hip` from `data/common/cmn_ch_a_<cc>.pac > fhd_hds.pac`. The portrait is 2048x2048. `FUN_0060FD70` packs the portraits into the `bgm_select_char01` and `bgm_select_char02` textures.
- **1, duet:** two portraits (`charA`, `charB`) composited with `chara_bgm_vs.hip` and `chara_bgm_mask_vs_L.hip` / `chara_bgm_mask_vs_R.hip`. The layout is in section E.
- **Other types use a fixed image:**

  | artType | image |
  |---|---|
  | 2, 8-12, 0x12 | `chara_bgm_cmn.hip` (Fatal Judge, Pandora, SHINSOU, Stardust, Bang, Omae, HAKAISHIN) |
  | 3 | `bossrg` |
  | 4 | `bosshz` |
  | 5 | `sixheroes` |
  | 6 | `seven` |
  | 7 | `douchara` |
  | 0xD | `highlander` |
  | 0xE | `ninefamily` |
  | 0xF | `bloodline` |
  | 0x10 | `esvsphce` |
  | 0x11 | `bossmi` |
  | 0x13 | `auto` |
  | 0x14 | `random` |

  All are 512x256 RLE BGRA HIPs in `data/ETC/char_select_simg.pac > fhd_ads.pac`. All of them are extracted to `img/`.

### Selecting a track the player has not unlocked (H/M)
- Writing the cursor alone is not enough. `MusicList_GetSelected = cell[X*5+Y+3]`, so a cursor past `+0x594` or on a -1 cell yields -1, garbage or a stale id. (H)
- The row must exist. Do one of these after `FUN_0060B590` returns:
  - call `FUN_004E6990` (thiscall: list, key, id, col, setDefault);
  - write a row and bump `+0x594`;
  - force `unlockAll = 1`. That covers everything except ids 29 and 31.
- Every menu id's `.pac` ships in `data/Sound/BGM`. Of table ids 0-141, only id 70 `151_cs_ending.pac` is missing, and it is not a menu track. (H)
- `Engine_SetBgm` (0x47FF60) does no unlock check. (H)
- Playback indexes the 0x9DC650 filename table. (M, from the repo's earlier work)

## B. Online sync (H unless marked)

### Who decides
The decider is the side where `FUN_0060B450` is true:
- in a lobby room (`net+0x22D40`: low nibble 1, high nibble 5), the side-0 seated player;
- otherwise `FUN_0049A340()==1`, the "1P/host" entry.

Only the decider runs `CssUi_StageTick` and `CssUi_MusicTick` (`CssUi_OnlineTick` 0x60E9F0). (M as to which real player that is)

### What is sent
Ids are sent, never cursors.
- **Msg 0x15 (live preview):** `{u32 0x0015000C, u32 roomId, u16 stageId, u16 bgmId}`. It is sent by `FUN_0049E780` whenever the decider's stage or music cell changes. 0xFFFF means unchanged.
- **Msg 0x16 (decision):** sent by `Room_SendStageMusic` 0x49DE90 from `CssUi_ConfirmSide`.
  - stage = `CssUi_GetChosenStage`, OR 0x100 if it was RANDOM, or `PickRandomStage|0x200` for AUTO;
  - BGM = the cell id, or `RandomizeHelper|0x100` (random **from the decider's own menu**), or `Bgm_DefaultForPair|0x200`.
  - The 0x100/0x200 flags stay in the value so that a rematch (`Match_SendRandomStage` 0x4A9B60, host only) re-rolls.

### Receiving
- `Msg15_Handler` 0x49C580 and `Msg16_Handler` 0x49BE10 store the raw u16 in `netData+0x6A1E` / `+0x6A20`. Msg 0x16 also sets the decided flags `+0x6A1C` / `+0x6A66`. **There is no range or unlock check.**
- The non-decider's CSS only mirrors the value. `FUN_0060E1F0` and `FUN_004E94C0` move its cursor if they find the id in its tables, and otherwise leave the cursor alone (cosmetic).
- The match on **both** peers takes `Battle_SetupOnline` 0x69C3B0: `desc+0x3A8 = stage & ~0x300` and `desc+0x3AC = bgm & ~0x300`. Then `Desc_ApplyToLiveSlots` sets `engine+0x168C` and `Engine_SetBgm`. The CSS cursor is not used.
- Offline, `CSS_FinishToMatch` reads the cursors instead.

### What a vanilla opponent does with an unusual id
- **Stage the vanilla CSS never offers but whose data ships:** it should load. The loader `FUN_00485640` builds `data/BG/<dir by id range>/bg_<record name>` and does no list check. The mod already sends locked CSS stages this way. (M)
  - id 0x5C would fail to load, because `main_old/bg_station*.pac` does not exist.
  - ids above 0x5F index past the 96 definition records: crash or garbage (M).
- **BGM the vanilla player has not unlocked:** the vanilla non-decider builds its menu with unlockAll, so the preview shows the track (except ids 29 and 31 when that character is not owned). The id is played straight from 0x9DC650 and the file ships. The expected result is that it plays (M).
  - ids at or above 0x100 lose their flag bits.
  - ids at or above 175 index past the filename table.

## C. Hidden stages
There are 20 stage definitions with no AddStage in `CssUi_Setup`, all unlocks taken. Load paths below are the ones `FUN_00485640` builds. (H)

| id | name / display | files |
|---|---|---|
| 0x00 | base "Base" | cmn, 506-byte pac: an empty placeholder |
| 0x15 | takemikazuchi | main, ok; used by special mode 0x11 (with BGM 0x3C) |
| 0x16 | masterunit | main, ok |
| 0x17 | gate_open_3 | main, ok |
| 0x27 | amaterasu_2 "Sight of Gods" | main_cf, ok; thumbnail is the "仮" placeholder |
| 0x29 | bluegate "Forbidden Gate" | main_cf, ok |
| 0x30 | amaterasu_4 "Sight of Gods" | main_cf, ok |
| 0x35 | embryo_open | main_cf, ok |
| 0x37-0x3B | test_1..5 | test, ok (dev stages) |
| 0x59 | training "Lessons" (old CP one) | main_old, ok |
| 0x5A / 0x5B | gate_open, gate_open_2 | main_old, pac+img, no vtx |
| 0x5C | station (duplicate of 0x01) | **main_old/bg_station missing**: will not load |
| 0x5D | monolis_fall "Adventus -12-" | main_old, pac+img, no vtx |
| 0x5E / 0x5F | Downtown BB / GS | variants of stage 6. Reachable in vanilla only through `css+0xA48` or a 1% roll on Downtown. 0x5F loads `bg_downtown` |

"The stage only accessible through modding": the code alone does not settle which one players mean (L).
- The most likely are the story-only finished stages Takemikazuchi (0x15), Master Unit (0x16) and Embryo open (0x35), and the Gate/Amaterasu variants.
- The test_N stages are dev stages.
- Check by loading each one.

## D. Default selection timing (H)
Online and offline both go through `SCENE_CCharSelect_Start` 0x611F10 and then `CssUi_Setup` 0x60A3F0.

**Stage cursor**
- `CssUi_Reset` runs first.
- Then, only when stage select is on (`css+0x954 & 1`), `FUN_0060B6D0` clears the table and sets X=Y=0. This is the mod's `GetStageSelectAddr` hook.
- The `AddStage` calls follow, then the mod's `OverwriteStagesList`.
- Finally `FUN_0060B790` sets X/Y = `css+0x2448` / `+0x244C`, the last confirmed cursor. `CssUi_StageTick` saves those on confirm; the ctor 0x608D10 initialises them to -1. If they are invalid the cursor becomes 0,0 (AUTO).
- Set a default either **after `FUN_0060B790` returns** or by writing `css+0x2448` / `+0x244C` before the CSS opens.

**Music cursor**
- `MusicList_Reset` (inside `CssUi_Reset`) sets X=Y=0. This is the mod's `GetMusicSelectAddr` hook.
- Then, inside `CssUi_Setup` and only when `*css != 0`, `FUN_0060B590` builds the rows.
- Its last call is `FUN_004E93F0`, which puts the cursor on the row and column holding `list+0x5AC` (= `css+0x29FC`, the last confirmed id; -1 from ctor `FUN_004E6960`), or on 0,0 (AUTO).
- Set a default either **after `FUN_0060B590` returns** or by writing `list+0x5AC` before the CSS opens.

**Online**
- The same setup runs on both peers.
- From then on, the non-decider's cursors are overwritten every tick from netData (`+0x6A1E` / `+0x6A20`), so only the decider's default matters.
- The decider sends msg 0x15 only when its cell changes during a tick. A default written at setup is not previewed to the opponent until the decider moves, but msg 0x16 carries the confirmed id. (M)

## E. How the panel picture is drawn (spec for a C++ port)

### Where it is defined (H)
- The panel is not hard-coded. It is the CSS UI script `data/ETC/char_select_obj.pac > Script.bin` ("ETC\0" format):
  - header `{"ETC\0", u32 0x3E9, u32 nStates, 0, u32 statesOff, nStates, u32 recOff, nRecs, u32 imgOff, nImgs, u32 strOff, strLen}`;
  - a state is `{char name[32], u32 firstRec, u32 recCount}`; a record is 32 bytes, `{u32 op, i32 args[7]}`;
  - images are `{u32 strOff, u32 len}` into the string pool. `tools/etcscript.py` dumps it.
- The ops run through `FUN_00645cf0` (base UI object; vtable 0x95FC7C, op N calls vtable slot 0x10+4N) and `FUN_005fe3c0` (CSS object; vtable 0x960F7C, ops 0x2822+).
- The ops the panel uses:

  | op | args | meaning |
  |---|---|---|
  | 0x10 | 0, img | set image |
  | 0x1D | p | draw priority (+0x1180); a lower value draws later, on top |
  | 0x38 | x, y | position relative to the parent (+0x10F8) |
  | 0x75 | px, py | pivot (+0x1128) |
  | 0x100 | -, -, px, py | pivot too: args 0/1 are ignored (FUN_0063eda0) |
  | 0x5A | a | alpha a/1000 (+0x1150) |
  | 0x63 | sx, sy | scale /1000 (+0x1118) |
  | 0xEF | ref | stencil WRITE ref |
  | 0xEC | 0, ref | stencil TEST ref (flag 0x4000, +0x145C) |
  | 0xFA | | sets the UI scale +0x1428..30 = 2/3 |

- About op 0xFA: the scripts are authored in 1080p pixels and the UI renders through a 1280x720 virtual screen. The 2/3 factor and the 1.5x upscale cancel, so **at 1080p every number below is in screen pixels and the images draw 1:1**. Verified: the horizontal fit against the screenshots is exactly 1.0.

### Objects (state, priority, image, pivot, position, alpha/scale)
The origin is the panel centre: BgmNameBase sits at (0,-144) under BgmBase (960,538), which puts the centre at **(960,394) on a 1080p screen**. The panel is 512x256 with pivot (256,128), so it covers x 704..1216 and y 266..522. Bottom to top:

| # | state | prio | image | pivot | pos | other | visible when |
|---|---|---|---|---|---|---|---|
| 1 | BgmNameBase | -8000 | chara_bgm_mask_blazon2 | 256,128 | 0,0 | **stencil write 1**, no colour | always |
| 2 | BgmNameBg | -8010 | see below | 256,128 | 0,0 | vertex colour 0x115C | always |
| 3 | BgmNameEmbImage | -8030 | bgm_select_blazon[charA] = `cmn_bl_c_<cc>.hip` 1024² | 512,512 | (130,70)+EMB[charA] | scale 0.45, alpha 0.5 (normal blend), test 1 | artType 0 |
| 4 | BgmNameVSStencil01 | -8090 | chara_bgm_mask_vs_L | 256,128 | 0,0 | stencil write 2 | artType 1 |
| 4 | BgmNameVSStencil02 | -8090 | chara_bgm_mask_vs_R 256² | **0**,128 | 0,0 | stencil write 3 | artType 1 |
| 5 | BgmNameCharImage01 | -8110 | bgm_select_char01[charA] = `cmn_ch_a_<cc>.hip` 2048² | 1024,1024 | (-96,330)+POR[charA] | alpha 0.9, test 1 | artType 0 or 1 |
| 5 | BgmNameCharImageLSide | -8110 | portrait[charA] | 1024,1024 | (-96,330)+POR[charA] | alpha 0.9, test 2 | artType 0 or 1 |
| 6 | BgmNameCharImageRSide | -8160 | portrait[**charB**] | 1024,1024 | (+96,330)+POR[charB] | alpha 0.9, test 3 | artType 0 or 1 |
| 7 | BgmNameVSMark | -8400 | chara_bgm_vs 128x256 | 64,128 | 0,0 | child of Stencil02 | artType 1 (M) |
| 8 | BgmNameFrame | -8500 | chara_bgm_waku | 256,128 | 0,0 | | always |

Notes on the table:
- LSide and RSide only appear in solo themes as dead stencil refs. In a solo theme refs 2 and 3 never get written, so only CharImage01 shows.
- Callbacks: 0x286E = FUN_00601040, which sets the Bg image and colour. 0x286A(n) = FUN_006016c0, which sets the frame to charA/charB, hides the portrait when artType ≥ 2, and multiplies its alpha by the parent's. 0x286D(n) = FUN_00601780 (portrait offset table). 0x286B = FUN_00601330 (emblem offset). 0x286C = FUN_00601290 (emblem shown only when artType == 0). 0x2869 = FUN_00601b20 (stencils shown only when artType == 1). 0x2868 = FUN_00600fb0, which reads the selected id and stores charA/charB (+0x13E0/+0x13E4) from table 0x95ADE0.

### Base image and tint (H)
- For artType 0 and 1, the base is `chara_bgm_base.hip`. Its colour is multiplied by `0xFFRRGGBB = TINT[charA]` (FUN_00643670, indexed by character id: rg jn no rc tk tg lc ar bn ca ha ny tb hz mu mk vh pt rl iz am bl az kg kk tm ce rm hb ph nt mi su es ma jb):
  `f61616 61d9ff 9bf1e6 ff61be fed941 d05b34 df0053 8109bd 67c24d 6859e4 d8f8ff 0285f2 fdf5b7 02e518 9bdaff ed761f 3a6caa ffb9c5 ff24f0 ffefc4 ddb9ec fce977 584fcf 607185 c6002b 13d72d ff8264 345d76 1d297e b80980 9d020d b561f0 00bc0d 5561ff ff715e e9e07a`
- A duet is tinted with charA's colour.
- All other artTypes use the fixed `chara_bgm_<x>.hip` with colour 0xFFFFFF. They get no emblem and no portrait, but still get the frame.

### Per-character offsets, by character id (H)
POR (FUN_00601780), added to the portrait position:
```
rg 0,-40  jn 40,-55  no 15,-60  rc 0,-120  tk 15,-165  tg -55,40  lc -65,-40  ar 100,-50  bn 5,-25
ca -30,-175  ha 10,-25  ny 0,-25  tb 20,-25  hz 15,-5  mu 5,-25  mk 20,-60  vh 30,35  pt 50,-160
rl 90,0  iz -30,-65  am 0,-10  bl 60,-140  az 50,35  kg 25,0  kk 65,-135  tm 5,-25  ce -40,-125
rm 85,-115  hb 0,-35  ph 0,-20  nt 10,-35  mi 40,-65  su 50,-30  es 40,-120  ma 10,-40  jb -10,-200
```
EMB (FUN_00601330), added to the emblem position:
```
rg 0,-20  jn 5,-20  no 5,-20  rc 0,0  tk 0,-15  tg 0,-10  lc -10,-10  ar -5,-10  bn 0,0  ca 0,0
ha 0,-20  ny 0,-15  tb 0,-25  hz 0,-15  mu 0,-15  mk 0,-10  vh 0,-25  pt 0,0  rl 0,0  iz -5,-20
am 0,-10  bl 0,-15  az 0,-10  kg 0,-5  kk 0,-15  tm -5,-25  ce 0,-15  rm 0,0  hb 0,-10  ph 0,-10
nt 0,-30  mi 0,-5  su 0,0  es 0,0  ma 0,0  jb 0,0
```

### What a port computes, in panel pixels (0..512 x 0..256)
- **Portrait.** Draw the 2048² portrait 1:1 at alpha 0.9. Panel pixel (X,Y) samples portrait pixel (X + 768 - posX, Y + 896 - posY), where posX = -96 + POR.x (or +96 for RSide) and posY = 330 + POR.y.
  - Only a 512x256 window of the 2048² image is ever visible. For Ragna that window is source x 864..1376, y 606..862.
  - A port can decode the RLE stream and keep only those rows and columns, about 0.5 MB instead of 16 MB of RGBA.
- **Clip (H).**
  - Solo theme: the portrait and the emblem are clipped to the alpha of `mask_blazon2`, which is 0/255.
  - Duet: the left half (x < 256) shows charA and the right half shows charB. The split is a straight vertical line at x = 256: mask_vs_R covers x 256..496 and mask_vs_L's white area covers x 15..256. Both are intersected with the half-moon.
  - mask_vs_L is opaque black and white (alpha 255 everywhere), so the stencil pass must key on colour, not alpha (M).
- **Emblem.** A 1024² image scaled 0.45, so 460.8 px, centred at (256+130+EMB.x, 128+70+EMB.y). Alpha 0.5, normal alpha blend. The fit is 12.3 for normal blend against 17.2 for additive.
- **Draw order.** tinted base → emblem → portrait(s) → VS mark → waku. Everything that is not the panel is drawn by other states and is not part of the picture: the "BGM SELECT" text (`chsele_bgm_txt00`), the title bar (`chsele_bgm_00`), the arrows and the cursor.

### Verification against the game (screenshots `c_css_music4.png`, `css_music1.png`)
- Both screenshots are **squashed vertically by 0.94** (the window was not 16:9), and their horizontal scale is exactly 1.0. Once that is undone:
  - **Rebellion II:** mean absolute error **6.7/255** over the panel. The portrait region scores 4.8 and the emblem region 10.8; the residue there is the CSS background bleeding through the 0.5 alpha.
  - **AUTO:** error **4.9/255**.
- A local search around every script value gives the same values as best: portrait (-96,290), alpha 0.9; emblem (130,50), scale 0.45, alpha 0.5.
- The panel centre also lands at (960,394), as predicted.
- Duet layout: M. It follows the script and the stencil logic above, but there is no screenshot of a duet.

### Files to load, with sizes on disk
- `data/ETC/char_select_simg.pac`: 5,622,244 bytes. Holds the base, waku, masks, vs and fixed panels, all 512x256 or smaller.
- Portraits: `data/common/cmn_ch_a_<cc>.pac`. DFASFPAC (zlib) > `fhd_hds.pac/cmn_ch_a_<cc>.hip`, a 2048² RLE BGRA image of about 1.2-1.8 MB once inflated. The combined `cmn_ch_a.pac` is 26,066,929 bytes.
- Emblems: `data/common/cmn_bl/cmn_bl_c_<cc>.pac` > `cmn_bl_c_<cc>.hip`, 1024². The combined `cmn_bl/cmn_bl_c.pac` is 5,611,013 bytes.

| cc | cmn_ch_a_cc.pac | cmn_bl_c_cc.pac | cc | cmn_ch_a_cc.pac | cmn_bl_c_cc.pac |
|---|---|---|---|---|---|
| rg | 558,884 | 117,396 | iz | 610,539 | 162,082 |
| jn | 605,489 | 118,873 | am | 935,462 | 240,802 |
| no | 459,210 | 125,037 | bl | 396,911 | 204,799 |
| rc | 731,528 | 127,452 | az | 839,584 | 144,910 |
| tk | 586,763 | 175,322 | kg | 779,805 | 155,401 |
| tg | 819,865 | 132,921 | kk | 759,706 | 150,445 |
| lc | 615,140 | 151,493 | tm | 1,080,121 | 81,082 |
| ar | 711,877 | 158,119 | ce | 866,183 | 215,121 |
| bn | 752,711 | 146,713 | rm | 612,305 | 145,221 |
| ca | 836,874 | 151,149 | hb | 642,876 | 141,728 |
| ha | 656,502 | 147,542 | ph | 1,203,127 | 150,435 |
| ny | 663,163 | 124,463 | nt | 458,310 | 107,053 |
| tb | 741,591 | 176,357 | mi | 1,169,592 | 254,124 |
| hz | 367,993 | 147,562 | su | 1,202,666 | 191,723 |
| mu | 699,942 | 168,489 | es | 511,087 | 132,133 |
| mk | 411,308 | 159,007 | ma | 631,931 | 119,498 |
| vh | 430,353 | 155,190 | jb | 621,426 | 139,832 |
| pt | 654,331 | 193,993 | **total** | **25,671,937** | **5,611,894** |
| rl | 1,046,782 | 198,427 | | | |

Load cost per song:
- solo theme: one portrait plus one emblem, about 0.7 MB + 0.15 MB read, and about 1.5 MB inflated;
- duet: two portraits, no emblem;
- fixed panel: nothing beyond char_select_simg.pac.

The game reads all 36 portraits up front (FUN_0060FD70 builds 36-frame textures). A picker should load lazily per selection, or crop once and cache the 512x256 result (or a smaller one).

## Needs an in-game test
1. **Unlocked-track check.** On a save that lacks an old version (or HAKAISHIN), add a row with `FUN_004E6990` after `FUN_0060B590`. Pick that track in Versus. Confirm that the title and art draw and that the track plays in the match.
2. **Vanilla opponent.** In a Player Match against a vanilla client, with the mod user as decider:
   - pick a stage locked on the vanilla side, and separately a hidden stage (0x15, 0x16 or 0x35) by patching the cell or sending it;
   - pick a BGM the vanilla side has not bought;
   - check that both sides load the same stage and play the same track. Avoid 0x5C.
3. **Which side decides.** Confirm on screen in Player Match, in a lobby room and in ranked (ranked may skip the stage and BGM step).
4. **Row numbers.** Check the row of Fatal Judge with everything unlocked: this research says 58, the repo comment says 59.
5. **"II" glyph and duet art.** Check how `;` renders as "II". Compare a duet (e.g. Under Heaven Destruction) with `panels/036_under_heaven_destruction.png`.


## Rebellion III (mod-only third version of Ragna's theme)

Implemented in `src/Audio/RebellionIII.*` (2026-12-13). Online, the side that sends the III flag is the one `FUN_0060B450` names (called directly), not seat 0. In-game results: the Up/Down cycle Rebellion -> II -> III, the III title from table slot 97 and the panel refresh all work; a match chosen as III loads the III file (4:49), Rebellion II still loads the user's own replacement (4:25). Not yet tried: mod vs mod and mod vs vanilla online. Note: Up/Down change the column and Left/Right the row (an earlier section above has them swapped).

### Verdict

- Keep the game's cursor at Y=1 (Rebellion II, id 0) and hold "III" as a **mod flag**. A virtual Y=2
  is not workable: `MusicList_GetSelected` reads `cell[X*5+Y+3]`, so Y=2 reads the row's `used`
  field (1), and the game would confirm, preview (msg 0x15) and send (msg 0x16) **id 1, Lust SIN II**.
  Making Y=2 safe would mean patching 20 `GetSelected` call sites plus the inline reads in
  `FUN_004E9200`/`FUN_004E93F0`. The flag approach changes nothing the network or the confirm path sees. (H)
- The title and the panel art are driven by **table 0x95ADE0**. Only 6 instructions in the exe read it,
  all of them CSS-panel display code, and **slots 97-127 are empty** (all zero, nothing references them).
  Put a "Rebellion III" record in slot 97 with a sentinel id. Then redirect only the three
  *display* reads of the selected id to return that sentinel while III is shown. Vanilla code then
  draws the III title, re-runs the panel spin animation and picks the art, with no new drawing code. (H)
- The match audio: `000_btl_rg.pac` is loaded at match setup from `table 0x9DC650[engine+0x1690]`.
  The mod's existing pointer swap (`BgmReplacementManager::WritePointer`) was verified on exactly this
  entry (`docs/BgmReplacementTiming.md`). For a III match, point entry 0 at a III `.pac` whose cue is
  `000_btl_rg`, and restore it afterwards. As an alternative, a single 7-byte loader hook does the same
  with no restore step. (H for the load site, M for timing)
- Network, replays and the opponent all keep seeing id 0. The only thing that differs is what this
  client draws in the CSS and what it plays locally.

### 1. Input: Up/Down/Left/Right (H)

`CssUi_MusicTick` 0x60B870 (thiscall css, side; ret 4). This is the **decider only** online: the
non-decider never runs it. `esi = css+0x2450` (the list) at every call below. Action IDs come from
`ActionIdMaskTable`: 7=Up, 8=Down, 9=Left, 10=Right (Controllers.md).

| site | bytes | action | callee | effect |
|---|---|---|---|---|
| 0x60BA0F | `E8 7C DA ED FF` | Right (10) | 0x4E9490 | X+1 (wraps), **Y = row's defaultCol**, flag +0x5A0 |
| 0x60BA2B | `E8 90 D9 ED FF` | Left (9) | 0x4E93C0 | X-1 (wraps), Y = defaultCol, flag +0x59C |
| 0x60BA47 | `E8 D4 DA ED FF` | Up (7) | 0x4E9520 | Y-1; **`if (Y<0) Y=1`**; skips -1 cells; flag +0x5A8 |
| 0x60BA63 | `E8 58 D7 ED FF` | Down (8) | 0x4E91C0 | Y+1; **`if (Y>1) Y=0`**; skips -1 cells; flag +0x5A4 |
| 0x60BA71 | `E8 8A D7 ED FF` | Confirm | 0x4E9200 | `+0x5AC = cell[X][Y]`, then `CssUi_ConfirmSide` |

- **Column bounds** are hard-coded as 0..1 with wraparound inside 0x4E91C0/0x4E9520. There is no
  per-row column count: a cell with -1 is skipped. If the old Rebellion (id 112, shop item 475) is not
  bought, col0 = -1 and Up/Down leaves Y at 1. Even then the move flag is set and `400_menu_pause.wav`
  plays.
- The four `+0x59C..+0x5A8` "moved" flags are cleared at the top of every tick (`FUN_004E9560`). They
  drive only the arrow bounce (`FUN_00601DD0`: arrow 1=L reads +0x59C, 2=R +0x5A0, 3=U +0x5A8, 4=D +0x5A4).
- `docs/Decompilation/MusicSelect.md` and the research README have Up/Down and Left/Right **swapped**:
  Left/Right change rows, Up/Down change columns. The repo comment on `CssUi_MusicTick` is right.
- All five callees are `__fastcall(int* list)` leaves. The callers reload every register they use
  afterwards (`push imm; jmp 0x60BA83`). No jump lands inside any of these 5-byte calls (scanned).

**Hook (I1, lowest risk): rewrite the rel32 of the Up and Down calls** to mod `__fastcall` functions.
Each one either runs the mod's 3-state logic or calls the original. No trampoline or stub is needed.
Use a pattern without the relocated `push 0x95C508`: Up = `6A 07 53 8B CF E8 ?? ?? ?? ?? 85 C0 74 0E 8B CE E8`
(patch the last E8), Down = `6A 08 53 8B CF E8 ?? ?? ?? ?? 85 C0 74 5C 8B CE E8`.

```cpp
// Ragna's row = the row whose key is 0 (always row 2 today; match on key, not index), col1 id == 0.
static bool IsRagnaRow(int* L, int x) { return L[x*5+2] == 0 && L[x*5+4] == 0; }
// Vertical order shown to the player: col0 "Rebellion" (if owned), col1 "Rebellion II", III.
void __fastcall Mod_MusicDown(int* L) {            // replaces call 0x4E91C0
    int x = L[0];
    if (!g_r3Enabled || !IsRagnaRow(L, x)) { s_iii = false; return Orig_4E91C0(L); }
    if (s_iii)            { s_iii = false; if (L[x*5+3] != -1) L[1] = 0; else L[1] = 1; }  // III -> old (or II)
    else if (L[1] == 1)   { s_iii = true; }                                                 // II  -> III (Y stays 1)
    else                  { L[1] = 1; }                                                     // old -> II
    L[0x169] = 1;   // +0x5A4: Down arrow bounce
}
void __fastcall Mod_MusicUp(int* L) {              // replaces call 0x4E9520
    int x = L[0];
    if (!g_r3Enabled || !IsRagnaRow(L, x)) { s_iii = false; return Orig_4E9520(L); }
    if (s_iii)            { s_iii = false; L[1] = 1; }                                      // III -> II
    else if (L[1] == 1)   { if (L[x*5+3] != -1) L[1] = 0; else s_iii = true; }              // II -> old (or III)
    else                  { L[1] = 1; s_iii = true; }                                       // old -> III (wrap)
    L[0x16A] = 1;   // +0x5A8: Up arrow bounce
}
```

Also clear `s_iii` on a row change. Either rewrite the Left/Right calls the same way (call the original,
then `s_iii=false`), or rely on the self-check in section 2: III shows only while
`X == ragnaRow && Y == 1`. The self-check alone is not enough: going Right then Left lands back on
Y=1 with the flag still set. The existing `MusicList_Reset` hook (`GetMusicSelectAddr`, 0x4E9304) must
also clear it.

### 2. Everything that shows the selection while the menu is open (H)

Only the three call sites below turn the selected id into pixels. Every other panel callback
(`FUN_00601040` Bg image and tint, `006016C0` portrait frame, `00601290` emblem on/off, `00601330`
emblem offset, `00601780` portrait offset, `00601B20` VS stencils) reads the **table index and charA/charB
cached by `FUN_00600FB0`** at panel object +0x13DC/+0x13E0/+0x13E4, not the id.

| site | bytes | function | what it does with the id |
|---|---|---|---|
| 0x600FCB | `E8 20 83 EE FF` | `FUN_00600FB0` (callback 0x2868) | first table slot whose id matches -> +0x13DC = slot, +0x13E0 = charA, +0x13E4 = charB. No match: returns and leaves the old art |
| 0x601FA7 | `E8 44 73 EE FF` | `FUN_00601F90` title | `if (+0x1198 != id)`: +0x1198 = id, title = `0x100?"RANDOM": 0x200?"AUTO": table[slot].title`; **stores the char\* at +0xCDC** (pointer, not a copy) and bumps +0x109C |
| 0x602224 | `E8 C7 70 EE FF` | `FUN_00602210` | if the id differs from the one stored at +0x13DC, plays `"BgmFrameBackImageSpin"` (the panel flip) |
| 0x60678C | `E8 5F 2B EE FF` | `FUN_00606750` (stage image) | stores the id at +0x1198; a change re-triggers its animation. Optional |

All three use the **id as a cache key**, so II->III with the id staying 0 would never refresh. That is
why the cure is to give the display a different id, not to patch strings each frame.

**Hook D1 (data, once at init):** write table slot 97 at **0x95B574** (0x95ADE0 + 97*0x14). The table is
in `.rdata`, so VirtualProtect it. The record is `{id, char* title, artType, charA, charB}`:

```
{ kR3 = 0x7E03 /* any value that is not a real id, 0x100, 0x200 or -1 */,
  "Rebellion ;I" /* static string; ';' is the exe's "II" glyph, see test 2 */,
  0 /* artType: tinted character panel */, 0 /* charA = Ragna */, 0xFF }
```

Read it back after writing. **Enable D2 only if the write held.** If D2 returns a sentinel that no slot
matches, the title code falls through with `eax = [ebp+8]` (0x602123) and stores *the UI object
pointer* as the title string: garbage text or a crash.

**Hook D2 (rel32 rewrites, no stubs):** point the calls at 0x600FCB, 0x601FA7 and 0x602224 (and
optionally 0x60678C) at

```cpp
int __fastcall Mod_GetSelectedForDisplay(int* L) {
    int id = L[L[0]*5 + L[1] + 3];                     // = MusicList_GetSelected
    if (s_iii && id == 0 && L[1] == 1 && IsRagnaRow(L, L[0])) return kR3;
    return id;
}
```

The callers reuse nothing in ecx/edx after these calls (checked). Leave every other `GetSelected`
caller alone: 0x60DA4A/64/89 ConfirmSide, 0x60DEA9.. AutoConfirm, 0x60E3B6 offline tick, 0x60EAA8..0x60F142
online tick and msg 0x15, 0x612964 FinishToMatch. They must keep seeing 0.

What the player gets:

- **Title**: changes, through the slot-97 string.
- **Panel**: spins as it does for a real track change.
- **Art**: whatever the artType/charA in slot 97 says.
  - `artType 0, charA 0`: the exact Rebellion II panel (Ragna tint, emblem, portrait).
  - `artType 3`: the stock `chara_bgm_bossrg.hip` "Black Onslaught" plate, a distinct vanilla picture at zero cost.
- **Arrows**: a "column marker" UI beyond the four L/R/U/D cursor arrows (`BgmSelectCurL/R/U/D`,
  always drawn, bounce only) does not exist. Old and new are told apart only by the title.

**Custom portrait** (the `rebellion3_panel.png` look). charA indexes the frames of the image set
`bgm_select_char01.hip`. `FUN_0060FD70` builds that set at CSS start from `fhd_hds.pac` entries
`cmn_ch_a_<cc>.hip`: one frame per character plus a last frame `cmn_ch_a_no2.hip`. The set has no spare
frame and no free-form texture, so the vanilla path cannot show a new picture. The options, ranked:

1. **Texture swap (M, needs RE):** follow the resource handle that `FUN_0063C390` resolves
   (`FUN_00643EA0` name lookup -> +0x12FC handle, +0x131C frame; `ResourceRegistryGet` +
   `FUN_004098F0(handle)` -> resource object) down to the `IDirect3DTexture9` behind
   `bgm_select_char01` frame 0. Then substitute a mod texture in the mod's D3D `SetTexture` path while
   `s_iii`. It is per-frame cheap, but the resource/atlas layout is not mapped yet.
2. **Overlay (L-risk, crude):** draw the pre-composited panel in the mod's own draw pass over the
   panel rect. The panel centre is (960,394) and its size 512x256 at 1080p, scaled to the viewport.
   It does not follow the spin or fade animation, and it draws over anything above the panel.
3. **No custom portrait:** ship with artType 0 or 3 and the III title first. Add 1 later.

### 3. Confirm, sending, and the match BGM (H unless marked)

- **Confirm**: 0x60BA71 `FUN_004E9200` sets `list+0x5AC = cell[X][Y] = 0`. Then `CssUi_ConfirmSide` online sends
  msg 0x16 via `Room_SendStageMusic` 0x49DE90 with id 0. **The III toggle never sends msg 0x15.** The
  online tick sends a preview only when `GetSelected` differs before and after `CssUi_MusicTick`
  (`GetSelected` at 0x60EE57 before and 0x60EE7A after, send `FUN_0049E780` at 0x60EE8D). II<->III is 0->0, so no packet goes out.
- **Match setup**: `CSS_FinishToMatch` 0x612530 (fastcall scene).
  - Offline: `GetSelected` at 0x612964, then `0x100 -> CharSelect_Random` (0x60A1B0), then
    `0x200 -> keep`, else `Engine_SetBgm` (0x47FF60, thiscall, `engine+0x1690 = bgm`).
  - Online: `Battle_SetupOnline`, then `Desc_ApplyToLiveSlots` (`bgm & ~0x300`), then `Engine_SetBgm`.
- **The load**: `FUN_00555A20`, the per-match audio loader on a worker. At 0x5566BD
  `esi = engine+0x1690`, then the path is built as `"data/" + "sound/BGM/" + [0x9DC650 + esi*4]`
  (0x5566E4 `FF 34 B5 50 C6 9D 00`), then `FUN_0054FEE0` puts it in sound slot **0x3F**.
  Entry 0 = `"000_btl_rg.pac"`; the cue played is the base filename.

**Latch** whether this match is III when the CSS hands over: hook the entry of `CSS_FinishToMatch`.
The prologue is `55 8B EC 83 EC 30` (6 bytes); jump back to 0x612536; no jump lands inside it.

```
s_matchR3 = (s_iii && cursor still on Ragna row/Y==1 && cell==0 && (css+0x954 & 0x200 /*music menu on*/))
            || RandomRolledRagna();   // section 4
```

Clear `s_matchR3` in the `MusicList_Reset` hook and on entering the main menu or the replay theater.
Do **not** key on "id == 0" alone. `Bgm_DefaultForPair` and arcade/score/story setups also produce id 0.

**Audio, option A1 (recommended, no code hook).** When `s_matchR3` latches, call
`BgmReplacementManager::WritePointer(0, "<dir>/000_btl_rg.pac")` (a .pac under `data/sound/BGM/`
whose cue is `000_btl_rg`; `ReadPacCueName` checks it). Restore the original or the user's own
replacement when `s_matchR3` clears.

- The table is re-read on every match load. This was verified in-game on `000_btl_rg` itself.
- FinishToMatch runs before the loader. Rematches keep the pointer, which is wanted.
- Respect the "never point at a missing file" rule: a missing target hangs match load.
- Coordinate with `BgmReplacementManager` through a "temporary override" so the two never fight over
  entry 0, and so a user replacement of Rebellion II comes back afterwards.

**Audio, option A2 (precise, one stub).** Patch 0x5566E4 (7 bytes) with `E9 rel32` + `90 90`. The stub:

```
cmp esi, 0 / jne orig / cmp byte [s_matchR3], 0 / je orig
push dword [s_r3PathPtr] / jmp 0x5566EB
orig: mov eax, [g_bgmTableRuntime] / push dword [eax+esi*4] / jmp 0x5566EB
```

eax and the flags are dead there: the next instructions are `mov ecx,edi; call`. No jump lands inside
it. No restore step is needed, and other readers of entry 0 are untouched. It runs on the loader
worker, so `s_matchR3` must be written before the scene change (it is: FinishToMatch).

Option A2 is in use since 2026-12-24 for the match's first song (`MusicManager` "The match's
first song, loaded by the game"): the stub hands the loader the opening song's .pac for whatever
id esi holds, so the playlist's or the decider's song starts with the round intro instead of
replacing the game's song after it.

Do **not** use the Jukebox path (`MusicManager::PlayTrackPhysically`) for this. It tears down and
rebuilds BGM bank 13 mid-match: heavier, and only needed for a change after the load.

### 4. RANDOM and AUTO (H)

- **RANDOM**: `CharSelect_RandomizeHelper` 0x4E9220 builds the pool from every non-(-1) cell of every
  row except AUTO (key 0x45) and RANDOM (key 0x46). Each id goes in once. It then takes
  `SharedSelectRng_Next(0) % n` (0x40BF00 via 0x406710).
  - Online, the decider rolls and sends `id|0x100`. Offline it rolls in `CSS_FinishToMatch`. A rematch
    re-rolls (`Match_SendRandomStage` 0x4A9B60, host).
  - **Never consume the game RNG or change the pool.** It is the shared select RNG that is also used
    for the stage-variant roll, so an extra call risks desyncs.
  - To give III a share, decide locally with the mod's own RNG. When the rolled id is 0 and the choice
    was RANDOM, flip a coin (or a setting) between II and III. Ragna's total weight stays as vanilla.
  - "The choice was RANDOM" is detectable:
    - offline, the cursor is on the key-0x46 row at the FinishToMatch latch;
    - online, the raw `netData+0x6A20` keeps the 0x100 bit (M; check which side's copy holds it).
  - Apply the flip per match: a rematch re-rolls.
- **AUTO** (0x200): `Bgm_DefaultForPair` 0x476070 returns
  - 0x34 for a mirror,
  - a named duet for the rival pairs (Ragna vs Jin = 0x24, vs Rachel = 0x26, vs Hazama = 0x27, vs Hakumen = 0x2E),
  - otherwise **charB's** own theme: `[0x8A08C8 + charB*4]`.

  So AUTO plays id 0 (Rebellion II) when the *second* character is Ragna and the pair is not special.
  Leave AUTO as II by default. A "prefer III for AUTO" setting would be the same local substitution.

### 5. Risks

- **Desync: none expected.** Ids on the wire, `engine+0x1690`, the replay descriptor and the rematch
  logic all stay 0. The opponent, modded or not, hears and sees Rebellion II. Sharing III with a modded
  opponent would need a mod packet (optional; cosmetic, so tournament-legal).
- **Replays** (solved 2026-12-14): `Desc_CaptureFromLiveSlots` stores the BGM id in the replay
  (`desc+0x3AC`, file 0x3A4: the file is the replay manager 0x0155B470 from +8), so a III match
  stores 0. The mod marks III matches in the file itself: `"BMI3"` + 1 at file 0x390, written to
  the save image (manager+8) during the match. Saving (`FUN_0069BC90`) zeroes the 64 KiB file
  buffer (manager+0x54ED8) and copies the first 0x8CC bytes of the image into it, so the mark is in
  the saved file and in the replay database upload (which sends that buffer). Loading
  (`Battle_CopyInputBuffer` 0x69C930) copies the same 0x8CC bytes back. In the replay theater the
  mod reads the mark from manager+0x54ED8 (disk, archive, database and link replays all land
  there). File 0x31D-0x397 is zero in all 183 replays checked; a vanilla game plays a marked
  replay identically (checked with the mod removed).
- **Crash risks, all avoidable**:
  - a D2 sentinel without its slot gives a garbage title pointer: verify the D1 write;
  - an A1/A2 pointer to a missing file hangs match load: check the file exists;
  - a sentinel equal to 0x100 or 0x200 is caught by the literals.
  - Slots 97-127 are referenced by nothing else; the only loops run 0x80 slots.
- **Jukebox**: its anchor reads `engine+0x1690`, so 0 means it labels the track "Rebellion II" and a
  "back to the match song" returns II. Teach it `s_matchR3` if that matters.
- **Non-decider**: `CssUi_MusicTick` does not run, so the flag can't be set. The mirror
  (`FUN_004E94C0`) moves its cursor to id 0. That is correct.
- **Default song feature** (`DefaultSelections`): the cursor restore `FUN_004E93F0` lands on id 0. To
  default to III, set `s_iii` after `FUN_0060B590` returns.

### Ranked hook plan

| # | what | where | kind | risk |
|---|---|---|---|---|
| 1 | slot 97 record | 0x95B574, 20 bytes | data write (.rdata, VirtualProtect, verify) | very low |
| 2 | display id redirect | rel32 at 0x600FCB, 0x601FA7, 0x602224 (+0x60678C) | call retarget | low |
| 3 | Up/Down 3-state | rel32 at 0x60BA47, 0x60BA63 (+0x60BA0F/0x60BA2B to clear) | call retarget | low |
| 4 | flag reset | existing `MusicList_Reset` hook | 1 line | none |
| 5 | match latch | `CSS_FinishToMatch` entry 0x612530 (6 bytes) | JMP + stub replay of prologue | low |
| 6a | audio | entry 0 of 0x9DC650 via `WritePointer`, then restore | data | low (proven) |
| 6b | audio (alt) | 0x5566E4 (7 bytes) | JMP stub | low-med |
| 7 | RANDOM share | local coin flip at latch when the roll gave 0 | logic | low |
| 8 | custom portrait | texture behind `bgm_select_char01` frame 0 | needs RE | medium |

### Needs an in-game test

1. Up/Down on Ragna's row with and without old Rebellion bought. Check the cycle order, the arrow
   bounce and the sound, and that Left/Right away and back shows II, not III.
2. **Title glyphs**: `;` draws "II". Try `"Rebellion ;I"` and `"Rebellion III"` and keep the one that matches the font.
3. The title and panel refresh and spin on II<->III, and AUTO/RANDOM still draw.
4. Offline Versus with III: the III `.pac` plays; a rematch replays III; the next CSS (II) plays II;
   the replay theater plays II.
5. Online as decider: the opponent (vanilla, and modded) hears II; no msg 0x15 spam on toggling (packet log).
   Online as non-decider: nothing changes.
6. RANDOM landing on id 0 offline and online: the coin flip happens and the match stays in sync.
7. With a user replacement on Rebellion II: a III match plays III, and the next II match plays the user's replacement.

## F. Rebellion III's portrait and title, natively (2026-12-13)

**Title.** The BGM title font is a sprite sheet, not a `localize/*_glyph` font:
`char_select_simg.pac > fhd_ads.pac/chsele_font.hip`, created by CSS script op 0x2836, font
vtable 0x95AB14, character-to-cell function `FUN_00608BA0`. Its roman numerals sit on
punctuation: `:` I, `;` II, `<` III, `=` IV, `>` V, `?` VI, `@` VII. VIII to X are on the
sheet, but no character reaches them, and an unmapped character draws as "A". III's record
in slot 97 is titled `"Rebellion <"`.

**Portrait.** `bgm_select_char01` is an `AADX_CDynamicTextureList` (vtable 0x898C2C). It has
one 2048x2048 DYNAMIC texture (`+0x18`, ring at `+0x48`) and one `AA_CTexture_HIP` frame per
character (vtable 0x8994C0). A frame only points at HIP bytes: `+4` is the data, and
`+0x1C..+0x5B` is a copy of the header.

`Bind` (0x44C880) decodes and uploads a frame when `list+0x40` is not that frame. The
list's last frame (`cmn_ch_a_no2`, never used by the BGM panel) gets III's HIP. Every
character select, the mod finds the list with lookup 0x643EA0 (`this` 0x12F1ED0) and the
registry at 0xA23674.

The panel's portrait frame is loaded at exactly one place, 0x601722
(`mov ecx,[edi+ebx*4+13E0h]`, 7 bytes, no branch lands inside). A stub there swaps in the
spare frame when `ebx == 0` and the panel's slot `[edi+13DCh] == 97`. Tint, crest and
offsets still come from charA 0 (Ragna), so the game decodes, spins, masks and fades the
picture like any portrait. Ragna's duets are untouched.

The frame destructor does not free `+4`, so the HIP is kept for the life of the process,
which device resets also need. Code: `src/Audio/RebellionIII.cpp` (`PortraitFrameStub`,
`ArmPortraitFrame`). The HIP is built at boot from a 640x384 PNG embedded in the DLL and
placed at (800, 542) in portrait space.

## G. A CD's own picture on the panel, natively (2026-12-20)

`src/Audio/CssCdArt.cpp`. The panel's four callbacks (0x601040 Bg image, 0x601290 crest,
0x6016C0 portrait, 0x601B20 VS stencils) read the shown slot's artType only through
`FUN_00608AC0(slot)` (`[0x95ADE8 + slot*0x14]`, cdecl, nothing else calls it). It is replaced by a
JMP to `Mod_ArtType`, which answers 2 for a song whose CD has a picture of its own: the game then
draws `chara_bgm_cmn.hip` in white, with no crest and no portrait, under its own frame.

`chara_bgm_cmn.hip` is its own `AADX_CStaticTextureList` (vtable 0x898CBC, found with lookup
0x643EA0 on `this` 0x12F1ED0 and the registry 0xA23674): one `AA_CTexture_HIP` frame (+4 = the HIP
bytes), the texture at `+0x18` (512x256 A8R8G8B8, DEFAULT pool, 1 level), width `+0x1C`, height
`+0x20`. The picture goes into that texture with `UpdateTexture` from a SYSTEMMEM copy when the
song is shown; a vanilla song drawn with the same image (artTypes 2, 8-12, 0x12) gets the image's
own pixels back, decoded from its HIP (`HIP\0`, 0x125, size, 0, w, h, 0x110, 0, then BGRA runs
`{b,g,r,a,count}`). A device reset gives the list a new texture (its own pixels), noticed by the
pointer at `+0x18` changing. The game flips, fades and layers it like any CD (verified 2026-12-20,
both sides of a TestLink pair).
