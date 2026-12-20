#include "DbTheme.h"
#include "imgui_internal.h"
#include "Overlay/Seasonal.h"

#include <algorithm>

namespace DbTheme
{
namespace
{
	ImVec4 Rgb(int hex, float a = 1.0f)
	{
		return ImVec4(((hex >> 16) & 255) / 255.0f, ((hex >> 8) & 255) / 255.0f, (hex & 255) / 255.0f, a);
	}

	// Midnight: dark blue-grey surfaces, one blue accent.
	Palette Make()
	{
		Palette p;
		p.accent = ImVec4(0.27f, 0.56f, 0.96f, 1); p.accentHover = ImVec4(0.36f, 0.64f, 1.0f, 1); p.accentText = Rgb(0xFFFFFF);
		p.good = ImVec4(0.36f, 0.82f, 0.52f, 1); p.bad = ImVec4(0.95f, 0.45f, 0.40f, 1); p.gold = ImVec4(1.0f, 0.78f, 0.24f, 1);
		p.text = ImVec4(0.93f, 0.95f, 0.98f, 1); p.textSoft = ImVec4(0.66f, 0.71f, 0.79f, 1); p.textFaint = ImVec4(0.45f, 0.50f, 0.58f, 1);
		p.windowBg = ImVec4(0.055f, 0.066f, 0.086f, 1); p.panel = ImVec4(0.090f, 0.106f, 0.137f, 1);
		p.row = ImVec4(0.105f, 0.124f, 0.160f, 1); p.rowHover = ImVec4(0.140f, 0.168f, 0.218f, 1);
		p.field = ImVec4(0.145f, 0.170f, 0.215f, 1); p.fieldHover = ImVec4(0.180f, 0.210f, 0.265f, 1);
		p.line = ImVec4(0.20f, 0.24f, 0.30f, 1); p.barTrack = ImVec4(0.14f, 0.16f, 0.20f, 1);
		return p;
	}

	// Christmas (Overlay/Seasonal.h): warm dark surfaces and a red accent. good / bad / gold
	// keep their meaning and their colours.
	Palette MakeChristmas()
	{
		Palette p = Make();
		p.accent = ImVec4(0.80f, 0.17f, 0.22f, 1); p.accentHover = ImVec4(0.90f, 0.27f, 0.30f, 1);
		p.textSoft = ImVec4(0.78f, 0.71f, 0.70f, 1); p.textFaint = ImVec4(0.56f, 0.48f, 0.47f, 1);
		p.windowBg = ImVec4(0.075f, 0.055f, 0.055f, 1); p.panel = ImVec4(0.118f, 0.086f, 0.086f, 1);
		p.row = ImVec4(0.140f, 0.100f, 0.100f, 1); p.rowHover = ImVec4(0.200f, 0.130f, 0.130f, 1);
		p.field = ImVec4(0.190f, 0.125f, 0.125f, 1); p.fieldHover = ImVec4(0.250f, 0.160f, 0.160f, 1);
		p.line = ImVec4(0.32f, 0.22f, 0.20f, 1); p.barTrack = ImVec4(0.20f, 0.13f, 0.13f, 1);
		return p;
	}

	// The other seasonal looks: their accent, and surfaces built up from their window colour.
	Palette MakeSeasonal(Seasonal::Theme theme)
	{
		if (theme == Seasonal::Theme_Christmas || theme == Seasonal::Theme_NewYear)
			return MakeChristmas();
		Palette p = Make();
		const ImVec4 a = Seasonal::ThemeAccent(theme), bg = Seasonal::ThemeSurface(theme);
		auto lift = [&](float k) { return ImVec4((std::min)(1.0f, bg.x * k), (std::min)(1.0f, bg.y * k), (std::min)(1.0f, bg.z * k), 1); };
		p.accent = a;
		p.accentHover = ImVec4((std::min)(1.0f, a.x * 1.15f + 0.05f), (std::min)(1.0f, a.y * 1.15f + 0.05f), (std::min)(1.0f, a.z * 1.15f + 0.05f), 1);
		p.windowBg = bg; p.panel = lift(1.55f); p.row = lift(1.85f); p.rowHover = lift(2.6f);
		p.field = lift(2.5f); p.fieldHover = lift(3.2f); p.line = lift(4.2f); p.barTrack = lift(2.6f);
		return p;
	}

	// A function's static: other files' static objects may read the palette before this file's
	// globals are made.
	const Palette& Current()
	{
		static const Palette palette = Make();
		static Palette seasonal[Seasonal::Theme_Count];
		static bool made[Seasonal::Theme_Count] = {};
		const Seasonal::Theme theme = Seasonal::Current();
		if (theme == Seasonal::Theme_None)
			return palette;
		if (!made[theme])
		{
			seasonal[theme] = MakeSeasonal(theme);
			made[theme] = true;
		}
		return seasonal[theme];
	}
}

const Palette& P() { return Current(); }

ImU32 Col(const ImVec4& c, float alpha) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }

ImVec4 RateColour(double rate)
{
	// 35% and below fully bad, 65% and above fully good, the soft text colour at 50%.
	const double t = (std::max)(0.0, (std::min)(1.0, (rate - 0.35) / 0.30));
	const ImVec4& a = t < 0.5 ? Current().bad : Current().textSoft;
	const ImVec4& b = t < 0.5 ? Current().textSoft : Current().good;
	const float k = (float)(t < 0.5 ? t * 2 : (t - 0.5) * 2);
	return ImVec4(a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k, 1.0f);
}

Scope::Scope()
{
	const Palette& p = Current();
	ImGui::PushStyleColor(ImGuiCol_Text, p.text);
	ImGui::PushStyleColor(ImGuiCol_TextDisabled, p.textFaint);
	ImGui::PushStyleColor(ImGuiCol_FrameBg, p.field);
	ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_FrameBgActive, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_Button, p.field);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.accent);
	ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.35f));
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.25f));
	ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.45f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, p.panel);
	ImGui::PushStyleColor(ImGuiCol_Border, p.line);
	ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
	ImGui::PushStyleColor(ImGuiCol_Separator, p.line);
	ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
	ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_CheckMark, p.accent);
	ImGui::PushStyleColor(ImGuiCol_SliderGrab, p.accent);
	ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, p.accentHover);
	ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, p.panel);
	ImGui::PushStyleColor(ImGuiCol_TableBorderLight, p.line);
	ImGui::PushStyleColor(ImGuiCol_TableBorderStrong, p.line);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12, 8));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12, 8));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 8.0f);
}

Scope::~Scope()
{
	ImGui::PopStyleVar(6);
	ImGui::PopStyleColor(23);
}

namespace
{
	template <class F>
	bool SmallToggle(F draw)
	{
		const ImVec2 pad = ImGui::GetStyle().FramePadding;
		const float small = 3.0f;
		// next to a taller control on the same line: drop to its middle
		ImGuiWindow* w = ImGui::GetCurrentWindow();
		if (w->DC.IsSameLine && pad.y > small)
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (pad.y - small));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, small));
		const bool r = draw();
		ImGui::PopStyleVar();
		return r;
	}
}

bool Checkbox(const char* label, bool* v)
{
	return SmallToggle([&] { return ImGui::Checkbox(label, v); });
}

bool RadioButton(const char* label, bool active)
{
	return SmallToggle([&] { return ImGui::RadioButton(label, active); });
}
}
