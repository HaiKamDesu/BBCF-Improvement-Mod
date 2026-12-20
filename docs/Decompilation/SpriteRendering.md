# Sprite rendering: entity draw lists, the render command buffer, the sorted draw list

How BBCF (Steam build 11073075) gets a fighter's sprite onto the screen, mapped 2026-12-18 for
the hat editor's in-pipeline hats (`src/Game/HatRenderer.cpp`; a shipping feature since
2026-12-19, see [Shipping](#shipping-2026-12-19)). Static
analysis of the archive decompile plus the assembly of every patched site; the hat pipeline built
on it was verified in game (see [Verified in game](#verified-in-game-2026-12-18)).

## Summary

Drawing is two-phase, an engine the RTTI calls AADX:

1. **Recording.** Each frame the battle scene walks its entities. `Entity_Draw` (0x005A23E0)
   calls `Entity_BuildDrawList` (0x0059F630) once for the entity's main draw (mode 0, call at
   0x005A252F) and again for every afterimage/mirage copy (modes 1/2, 14 more call sites).
   `Entity_BuildDrawList` builds one **entity matrix** (pivot, scale, rotation, facing flip,
   position, camera zoom and scroll) and, per sprite chunk of the current jonbin frame, a chunk
   matrix (rotation about the chunk centre, y flip), transforms the chunk's four corners on the
   CPU and records one **sprite-quad command** (`SpriteBatch_AddQuad` 0x0040D570) into the render
   command buffer.
2. **Playback.** `RenderCmd_Dispatch` (0x0043EF40) reads each command back and calls its
   handler. The sprite-quad handler `RenderCmd_SpriteQuad` (0x00446760) writes the four vertices
   into the dynamic vertex buffer, fills a draw item (texture slots, shader effect, blend, depth)
   and inserts it into a render queue through `AADX_CRenderInserter_Less` (0x0043E730): a linked
   list sorted by **descending depth key**, equal keys kept in submission order. The queue is drawn
   front of list first (`RenderList_DrawQueue` 0x004492B0 -> `RenderItem_Draw` 0x00447860), so
   the smallest key is drawn last, in front.

Palette lookup is a shader technique, not a texture conversion: a palettised chunk sets command
flag bit 0, which gives the item a second texture slot (the palette, `colour*8 + file`) and the
palette technique (4). Without it the same effect draws the slot-0 texture as plain RGBA
(technique 0, or 9 on non-1080 render sizes), which is how 32-bit effect images are drawn.
Darkening and the other scene tints are not separate passes over the fighter: they ride on the
command (vertex colours, add colour, flag bits 0x10/0x20 from the camera's +0x150), so a quad
copied from a chunk's command is tinted exactly like the chunk.

## Functions

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x005A23E0 | Entity_Draw | 8219 | L1 | fastcall(entity). Calls Entity_BuildDrawList for the main draw first (0x005A252F: `ecx = entity`, args (afterimage record `entity + idx*0x6C + 0x9E0`, &desc, 0, 0, 0, 0)), then for afterimages/mirages (mode 1, and mode 2 for the trail at the end). |
| 0x0059F630 | Entity_BuildDrawList | 11682 | L1 | thiscall(entity, record, desc, mode, index, flag, skipChunks), ret 18h. Entity matrix at [ebp-160h]; its final D3DXMatrixMultiply is the call at 0x0059FDD7 (after the camera scale/translate at +0x150 & 8 == 0, or the plain y flip). Per chunk: corners (x,y) (x+w,y) (x,y+h) (x+w,y+h) in sprite space (y down) through T(-c) R(chunk) T(c) S(1,-1) x entity matrix, `FUN_0043E490` x4; depth key `((chunk z + ...)*1000 + param*0.1 + 4000) / 8000`; palette from RenderPaletteChooser; then SpriteBatch_AddQuad (or the 0x004C58E0 path for chunk kind 4, another for `entity+0x20A0`). |
| 0x0043E490 | Vec2_TransformByMatrix | 83 | L2 | thiscall(float* xy, D3DXMATRIX* m), ret 4. (x, y, 0, 1) x m, keeps x and y (no divide). |
| 0x0040D570 | SpriteBatch_AddQuad | 713 | L2 | cdecl, 21 args: (texturePack*, imageIndex, palettePack*, paletteIndex, effect*, depth, colour, addColour, blend, flags, queue, pos[8]*, uv[8]*, constA*, constB*, constC*, perVertexColours, c1, c2, c3, stencil). Writes command 0x100C with the 0xAC-byte payload below. 46 callers (sprites, UI, effects). |
| 0x0040C370 | RenderCmdBuffer_Get | 138 | L2 | Returns 0x00A135D4 (init guard bit 0x00A135E4). |
| 0x0040C4A0 | RenderCmdBuffer_Write | 83 | L2 | thiscall(buf, type, payload*, size), ret 0Ch. Fails when `used + size + 8 > capacity`; else writes {type, size + 8, payload} at base + used. |
| 0x0040C400 | RenderCmdBuffer_At | 37 | L2 | thiscall(buf, offset*, out*): pointer to the command at offset. |
| 0x0043EF40 | RenderCmd_Dispatch | 327 | L1 | Switch on command type: 0x1000..0x100E, 0x1010..0x1017. 0x100C -> RenderCmd_SpriteQuad. No static callers (vtable). |
| 0x00446760 | RenderCmd_SpriteQuad | 1353 | L1 | thiscall(renderer, payload). Item = renderer+0x10 scratch: +0x0C kind 0, +0x10 0x7741102 (0x7741182 with palette), +0x18 depth, +0x26C effect (payload effect, -1 -> 5), slot 0 (payload+0, u16 payload+4, flags 1), slot 1 palette when flags & 1 (sampler flags 0xC, 0x10C with bit 1, \|0x200 with bit 2), +0x2A0 add colour, +0x2E4..0x310 payload+0x6C..0x98 (shader constants), +0x320 blend, +0x32C stencil, +0x324 bits from flags (1 palette, 2 kind 8, 4 non-1080, 0x10/0x20/0x30 scene tint, 0x40000000 unless flags & 0x10000, 0x30000000 with 0x20000, 0x4000000 with 0x80000). Vertex z = depth through the camera. Inserts with RenderQueue_Insert(payload+0x14 queue, inserter Less). |
| 0x00411B40 | RenderQueue_Insert | 80 | L1 | thiscall(queues, queueIndex, inserter*): allocates a node and calls the inserter. |
| 0x0043E6D0 | RenderInserter_Less_Get | 95 | L2 | Returns the AADX_CRenderInserter_Less singleton (0x00A5B798). |
| 0x0043E730 | RenderInserter_Less_Insert | 304 | L2 | Inserts before the first item whose key is smaller (descending by +0x18, then +0x1C; equal keys go after the existing ones). Items with +0x324 & 0x2000000 go to the end, & 0x1000000 before the rest; blend (+0x320) 0 and non-zero items compare among themselves. |
| 0x0043E870 | RenderInserter_LessSimple_Insert | 198 | L2 | Same without the blend split. |
| 0x004492B0 | RenderList_DrawQueue | 675 | L1 | thiscall(renderer, queue), ret 4. Walks the queue (0x00411E80 next) and switches on item kind (+0x0C, 0..9; jump table 0x00449554). Kind 0 (sprite) -> `call RenderItem_Draw` at 0x004492FD. |
| 0x00447860 | RenderItem_Draw | 6573 | L1 | thiscall(renderer, item), ret 4. SetStreamSource/indices, blend states from +0x320 (cases 1..0x10), effect from +0x26C, technique from +0x324 (0 plain, 4 palette, 8, 9 non-1080, +1..3 scene tint), texture slots through the effect (slot kind 1 = sprite texture), constants (+0x2A0 add colour, +0x2E4/+0x2F4/+0x304), stencil from +0x32C, then Begin/BeginPass/DrawIndexedPrimitive per pass. |

## The draw record and the sprite offset (mapped 2026-12-19)

`Entity_BuildDrawList`'s first argument is a 0x6C-byte draw record (`entity + idx*0x6C + 0x9E0`;
the main draw's is the current state). Seen in game (hat.trace logs it):

| Offset | Field |
|---|---|
| +0x00 | the sprite (frame) handle; when it differs from the sprite object's (entity+0x3C, its +0x40), the object is re-pointed and given +0x14 and +0x18 (vtable +0x0C, +0x10) |
| +0x04 / +0x08 | position x / y (the entity's, in 1/1000 px), translated into the entity matrix (plus the hit shake FUN_0057CCC0: +0x2EC frames of +0x2F0 amplitude, sign by `entity+4 & 3`) |
| +0x10 | facing (byte; 0 = mirrored, the sprites are stored facing left) |
| +0x14 / +0x18 | **sprite offset** x / y in px, sprite space (CharData +0x274 holds x in world units, 1/1000 px signed by facing: -50000 for 50 facing left): the chunks are drawn this far from their jonbin place |
| +0x28 | rotation, 1/1000 degree |
| +0x2C.. / +0x4C.. | per chunk image slot: texture pack handles / image indices |

**The sprite offset.** Some frames move the entity without moving its picture: Kokonoe's 5C
(kk202_03..09) steps the entity 50, 79, 64, 64, 64, 43, 14 px forward (+0x274 = 50000.., the
position jumps by the same) while the sprite object draws every chunk that far *back* in sprite
space, so the body stays put on screen and only the collision moves. The entity matrix carries the
new position, so anything drawn in sprite space through the entity matrix alone (the hat) lands the
offset ahead of the body. A scan of every Kokonoe move (hat.trace, 2026-12-19: 18108 draws, 556
sprites) found it on kk202 (5C, up to 79 px), kk210 (6A, 58 px) and kk070_06..09 (the stagger collapse, CmnActStaggerDown, up to 167 px); all
other sprites draw exactly where the jonbin puts them. The game also trims each chunk to the part of
its source rectangle the HIP image stores (the chunk is the HIP's stored rect, not the jonbin's
800x800 destination), which is why the measurement compares trimmed rectangles.

## Data

- **Render command buffer** 0x00A135D4: `{uint8_t* base; uint32_t capacity; uint32_t used; ...}`.
  Commands are `{uint32_t type; uint32_t size (header included); payload}`, packed.
- **Sprite-quad payload** (0xAC bytes, command 0x100C):

| Offset | Field |
|---|---|
| 0x00 | texture pack handle (slot 0) |
| 0x04 | image index in it (u16) |
| 0x08 / 0x0C | palette pack handle / palette index (slot 1, used only with flags & 1) |
| 0x10 | effect index (-1 = 5, the sprite effect) |
| 0x14 | render queue (layer) |
| 0x18 | depth key (float, list sorted descending) |
| 0x1C | vertex 0 colour (ARGB) |
| 0x20 | add colour |
| 0x24 | blend (1 alpha, 2/6 additive, 4/7 subtractive, ...) |
| 0x28 | flags: 1 palette, 2/4 palette sampling, 8 chunk kind 1, 0x10/0x20 scene tint, 0x20000, ... |
| 0x2C..0x48 | corners TL, TR, BL, BR (x, y) |
| 0x4C..0x68 | UVs, same order |
| 0x6C..0x98 | three vec4 shader constants (0, 0, 1 for sprites) |
| 0x9C..0xA4 | vertex 1..3 colours |
| 0xA8 | stencil config |

## The hat pipeline (src/Game/HatRenderer.cpp)

Three call-site patches, each the 5-byte `call rel32` replaced whole and byte-checked (opcode
and target) before patching; no direct branch, jump table entry or pointer constant in the exe
lands inside any of them:

| Site | Was | Now |
|---|---|---|
| 0x005A252F | `call Entity_BuildDrawList` (main draw) | `BuildDrawListMain` (`__fastcall`, 6 stack args, pops 24 = ret 18h): notes `used`, calls the original, then appends the hat's command after the fighter's chunks |
| 0x0059FDD7 | `call D3DXMatrixMultiply` (entity matrix, final) | `EntityMatrixMultiply` (stdcall): performs it, keeps a copy while a fighter's main draw is being built |
| 0x004492FD | `call RenderItem_Draw` | `RenderItemDrawHook` (`__fastcall`, 1 stack arg): for the hat's item, swaps the hat texture in for its one draw call |

### Draw items are pooled

The "scratch" item every command handler fills (`*(renderer+0x10)`) is the head of a free pool of
draw items: `RenderQueue_Insert` pops it (`FUN_00405CE0`) and links it into the queue, so the same
item memory serves a different command each frame. Each handler writes only the fields it uses.
Every handler writes `+0x10` first, with a value of its own (table below); only some write the
shader constants at `+0x2E4`. An item reused by a handler that does not write them keeps whatever
the previous command left there.

| Handler (command) | +0x10 | Writes +0x2E4 |
|---|---|---|
| 0x00446760 RenderCmd_SpriteQuad (0x100C) | 0x7741102 / 0x7741182 (palette) | yes, from payload +0x6C |
| 0x00446CB0 (0x100E) | 0x7F41102 / 0x7F41182 | yes |
| 0x004438F0 (0x1004) | 0x7FC0111 | yes |
| 0x00441270 / 0x004426B0 (both via 0x1003, 0x00441230) | 0x78FD111 | yes |
| 0x004446B0 (0x1006) | - | yes |
| 0x0043F0F0 (0x1008) | 0x7001100 | no |
| 0x00444DE0 (0x1007) | 0x7001100 | no |
| 0x00443B70 (0x100D) | 0x700A002 | no |
| 0x00444FB0 (0x100A), 0x004457D0 (0x100B), 0x00446160 (0x1009) | 0x7041102 / 0x7041182 | no |
| 0x0043F5E0 | 0x70C1102 | no |

0x7741102 is written by RenderCmd_SpriteQuad alone, so an item with it was filled by that handler
from a sprite-quad payload, constants included, this frame.

**The hat-texture leak (fixed 2026-12-19).** The first hat pipeline recognised the hat's item by
the constA marker alone and put the marker back into the item after drawing it. The item went back
to the pool with the marker, and the next frame a HUD/menu command that never writes constA (the
name plate, the gauges, the pause menu: kind 0 items from 0x1008, 0x100A, 0x100D, ...) reused it,
so its draw got the hat texture for a frame. The hat's item is now the one with the marker *and*
+0x10 == 0x7741102 *and* a one-use token (constA[3]) issued with the command and taken at its
draw; the marker is cleared for good at the draw, never restored. `hat.leaklog N` (TestLink)
logs and counts every draw made with a hat texture, and checks every other draw for one.

The hat's command is a copy of the fighter's frontmost palettised chunk command (smallest depth
key), so it shares the queue, depth, colours, blend, scene-tint flags and stencil; palette and
flag bits 0..3 cleared; corners = the hat bitmap's rectangle through `S(1,-1) x entity matrix`
(exactly the chunks' path, no chunk rotation); UVs the whole texture (with v negated, below). Appended last among the
fighter's commands with the same key, it is inserted after every chunk of that key, so it is
drawn right after the fighter and before anything with a smaller key. Its constA (item
+0x2E4) carries a NaN marker, the player index and a one-use token; `RenderItemDrawHook` takes an
item as the hat only with the marker, +0x10 == 0x7741102 and an outstanding token (see "Draw items
are pooled" above), and zeroes constA for good before the game draws it. During that call the D3D
wrapper notes the first stage the effect binds a texture to and, at the item's draw call, binds
the hat's A8R8G8B8 texture there instead, restoring the previous texture right after.

Two details found in game:
- **UVs are (u, -v).** The chunks carry v negated (0 .. -h/texH, the sprite effect flips it);
  the hat uses (0,-0) (1,-0) (0,-1) (1,-1). With positive v it sampled outside the texture and
  drew nothing.
- **Payload floats pass through the FPU.** A signalling-NaN marker (0x7FBADC0D) reached the item
  as 0x7FFADC0D; the marker is a quiet NaN and the player index rides as 1.0f / 2.0f.

Sprite textures are 1024x1024 D3DFMT_A8 atlas pages (index colour); the sprite effect binds the
slot-0 texture on sampler stage 0 in every technique seen. Each fighter is one palettised chunk
item in its idle (queue 99, depth key 0.5125 for P1 and 0.4875 for P2 in training), and appears a
second time in another pass with blend 0; the hat follows the blend-1 item only.

### Following the sprite offset, spawned entities, other head pieces (2026-12-19)

- **Sprite offset.** After the build call the hook finds the sprite's first jonbin chunk among the
  commands it recorded (by size, against the HIP-trimmed rectangle the editor's loader stores per
  sprite, `HatSprites::Sprite::chunkX0..`), maps it back through the inverse of `S(1,-1) x entity
  matrix` and takes its distance from the jonbin place as the offset; the hat's corners move by it.
  Unmeasured (sprites not loaded yet, a rotated chunk): the record's +0x14/+0x18. The overlay fallback
  had it right already (it took +0x274 out of the position) and now uses the same measurement
  (`HatRenderer::SpriteOffset`), which also covers offsets that do not come from +0x274. `hat.nooffset 1` draws the hat as before, `hat.trace N`
  logs every wearer's offset and sums up the sprites more than 2 px off.
- **Spawned entities.** Kokonoe's Golden Tager (UltimateLaser_OD) and Mecha Tager (UltimateLaser)
  are effect entities from her effect script (`efkk_ODBigTager` / `efkk_BigTager` in scr_kkea)
  drawing kk432tgcutin_* sprites through their own main `Entity_BuildDrawList` call, so the
  fighter-only hook never put a hat on them. Now any entity whose owner (+0x1E8, the root player)
  is a fighter and whose sprite has the owner's character tag and a placement wears one too, in
  slots 2..7 (lent per entity, freed after 3 frames without a hat); the slot rides in constA[2]
  (1.0f + slot). Same matching, token and texture swap as the fighters' (0 leaks over 8800 frames
  with Tager and the warp entity's kk404 hats). Kokonoe's Astral cut-in (kk450cutin) is her own
  sprite and always had one.
- **Head pieces.** `Hat::Rasterize(placement, bitmap, style)` draws the Santa hat or the other
  seasonal pieces from the same skeleton: party hat (stiff cone on the brim, leaning with the tip,
  at most 30 degrees), bunny ears (headband on the brim, two ears leaning with the tip, the one on
  the tip's side flopping), witch hat (wide brim along the brim line, cone bending over towards the
  tip). The editor's style box (and `hat.style 0..4`) picks one; Auto follows `Seasonal::Current()`
  the way the windows' head pieces do.

### Character select: the colour phase picture (mapped 2026-12-19)

During the colour phase (and after) the character select shows each player's pick as the game's
own idle sprite: `char_select_dot.pac` > `palimg.pac` holds every character's `<tag>000_NN.hip`,
byte-identical to the ones in `char_<tag>_img.pac`, with the gameplay palettes (see
`ADDR_CssDotPaletteBake`). It is **not** an entity: `Entity_Draw` is only called from the battle
scene draw (0x0055B520), so the `Entity_BuildDrawList` hook never sees it. Logged at BeginScene
(`hat.cssdump`), the frame's command buffer (`used` set, `read` 0: everything recorded, nothing
played back yet) holds exactly one palettised sprite quad per shown picture, on a 1280 x 720
layout:

| Field | Value seen |
|---|---|
| texture pack / image | 0xF5 / the frame's index in palimg.pac order: every character's idle frames in CharIndex order (Ragna's 7 = 0..6, ..., Kokonoe's 16 = 288..303); Kokonoe frame 9 was image 297 |
| palette pack / index | 0xF6 or 0x10E / 0 (flags 0x120007) |
| queue / depth | 122 / 0.4775 |
| corners | the frame's **first jonbin chunk** at 1:1 (Kokonoe 771 x 800 at (578,-20)-(-193,780)), the left (P1) picture mirrored |
| UVs | the chunk's source rectangle from the canvas origin in a 1024 x 1024 texture (v negated): Kokonoe (0, -0)..(0.7529, -0.7812) |

The panel's character is the character select object (0x0123EF70) +0xA0C + panel*4 (what
bbcfctl's `csspoint` reads as cursor2). `HatRenderer::OnBeginScene` (the D3D wrapper's BeginScene)
finds those quads, takes the panel from the quad's x (left of 640 = P1), the frame from
`image - firstFrame[character]` (only Kokonoe's 288 is filled in), checks that the UV size is that
frame's chunk source size (the generated table carries it) and appends the hat as a copy of the quad
through `sprite -> canvas (minus the chunk's dest - src) -> UV -> corners`, in slots 8/9. Same
marker, token and texture swap, so the same leak guarantees (0 leaks over 300 frames with
Kokonoe on both panels). A frame whose UVs do not match is logged once and gets no hat.

## Shipping (2026-12-19)

Since 2026-12-19 the in-game hats are a shipping feature, Kokonoe only:

- **Ships (every build):** `src/Game/HatRenderer.*` (the three call-site patches, the matching,
  the texture swap, spawned-entity hats, the sprite-offset measurement, the character select),
  `src/Game/HatPlacements.*` (which hats are drawn), `HatRaster.cpp` and the geometry/style part of
  `HatModel.h`. Setting `SeasonalHats` ("Hats on characters", Settings > Look & Sound > Seasonal
  look, default on): the piece follows `Seasonal::Current()` (Easter bunny ears, anniversary party
  hat, Halloween witch hat; Christmas, New Year and no look at all - also the seasonal look set to
  Off - the Santa hat). Draw-time only: no game state, netplay or replay is touched.
- **Placements:** `resource/hats/kk.txt` is a verbatim copy of the editor's
  `BBCF_IM\HatPlacements\kk.txt`; `tools/hat/make_shipped_hats.py "<BBCF>/data/Char" kk` turns its
  `done` lines into `src/Game/HatShipped_kk.inc` (skeleton + first-chunk rectangle + chunk
  source size and canvas origin, read from the game's own archives). `hidden`, `auto`, `wrong` and
  unreviewed sprites have no row: no hat. Release builds draw only this table. Developer builds: a
  local `BBCF_IM\HatPlacements\<tag>.txt` overrides it for that character (its `done` hats, as edited
  live); without one, a developer build draws exactly what a release does, and the editor starts
  from the shipped placements. To refresh after editing: copy the file over `resource/hats/kk.txt`,
  run the script, rebuild. Another character: add its `.inc` and a row in `HatPlacements.cpp`'s
  `kTables` (and its first-frame index in `kCssCharacters` for the character select).
- **Developer builds only:** the editor (`HatEditorWindow`, `HatAuto`, CNN loading, history,
  `HatSprites`), the TestLink `hat.*` commands (`hat.leaklog`, `hat.trace`, `hat.cssdump`,
  `hat.setting`, ...), the leak audit and the editor's "Show hat in game" preview (which also draws
  suggested/unreviewed hats). `dev.menupress <hex> [ticks]` (GameInputBridge) presses menu buttons
  on Player 1 without the keyboard focus, for focus-free character select tests.

## Verified in game (2026-12-18)

Debug build on test copy H, Kokonoe vs Ragna in training, with Kam's real Kokonoe placements
(screenshots in D:\Temp\hatpipeline): the hat sits pixel-aligned on her head; Ragna's arm in
front of it when he is drawn in front; hit effects, smoke, the "FINISH" banner and her own
Distortion Drive's glow and lightning drawn over it; tinted with her during the Overdrive flash;
carried through the Distortion Drive's camera zoom and pans; mirrored as P2 facing left, and drawn
over Ragna when she is in front. The old overlay (hat.pipeline 0) draws the same hat in the same
place. 60 fps throughout; the Debug ESP checks never fired.

## Open questions

- The afterimage/mirage copies (modes 1/2) have no hat. Hooking their call sites the same way
  would give them one; not wanted yet.
- Chunk kind 4 (0x004C58E0) and the `entity+0x20A0` path record other command types; a fighter
  drawn only through them gets no hat (none seen on Kokonoe).
- The sprite object's +0x48 (chunk rectangles) was not decompiled: that it adds record +0x14/+0x18
  is inferred from the measurements (equal to the offset on every kk202 frame), not read.
- The record's y offset (+0x18) was 0 on every sprite measured; its sign is assumed like x's.
