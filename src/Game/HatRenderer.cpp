#include "HatRenderer.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/CharData.h"
#include "Game/gamestates.h"
#include "Game/HatPlacements.h"
#include "Hooks/hooks_detours.h"
#include "Overlay/Window/HatEditor/HatModel.h"
#include "Overlay/Seasonal.h"

#ifdef BBCF_DEV_TOOLS
#include "Game/Scr/ScrStateReader.h"
#include "Network/TestLink.h"
#include "Overlay/TestUi.h"
#endif

#include <d3dx9.h>
#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <atomic>
#include <intrin.h>
#include <map>
#include <mutex>
#include <string>

namespace HatRenderer
{
bool g_intercepting = false;

namespace
{
	// ---- the game (static VAs, image base 0x400000) -------------------------------------------

	constexpr uintptr_t kImageBase = 0x00400000;
	constexpr uintptr_t kBuildCallSite = 0x005A252F;     // call Entity_BuildDrawList, the main draw
	constexpr uintptr_t kBuildDrawList = 0x0059F630;     // Entity_BuildDrawList, thiscall(entity, 6 args), ret 18h
	constexpr uintptr_t kMatrixCallSite = 0x0059FDD7;    // call D3DXMatrixMultiply: entity matrix, final step
	constexpr uintptr_t kMatrixMultiply = 0x007D8ABE;    // the D3DXMatrixMultiply import thunk
	constexpr uintptr_t kDrawCallSite = 0x004492FD;      // call RenderItem_Draw in RenderList_DrawQueue
	constexpr uintptr_t kRenderItemDraw = 0x00447860;    // RenderItem_Draw, thiscall(renderer, item), ret 4
	constexpr uintptr_t kCommandBuffer = 0x00A135D4;     // RenderCmdBuffer {base, capacity, used}

	// The sprite-quad command (SpriteBatch_AddQuad 0x0040D570 -> type 0x100C, 0xAC bytes).
	constexpr uint32_t kCmdSpriteQuad = 0x100C;
	constexpr uint32_t kQuadPayload = 0xAC;
	struct QuadCommand   // the payload; offsets checked against RenderCmd_SpriteQuad 0x00446760
	{
		uint32_t texturePack;      // 0x00 slot 0: texture resource handle
		uint32_t textureIndex;     // 0x04          image in it (u16)
		uint32_t palettePack;      // 0x08 slot 1 (only with flags & 1)
		uint32_t paletteIndex;     // 0x0C
		int32_t effect;            // 0x10 shader effect index (-1 = 5, the sprite effect)
		uint32_t queue;            // 0x14 render queue (layer)
		float depth;               // 0x18 sort key: the list is sorted descending, drawn in order
		uint32_t colour0;          // 0x1C vertex 0 colour (ARGB)
		uint32_t addColour;        // 0x20
		uint32_t blend;            // 0x24 1 = alpha
		uint32_t flags;            // 0x28 1 palette, 2/4 palette sampling, 8 chunk kind, 0x10/0x20 scene tint, ...
		float pos[8];              // 0x2C corners TL, TR, BL, BR (already through the entity matrix)
		float uv[8];               // 0x4C
		uint32_t constA[4];        // 0x6C shader constants (item +0x2E4..); 0 for sprites
		uint32_t constB[4];        // 0x7C
		uint32_t constC[4];        // 0x8C 1.0f
		uint32_t colour123[3];     // 0x9C vertices 1-3
		uint32_t stencil;          // 0xA8
	};
	static_assert(sizeof(QuadCommand) == kQuadPayload, "sprite quad payload size");

	// The draw item (RenderItem) fields read here.
	constexpr size_t kItemKind = 0x0C;        // 0 = sprite quad
	constexpr size_t kItemShape = 0x10;       // written first by every command handler
	constexpr size_t kItemConstA = 0x2E4;     // QuadCommand::constA, copied verbatim
	// +0x10 as RenderCmd_SpriteQuad (0x00446760) writes it for a quad without a palette. No other
	// handler writes this value, and that handler always copies constA from its payload, so an
	// item with it carries this frame's constA, never one left in the pooled item by an earlier
	// command (see "Draw items are pooled" in docs/Decompilation/SpriteRendering.md).
	constexpr uint32_t kShapeSpriteQuadPlain = 0x7741102;

	// The hat's command carries these in constA; RenderItem_Draw sees them in the item and they
	// are zeroed for the game's own draw (constA is a shader constant, 0 for every sprite).
	// Quiet NaNs: the game copies these through the FPU, which would quiet a signalling one
	// (0x7FBADC0D arrived as 0x7FFADC0D). The player rides as 1.0f / 2.0f for the same reason.
	constexpr uint32_t kMarkA = 0x7FDADC0D, kMarkB = 0x7FC0FFEE;

	// Each hat command also carries a token of its own (constA[3], an integer as a float, so the
	// FPU copies it exactly). The draw hook swaps the hat texture in only for an item whose token
	// is outstanding (emitted and not yet drawn) and takes it, so one command draws one hat, once.
	constexpr int kTokenRing = 32;
	std::atomic<uint32_t> g_outstanding[kTokenRing];   // float bits of the token, 0 = free
	uint32_t g_nextToken = 0;                           // build thread only

	uint32_t NewToken()
	{
		g_nextToken = g_nextToken % (1u << 23) + 1;   // 1 .. 2^23, exact as a float
		const float f = (float)g_nextToken;
		uint32_t bits;
		memcpy(&bits, &f, 4);
		g_outstanding[g_nextToken % kTokenRing].store(bits);   // replaces a token never drawn
		return bits;
	}

	bool TakeToken(uint32_t bits)
	{
		float f;
		memcpy(&f, &bits, 4);
		if (!(f >= 1.0f && f <= (float)(1u << 23)) || f != (float)(uint32_t)f)
			return false;
		uint32_t expected = bits;
		return g_outstanding[(uint32_t)f % kTokenRing].compare_exchange_strong(expected, 0u);
	}

	typedef void(__thiscall* BuildDrawList_t)(void* entity, int, int, int, int, int, int);
	typedef D3DXMATRIX*(WINAPI* MatrixMultiply_t)(D3DXMATRIX*, const D3DXMATRIX*, const D3DXMATRIX*);
	typedef void(__thiscall* RenderItemDraw_t)(void* renderer, void* item);

	BuildDrawList_t g_buildDrawList = nullptr;
	MatrixMultiply_t g_matrixMultiply = nullptr;
	RenderItemDraw_t g_renderItemDraw = nullptr;
	uint32_t* g_commandBuffer = nullptr;
	bool g_installed = false;

	bool g_editorPreview = false;   // the editor's "Show hat in game" (developer builds)
	bool g_enabled = true;
	unsigned g_frame = 0;           // Present count

	// The setting (Look & Sound > Seasonal look > Hats on characters) while a holiday look is on
	// (the seasonal look off, or no holiday today: no hat), or the editor's preview.
	bool Wanted() { return g_editorPreview || (Settings::settingsIni.seasonalHats && Seasonal::Current() != Seasonal::Theme_None); }

	// ---- the hats: one per drawn entity that wears one -------------------------------------------

	// Slots 0 and 1 are the fighters'. The others go to entities a fighter spawned that draw one of
	// the fighter's own sprites with a placement (Kokonoe's Golden Tager and Mecha Tager in her
	// supers are such entities: separate objects drawing kk sprites), handed out frame by frame.
	// 0, 1 the fighters; 2..7 lent to spawned entities; 8, 9 the character select's two pictures.
	constexpr int kSlots = 10;
	constexpr int kSpawnedEnd = 8;
	constexpr int kCssSlot = 8;
	struct Slot
	{
		// game side (Entity_BuildDrawList)
		const void* entity = nullptr;   // the spawned entity the slot is lent to (slots 2+)
		unsigned lastFrame = 0;         // Present count when it last emitted a hat
		std::string sprite;
		Hat::Placement placement;
		Hat::Style style = Hat::Style_Santa;
		bool hasPlacement = false;
		Hat::Bitmap bitmap;
		unsigned int generation = 0;   // goes up when the bitmap changes
		// render side
		IDirect3DTexture9* texture = nullptr;
		int texW = 0, texH = 0;
		unsigned int texGeneration = 0;
	};
	Slot g_slots[kSlots];
	std::mutex g_bitmapLock;   // bitmap + generation, if the game and render threads differ

	// Entity matrix capture, only while the main Entity_BuildDrawList of a hat wearer runs.
	bool g_capture = false;
	bool g_haveMatrix = false;
	D3DXMATRIX g_entityMatrix;

	// The fighters' sprite offsets as last measured (MeasureOffset), for the overlay fallback.
	struct Offset { bool known = false; float x = 0.0f, y = 0.0f; unsigned frame = 0; };
	Offset g_offset[2];

	// What the draw-time swap is doing for the current hat item.
	int g_drawSlot = -1;
	int g_textureStage = -1;
	void* g_drawItem = nullptr;
	bool g_drawGenuine = false;
	void* g_drawReturn = nullptr;

	// Diagnostics, logged on change.
	struct Stats
	{
		DWORD buildThread = 0, drawThread = 0;
		unsigned emitted = 0, drawn = 0, noTemplate = 0, full = 0, stale = 0, noSlot = 0;
		int lastStage = -2;
		bool loggedEmit[kSlots] = {};
		bool loggedCssMismatch = false;
		bool loggedDraw = false;
	} g_stats;

#ifdef BBCF_DEV_TOOLS
	// hat.legacymatch 1: the 60683dc matching (any kind-0 item with the marker, marker restored
	// after the draw), only to measure the leak it caused against the fix.
	bool g_legacyMatch = false;

	// hat.leaklog N: for the next N frames, every draw made with a hat texture bound is logged
	// and classified, and every other draw is checked for a hat texture on any stage.
	struct Audit
	{
		unsigned frames = 0;         // frames left in the window
		unsigned length = 0;
		unsigned emitted = 0, stale = 0;   // g_stats at the window start
		unsigned hatDraws = 0, genuineDraws = 0, leakDraws = 0, strayDraws = 0, restoreFails = 0, draws = 0;
	} g_audit;
	// hat.leakshots <n> <folder>: a screenshot of each of the next n frames with a leaked draw.
	int g_leakShots = 0;
	unsigned g_leakShotFrame = ~0u;
	std::string g_leakShotDir;
#else
	constexpr bool g_legacyMatch = false;
#endif

	uintptr_t Rebase(uintptr_t va) { return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) + (va - kImageBase); }

	// ---- the hat for an entity's current sprite (game side) --------------------------------------

	// The sprite's name and its character tag (the letters it starts with); false = not a sprite
	// a hat can be placed on.
	bool SpriteOf(const CharData* e, char (&name)[33], std::string& tag)
	{
		memcpy(name, e->currentSprite, 32);
		name[32] = 0;
		size_t letters = 0;
		while (name[letters] >= 'a' && name[letters] <= 'z')
			++letters;
		if (letters < 2)
			return false;
		tag.assign(name, letters);
		return true;
	}

	// The hat on a sprite: what the mod ships (or, developer builds, the local placements file:
	// HatPlacements), or, while the editor previews, every hat the editor would draw (suggested and
	// unreviewed ones too).
	bool PlacementForSprite(const std::string& tag, const char* name, Hat::Placement* p)
	{
#ifdef BBCF_DEV_TOOLS
		if (g_editorPreview)
		{
			const Hat::Entry* entry = Hat::Data(tag).Find(name);
			if (!entry || !entry->Drawn())
				return false;
			*p = entry->p;
			return true;
		}
#endif
		return HatPlacements::Find(tag, name, p);
	}

	bool PlacementFor(const CharData* e, char (&name)[33], std::string& tag, Hat::Placement* p)
	{
		return SpriteOf(e, name, tag) && PlacementForSprite(tag, name, p);
	}

	// Fills the slot with the hat for that sprite and placement; false = nothing to draw.
	bool PrepareSlot(int slot, const char* name, const Hat::Placement& p)
	{
		const Hat::Style style = Hat::ActiveStyle();
		Slot& s = g_slots[slot];
		if (!s.hasPlacement || s.sprite != name || s.placement != p || s.style != style)
		{
			Hat::Bitmap b;
			Hat::Rasterize(p, b, style);
			std::lock_guard<std::mutex> lock(g_bitmapLock);
			s.sprite = name;
			s.placement = p;
			s.style = style;
			s.hasPlacement = true;
			s.bitmap = std::move(b);
			++s.generation;
		}
		return s.bitmap.w > 0 && s.bitmap.h > 0;
	}

	// Fills the slot for the sprite the entity is drawing; false = no hat on it.
	bool PrepareHat(int slot, const CharData* e)
	{
		char name[33];
		std::string tag;
		Hat::Placement p;
		return PlacementFor(e, name, tag, &p) && PrepareSlot(slot, name, p);
	}

	// The fighters keep slots 0 and 1; a spawned entity borrows a free one (one no hat was emitted
	// with for a few frames, so no command of its last owner is still waiting to be drawn).
	int SlotFor(const void* entity, int player)
	{
		if (player >= 0)
			return player;
		for (int i = 2; i < kSpawnedEnd; ++i)
			if (g_slots[i].entity == entity)
				return i;
		for (int i = 2; i < kSpawnedEnd; ++i)
			if (!g_slots[i].entity || g_frame - g_slots[i].lastFrame > 3)
			{
				g_slots[i].entity = entity;
				return i;
			}
		return -1;
	}

	// Sprite space of a point the entity matrix put on the screen (x, y kept, no divide): the
	// inverse of what the chunks' corners go through, S(1,-1) x entity matrix.
	bool ToSprite(const D3DXMATRIX& m, float wx, float wy, float* sx, float* sy)
	{
		const float det = m._11 * m._22 - m._12 * m._21;
		if (fabsf(det) < 1e-12f)
			return false;
		const float x = wx - m._41, y = wy - m._42;
		*sx = (x * m._22 - y * m._21) / det;
		*sy = -(y * m._11 - x * m._12) / det;
		return true;
	}

	// The sprite offset the game drew this sprite with: its first jonbin chunk is found among the
	// commands Entity_BuildDrawList just recorded ([from, to) in the command buffer) by its size,
	// mapped back into sprite space and compared with where the jonbin puts it. Moves with a
	// "sprite offset" (Kokonoe's 5C: the entity steps forward 50..79 px while her picture stays
	// where it was) draw every chunk that far from the jonbin's place, and the hat has to follow.
	// False when it cannot tell (sprites not loaded yet, a rotated or missing chunk): offset 0.
	struct Measure { bool known = false; float x = 0.0f, y = 0.0f; float live[4] = {}; float expected[4] = {}; int commands = 0; };
	Measure MeasureOffset(const CharData* e, uint32_t from, uint32_t to)
	{
		Measure m;
		char name[33];
		std::string tag;
		if (!SpriteOf(e, name, tag))
			return m;
		// The chunk's rectangle: shipped with the placements (or, developer builds, from the editor's
		// sprite loader for a sprite the mod ships no hat for).
		if (!HatPlacements::FirstChunk(tag, name, m.expected))
			return m;
		const float ew = m.expected[2] - m.expected[0], eh = m.expected[3] - m.expected[1];
		if (ew <= 0.0f || eh <= 0.0f)
			return m;
		const uint8_t* base = reinterpret_cast<const uint8_t*>(g_commandBuffer[0]);
		for (uint32_t at = from; base && at + 8 <= to;)
		{
			const uint32_t* header = reinterpret_cast<const uint32_t*>(base + at);
			const uint32_t size = header[1];
			if (size < 8 || at + size > to)
				break;
			if (header[0] == kCmdSpriteQuad && size == kQuadPayload + 8)
			{
				++m.commands;
				const QuadCommand* q = reinterpret_cast<const QuadCommand*>(header + 2);
				float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
				bool ok = true;
				for (int k = 0; k < 4 && ok; ++k)
				{
					float sx, sy;
					ok = ToSprite(g_entityMatrix, q->pos[k * 2], q->pos[k * 2 + 1], &sx, &sy);
					x0 = (std::min)(x0, sx); x1 = (std::max)(x1, sx);
					y0 = (std::min)(y0, sy); y1 = (std::max)(y1, sy);
				}
				if (ok && !m.known && fabsf((x1 - x0) - ew) <= 1.5f && fabsf((y1 - y0) - eh) <= 1.5f)
				{
					m.known = true;
					m.x = x0 - m.expected[0];
					m.y = y0 - m.expected[1];
					m.live[0] = x0; m.live[1] = y0; m.live[2] = x1; m.live[3] = y1;
				}
			}
			at += size;
		}
		return m;
	}

	// Sprite space -> the command's corner space: X = a sx + c sy + tx, Y = b sx + d sy + ty.
	struct Affine { float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0; };

	// What the chunks do (Entity_BuildDrawList): sprite space y down, flipped by S(1,-1), then the
	// entity matrix, x and y kept (D3DXVec4Transform with w = 1, no divide).
	Affine EntityAffine(const D3DXMATRIX& m)
	{
		Affine t;
		t.a = m._11; t.b = m._12;
		t.c = -m._21; t.d = -m._22;
		t.tx = m._41; t.ty = m._42;
		return t;
	}

	uint32_t g_lastHatOffset = 0;

	// The frontmost palettised quad among the commands [from, to) (smallest depth key: drawn last).
	const QuadCommand* FrontQuad(const uint8_t* base, uint32_t from, uint32_t to)
	{
		const QuadCommand* front = nullptr;
		for (uint32_t at = from; at + 8 <= to;)
		{
			const uint32_t* header = reinterpret_cast<const uint32_t*>(base + at);
			const uint32_t size = header[1];
			if (size < 8 || at + size > to)
				break;
			if (header[0] == kCmdSpriteQuad && size == kQuadPayload + 8)
			{
				const QuadCommand* q = reinterpret_cast<const QuadCommand*>(header + 2);
				if ((q->flags & 1) && (!front || q->depth < front->depth))
					front = q;
			}
			at += size;
		}
		return front;
	}

	// Appends the slot's hat (its bitmap already prepared) as a sprite-quad command: a copy of the
	// template quad (same layer, depth, colours, blend, scene effects, stencil) without the palette,
	// its corners the bitmap's rectangle moved by (ox, oy) and put through `to`, the whole texture
	// as UVs, and the marker + slot + one-use token the draw hook recognises it by.
	void AppendHat(int slot, const QuadCommand& front, const Affine& to, float ox, float oy)
	{
		uint8_t* base = reinterpret_cast<uint8_t*>(g_commandBuffer[0]);
		const uint32_t capacity = g_commandBuffer[1];
		const Hat::Bitmap& b = g_slots[slot].bitmap;
		if (!base)
			return;

		QuadCommand hat = front;
		hat.palettePack = 0;
		hat.paletteIndex = 0;
		hat.flags &= ~0xFu;   // no palette, plain RGBA sampling, not the chunk's special kind
		const float x0 = (float)b.x0 + ox, y0 = (float)b.y0 + oy, x1 = x0 + (float)b.w, y1 = y0 + (float)b.h;
		const float xs[4] = { x0, x1, x0, x1 }, ys[4] = { y0, y0, y1, y1 };   // TL, TR, BL, BR
		for (int k = 0; k < 4; ++k)
		{
			hat.pos[k * 2] = to.a * xs[k] + to.c * ys[k] + to.tx;
			hat.pos[k * 2 + 1] = to.b * xs[k] + to.d * ys[k] + to.ty;
		}
		// The sprite effect samples at (u, -v): the chunks carry v negated (0 .. -h/texH).
		const float uv[8] = { 0.0f, -0.0f, 1.0f, -0.0f, 0.0f, -1.0f, 1.0f, -1.0f };
		memcpy(hat.uv, uv, sizeof(uv));
		hat.constA[0] = kMarkA;
		hat.constA[1] = kMarkB;
		const float slotTag = (float)(slot + 1);   // 1.0f, 2.0f, ...: exact through the FPU
		memcpy(&hat.constA[2], &slotTag, 4);

		// RenderCmdBuffer_Write (0x0040C4A0): {type, size incl. header, payload}.
		const uint32_t used = g_commandBuffer[2];
		if (used + kQuadPayload + 8 > capacity)
		{
			++g_stats.full;
			return;
		}
		hat.constA[3] = NewToken();
		uint32_t* out = reinterpret_cast<uint32_t*>(base + used);
		out[0] = kCmdSpriteQuad;
		out[1] = kQuadPayload + 8;
		memcpy(out + 2, &hat, sizeof(hat));
		g_commandBuffer[2] = used + kQuadPayload + 8;
		++g_stats.emitted;
		g_slots[slot].lastFrame = g_frame;
		g_lastHatOffset = used;

		if (!g_stats.loggedEmit[slot])
		{
			g_stats.loggedEmit[slot] = true;
			LOG(1, "[HatRenderer] slot %d hat command: sprite %s depth %.6f queue %u blend %u flags 0x%X->0x%X effect %d colour %08X "
				"add %08X, template uv %.4f,%.4f %.4f,%.4f %.4f,%.4f %.4f,%.4f pos %.1f,%.1f %.1f,%.1f, corners (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f), bitmap %dx%d at %d,%d, offset %.1f,%.1f\n",
				slot, g_slots[slot].sprite.c_str(), front.depth, front.queue, front.blend, front.flags, hat.flags,
				front.effect, front.colour0, front.addColour, front.uv[0], front.uv[1], front.uv[2], front.uv[3], front.uv[4], front.uv[5],
				front.uv[6], front.uv[7], front.pos[0], front.pos[1], front.pos[6], front.pos[7], hat.pos[0], hat.pos[1], hat.pos[2], hat.pos[3], hat.pos[4],
				hat.pos[5], hat.pos[6], hat.pos[7], b.w, b.h, b.x0, b.y0, ox, oy);
		}
	}

	// After the entity's main Entity_BuildDrawList: its chunk commands are [from, to) in the command
	// buffer. Appends the hat's command after them, moved by the sprite offset (ox, oy).
	void EmitHat(int slot, const CharData* e, uint32_t from, uint32_t to, float ox, float oy)
	{
		const uint8_t* base = reinterpret_cast<const uint8_t*>(g_commandBuffer[0]);
		if (!base || to > g_commandBuffer[1] || from > to)
			return;
		const QuadCommand* front = FrontQuad(base, from, to);
		if (!front)
		{
			++g_stats.noTemplate;
			return;
		}
		if (!PrepareHat(slot, e))
			return;
		AppendHat(slot, *front, EntityAffine(g_entityMatrix), ox, oy);
	}

	// ---- hat.trace: where the game draws a sprite vs where the editor puts it --------------------

	bool g_ignoreOffset = false;   // hat.nooffset 1: the hat as it was before the sprite offset fix
	int g_traceFrames = 0;
#ifdef BBCF_DEV_TOOLS
	// hat.trace N: for the next N frames, logs every hat wearer's sprite offset (MeasureOffset): how
	// far the game drew the sprite from where the editor shows it, which is how far off the hat
	// would be without the correction. The summary lists every sprite more than 2 px off.
	unsigned g_traceSamples = 0, g_traceOver = 0, g_traceUnknown = 0;
	std::map<std::string, float> g_traceWorst;   // sprite -> largest |offset|, px
	std::map<std::string, int> g_traceUnknownSprites;
	std::map<const void*, std::string> g_traceOthers;  // other entities: last sprite logged
	std::map<const void*, std::string> g_traceLast;    // wearers: last sprite logged

	void TraceWearer(int slot, const CharData* e, const Measure& m, const int* record)
	{
		char name[33];
		std::string tag;
		if (!SpriteOf(e, name, tag))
			return;
		if (!m.known)
		{
			++g_traceUnknown;
			++g_traceUnknownSprites[name];
			LOG(1, "[HatTrace] f%u slot %d %s: offset unknown (%d commands, jonbin chunk (%.1f,%.1f)-(%.1f,%.1f))\n", g_frame, slot, name,
				m.commands, m.expected[0], m.expected[1], m.expected[2], m.expected[3]);
			return;
		}
		const float worst = (std::max)(fabsf(m.x), fabsf(m.y));
		++g_traceSamples;
		float& w = g_traceWorst[name];
		w = (std::max)(w, worst);
		if (worst > 2.0f)
			++g_traceOver;
		// The record (Entity_BuildDrawList's first argument), in full on the first frame of a sprite.
		std::string& last = g_traceLast[e];
		std::string rec;
		if (last != name && record)
		{
			char buf[16];
			for (int i = 0; i < 27; ++i)
			{
				sprintf_s(buf, " %d", record[i]);
				rec += buf;
			}
		}
		last = name;
		LOG(1, "[HatTrace] f%u slot %d %s%s: offset %.1f,%.1f (chunk drawn (%.1f,%.1f)-(%.1f,%.1f), jonbin (%.1f,%.1f)-(%.1f,%.1f)); pos %d +274 %d +2F4 %d%s%s\n",
			g_frame, slot, name, worst > 2.0f ? " OFF" : "", m.x, m.y, m.live[0], m.live[1], m.live[2], m.live[3], m.expected[0], m.expected[1],
			m.expected[2], m.expected[3], e->position_x_dupe, e->offsetX_1, e->offsetX_2, rec.empty() ? "" : "; record", rec.c_str());
	}

	void TraceOther(const CharData* e)
	{
		char name[33] = {};
		memcpy(name, e->currentSprite, 32);
		std::string& last = g_traceOthers[e];
		if (last == name)
			return;
		last = name;
		const void* owner = e->ownerEntity;
		const int ownerPlayer = owner == (void*)g_gameVals.pEntityList[0] ? 1 : owner == (void*)g_gameVals.pEntityList[1] ? 2 : 0;
		LOG(1, "[HatTrace] f%u entity %p sprite \"%s\" action \"%.20s\" owner P%d\n", g_frame, (const void*)e, name, e->currentAction, ownerPlayer);
	}
#endif

	// ---- the patched calls ----------------------------------------------------------------------

	// A spawned entity wears a hat when a fighter owns it and it draws one of that fighter's own
	// sprites (same character tag) with a placement.
	bool SpawnedWearer(const CharData* e)
	{
		const CharData* owner = e->ownerEntity;
		if (!owner || owner == e || (owner != (const CharData*)g_gameVals.pEntityList[0] && owner != (const CharData*)g_gameVals.pEntityList[1]))
			return false;
		char name[33], ownerName[33];
		std::string tag, ownerTag;
		Hat::Placement p;
		if (!SpriteOf(e, name, tag) || !SpriteOf(owner, ownerName, ownerTag) || tag != ownerTag)
			return false;
		return PlacementForSprite(tag, name, &p);
	}

	// Replaces "call Entity_BuildDrawList" for the entity's main draw: thiscall(entity, 6 args),
	// ret 18h, as __fastcall (ecx = entity, edx unused, 6 stack args, callee pops 24).
	void __fastcall BuildDrawListMain(void* entity, void* /*edx*/, int a1, int a2, int a3, int a4, int a5, int a6)
	{
		int player = -1;
		bool spawned = false;
		const CharData* e = static_cast<const CharData*>(entity);
		if (Wanted() && g_gameVals.pEntityList && e && isInMatch())
		{
			if (entity == (void*)g_gameVals.pEntityList[0]) player = 0;
			else if (entity == (void*)g_gameVals.pEntityList[1]) player = 1;
			else if (g_enabled || g_traceFrames > 0)
				spawned = SpawnedWearer(e);
#ifdef BBCF_DEV_TOOLS
			if (player < 0 && !spawned && g_traceFrames > 0)
				TraceOther(e);
#endif
		}
		if (player < 0 && !spawned)
		{
			g_buildDrawList(entity, a1, a2, a3, a4, a5, a6);
			return;
		}
		if (!g_stats.buildThread)
			g_stats.buildThread = GetCurrentThreadId();
		const uint32_t from = g_commandBuffer[2];
		g_capture = true;
		g_haveMatrix = false;
		g_buildDrawList(entity, a1, a2, a3, a4, a5, a6);
		g_capture = false;
		if (!g_haveMatrix)
			return;
		const uint32_t to = g_commandBuffer[2];
		// Measured only for a sprite with a hat (or while tracing): a fighter nobody placed hats for
		// costs nothing more.
		char name[33];
		std::string tag;
		Hat::Placement p;
		const bool wears = spawned || PlacementFor(e, name, tag, &p);
		const Measure m = (wears || g_traceFrames > 0) ? MeasureOffset(e, from, to) : Measure();
		if (player >= 0)
			g_offset[player] = Offset{ m.known, m.x, m.y, g_frame };
		const int slot = g_enabled ? SlotFor(entity, player) : player;
#ifdef BBCF_DEV_TOOLS
		if (g_traceFrames > 0)
			TraceWearer(slot, e, m, reinterpret_cast<const int*>(a1));
#endif
		if (!g_enabled || !wears)
			return;
		if (slot < 0)
		{
			++g_stats.noSlot;
			return;
		}
		// Unmeasured (a chunk turned, a sprite with no shipped rectangle): the offset the record
		// carries, which is what the game moves the chunks by (record +0x14/+0x18, px).
		const int* record = reinterpret_cast<const int*>(a1);
		float ox = m.known ? m.x : (record ? (float)record[5] : 0.0f);
		float oy = m.known ? m.y : (record ? (float)record[6] : 0.0f);
		if (g_ignoreOffset)
			ox = oy = 0.0f;
		EmitHat(slot, e, from, to, ox, oy);
	}

	// Replaces the final D3DXMatrixMultiply of the entity matrix (stdcall, 3 args).
	D3DXMATRIX* WINAPI EntityMatrixMultiply(D3DXMATRIX* out, const D3DXMATRIX* a, const D3DXMATRIX* b)
	{
		D3DXMATRIX* r = g_matrixMultiply(out, a, b);
		if (g_capture && out)
		{
			g_entityMatrix = *out;
			g_haveMatrix = true;
		}
		return r;
	}

	// Makes the slot's texture match its bitmap (render thread). False = nothing to draw with.
	bool UpdateTexture(IDirect3DDevice9Ex* device, Slot& s)
	{
		std::lock_guard<std::mutex> lock(g_bitmapLock);
		if (s.texture && s.texGeneration == s.generation)
			return true;
		const Hat::Bitmap& b = s.bitmap;
		if (b.w <= 0 || b.h <= 0 || !device)
			return false;
		if (s.texture && (s.texW != b.w || s.texH != b.h))
		{
			s.texture->Release();
			s.texture = nullptr;
		}
		if (!s.texture)
		{
			if (FAILED(device->CreateTexture(b.w, b.h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s.texture, nullptr)))
			{
				s.texture = nullptr;
				return false;
			}
			s.texW = b.w;
			s.texH = b.h;
		}
		D3DLOCKED_RECT rect;
		if (FAILED(s.texture->LockRect(0, &rect, nullptr, D3DLOCK_DISCARD)))
			return false;
		for (int j = 0; j < b.h; ++j)
		{
			uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(rect.pBits) + (size_t)j * rect.Pitch);
			for (int i = 0; i < b.w; ++i)
			{
				const uint32_t c = b.px[(size_t)j * b.w + i];   // ImU32: R low byte
				row[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16) | ((c >> 16) & 0xFFu);   // -> ARGB
			}
		}
		s.texture->UnlockRect(0);
		s.texGeneration = s.generation;
		return true;
	}

	// ---- a late-attached device -------------------------------------------------------------------
	// On a start where the late attach adopted the game's device (hooks_detours.cpp, LateAttach), the
	// game calls d3d9 on its own device, never through Direct3DDevice9ExWrapper: the wrapper's
	// SetTexture and Draw*Primitive, where the hat texture is swapped in, never see the hat's draw. The
	// item was then drawn as the game set it up, the fighter's palette-index atlas page with no palette
	// over the hat's rectangle: the dark translucent squares in ranked (Kam, 12-29 and 12-30; every boot
	// that lost the start-up race and fell back to the late attach). While the hat's item is drawn, the
	// SetTexture and Draw*Primitive entries of the game device's function table point at functions that
	// do what the wrapper's do, then get their own values back: same thread, one item.
	// The entries are changed in place, not by pointing the device at a copied table: d3d9's device
	// class calls virtual functions of its own past the 134 COM methods through the same table
	// (CD3DBase::SetStreamSource_FP calls entry 157), so a copy of unknown length is not safe (it
	// called a null entry on 12-30).
	constexpr int kSlotSetTexture = 65, kSlotDrawPrimitive = 81, kSlotDrawIndexedPrimitive = 82;
	typedef HRESULT(__stdcall* SetTexture_t)(IDirect3DDevice9Ex*, DWORD, IDirect3DBaseTexture9*);
	void** g_swapEntries = nullptr;   // the device's table while ours are in
	void* g_swapOwn[3] = {};          // its own SetTexture, DrawPrimitive, DrawIndexedPrimitive
	bool g_lateSwap = true;           // hat.lateswap 0: without it, as before the fix (developer builds)

	void HatSlotsIn(void** table);
	void HatSlotsOut(void** table)
	{
		table[kSlotSetTexture] = g_swapOwn[0];
		table[kSlotDrawPrimitive] = g_swapOwn[1];
		table[kSlotDrawIndexedPrimitive] = g_swapOwn[2];
	}

	HRESULT __stdcall SwappedSetTexture(IDirect3DDevice9Ex* device, DWORD stage, IDirect3DBaseTexture9* texture)
	{
		OnSetTexture(stage, texture);
		return reinterpret_cast<SetTexture_t>(g_swapOwn[0])(device, stage, texture);
	}

	// The hat's draw itself: the device's own entries go back in for it, so the texture swap and the
	// draw (WithHatTexture) call d3d9 as usual, then ours return for the rest of the item.
	HRESULT __stdcall SwappedDrawPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, UINT startVertex, UINT primCount)
	{
		HatSlotsOut(g_swapEntries);
		const HRESULT hr = DrawPrimitive(device, type, startVertex, primCount);
		HatSlotsIn(g_swapEntries);
		return hr;
	}

	HRESULT __stdcall SwappedDrawIndexedPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex,
		UINT numVertices, UINT startIndex, UINT primCount)
	{
		HatSlotsOut(g_swapEntries);
		const HRESULT hr = DrawIndexedPrimitive(device, type, baseVertex, minIndex, numVertices, startIndex, primCount);
		HatSlotsIn(g_swapEntries);
		return hr;
	}

	void HatSlotsIn(void** table)
	{
		table[kSlotSetTexture] = reinterpret_cast<void*>(&SwappedSetTexture);
		table[kSlotDrawPrimitive] = reinterpret_cast<void*>(&SwappedDrawPrimitive);
		table[kSlotDrawIndexedPrimitive] = reinterpret_cast<void*>(&SwappedDrawIndexedPrimitive);
	}

	// For one RenderItem_Draw: our entries in on a late-attached device, nothing on a normal start.
	struct LateDeviceSwap
	{
		void** table = nullptr;
		DWORD protect = 0;
		bool reprotect = false;
		LateDeviceSwap()
		{
			IDirect3DDevice9Ex* device = g_lateSwap ? LateAttachedGameDevice() : nullptr;
			if (!device)
				return;
			void** t = *reinterpret_cast<void***>(device);
			// d3d9 keeps this table in writable memory on the machines seen; anywhere else it is made
			// writable for the item and set back after.
			MEMORY_BASIC_INFORMATION mbi = {};
			if (!VirtualQuery(&t[kSlotSetTexture], &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
				return;
			const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
			if (!(mbi.Protect & writable))
			{
				if (!VirtualProtect(&t[kSlotSetTexture], (kSlotDrawIndexedPrimitive - kSlotSetTexture + 1) * sizeof(void*), PAGE_READWRITE, &protect))
					return;
				reprotect = true;
			}
			table = t;
			g_swapEntries = t;
			g_swapOwn[0] = t[kSlotSetTexture];
			g_swapOwn[1] = t[kSlotDrawPrimitive];
			g_swapOwn[2] = t[kSlotDrawIndexedPrimitive];
			HatSlotsIn(t);
			static bool s_logged = false;
			if (!s_logged)
			{
				s_logged = true;
				LOG(1, "[HatRenderer] the game's device came through the late attach: the hat's draw goes through its function table (%s memory)\n",
					reprotect ? "read-only" : "writable");
			}
		}
		~LateDeviceSwap()
		{
			if (!table)
				return;
			HatSlotsOut(table);
			if (reprotect)
			{
				DWORD ignored = 0;
				VirtualProtect(&table[kSlotSetTexture], (kSlotDrawIndexedPrimitive - kSlotSetTexture + 1) * sizeof(void*), protect, &ignored);
			}
		}
		LateDeviceSwap(const LateDeviceSwap&) = delete;
		LateDeviceSwap& operator=(const LateDeviceSwap&) = delete;
	};

	// Replaces "call RenderItem_Draw" in the render list loop: thiscall(renderer, item), ret 4.
	int g_scanItems = 0;   // hat.itemscan: log the items of the next frames
	void __fastcall RenderItemDrawHook(void* renderer, void* /*edx*/, void* item)
	{
#ifdef BBCF_DEV_TOOLS
		if (g_scanItems > 0)
		{
			const uint8_t* it = static_cast<const uint8_t*>(item);
			--g_scanItems;
			if (g_scanItems % 20 == 19)
			{
				const uint32_t* c = reinterpret_cast<const uint32_t*>(reinterpret_cast<uint8_t*>(g_commandBuffer[0]) + g_lastHatOffset);
				LOG(1, "[HatRenderer] buffer used %u read %u cap %u; at hat offset %u: type %X size %u mark %08X next type %X\n", g_commandBuffer[2],
					g_commandBuffer[3], g_commandBuffer[1], g_lastHatOffset, c[0], c[1], c[2 + 0x6C / 4], c[c[1] / 4]);
			}
			LOG(1, "[HatRenderer] item %p kind %u flags10 %08X depth %.6f eff %u blend %u c2e4 %08X %08X %08X %08X\n", item,
				*(const uint32_t*)(it + 0xC), *(const uint32_t*)(it + 0x10), *(const float*)(it + 0x18), *(const uint32_t*)(it + 0x26C),
				*(const uint32_t*)(it + 0x320), *(const uint32_t*)(it + 0x2E4), *(const uint32_t*)(it + 0x2E8), *(const uint32_t*)(it + 0x2EC),
				*(const uint32_t*)(it + 0x2F0));
		}
#endif
		uint8_t* it = static_cast<uint8_t*>(item);
		uint32_t* mark = reinterpret_cast<uint32_t*>(it + kItemConstA);
		if (*reinterpret_cast<const uint32_t*>(it + kItemKind) != 0 || mark[0] != kMarkA || mark[1] != kMarkB)
		{
			g_renderItemDraw(renderer, item);
			return;
		}
		// Draw items are pooled and handlers fill only the fields they use: most non-sprite
		// commands (HUD panels, text, menus) never write constA, so a pooled item that once held a
		// hat still shows the marker when one of them reuses it. The marker alone proves nothing;
		// the hat is the item the sprite-quad handler just filled from a hat command not drawn yet.
		const uint32_t saved[4] = { mark[0], mark[1], mark[2], mark[3] };
		float slotTag;
		memcpy(&slotTag, &saved[2], 4);
		const int slot = (slotTag >= 1.0f && slotTag <= (float)kSlots) ? (int)slotTag - 1 : 0;
		const uint32_t shape = *reinterpret_cast<const uint32_t*>(it + kItemShape);
		const bool genuine = shape == kShapeSpriteQuadPlain && TakeToken(saved[3]);
		// Cleared for good: the game draws the item with the constant every sprite has, and the
		// pooled item carries no marker into whatever reuses it next.
		mark[0] = mark[1] = mark[2] = mark[3] = 0;
		if (!genuine)
		{
			++g_stats.stale;
#ifdef BBCF_DEV_TOOLS
			if (g_audit.frames > 0)
				LOG(1, "[HatLeak] frame %u: stale marker on item %p shape %08X depth %.4f token %08X%s\n", g_frame, item, shape,
					*reinterpret_cast<const float*>(it + 0x18), saved[3], g_legacyMatch ? " (legacy: hat texture swapped in)" : " (drawn as is)");
#endif
			if (!g_legacyMatch)
			{
				g_renderItemDraw(renderer, item);
				return;
			}
		}
		if (!g_stats.drawThread)
		{
			g_stats.drawThread = GetCurrentThreadId();
			LOG(1, "[HatRenderer] threads: build %lu, draw %lu\n", g_stats.buildThread, g_stats.drawThread);
		}
		// No texture = no hat this frame (drawing the item would show the fighter's atlas page).
		if (UpdateTexture(g_interfaces.pD3D9ExWrapper, g_slots[slot]))
		{
			g_drawSlot = slot;
			g_textureStage = -1;
			g_drawItem = item;
			g_drawGenuine = genuine;
			g_drawReturn = _ReturnAddress();
			g_intercepting = true;
			{
				LateDeviceSwap swap;
				g_renderItemDraw(renderer, item);
			}
			g_intercepting = false;
			g_drawSlot = -1;
			g_drawItem = nullptr;
		}
		if (g_legacyMatch)
			memcpy(mark, saved, sizeof(saved));   // what 60683dc did: the marker outlives the draw
	}

	bool PatchCall(const char* label, uintptr_t siteVa, uintptr_t targetVa, void* replacement, void** original)
	{
		uint8_t* site = reinterpret_cast<uint8_t*>(Rebase(siteVa));
		const uintptr_t target = Rebase(targetVa);
		bool ok = false;
		__try
		{
			ok = site[0] == 0xE8 && reinterpret_cast<uintptr_t>(site) + 5 + *reinterpret_cast<int32_t*>(site + 1) == target;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
		if (!ok)
		{
			LOG(1, "[HatRenderer] %s: call site 0x%08X is not \"call 0x%08X\"; not installed\n", label, (unsigned)siteVa, (unsigned)targetVa);
			return false;
		}
		*original = reinterpret_cast<void*>(target);
		const int32_t rel = (int32_t)(reinterpret_cast<uintptr_t>(replacement) - (reinterpret_cast<uintptr_t>(site) + 5));
		DWORD old = 0;
		if (!VirtualProtect(site + 1, 4, PAGE_EXECUTE_READWRITE, &old))
			return false;
		memcpy(site + 1, &rel, 4);
		VirtualProtect(site + 1, 4, old, &old);
		FlushInstructionCache(GetCurrentProcess(), site, 5);
		return true;
	}

	// ---- character select ----------------------------------------------------------------------

	// The character select shows each player's pick in the colour phase as the game's own idle
	// sprite (char_select_dot.pac: the same <tag>000_NN HIPs the fighter is drawn from), one
	// palettised sprite-quad command per player: its UVs are the frame's first jonbin chunk (source
	// rectangle from the canvas origin, in the image's 1024 x 1024 texture), the left one mirrored.
	// The image index counts every character's idle frames in CharIndex order (char_select_dot.pac
	// palimg.pac: Ragna's 7 are 0..6, ..., Kokonoe's 16 start at 288), so index - first = frame; the
	// quad's UV size must match that frame's chunk or nothing is drawn. It is recorded by the
	// character select's own drawing, not Entity_BuildDrawList, so it gets its hat here, at
	// BeginScene: every command of the frame is recorded and none drawn yet. Same command copy,
	// marker, token and texture swap as the fighters' hats.
	constexpr uintptr_t kCssObject = 0x0123EF70;   // the character select (Menus.md); +0xA0C + p*4 = panel p's character
	constexpr float kCssTextureSize = 1024.0f;
	constexpr float kCssMiddleX = 640.0f;          // its quads are laid out on a 1280 x 720 screen
	// Character tags in CharIndex order, what the panels' ids map to, and the image index of each
	// one's first idle frame in the character select's palimg.pac (the frame counts before it summed;
	// -1 = not worked out: no hat on its picture).
	struct CssCharacter { const char* tag; int firstFrame; };
	const CssCharacter kCssCharacters[] = { { "rg", 0 }, { "jn", -1 }, { "no", -1 }, { "rc", -1 }, { "tk", -1 }, { "tg", -1 },
		{ "lc", -1 }, { "ar", -1 }, { "bn", -1 }, { "ca", -1 }, { "ha", -1 }, { "ny", -1 }, { "tb", -1 }, { "hz", -1 }, { "mu", -1 },
		{ "mk", -1 }, { "vh", -1 }, { "pt", -1 }, { "rl", -1 }, { "iz", -1 }, { "am", -1 }, { "bl", -1 }, { "az", -1 }, { "kg", -1 },
		{ "kk", 288 } };

	void CharacterSelectHats()
	{
		if (!g_enabled || !Wanted() || !g_gameVals.pGameState || *g_gameVals.pGameState != GameState_CharacterSelectionScreen)
			return;
		const uint8_t* base = reinterpret_cast<const uint8_t*>(g_commandBuffer[0]);
		const uint32_t used = g_commandBuffer[2];
		if (!base || used > g_commandBuffer[1] || g_commandBuffer[3] != 0)
			return;   // nothing recorded, or already being played back
		const uint8_t* css = reinterpret_cast<const uint8_t*>(Rebase(kCssObject));
		bool done[2] = {};
		for (uint32_t at = 0; at + 8 <= used;)
		{
			const uint32_t* header = reinterpret_cast<const uint32_t*>(base + at);
			const uint32_t size = header[1];
			if (size < 8 || at + size > used)
				break;
			at += size;
			if (header[0] != kCmdSpriteQuad || size != kQuadPayload + 8)
				continue;
			const QuadCommand q = *reinterpret_cast<const QuadCommand*>(header + 2);
			if (!(q.flags & 1))
				continue;   // the pictures are the only palettised quads on this screen
			const float du = q.uv[2] - q.uv[0], dv = q.uv[5] - q.uv[1];   // TL -> TR in u, TL -> BL in v
			if (fabsf(du) < 1e-6f || fabsf(dv) < 1e-6f)
				continue;
			const int panel = (q.pos[0] + q.pos[2]) * 0.5f < kCssMiddleX ? 0 : 1;
			if (done[panel])
				continue;
			const int character = *reinterpret_cast<const int32_t*>(css + 0xA0C + panel * 4);
			if (character < 0 || character >= (int)(sizeof(kCssCharacters) / sizeof(kCssCharacters[0])) || kCssCharacters[character].firstFrame < 0)
				continue;
			const std::string tag = kCssCharacters[character].tag;
			const int frame = (int)(q.textureIndex & 0xFFFF) - kCssCharacters[character].firstFrame;
			if (frame < 0 || frame > 99)
				continue;
			char name[33];
			sprintf_s(name, "%s000_%02d", tag.c_str(), frame);
			Hat::Placement p;
			float originX, originY, sourceW, sourceH;
			if (!PlacementForSprite(tag, name, &p) || !HatPlacements::CanvasOrigin(tag, name, &originX, &originY, &sourceW, &sourceH))
				continue;
			// The quad must show exactly that frame's chunk, from the canvas origin.
			if (fabsf(q.uv[0]) * kCssTextureSize > 0.5f || fabsf(q.uv[1]) * kCssTextureSize > 0.5f ||
				fabsf(fabsf(du) * kCssTextureSize - sourceW) > 1.5f || fabsf(fabsf(dv) * kCssTextureSize - sourceH) > 1.5f)
			{
				if (!g_stats.loggedCssMismatch)
				{
					g_stats.loggedCssMismatch = true;
					LOG(1, "[HatRenderer] character select: image %u is not %s as expected (uv %.4f x %.4f, chunk %.0f x %.0f); no hat on it\n",
						q.textureIndex & 0xFFFF, name, du, dv, sourceW, sourceH);
				}
				continue;
			}
			const int slot = kCssSlot + panel;
			if (!PrepareSlot(slot, name, p))
				continue;
			done[panel] = true;
			// Sprite space -> canvas (minus the canvas origin) -> texture (u, -v) -> the quad's corners.
			Affine to;
			to.a = (q.pos[2] - q.pos[0]) / (du * kCssTextureSize);
			to.d = (q.pos[5] - q.pos[1]) / (-dv * kCssTextureSize);
			to.tx = q.pos[0] + (-originX - q.uv[0] * kCssTextureSize) * to.a;
			to.ty = q.pos[1] + (-originY + q.uv[1] * kCssTextureSize) * to.d;
			AppendHat(slot, q, to, 0.0f, 0.0f);
		}
	}

#ifdef BBCF_DEV_TOOLS
	// hat.cssdump N: at the next N BeginScene calls, logs the command buffer and every sprite quad
	// in it (finding the character select's picture of the fighters).
	int g_cssDump = 0;

	void DumpCommands()
	{
		const uint8_t* base = reinterpret_cast<const uint8_t*>(g_commandBuffer[0]);
		const uint32_t used = g_commandBuffer[2];
		LOG(1, "[HatCss] f%u BeginScene: buffer base %p cap %u used %u read %u, gameState %d\n", g_frame, base, g_commandBuffer[1], used,
			g_commandBuffer[3], g_gameVals.pGameState ? *g_gameVals.pGameState : -1);
		unsigned others = 0;
		for (uint32_t at = 0; base && at + 8 <= used;)
		{
			const uint32_t* header = reinterpret_cast<const uint32_t*>(base + at);
			const uint32_t size = header[1];
			if (size < 8 || at + size > used)
				break;
			if (header[0] == kCmdSpriteQuad && size == kQuadPayload + 8)
			{
				const QuadCommand* q = reinterpret_cast<const QuadCommand*>(header + 2);
				LOG(1, "[HatCss]   @%u tex %08X #%u pal %08X #%u eff %d q %u depth %.5f col %08X blend %u flags %X pos (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) (%.1f,%.1f) uv (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f)\n",
					at, q->texturePack, q->textureIndex & 0xFFFF, q->palettePack, q->paletteIndex, q->effect, q->queue, q->depth, q->colour0, q->blend,
					q->flags, q->pos[0], q->pos[1], q->pos[2], q->pos[3], q->pos[4], q->pos[5], q->pos[6], q->pos[7], q->uv[0], q->uv[1], q->uv[2],
					q->uv[3], q->uv[4], q->uv[5], q->uv[6], q->uv[7]);
			}
			else
				++others;
			at += size;
		}
		LOG(1, "[HatCss]   %u other commands\n", others);
	}
#endif

#ifdef BBCF_DEV_TOOLS
	void RegisterCommands()
	{
		if (!TestLink::TestCopy())
			return;
		// "hat.pipeline 0|1": the game's sprite pass (1) or the old overlay (0).
		TestLink::RegisterCommand("hat.pipeline", [](const std::string& a) {
			g_enabled = a != "0";
			LOG(1, "[HatRenderer] pipeline %s\n", g_enabled ? "on" : "off (overlay)");
		});
		TestLink::RegisterCommand("hat.leaklog", [](const std::string& a) {
			g_audit = Audit{ 0, 0, g_stats.emitted, g_stats.stale };
			g_audit.length = g_audit.frames = a.empty() ? 600 : (unsigned)atoi(a.c_str());
			g_auditing = g_audit.frames > 0;
			LOG(1, "[HatLeak] window of %u frames from frame %u (%s matching)\n", g_audit.frames, g_frame, g_legacyMatch ? "legacy" : "strict");
		});
		TestLink::RegisterCommand("hat.leakshots", [](const std::string& a) {
			char dir[260] = {};
			if (sscanf_s(a.c_str(), "%d %259s", &g_leakShots, dir, (unsigned)sizeof(dir)) == 2)
				g_leakShotDir = dir;
		});
		TestLink::RegisterCommand("hat.legacymatch", [](const std::string& a) {
			g_legacyMatch = a == "1";
			LOG(1, "[HatRenderer] matching: %s\n", g_legacyMatch ? "legacy (60683dc)" : "strict");
		});
		TestLink::RegisterCommand("hat.trace", [](const std::string& a) {
			g_traceFrames = a.empty() ? 600 : atoi(a.c_str());
			g_traceSamples = g_traceOver = g_traceUnknown = 0;
			g_traceWorst.clear();
			g_traceUnknownSprites.clear();
			g_traceOthers.clear();
			g_traceLast.clear();
			LOG(1, "[HatTrace] tracing %d frames\n", g_traceFrames);
		});
		// "hat.lateswap 0|1": on a late-attached device, the hat's draw through the device's table (1)
		// or as before the fix (0: the black squares).
		TestLink::RegisterCommand("hat.lateswap", [](const std::string& a) {
			g_lateSwap = a != "0";
			LOG(1, "[HatRenderer] late-attach table swap %s\n", g_lateSwap ? "on" : "off");
		});
		TestLink::RegisterCommand("hat.nooffset", [](const std::string& a) { g_ignoreOffset = a == "1"; });
		TestLink::RegisterCommand("hat.itemscan", [](const std::string& a) { g_scanItems = a.empty() ? 60 : atoi(a.c_str()); });
		TestLink::RegisterCommand("hat.cssdump", [](const std::string& a) { g_cssDump = a.empty() ? 1 : atoi(a.c_str()); });
		// "hat.setting 0|1": the Hats on characters setting, for this session.
		TestLink::RegisterCommand("hat.setting", [](const std::string& a) {
			Settings::settingsIni.seasonalHats = a != "0";
			LOG(1, "[HatRenderer] Hats on characters: %s\n", Settings::settingsIni.seasonalHats ? "on" : "off");
		});
		// "hat.states <1|2>": logs that fighter's script state names (what hat.act takes) and what
		// it is doing now, for picking test moves.
		TestLink::RegisterCommand("hat.states", [](const std::string& a) {
			const int side = atoi(a.c_str());
			if ((side != 1 && side != 2) || !g_gameVals.pEntityList)
				return;
			std::string names;
			// A throwaway parse: its states are freed here, nothing keeps them.
			std::vector<scrState*> states = parse_scr_guarded(GetBbcfBaseAdress(), side);
			for (scrState* st : states)
				if (st && st->name.compare(0, 3, "Cmn") != 0 && st->name.compare(0, 3, "Nml") != 0)
					names += st->name + " ";
			for (scrState* st : states)
				delete st;
			const CharData* e = (const CharData*)g_gameVals.pEntityList[side - 1];
			LOG(1, "[HatRenderer] P%d now %.20s; states: %s\n", side, e ? e->currentAction : "", names.c_str());
		});
		TestLink::RegisterCommand("hat.pipestats", [](const std::string&) {
			LOG(1, "[HatRenderer] emitted %u, drawn %u, no template %u, buffer full %u, stale markers %u, texture stage %d\n", g_stats.emitted,
				g_stats.drawn, g_stats.noTemplate, g_stats.full, g_stats.stale, g_stats.lastStage);
		});
	}
#endif
}

void InstallGamePatches()
{
	g_commandBuffer = reinterpret_cast<uint32_t*>(Rebase(kCommandBuffer));
	// Nothing branches into any of the three call instructions (checked against every direct
	// branch and every pointer-sized constant in the exe), and each is replaced whole.
	void* build = nullptr;
	void* matrix = nullptr;
	void* draw = nullptr;
	// The matrix and draw patches only do something while a build/draw of a hat is under way,
	// so they go in first; the build patch is what starts it.
	if (!PatchCall("matrix", kMatrixCallSite, kMatrixMultiply, (void*)&EntityMatrixMultiply, &matrix))
		return;
	g_matrixMultiply = (MatrixMultiply_t)matrix;
	if (!PatchCall("draw", kDrawCallSite, kRenderItemDraw, (void*)&RenderItemDrawHook, &draw))
		return;
	g_renderItemDraw = (RenderItemDraw_t)draw;
	g_buildDrawList = (BuildDrawList_t)Rebase(kBuildDrawList);
	if (!PatchCall("build", kBuildCallSite, kBuildDrawList, (void*)&BuildDrawListMain, &build))
		return;
	g_installed = true;
#ifdef BBCF_DEV_TOOLS
	RegisterCommands();
#endif
	LOG(1, "[HatRenderer] installed: hats drawn by the game's sprite pass\n");
}

void SetEditorPreview(bool preview) { g_editorPreview = preview; }
bool Drawing() { return g_installed && g_enabled && Wanted(); }
bool& PipelineEnabled() { return g_enabled; }

bool SpriteOffset(int player, float* x, float* y)
{
	if (player < 0 || player > 1 || !g_offset[player].known || g_frame - g_offset[player].frame > 2)
		return false;
	*x = g_offset[player].x;
	*y = g_offset[player].y;
	return true;
}

void OnBeginScene()
{
	if (!g_installed)
		return;
#ifdef BBCF_DEV_TOOLS
	if (g_cssDump > 0)
	{
		--g_cssDump;
		DumpCommands();
	}
#endif
	CharacterSelectHats();
}

void OnSetTexture(DWORD stage, IDirect3DBaseTexture9* texture)
{
	if (texture && g_textureStage < 0)
		g_textureStage = (int)stage;
}

namespace
{
	template <class Draw>
	HRESULT WithHatTexture(IDirect3DDevice9Ex* device, UINT primCount, Draw draw)
	{
		Slot& s = g_slots[g_drawSlot >= 0 && g_drawSlot < kSlots ? g_drawSlot : 0];
		const DWORD stage = g_textureStage >= 0 ? (DWORD)g_textureStage : 0;
		IDirect3DBaseTexture9* previous = nullptr;
		device->GetTexture(stage, &previous);
		device->SetTexture(stage, s.texture);
		const HRESULT hr = draw();
		device->SetTexture(stage, previous);
#ifdef BBCF_DEV_TOOLS
		if (g_auditing)
		{
			IDirect3DBaseTexture9* now = nullptr;
			device->GetTexture(stage, &now);
			if (now != previous)
				++g_audit.restoreFails;
			if (now)
				now->Release();
			++g_audit.hatDraws;
			++(g_drawGenuine ? g_audit.genuineDraws : g_audit.leakDraws);
			if (!g_drawGenuine && g_leakShots > 0 && g_leakShotFrame != g_frame)
			{
				--g_leakShots;
				g_leakShotFrame = g_frame;
				TestUi::Shot((g_leakShotDir + "\\leak_frame" + std::to_string(g_frame) + ".bmp").c_str());
			}
			const uint8_t* it = static_cast<const uint8_t*>(g_drawItem);
			LOG(1, "[HatLeak] frame %u: %s draw, item %p shape %08X depth %.4f blend %u, %u prims, stage %lu hat %p (was %p), from %p\n",
				g_frame, g_drawGenuine ? "hat" : "LEAK", g_drawItem, it ? *(const uint32_t*)(it + kItemShape) : 0,
				it ? *(const float*)(it + 0x18) : 0.0f, it ? *(const uint32_t*)(it + 0x320) : 0, primCount, stage, s.texture, previous,
				g_drawReturn);
		}
#else
		(void)primCount;
#endif
		if (previous)
			previous->Release();
		++g_stats.drawn;
		if (g_stats.lastStage != g_textureStage)
		{
			LOG(1, "[HatRenderer] hat item drawn, sprite texture on stage %d%s\n", g_textureStage,
				g_textureStage < 0 ? " (no SetTexture in the item: stage 0)" : "");
			g_stats.lastStage = g_textureStage;
		}
		return hr;
	}
}

HRESULT DrawIndexedPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex,
	UINT numVertices, UINT startIndex, UINT primCount)
{
	return WithHatTexture(device, primCount, [&]() { return device->DrawIndexedPrimitive(type, baseVertex, minIndex, numVertices, startIndex, primCount); });
}

HRESULT DrawPrimitive(IDirect3DDevice9Ex* device, D3DPRIMITIVETYPE type, UINT startVertex, UINT primCount)
{
	return WithHatTexture(device, primCount, [&]() { return device->DrawPrimitive(type, startVertex, primCount); });
}

bool g_auditing = false;

void AuditDraw(IDirect3DDevice9Ex* device, UINT primCount)
{
#ifdef BBCF_DEV_TOOLS
	++g_audit.draws;
	for (DWORD stage = 0; stage < 8; ++stage)
	{
		IDirect3DBaseTexture9* t = nullptr;
		if (FAILED(device->GetTexture(stage, &t)) || !t)
			continue;
		bool hat = false;
		for (const Slot& s : g_slots)
			hat = hat || (s.texture && t == s.texture);
		t->Release();
		if (hat)
		{
			++g_audit.strayDraws;
			LOG(1, "[HatLeak] frame %u: STRAY draw with the hat texture on stage %lu, %u prims, from %p\n", g_frame, stage, primCount,
				_ReturnAddress());
		}
	}
#else
	(void)device;
	(void)primCount;
#endif
}

void OnPresent()
{
	++g_frame;
#ifdef BBCF_DEV_TOOLS
	if (g_traceFrames > 0 && --g_traceFrames == 0)
	{
		std::string worst;
		for (const auto& w : g_traceWorst)
			if (w.second > 2.0f)
				worst += w.first + "=" + std::to_string((int)(w.second + 0.5f)) + " ";
		std::string unknown;
		for (const auto& u : g_traceUnknownSprites)
			unknown += u.first + "x" + std::to_string(u.second) + " ";
		LOG(1, "[HatTrace] summary: %u hat wearer draws measured, %u with the sprite more than 2 px from the editor's place; %u sprites; "
			"off (largest px): %s; not measured %u: %s\n", g_traceSamples, g_traceOver, (unsigned)g_traceWorst.size(), worst.empty() ? "none" : worst.c_str(),
			g_traceUnknown, unknown.empty() ? "none" : unknown.c_str());
	}
	if (!g_auditing || --g_audit.frames > 0)
		return;
	g_auditing = false;
	LOG(1, "[HatLeak] summary: %u frames to frame %u (%s matching), hats emitted %u, draws %u, hat-texture draws %u: genuine %u, "
		"LEAKED %u; stray draws %u, restore failures %u, stale markers %u\n", g_audit.length, g_frame,
		g_legacyMatch ? "legacy" : "strict", g_stats.emitted - g_audit.emitted, g_audit.draws, g_audit.hatDraws, g_audit.genuineDraws,
		g_audit.leakDraws, g_audit.strayDraws, g_audit.restoreFails, g_stats.stale - g_audit.stale);
#endif
}

void InvalidateDeviceObjects()
{
	std::lock_guard<std::mutex> lock(g_bitmapLock);
	for (Slot& s : g_slots)
	{
		if (s.texture)
			s.texture->Release();
		s.texture = nullptr;
		s.texGeneration = 0;
	}
}
}
