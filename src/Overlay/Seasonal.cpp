#include "Seasonal.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Overlay/Widget/LabUi.h"
#include "Palette/PaletteThumbnails.h"

#include "imgui_internal.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace Seasonal
{
namespace
{
	// Read once, at load.
	bool g_init = false;
	Theme g_dateTheme = Theme_None;
	int g_year = 0;             // the year the New Year look celebrates
	bool g_december = false;    // the PC date is in December (the New Year look counts down)
	int g_anniversaryYears = 0; // how old BBCF on Steam is this year

	Theme g_theme = Theme_None; // this frame
	Theme g_appliedColours = Theme_None;
	ImVec4 g_normalColours[ImGuiCol_COUNT];

	// The greeting: armed at load for today's festivity, or for midnight when it is the eve.
	Theme g_greetKind = Theme_None;
	int g_greetYear = 0;
	ULONGLONG g_greetAt = 0;    // GetTickCount64 at which it fires; 0 = nothing armed
	bool g_greetDue = false;    // fired, waiting for a screen to show it on
	bool g_modalOpen = false;
	bool g_modalJustOpened = false;
	double g_modalSince = 0;

	const float kPi = 3.14159265f;
	const int kBbcfSteamYear = 2017;   // BBCF came out on Steam on Apr 26, 2017

	// A small integer hash, so every flake, bulb and drift bump has fixed properties without
	// keeping any state.
	unsigned Hash(unsigned x)
	{
		x ^= x >> 16; x *= 0x7feb352dU;
		x ^= x >> 15; x *= 0x846ca68bU;
		x ^= x >> 16;
		return x;
	}
	float Rand01(unsigned& state)
	{
		state = Hash(state + 0x9E3779B9U);
		return (state & 0xFFFFFF) / (float)0x1000000;
	}

	ImU32 Rgba(int r, int g, int b, float a = 1.0f)
	{
		return IM_COL32(r, g, b, (int)(255 * (std::max)(0.0f, (std::min)(1.0f, a))));
	}
	ImU32 WithAlpha(ImU32 c, float a)
	{
		ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
		v.w *= a;
		return ImGui::ColorConvertFloat4ToU32(v);
	}

	// Each look's colours. primary takes the place of the mod's blue (buttons, title bars,
	// sliders, progress bars), secondary is for headers and tabs, check for check marks and the
	// nav cursor. Text, scrollbars and plain borders keep their usual greys so nothing reads
	// differently.
	struct Colours
	{
		ImVec4 primary, primaryHi, secondary, check;
		ImVec4 windowBg, popupBg, border, frameBg, titleBg, titleActive, titleCollapsed;
		ImVec4 tab, tabSelected, tabDimmed, tabDimmedSelected, tableHeader, link;
		float accentHue, accentMinSat;   // for Accent(): what a blue accent becomes
	};

	const Colours& ColoursOf(Theme theme)
	{
		static const Colours kChristmas = {
			ImVec4(0.80f, 0.16f, 0.20f, 1), ImVec4(0.95f, 0.30f, 0.26f, 1), ImVec4(0.15f, 0.52f, 0.28f, 1), ImVec4(1.00f, 0.80f, 0.32f, 1),
			ImVec4(0.075f, 0.055f, 0.055f, 1), ImVec4(0.09f, 0.065f, 0.065f, 1), ImVec4(0.62f, 0.45f, 0.22f, 0.45f), ImVec4(0.42f, 0.10f, 0.12f, 0.54f),
			ImVec4(0.28f, 0.05f, 0.07f, 1), ImVec4(0.56f, 0.09f, 0.12f, 1), ImVec4(0.20f, 0.03f, 0.05f, 0.51f),
			ImVec4(0.12f, 0.32f, 0.19f, 0.86f), ImVec4(0.17f, 0.45f, 0.27f, 1), ImVec4(0.07f, 0.14f, 0.10f, 0.97f), ImVec4(0.12f, 0.29f, 0.18f, 1),
			ImVec4(0.24f, 0.10f, 0.10f, 1), ImVec4(1.00f, 0.55f, 0.50f, 1), 0.985f, 0.62f };
		// Pastel lavender and mint.
		static const Colours kEaster = {
			ImVec4(0.58f, 0.44f, 0.84f, 1), ImVec4(0.72f, 0.58f, 0.95f, 1), ImVec4(0.28f, 0.66f, 0.50f, 1), ImVec4(1.00f, 0.88f, 0.42f, 1),
			ImVec4(0.068f, 0.062f, 0.082f, 1), ImVec4(0.085f, 0.078f, 0.10f, 1), ImVec4(0.78f, 0.68f, 0.92f, 0.40f), ImVec4(0.30f, 0.22f, 0.46f, 0.54f),
			ImVec4(0.21f, 0.15f, 0.32f, 1), ImVec4(0.42f, 0.30f, 0.64f, 1), ImVec4(0.15f, 0.10f, 0.24f, 0.51f),
			ImVec4(0.17f, 0.36f, 0.29f, 0.86f), ImVec4(0.24f, 0.52f, 0.41f, 1), ImVec4(0.09f, 0.16f, 0.13f, 0.97f), ImVec4(0.16f, 0.32f, 0.26f, 1),
			ImVec4(0.20f, 0.15f, 0.28f, 1), ImVec4(0.80f, 0.70f, 1.00f, 1), 0.76f, 0.40f };
		// Gold on deep purple, a birthday.
		static const Colours kAnniversary = {
			ImVec4(0.86f, 0.62f, 0.16f, 1), ImVec4(1.00f, 0.76f, 0.28f, 1), ImVec4(0.46f, 0.26f, 0.70f, 1), ImVec4(1.00f, 0.86f, 0.40f, 1),
			ImVec4(0.068f, 0.058f, 0.082f, 1), ImVec4(0.085f, 0.072f, 0.10f, 1), ImVec4(0.85f, 0.66f, 0.28f, 0.42f), ImVec4(0.42f, 0.30f, 0.08f, 0.54f),
			ImVec4(0.24f, 0.13f, 0.34f, 1), ImVec4(0.45f, 0.24f, 0.64f, 1), ImVec4(0.17f, 0.09f, 0.25f, 0.51f),
			ImVec4(0.27f, 0.16f, 0.40f, 0.86f), ImVec4(0.40f, 0.24f, 0.60f, 1), ImVec4(0.13f, 0.08f, 0.19f, 0.97f), ImVec4(0.27f, 0.17f, 0.40f, 1),
			ImVec4(0.24f, 0.15f, 0.30f, 1), ImVec4(1.00f, 0.80f, 0.45f, 1), 0.11f, 0.65f };
		// Pumpkin orange and witch purple, lime check marks.
		static const Colours kHalloween = {
			ImVec4(0.92f, 0.46f, 0.10f, 1), ImVec4(1.00f, 0.60f, 0.22f, 1), ImVec4(0.42f, 0.22f, 0.58f, 1), ImVec4(0.62f, 0.92f, 0.22f, 1),
			ImVec4(0.060f, 0.050f, 0.070f, 1), ImVec4(0.075f, 0.062f, 0.085f, 1), ImVec4(0.60f, 0.36f, 0.14f, 0.45f), ImVec4(0.42f, 0.18f, 0.05f, 0.54f),
			ImVec4(0.20f, 0.09f, 0.24f, 1), ImVec4(0.50f, 0.20f, 0.05f, 1), ImVec4(0.14f, 0.06f, 0.17f, 0.51f),
			ImVec4(0.24f, 0.13f, 0.34f, 0.86f), ImVec4(0.36f, 0.19f, 0.50f, 1), ImVec4(0.11f, 0.06f, 0.15f, 0.97f), ImVec4(0.23f, 0.12f, 0.32f, 1),
			ImVec4(0.22f, 0.11f, 0.08f, 1), ImVec4(1.00f, 0.66f, 0.35f, 1), 0.07f, 0.70f };
		switch (theme)
		{
		case Theme_Easter: return kEaster;
		case Theme_Anniversary: return kAnniversary;
		case Theme_Halloween: return kHalloween;
		default: return kChristmas;   // Christmas and New Year
		}
	}

	void ApplyColours(ImGuiStyle& style, Theme theme)
	{
		const Colours& k = ColoursOf(theme);
		ImVec4* c = style.Colors;
		auto a = [](ImVec4 v, float alpha) { v.w = alpha; return v; };
		c[ImGuiCol_WindowBg] = a(k.windowBg, g_normalColours[ImGuiCol_WindowBg].w);
		c[ImGuiCol_PopupBg] = a(k.popupBg, g_normalColours[ImGuiCol_PopupBg].w);
		c[ImGuiCol_Border] = k.border;
		c[ImGuiCol_FrameBg] = k.frameBg;
		c[ImGuiCol_FrameBgHovered] = a(k.primary, 0.40f);
		c[ImGuiCol_FrameBgActive] = a(k.primary, 0.67f);
		c[ImGuiCol_TitleBg] = k.titleBg;
		c[ImGuiCol_TitleBgActive] = k.titleActive;
		c[ImGuiCol_TitleBgCollapsed] = k.titleCollapsed;
		c[ImGuiCol_CheckMark] = k.check;
		c[ImGuiCol_SliderGrab] = ImVec4((k.primary.x + k.primaryHi.x) * 0.5f, (k.primary.y + k.primaryHi.y) * 0.5f, (k.primary.z + k.primaryHi.z) * 0.5f, 1);
		c[ImGuiCol_SliderGrabActive] = k.primaryHi;
		c[ImGuiCol_Button] = a(k.primary, 0.40f);
		c[ImGuiCol_ButtonHovered] = a(k.primary, 1.0f);
		c[ImGuiCol_ButtonActive] = k.primaryHi;
		c[ImGuiCol_Header] = a(k.secondary, 0.31f);
		c[ImGuiCol_HeaderHovered] = a(k.secondary, 0.80f);
		c[ImGuiCol_HeaderActive] = a(k.secondary, 1.0f);
		c[ImGuiCol_SeparatorHovered] = a(k.primary, 0.78f);
		c[ImGuiCol_SeparatorActive] = a(k.primaryHi, 1.0f);
		c[ImGuiCol_ResizeGrip] = a(k.primary, 0.20f);
		c[ImGuiCol_ResizeGripHovered] = a(k.primary, 0.67f);
		c[ImGuiCol_ResizeGripActive] = a(k.primary, 0.95f);
		c[ImGuiCol_InputTextCursor] = c[ImGuiCol_Text];
		c[ImGuiCol_TabHovered] = a(k.secondary, 0.80f);
		c[ImGuiCol_Tab] = k.tab;
		c[ImGuiCol_TabSelected] = k.tabSelected;
		c[ImGuiCol_TabSelectedOverline] = k.check;
		c[ImGuiCol_TabDimmed] = k.tabDimmed;
		c[ImGuiCol_TabDimmedSelected] = k.tabDimmedSelected;
		c[ImGuiCol_PlotHistogram] = k.primary;
		c[ImGuiCol_PlotHistogramHovered] = k.primaryHi;
		c[ImGuiCol_TableHeaderBg] = k.tableHeader;
		c[ImGuiCol_TextLink] = k.link;
		c[ImGuiCol_TextSelectedBg] = a(k.primary, 0.40f);
		c[ImGuiCol_DragDropTarget] = k.check;
		c[ImGuiCol_NavCursor] = k.check;
	}

	ImVec2 Rotated(ImVec2 c, float x, float y, float cs, float sn)
	{
		return ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs);
	}

	// Decorate only real windows: a background, not a tooltip or a popup, and either a title bar
	// or the size of a full window (the replay database draws its own header). Small untitled
	// windows are HUD pieces drawn over a match, and stay as they are.
	ImGuiWindow* DecoratedWindow()
	{
		if (g_theme == Theme_None)
			return nullptr;
		ImGuiWindow* w = ImGui::GetCurrentWindowRead();
		if (!w || w->Hidden)
			return nullptr;
		const ImGuiWindowFlags skip = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs |
			ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_ChildWindow;
		if (w->Flags & skip)
			return nullptr;
		// Popups only when they are a whole modal window (Settings), never menus or combos.
		if ((w->Flags & ImGuiWindowFlags_Popup) && !((w->Flags & ImGuiWindowFlags_Modal) && w->Size.x >= 500 && w->Size.y >= 300))
			return nullptr;
		if ((w->Flags & ImGuiWindowFlags_NoTitleBar) && (w->Size.x < 500 || w->Size.y < 300))
			return nullptr;
		return w;
	}

	void DrawStar(ImDrawList* draw, ImVec2 c, float r, ImU32 col)
	{
		ImVec2 outer[5], inner[5];
		for (int i = 0; i < 5; ++i)
		{
			const float ao = -kPi / 2 + i * 2 * kPi / 5;
			const float ai = ao + kPi / 5;
			outer[i] = ImVec2(c.x + cosf(ao) * r, c.y + sinf(ao) * r);
			inner[i] = ImVec2(c.x + cosf(ai) * r * 0.45f, c.y + sinf(ai) * r * 0.45f);
		}
		draw->AddConvexPolyFilled(inner, 5, col);
		for (int i = 0; i < 5; ++i)
			draw->AddTriangleFilled(outer[i], inner[i], inner[(i + 4) % 5], col);
	}

	void DrawPresent(ImDrawList* draw, ImVec2 min, ImVec2 max, ImU32 box, ImU32 ribbon)
	{
		const float w = max.x - min.x, h = max.y - min.y;
		const float rw = (std::max)(1.0f, w * 0.16f);
		draw->AddRectFilled(min, max, box, w * 0.06f);
		draw->AddRectFilled(ImVec2(min.x, min.y), ImVec2(max.x, min.y + h * 0.22f), Rgba(255, 255, 255, 0.10f), w * 0.06f);
		draw->AddRectFilled(ImVec2(min.x + (w - rw) * 0.5f, min.y), ImVec2(min.x + (w + rw) * 0.5f, max.y), ribbon);
		draw->AddRectFilled(ImVec2(min.x, min.y + (h - rw) * 0.45f), ImVec2(max.x, min.y + (h + rw) * 0.45f), ribbon);
		// the bow: two loops on top
		const ImVec2 top(min.x + w * 0.5f, min.y);
		draw->AddEllipseFilled(ImVec2(top.x - w * 0.15f, top.y - h * 0.08f), ImVec2(w * 0.16f, h * 0.10f), ribbon, -0.5f);
		draw->AddEllipseFilled(ImVec2(top.x + w * 0.15f, top.y - h * 0.08f), ImVec2(w * 0.16f, h * 0.10f), ribbon, 0.5f);
		draw->AddCircleFilled(ImVec2(top.x, top.y - h * 0.03f), w * 0.07f, ribbon);
	}


	// Per-character head spots for the seasonal head pieces (Santa hat, bunny ears, party hat, witch
	// hat), placed by hand on each character's thumbnail (palette_thumbnails.bin,
	// 160x200): brim centre x and y as fractions of the thumbnail, width as a fraction of its height,
	// and the lean back in radians. The idle sprites face left, so the floppy tip falls to the right,
	// behind the head. Placed 2026-12-10 on the forehead line over the centre of the skull, with
	// tools/seasonal_hat_preview.py (the same drawing, offline). Indexed by character id.
	struct HatSpot { float x, y, width, tilt; };
	const HatSpot kHats[] = {
		{ 0.444f, 0.140f, 0.125f, 0.12f },   // Ragna
		{ 0.463f, 0.090f, 0.100f, 0.12f },   // Jin
		{ 0.463f, 0.135f, 0.115f, 0.12f },   // Noel
		{ 0.500f, 0.245f, 0.090f, 0.10f },   // Rachel
		{ 0.562f, 0.095f, 0.110f, 0.10f },   // Taokaka
		{ 0.544f, 0.125f, 0.090f, 0.10f },   // Tager
		{ 0.487f, 0.145f, 0.100f, 0.12f },   // Litchi
		{ 0.094f, 0.155f, 0.100f, 0.20f },   // Arakune
		{ 0.450f, 0.180f, 0.120f, 0.15f },   // Bang
		{ 0.475f, 0.045f, 0.100f, 0.08f },   // Carl
		{ 0.400f, 0.125f, 0.110f, 0.35f },   // Hakumen
		{ 0.294f, 0.130f, 0.100f, 0.20f },   // Nu
		{ 0.412f, 0.045f, 0.100f, 0.10f },   // Tsubaki
		{ 0.438f, 0.060f, 0.100f, 0.10f },   // Hazama
		{ 0.319f, 0.090f, 0.110f, 0.15f },   // Mu
		{ 0.475f, 0.100f, 0.110f, 0.12f },   // Makoto
		{ 0.487f, 0.050f, 0.090f, 0.10f },   // Valkenhayn
		{ 0.406f, 0.200f, 0.100f, 0.10f },   // Platinum
		{ 0.481f, 0.060f, 0.100f, 0.10f },   // Relius
		{ 0.362f, 0.100f, 0.100f, 0.15f },   // Izayoi
		{ 0.550f, 0.100f, 0.110f, 0.10f },   // Amane
		{ 0.362f, 0.120f, 0.130f, 0.15f },   // Bullet
		{ 0.412f, 0.100f, 0.090f, 0.12f },   // Azrael
		{ 0.400f, 0.090f, 0.110f, 0.15f },   // Kagura
		{ 0.537f, 0.110f, 0.110f, 0.10f },   // Kokonoe
		{ 0.438f, 0.060f, 0.110f, 0.10f },   // Terumi
		{ 0.494f, 0.095f, 0.110f, 0.12f },   // Celica
		{ 0.338f, 0.105f, 0.110f, 0.15f },   // Lambda
		{ 0.412f, 0.075f, 0.120f, 0.12f },   // Hibiki
		{ 0.356f, 0.085f, 0.055f, 0.25f },   // Nine
		{ 0.512f, 0.125f, 0.110f, 0.12f },   // Naoto
		{ 0.450f, 0.115f, 0.100f, 0.12f },   // Izanami
		{ 0.212f, 0.350f, 0.090f, 0.15f },   // Susanoo
		{ 0.463f, 0.150f, 0.110f, 0.12f },   // Es
		{ 0.300f, 0.175f, 0.100f, 0.12f },   // Mai
		{ 0.475f, 0.140f, 0.130f, 0.10f },   // Jubei
	};


	// A string along the window's top edge: the wire comes up in a loop between anchors on the
	// edge (inside the roof snow or grass at Christmas and Easter, so it has no loose ends), and
	// something hangs at the top of each loop: a bulb, a pumpkin, a pennant. Drawn in two passes
	// around the roof: the wire first (the roof then covers where it goes in), the hangings last.
	struct Lights
	{
		float x0, x1, y, step, rise, scale;
		int segments;
		unsigned seed;
	};

	Lights MakeLights(float x0, float x1, float y, unsigned seed, float scale)
	{
		Lights l;
		l.x0 = x0; l.x1 = x1; l.y = y; l.seed = seed; l.scale = scale;
		l.rise = 7.5f * scale;
		l.segments = (std::max)(1, (int)((x1 - x0) / (24.0f * scale)));
		l.step = (x1 - x0) / l.segments;
		return l;
	}

	void DrawLightWire(ImDrawList* draw, const Lights& l, ImU32 wire)
	{
		for (int i = 0; i < l.segments; ++i)
		{
			const ImVec2 a(l.x0 + i * l.step, l.y), b(l.x0 + (i + 1) * l.step, l.y);
			draw->AddBezierQuadratic(a, ImVec2((a.x + b.x) * 0.5f, l.y - l.rise * 2), b, wire, 1.2f * l.scale, 10);
		}
	}

	float Twinkle(const Lights& l, int i)
	{
		return 0.55f + 0.45f * (0.5f + 0.5f * sinf((float)ImGui::GetTime() * 2.3f + (Hash(l.seed + i) & 255) * 0.05f));
	}

	void DrawLightBulbs(ImDrawList* draw, const Lights& l, bool newYear)
	{
		static const ImU32 kChristmas[] = {
			IM_COL32(235, 60, 60, 255), IM_COL32(255, 205, 70, 255), IM_COL32(70, 200, 100, 255),
			IM_COL32(90, 160, 255, 255), IM_COL32(240, 120, 220, 255),
		};
		static const ImU32 kNewYear[] = {
			IM_COL32(255, 205, 70, 255), IM_COL32(245, 245, 255, 255), IM_COL32(190, 205, 235, 255),
			IM_COL32(255, 160, 60, 255), IM_COL32(120, 175, 255, 255),
		};
		const ImU32* colours = newYear ? kNewYear : kChristmas;
		const float s = l.scale;
		for (int i = 0; i < l.segments; ++i)
		{
			const ImVec2 top(l.x0 + (i + 0.5f) * l.step, l.y - l.rise);   // the top of the loop
			const float twinkle = Twinkle(l, i);
			const ImVec4 col = ImGui::ColorConvertU32ToFloat4(colours[(i + l.seed) % 5]);
			const ImVec2 centre(top.x, top.y + 2.8f * s);
			draw->AddCircleFilled(centre, 5.5f * s, ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, 0.20f * twinkle)));
			draw->AddRectFilled(ImVec2(top.x - 1.2f * s, top.y - 0.5f), ImVec2(top.x + 1.2f * s, top.y + 1.2f * s), IM_COL32(60, 60, 60, 255));
			const float k = twinkle, d = (1 - twinkle) * 0.2f;
			draw->AddEllipseFilled(centre, ImVec2(2.1f * s, 2.8f * s), ImGui::GetColorU32(ImVec4(col.x * k + d, col.y * k + d, col.z * k + d, 1.0f)));
			draw->AddCircleFilled(ImVec2(centre.x - 0.7f * s, centre.y - 0.9f * s), 0.7f * s, Rgba(255, 255, 255, 0.7f * twinkle));
		}
	}

	// A small carved pumpkin: three lobes, a stem, a face lit from inside.
	void DrawPumpkin(ImDrawList* draw, ImVec2 c, float r, float glow)
	{
		const ImU32 orange = IM_COL32(235, 120, 25, 255), dark = IM_COL32(190, 85, 15, 255);
		draw->AddEllipseFilled(ImVec2(c.x - r * 0.42f, c.y), ImVec2(r * 0.62f, r * 0.85f), dark);
		draw->AddEllipseFilled(ImVec2(c.x + r * 0.42f, c.y), ImVec2(r * 0.62f, r * 0.85f), dark);
		draw->AddEllipseFilled(c, ImVec2(r * 0.66f, r * 0.92f), orange);
		draw->AddRectFilled(ImVec2(c.x - r * 0.12f, c.y - r * 1.15f), ImVec2(c.x + r * 0.14f, c.y - r * 0.75f), IM_COL32(90, 110, 40, 255), r * 0.08f);
		if (r < 2.5f)
			return;
		const ImU32 light = ImGui::GetColorU32(ImVec4(1.0f, 0.85f * glow + 0.1f, 0.25f, 1.0f));
		draw->AddTriangleFilled(ImVec2(c.x - r * 0.48f, c.y - r * 0.05f), ImVec2(c.x - r * 0.14f, c.y - r * 0.05f), ImVec2(c.x - r * 0.31f, c.y - r * 0.38f), light);
		draw->AddTriangleFilled(ImVec2(c.x + r * 0.14f, c.y - r * 0.05f), ImVec2(c.x + r * 0.48f, c.y - r * 0.05f), ImVec2(c.x + r * 0.31f, c.y - r * 0.38f), light);
		const ImVec2 mouth[6] = { ImVec2(c.x - r * 0.50f, c.y + r * 0.22f), ImVec2(c.x - r * 0.25f, c.y + r * 0.40f), ImVec2(c.x, c.y + r * 0.26f),
			ImVec2(c.x + r * 0.25f, c.y + r * 0.40f), ImVec2(c.x + r * 0.50f, c.y + r * 0.22f), ImVec2(c.x, c.y + r * 0.58f) };
		draw->AddConcavePolyFilled(mouth, 6, light);
	}

	// Halloween's lights: little jack-o'-lanterns, glowing.
	void DrawPumpkinBulbs(ImDrawList* draw, const Lights& l)
	{
		const float s = l.scale;
		for (int i = 0; i < l.segments; ++i)
		{
			const ImVec2 top(l.x0 + (i + 0.5f) * l.step, l.y - l.rise);
			const float twinkle = Twinkle(l, i);
			const ImVec2 centre(top.x, top.y + 2.6f * s);
			draw->AddCircleFilled(centre, 6.0f * s, Rgba(255, 140, 30, 0.22f * twinkle));
			DrawPumpkin(draw, centre, 3.0f * s, twinkle);
		}
	}

	// The anniversary's bunting: a pennant at the top of each loop.
	void DrawPennants(ImDrawList* draw, const Lights& l)
	{
		static const ImU32 kFlags[] = { IM_COL32(250, 200, 60, 255), IM_COL32(150, 90, 220, 255), IM_COL32(240, 90, 140, 255),
			IM_COL32(80, 170, 240, 255), IM_COL32(250, 250, 250, 255) };
		const float s = l.scale;
		const float t = (float)ImGui::GetTime();
		for (int i = 0; i < l.segments; ++i)
		{
			const ImVec2 top(l.x0 + (i + 0.5f) * l.step, l.y - l.rise);
			const float sway = sinf(t * 1.7f + i * 0.9f) * 0.8f * s;
			draw->AddTriangleFilled(ImVec2(top.x - 3.4f * s, top.y), ImVec2(top.x + 3.4f * s, top.y), ImVec2(top.x + sway, top.y + 6.5f * s),
				kFlags[(i + l.seed) % 5]);
		}
	}

	// Snow lying on the window's top edge, with a few short icicles.
	void DrawRoofSnow(ImDrawList* draw, float x0, float x1, float y, unsigned seed, float scale)
	{
		const ImU32 snow = IM_COL32(246, 248, 255, 255);
		draw->AddRectFilled(ImVec2(x0, y - 1.5f * scale), ImVec2(x1, y + 1.5f * scale), snow, 1.5f * scale);
		unsigned r = seed;
		for (float x = x0 + 3 * scale; x < x1 - 3 * scale; x += 7.0f * scale)
		{
			const float rad = (2.0f + Rand01(r) * 2.2f) * scale;
			draw->AddCircleFilled(ImVec2(x + Rand01(r) * 3 * scale, y - 0.5f * scale), rad, snow, 10);
		}
		r = seed * 7 + 1;
		for (float x = x0 + 18 * scale; x < x1 - 10 * scale; x += (30.0f + Rand01(r) * 40.0f) * scale)
		{
			const float len = (3.0f + Rand01(r) * 4.0f) * scale;
			draw->AddTriangleFilled(ImVec2(x - 1.6f * scale, y + 1.0f * scale), ImVec2(x + 1.6f * scale, y + 1.0f * scale),
				ImVec2(x + 0.3f * scale, y + 1.0f * scale + len), IM_COL32(220, 235, 255, 220));
		}
	}

	void DrawEgg(ImDrawList* draw, ImVec2 c, float rx, float ry, ImU32 colour, ImU32 band, float rot = 0)
	{
		draw->AddEllipseFilled(c, ImVec2(rx, ry), colour, rot, 16);
		if (rx < 2.0f)
			return;
		// a zigzag band around the middle
		ImVec2 z[7];
		const float cs = cosf(rot), sn = sinf(rot);
		for (int i = 0; i < 7; ++i)
		{
			const float x = -rx * 0.92f + rx * 1.84f * i / 6, y = (i & 1) ? -ry * 0.12f : ry * 0.12f;
			z[i] = ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs);
		}
		draw->AddPolyline(z, 7, band, 0, (std::max)(1.0f, ry * 0.16f));
	}

	ImU32 EggColour(unsigned i)
	{
		static const ImU32 k[] = { IM_COL32(250, 175, 200, 255), IM_COL32(170, 215, 250, 255), IM_COL32(250, 230, 140, 255),
			IM_COL32(180, 235, 180, 255), IM_COL32(210, 180, 250, 255) };
		return k[i % 5];
	}

	// Easter's roof: a strip of grass with flowers and the odd egg in it.
	void DrawRoofGrass(ImDrawList* draw, float x0, float x1, float y, unsigned seed, float scale)
	{
		const ImU32 greens[2] = { IM_COL32(80, 170, 80, 255), IM_COL32(120, 200, 100, 255) };
		draw->AddRectFilled(ImVec2(x0, y - 1.5f * scale), ImVec2(x1, y + 1.5f * scale), IM_COL32(70, 150, 70, 255), 1.5f * scale);
		unsigned r = seed;
		for (float x = x0 + 1 * scale; x < x1 - 1 * scale; x += 2.6f * scale)
		{
			const float h = (2.5f + Rand01(r) * 4.0f) * scale, lean = (Rand01(r) - 0.5f) * 2.0f * scale;
			draw->AddTriangleFilled(ImVec2(x - 1.3f * scale, y + 0.5f * scale), ImVec2(x + 1.3f * scale, y + 0.5f * scale),
				ImVec2(x + lean, y - h), greens[Hash(r) & 1]);
		}
		static const ImU32 kPetals[] = { IM_COL32(250, 180, 210, 255), IM_COL32(255, 255, 255, 255), IM_COL32(200, 170, 250, 255), IM_COL32(255, 220, 120, 255) };
		r = seed * 5 + 3;
		for (float x = x0 + 14 * scale; x < x1 - 8 * scale; x += (26.0f + Rand01(r) * 30.0f) * scale)
		{
			const ImVec2 c(x, y - 4.0f * scale);
			if ((Hash(r) % 4) == 0)
			{
				DrawEgg(draw, ImVec2(x, y - 2.5f * scale), 2.5f * scale, 3.3f * scale, EggColour(Hash(r + 1)), IM_COL32(255, 255, 255, 200), 0.2f);
				continue;
			}
			const ImU32 petal = kPetals[Hash(r + 2) % 4];
			for (int k = 0; k < 5; ++k)
			{
				const float a = k * 2 * kPi / 5;
				draw->AddCircleFilled(ImVec2(c.x + cosf(a) * 1.7f * scale, c.y + sinf(a) * 1.7f * scale), 1.4f * scale, petal, 8);
			}
			draw->AddCircleFilled(c, 1.1f * scale, IM_COL32(255, 205, 60, 255), 8);
		}
	}

	// A cobweb in a corner, behind the widgets.
	void DrawCobweb(ImDrawList* draw, ImVec2 corner, float size, bool up, bool right, int alpha = 70)
	{
		const ImU32 thread = IM_COL32(230, 230, 240, alpha);
		const float sx = right ? 1.0f : -1.0f, sy = up ? -1.0f : 1.0f;
		const int spokes = 5;
		ImVec2 ends[spokes];
		for (int i = 0; i < spokes; ++i)
		{
			const float a = (kPi / 2) * i / (spokes - 1);
			ends[i] = ImVec2(corner.x + sx * cosf(a) * size, corner.y + sy * sinf(a) * size);
			draw->AddLine(corner, ends[i], thread, 1.0f);
		}
		for (int ring = 1; ring <= 3; ++ring)
		{
			const float f = ring / 3.6f;
			for (int i = 0; i + 1 < spokes; ++i)
			{
				const ImVec2 a(corner.x + (ends[i].x - corner.x) * f, corner.y + (ends[i].y - corner.y) * f);
				const ImVec2 b(corner.x + (ends[i + 1].x - corner.x) * f, corner.y + (ends[i + 1].y - corner.y) * f);
				const ImVec2 mid((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
				const ImVec2 sag(mid.x + (corner.x - mid.x) * 0.12f, mid.y + (corner.y - mid.y) * 0.12f);
				draw->AddBezierQuadratic(a, sag, b, thread, 1.0f, 6);
			}
		}
	}

	// A bat: a small body and two wings that flap.
	void DrawBat(ImDrawList* draw, ImVec2 c, float s, float flap, ImU32 col)
	{
		const float up = flap * s * 0.9f;
		const ImVec2 l[4] = { ImVec2(c.x - s * 0.2f, c.y), ImVec2(c.x - s * 1.6f, c.y - up - s * 0.3f), ImVec2(c.x - s * 1.1f, c.y - up * 0.3f + s * 0.25f), ImVec2(c.x - s * 0.6f, c.y + s * 0.35f) };
		const ImVec2 r[4] = { ImVec2(c.x + s * 0.2f, c.y), ImVec2(c.x + s * 1.6f, c.y - up - s * 0.3f), ImVec2(c.x + s * 1.1f, c.y - up * 0.3f + s * 0.25f), ImVec2(c.x + s * 0.6f, c.y + s * 0.35f) };
		draw->AddConcavePolyFilled(l, 4, col);
		draw->AddConcavePolyFilled(r, 4, col);
		draw->AddEllipseFilled(c, ImVec2(s * 0.32f, s * 0.42f), col);
		draw->AddTriangleFilled(ImVec2(c.x - s * 0.28f, c.y - s * 0.25f), ImVec2(c.x - s * 0.08f, c.y - s * 0.3f), ImVec2(c.x - s * 0.22f, c.y - s * 0.62f), col);
		draw->AddTriangleFilled(ImVec2(c.x + s * 0.28f, c.y - s * 0.25f), ImVec2(c.x + s * 0.08f, c.y - s * 0.3f), ImVec2(c.x + s * 0.22f, c.y - s * 0.62f), col);
	}

	// Bats crossing a window behind its contents (Halloween), a few at a time, faint.
	void DrawBats(ImDrawList* draw, ImVec2 min, ImVec2 max, unsigned seed, int count = 6)
	{
		const float w = max.x - min.x, h = max.y - min.y;
		if (w < 80 || h < 60)
			return;
		const float scale = ImGui::GetFontSize() / 13.0f;
		const double t = ImGui::GetTime();
		for (int k = 0; k < count; ++k)
		{
			const double period = 7.0 + k * 1.3;
			const double tk = t + k * 2.1;
			const unsigned n = (unsigned)(tk / period);
			const float f = (float)fmod(tk, period) / (float)period;   // 0 -> 1 across the window
			unsigned r = Hash(seed * 97 + n * 13 + k);
			const bool leftToRight = Hash(r) & 1;
			const float y0 = min.y + h * (0.10f + 0.55f * Rand01(r));
			const float x = leftToRight ? min.x - 20 + (w + 40) * f : max.x + 20 - (w + 40) * f;
			const float y = y0 + sinf(f * 9.0f + k) * 8.0f * scale;
			const float flap = sinf((float)t * 14.0f + k * 2.0f);
			DrawBat(draw, ImVec2(x, y), (4.5f + 3.0f * Rand01(r)) * scale, flap, IM_COL32(16, 8, 24, 165));
		}
	}

	// A spider: a round body, a head and four legs a side, bending at the knee.
	void DrawSpider(ImDrawList* draw, ImVec2 c, float s, float wiggle)
	{
		const ImU32 col = IM_COL32(18, 10, 22, 235);
		for (int side = -1; side <= 1; side += 2)
			for (int i = 0; i < 4; ++i)
			{
				const float a = -0.75f + i * 0.5f + (i & 1 ? wiggle : -wiggle) * 0.12f;
				const ImVec2 knee(c.x + side * s * 1.1f * cosf(a), c.y + s * 1.1f * sinf(a) - s * 0.5f);
				const ImVec2 foot(knee.x + side * s * 0.55f, knee.y + s * 0.9f);
				draw->AddLine(c, knee, col, (std::max)(1.0f, s * 0.13f));
				draw->AddLine(knee, foot, col, (std::max)(1.0f, s * 0.11f));
			}
		draw->AddCircleFilled(ImVec2(c.x, c.y - s * 0.15f), s * 0.55f, col, 12);
		draw->AddCircleFilled(ImVec2(c.x, c.y + s * 0.45f), s * 0.35f, col, 10);
		draw->AddCircleFilled(ImVec2(c.x - s * 0.13f, c.y + s * 0.52f), s * 0.08f, IM_COL32(255, 60, 40, 255), 6);
		draw->AddCircleFilled(ImVec2(c.x + s * 0.13f, c.y + s * 0.52f), s * 0.08f, IM_COL32(255, 60, 40, 255), 6);
	}

	// A spider going slowly up and down on its thread, hanging from `top`.
	void DrawHangingSpider(ImDrawList* draw, ImVec2 top, float maxDrop, float s, unsigned seed)
	{
		const float t = (float)ImGui::GetTime() + (seed % 97) * 0.37f;
		// Mostly resting near the top, now and then letting itself down.
		const float cycle = fmodf(t, 11.0f) / 11.0f;
		const float down = cycle < 0.5f ? 0.25f : 0.25f + 0.75f * sinf((cycle - 0.5f) * 2 * kPi * 0.5f);
		const float drop = maxDrop * (std::max)(0.15f, down);
		const ImVec2 body(top.x + sinf(t * 1.3f) * s * 0.3f, top.y + drop);
		draw->AddLine(top, ImVec2(body.x, body.y - s * 0.6f), IM_COL32(230, 230, 240, 110), 1.0f);
		DrawSpider(draw, body, s, sinf(t * 7.0f));
	}

	// A little ghost bobbing in place, its tail waving.
	void DrawGhost(ImDrawList* draw, ImVec2 c, float s, float alpha)
	{
		const float t = (float)ImGui::GetTime();
		c.y += sinf(t * 2.0f) * s * 0.12f;
		const ImU32 body = Rgba(240, 240, 255, 0.85f * alpha);
		draw->AddCircleFilled(ImVec2(c.x, c.y - s * 0.25f), s * 0.5f, body, 20);
		draw->AddRectFilled(ImVec2(c.x - s * 0.5f, c.y - s * 0.25f), ImVec2(c.x + s * 0.5f, c.y + s * 0.45f), body);
		for (int i = 0; i < 4; ++i)
		{
			const float x = c.x - s * 0.5f + s * 0.125f + i * s * 0.25f;
			const float wave = sinf(t * 4.0f + i * 1.6f) * s * 0.06f;
			draw->AddCircleFilled(ImVec2(x, c.y + s * 0.45f + wave), s * 0.125f, body, 8);
		}
		const ImU32 eye = Rgba(25, 15, 35, alpha);
		draw->AddEllipseFilled(ImVec2(c.x - s * 0.17f, c.y - s * 0.3f), ImVec2(s * 0.08f, s * 0.12f), eye);
		draw->AddEllipseFilled(ImVec2(c.x + s * 0.17f, c.y - s * 0.3f), ImVec2(s * 0.08f, s * 0.12f), eye);
		draw->AddEllipseFilled(ImVec2(c.x, c.y - s * 0.02f), ImVec2(s * 0.09f, s * 0.11f), eye);
	}

	// A crooked tombstone standing on the ground at `b`.
	void DrawTombstone(ImDrawList* draw, ImVec2 b, float h, float lean)
	{
		const float w = h * 0.62f;
		const ImU32 stone = IM_COL32(118, 112, 128, 255), dark = IM_COL32(70, 64, 82, 255);
		const float cs = cosf(lean), sn = sinf(lean);
		auto at = [&](float x, float y) { return ImVec2(b.x + x * cs - y * sn, b.y + x * sn + y * cs); };
		ImVec2 pts[14];
		int n = 0;
		pts[n++] = at(-w * 0.5f, 0);
		for (int i = 0; i <= 10; ++i)
		{
			const float a = kPi + kPi * i / 10;
			pts[n++] = at(cosf(a) * w * 0.5f, -h + w * 0.5f + sinf(a) * w * 0.5f);
		}
		pts[n++] = at(w * 0.5f, 0);
		draw->AddConvexPolyFilled(pts, n, stone);
		draw->AddPolyline(pts, n, dark, ImDrawFlags_Closed, (std::max)(1.0f, h * 0.04f));
		// R.I.P. scratched in, as three short marks of a cross
		draw->AddLine(at(0, -h * 0.72f), at(0, -h * 0.30f), dark, (std::max)(1.0f, h * 0.07f));
		draw->AddLine(at(-w * 0.18f, -h * 0.58f), at(w * 0.18f, -h * 0.58f), dark, (std::max)(1.0f, h * 0.07f));
	}

	// A full moon with a glow, low clouds of mist across it.
	void DrawMoon(ImDrawList* draw, ImVec2 c, float r)
	{
		draw->AddCircleFilled(c, r * 1.45f, IM_COL32(255, 245, 200, 22), 28);
		draw->AddCircleFilled(c, r * 1.18f, IM_COL32(255, 245, 200, 40), 28);
		draw->AddCircleFilled(c, r, IM_COL32(250, 240, 200, 255), 28);
		draw->AddCircleFilled(ImVec2(c.x - r * 0.30f, c.y - r * 0.20f), r * 0.20f, IM_COL32(225, 212, 170, 255), 12);
		draw->AddCircleFilled(ImVec2(c.x + r * 0.28f, c.y + r * 0.30f), r * 0.14f, IM_COL32(225, 212, 170, 255), 12);
		draw->AddCircleFilled(ImVec2(c.x + r * 0.35f, c.y - r * 0.35f), r * 0.09f, IM_COL32(225, 212, 170, 255), 10);
	}

	// Mist drifting along the bottom of a window, behind the widgets, faint.
	void DrawFog(ImDrawList* draw, ImVec2 min, ImVec2 max, unsigned seed)
	{
		const float w = max.x - min.x, h = max.y - min.y;
		if (w < 80 || h < 60)
			return;
		const float t = (float)ImGui::GetTime();
		const float band = (std::min)(h * 0.22f, 70.0f);
		for (int i = 0; i < 9; ++i)
		{
			unsigned r = Hash(seed * 131 + i);
			const float speed = 6.0f + Rand01(r) * 8.0f;
			const float rx = band * (1.2f + Rand01(r) * 1.4f), ry = band * (0.35f + Rand01(r) * 0.3f);
			const float x = min.x - rx + fmodf(Rand01(r) * (w + 2 * rx) + t * speed, w + 2 * rx);
			const float y = max.y - ry * 0.4f - Rand01(r) * band * 0.5f;
			draw->AddEllipseFilled(ImVec2(x, y), ImVec2(rx, ry), IM_COL32(170, 150, 200, 16), 0, 20);
		}
	}

	// Fireworks bursting behind a window's contents (New Year, the anniversary): three at a
	// time, faint, each one somewhere new.
	void DrawFireworks(ImDrawList* draw, ImVec2 min, ImVec2 max, unsigned seed)
	{
		static const ImU32 kColours[] = { IM_COL32(255, 205, 70, 255), IM_COL32(255, 90, 90, 255), IM_COL32(110, 190, 255, 255),
			IM_COL32(150, 255, 150, 255), IM_COL32(255, 140, 230, 255), IM_COL32(255, 255, 255, 255) };
		const float w = max.x - min.x, h = max.y - min.y;
		if (w < 60 || h < 60)
			return;
		const float scale = ImGui::GetFontSize() / 13.0f;
		const double t = ImGui::GetTime();
		const double period = 2.2;
		for (int k = 0; k < 3; ++k)
		{
			const double tk = t + k * period / 3.0;
			const unsigned n = (unsigned)(tk / period);
			const float age = (float)fmod(tk, period) / (float)period;   // 0 -> 1 over one burst
			if (age > 0.75f)
				continue;   // a pause between bursts
			const float life = age / 0.75f;
			unsigned r = Hash(seed * 131 + n * 7 + k);
			const ImVec2 c(min.x + w * (0.12f + 0.76f * Rand01(r)), min.y + h * (0.12f + 0.40f * Rand01(r)));
			const float radius = (34.0f + 30.0f * Rand01(r)) * scale * (1 - (1 - life) * (1 - life));
			const ImVec4 col = ImGui::ColorConvertU32ToFloat4(kColours[Hash(r) % 6]);
			const float alpha = 0.42f * (1 - life);
			const int sparks = 20;
			for (int i = 0; i < sparks; ++i)
			{
				const float a = i * 2 * kPi / sparks + Rand01(r) * 0.2f;
				const ImVec2 p(c.x + cosf(a) * radius, c.y + sinf(a) * radius + life * life * 14 * scale);
				draw->AddCircleFilled(p, 1.5f * scale, ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, alpha)), 6);
				const ImVec2 q(c.x + cosf(a) * radius * 0.8f, c.y + sinf(a) * radius * 0.8f + life * life * 12 * scale);
				draw->AddLine(q, p, ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, alpha * 0.5f)), 1.0f * scale);
			}
		}
	}

	// Easter's centrepiece: a woven basket full of painted eggs, on a tuft of grass.
	void DrawEggBasket(ImDrawList* draw, ImVec2 b, float H)
	{
		const float W = H * 0.95f;
		draw->AddEllipseFilled(ImVec2(b.x, b.y - H * 0.02f), ImVec2(W * 0.62f, H * 0.06f), IM_COL32(90, 170, 90, 230));
		// the handle, behind
		draw->PathArcTo(ImVec2(b.x, b.y - H * 0.42f), W * 0.36f, kPi, 2 * kPi, 24);
		draw->PathStroke(IM_COL32(150, 100, 55, 255), 0, (std::max)(1.5f, H * 0.05f));
		// eggs sticking out of the top
		static const float kEggs[][3] = { { -0.26f, 0.47f, -0.3f }, { -0.08f, 0.52f, 0.1f }, { 0.11f, 0.50f, -0.1f }, { 0.27f, 0.46f, 0.35f } };
		for (int i = 0; i < 4; ++i)
			DrawEgg(draw, ImVec2(b.x + W * kEggs[i][0], b.y - H * kEggs[i][1]), H * 0.085f, H * 0.11f, EggColour(i), IM_COL32(255, 255, 255, 210), kEggs[i][2]);
		// the basket: a trapezoid with weave lines
		const ImVec2 q[4] = { ImVec2(b.x - W * 0.42f, b.y - H * 0.42f), ImVec2(b.x + W * 0.42f, b.y - H * 0.42f),
			ImVec2(b.x + W * 0.32f, b.y - H * 0.05f), ImVec2(b.x - W * 0.32f, b.y - H * 0.05f) };
		draw->AddConvexPolyFilled(q, 4, IM_COL32(185, 125, 65, 255));
		for (int i = 1; i < 4; ++i)
		{
			const float f = i / 4.0f, y = b.y - H * (0.42f - 0.37f * f), half = W * (0.42f - 0.10f * f);
			draw->AddLine(ImVec2(b.x - half, y), ImVec2(b.x + half, y), IM_COL32(140, 90, 45, 255), (std::max)(1.0f, H * 0.02f));
		}
		draw->AddRectFilled(ImVec2(b.x - W * 0.45f, b.y - H * 0.46f), ImVec2(b.x + W * 0.45f, b.y - H * 0.40f), IM_COL32(160, 105, 55, 255), H * 0.03f);
		// grass in front
		unsigned r = 17;
		for (float x = b.x - W * 0.55f; x < b.x + W * 0.55f; x += H * 0.035f)
		{
			const float h = H * (0.05f + 0.07f * Rand01(r));
			draw->AddTriangleFilled(ImVec2(x - H * 0.015f, b.y), ImVec2(x + H * 0.015f, b.y), ImVec2(x + (Rand01(r) - 0.5f) * H * 0.04f, b.y - h),
				(Hash(r) & 1) ? IM_COL32(80, 170, 80, 255) : IM_COL32(120, 200, 100, 255));
		}
	}

	// The anniversary's centrepiece: a two-tier cake with candles.
	void DrawCake(ImDrawList* draw, ImVec2 b, float H, int candles)
	{
		const float W = H * 0.9f;
		draw->AddEllipseFilled(ImVec2(b.x, b.y - H * 0.03f), ImVec2(W * 0.58f, H * 0.06f), IM_COL32(220, 220, 235, 230));   // the plate
		// bottom tier, top tier
		draw->AddRectFilled(ImVec2(b.x - W * 0.45f, b.y - H * 0.34f), ImVec2(b.x + W * 0.45f, b.y - H * 0.05f), IM_COL32(150, 95, 200, 255), H * 0.03f);
		draw->AddRectFilled(ImVec2(b.x - W * 0.30f, b.y - H * 0.58f), ImVec2(b.x + W * 0.30f, b.y - H * 0.34f), IM_COL32(245, 200, 90, 255), H * 0.03f);
		// icing drips along each tier's top
		for (int t = 0; t < 2; ++t)
		{
			const float half = t ? W * 0.30f : W * 0.45f, y = b.y - H * (t ? 0.58f : 0.34f);
			draw->AddRectFilled(ImVec2(b.x - half, y - H * 0.01f), ImVec2(b.x + half, y + H * 0.05f), IM_COL32(255, 250, 250, 255), H * 0.02f);
			for (float x = b.x - half + H * 0.04f; x < b.x + half - H * 0.02f; x += H * 0.08f)
				draw->AddCircleFilled(ImVec2(x, y + H * 0.06f), H * 0.025f, IM_COL32(255, 250, 250, 255), 8);
		}
		// sprinkles
		static const ImU32 kSprinkles[] = { IM_COL32(255, 90, 120, 255), IM_COL32(80, 180, 255, 255), IM_COL32(255, 230, 90, 255) };
		unsigned r = 9;
		for (int i = 0; i < 14; ++i)
		{
			const ImVec2 p(b.x + (Rand01(r) - 0.5f) * W * 0.8f, b.y - H * (0.10f + 0.16f * Rand01(r)));
			draw->AddRectFilled(p, ImVec2(p.x + H * 0.025f, p.y + H * 0.012f), kSprinkles[i % 3]);
		}
		// candles with flickering flames
		const int n = ImClamp(candles, 1, 12);
		const float t = (float)ImGui::GetTime();
		for (int i = 0; i < n; ++i)
		{
			const float x = b.x - W * 0.25f + (n == 1 ? W * 0.25f : W * 0.50f * i / (n - 1));
			const float top = b.y - H * 0.74f;
			draw->AddRectFilled(ImVec2(x - H * 0.014f, top), ImVec2(x + H * 0.014f, b.y - H * 0.58f), (i & 1) ? IM_COL32(120, 190, 255, 255) : IM_COL32(255, 140, 180, 255));
			const float flick = 1.0f + 0.15f * sinf(t * 11.0f + i * 1.7f);
			draw->AddCircleFilled(ImVec2(x, top - H * 0.035f), H * 0.05f * flick, IM_COL32(255, 200, 80, 60), 10);
			draw->AddEllipseFilled(ImVec2(x, top - H * 0.035f), ImVec2(H * 0.018f, H * 0.035f * flick), IM_COL32(255, 210, 90, 255));
		}
	}

	// Halloween's centrepiece: a little pumpkin patch with fallen leaves.
	void DrawPumpkinPatch(ImDrawList* draw, ImVec2 b, float H)
	{
		const float t = (float)ImGui::GetTime();
		const float glow = 0.75f + 0.25f * sinf(t * 3.1f);
		const ImVec2 moon(b.x + H * 0.30f, b.y - H * 0.80f);
		DrawMoon(draw, moon, H * 0.17f);
		DrawBat(draw, ImVec2(moon.x - H * 0.08f, moon.y - H * 0.02f + sinf(t * 1.7f) * H * 0.02f), H * 0.05f, sinf(t * 12.0f), IM_COL32(16, 8, 24, 255));
		DrawBat(draw, ImVec2(moon.x + H * 0.16f, moon.y + H * 0.10f + sinf(t * 1.3f + 1) * H * 0.02f), H * 0.035f, sinf(t * 13.0f + 2), IM_COL32(16, 8, 24, 255));
		DrawGhost(draw, ImVec2(b.x - H * 0.36f, b.y - H * 0.70f), H * 0.24f, 0.9f);
		DrawTombstone(draw, ImVec2(b.x - H * 0.46f, b.y - H * 0.03f), H * 0.34f, -0.12f);
		DrawTombstone(draw, ImVec2(b.x + H * 0.50f, b.y - H * 0.03f), H * 0.26f, 0.15f);
		draw->AddEllipseFilled(ImVec2(b.x, b.y - H * 0.02f), ImVec2(H * 0.62f, H * 0.06f), IM_COL32(70, 45, 30, 230));
		DrawPumpkin(draw, ImVec2(b.x - H * 0.28f, b.y - H * 0.16f), H * 0.15f, glow);
		DrawPumpkin(draw, ImVec2(b.x + H * 0.30f, b.y - H * 0.13f), H * 0.12f, 1.0f - glow * 0.3f);
		draw->AddCircleFilled(ImVec2(b.x, b.y - H * 0.30f), H * 0.30f, IM_COL32(255, 140, 30, (int)(40 * glow)), 24);
		DrawPumpkin(draw, ImVec2(b.x, b.y - H * 0.30f), H * 0.25f, glow);
		static const ImU32 kLeaves[] = { IM_COL32(200, 90, 30, 255), IM_COL32(170, 60, 25, 255), IM_COL32(225, 160, 45, 255) };
		unsigned r = 23;
		for (int i = 0; i < 7; ++i)
			draw->AddEllipseFilled(ImVec2(b.x + (Rand01(r) - 0.5f) * H * 1.1f, b.y - H * 0.02f), ImVec2(H * 0.04f, H * 0.018f), kLeaves[i % 3], Rand01(r) * kPi);
	}

	// Days since 1970-01-01 of a calendar date (Howard Hinnant's days_from_civil).
	int DayNumber(int y, int m, int d)
	{
		y -= m <= 2;
		const int era = (y >= 0 ? y : y - 399) / 400;
		const int yoe = y - era * 400;
		const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
		const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
		return era * 146097 + doe - 719468;
	}

	// Easter Sunday of a year (the anonymous Gregorian algorithm), as a day number.
	int EasterDay(int y)
	{
		const int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
		const int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4;
		const int l = (32 + 2 * e + 2 * i - h - k) % 7, m = (a + 11 * h + 22 * l) / 451;
		const int month = (h + l - 7 * m + 114) / 31, day = (h + l - 7 * m + 114) % 31 + 1;
		return DayNumber(y, month, day);
	}

	const char* GreetingName(Theme kind)
	{
		switch (kind)
		{
		case Theme_Christmas: return "christmas";
		case Theme_NewYear: return "newyear";
		case Theme_Easter: return "easter";
		case Theme_Anniversary: return "anniversary";
		case Theme_Halloween: return "halloween";
		default: return "";
		}
	}

	std::string GreetingKey(Theme kind, int year)
	{
		return std::string(GreetingName(kind)) + "-" + std::to_string(year);
	}

	// Arms the greeting to fire `delayMs` from now, unless this one was already shown.
	void ArmGreeting(Theme kind, int year, ULONGLONG delayMs)
	{
		if (Settings::settingsIni.seasonalGreeted == GreetingKey(kind, year))
			return;
		g_greetKind = kind;
		g_greetYear = year;
		g_greetAt = GetTickCount64() + delayMs + 1;
	}

	void Init()
	{
		g_init = true;
		SYSTEMTIME t;
		GetLocalTime(&t);
		const int y = t.wYear, m = t.wMonth, d = t.wDay;
		const int today = DayNumber(y, m, d);
		const int easter = EasterDay(y);
		g_year = m == 12 ? y + 1 : y;
		g_december = m == 12;
		g_anniversaryYears = y - kBbcfSteamYear;

		// The anniversary wins the rare years Easter reaches late April.
		if (m == 4 && d >= 24 && d <= 28) g_dateTheme = Theme_Anniversary;
		else if (today >= easter - 2 && today <= easter + 1) g_dateTheme = Theme_Easter;
		else if ((m == 10 && d >= 24) || (m == 11 && d <= 2)) g_dateTheme = Theme_Halloween;
		else if (m == 12 && d >= 15 && d <= 26) g_dateTheme = Theme_Christmas;
		else if ((m == 12 && d >= 27) || (m == 1 && d <= 15)) g_dateTheme = Theme_NewYear;
		else g_dateTheme = Theme_None;

		// "test-<name>" in SeasonalGreeted ("test-christmas", "test-halloween"...) shows that
		// greeting once at start, for checking how it looks; showing it replaces the value.
		const std::string& greeted = Settings::settingsIni.seasonalGreeted;
		if (greeted.rfind("test-", 0) == 0)
		{
			for (int k = Theme_Christmas; k < Theme_Count; ++k)
				if (greeted == std::string("test-") + GreetingName((Theme)k))
					ArmGreeting((Theme)k, k == Theme_NewYear ? g_year : y, 0);
			return;
		}

		// Each greeting shows on its day the first time the game runs that day; on the eve it is
		// armed for midnight, so it also comes live.
		struct Day { Theme kind; int day; int year; };
		const Day days[] = {
			{ Theme_Christmas, DayNumber(y, 12, 25), y },
			{ Theme_NewYear, DayNumber(y, 1, 1), y },
			{ Theme_NewYear, DayNumber(y + 1, 1, 1), y + 1 },
			{ Theme_Easter, easter, y },
			{ Theme_Anniversary, DayNumber(y, 4, 26), y },
			{ Theme_Halloween, DayNumber(y, 10, 31), y },
		};
		const ULONGLONG toMidnight = (ULONGLONG)(((23 - t.wHour) * 3600 + (59 - t.wMinute) * 60 + (60 - t.wSecond)) * 1000 - t.wMilliseconds);
		for (const Day& day : days)
		{
			if (today == day.day)
				ArmGreeting(day.kind, day.year, 0);
			else if (today == day.day - 1)
				ArmGreeting(day.kind, day.year, toMidnight);
		}
	}
}

void NewFrame()
{
	if (!g_init)
		Init();
	const int mode = Settings::settingsIni.seasonalThemes;   // enum: 0 automatic, 1 off, 1 + Theme = always that look
	g_theme = mode == 1 ? Theme_None
		: (mode >= 2 && mode - 1 < Theme_Count) ? (Theme)(mode - 1)
		: g_dateTheme;

	if (g_theme != g_appliedColours)
	{
		ImGuiStyle& style = ImGui::GetStyle();
		if (g_appliedColours == Theme_None)
			memcpy(g_normalColours, style.Colors, sizeof(g_normalColours));
		memcpy(style.Colors, g_normalColours, sizeof(g_normalColours));
		if (g_theme != Theme_None)
			ApplyColours(style, g_theme);
		g_appliedColours = g_theme;
	}

	// One comparison a frame, and only while a greeting is armed.
	if (g_greetAt && GetTickCount64() >= g_greetAt)
	{
		g_greetAt = 0;
		if (mode != 1)
		{
			Settings::settingsIni.seasonalGreeted = GreetingKey(g_greetKind, g_greetYear);
			Settings::changeSetting("SeasonalGreeted", Settings::settingsIni.seasonalGreeted);
			g_greetDue = true;
		}
	}
}

Theme Current() { return g_theme; }
bool Active() { return g_theme != Theme_None; }
Theme DateTheme() { return g_dateTheme; }
int CelebratedYear() { return g_year; }
int AnniversaryYears() { return g_anniversaryYears; }

const char* ThemeName(Theme theme)
{
	switch (theme)
	{
	case Theme_Christmas: return "Christmas";
	case Theme_NewYear: return "New Year";
	case Theme_Easter: return "Easter";
	case Theme_Anniversary: return "BBCF anniversary";
	case Theme_Halloween: return "Halloween";
	default: return "";
	}
}

ImVec4 ThemeAccent(Theme theme)
{
	return ColoursOf(theme).primary;
}

ImVec4 ThemeSurface(Theme theme)
{
	return ColoursOf(theme).windowBg;
}

ImVec4 Accent(const ImVec4& normal)
{
	if (g_theme == Theme_None)
		return normal;
	float h, s, v;
	ImGui::ColorConvertRGBtoHSV(normal.x, normal.y, normal.z, h, s, v);
	if (s < 0.2f || h < 0.5f || h > 0.75f)
		return normal;
	const Colours& k = ColoursOf(g_theme);
	ImVec4 out = normal;
	ImGui::ColorConvertHSVtoRGB(k.accentHue, (std::max)(s, k.accentMinSat), (std::max)(v * 0.88f, 0.35f), out.x, out.y, out.z);
	return out;
}

ImU32 Accent(ImU32 normal)
{
	if (g_theme == Theme_None)
		return normal;
	return ImGui::ColorConvertFloat4ToU32(Accent(ImGui::ColorConvertU32ToFloat4(normal)));
}

void DrawParticles(ImDrawList* draw, ImVec2 min, ImVec2 max, unsigned seed, float density)
{
	static const ImU32 kConfetti[] = { IM_COL32(255, 205, 70, 255), IM_COL32(255, 90, 110, 255), IM_COL32(110, 190, 255, 255),
		IM_COL32(150, 240, 150, 255), IM_COL32(240, 140, 240, 255) };
	static const ImU32 kPetals[] = { IM_COL32(250, 185, 210, 255), IM_COL32(255, 255, 255, 255), IM_COL32(255, 225, 130, 255), IM_COL32(215, 190, 250, 255) };
	static const ImU32 kLeaves[] = { IM_COL32(215, 100, 30, 255), IM_COL32(180, 60, 25, 255), IM_COL32(230, 165, 45, 255), IM_COL32(130, 75, 35, 255) };
	const float w = max.x - min.x, h = max.y - min.y;
	if (w < 20 || h < 20)
		return;
	const float scale = ImGui::GetFontSize() / 13.0f;
	// Petals and leaves are bigger than flakes, so fewer of them.
	const float per = g_theme == Theme_Easter || g_theme == Theme_Halloween ? 9000.0f : 5200.0f;
	const int count = (int)ImClamp(w * h / (per * scale * scale) * density, 4.0f, 260.0f);
	const float t = (float)ImGui::GetTime();
	for (int i = 0; i < count; ++i)
	{
		unsigned r = Hash(seed * 7919U + i);
		const float fx = Rand01(r), fy = Rand01(r);
		const float depth = Rand01(r);                       // 0 = far (small, slow, faint), 1 = near
		const float speed = (12.0f + depth * 26.0f) * scale * (g_theme == Theme_Easter ? 0.7f : 1.0f);
		const float sway = (3.0f + Rand01(r) * 8.0f) * scale;
		const float phase = Rand01(r) * 2 * kPi;
		const float y = fmodf(fy * (h + 10) + t * speed, h + 10) - 5;
		const float x = fmodf(fx * w + sinf(t * 0.7f + phase) * sway + w, w);
		const ImVec2 p(min.x + x, min.y + y);
		const float spin = t * (1.5f + depth * 2) + phase;
		// Confetti: all of it at the anniversary, a quarter of it at New Year.
		if (g_theme == Theme_Anniversary || (g_theme == Theme_NewYear && (Hash(r) & 3) == 0))
		{
			const float half = (1.3f + depth) * scale;
			const float cs = cosf(spin) * half, sn = sinf(spin) * half * 0.6f;
			const ImVec2 q[4] = { ImVec2(p.x - cs, p.y - sn), ImVec2(p.x + sn, p.y - cs), ImVec2(p.x + cs, p.y + sn), ImVec2(p.x - sn, p.y + cs) };
			draw->AddConvexPolyFilled(q, 4, WithAlpha(kConfetti[Hash(r + 1) % 5], 0.25f + depth * 0.30f));
			continue;
		}
		if (g_theme == Theme_Easter || g_theme == Theme_Halloween)
		{
			// Petals, or autumn leaves, tumbling slowly.
			const ImU32 c = g_theme == Theme_Easter ? kPetals[Hash(r + 1) % 4] : kLeaves[Hash(r + 1) % 4];
			const float len = (1.8f + depth * 1.6f) * scale;
			draw->AddEllipseFilled(p, ImVec2(len, len * (0.45f + 0.25f * fabsf(sinf(spin)))), WithAlpha(c, 0.22f + depth * 0.33f), spin, 8);
			continue;
		}
		// Faint and small: a flake passing behind a letter must not change how it reads.
		const float size = (0.8f + depth * 1.1f) * scale;
		draw->AddCircleFilled(p, size, Rgba(255, 255, 255, 0.12f + depth * 0.26f), 6);
	}
}

void WindowBack()
{
	ImGuiWindow* w = DecoratedWindow();
	if (!w || w->SkipItems || w->Collapsed)
		return;
	ImDrawList* draw = w->DrawList;
	const ImRect inner = w->InnerRect;
	const float scale = ImGui::GetFontSize() / 13.0f;
	if (Settings::settingsIni.seasonalSnow)
		DrawParticles(draw, inner.Min, inner.Max, w->ID);

	// Along the bottom, inside the window's padding, under the widgets: a snow drift, a strip
	// of grass, fallen leaves; at Halloween also a cobweb in the bottom-left corner.
	const ImRect outer = w->Rect();
	const float pad = (std::min)(w->WindowPadding.y, 6.0f * scale);
	draw->PushClipRect(outer.Min, outer.Max, false);
	if (g_theme == Theme_Halloween)
	{
		const float web = ImClamp((inner.Max.y - inner.Min.y) * 0.25f, 18.0f * scale, 38.0f * scale);
		DrawCobweb(draw, ImVec2(outer.Min.x, outer.Max.y), web, true, true, 110);
		DrawCobweb(draw, ImVec2(outer.Max.x, outer.Max.y), web * 0.75f, true, false, 110);
		if (inner.Max.y - inner.Min.y > 90 * scale)
		{
			const ImVec2 top(inner.Max.x, inner.Min.y);
			DrawCobweb(draw, top, web, false, false, 110);
			DrawHangingSpider(draw, ImVec2(top.x - web * 0.45f, top.y + web * 0.30f), (std::min)(60.0f * scale, (inner.Max.y - inner.Min.y) * 0.4f), 6.0f * scale, w->ID);
		}
		if (Settings::settingsIni.seasonalSnow)
		{
			DrawFog(draw, inner.Min, inner.Max, w->ID);
			DrawBats(draw, inner.Min, inner.Max, w->ID, 3);
		}
	}
	if (pad >= 3 && g_theme != Theme_Anniversary)
	{
		unsigned r = w->ID * 31 + 5;
		static const ImU32 kLeafPile[] = { IM_COL32(190, 85, 30, 140), IM_COL32(160, 55, 25, 140), IM_COL32(210, 150, 45, 140) };
		for (float x = outer.Min.x; x < outer.Max.x; x += 6.0f * scale)
		{
			const float rad = (std::min)((2.0f + Rand01(r) * 3.0f) * scale, pad);
			const ImVec2 c(x, outer.Max.y - 1);
			if (g_theme == Theme_Easter)
				draw->AddTriangleFilled(ImVec2(x - 1.5f * scale, c.y + 1), ImVec2(x + 1.5f * scale, c.y + 1), ImVec2(x + (Rand01(r) - 0.5f) * 2 * scale, c.y - rad),
					IM_COL32(90, 170, 90, 150));
			else if (g_theme == Theme_Halloween)
				draw->AddEllipseFilled(c, ImVec2(rad, rad * 0.55f), kLeafPile[Hash(r) % 3], Rand01(r) * kPi, 8);
			else
				draw->AddCircleFilled(c, rad, IM_COL32(236, 242, 255, 150), 10);
		}
	}
	draw->PopClipRect();
}

namespace
{
	// The look's head piece, at a brim centre (the forehead line), `width` wide.
	void DrawHeadPiece(ImDrawList* draw, ImVec2 c, float width, float tilt, bool backRight)
	{
		switch (g_theme)
		{
		case Theme_Easter:
			DrawBunnyEars(draw, c, width, tilt, backRight);
			break;
		case Theme_Anniversary:
			DrawPartyHat(draw, ImVec2(c.x, c.y - width * 0.05f), width * 0.72f, tilt);
			break;
		case Theme_Halloween:
			DrawWitchHat(draw, c, width, tilt, backRight);
			break;
		default:   // Christmas, New Year
			DrawSantaHat(draw, c, width, tilt, backRight);
			break;
		}
	}
}

void WindowFront(bool cornerHat)
{
	ImGuiWindow* w = DecoratedWindow();
	if (!w)
		return;
	ImDrawList* draw = w->DrawList;
	const ImRect r = w->Rect();
	const float scale = ImGui::GetFontSize() / 13.0f;
	ImGuiViewport* vp = ImGui::GetMainViewport();
	draw->PushClipRect(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y), false);

	// The string lies on the roof, above the title text, never over it.
	const Lights lights = MakeLights(r.Min.x + 2 * scale, r.Max.x - 2 * scale, r.Min.y - 0.5f * scale, w->ID, scale);
	const ImVec2 corner(r.Min.x + 9 * scale, r.Min.y + 1 * scale);
	switch (g_theme)
	{
	case Theme_Easter:
		DrawRoofGrass(draw, r.Min.x, r.Max.x, r.Min.y, w->ID, scale);
		if (cornerHat)
			DrawBunnyEars(draw, ImVec2(corner.x + 2 * scale, corner.y), 18 * scale, -0.30f);
		break;
	case Theme_Anniversary:
		DrawLightWire(draw, lights, IM_COL32(235, 235, 245, 255));
		DrawPennants(draw, lights);
		if (cornerHat)
			DrawPartyHat(draw, corner, 17 * scale, -0.40f);
		break;
	case Theme_Halloween:
		DrawLightWire(draw, lights, IM_COL32(40, 25, 50, 255));
		DrawPumpkinBulbs(draw, lights);
		if (cornerHat)
			DrawWitchHat(draw, ImVec2(corner.x + 2 * scale, corner.y), 22 * scale, -0.35f);
		break;
	default:   // Christmas, New Year
		DrawLightWire(draw, lights, IM_COL32(28, 70, 40, 255));
		DrawRoofSnow(draw, r.Min.x, r.Max.x, r.Min.y, w->ID, scale);
		DrawLightBulbs(draw, lights, g_theme == Theme_NewYear);
		if (!cornerHat)
			break;
		if (g_theme == Theme_NewYear)
			DrawPartyHat(draw, corner, 17 * scale, -0.40f);
		else
			DrawSantaHat(draw, corner, 24 * scale, -0.40f);
		break;
	}

	draw->PopClipRect();
}

void ProgressBar(float fraction, const ImVec2& size, const char* overlay)
{
	ImGui::ProgressBar(fraction, size, overlay);
	if (g_theme == Theme_None || fraction <= 0.0f || !ImGui::IsItemVisible())
		return;
	const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
	const float fill = a.x + (b.x - a.x) * (std::min)(fraction, 1.0f);
	const float h = b.y - a.y;
	if (fill - a.x < 2 || h < 2)
		return;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->PushClipRect(a, ImVec2(fill, b.y), true);
	const float stripe = (std::max)(3.0f, h * 0.45f);
	const float offset = fmodf((float)ImGui::GetTime() * 14.0f, stripe * 2);
	// Candy cane at Christmas; dark stripes on the orange at Halloween.
	const ImU32 colour = g_theme == Theme_Halloween ? IM_COL32(20, 10, 30, 90) : IM_COL32(255, 255, 255, 70);
	for (float x = a.x - h - stripe * 2 + offset; x < fill + stripe; x += stripe * 2)
	{
		const ImVec2 q[4] = { ImVec2(x, b.y), ImVec2(x + h, a.y), ImVec2(x + h + stripe, a.y), ImVec2(x + stripe, b.y) };
		draw->AddConvexPolyFilled(q, 4, colour);
	}
	draw->PopClipRect();
}

void DrawSantaHat(ImDrawList* draw, ImVec2 c, float w, float tilt, bool tipRight)
{
	// The same shape as tools/seasonal_hat_preview.py: a soft cone whose tip falls behind the
	// head, a brim that curves down at the sides around it, and a pompom.
	const float cs = cosf(tilt), sn = sinf(tilt), side = tipRight ? 1.0f : -1.0f;
	auto P = [&](float x, float y) { return ImVec2(c.x + side * x * w * cs - y * w * sn, c.y + side * x * w * sn + y * w * cs); };
	const ImU32 red = IM_COL32(206, 28, 40, 255), dark = IM_COL32(150, 16, 28, 255);
	const ImU32 white = IM_COL32(250, 250, 252, 255), shade = IM_COL32(200, 206, 220, 255);

	static const float kBody[][2] = { { -0.44f, -0.02f }, { -0.38f, -0.36f }, { -0.22f, -0.66f }, { 0.02f, -0.84f }, { 0.26f, -0.86f },
		{ 0.46f, -0.74f }, { 0.60f, -0.52f }, { 0.64f, -0.38f }, { 0.54f, -0.42f }, { 0.42f, -0.50f }, { 0.30f, -0.46f }, { 0.34f, -0.24f }, { 0.42f, -0.02f } };
	static const float kFold[][2] = { { 0.10f, -0.80f }, { 0.30f, -0.84f }, { 0.50f, -0.70f }, { 0.60f, -0.52f }, { 0.54f, -0.42f },
		{ 0.42f, -0.50f }, { 0.30f, -0.46f }, { 0.34f, -0.24f }, { 0.42f, -0.02f }, { 0.22f, -0.02f } };
	ImVec2 pts[32];
	for (int i = 0; i < 13; ++i) pts[i] = P(kBody[i][0], kBody[i][1]);
	draw->AddConcavePolyFilled(pts, 13, red);
	for (int i = 0; i < 10; ++i) pts[i] = P(kFold[i][0], kFold[i][1]);
	draw->AddConcavePolyFilled(pts, 10, dark);

	// the brim: a band that curves down at the sides
	const int n = 12;
	auto curve = [](float x) { return 0.07f * (x / 0.52f) * (x / 0.52f); };
	for (int k = 0; k <= n; ++k)
	{
		const float x = -0.52f + 1.04f * k / n;
		pts[k] = P(x, -0.10f + curve(x));
		pts[2 * n + 1 - k] = P(x, 0.09f + curve(x));
	}
	draw->AddConcavePolyFilled(pts, 2 * n + 2, white);
	for (int k = 0; k <= n; ++k)
	{
		const float x = -0.48f + 0.96f * k / n;
		pts[k] = P(x, 0.07f + curve(x));
	}
	draw->AddPolyline(pts, n + 1, shade, 0, (std::max)(1.0f, 0.04f * w));
	draw->AddCircleFilled(P(-0.52f, curve(-0.52f)), 0.095f * w, white, 10);
	draw->AddCircleFilled(P(0.52f, curve(0.52f)), 0.095f * w, white, 10);

	// the pompom at the end of the tip
	draw->AddCircleFilled(P(0.62f, -0.36f), 0.14f * w, white, 12);
	draw->AddCircleFilled(P(0.66f, -0.33f), 0.07f * w, shade, 8);
}

void DrawPartyHat(ImDrawList* draw, ImVec2 c, float w, float tilt)
{
	const float cs = cosf(tilt), sn = sinf(tilt);
	auto P = [&](float x, float y) { return ImVec2(c.x + x * w * cs - y * w * sn, c.y + x * w * sn + y * w * cs); };
	const float H = 1.35f;   // height, in widths
	const ImVec2 cone[3] = { P(-0.5f, 0), P(0.5f, 0), P(0, -H) };
	draw->AddConvexPolyFilled(cone, 3, IM_COL32(250, 196, 60, 255));
	// three stripes across the cone
	static const ImU32 kStripes[] = { IM_COL32(220, 50, 90, 255), IM_COL32(70, 140, 240, 255), IM_COL32(220, 50, 90, 255) };
	for (int i = 0; i < 3; ++i)
	{
		const float y0 = -H * (0.18f + 0.26f * i), y1 = y0 - H * 0.10f;
		const float h0 = 0.5f * (1 + y0 / H), h1 = 0.5f * (1 + y1 / H);
		const ImVec2 q[4] = { P(-h0, y0), P(h0, y0), P(h1, y1), P(-h1, y1) };
		draw->AddConvexPolyFilled(q, 4, kStripes[i]);
	}
	// a frill along the bottom and a pompom on the tip
	for (int i = 0; i <= 5; ++i)
		draw->AddCircleFilled(P(-0.5f + i * 0.2f, 0.02f), 0.11f * w, IM_COL32(245, 245, 250, 255), 8);
	draw->AddCircleFilled(P(0, -H), 0.16f * w, IM_COL32(255, 235, 140, 255), 10);
	draw->AddCircleFilled(P(0.03f, -H + 0.03f), 0.08f * w, IM_COL32(240, 160, 60, 255), 8);
}

static void DrawTree(ImDrawList* draw, ImVec2 b, float H)
{
	const ImU32 greens[3] = { IM_COL32(24, 96, 52, 255), IM_COL32(30, 116, 62, 255), IM_COL32(38, 136, 72, 255) };
	// ground snow
	draw->AddEllipseFilled(ImVec2(b.x, b.y - H * 0.015f), ImVec2(H * 0.62f, H * 0.05f), IM_COL32(236, 242, 255, 230));
	// trunk
	draw->AddRectFilled(ImVec2(b.x - H * 0.055f, b.y - H * 0.16f), ImVec2(b.x + H * 0.055f, b.y - H * 0.03f), IM_COL32(110, 66, 36, 255));
	// three tiers, bottom first
	struct Tier { float apex, base, half; };
	const Tier tiers[3] = { { 0.58f, 0.14f, 0.36f }, { 0.77f, 0.38f, 0.29f }, { 0.93f, 0.60f, 0.21f } };
	for (int i = 0; i < 3; ++i)
	{
		const Tier& t = tiers[i];
		draw->AddTriangleFilled(ImVec2(b.x, b.y - H * t.apex), ImVec2(b.x - H * t.half, b.y - H * t.base),
			ImVec2(b.x + H * t.half, b.y - H * t.base), greens[i]);
		// a line of snow on each tier's lower edge
		draw->AddLine(ImVec2(b.x - H * t.half * 0.92f, b.y - H * t.base - 0.5f), ImVec2(b.x + H * t.half * 0.92f, b.y - H * t.base - 0.5f),
			IM_COL32(240, 245, 255, 200), (std::max)(1.0f, H * 0.018f));
	}
	// ornaments and lights
	static const float kBaubles[][2] = { { -0.18f, 0.22f }, { 0.12f, 0.27f }, { -0.04f, 0.45f }, { 0.17f, 0.47f },
		{ -0.15f, 0.50f }, { 0.05f, 0.66f }, { -0.08f, 0.70f }, { 0.22f, 0.19f } };
	static const ImU32 kColours[] = { IM_COL32(230, 50, 50, 255), IM_COL32(255, 205, 70, 255), IM_COL32(90, 160, 255, 255),
		IM_COL32(240, 240, 250, 255) };
	const float t = (float)ImGui::GetTime();
	for (int i = 0; i < (int)(sizeof(kBaubles) / sizeof(kBaubles[0])); ++i)
	{
		const ImVec2 p(b.x + H * kBaubles[i][0], b.y - H * kBaubles[i][1]);
		const float twinkle = 0.65f + 0.35f * sinf(t * 2.0f + i * 1.3f);
		ImVec4 col = ImGui::ColorConvertU32ToFloat4(kColours[i % 4]);
		draw->AddCircleFilled(p, H * 0.045f, ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, 0.25f * twinkle)), 10);
		draw->AddCircleFilled(p, H * 0.026f, ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, 0.75f + 0.25f * twinkle)), 10);
	}
	DrawStar(draw, ImVec2(b.x, b.y - H * 0.93f), H * 0.075f, IM_COL32(255, 212, 70, 255));
	// presents
	DrawPresent(draw, ImVec2(b.x - H * 0.44f, b.y - H * 0.15f), ImVec2(b.x - H * 0.24f, b.y - H * 0.01f),
		IM_COL32(200, 40, 48, 255), IM_COL32(255, 210, 80, 255));
	DrawPresent(draw, ImVec2(b.x + H * 0.16f, b.y - H * 0.11f), ImVec2(b.x + H * 0.30f, b.y - H * 0.01f),
		IM_COL32(40, 120, 200, 255), IM_COL32(245, 245, 250, 255));
	DrawPresent(draw, ImVec2(b.x + H * 0.30f, b.y - H * 0.18f), ImVec2(b.x + H * 0.48f, b.y - H * 0.01f),
		IM_COL32(40, 140, 80, 255), IM_COL32(220, 40, 50, 255));
}



void DrawWitchHat(ImDrawList* draw, ImVec2 c, float w, float tilt, bool tipRight)
{
	// A wide brim, a cone that bends back at the tip, an orange band.
	const float cs = cosf(tilt), sn = sinf(tilt), side = tipRight ? 1.0f : -1.0f;
	auto P = [&](float x, float y) { return ImVec2(c.x + side * x * w * cs - y * w * sn, c.y + side * x * w * sn + y * w * cs); };
	const ImU32 hat = IM_COL32(55, 30, 75, 255), shade = IM_COL32(38, 20, 52, 255);
	static const float kCone[][2] = { { -0.36f, -0.04f }, { -0.26f, -0.42f }, { -0.10f, -0.78f }, { 0.06f, -0.98f }, { 0.30f, -1.08f },
		{ 0.48f, -1.02f }, { 0.30f, -0.94f }, { 0.20f, -0.80f }, { 0.22f, -0.42f }, { 0.36f, -0.04f } };
	ImVec2 pts[12];
	for (int i = 0; i < 10; ++i) pts[i] = P(kCone[i][0], kCone[i][1]);
	draw->AddConcavePolyFilled(pts, 10, hat);
	const ImVec2 sh[4] = { P(0.06f, -0.90f), P(0.22f, -0.80f), P(0.24f, -0.42f), P(0.36f, -0.04f) };
	const ImVec2 shq[4] = { sh[0], sh[1], sh[3], P(0.14f, -0.04f) };
	draw->AddConcavePolyFilled(shq, 4, shade);
	// the band
	const ImVec2 band[4] = { P(-0.34f, -0.10f), P(0.34f, -0.10f), P(0.31f, -0.24f), P(-0.31f, -0.24f) };
	draw->AddConvexPolyFilled(band, 4, IM_COL32(235, 125, 30, 255));
	// the brim: a flat ellipse
	const ImVec2 bc = P(0, 0);
	draw->AddEllipseFilled(bc, ImVec2(0.78f * w, 0.13f * w), hat, tilt, 24);
	draw->AddEllipseFilled(ImVec2(bc.x, bc.y + 0.03f * w), ImVec2(0.70f * w, 0.07f * w), shade, tilt, 20);
}

void DrawBunnyEars(ImDrawList* draw, ImVec2 c, float w, float tilt, bool backRight)
{
	// Two tall ears on a headband across the head; the back one flops a little.
	const float cs = cosf(tilt), sn = sinf(tilt), side = backRight ? 1.0f : -1.0f;
	auto P = [&](float x, float y) { return ImVec2(c.x + side * x * w * cs - y * w * sn, c.y + side * x * w * sn + y * w * cs); };
	const ImU32 white = IM_COL32(248, 248, 252, 255), pink = IM_COL32(245, 170, 195, 255), band = IM_COL32(240, 150, 185, 255);
	struct Ear { float x, lean; };
	const Ear ears[2] = { { -0.17f, -0.12f }, { 0.20f, 0.42f } };
	for (const Ear& e : ears)
	{
		const float a = tilt + side * e.lean;
		const ImVec2 base = P(e.x, -0.10f);
		const ImVec2 mid(base.x + sinf(a) * 0.52f * w, base.y - cosf(a) * 0.52f * w);
		draw->AddEllipseFilled(mid, ImVec2(0.15f * w, 0.52f * w), white, a, 20);
		draw->AddEllipseFilled(ImVec2(mid.x + sinf(a) * 0.04f * w, mid.y - cosf(a) * 0.04f * w), ImVec2(0.07f * w, 0.38f * w), pink, a, 16);
	}
	// the headband, arched over the head
	ImVec2 arc[9];
	for (int i = 0; i < 9; ++i)
	{
		const float x = -0.46f + 0.92f * i / 8;
		arc[i] = P(x, -0.10f + 0.10f * (x / 0.46f) * (x / 0.46f));
	}
	draw->AddPolyline(arc, 9, band, 0, (std::max)(1.5f, 0.11f * w));
}

namespace
{
	struct Placement { ImVec2 at; float width, tilt; bool backRight; bool ok; };

	Placement PlaceOnSprite(int character, ImVec2 min, ImVec2 max, float u, float v, float width, float du, float dv, float vScale,
		float minWidth = 0.0f)
	{
		Placement p = {};
		const HatSpot& h = kHats[character];
		if (fabsf(du) < 1e-4f || fabsf(dv) < 1e-4f)
			return p;
		const float sx = min.x + u * (max.x - min.x);
		const float sy = min.y + v * (max.y - min.y);
		if (sx < min.x - 4 || sx > max.x + 4 || sy < min.y - 4)
			return p;   // the head is outside the part drawn
		p.width = h.width * vScale * (max.y - min.y) / fabsf(dv);
		if (minWidth > 0)
			p.width = (std::max)(p.width, minWidth);
		else if (p.width < 5)
			return p;
		const bool mirrored = du < 0;
		p.at = ImVec2(sx, sy);
		p.tilt = mirrored ? -h.tilt : h.tilt;
		p.backRight = !mirrored;   // the sprites face left: the back of the head is on the right
		p.ok = true;
		(void)width;
		return p;
	}
}

void HatOnSprite(ImDrawList* draw, int character, ImVec2 min, ImVec2 max, ImVec2 uv0, ImVec2 uv1, float minWidth)
{
	if (g_theme == Theme_None || character < 0 || character >= (int)(sizeof(kHats) / sizeof(kHats[0])))
		return;
	const HatSpot& h = kHats[character];
	const float du = uv1.x - uv0.x, dv = uv1.y - uv0.y;
	if (fabsf(du) < 1e-4f || fabsf(dv) < 1e-4f)
		return;
	const Placement p = PlaceOnSprite(character, min, max, (h.x - uv0.x) / du, (h.y - uv0.y) / dv, h.width, du, dv, 1.0f, minWidth);
	if (p.ok)
		DrawHeadPiece(draw, p.at, p.width, p.tilt, p.backRight);
}

void HatOnLargeSprite(ImDrawList* draw, int character, ImVec2 min, ImVec2 max, ImVec2 uv0, ImVec2 uv1)
{
	if (g_theme == Theme_None || character < 0 || character >= (int)(sizeof(kHats) / sizeof(kHats[0])))
		return;
	const HatSpot& h = kHats[character];
	float u, v, vScale;
	if (!PaletteThumbnails::ThumbToLarge(character, h.x, h.y, &u, &v, &vScale))
		return;
	const float du = uv1.x - uv0.x, dv = uv1.y - uv0.y;
	if (fabsf(du) < 1e-4f || fabsf(dv) < 1e-4f)
		return;
	const Placement p = PlaceOnSprite(character, min, max, (u - uv0.x) / du, (v - uv0.y) / dv, h.width, du, dv, vScale);
	if (p.ok)
		DrawHeadPiece(draw, p.at, p.width, p.tilt, p.backRight);
}

void HatOnLogo(ImDrawList* draw, ImVec2 min, ImVec2 max)
{
	if (g_theme == Theme_None)
		return;
	// In the logo picture's own pixels (341 x 192): the circle's top is at 171, 0 and it is about
	// 65 px round, so a brim 104 px wide at 171, 17 sits on it (frontend/web/themes.js, LOGO_*).
	const float k = (max.x - min.x) / 341.0f;
	const ImVec2 brim(min.x + 171.0f * k, min.y + 17.0f * k);
	const float w = 104.0f * k, tilt = -0.22f;
	switch (g_theme)
	{
	case Theme_Easter: DrawBunnyEars(draw, brim, w * 0.7f, tilt, true); break;
	case Theme_Anniversary:
	case Theme_NewYear: DrawPartyHat(draw, brim, w * 0.52f, tilt); break;
	case Theme_Halloween: DrawWitchHat(draw, brim, w * 1.05f, tilt, true); break;
	default: DrawSantaHat(draw, brim, w, tilt, true); break;
	}
}

void HatOnSquare(ImDrawList* draw, ImVec2 min, ImVec2 max)
{
	if (g_theme == Theme_None)
		return;
	const float s = max.x - min.x;
	if (s < 14)
		return;
	DrawHeadPiece(draw, ImVec2(min.x + s * 0.36f, min.y + s * 0.24f), s * 0.52f, -0.35f, false);
}

void DrawCentrepiece(ImDrawList* draw, Theme theme, ImVec2 b, float H)
{
	switch (theme)
	{
	case Theme_Easter: DrawEggBasket(draw, b, H); break;
	case Theme_Anniversary: DrawCake(draw, b, H, g_anniversaryYears); break;
	case Theme_Halloween: DrawPumpkinPatch(draw, b, H); break;
	case Theme_Christmas:
	case Theme_NewYear: DrawTree(draw, b, H); break;
	default: break;
	}
}

void MainWindowBack()
{
	if (!Settings::settingsIni.seasonalSnow)
		return;
	ImGuiWindow* w = ImGui::GetCurrentWindow();
	if (g_theme == Theme_NewYear || g_theme == Theme_Anniversary)
		DrawFireworks(w->DrawList, w->InnerRect.Min, w->InnerRect.Max, w->ID);
	else if (g_theme == Theme_Halloween)
		DrawBats(w->DrawList, w->InnerRect.Min, w->InnerRect.Max, w->ID);
}

namespace
{
	// "9th", "21st", "12th" in English; "9.º" in Spanish.
	std::string Ordinal(int n)
	{
		if (Localization::GetCurrentLanguage() == "es")
			return std::to_string(n) + ".\xC2\xBA";
		const int tens = n % 100, ones = n % 10;
		const char* suffix = (tens >= 11 && tens <= 13) ? "th" : ones == 1 ? "st" : ones == 2 ? "nd" : ones == 3 ? "rd" : "th";
		return std::to_string(n) + suffix;
	}

	// A line of text over the centrepiece: a small line, a big gold one, and an optional small
	// line under it.
	float DrawSign(ImDrawList* draw, ImVec2 at, float width, const std::string& caption, const std::string& big, ImVec4 colour,
		const std::string& after = std::string())
	{
		const float font = ImGui::GetFontSize();
		const ImVec2 ls = ImGui::CalcTextSize(caption.c_str());
		draw->AddText(ImVec2(at.x + (width - ls.x) * 0.5f, at.y + font * 0.3f), IM_COL32(255, 220, 140, 255), caption.c_str());
		LabUi::PushFontPx(font * 2.6f);
		const ImVec2 bs = ImGui::CalcTextSize(big.c_str());
		const ImVec2 bp(at.x + (width - bs.x) * 0.5f, at.y + font * 1.4f);
		const float twinkle = 0.85f + 0.15f * sinf((float)ImGui::GetTime() * 2.0f);
		draw->AddText(ImVec2(bp.x + 2, bp.y + 2), IM_COL32(40, 15, 10, 200), big.c_str());
		draw->AddText(bp, ImGui::GetColorU32(ImVec4(colour.x, colour.y * twinkle, colour.z, 1.0f)), big.c_str());
		ImGui::PopFont();
		float used = font * 1.4f + bs.y + font * 0.4f;
		if (!after.empty())
		{
			const ImVec2 as = ImGui::CalcTextSize(after.c_str());
			draw->AddText(ImVec2(at.x + (width - as.x) * 0.5f, at.y + used - font * 0.2f), IM_COL32(255, 220, 140, 255), after.c_str());
			used += as.y + font * 0.2f;
		}
		return used;
	}
}

void NavDecoration()
{
	if (g_theme == Theme_None)
		return;
	ImVec2 avail = ImGui::GetContentRegionAvail();
	ImVec2 at = ImGui::GetCursorScreenPos();
	const float font = ImGui::GetFontSize();
	ImDrawList* draw = ImGui::GetWindowDrawList();

	// Only ever the free space under the list: nothing is drawn outside it, and each piece is
	// left out when it does not fit.
	if (avail.y < font * 3.5f || avail.x < font * 3)
		return;
	draw->PushClipRect(at, ImVec2(at.x + avail.x, at.y + avail.y), true);

	// New Year: the year over the tree. The anniversary: how old BBCF is over the cake.
	if (avail.y >= font * (g_theme == Theme_Anniversary ? 9.5f : 8.0f) && (g_theme == Theme_NewYear || g_theme == Theme_Anniversary))
	{
		float used = 0;
		if (g_theme == Theme_NewYear)
			used = DrawSign(draw, at, avail.x, L(g_december ? "Almost here:" : "Happy New Year!"), std::to_string(g_year), ImVec4(1.0f, 0.82f, 0.30f, 1));
		else
			used = DrawSign(draw, at, avail.x, L("Happy"), Ordinal(g_anniversaryYears), ImVec4(1.0f, 0.80f, 0.35f, 1), L("birthday, BBCF!"));
		at.y += used;
		avail.y -= used;
	}

	const float height = (std::min)({ avail.y - font * 0.5f, avail.x * 0.95f, font * 8.0f });
	if (height >= font * 3.5f)
		DrawCentrepiece(draw, g_theme, ImVec2(at.x + avail.x * 0.5f, at.y + avail.y - font * 0.3f), height);
	draw->PopClipRect();
}

bool GreetingOpen() { return g_modalOpen; }

namespace
{
	// A popup only where nothing is being played: the title screen and the menus. Anywhere
	// else (a match, character select, an online lobby) it is a top-bar notification.
	bool QuietScreen(int state)
	{
		return state == GameState_TitleScreen || state == GameState_MainMenu || state == GameState_StoryMenu ||
			state == GameState_GalleryMenu || state == GameState_ReplayMenu || state == GameState_TutorialMenu;
	}

	std::string GreetingTitle()
	{
		switch (g_greetKind)
		{
		case Theme_Christmas: return L("Merry Christmas!");
		case Theme_NewYear: return L("Happy New Year!");
		case Theme_Easter: return L("Happy Easter!");
		case Theme_Anniversary: return FormatText(L("Happy %s birthday, BBCF!").c_str(), Ordinal(g_greetYear - kBbcfSteamYear).c_str());
		case Theme_Halloween: return L("Happy Halloween!");
		default: return "";
		}
	}

	std::string GreetingMessage()
	{
		switch (g_greetKind)
		{
		case Theme_Christmas: return L("Thanks for playing with the Improvement Mod this year. Have a good one!");
		case Theme_NewYear: return FormatText(L("Welcome to %d. See you in the lab!").c_str(), g_greetYear);
		case Theme_Easter: return L("Hope you find all the eggs. See you in the lab!");
		case Theme_Anniversary: return FormatText(L("BBCF came out on PC %d years ago today. Thanks for keeping it alive!").c_str(), g_greetYear - kBbcfSteamYear);
		case Theme_Halloween: return L("Trick or treat! Watch out for what lurks in the lab tonight.");
		default: return "";
		}
	}

	std::string GreetingNotification()
	{
		switch (g_greetKind)
		{
		case Theme_Christmas: return L("Merry Christmas from the BBCF Improvement Mod!");
		case Theme_NewYear: return FormatText(L("Happy New Year! Welcome to %d.").c_str(), g_greetYear);
		case Theme_Easter: return L("Happy Easter from the BBCF Improvement Mod!");
		case Theme_Anniversary: return FormatText(L("Happy %s birthday, BBCF! Thanks for keeping it alive.").c_str(), Ordinal(g_greetYear - kBbcfSteamYear).c_str());
		case Theme_Halloween: return L("Happy Halloween from the BBCF Improvement Mod!");
		default: return "";
		}
	}

	void NotifyGreeting()
	{
		if (g_notificationBar)
			g_notificationBar->AddNotification("%s", GreetingNotification().c_str());
	}

	ImVec4 GreetingColour()
	{
		switch (g_greetKind)
		{
		case Theme_Christmas: return ImVec4(1.0f, 0.36f, 0.36f, 1.0f);
		case Theme_Easter: return ImVec4(0.80f, 0.68f, 1.0f, 1.0f);
		case Theme_Halloween: return ImVec4(1.0f, 0.55f, 0.15f, 1.0f);
		default: return ImVec4(1.0f, 0.82f, 0.32f, 1.0f);
		}
	}

	int g_lastState = -1;
	double g_stateSince = 0;
}

void DrawGreeting()
{
	if (!g_greetDue && !g_modalOpen)
		return;
	if (!g_gameVals.pGameState)
		return;
	const int state = *g_gameVals.pGameState;
	if (state != g_lastState)
	{
		g_lastState = state;
		g_stateSince = ImGui::GetTime();
	}
	if (g_greetDue)
	{
		// Wait for a screen that stays: booting straight into a mode passes the title screen
		// for a moment, and that is not a place to put a popup.
		if (state == GameState_ArcsysLogo || state == GameState_IntroVideoPlaying || ImGui::GetTime() - g_stateSince < 1.0)
			return;
		g_greetDue = false;
		LOG(1, "[Seasonal] greeting %s (%d) on game state %d: %s\n", GreetingName(g_greetKind), g_greetYear, state,
			QuietScreen(state) ? "popup" : "notification");
		if (QuietScreen(state))
		{
			g_modalOpen = true;
			g_modalJustOpened = true;
		}
		else
			NotifyGreeting();
	}
	if (!g_modalOpen)
		return;

	const char* id = "##SeasonalGreeting";
	if (g_modalJustOpened)
	{
		ImGui::OpenPopup(id);
		g_modalJustOpened = false;
		g_modalSince = ImGui::GetTime();
	}
	ImGui::GetIO().MouseDrawCursor = true;
	const float font = ImGui::GetFontSize();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2((std::max)(520.0f, font * 40), (std::max)(330.0f, font * 25)), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
	{
		if (!ImGui::IsPopupOpen(id))
			g_modalOpen = false;
		return;
	}
	if (!QuietScreen(state))
	{
		// Play started with it still up: it becomes a notification instead of sitting in the way.
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		g_modalOpen = false;
		NotifyGreeting();
		return;
	}
	// The popup is dressed as its own festivity, whatever look the windows have.
	const Theme windowsTheme = g_theme;
	g_theme = g_greetKind;
	WindowBack();
	ImGuiWindow* win = ImGui::GetCurrentWindow();
	ImDrawList* draw = win->DrawList;
	const ImRect r = win->InnerRect;
	if (g_greetKind == Theme_NewYear || g_greetKind == Theme_Anniversary)
		DrawFireworks(draw, r.Min, r.Max, 77);
	else if (g_greetKind == Theme_Halloween)
		DrawBats(draw, r.Min, r.Max, 77);

	const std::string title = GreetingTitle();
	ImGui::Dummy(ImVec2(0, font * 0.8f));
	LabUi::PushFontPx(font * 2.6f);
	const float tw = ImGui::CalcTextSize(title.c_str()).x;
	ImGui::SetCursorPosX((ImGui::GetWindowWidth() - tw) * 0.5f);
	ImGui::TextColored(GreetingColour(), "%s", title.c_str());
	ImGui::PopFont();
	if (g_greetKind == Theme_NewYear)
	{
		const std::string big = std::to_string(g_greetYear);
		LabUi::PushFontPx(font * 4.0f);
		const float yw = ImGui::CalcTextSize(big.c_str()).x;
		ImGui::SetCursorPosX((ImGui::GetWindowWidth() - yw) * 0.5f);
		ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.45f, 1.0f), "%s", big.c_str());
		ImGui::PopFont();
	}

	// The centrepiece in the middle of the free space, above the message and the button.
	const float buttonH = ImGui::GetFrameHeight();
	const float bottomBlock = font * 2.2f + buttonH + font;
	const ImVec2 cur = ImGui::GetCursorScreenPos();
	const float space = r.Max.y - bottomBlock - cur.y;
	if (space > font * 4)
		DrawCentrepiece(draw, g_greetKind, ImVec2((r.Min.x + r.Max.x) * 0.5f, cur.y + space - font * 0.2f), (std::min)(space, font * 11.0f));

	const std::string message = GreetingMessage();
	ImGui::SetCursorScreenPos(ImVec2(cur.x, r.Max.y - bottomBlock + font * 0.4f));
	const float mw = ImGui::CalcTextSize(message.c_str()).x;
	ImGui::SetCursorPosX((std::max)(ImGui::GetStyle().WindowPadding.x, (ImGui::GetWindowWidth() - mw) * 0.5f));
	ImGui::TextUnformatted(message.c_str());
	ImGui::Dummy(ImVec2(0, font * 0.6f));
	const std::string ok = L("Thanks!");
	const float bw = ImGui::CalcTextSize(ok.c_str()).x + font * 4;
	ImGui::SetCursorPosX((ImGui::GetWindowWidth() - bw) * 0.5f);
	// A moment before it can be dismissed, so a key already held does not close it unseen.
	const bool ready = ImGui::GetTime() - g_modalSince > 0.6;
	if ((ImGui::Button(ok.c_str(), ImVec2(bw, 0)) || (ready && (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_Enter)))) && ready)
	{
		ImGui::CloseCurrentPopup();
		g_modalOpen = false;
	}
	WindowFront();
	g_theme = windowsTheme;
	ImGui::EndPopup();
}
}
