#pragma once

// The hats on the characters (Look & Sound > Seasonal look > Hats on characters), drawn by the
// game's own sprite pass. Ships in every build; which sprites wear one is HatPlacements (release:
// Kokonoe's, compiled in), which head piece Hat::ActiveStyle (the seasonal look's, else Santa).
// The diagnostics (TestLink hat.* commands, hat.leaklog, hat.trace) are developer builds only.
//
// The hat editor's first in-game preview drew each hat as an ImGui overlay, on top of
// everything. This draws it the way the game draws a sprite instead, so it sits in the game's
// render order right in front of its fighter: behind whatever is in front of the fighter
// (projectiles, effects, the other fighter), darkened by a superflash with the fighter, moved by
// every camera shake and zoom, gone whenever the fighter is not drawn.
//
// How the game draws a fighter (docs/Decompilation/SpriteRendering.md):
//   Entity_BuildDrawList (0x0059F630) builds the entity's world matrix, then records one
//   "sprite quad" command (0x100C, SpriteBatch_AddQuad 0x0040D570) per sprite chunk into the
//   render command buffer (0x00A135D4). Later the render pass turns each command into a draw
//   item (RenderCmd_SpriteQuad 0x00446760), inserts it into a list sorted by depth
//   (AADX_CRenderInserter_Less, stable for equal depths) and draws the list in order
//   (RenderItem_Draw 0x00447860).
//
// Three call-site patches (each a 5-byte call rel32, byte-checked, nothing branches into them):
//   0x005A252F  the main Entity_BuildDrawList call (not the afterimage copies): around it, find
//               the fighter's chunk commands and append one more for the hat - a copy of the
//               frontmost chunk's command (same layer, depth, colours, blend, scene effects),
//               without the palette, with the hat's corners and the whole texture as UVs
//               (v negated, as the chunks carry it).
//   0x0059FDD7  the last D3DXMatrixMultiply of the entity matrix: keeps a copy, so the hat's
//               corners go through exactly the matrix the chunks do.
//   0x004492FD  the render list's call of RenderItem_Draw: the hat's item is drawn by the game
//               (its shaders, states, depth), with the hat's RGBA texture swapped in for the
//               duration of its one draw call (the D3D wrapper asks InterceptDraw). The hat's
//               item is the one the sprite-quad handler filled from a hat command not drawn yet
//               (marker + item shape + a one-use token): draw items are pooled, and a marker
//               alone also turns up in HUD/menu items that reuse a hat's item.
//
// Character select: the picture of each player's character is the game's own idle sprite
// (char_select_dot.pac); OnBeginScene adds the hat to it the same way (see the .cpp).
//
// Purely cosmetic and local: it reads the fighters and only adds to this PC's drawing - never game
// state, so netplay, replays and the other player's game are untouched.

#include <d3d9.h>

namespace HatRenderer
{
	void InstallGamePatches();

	// The editor's "Show hat in game", every frame (developer builds): while on, every hat the
	// editor would draw is drawn (suggested and unreviewed ones too), whatever the setting says.
	void SetEditorPreview(bool preview);
	// True when the game's sprite pass draws the hats (so the editor's overlay must not). False when
	// the patches are not in, the pipeline is switched off (hat.pipeline 0 / the editor's box), or
	// neither the setting nor the editor wants hats.
	bool Drawing();
	bool& PipelineEnabled();
	// The fighter's sprite offset as the game drew its current sprite this frame or the last: how
	// far (sprite space, pixels) its chunks were from where the jonbin puts them. The hat has to move
	// with it (Kokonoe's 5C steps the entity forward while her picture stays put). False = not
	// measured (sprites not loaded, hats not wanted): use 0.
	bool SpriteOffset(int player, float* x, float* y);

	// The D3D wrapper's BeginScene: the frame's commands are all recorded and none drawn yet.
	void OnBeginScene();

	// The D3D wrapper, during a hat item's draw only.
	extern bool g_intercepting;
	inline bool Intercepting() { return g_intercepting; }
	void OnSetTexture(DWORD stage, IDirect3DBaseTexture9* texture);
	HRESULT DrawIndexedPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex,
		UINT numVertices, UINT startIndex, UINT primCount);
	HRESULT DrawPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, UINT startVertex, UINT primCount);

	// hat.leaklog (TestLink, developer builds): every draw outside a hat item's is checked for a hat
	// texture. Present counts the frames.
	extern bool g_auditing;
	inline bool Auditing() { return g_auditing; }
	void AuditDraw(IDirect3DDevice9Ex* device, UINT primCount);
	void OnPresent();

	void InvalidateDeviceObjects();
}
