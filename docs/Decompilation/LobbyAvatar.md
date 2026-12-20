# Lobby avatar: how the game draws it, and where its names come from

The network lobby avatar is the chibi you walk around the lobby with: one of 48 characters, in one
of 4 colours, wearing up to two accessories. The four values live in the player's profile blob
(accessory slot A at `0x61C4`, slot B at `0x61C5`; the icon and colour fields are found at runtime; see GhidraDefs.h and
`src/Network/LobbyAvatarSource.h` for how they are written safely). This page is about drawing
them: the mod's avatar maker (`src/Game/LobbyAvatarCatalog.*`, `src/Overlay/Widget/LobbyAvatarMaker.cpp`)
composes the avatar exactly this way. Worked out 2026-12-16 from the decompile and the shipped
archives, and checked by composing every case in a script and looking at the result.

## Files

| What | Where |
|---|---|
| Bodies | `data/ETC/lobby_dot.pac` > `palimg_fhd_hds.pac` > `lobbyav_<tag>_<pose>.hip` (48 tags x 12 poses) |
| Colours | `data/ETC/lobby_dot.pac` > `paldata_fhd_hds.pac` > `pal_<tag>0<colour>.hpl` (colour 0..3) |
| Accessories | `data/ETC/lobby_acc.pac` > `fhd_hds.pac` > `%04d_avtacc.hip` named id + 1000 (ids 0..129, 200..207; `1206_avtacc_2` / `1207_avtacc_2` are the mirrored arc logos) |
| Placement | `data/ETC/lobby_acc_bin.pac` > `accbin.pac` > `AvtAccPoint.bin`, `AvtAccBase.bin`, `AvtAccInfo.bin` |
| Names (D-Code items) | `data/dcc/<lang>/dccdat.pac` > `dcc.dcc` |
| Name text | `data/dcc/<lang>/dcc_text1.pac` > `string.atf` (resource 0x37F) |

The 720p `palimg.pac` / `paldata.pac` / `fullimg.pac` inside those archives are empty; only the
`fhd_hds` sets have content.

## Body

- `<tag>`: the exe's icon table at 0x9F1EB0 (`FUN_00510780(icon)`), 48 entries:
  `rg jn no rc tk tg lc ar bn ca ha ny tb hz mu mk vh pt rl iz am bl az kg kk tm ce rm hb ph nt mi su es ma no2 mi2 tn ni ig mv pk te tt ro mr jb cj`.
  `FUN_00510790()` returns 0x30, the icon count.
- `<pose>`: the pose table at 0xA0A3A0, by pose index: `battle00 def00 def01 lose00 sad00 sit00
  sleep00 smile00 walk00 walk01 walk02 win00` (0..11; the placement tables have 13 slots per
  character). The Avatar Select and Accessories Select screens draw `def00` = pose 1.
- The HIPs are 256x256 palette images, encoding 0x01, with a 0x20-byte crop header at 0x20:
  `{u32 cropW, u32 cropH, u32 cropX, u32 cropY, ...}`. Then the palette (count at 0x0C, BGRA),
  then `(index, run)` pairs over the crop. The art is placed at (cropX, cropY) in the canvas.
- Colour: `FUN_006905F0(image, paletteSet, 0, colour, ...)` draws the body through
  `pal_<tag>0<colour>.hpl`: `"HPAL"`, 256 BGRA entries from 0x20. Entry 0 is opaque green in
  the file. It is the transparent key.

## Accessories and where they go

`AvatarAccessoryDraw` (0x73C2C0, `thiscall(dcode, accId, icon, pose, float* dx, float* dy, int* behind)`)
reads three tables off the D-Code holder (`+0x56BC` Point, `+0x56C0` Base, `+0x56C4` Info;
`FUN_0054AFE0` loads them from `accbin.pac`). All bytes are signed:

```
point = Point[accId*4]                      { anchor, behind, dx, dy }   300 ids
base  = Base[(anchor + (icon*13 + pose)*8)*4]   { dx, dy, -, - }         64 icons x 13 poses x 8 anchors
info  = Info[((accId*64 + icon)*13 + pose)*4]   { dx, dy, -, - }         300 x 64 x 13
dx = point.dx + info.dx + base.dx
dy = point.dy + info.dy + base.dy
behind = point.behind != 0
```

Icons 0x32..0x3E and 100..120 are remapped first (-0x16, -0x3B). No avatar the player can pick
uses them. Accessory id 0 means none and returns before any table read.

Composition (`FUN_00743C80`, the lobby avatar object; `FUN_00487C50`, the Accessories Select
screen): both are drawn centred (the `centred` argument of `FUN_006916B0` / `FUN_006905F0` subtracts
half the texture size). The offsets are in the 1280x720 layout coordinates and the fhd art is drawn
at 2/3 size, so in the art's own pixels an offset is worth 1.5:

```
body canvas (256x256) top-left = (0, 0)
accessory canvas top-left      = (128 - accW/2 + dx*1.5, 128 - accH/2 + dy*1.5)
```

`FUN_00743C80` writes exactly `0x80 - (accW >> 1) + dx*1.5` into the sprite. The accessory's
depth is -1 when `behind`, else +1 (`(behind != 0)*2 - 1`), so it is drawn behind the body or in
front of it. Slot A is drawn before slot B. Accessory 0xCE (206) has a second image
(`_2`) that `FUN_0073CF50` swaps in when the avatar is mirrored.

## Names

`dcc.dcc` holds the D-Code item tables: `"DCC\0"`, @0x20 the category table `{offset, stride 0x10,
count 7}`, @0x30 the item table `{offset 0xB0, stride 0x30, count}`. Straight after the item table
are the name keys, 0x20 bytes each, indexed by item+4. Category records are
`{?, 0, item count, first item}`:

| Category | Items | What |
|---|---|---|
| 2 | 48 from 0x51C | avatars; item id = icon + 1, keys `DCC3_0003`.. |
| 3 | 138 from 0x54C | accessories; item id = accessory id (0..129, 200..207), keys `DCC4_0003`.. |

An item is `{id, name index, enabled, state index, ...}`. That is the 0x30-byte record the select
screens walk at `this+0x97C` / `this+0x13AC`, and they draw the name with
`FUN_0045F610(dccText, keyTable + nameIndex*0x20)`.

`string.atf` is `"ATF\0"`, count @4. Entries @[0x10] are 0x30 bytes `{key string, text string}`.
The string table @[0x20] is 0x10 bytes `{offset, length}`. The key pool @[0x30] is bytes, and the
text pool @[0x40] is UTF-16, offset in characters. In English, avatar 1 is "Ragna" ... 48 "Cajun"
(46 is literally "public avatar"). Accessory 0 is "Not Shown", 1 "King's Crown" ...
206/207 "arc logo1". The mod reads `eng`, as it does for song titles.

These are not the `NM_*` keys in `data/localize/*_idlist.txt`. That file only has the screen
titles ("Avatars and Accessories", "Accessory", "1 of 2").

## Ledger

| Address | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0073C2C0 | AvatarAccessoryDraw | 216 | L2 | thiscall(dcode, accId, icon, pose, float* dx, float* dy, int* behind). Point/Base/Info lookups above; no bounds check on accId (table holds 300). |
| 0x0073C3A0 | LobbyAvt_PoseName | 14 | L2 | fastcall(avatar): returns the pose table entry (0xA0A3A0) for avatar+0x8C. |
| 0x0073CF50 | LobbyAvt_IsMirroredLogo | 17 | L2 | returns accId == 0xCE (the arc logo with a `_2` image). |
| 0x00510780 | LobbyAvt_IconTag | 15 | L2 | returns the icon table entry (0x9F1EB0): "rg".."cj". |
| 0x00510790 | LobbyAvt_IconCount | 6 | L2 | returns 0x30. |
| 0x00487C50 | DCode_DrawAccessorySelect | 3740 | L1 | "Accessories Select": 4-column grid of `%04d_avtacc.hip`, the avatar in def00 with the chosen accessory at (x + dx, 440 + dy), item name and star rating. |
| 0x00488AF0 | DCode_DrawAvatarSelect | 2791 | L1 | "Avatar Select": 6-column grid of `lobbyav_%s_def00.hip` (icon = item id - 1) and the item name. |
| 0x00743C80 | LobbyAvt_Build | 3046 | L1 | Builds a lobby avatar's sprites: body `lobbyav_%s_%s.hip`, then slot A (blob 0x61C4 for yourself) and slot B (0x61C5) at 0x80 - size/2 + offset*1.5, depth by `behind`. |
| 0x0054AFE0 | DCode_LoadAccTables | 658 | L1 | Loads accbin.pac and stores AvtAccInfo/Base/Point at dcode+0x56C4/+0x56C0/+0x56BC. |
| 0x0045F610 | TextDb_Find | 99 | L1 | thiscall(textDb, key, out): looks up an ATF key; returns the UTF-16 text. |
