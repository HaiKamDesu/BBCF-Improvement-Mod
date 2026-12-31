#include "JukeboxCdComposer.h"

#include "Audio/CdArt.h"
#include "Audio/JukeboxLibrary.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicShare.h"
#include "Core/Localization.h"
#include "Core/NativeFileDialog.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/characters.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace JukeboxCdComposer
{
namespace
{
	using JukeboxLibrary::Cd;
	using CdArt::Layer;
	using CdArt::Design;
	using MusicCatalog::Parts::kW;
	using MusicCatalog::Parts::kH;

	const char* const kOwner = "jukebox_cd_composer";
	const char* const kExportOwner = "jukebox_cd_export";
	const float kPi = 3.14159265f;

	// ---- The draft -----------------------------------------------------------------------------
	std::string g_cd;                 // the CD being edited
	Design g_design;                  // the draft (full paths), saved only on Save
	Design g_saved;                   // what the CD shows now (to tell whether Save changes it)
	int g_sel = -1;                   // the selected layer (index, bottom first)
	bool g_openNow = false;
	unsigned int g_gen = 1;           // counts changes of the draft (for the preview)
	Design g_sent;                    // the draft as last sent to the preview

	// Undo: whole drafts. A change is one step once the mouse is let go (a drag is one step).
	struct Snapshot { Design d; int sel; };
	std::vector<Snapshot> g_undo, g_redo;
	Design g_committed;
	int g_committedSel = -1;
	const size_t kUndoMax = 200;

	// The canvas.
	float g_viewZoom = 0.0f;          // 0 = fit
	enum Op { Op_None, Op_Move, Op_Scale, Op_Rotate, Op_Skew };
	struct Drag
	{
		Op op = Op_None;
		int hx = 0, hy = 0;           // the handle (-1, 0, 1 each)
		CdArt::Transform start;
		ImVec2 from;                  // panel coordinates where it started
		int layer = -1;
	} g_drag;

	// The panels.
	char g_search[96] = "";           // Vanilla CD grid
	char g_pickSearch[96] = "";       // the game CD picker of a layer
	char g_rename[128] = "";
	int g_renaming = -1;
	int g_rowDrag = -1;               // a layer row being dragged to a new place
	int g_rowDrop = -1;               // where it would go (display slot)
	bool g_scrollToSel = false;       // the list shows the selected layer (picked on the canvas, added)
	// The editor's own cost per frame (dev builds' jukebox.composeperf).
	double g_frameMsSum = 0.0, g_frameMsMax = 0.0;
	int g_frameCount = 0;
	int g_imageFor = -1;              // the image dialog: -1 a new layer, else that layer's image
	bool g_openAdd = false, g_openCdPick = false;
	int g_cdPickFor = -1;             // the game CD picker: -1 a new layer, else that layer
	ImVec2 g_cdPickSize(0, 0);
	bool g_askSave = false, g_askGame = false;   // the confirmations, inside the editor

	// Asked from the CD's menu (the editor closed).
	std::string g_menuAskFor;
	bool g_menuAskOpen = false;

	// Exporting a picture.
	struct ExportJob
	{
		std::atomic<int> state{ 0 };  // 0 working, 1 saved, 2 failed
		std::string path;
	};
	std::shared_ptr<ExportJob> g_export;
	std::string g_exportFor;

	// Test commands (dev builds).
	bool g_testSave = false, g_testCancel = false;
	int g_testConfirm = 0;            // 1 yes, 2 no

	struct SolidPopup
	{
		SolidPopup()
		{
			ImVec4 c = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			c.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, c);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		}
		~SolidPopup() { ImGui::PopStyleVar(); ImGui::PopStyleColor(); }
	};

	// ---- Small pieces ----------------------------------------------------------------------
	void ToFloat(unsigned int c, float f[4])
	{
		f[0] = ((c >> 16) & 0xFF) / 255.0f; f[1] = ((c >> 8) & 0xFF) / 255.0f; f[2] = (c & 0xFF) / 255.0f; f[3] = (c >> 24) / 255.0f;
	}

	unsigned int FromFloat(const float f[4])
	{
		auto b = [](float v) { return (unsigned int)(std::min)(255.0f, (std::max)(0.0f, v * 255.0f + 0.5f)); };
		return (b(f[3]) << 24) | (b(f[0]) << 16) | (b(f[1]) << 8) | b(f[2]);
	}

	ImU32 ToU32(unsigned int argb, float alphaScale = 1.0f)
	{
		const unsigned int a = (unsigned int)((argb >> 24) * alphaScale);
		return IM_COL32((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF, a);
	}

	// A colour swatch that opens a picker. `alpha`: with an opacity bar.
	bool ColourButton(const char* id, unsigned int* colour, bool alpha, const char* tooltip)
	{
		float f[4];
		ToFloat(*colour, f);
		if (!alpha) f[3] = 1.0f;
		const ImGuiColorEditFlags flags = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_AlphaPreviewHalf
			| (alpha ? ImGuiColorEditFlags_AlphaBar : ImGuiColorEditFlags_NoAlpha);
		const bool changed = ImGui::ColorEdit4(id, f, flags);
		if (tooltip && ImGui::IsItemHovered())
			LabUi::ItemTip(tooltip);
		if (changed)
			*colour = FromFloat(f) | (alpha ? 0u : 0xFF000000u);
		return changed;
	}

	std::string FileNameOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("/\\");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	int PanelSongId(const Cd* cd)
	{
		const int panel = JukeboxUi::PanelOf(cd);
		return panel >= 0 ? MusicCatalog::Get(panel).id : 0x200;
	}

	int CharacterOf(const Cd* cd)
	{
		if (cd && cd->catalogIndex >= 0 && MusicCatalog::Get(cd->catalogIndex).charA >= 0)
			return MusicCatalog::Get(cd->catalogIndex).charA;
		return 0;
	}

	std::string LayerName(const Layer& l)
	{
		if (!l.name.empty()) return l.name;
		if (l.type == CdArt::Layer_Crest) return L("Crest") + ": " + getCharacterNameByIndexA(l.character);
		if (l.type == CdArt::Layer_Image && !l.image.empty()) return FileNameOf(l.image);
		if (l.type == CdArt::Layer_GameCd)
		{
			const int i = MusicCatalog::FindById(l.song);
			if (i >= 0) return MusicCatalog::Get(i).title;
		}
		return L(CdArt::TypeName(l.type));
	}

	const char* TypeHint(int type)
	{
		switch (type)
		{
		case CdArt::Layer_Solid: return "One colour over the whole disc.";
		case CdArt::Layer_Gradient: return "Colours fading into each other, in a line or a circle.";
		case CdArt::Layer_Crest: return "A character's emblem, in any colour.";
		case CdArt::Layer_Vs: return "The VS mark of the game's duet CDs.";
		case CdArt::Layer_Image: return "A picture of yours (a PNG keeps its see-through parts).";
		case CdArt::Layer_GameCd: return "The picture of any of the game's CDs.";
		case CdArt::Layer_Disc: return "The game's engraved disc, in any colour.";
		default: return "";
		}
	}

	// A small picture of a layer's type (its own colours where it has them).
	void DrawTypeIcon(ImDrawList* draw, const Layer& l, const ImVec2& a, const ImVec2& b)
	{
		const float em = LabUi::Em();
		const ImVec2 c((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
		const float r = (std::min)(b.x - a.x, b.y - a.y) * 0.5f;
		draw->AddRectFilled(a, b, LabUi::Field(0.9f), 3.0f * em);
		switch (l.type)
		{
		case CdArt::Layer_Solid:
			draw->AddRectFilled(ImVec2(a.x + 3 * em, a.y + 3 * em), ImVec2(b.x - 3 * em, b.y - 3 * em), ToU32(l.colour | 0xFF000000u), 2.0f * em);
			break;
		case CdArt::Layer_Gradient:
		{
			const unsigned int c0 = l.stops.empty() ? 0xFF000000u : l.stops.front().colour, c1 = l.stops.empty() ? 0xFFFFFFFFu : l.stops.back().colour;
			const ImVec2 p0(a.x + 3 * em, a.y + 3 * em), p1(b.x - 3 * em, b.y - 3 * em);
			if (l.gradient == 1)
			{
				draw->AddCircleFilled(c, r - 3 * em, ToU32(c1));
				draw->AddCircleFilled(c, (r - 3 * em) * 0.5f, ToU32(c0));
			}
			else
				draw->AddRectFilledMultiColor(p0, p1, ToU32(c0), ToU32(c1), ToU32(c1), ToU32(c0));
			break;
		}
		case CdArt::Layer_Crest:
		{
			// A shield.
			const ImU32 col = ToU32(l.colour | 0xFF000000u);
			const float s = r * 0.75f;
			draw->AddQuadFilled(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y - s), ImVec2(c.x + s, c.y + s * 0.2f), ImVec2(c.x - s, c.y + s * 0.2f), col);
			draw->AddTriangleFilled(ImVec2(c.x - s, c.y + s * 0.2f), ImVec2(c.x + s, c.y + s * 0.2f), ImVec2(c.x, c.y + s * 1.1f), col);
			break;
		}
		case CdArt::Layer_Vs:
		{
			const char* t = "VS";
			const ImVec2 ts = ImGui::CalcTextSize(t);
			draw->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), ToU32(l.colour | 0xFF000000u), t);
			break;
		}
		case CdArt::Layer_Image:
		{
			const ImU32 col = LabUi::Soft();
			const ImVec2 p0(a.x + 3 * em, a.y + 3 * em), p1(b.x - 3 * em, b.y - 3 * em);
			draw->AddRect(p0, p1, col, 1.0f * em);
			draw->AddTriangleFilled(ImVec2(p0.x + 1 * em, p1.y - 1 * em), ImVec2(c.x - 1 * em, c.y - 2 * em), ImVec2(c.x + 4 * em, p1.y - 1 * em), col);
			draw->AddCircleFilled(ImVec2(p1.x - 5 * em, p0.y + 4 * em), 2.0f * em, col);
			break;
		}
		case CdArt::Layer_GameCd:
		{
			const int i = MusicCatalog::FindById(l.song);
			if (i < 0 || !MusicCatalog::DrawArt(draw, i, ImVec2(a.x + 1 * em, a.y + 1 * em), ImVec2(b.x - 1 * em, b.y - 1 * em)))
				draw->AddCircle(c, r - 3 * em, LabUi::Soft(), 0, 2.0f * em);
			break;
		}
		case CdArt::Layer_Disc:
		{
			const ImU32 col = ToU32(l.colour | 0xFF000000u);
			draw->AddCircleFilled(c, r - 3 * em, col);
			draw->AddCircleFilled(c, (r - 3 * em) * 0.35f, LabUi::Field(0.9f));
			break;
		}
		}
	}

	void DrawPadlock(ImDrawList* draw, const ImVec2& c, float size, ImU32 col, bool closed)
	{
		const float w = size * 0.55f, h = size * 0.42f;
		draw->AddRectFilled(ImVec2(c.x - w * 0.5f, c.y - h * 0.1f), ImVec2(c.x + w * 0.5f, c.y + h * 0.9f), col, size * 0.08f);
		const float r = w * 0.32f;
		const ImVec2 arc(c.x + (closed ? 0.0f : w * 0.35f), c.y - h * 0.1f);
		draw->PathArcTo(arc, r, kPi, 2.0f * kPi, 10);
		draw->PathStroke(col, 0, size * 0.1f);
	}

	// ---- Changes and undo ------------------------------------------------------------------
	void Commit()
	{
		if (g_design == g_committed)
			return;
		g_undo.push_back({ g_committed, g_committedSel });
		if (g_undo.size() > kUndoMax)
			g_undo.erase(g_undo.begin());
		g_redo.clear();
		g_committed = g_design;
		g_committedSel = g_sel;
	}

	void Undo()
	{
		Commit();
		if (g_undo.empty()) return;
		g_redo.push_back({ g_design, g_sel });
		g_design = g_undo.back().d;
		g_sel = g_undo.back().sel;
		g_undo.pop_back();
		g_committed = g_design;
		g_committedSel = g_sel;
		g_drag = Drag();
	}

	void Redo()
	{
		Commit();
		if (g_redo.empty()) return;
		g_undo.push_back({ g_design, g_sel });
		g_design = g_redo.back().d;
		g_sel = g_redo.back().sel;
		g_redo.pop_back();
		g_committed = g_design;
		g_committedSel = g_sel;
		g_drag = Drag();
	}

	void ClampSelection()
	{
		if (g_sel >= (int)g_design.layers.size()) g_sel = (int)g_design.layers.size() - 1;
		if (g_sel < -1) g_sel = -1;
	}

	Layer* Selected()
	{
		ClampSelection();
		return g_sel >= 0 ? &g_design.layers[g_sel] : nullptr;
	}

	// A new layer over the selected one (or on top), selected.
	void AddLayer(const Layer& l)
	{
		const int at = g_sel >= 0 ? g_sel + 1 : (int)g_design.layers.size();
		g_design.layers.insert(g_design.layers.begin() + at, l);
		g_sel = at;
		g_scrollToSel = true;
		g_design.mode = CdArt::Mode_Custom;
	}

	void DeleteLayer(int i)
	{
		if (i < 0 || i >= (int)g_design.layers.size()) return;
		g_design.layers.erase(g_design.layers.begin() + i);
		g_sel = (std::min)(i, (int)g_design.layers.size() - 1);
		if (g_sel < 0 && !g_design.layers.empty()) g_sel = 0;
	}

	void DuplicateLayer(int i)
	{
		if (i < 0 || i >= (int)g_design.layers.size()) return;
		Layer copy = g_design.layers[i];
		copy.locked = false;
		if (!copy.name.empty()) copy.name += " " + L("(copy)");
		g_design.layers.insert(g_design.layers.begin() + i + 1, copy);
		g_sel = i + 1;
	}

	void MoveLayer(int from, int to)
	{
		const int n = (int)g_design.layers.size();
		if (from < 0 || from >= n) return;
		to = (std::max)(0, (std::min)(n - 1, to));
		if (from == to) return;
		Layer l = g_design.layers[from];
		g_design.layers.erase(g_design.layers.begin() + from);
		g_design.layers.insert(g_design.layers.begin() + to, l);
		g_sel = to;
	}

	// ---- The transform box -----------------------------------------------------------------
	struct Box
	{
		bool ok = false;
		float w = 0, h = 0, base = 1, cx = 0, cy = 0;   // the layer's own size and base placement
		float m[6] = {};
		ImVec2 Map(float lx, float ly) const { return ImVec2(m[0] * lx + m[1] * ly + m[4], m[2] * lx + m[3] * ly + m[5]); }
	};

	Box BoxOf(const Layer& l)
	{
		Box b;
		if (!CdArt::LayerBase(l, &b.w, &b.h, &b.base, &b.cx, &b.cy, true) || b.w <= 0 || b.h <= 0)
			return b;
		CdArt::MakeMatrix(l.t, b.base, b.cx, b.cy, b.m);
		b.ok = true;
		return b;
	}

	// (R K)^-1 v for the transform's turn and slant.
	ImVec2 Unturn(const CdArt::Transform& t, ImVec2 v, bool slant)
	{
		const float rad = -t.angle * kPi / 180.0f;
		const float c = std::cos(rad), s = std::sin(rad);
		ImVec2 r(c * v.x - s * v.y, s * v.x + c * v.y);
		if (slant)
		{
			const float k = std::tan(t.skew * kPi / 180.0f);
			r.x -= k * r.y;
		}
		return r;
	}

	float NoZero(float v) { return std::fabs(v) < 0.01f ? (v < 0 ? -0.01f : 0.01f) : v; }

	// Applies a drag of the canvas to the layer (also the test command's way in). `p`: where
	// the mouse is now, panel coordinates.
	void ApplyDrag(Layer& l, const Drag& d, ImVec2 p, bool shift, bool alt)
	{
		Box b = BoxOf(l);
		if (!b.ok) return;
		CdArt::Transform t = d.start;
		const float cx0 = b.cx + d.start.x * kW, cy0 = b.cy + d.start.y * kH;
		switch (d.op)
		{
		case Op_Move:
		{
			float dx = p.x - d.from.x, dy = p.y - d.from.y;
			if (shift) { if (std::fabs(dx) > std::fabs(dy)) dy = 0; else dx = 0; }   // straight across or down
			t.x = d.start.x + dx / kW;
			t.y = d.start.y + dy / kH;
			break;
		}
		case Op_Rotate:
		{
			const float a0 = std::atan2(d.from.y - cy0, d.from.x - cx0), a1 = std::atan2(p.y - cy0, p.x - cx0);
			float angle = d.start.angle + (a1 - a0) * 180.0f / kPi;
			if (shift) angle = std::round(angle / 15.0f) * 15.0f;
			while (angle > 180.0f) angle -= 360.0f;
			while (angle <= -180.0f) angle += 360.0f;
			t.angle = angle;
			break;
		}
		case Op_Skew:
		{
			// Slanting: the top or bottom side slides along; the centre stays.
			const ImVec2 v0 = Unturn(d.start, ImVec2(d.from.x - cx0, d.from.y - cy0), false);
			const ImVec2 v1 = Unturn(d.start, ImVec2(p.x - cx0, p.y - cy0), false);
			const float edge = d.hy * b.h * 0.5f * d.start.sy * b.base;
			if (std::fabs(edge) < 0.5f) break;
			const float k = std::tan(d.start.skew * kPi / 180.0f) + (v1.x - v0.x) / edge;
			t.skew = (std::max)(-80.0f, (std::min)(80.0f, std::atan(k) * 180.0f / kPi));
			if (shift) t.skew = std::round(t.skew / 15.0f) * 15.0f;
			break;
		}
		case Op_Scale:
		{
			CdArt::Transform t0 = d.start;
			float m0[6];
			CdArt::MakeMatrix(t0, b.base, b.cx, b.cy, m0);
			// The point that stays: the opposite corner / side (Alt: the centre).
			const float ax = alt ? 0.0f : -d.hx * b.w * 0.5f, ay = alt ? 0.0f : -d.hy * b.h * 0.5f;
			const ImVec2 anchor(m0[0] * ax + m0[1] * ay + m0[4], m0[2] * ax + m0[3] * ay + m0[5]);
			const ImVec2 q = Unturn(t0, ImVec2(p.x - anchor.x, p.y - anchor.y), true);
			const float Dx = d.hx * b.w * 0.5f - ax, Dy = d.hy * b.h * 0.5f - ay;
			float sx = t0.sx, sy = t0.sy;
			if (d.hx != 0 && std::fabs(Dx) > 0.001f) sx = q.x / (Dx * b.base);
			if (d.hy != 0 && std::fabs(Dy) > 0.001f) sy = q.y / (Dy * b.base);
			if (shift)
			{
				// Keep its proportions.
				float f = 1.0f;
				if (d.hx != 0 && d.hy != 0)
				{
					const float vx = t0.sx * b.base * Dx, vy = t0.sy * b.base * Dy;
					const float len = vx * vx + vy * vy;
					f = len > 0.0f ? (q.x * vx + q.y * vy) / len : 1.0f;
				}
				else if (d.hx != 0)
					f = t0.sx != 0.0f ? sx / t0.sx : 1.0f;
				else
					f = t0.sy != 0.0f ? sy / t0.sy : 1.0f;
				sx = t0.sx * f;
				sy = t0.sy * f;
			}
			t.sx = NoZero(sx);
			t.sy = NoZero(sy);
			// Where its centre goes so the anchor stays put.
			float m1[6];
			CdArt::MakeMatrix(t, b.base, 0.0f, 0.0f, m1);
			const float ncx = anchor.x - (m1[0] * ax + m1[1] * ay), ncy = anchor.y - (m1[2] * ax + m1[3] * ay);
			t.x = (ncx - b.cx) / kW;
			t.y = (ncy - b.cy) / kH;
			break;
		}
		default:
			break;
		}
		l.t = t;
	}

	bool InQuad(const ImVec2 q[4], ImVec2 p)
	{
		int pos = 0, neg = 0;
		for (int i = 0; i < 4; ++i)
		{
			const ImVec2 a = q[i], b = q[(i + 1) % 4];
			const float cr = (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
			if (cr > 0) ++pos; else if (cr < 0) ++neg;
		}
		return pos == 0 || neg == 0;
	}

	// The topmost visible, unlocked layer with a place whose box holds the point (-1 none).
	int LayerAt(ImVec2 p)
	{
		for (int i = (int)g_design.layers.size() - 1; i >= 0; --i)
		{
			const Layer& l = g_design.layers[i];
			if (!l.visible || l.locked || !l.HasTransform() || l.type == CdArt::Layer_Gradient) continue;
			const Box b = BoxOf(l);
			if (!b.ok) continue;
			const ImVec2 q[4] = { b.Map(-b.w * 0.5f, -b.h * 0.5f), b.Map(b.w * 0.5f, -b.h * 0.5f), b.Map(b.w * 0.5f, b.h * 0.5f), b.Map(-b.w * 0.5f, b.h * 0.5f) };
			if (InQuad(q, p)) return i;
		}
		return -1;
	}

	ImGuiMouseCursor CursorFor(ImVec2 dir)
	{
		float a = std::atan2(dir.y, dir.x) * 180.0f / kPi;
		if (a < 0) a += 180.0f;
		if (a < 22.5f || a >= 157.5f) return ImGuiMouseCursor_ResizeEW;
		if (a < 67.5f) return ImGuiMouseCursor_ResizeNWSE;
		if (a < 112.5f) return ImGuiMouseCursor_ResizeNS;
		return ImGuiMouseCursor_ResizeNESW;
	}

	// ---- The game's CDs: a searchable grid -------------------------------------------------
	std::string ToLower(std::string s)
	{
		for (char& ch : s) ch = (char)tolower((unsigned char)ch);
		return s;
	}

	bool Matches(const MusicCatalog::Track& t, const char* search)
	{
		if (!search[0]) return true;
		const std::string s = ToLower(search);
		if (ToLower(t.title).find(s) != std::string::npos) return true;
		if (t.charA >= 0 && t.charA < 36 && ToLower(getCharacterNameByIndexA(t.charA)).find(s) != std::string::npos) return true;
		if (t.charB >= 0 && t.charB < 36 && ToLower(getCharacterNameByIndexA(t.charB)).find(s) != std::string::npos) return true;
		return false;
	}

	// Returns the song id picked (-1 none). `height` of the list (0: what is left).
	int GameCdGrid(const char* id, char* search, size_t searchSize, int selectedId, float tileW, float height)
	{
		const float em = LabUi::Em();
		int picked = -1;
		ImGui::PushID(id);
		ImGui::SetNextItemWidth(-FLT_MIN);
		ImGui::InputTextWithHint("##search", L("Search the game's CDs (song or character)").c_str(), search, searchSize);
		ImGui::BeginChild("##grid", ImVec2(0, height));
		const float tileH = tileW * 0.5f, gap = 8.0f * em, labelH = ImGui::GetTextLineHeight() + 2.0f * em;
		const float avail = ImGui::GetContentRegionAvail().x;
		const int columns = (std::max)(1, (int)((avail + gap) / (tileW + gap)));
		const int selected = MusicCatalog::FindById(selectedId);
		int shown = 0;
		for (int i = 0; i < MusicCatalog::Count(); ++i)
		{
			const MusicCatalog::Track& t = MusicCatalog::Get(i);
			// One tile per look: the versions of a song share their picture.
			if (i > 0 && t.key == MusicCatalog::Get(i - 1).key && strcmp(t.art, MusicCatalog::Get(i - 1).art) == 0)
				continue;
			if (!Matches(t, search)) continue;
			if (shown % columns != 0) ImGui::SameLine(0, gap);
			++shown;
			ImGui::PushID(i);
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const bool clicked = ImGui::InvisibleButton("##cd", ImVec2(tileW, tileH + labelH));
			const bool hovered = ImGui::IsItemHovered();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (ImGui::IsItemVisible())
			{
				if (hovered) draw->AddRectFilled(p, ImVec2(p.x + tileW, p.y + tileH + labelH), LabUi::RowHover(), 6.0f * em);
				MusicCatalog::DrawArt(draw, i, p, ImVec2(p.x + tileW, p.y + tileH));
				const bool isSel = selected >= 0 && (selected == i || (MusicCatalog::Get(selected).key == t.key && strcmp(MusicCatalog::Get(selected).art, t.art) == 0));
				if (isSel) draw->AddRect(p, ImVec2(p.x + tileW, p.y + tileH + labelH), LabUi::Accent(), 6.0f * em, 0, 2.0f * em);
				LabUi::TextEllipsis(draw, ImVec2(p.x + 4.0f * em, p.y + tileH + 1.0f * em), p.x + tileW - 4.0f * em, t.title, isSel ? LabUi::Accent() : LabUi::Soft());
			}
			if (hovered) ImGui::SetTooltip("%s", t.title);
			if (clicked) picked = t.id;
			ImGui::PopID();
		}
		if (!shown) LabUi::Hint(L("No CD matches that.").c_str());
		ImGui::EndChild();
		ImGui::PopID();
		return picked;
	}

	void DrawCdPicker()
	{
		if (g_openCdPick)
		{
			ImGui::OpenPopup("##jb_cdpicker");
			g_openCdPick = false;
			g_pickSearch[0] = 0;
		}
		if (!LabUi::BeginPicker("##jb_cdpicker", &g_cdPickSize))
			return;
		const float em = LabUi::Em();
		ImGui::TextUnformatted(L("Pick one of the game's CD pictures").c_str());
		const int current = g_cdPickFor >= 0 && g_cdPickFor < (int)g_design.layers.size() ? g_design.layers[g_cdPickFor].song : -1;
		const int picked = GameCdGrid("##pick", g_pickSearch, sizeof(g_pickSearch), current, 150.0f * em, -(ImGui::GetFrameHeightWithSpacing() + 4.0f * em));
		if (picked >= 0)
		{
			if (g_cdPickFor >= 0 && g_cdPickFor < (int)g_design.layers.size() && g_design.layers[g_cdPickFor].type == CdArt::Layer_GameCd)
				g_design.layers[g_cdPickFor].song = picked;
			else
			{
				Layer l = CdArt::NewLayer(CdArt::Layer_GameCd, 0);
				l.song = picked;
				AddLayer(l);
			}
			ImGui::CloseCurrentPopup();
		}
		if (LabUi::Button(L("Cancel").c_str()))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}

	void AskImage(int forLayer)
	{
		NativeFileDialog::Request request;
		request.title = L("Image for this CD");
		request.filters.push_back({ L("Images") + " (*.png;*.jpg;*.jpeg;*.bmp)", "*.png;*.jpg;*.jpeg;*.bmp" });
		if (forLayer >= 0 && forLayer < (int)g_design.layers.size() && !g_design.layers[forLayer].image.empty())
			request.initialPath = g_design.layers[forLayer].image;
		if (NativeFileDialog::Open(kOwner, request))
			g_imageFor = forLayer;
	}

	void TakeImage(int forLayer, const std::string& path)
	{
		if (path.empty()) return;
		if (forLayer >= 0 && forLayer < (int)g_design.layers.size() && g_design.layers[forLayer].type == CdArt::Layer_Image)
		{
			g_design.layers[forLayer].image = path;
			g_sel = forLayer;
			return;
		}
		Layer l = CdArt::NewLayer(CdArt::Layer_Image, 0);
		l.image = path;
		// Named after the file it came from (the copy the mod keeps is named by its contents).
		l.name = FileNameOf(path);
		AddLayer(l);
	}

	// A new layer of a type (from the add menu or a test command). Image / game CD layers ask
	// for their picture first.
	void AddOfType(int type, const Cd* cd)
	{
		if (type == CdArt::Layer_Image) { AskImage(-1); return; }
		if (type == CdArt::Layer_GameCd) { g_cdPickFor = -1; g_openCdPick = true; return; }
		AddLayer(CdArt::NewLayer(type, CharacterOf(cd)));
	}

	// ---- Panels ----------------------------------------------------------------------------
	void SectionTitle(const char* text)
	{
		const float em = LabUi::Em();
		ImGui::Dummy(ImVec2(0, 3.0f * em));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::TextUnformatted(text);
		ImGui::PopStyleColor();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), LabUi::Line());
		ImGui::Dummy(ImVec2(0, 3.0f * em));
	}

	// The picture at the sizes the Jukebox draws it.
	void DrawSizes()
	{
		const float em = LabUi::Em();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float sizes[3][2] = { { 192.0f, 96.0f }, { 112.0f, 56.0f }, { 80.0f, 40.0f } };
		const std::string names[3] = { L("Shelf"), L("Now playing"), L("Small") };
		int w = 0, h = 0;
		ImTextureID halfTex = CdArt::PreviewPicture(false, &w, &h);
		for (int i = 0; i < 3; ++i)
		{
			if (i) ImGui::SameLine(0, 14.0f * em);
			ImGui::BeginGroup();
			const ImVec2 q = ImGui::GetCursorScreenPos();
			const ImVec2 box(sizes[i][0] * em, sizes[i][1] * em);
			ImGui::Dummy(ImVec2(box.x + 8.0f * em, box.y + 8.0f * em));
			draw->AddRectFilled(q, ImVec2(q.x + box.x + 8.0f * em, q.y + box.y + 8.0f * em), LabUi::Row(), 6.0f * em);
			if (halfTex && w > 0 && h > 0)
			{
				const ImVec2 a(q.x + 4.0f * em, q.y + 4.0f * em);
				const float s = (std::min)(box.x / w, box.y / h);
				const ImVec2 d(w * s, h * s);
				const ImVec2 o(a.x + (box.x - d.x) * 0.5f, a.y + (box.y - d.y) * 0.5f);
				draw->AddImage(ImTextureRef(halfTex), o, ImVec2(o.x + d.x, o.y + d.y));
			}
			ImGui::TextDisabled("%s", names[i].c_str());
			ImGui::EndGroup();
		}
	}

	void Checkerboard(ImDrawList* draw, ImVec2 p, ImVec2 size, float cell)
	{
		draw->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), LabUi::Field(0.25f));
		const ImU32 dark = LabUi::Field(0.55f);
		for (int row = 0; row * cell < size.y; ++row)
			for (int col = row % 2; col * cell < size.x; col += 2)
				draw->AddRectFilled(ImVec2(p.x + col * cell, p.y + row * cell),
					ImVec2(p.x + (std::min)(size.x, (col + 1) * cell), p.y + (std::min)(size.y, (row + 1) * cell)), dark);
	}

	// The canvas: the picture, and the selected layer's transform box.
	void DrawCanvas(float width, float height, bool editable)
	{
		const float em = LabUi::Em();
		ImGuiIO& io = ImGui::GetIO();
		const float margin = 36.0f * em;
		const float fit = (std::min)((width - 2 * margin) / kW, (height - 2 * margin) / kH);
		const float scale = g_viewZoom > 0.0f ? g_viewZoom * em : fit;
		const ImVec2 panel(kW * scale, kH * scale);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Field(0.35f)));
		ImGui::BeginChild("##canvas", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		ImGui::PopStyleColor();
		const ImVec2 origin0 = ImGui::GetCursorScreenPos();
		const ImVec2 content((std::max)(width - ImGui::GetStyle().ScrollbarSize, panel.x + 2 * margin), (std::max)(height - ImGui::GetStyle().ScrollbarSize, panel.y + 2 * margin));
		const ImVec2 o(origin0.x + (content.x - panel.x) * 0.5f, origin0.y + (content.y - panel.y) * 0.5f);
		ImGui::SetNextItemAllowOverlap();
		ImGui::InvisibleButton("##canvas_area", content, ImGuiButtonFlags_MouseButtonLeft);
		const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive(), pressed = ImGui::IsItemActivated();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		Checkerboard(draw, o, panel, 16.0f * scale);
		int w = 0, h = 0;
		bool upToDate = true;
		if (ImTextureID tex = CdArt::PreviewPicture(true, &w, &h, &upToDate))
			draw->AddImage(ImTextureRef(tex), o, ImVec2(o.x + panel.x, o.y + panel.y));
		else
		{
			const std::string loading = L("Loading the picture...");
			const ImVec2 ts = ImGui::CalcTextSize(loading.c_str());
			draw->AddText(ImVec2(o.x + (panel.x - ts.x) * 0.5f, o.y + (panel.y - ts.y) * 0.5f), LabUi::Text(), loading.c_str());
		}
		draw->AddRect(o, ImVec2(o.x + panel.x, o.y + panel.y), LabUi::Line(), 0.0f, 0, 1.0f);
		auto toScreen = [&](ImVec2 p) { return ImVec2(o.x + p.x * scale, o.y + p.y * scale); };
		const ImVec2 mouse((io.MousePos.x - o.x) / scale, (io.MousePos.y - o.y) / scale);

		// Ctrl + wheel: the view's zoom, towards the mouse.
		if (hovered && io.KeyCtrl && io.MouseWheel != 0.0f)
		{
			const float now = g_viewZoom > 0.0f ? g_viewZoom : fit / em;
			g_viewZoom = (std::max)(0.25f, (std::min)(8.0f, now * (io.MouseWheel > 0 ? 1.15f : 1.0f / 1.15f)));
		}
		else if (hovered && io.MouseWheel != 0.0f)
			ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseWheel * 40.0f * em);

		if (!editable)
		{
			ImGui::EndChild();
			return;
		}
		Layer* sel = Selected();
		Box box;
		if (sel && sel->visible && sel->HasTransform())
			box = BoxOf(*sel);
		// The handles: corners, sides, and the turn handle over the top.
		struct Handle { int hx, hy; ImVec2 at; };
		Handle handles[8];
		int nh = 0;
		ImVec2 quad[4];
		ImVec2 rotAt(0, 0), centre(0, 0);
		const float hr = 5.0f * em;
		if (box.ok)
		{
			const float hw = box.w * 0.5f, hh = box.h * 0.5f;
			quad[0] = toScreen(box.Map(-hw, -hh)); quad[1] = toScreen(box.Map(hw, -hh));
			quad[2] = toScreen(box.Map(hw, hh)); quad[3] = toScreen(box.Map(-hw, hh));
			centre = toScreen(box.Map(0, 0));
			const int hs[8][2] = { { -1, -1 }, { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 } };
			for (int i = 0; i < 8; ++i)
				handles[nh++] = { hs[i][0], hs[i][1], toScreen(box.Map(hs[i][0] * hw, hs[i][1] * hh)) };
			const ImVec2 top = handles[1].at;
			ImVec2 dir(top.x - centre.x, top.y - centre.y);
			const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y);
			if (len > 0.5f) { dir.x /= len; dir.y /= len; } else dir = ImVec2(0, -1);
			rotAt = ImVec2(top.x + dir.x * 26.0f * em, top.y + dir.y * 26.0f * em);
		}
		// What the mouse is over.
		auto nearPt = [&](ImVec2 a) { const float dx = io.MousePos.x - a.x, dy = io.MousePos.y - a.y; return dx * dx + dy * dy <= (hr + 3 * em) * (hr + 3 * em); };
		int overHandle = -1;
		bool overRot = false, overBox = false;
		if (box.ok && !sel->locked)
		{
			overRot = nearPt(rotAt);
			for (int i = 0; i < nh && !overRot; ++i)
				if (nearPt(handles[i].at)) { overHandle = i; break; }
			overBox = InQuad(quad, io.MousePos);
		}
		if (pressed)
		{
			g_drag = Drag();
			g_drag.from = mouse;
			if (overRot) { g_drag.op = Op_Rotate; g_drag.layer = g_sel; }
			else if (overHandle >= 0)
			{
				g_drag.hx = handles[overHandle].hx;
				g_drag.hy = handles[overHandle].hy;
				g_drag.op = io.KeyCtrl && g_drag.hx == 0 ? Op_Skew : Op_Scale;
				g_drag.layer = g_sel;
			}
			else if (overBox) { g_drag.op = Op_Move; g_drag.layer = g_sel; }
			else
			{
				// Click on another layer: select it (and drag it right away).
				const int at = LayerAt(mouse);
				g_sel = at;
				g_scrollToSel = at >= 0;
				if (at >= 0) { g_drag.op = Op_Move; g_drag.layer = at; }
			}
			if (g_drag.layer >= 0) g_drag.start = g_design.layers[g_drag.layer].t;
		}
		if (active && g_drag.op != Op_None && g_drag.layer >= 0 && g_drag.layer < (int)g_design.layers.size())
			ApplyDrag(g_design.layers[g_drag.layer], g_drag, mouse, io.KeyShift, io.KeyAlt);
		if (!active)
			g_drag.op = Op_None;
		// Cursors.
		if (g_drag.op == Op_Rotate || (g_drag.op == Op_None && overRot)) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		else if (g_drag.op == Op_Move || (g_drag.op == Op_None && overBox && overHandle < 0)) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
		else if (overHandle >= 0 || g_drag.op == Op_Scale || g_drag.op == Op_Skew)
		{
			const int i = overHandle >= 0 ? overHandle : -1;
			ImVec2 at = i >= 0 ? handles[i].at : io.MousePos;
			ImGui::SetMouseCursor(CursorFor(ImVec2(at.x - centre.x, at.y - centre.y)));
		}
		// The box.
		if (box.ok)
		{
			const ImU32 line = sel->locked ? LabUi::Faint() : LabUi::Accent();
			draw->AddPolyline(quad, 4, IM_COL32(0, 0, 0, 160), ImDrawFlags_Closed, 3.0f * em);
			draw->AddPolyline(quad, 4, line, ImDrawFlags_Closed, 1.5f * em);
			if (!sel->locked)
			{
				draw->AddLine(handles[1].at, rotAt, line, 1.5f * em);
				draw->AddCircleFilled(rotAt, hr, IM_COL32(255, 255, 255, 255));
				draw->AddCircle(rotAt, hr, line, 0, 2.0f * em);
				for (int i = 0; i < nh; ++i)
				{
					const ImVec2 a = handles[i].at;
					const ImU32 fill = i == overHandle ? LabUi::Accent() : IM_COL32(255, 255, 255, 255);
					draw->AddRectFilled(ImVec2(a.x - hr, a.y - hr), ImVec2(a.x + hr, a.y + hr), fill);
					draw->AddRect(ImVec2(a.x - hr, a.y - hr), ImVec2(a.x + hr, a.y + hr), IM_COL32(20, 20, 20, 255), 0, 0, 1.5f * em);
				}
				draw->AddCircleFilled(centre, 2.5f * em, line);
			}
		}
		else if (sel && sel->HasTransform() && sel->visible)
		{
			const std::string wait = L("Loading the picture...");
			draw->AddText(ImVec2(o.x + 8 * em, o.y + panel.y + 6 * em), LabUi::Soft(), wait.c_str());
		}
		ImGui::EndChild();
	}

	// The selected layer's place, as numbers.
	void TransformFields(Layer& l)
	{
		const float em = LabUi::Em();
		CdArt::Transform& t = l.t;
		const float half = (ImGui::GetContentRegionAvail().x - 6.0f * em) * 0.5f;
		ImGui::BeginDisabled(l.locked);
		float px = t.x * kW, py = t.y * kH;
		ImGui::SetNextItemWidth(half);
		if (ImGui::DragFloat("##px", &px, 0.5f, -4096.0f, 4096.0f, L("X %.0f px").c_str())) t.x = px / kW;
		ImGui::SameLine(0, 6.0f * em);
		ImGui::SetNextItemWidth(half);
		if (ImGui::DragFloat("##py", &py, 0.5f, -4096.0f, 4096.0f, L("Y %.0f px").c_str())) t.y = py / kH;
		float wpct = std::fabs(t.sx) * 100.0f, hpct = std::fabs(t.sy) * 100.0f;
		static bool keep = true;
		ImGui::SetNextItemWidth(half - 22.0f * em);
		if (ImGui::DragFloat("##pw", &wpct, 0.5f, 1.0f, 6400.0f, L("Width %.0f%%").c_str()))
		{
			const float nw = (std::max)(1.0f, wpct) / 100.0f;
			if (keep && std::fabs(t.sx) > 0.0f) t.sy = (t.sy < 0 ? -1.0f : 1.0f) * std::fabs(t.sy) * nw / std::fabs(t.sx);
			t.sx = (t.sx < 0 ? -1.0f : 1.0f) * nw;
		}
		ImGui::SameLine(0, 2.0f * em);
		{
			// The link between width and height.
			const ImVec2 p = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##keep", ImVec2(18.0f * em, ImGui::GetFrameHeight()))) keep = !keep;
			if (ImGui::IsItemHovered()) LabUi::ItemTip(keep ? L("Width and height change together. Click to change them on their own.").c_str()
				: L("Width and height change on their own. Click to keep the proportions.").c_str());
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const ImVec2 c(p.x + 9.0f * em, p.y + ImGui::GetFrameHeight() * 0.5f);
			const ImU32 col = keep ? LabUi::Accent() : LabUi::Faint();
			draw->AddCircle(ImVec2(c.x, c.y - 3.0f * em), 3.0f * em, col, 0, 1.5f * em);
			draw->AddCircle(ImVec2(c.x, c.y + 3.0f * em), 3.0f * em, col, 0, 1.5f * em);
		}
		ImGui::SameLine(0, 2.0f * em);
		ImGui::SetNextItemWidth(half - 22.0f * em + 22.0f * em - 2.0f * em);
		if (ImGui::DragFloat("##ph", &hpct, 0.5f, 1.0f, 6400.0f, L("Height %.0f%%").c_str()))
		{
			const float nh = (std::max)(1.0f, hpct) / 100.0f;
			if (keep && std::fabs(t.sy) > 0.0f) t.sx = (t.sx < 0 ? -1.0f : 1.0f) * std::fabs(t.sx) * nh / std::fabs(t.sy);
			t.sy = (t.sy < 0 ? -1.0f : 1.0f) * nh;
		}
		ImGui::SetNextItemWidth(half);
		ImGui::DragFloat("##pa", &t.angle, 0.5f, -180.0f, 180.0f, L("Turn %.1f degrees").c_str());
		ImGui::SameLine(0, 6.0f * em);
		ImGui::SetNextItemWidth(half);
		ImGui::DragFloat("##pk", &t.skew, 0.25f, -80.0f, 80.0f, L("Slant %.1f degrees").c_str());
		if (LabUi::Button(L("Flip across").c_str())) t.sx = -t.sx;
		ImGui::SameLine();
		if (LabUi::Button(L("Flip upside down").c_str())) t.sy = -t.sy;
		ImGui::SameLine();
		if (LabUi::Button(L("Reset its place").c_str())) t = CdArt::Transform();
		ImGui::EndDisabled();
	}

	void GradientEditor(Layer& l)
	{
		const float em = LabUi::Em();
		{
			const std::string a = L("Linear"), b = L("Radial");
			const char* labels[] = { a.c_str(), b.c_str() };
			LabUi::Segment("##gkind", labels, 2, &l.gradient);
		}
		// A strip of the gradient.
		std::sort(l.stops.begin(), l.stops.end(), [](const CdArt::Stop& a, const CdArt::Stop& b) { return a.pos < b.pos; });
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x, h = 18.0f * em;
		ImGui::Dummy(ImVec2(w, h));
		ImDrawList* draw = ImGui::GetWindowDrawList();
		Checkerboard(draw, p, ImVec2(w, h), 6.0f * em);
		if (!l.stops.empty())
		{
			if (l.stops.front().pos > 0) draw->AddRectFilled(p, ImVec2(p.x + w * l.stops.front().pos, p.y + h), ToU32(l.stops.front().colour));
			for (size_t i = 0; i + 1 < l.stops.size(); ++i)
			{
				const float x0 = p.x + w * l.stops[i].pos, x1 = p.x + w * l.stops[i + 1].pos;
				draw->AddRectFilledMultiColor(ImVec2(x0, p.y), ImVec2(x1, p.y + h), ToU32(l.stops[i].colour), ToU32(l.stops[i + 1].colour),
					ToU32(l.stops[i + 1].colour), ToU32(l.stops[i].colour));
			}
			if (l.stops.back().pos < 1) draw->AddRectFilled(ImVec2(p.x + w * l.stops.back().pos, p.y), ImVec2(p.x + w, p.y + h), ToU32(l.stops.back().colour));
			for (const CdArt::Stop& s : l.stops)
			{
				const float x = p.x + w * s.pos;
				draw->AddTriangleFilled(ImVec2(x, p.y + h - 6 * em), ImVec2(x - 5 * em, p.y + h + 3 * em), ImVec2(x + 5 * em, p.y + h + 3 * em), LabUi::Text());
			}
		}
		ImGui::Dummy(ImVec2(0, 4.0f * em));
		int remove = -1;
		for (size_t i = 0; i < l.stops.size(); ++i)
		{
			ImGui::PushID((int)i);
			ColourButton("##sc", &l.stops[i].colour, true, L("This stop's colour and how see-through it is.").c_str());
			ImGui::SameLine();
			float pct = l.stops[i].pos * 100.0f;
			ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - (l.stops.size() > 2 ? 30.0f * em : 0.0f));
			if (ImGui::SliderFloat("##sp", &pct, 0.0f, 100.0f, L("At %.0f%%").c_str()))
				l.stops[i].pos = (std::max)(0.0f, (std::min)(1.0f, pct / 100.0f));
			if (l.stops.size() > 2)
			{
				ImGui::SameLine();
				if (LabUi::IconButton("##sx", LabUi::Icon_Close, ImGui::GetFrameHeight(), LabUi::Soft(), L("Remove this stop").c_str(), false))
					remove = (int)i;
			}
			ImGui::PopID();
		}
		if (remove >= 0) l.stops.erase(l.stops.begin() + remove);
		if (LabUi::Button(L("Add a stop").c_str()) && l.stops.size() < 16)
		{
			// Halfway along the widest gap, in the colour already there.
			size_t at = 0;
			float gap = -1.0f;
			for (size_t i = 0; i + 1 < l.stops.size(); ++i)
				if (l.stops[i + 1].pos - l.stops[i].pos > gap) { gap = l.stops[i + 1].pos - l.stops[i].pos; at = i; }
			CdArt::Stop s;
			s.pos = l.stops.size() >= 2 ? l.stops[at].pos + gap * 0.5f : 0.5f;
			s.colour = l.stops.empty() ? 0xFFFFFFFFu : l.stops[at].colour;
			l.stops.push_back(s);
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Reverse").c_str()))
			for (CdArt::Stop& s : l.stops) s.pos = 1.0f - s.pos;
	}

	void CharacterCombo(const char* id, int* character)
	{
		if (ImGui::BeginCombo(id, getCharacterNameByIndexA(*character).c_str(), ImGuiComboFlags_HeightLarge))
		{
			for (int c = 0; c < 36 && c < getCharactersCount(); ++c)
				if (ImGui::Selectable(getCharacterNameByIndexA(c).c_str(), c == *character))
					*character = c;
			ImGui::EndCombo();
		}
	}

	void PropertiesPanel(const Cd* cd)
	{
		const float em = LabUi::Em();
		Layer* lp = Selected();
		if (!lp)
		{
			LabUi::Hint(L("Select a layer to change it, or add one.").c_str());
			return;
		}
		Layer& l = *lp;
		ImGui::PushID(g_sel);
		// Name.
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImGui::Dummy(ImVec2(28.0f * em, 22.0f * em));
			DrawTypeIcon(ImGui::GetWindowDrawList(), l, p, ImVec2(p.x + 28.0f * em, p.y + 22.0f * em));
			ImGui::SameLine();
			char name[128];
			strncpy_s(name, l.name.c_str(), _TRUNCATE);
			ImGui::SetNextItemWidth(-FLT_MIN);
			if (ImGui::InputTextWithHint("##name", LayerName(l).c_str(), name, sizeof(name)))
				l.name = name;
		}
		LabUi::Hint(L(TypeHint(l.type)).c_str());
		// What every layer has.
		float pct = l.opacity * 100.0f;
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);
		if (ImGui::SliderFloat("##op", &pct, 0.0f, 100.0f, L("Opacity %.0f%%").c_str()))
			l.opacity = (std::max)(0.0f, (std::min)(1.0f, pct / 100.0f));
		ImGui::SameLine();
		LabUi::Check("##clip", &l.clip, L("Only inside the disc's picture: what reaches outside its half-moon is cut off. Off: up to the disc's rim. Nothing ever shows outside the disc.").c_str());
		ImGui::SameLine();
		ImGui::TextUnformatted(L("Inside the disc").c_str());

		// Its own options.
		switch (l.type)
		{
		case CdArt::Layer_Solid:
			ColourButton("##colour", &l.colour, false, L("Its colour.").c_str());
			ImGui::SameLine();
			ImGui::TextUnformatted(L("Colour").c_str());
			break;
		case CdArt::Layer_Gradient:
			GradientEditor(l);
			break;
		case CdArt::Layer_Crest:
			ImGui::SetNextItemWidth(160.0f * em);
			CharacterCombo("##crest_char", &l.character);
			ImGui::SameLine();
			ColourButton("##colour", &l.colour, false, L("Its colour (white: the crest's own).").c_str());
			ImGui::SameLine();
			if (LabUi::Button(L("Its own colours").c_str())) l.colour = 0xFFFFFFFFu;
			break;
		case CdArt::Layer_Vs:
			ColourButton("##colour", &l.colour, false, L("Its colour (white: the game's).").c_str());
			ImGui::SameLine();
			ImGui::TextUnformatted(L("Colour").c_str());
			break;
		case CdArt::Layer_Disc:
		{
			ColourButton("##colour", &l.colour, false, L("Its colour (white keeps the game's grey).").c_str());
			ImGui::SameLine();
			ImGui::SetNextItemWidth(180.0f * em);
			if (ImGui::BeginCombo("##disc_char", L("A character's colour").c_str(), ImGuiComboFlags_HeightLarge))
			{
				for (int c = 0; c < 36 && c < getCharactersCount(); ++c)
					if (ImGui::Selectable(getCharacterNameByIndexA(c).c_str()))
						l.colour = MusicCatalog::Parts::Tint(c);
				ImGui::EndCombo();
			}
			if (ImGui::IsItemHovered()) LabUi::ItemTip(L("The colour the game gives that character's CDs.").c_str());
			break;
		}
		case CdArt::Layer_Image:
			ImGui::BeginDisabled(NativeFileDialog::IsOpen());
			if (LabUi::Button(L("Choose another image...").c_str()))
				AskImage(g_sel);
			ImGui::EndDisabled();
			ImGui::SameLine();
			ColourButton("##colour", &l.colour, false, L("A colour mixed into it (white: as it is).").c_str());
			LabUi::Hint(l.image.empty() ? L("No image.").c_str() : FileNameOf(l.image).c_str());
			break;
		case CdArt::Layer_GameCd:
		{
			const int i = MusicCatalog::FindById(l.song);
			const ImVec2 q = ImGui::GetCursorScreenPos();
			const ImVec2 box(96.0f * em, 48.0f * em);
			if (ImGui::InvisibleButton("##cd", box)) { g_cdPickFor = g_sel; g_openCdPick = true; }
			if (i >= 0) MusicCatalog::DrawArt(ImGui::GetWindowDrawList(), i, q, ImVec2(q.x + box.x, q.y + box.y));
			if (ImGui::IsItemHovered()) LabUi::ItemTip(L("Pick another of the game's CDs").c_str());
			ImGui::SameLine();
			ImGui::BeginGroup();
			ImGui::TextUnformatted(i >= 0 ? MusicCatalog::Get(i).title : "?");
			if (LabUi::Button(L("Change...").c_str())) { g_cdPickFor = g_sel; g_openCdPick = true; }
			ImGui::SameLine();
			ColourButton("##colour", &l.colour, false, L("A colour mixed into it (white: as it is).").c_str());
			ImGui::EndGroup();
			break;
		}
		}
		if (l.HasTransform())
		{
			SectionTitle(L("Place").c_str());
			TransformFields(l);
			LabUi::Hint(L("On the picture: drag inside the box to move it, a corner or side to resize it (Shift keeps its proportions, Alt from its centre), the round handle to turn it (Shift: steps of 15 degrees), Ctrl + the top or bottom side to slant it. Arrow keys nudge it.").c_str());
		}
		ImGui::PopID();
	}

	void AddLayerPopup(const Cd* cd)
	{
		const float em = LabUi::Em();
		if (g_openAdd)
		{
			ImGui::OpenPopup("##jb_addlayer");
			g_openAdd = false;
		}
		if (!ImGui::BeginPopup("##jb_addlayer"))
			return;
		ImGui::TextUnformatted(L("Add a layer: what kind?").c_str());
		ImGui::Separator();
		const int order[] = { CdArt::Layer_Image, CdArt::Layer_Gradient, CdArt::Layer_Solid, CdArt::Layer_Crest, CdArt::Layer_Vs, CdArt::Layer_GameCd, CdArt::Layer_Disc };
		for (int type : order)
		{
			ImGui::PushID(type);
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float rowW = 440.0f * em, rowH = 38.0f * em;
			if (ImGui::Selectable("##t", false, 0, ImVec2(rowW, rowH)))
			{
				AddOfType(type, cd);
				ImGui::CloseCurrentPopup();
			}
			Layer sample = CdArt::NewLayer(type, CharacterOf(cd));
			ImDrawList* draw = ImGui::GetWindowDrawList();
			DrawTypeIcon(draw, sample, ImVec2(p.x + 2 * em, p.y + 5 * em), ImVec2(p.x + 38 * em, p.y + 33 * em));
			draw->AddText(ImVec2(p.x + 46 * em, p.y + 3 * em), LabUi::Text(), L(CdArt::TypeName(type)).c_str());
			LabUi::TextEllipsis(draw, ImVec2(p.x + 46 * em, p.y + 19 * em), p.x + rowW, L(TypeHint(type)).c_str(), LabUi::Soft());
			ImGui::PopID();
		}
		ImGui::EndPopup();
	}

	// The layers, top first: eye, picture of the type, name, lock. Drag a row to move it.
	void LayersPanel(float height, const Cd* cd)
	{
		const float em = LabUi::Em();
		ImGuiIO& io = ImGui::GetIO();
		if (LabUi::IconTextButton("##add", LabUi::Icon_Plus, L("Add layer").c_str(), true))
			g_openAdd = true;
		ImGui::SameLine();
		const int n = (int)g_design.layers.size();
		const bool has = g_sel >= 0 && g_sel < n;
		ImGui::BeginDisabled(!has || g_sel >= n - 1);
		if (ImGui::ArrowButton("##up", ImGuiDir_Up)) MoveLayer(g_sel, g_sel + 1);
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) LabUi::ItemTip(L("Move it up (over the layer above)").c_str());
		ImGui::SameLine(0, 2.0f * em);
		ImGui::BeginDisabled(!has || g_sel <= 0);
		if (ImGui::ArrowButton("##down", ImGuiDir_Down)) MoveLayer(g_sel, g_sel - 1);
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) LabUi::ItemTip(L("Move it down (under the layer below)").c_str());
		ImGui::SameLine();
		if (LabUi::Button(L("Duplicate").c_str(), false, !has)) DuplicateLayer(g_sel);
		ImGui::SameLine();
		if (LabUi::IconButton("##del", LabUi::Icon_Trash, ImGui::GetFrameHeight(), LabUi::Bad(), L("Delete this layer (Ctrl+Z brings it back)").c_str(), true, !has))
			DeleteLayer(g_sel);

		const float rowH = 30.0f * em;
		ImGui::BeginChild("##layers", ImVec2(0, height), ImGuiChildFlags_Borders);
		if (n == 0)
			LabUi::Hint(L("No layers yet: only the frame. Add one to start.").c_str());
		const ImVec2 top = ImGui::GetCursorScreenPos();   // row 0's top (moves with the scroll)
		const float rowW = ImGui::GetContentRegionAvail().x;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		int clickSelect = -1;
		ImGuiListClipper clipper;
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.0f));
		if (g_scrollToSel && g_sel >= 0 && g_sel < n)
		{
			// Into view: the selected row (display row n - 1 - g_sel).
			const float y = (n - 1 - g_sel) * rowH, h = ImGui::GetWindowHeight();
			if (y < ImGui::GetScrollY() || y + rowH > ImGui::GetScrollY() + h)
				ImGui::SetScrollY((std::max)(0.0f, y - h * 0.4f));
		}
		g_scrollToSel = false;
		clipper.Begin(n, rowH);
		while (clipper.Step())
			for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r)
			{
				const int i = n - 1 - r;
				Layer& l = g_design.layers[i];
				ImGui::PushID(i);
				const ImVec2 p = ImGui::GetCursorScreenPos();
				const bool selected = i == g_sel;
				// The row itself (select, drag); the eye and the lock over it.
				ImGui::SetNextItemAllowOverlap();
				ImGui::InvisibleButton("##row", ImVec2(rowW, rowH));
				const bool hov = ImGui::IsItemHovered();
				if (ImGui::IsItemActivated()) clickSelect = i;
				if (ImGui::IsItemActive() && g_rowDrag < 0 && std::fabs(ImGui::GetMouseDragDelta(0).y) > 5.0f * em && !l.locked)
					g_rowDrag = i;
				if (hov && ImGui::IsMouseDoubleClicked(0))
				{
					g_renaming = i;
					strncpy_s(g_rename, LayerName(l).c_str(), _TRUNCATE);
				}
				draw->AddRectFilled(p, ImVec2(p.x + rowW, p.y + rowH - 1.0f * em),
					selected ? LabUi::Accent(0.28f) : (hov ? LabUi::RowHover() : LabUi::Row(0.6f)), 3.0f * em);
				const float faded = l.visible ? 1.0f : 0.45f;
				// Eye.
				ImGui::SetCursorScreenPos(ImVec2(p.x + 2.0f * em, p.y + 3.0f * em));
				if (ImGui::InvisibleButton("##eye", ImVec2(24.0f * em, rowH - 6.0f * em))) l.visible = !l.visible;
				if (ImGui::IsItemHovered()) LabUi::ItemTip(l.visible ? L("Shown. Click to hide it.").c_str() : L("Hidden. Click to show it.").c_str());
				{
					const ImVec2 c(p.x + 14.0f * em, p.y + rowH * 0.5f);
					LabUi::DrawIcon(draw, LabUi::Icon_Eye, c, 16.0f * em, l.visible ? LabUi::Text() : LabUi::Faint());
					if (!l.visible) draw->AddLine(ImVec2(c.x - 7 * em, c.y + 6 * em), ImVec2(c.x + 7 * em, c.y - 6 * em), LabUi::Faint(), 1.5f * em);
				}
				// Type picture and name.
				DrawTypeIcon(draw, l, ImVec2(p.x + 30.0f * em, p.y + 4.0f * em), ImVec2(p.x + 66.0f * em, p.y + rowH - 5.0f * em));
				const float nameX = p.x + 72.0f * em, lockX = p.x + rowW - 26.0f * em;
				if (g_renaming == i)
				{
					ImGui::SetCursorScreenPos(ImVec2(nameX, p.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
					ImGui::SetNextItemWidth(lockX - nameX - 4.0f * em);
					ImGui::SetKeyboardFocusHere();
					const bool done = ImGui::InputText("##rename", g_rename, sizeof(g_rename), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
					if (done || (!ImGui::IsItemActive() && ImGui::IsMouseClicked(0) && !ImGui::IsItemHovered()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
					{
						if (!ImGui::IsKeyPressed(ImGuiKey_Escape))
						{
							const std::string typed = g_rename;
							// Typing the name it shows anyway keeps it automatic.
							Layer probe = l;
							probe.name.clear();
							l.name = typed == LayerName(probe) ? std::string() : typed;
						}
						g_renaming = -1;
					}
				}
				else
					LabUi::TextEllipsis(draw, ImVec2(nameX, p.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f), lockX - 4.0f * em, LayerName(l).c_str(),
						l.visible ? LabUi::Text() : LabUi::Faint());
				// Lock.
				ImGui::SetCursorScreenPos(ImVec2(lockX, p.y + 3.0f * em));
				if (ImGui::InvisibleButton("##lock", ImVec2(22.0f * em, rowH - 6.0f * em))) l.locked = !l.locked;
				const bool lockHov = ImGui::IsItemHovered();
				if (lockHov) LabUi::ItemTip(l.locked ? L("Locked: it cannot be moved on the picture. Click to unlock it.").c_str() : L("Click to lock it in place.").c_str());
				if (l.locked || lockHov || hov)
					DrawPadlock(draw, ImVec2(lockX + 11.0f * em, p.y + rowH * 0.5f), 16.0f * em, l.locked ? LabUi::Text(faded) : LabUi::Faint(), l.locked);
				ImGui::SetCursorScreenPos(p);
				ImGui::Dummy(ImVec2(rowW, rowH));
				ImGui::PopID();
			}
		clipper.End();
		ImGui::PopStyleVar();
		if (clickSelect >= 0 && g_renaming != clickSelect)
			g_sel = clickSelect;
		// Dragging a row: where it would go, and the list scrolling at its ends.
		if (g_rowDrag >= 0)
		{
			if (g_rowDrag >= n) g_rowDrag = -1;
			else if (ImGui::IsMouseDown(0))
			{
				const int slot = (std::max)(0, (std::min)(n, (int)std::floor((io.MousePos.y - top.y) / rowH + 0.5f)));
				g_rowDrop = slot;
				const float y = top.y + slot * rowH - 1.0f * em;
				draw->AddLine(ImVec2(top.x, y), ImVec2(top.x + rowW, y), LabUi::Accent(), 3.0f * em);
				const ImVec2 wmin = ImGui::GetWindowPos(), wsize = ImGui::GetWindowSize();
				if (io.MousePos.y < wmin.y + 16.0f * em) ImGui::SetScrollY(ImGui::GetScrollY() - 6.0f * em);
				if (io.MousePos.y > wmin.y + wsize.y - 16.0f * em) ImGui::SetScrollY(ImGui::GetScrollY() + 6.0f * em);
				ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
			}
			else
			{
				// Slot s = above display row s: index n - s, one less once it is taken out.
				int to = n - g_rowDrop;
				if (g_rowDrag < to) --to;
				MoveLayer(g_rowDrag, to);
				g_rowDrag = -1;
				g_rowDrop = -1;
			}
		}
		ImGui::EndChild();
		AddLayerPopup(cd);
	}

	// ---- Saving --------------------------------------------------------------------------------
	void SaveNow(const Cd* cd, std::string& message)
	{
		Commit();
		// The game's own picture for this CD = no picture of the CD's own.
		if (g_design.mode == CdArt::Mode_Vanilla && g_design.vanilla == PanelSongId(cd))
			JukeboxLibrary::ClearPicture(g_cd);
		else if (!JukeboxLibrary::SetArt(g_cd, g_design))
			message = L("That picture could not be copied.");
		LOG(1, "[Jukebox] CD picture of %s saved: %u layer(s), %s\n", g_cd.c_str(), (unsigned)g_design.layers.size(),
			g_design.mode == CdArt::Mode_Vanilla ? "vanilla" : "custom");
	}

	// "Change this CD's picture?" / "Use the game's picture?": the old and the new side by side.
	bool ConfirmModal(const char* id, const std::string& title, const std::string& body, const std::string& yes, const Cd* cd,
		bool showNew, bool* answeredYes)
	{
		const float em = LabUi::Em();
		*answeredYes = false;
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		SolidPopup solid;
		if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
			return false;
		ImGui::TextUnformatted(title.c_str());
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 440.0f * em);
		LabUi::Hint(body.c_str());
		ImGui::PopTextWrapPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 box(192.0f * em, 96.0f * em);
		ImGui::BeginGroup();
		ImGui::TextDisabled("%s", L("Now").c_str());
		ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::Dummy(box);
		JukeboxUi::DrawCdArt(draw, cd, p, ImVec2(p.x + box.x, p.y + box.y));
		ImGui::EndGroup();
		ImGui::SameLine(0, 16.0f * em);
		ImGui::BeginGroup();
		ImGui::TextDisabled("%s", L("After").c_str());
		p = ImGui::GetCursorScreenPos();
		ImGui::Dummy(box);
		int w = 0, h = 0;
		if (showNew)
		{
			if (ImTextureID tex = CdArt::PreviewPicture(false, &w, &h))
				draw->AddImage(ImTextureRef(tex), p, ImVec2(p.x + box.x, p.y + box.y));
		}
		else
		{
			const int panel = JukeboxUi::PanelOf(cd);
			if (panel >= 0) MusicCatalog::DrawArt(draw, panel, p, ImVec2(p.x + box.x, p.y + box.y));
		}
		ImGui::EndGroup();
		ImGui::Dummy(ImVec2(0, 6.0f * em));
		const std::string no = L("Cancel");
		const float buttons = ImGui::CalcTextSize(yes.c_str()).x + ImGui::CalcTextSize(no.c_str()).x + 40.0f * em;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, ImGui::GetContentRegionAvail().x - buttons));
		if (LabUi::Button(no.c_str()) || g_testConfirm == 2 || ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			g_testConfirm = 0;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (LabUi::Button(yes.c_str(), true) || g_testConfirm == 1)
		{
			g_testConfirm = 0;
			*answeredYes = true;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
		return true;
	}

	// ---- Exporting -----------------------------------------------------------------------------
	void StartExport(const std::string& key, const std::string& path)
	{
		const Cd* cd = JukeboxLibrary::FindCd(key);
		if (!cd || path.empty()) return;
		auto job = std::make_shared<ExportJob>();
		job->path = path;
		std::vector<unsigned int> shared;
		int sw = 0, sh = 0;
		const bool isShared = cd->shared && MusicShare::ArtPixels(key.substr(7), shared, &sw, &sh);
		Design d;
		if (!isShared && !JukeboxLibrary::ArtOf(key, d))
			d = CdArt::LikeGame(PanelSongId(cd));
		g_export = job;
		try
		{
			std::thread([job, d, isShared, shared, sw, sh] {
				std::vector<unsigned int> px = shared;
				int w = sw, h = sh;
				const bool ok = isShared ? true : CdArt::ComposeFull(d, px, &w, &h);
				job->state = ok && CdArt::WritePng(job->path, px, w, h) ? 1 : 2;
				LOG(1, "[Jukebox] CD picture exported to %s: %s\n", job->path.c_str(), job->state == 1 ? "saved" : "FAILED");
			}).detach();
		}
		catch (...) { job->state = 2; }
	}

	std::string SafeFileName(const std::string& title)
	{
		std::string out;
		for (char ch : title)
			out += strchr("\\/:*?\"<>|", ch) || (unsigned char)ch < 32 ? '_' : ch;
		return out.empty() ? std::string("CD") : out;
	}

	// ---- Test commands -------------------------------------------------------------------------
	int TypeFromName(const std::string& s)
	{
		const char* names[] = { "solid", "gradient", "crest", "vs", "image", "cd", "disc" };
		for (int t = 0; t < CdArt::Layer_Count; ++t)
			if (s == names[t] || (s == "grad" && t == CdArt::Layer_Gradient) || (s == "img" && t == CdArt::Layer_Image)) return t;
		return -1;
	}

	void RegisterTestCommands()
	{
		static bool registered = false;
		if (registered || !TestLink::TestCopy()) return;
		registered = true;
		// "jukebox.compose <cd key>": the editor, open on that CD (with the Jukebox open).
		TestLink::RegisterCommand("jukebox.compose", [](const std::string& key) { Open(key); });
		// "jukebox.composeset <design text>": the draft, as CdArt::Design::Serialize writes it.
		TestLink::RegisterCommand("jukebox.composeset", [](const std::string& text) {
			Design d;
			if (Design::Parse(text, d)) { g_design = d; g_sel = (int)d.layers.size() - 1; }
		});
		// "jukebox.composeimg [bg|front] <path>": an image layer, as if chosen in the dialog.
		TestLink::RegisterCommand("jukebox.composeimg", [](const std::string& args) {
			std::string path = args;
			if (path.rfind("bg ", 0) == 0) path = path.substr(3);
			else if (path.rfind("front ", 0) == 0) path = path.substr(6);
			TakeImage(-1, path);
		});
		TestLink::RegisterCommand("jukebox.composesave", [](const std::string&) { g_testSave = true; });
		TestLink::RegisterCommand("jukebox.composecancel", [](const std::string&) { g_testCancel = true; });
		// "jukebox.confirm yes|no": answers the confirmation on screen.
		TestLink::RegisterCommand("jukebox.confirm", [](const std::string& a) { g_testConfirm = a == "yes" ? 1 : 2; });
		// "jukebox.composemode custom|vanilla", "jukebox.composevanilla <song id>".
		TestLink::RegisterCommand("jukebox.composemode", [](const std::string& a) { g_design.mode = a == "vanilla" ? CdArt::Mode_Vanilla : CdArt::Mode_Custom; });
		TestLink::RegisterCommand("jukebox.composevanilla", [](const std::string& a) { g_design.mode = CdArt::Mode_Vanilla; g_design.vanilla = (int)strtol(a.c_str(), nullptr, 0); });
		// "jukebox.composesearch <text>": the Vanilla CD grid's search.
		TestLink::RegisterCommand("jukebox.composesearch", [](const std::string& a) { strncpy_s(g_search, a.c_str(), _TRUNCATE); });
		// "jukebox.layeradd <solid|gradient|crest|vs|image|cd|disc> [image path | song id | character]".
		TestLink::RegisterCommand("jukebox.layeradd", [](const std::string& args) {
			const size_t sp = args.find(' ');
			const int type = TypeFromName(args.substr(0, sp));
			const std::string arg = sp == std::string::npos ? std::string() : args.substr(sp + 1);
			if (type < 0) return;
			Layer l = CdArt::NewLayer(type, type == CdArt::Layer_Crest && !arg.empty() ? atoi(arg.c_str()) : CharacterOf(JukeboxLibrary::FindCd(g_cd)));
			if (type == CdArt::Layer_Image) l.image = arg;
			if (type == CdArt::Layer_GameCd) l.song = arg.empty() ? PanelSongId(JukeboxLibrary::FindCd(g_cd)) : (int)strtol(arg.c_str(), nullptr, 0);
			AddLayer(l);
		});
		TestLink::RegisterCommand("jukebox.layersel", [](const std::string& a) { g_sel = atoi(a.c_str()); ClampSelection(); });
		// "jukebox.layerset <k=v;k=v>": fields of the selected layer, as Serialize names them
		// (op, clip, x, y, sx, sy, a, k, c, g, st, ch, cd, img, vis, lock, nm).
		TestLink::RegisterCommand("jukebox.layerset", [](const std::string& fields) {
			Layer* l = Selected();
			if (!l) return;
			Design one;
			one.layers.push_back(*l);
			std::string text = one.Serialize();
			size_t s = 0;
			while (s < fields.size())
			{
				size_t e = fields.find(';', s);
				if (e == std::string::npos) e = fields.size();
				text += ";0." + fields.substr(s, e - s);
				s = e + 1;
			}
			Design parsed;
			if (Design::Parse(text, parsed) && parsed.layers.size() == 1) *l = parsed.layers[0];
		});
		// "jukebox.layerdrag <move|rot|skewn|skews|n|s|e|w|ne|nw|se|sw> x0 y0 x1 y1 [shift] [alt]":
		// a drag on the canvas, in panel pixels (512x256), through the same code as the mouse.
		TestLink::RegisterCommand("jukebox.layerdrag", [](const std::string& args) {
			char op[16] = {};
			float x0, y0, x1, y1;
			if (sscanf_s(args.c_str(), "%15s %f %f %f %f", op, (unsigned)sizeof(op), &x0, &y0, &x1, &y1) != 5) return;
			Layer* l = Selected();
			if (!l) return;
			Drag d;
			d.from = ImVec2(x0, y0);
			d.start = l->t;
			d.layer = g_sel;
			const std::string o = op;
			if (o == "move") d.op = Op_Move;
			else if (o == "rot") d.op = Op_Rotate;
			else if (o == "skewn" || o == "skews") { d.op = Op_Skew; d.hy = o == "skewn" ? -1 : 1; }
			else
			{
				d.op = Op_Scale;
				d.hy = o.find('n') != std::string::npos ? -1 : o.find('s') != std::string::npos ? 1 : 0;
				d.hx = o.find('w') != std::string::npos ? -1 : o.find('e') != std::string::npos ? 1 : 0;
			}
			ApplyDrag(*l, d, ImVec2(x1, y1), args.find("shift") != std::string::npos, args.find("alt") != std::string::npos);
			LOG(1, "[TestLink] layer %d %s: x %.3f y %.3f sx %.3f sy %.3f angle %.1f skew %.1f\n", g_sel, op, l->t.x, l->t.y, l->t.sx, l->t.sy, l->t.angle, l->t.skew);
		});
		TestLink::RegisterCommand("jukebox.layerorder", [](const std::string& a) {
			int from = 0, to = 0;
			if (sscanf_s(a.c_str(), "%d %d", &from, &to) == 2) MoveLayer(from, to);
		});
		TestLink::RegisterCommand("jukebox.layerdup", [](const std::string&) { DuplicateLayer(g_sel); });
		TestLink::RegisterCommand("jukebox.layerdel", [](const std::string&) { DeleteLayer(g_sel); });
		TestLink::RegisterCommand("jukebox.undo", [](const std::string&) { Undo(); });
		TestLink::RegisterCommand("jukebox.redo", [](const std::string&) { Redo(); });
		// "jukebox.viewzoom <z>": the canvas' zoom (0 = fit).
		TestLink::RegisterCommand("jukebox.viewzoom", [](const std::string& a) { g_viewZoom = (float)atof(a.c_str()); });
		// "jukebox.composestress <n> [image path]": n more layers of every kind, spread around.
		TestLink::RegisterCommand("jukebox.composestress", [](const std::string& args) {
			int n = atoi(args.c_str());
			const size_t sp = args.find(' ');
			const std::string image = sp == std::string::npos ? std::string() : args.substr(sp + 1);
			for (int i = 0; i < n; ++i)
			{
				const int kinds[] = { CdArt::Layer_Gradient, CdArt::Layer_Crest, CdArt::Layer_Image, CdArt::Layer_Solid, CdArt::Layer_Vs };
				int type = kinds[i % 5];
				if (type == CdArt::Layer_Image && image.empty()) type = CdArt::Layer_Crest;
				Layer l = CdArt::NewLayer(type, i % 36);
				l.image = type == CdArt::Layer_Image ? image : std::string();
				l.opacity = type == CdArt::Layer_Solid ? 0.04f : 0.35f;
				l.t.x = ((i * 37) % 100 - 50) / 120.0f;
				l.t.y = ((i * 53) % 100 - 50) / 120.0f;
				l.t.sx = l.t.sy = 0.25f + (i % 7) * 0.08f;
				l.t.angle = (float)((i * 29) % 360 - 180);
				if (type == CdArt::Layer_Gradient) { l.gradient = i % 2; l.stops = { { 0.0f, 0x00FFFFFFu | ((unsigned)(i * 40) << 8) }, { 1.0f, 0xFF000000u | ((unsigned)(i * 90) << 16) } }; }
				g_design.layers.push_back(l);
			}
			g_design.mode = CdArt::Mode_Custom;
			LOG(1, "[TestLink] composer: %u layers now\n", (unsigned)g_design.layers.size());
		});
		// "jukebox.composeperf": how fast the editor is now.
		TestLink::RegisterCommand("jukebox.composeperf", [](const std::string&) {
			unsigned int ms = 0;
			int composed = 0;
			CdArt::PreviewStats(&ms, &composed);
			LOG(1, "[TestLink] composer perf: %u layers, last preview %u ms (%d layer(s) composed), %.1f fps; the editor's own frame: %.2f ms average, %.2f ms worst over %d frames\n",
				(unsigned)g_design.layers.size(), ms, composed, ImGui::GetIO().Framerate, g_frameCount ? g_frameMsSum / g_frameCount : 0.0, g_frameMsMax, g_frameCount);
			g_frameMsSum = g_frameMsMax = 0.0;
			g_frameCount = 0;
		});
		// "jukebox.usegame <cd key>": the CD menu's "Use the game's picture" (asks).
		TestLink::RegisterCommand("jukebox.usegame", [](const std::string& key) { AskUseGamePicture(key); });
		// "jukebox.exportart <cd key>|<path.png>": "Export the CD's current image" without the dialog.
		TestLink::RegisterCommand("jukebox.exportart", [](const std::string& args) {
			const size_t bar = args.find('|');
			if (bar != std::string::npos) { g_exportFor = args.substr(0, bar); StartExport(g_exportFor, args.substr(bar + 1)); }
		});
		// "jukebox.shareart <cd key>": what a shared song's picture of that CD costs to send.
		TestLink::RegisterCommand("jukebox.shareart", [](const std::string& key) {
			Design d;
			const Cd* cd = JukeboxLibrary::FindCd(key);
			if (!cd) return;
			if (!JukeboxLibrary::ArtOf(key, d)) d = CdArt::LikeGame(PanelSongId(cd));
			std::thread([d, key] {
				LARGE_INTEGER f, a, b, c;
				QueryPerformanceFrequency(&f);
				QueryPerformanceCounter(&a);
				std::vector<unsigned int> px;
				std::vector<unsigned char> wire, back;
				const bool composed = CdArt::ComposeShare(d, px);
				QueryPerformanceCounter(&b);
				const bool encoded = composed && CdArt::EncodeShare(px, MusicCatalog::kShareArtW, MusicCatalog::kShareArtH, wire);
				std::vector<unsigned int> decoded;
				const bool decodes = encoded && CdArt::DecodeShare(wire.data(), wire.size(), MusicCatalog::kShareArtW, MusicCatalog::kShareArtH, decoded);
				QueryPerformanceCounter(&c);
				double err = 0;
				for (size_t i = 0; decodes && i < px.size(); ++i)
					for (int k = 0; k < 32; k += 8) err += std::abs((int)((px[i] >> k) & 0xFF) - (int)((decoded[i] >> k) & 0xFF));
				LOG(1, "[TestLink] share picture of %s (%u layers, %u images): %u bytes sent (raw %u), composed in %.0f ms, encoded+decoded in %.1f ms, mean error %.2f/255\n",
					key.c_str(), (unsigned)d.layers.size(), (unsigned)d.Images().size(), encoded ? (unsigned)wire.size() : 0u,
					(unsigned)(px.size() * 4), (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart, (c.QuadPart - b.QuadPart) * 1000.0 / f.QuadPart,
					decodes ? err / (px.size() * 4.0) : -1.0);
			}).detach();
		});
		// "jukebox.art <cd key>|<design text>": sets a CD's picture without the editor.
		TestLink::RegisterCommand("jukebox.art", [](const std::string& args) {
			const size_t bar = args.find('|');
			Design d;
			if (bar == std::string::npos) return;
			if (args.size() == bar + 1) { JukeboxLibrary::ClearPicture(args.substr(0, bar)); return; }
			if (Design::Parse(args.substr(bar + 1), d))
			{
				const bool set = JukeboxLibrary::SetArt(args.substr(0, bar), d);
				LOG(1, "[TestLink] CD picture %s: %s\n", args.substr(0, bar).c_str(), set ? "set" : "refused");
			}
		});
	}

	// ---- Keys ----------------------------------------------------------------------------------
	void Shortcuts()
	{
		ImGuiIO& io = ImGui::GetIO();
		if (io.WantTextInput) return;
		if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z, false)) { if (io.KeyShift) Redo(); else Undo(); return; }
		if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y, false)) { Redo(); return; }
		if (g_design.mode != CdArt::Mode_Custom) return;
		if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_J, false)) { DuplicateLayer(g_sel); return; }
		if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) { DeleteLayer(g_sel); return; }
		Layer* l = Selected();
		if (!l || l->locked || !l->HasTransform()) return;
		const float step = io.KeyShift ? 10.0f : 1.0f;
		if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) l->t.x -= step / kW;
		if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) l->t.x += step / kW;
		if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) l->t.y -= step / kH;
		if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) l->t.y += step / kH;
	}

	void DrawMenuModals(std::string& message)
	{
		// "Use the game's picture" from the CD's menu.
		if (g_menuAskOpen)
		{
			ImGui::OpenPopup("##jb_usegame_menu");
			g_menuAskOpen = false;
		}
		const Cd* cd = JukeboxLibrary::FindCd(g_menuAskFor);
		bool yes = false;
		if (cd && ConfirmModal("##jb_usegame_menu", L("Use the game's picture?"),
				FormatText(L("\"%s\" goes back to the game's own picture; the picture you made for it is removed.").c_str(), cd->title.c_str()),
				L("Use the game's picture"), cd, false, &yes) && yes)
		{
			JukeboxLibrary::ClearPicture(g_menuAskFor);
			LOG(1, "[Jukebox] CD picture of %s: back to the game's\n", g_menuAskFor.c_str());
		}
		// The export dialog and its result.
		NativeFileDialog::Result result;
		if (NativeFileDialog::Consume(kExportOwner, &result) && result.accepted)
			StartExport(g_exportFor, !result.path.empty() ? result.path : (result.paths.empty() ? std::string() : result.paths[0]));
		if (g_export && g_export->state != 0)
		{
			message = g_export->state == 1 ? FormatText(L("The CD's picture was saved as %s.").c_str(), FileNameOf(g_export->path).c_str())
				: L("The CD's picture could not be saved there.");
			g_export.reset();
		}
	}
}

void Open(const std::string& cdKey)
{
	const Cd* cd = JukeboxLibrary::FindCd(cdKey);
	if (!cd) return;
	g_cd = cdKey;
	if (!JukeboxLibrary::ArtOf(cdKey, g_saved))
		g_saved = CdArt::LikeGame(PanelSongId(cd));
	g_design = g_saved;
	g_sel = (int)g_design.layers.size() - 1;
	g_undo.clear();
	g_redo.clear();
	g_committed = g_design;
	g_committedSel = g_sel;
	g_drag = Drag();
	g_rowDrag = -1;
	g_renaming = -1;
	g_viewZoom = 0.0f;
	g_search[0] = 0;
	++g_gen;
	g_sent = g_design;
	g_openNow = true;
}

void AskUseGamePicture(const std::string& cdKey)
{
	g_menuAskFor = cdKey;
	g_menuAskOpen = true;
}

void ExportImage(const std::string& cdKey)
{
	const Cd* cd = JukeboxLibrary::FindCd(cdKey);
	if (!cd) return;
	NativeFileDialog::Request request;
	request.save = true;
	request.title = L("Export the CD's picture");
	request.filters.push_back({ L("PNG image") + " (*.png)", "*.png" });
	request.defaultExtension = "png";
	request.initialPath = SafeFileName(cd->title) + ".png";
	if (NativeFileDialog::Open(kExportOwner, request))
		g_exportFor = cdKey;
}

namespace { void DrawEditor(std::string& message); }

void Draw(std::string& message)
{
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	DrawEditor(message);
	QueryPerformanceCounter(&b);
	if (ImGui::IsPopupOpen("##jb_composer"))
	{
		const double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
		g_frameMsSum += ms;
		g_frameMsMax = (std::max)(g_frameMsMax, ms);
		++g_frameCount;
	}
}

namespace {
void DrawEditor(std::string& message)
{
	RegisterTestCommands();
	DrawMenuModals(message);
	const float em = LabUi::Em();
	NativeFileDialog::Result result;
	if (NativeFileDialog::Consume(kOwner, &result) && result.accepted)
		TakeImage(g_imageFor, !result.path.empty() ? result.path : (result.paths.empty() ? std::string() : result.paths[0]));

	if (g_openNow)
	{
		ImGui::OpenPopup("##jb_composer");
		g_openNow = false;
	}
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(1080.0f * em, display.x * 0.96f), (std::min)(720.0f * em, display.y * 0.94f));
	ImGui::SetNextWindowSize(size, ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	SolidPopup solid;
	if (!ImGui::BeginPopupModal("##jb_composer", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
		return;
	const Cd* cd = JukeboxLibrary::FindCd(g_cd);
	if (!cd)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}
	ClampSelection();
	// The preview: composed again only when the draft changed.
	if (g_design != g_sent)
	{
		g_sent = g_design;
		++g_gen;
	}
	CdArt::PreviewRequest(g_design, g_gen, g_design.mode == CdArt::Mode_Custom ? (g_drag.op != Op_None ? g_drag.layer : g_sel) : -1);
	const bool custom = g_design.mode == CdArt::Mode_Custom;

	// ---- Top: title and the two modes ------------------------------------------------------
	ImGui::TextUnformatted(FormatText(L("Picture for %s").c_str(), cd->title.c_str()).c_str());
	{
		const std::string a = L("Vanilla CD"), b = L("Custom");
		const char* labels[] = { a.c_str(), b.c_str() };
		int mode = custom ? 1 : 0;
		LabUi::SameLineRight(ImGui::CalcTextSize(a.c_str()).x + ImGui::CalcTextSize(b.c_str()).x + 48.0f * em);
		if (LabUi::Segment("##mode", labels, 2, &mode))
		{
			g_design.mode = mode == 1 ? CdArt::Mode_Custom : CdArt::Mode_Vanilla;
			if (g_design.mode == CdArt::Mode_Vanilla && g_design.vanilla < 0)
				g_design.vanilla = PanelSongId(cd);
			// Custom with nothing in it yet: it starts as the CD looks now.
			if (g_design.mode == CdArt::Mode_Custom && g_design.layers.empty())
			{
				Layer l = CdArt::NewLayer(CdArt::Layer_GameCd, 0);
				l.song = g_design.vanilla >= 0 ? g_design.vanilla : PanelSongId(cd);
				l.clip = false;
				g_design.layers.push_back(l);
				g_sel = 0;
			}
		}
		if (ImGui::IsItemHovered())
			LabUi::ItemTip(L("Vanilla CD: it looks like one of the game's CDs. Custom: make your own from layers.").c_str());
	}
	ImGui::Separator();

	const float footer = ImGui::GetFrameHeightWithSpacing() + 10.0f * em;
	const float bodyH = ImGui::GetContentRegionAvail().y - footer;
	const float sideW = 380.0f * em;
	const float leftW = ImGui::GetContentRegionAvail().x - sideW - 14.0f * em;

	// ---- Left: the picture ---------------------------------------------------------------------
	ImGui::BeginChild("##left", ImVec2(leftW, bodyH));
	if (custom)
	{
		// Toolbar: undo / redo, the view's zoom.
		if (LabUi::IconButton("##undo", LabUi::Icon_Reset, ImGui::GetFrameHeight(), LabUi::Text(), L("Undo (Ctrl+Z)").c_str(), true, g_undo.empty() && g_design == g_committed))
			Undo();
		ImGui::SameLine(0, 4.0f * em);
		if (LabUi::IconButton("##redo", LabUi::Icon_Refresh, ImGui::GetFrameHeight(), LabUi::Text(), L("Redo (Ctrl+Y)").c_str(), true, g_redo.empty()))
			Redo();
		ImGui::SameLine(0, 14.0f * em);
		const float fitZoom = (std::min)((leftW - 72.0f * em) / kW, (bodyH * 0.62f - 72.0f * em) / kH) / em;
		const float zoom = g_viewZoom > 0.0f ? g_viewZoom : fitZoom;
		if (ImGui::Button("-##zoom")) g_viewZoom = (std::max)(0.25f, zoom / 1.25f);
		ImGui::SameLine(0, 2.0f * em);
		ImGui::Text("%.0f%%", zoom * 100.0f);
		ImGui::SameLine(0, 2.0f * em);
		if (ImGui::Button("+##zoom")) g_viewZoom = (std::min)(8.0f, zoom * 1.25f);
		ImGui::SameLine();
		if (LabUi::Button(L("Fit").c_str())) g_viewZoom = 0.0f;
		ImGui::SameLine();
		if (LabUi::Button(L("100%").c_str())) g_viewZoom = 1.0f;
		if (ImGui::IsItemHovered()) LabUi::ItemTip(L("Ctrl + mouse wheel on the picture zooms too.").c_str());
		ImGui::SameLine();
		if (ImGui::Button((L("Start from...") + "##startfrom").c_str()))
			ImGui::OpenPopup("##startfrom");
		if (ImGui::BeginPopup("##startfrom"))
		{
			if (ImGui::Selectable(L("The game's CD").c_str()))
			{
				g_design.layers.clear();
				Layer l = CdArt::NewLayer(CdArt::Layer_GameCd, 0);
				l.song = PanelSongId(cd);
				l.clip = false;
				g_design.layers.push_back(l);
				g_sel = 0;
			}
			if (ImGui::IsItemHovered()) LabUi::ItemTip(L("This song's own picture from the game, to change from there.").c_str());
			if (ImGui::Selectable(L("Like a character CD").c_str()))
			{
				const Layer* main = g_design.MainImage();
				const std::string image = main ? main->image : std::string();
				g_design.layers = CdArt::LikeCharacter(CharacterOf(cd), image).layers;
				g_sel = (int)g_design.layers.size() - 1;
			}
			if (ImGui::IsItemHovered()) LabUi::ItemTip(L("Laid out like Rebellion III's CD: the disc in a character's colour, their crest, your picture in front.").c_str());
			if (ImGui::Selectable(L("Plain disc").c_str()))
			{
				const Layer* main = g_design.MainImage();
				Design d = main ? CdArt::FromPicture(main->image, 1.0f, 0.0f, 0.0f) : Design();
				if (!main) { Layer disc = CdArt::NewLayer(CdArt::Layer_Disc, 0); disc.colour = 0xFFFFFFFFu; d.layers.push_back(disc); }
				g_design.layers = d.layers;
				g_sel = (int)g_design.layers.size() - 1;
			}
			if (ImGui::IsItemHovered()) LabUi::ItemTip(L("The game's disc with your picture in it.").c_str());
			if (ImGui::Selectable(L("Empty").c_str()))
			{
				g_design.layers.clear();
				g_sel = -1;
			}
			ImGui::EndPopup();
		}
	}
	else
		ImGui::TextDisabled("%s", L("How this CD will look:").c_str());
	const float canvasH = (std::max)(200.0f * em, ImGui::GetContentRegionAvail().y - 132.0f * em);
	DrawCanvas(ImGui::GetContentRegionAvail().x, canvasH, custom);
	ImGui::TextUnformatted(L("As the Jukebox shows it").c_str());
	DrawSizes();
	ImGui::EndChild();

	// ---- Right: layers and their options, or the game's CDs ------------------------------
	ImGui::SameLine(0, 14.0f * em);
	ImGui::BeginChild("##side", ImVec2(sideW, bodyH));
	if (custom)
	{
		SectionTitle(L("Layers").c_str());
		LayersPanel((std::max)(120.0f * em, bodyH * 0.36f), cd);
		LabUi::Hint(L("Top of the list = in front. The game's frame is always over every layer.").c_str());
		SectionTitle(L("Layer options").c_str());
		ImGui::BeginChild("##props", ImVec2(0, 0));
		PropertiesPanel(cd);
		ImGui::EndChild();
	}
	else
	{
		SectionTitle(L("The game's CDs").c_str());
		const int picked = GameCdGrid("##vanilla", g_search, sizeof(g_search), g_design.vanilla, 168.0f * em, 0.0f);
		if (picked >= 0) g_design.vanilla = picked;
	}
	ImGui::EndChild();

	Shortcuts();

	// ---- Bottom ----------------------------------------------------------------------------------
	ImGui::Separator();
	if (LabUi::Button(L("Use the game's picture").c_str(), false, !JukeboxLibrary::HasArt(g_cd)))
		g_askGame = true;
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		LabUi::ItemTip(JukeboxLibrary::HasArt(g_cd) ? L("Take this CD's own picture away: it shows the game's again (asks first).").c_str()
			: L("This CD already shows the game's picture.").c_str());
	if (custom)
	{
		ImGui::SameLine();
		ImGui::TextDisabled("%s", FormatText(L("%d layer(s)").c_str(), (int)g_design.layers.size()).c_str());
	}
	const std::string save = L("Save"), cancel = L("Cancel");
	LabUi::SameLineRight(ImGui::CalcTextSize(save.c_str()).x + ImGui::CalcTextSize(cancel.c_str()).x + 40.0f * em);
	bool close = false;
	if (LabUi::Button(cancel.c_str()) || g_testCancel)
	{
		g_testCancel = false;
		close = true;
	}
	ImGui::SameLine();
	if (LabUi::Button(save.c_str(), true) || g_testSave)
	{
		g_testSave = false;
		Commit();
		const bool same = g_design == g_saved || (g_design.mode == CdArt::Mode_Vanilla && g_saved.mode == CdArt::Mode_Vanilla && g_design.vanilla == g_saved.vanilla);
		if (same)
			close = true;
		else
			g_askSave = true;
	}

	// Confirmations.
	if (g_askSave) { ImGui::OpenPopup("##jb_confirm_save"); g_askSave = false; }
	if (g_askGame) { ImGui::OpenPopup("##jb_confirm_game"); g_askGame = false; }
	bool yes = false;
	if (ConfirmModal("##jb_confirm_save", L("Change this CD's picture?"),
			FormatText(L("\"%s\" will show the new picture everywhere: the shelf, Now playing, and for the players you share it with.").c_str(), cd->title.c_str()),
			L("Change it"), cd, true, &yes) && yes)
	{
		SaveNow(cd, message);
		close = true;
	}
	if (ConfirmModal("##jb_confirm_game", L("Use the game's picture?"),
			FormatText(L("\"%s\" goes back to the game's own picture; the picture you made for it is removed.").c_str(), cd->title.c_str()),
			L("Use the game's picture"), cd, false, &yes) && yes)
	{
		JukeboxLibrary::ClearPicture(g_cd);
		LOG(1, "[Jukebox] CD picture of %s: back to the game's\n", g_cd.c_str());
		close = true;
	}

	DrawCdPicker();
	// A change is one undo step once nothing is being dragged or typed.
	if (!ImGui::IsAnyItemActive() && g_drag.op == Op_None && g_rowDrag < 0)
		Commit();
	if (close)
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}
}
}
