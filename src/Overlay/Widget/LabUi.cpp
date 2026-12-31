#include "LabUi.h"

#include "Overlay/Widget/BrandIcons.h"
#include "Overlay/Window/DbTheme.h"
#include "Palette/PaletteThumbnails.h"
#include "Overlay/imgui_utils.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace LabUi
{
namespace
{
	const DbTheme::Palette& P() { return DbTheme::P(); }

	ImU32 C(const ImVec4& c, float alpha) { return DbTheme::Col(c, alpha); }

	// The open cards (child windows), for EndCard.
	struct CardState
	{
		ImGuiID id = 0;
		float height = 0.0f;
		bool row = true;
		bool hovered = false;   // drawn hovered this frame (last frame's hover)
	};
	CardState g_cards[6];
	int g_cardDepth = 0;
	float g_veil = 0.0f;
	ImRect g_lastCard;
	bool g_lastCardHovered = false;
}

float Em() { return ImGui::GetFontSize() / 13.0f; }

void PushFontPx(float px)
{
	// the factors ImGui::UpdateCurrentFontSize applies on top of the base size
	ImGuiContext& g = *GImGui;
	float scale = g.Style.FontScaleMain * g.Style.FontScaleDpi;
	if (g.CurrentWindow)
		scale *= g.CurrentWindow->FontWindowScale;
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
	scale *= g.IO.FontGlobalScale;
	if (g.Font)
		scale *= g.Font->Scale;
#endif
	ImGui::PushFont(nullptr, scale > 0.0f ? px / scale : px);
}

ImU32 Text(float a) { return C(P().text, a); }
ImU32 Soft(float a) { return C(P().textSoft, a); }
ImU32 Faint(float a) { return C(P().textFaint, a); }
ImU32 Accent(float a) { return C(P().accent, a); }
ImU32 Good(float a) { return C(P().good, a); }
ImU32 Bad(float a) { return C(P().bad, a); }
ImU32 Gold(float a) { return C(P().gold, a); }
ImU32 Panel(float a) { return C(P().panel, a); }
ImU32 Row(float a) { return C(P().row, a); }
ImU32 RowHover(float a) { return C(P().rowHover, a); }
ImU32 Field(float a) { return C(P().field, a); }
ImU32 FieldHover(float a) { return C(P().fieldHover, a); }
ImU32 Line(float a) { return C(P().line, a); }

namespace
{
	// What each Scope covered up, so a dialog opened from inside one can put it back (Unscoped).
	const ImGuiCol kScopeColors[] = {
		ImGuiCol_Text, ImGuiCol_TextDisabled, ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive,
		ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header, ImGuiCol_HeaderHovered,
		ImGuiCol_HeaderActive, ImGuiCol_PopupBg, ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_CheckMark,
		ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive, ImGuiCol_ScrollbarBg, ImGuiCol_ScrollbarGrab };
	struct Saved
	{
		ImVec4 colors[IM_ARRAYSIZE(kScopeColors)];
		float frameRounding, popupRounding, childRounding, frameBorder;
		ImVec2 framePadding, itemSpacing, windowPadding;
	};
	Saved g_saved[8];
	int g_scopeDepth = 0;
}

Scope::Scope()
{
	const DbTheme::Palette& p = P();
	const float em = Em();
	{
		const ImGuiStyle& s = ImGui::GetStyle();
		Saved& saved = g_saved[(std::min)(g_scopeDepth, 7)];
		for (int i = 0; i < IM_ARRAYSIZE(kScopeColors); ++i)
			saved.colors[i] = s.Colors[kScopeColors[i]];
		saved.frameRounding = s.FrameRounding; saved.popupRounding = s.PopupRounding;
		saved.childRounding = s.ChildRounding; saved.frameBorder = s.FrameBorderSize;
		saved.framePadding = s.FramePadding; saved.itemSpacing = s.ItemSpacing; saved.windowPadding = s.WindowPadding;
		++g_scopeDepth;
	}
	ImGui::PushStyleColor(ImGuiCol_Text, p.text);
	ImGui::PushStyleColor(ImGuiCol_TextDisabled, p.textFaint);
	ImGui::PushStyleColor(ImGuiCol_FrameBg, p.field);
	ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_FrameBgActive, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_Button, p.field);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.fieldHover);
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.accent);
	ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.30f));
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.06f));
	ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(p.accent.x, p.accent.y, p.accent.z, 0.40f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, p.panel);
	ImGui::PushStyleColor(ImGuiCol_Border, p.line);
	ImGui::PushStyleColor(ImGuiCol_Separator, p.line);
	ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(1, 1, 1, 1));
	ImGui::PushStyleColor(ImGuiCol_SliderGrab, p.accent);
	ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, p.accentHover);
	ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
	ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, p.fieldHover);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * em, 5.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * em, 6.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 10.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
	ImGui::PushHelpMarkersAsHover();
}

Scope::~Scope()
{
	ImGui::PopHelpMarkersAsHover();
	ImGui::PopStyleVar(7);
	ImGui::PopStyleColor(19);
	--g_scopeDepth;
}

Unscoped::Unscoped()
{
	m_active = g_scopeDepth > 0;
	if (!m_active)
		return;
	const Saved& saved = g_saved[(std::min)(g_scopeDepth - 1, 7)];
	for (int i = 0; i < IM_ARRAYSIZE(kScopeColors); ++i)
		ImGui::PushStyleColor(kScopeColors[i], saved.colors[i]);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, saved.frameRounding);
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, saved.framePadding);
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, saved.itemSpacing);
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, saved.popupRounding);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, saved.childRounding);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, saved.windowPadding);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, saved.frameBorder);
	m_helpMarkers = ImGui::SuspendHelpMarkersAsHover();
}

Unscoped::~Unscoped()
{
	if (!m_active)
		return;
	ImGui::ResumeHelpMarkersAsHover(m_helpMarkers);
	ImGui::PopStyleVar(7);
	ImGui::PopStyleColor(IM_ARRAYSIZE(kScopeColors));
}

void DrawIcon(ImDrawList* draw, Icon icon, const ImVec2& c, float size, ImU32 col)
{
	const float s = size / 16.0f;   // icons are designed on a 16 px square
	const float t = 1.5f * s;
	auto P2 = [&](float x, float y) { return ImVec2(c.x + (x - 8.0f) * s, c.y + (y - 8.0f) * s); };
	switch (icon)
	{
	case Icon_Import:
	case Icon_Export:
	{
		// the tray
		const ImVec2 tray[4] = { P2(2.5f, 10.0f), P2(2.5f, 13.5f), P2(13.5f, 13.5f), P2(13.5f, 10.0f) };
		draw->AddPolyline(tray, 4, col, ImDrawFlags_None, t);
		draw->AddLine(P2(8.0f, 2.0f), P2(8.0f, 10.0f), col, t);
		if (icon == Icon_Import)
		{
			const ImVec2 head[3] = { P2(4.5f, 6.5f), P2(8.0f, 10.0f), P2(11.5f, 6.5f) };
			draw->AddPolyline(head, 3, col, ImDrawFlags_None, t);
		}
		else
		{
			const ImVec2 head[3] = { P2(4.5f, 5.5f), P2(8.0f, 2.0f), P2(11.5f, 5.5f) };
			draw->AddPolyline(head, 3, col, ImDrawFlags_None, t);
		}
		break;
	}
	case Icon_More:
		for (int i = 0; i < 3; ++i)
			draw->AddCircleFilled(P2(3.5f + 4.5f * i, 8.0f), 1.5f * s, col, 12);
		break;
	case Icon_Play:
		draw->AddTriangleFilled(P2(4.5f, 3.0f), P2(13.0f, 8.0f), P2(4.5f, 13.0f), col);
		break;
	case Icon_Edit:
	{
		const ImVec2 pen[5] = { P2(3.0f, 13.0f), P2(3.8f, 9.8f), P2(11.0f, 2.6f), P2(13.4f, 5.0f), P2(6.2f, 12.2f) };
		draw->AddPolyline(pen, 5, col, ImDrawFlags_Closed, 1.3f * s);
		break;
	}
	case Icon_Volume:
	{
		const ImVec2 body[6] = { P2(2.0f, 6.0f), P2(5.0f, 6.0f), P2(9.0f, 2.5f), P2(9.0f, 13.5f), P2(5.0f, 10.0f), P2(2.0f, 10.0f) };
		draw->AddConvexPolyFilled(body, 6, col);
		draw->PathArcTo(P2(9.0f, 8.0f), 3.2f * s, -0.9f, 0.9f, 8);
		draw->PathStroke(col, 0, t);
		draw->PathArcTo(P2(9.0f, 8.0f), 5.8f * s, -0.9f, 0.9f, 10);
		draw->PathStroke(col, 0, t);
		break;
	}
	case Icon_Muted:
	{
		const ImVec2 body[6] = { P2(2.0f, 6.0f), P2(5.0f, 6.0f), P2(9.0f, 2.5f), P2(9.0f, 13.5f), P2(5.0f, 10.0f), P2(2.0f, 10.0f) };
		draw->AddConvexPolyFilled(body, 6, col);
		draw->AddLine(P2(11.0f, 5.5f), P2(15.0f, 10.5f), col, t);
		draw->AddLine(P2(15.0f, 5.5f), P2(11.0f, 10.5f), col, t);
		break;
	}
	case Icon_Trash:
	{
		draw->AddLine(P2(2.5f, 4.0f), P2(13.5f, 4.0f), col, t);                     // lid
		const ImVec2 handle[4] = { P2(6.0f, 4.0f), P2(6.0f, 2.2f), P2(10.0f, 2.2f), P2(10.0f, 4.0f) };
		draw->AddPolyline(handle, 4, col, 0, t);
		const ImVec2 bin[4] = { P2(3.8f, 4.0f), P2(4.8f, 14.0f), P2(11.2f, 14.0f), P2(12.2f, 4.0f) };
		draw->AddPolyline(bin, 4, col, 0, t);
		draw->AddLine(P2(6.6f, 6.5f), P2(6.9f, 11.8f), col, t * 0.8f);
		draw->AddLine(P2(9.4f, 6.5f), P2(9.1f, 11.8f), col, t * 0.8f);
		break;
	}
	case Icon_Close:
		draw->AddLine(P2(4.0f, 4.0f), P2(12.0f, 12.0f), col, t);
		draw->AddLine(P2(12.0f, 4.0f), P2(4.0f, 12.0f), col, t);
		break;
	case Icon_Plus:
		draw->AddLine(P2(8.0f, 3.0f), P2(8.0f, 13.0f), col, t);
		draw->AddLine(P2(3.0f, 8.0f), P2(13.0f, 8.0f), col, t);
		break;
	case Icon_Settings:
		draw->AddLine(P2(2.0f, 5.0f), P2(14.0f, 5.0f), col, 1.3f * s);
		draw->AddLine(P2(2.0f, 11.0f), P2(14.0f, 11.0f), col, 1.3f * s);
		draw->AddCircleFilled(P2(6.0f, 5.0f), 2.4f * s, Field(), 16);
		draw->AddCircle(P2(6.0f, 5.0f), 2.4f * s, col, 16, 1.3f * s);
		draw->AddCircleFilled(P2(10.5f, 11.0f), 2.4f * s, Field(), 16);
		draw->AddCircle(P2(10.5f, 11.0f), 2.4f * s, col, 16, 1.3f * s);
		break;
	case Icon_Gear:
	{
		// Eight teeth around a ring, a hole in the middle.
		const ImVec2 g = P2(8.0f, 8.0f);
		for (int k = 0; k < 8; ++k)
		{
			const float a = k * 3.14159265f / 4.0f;
			const ImVec2 dir(std::cos(a), std::sin(a)), side(-dir.y, dir.x);
			const float r0 = 4.6f * s, r1 = 6.9f * s, w = 1.25f * s;
			const ImVec2 q[4] = {
				ImVec2(g.x + dir.x * r0 - side.x * w, g.y + dir.y * r0 - side.y * w),
				ImVec2(g.x + dir.x * r1 - side.x * w * 0.8f, g.y + dir.y * r1 - side.y * w * 0.8f),
				ImVec2(g.x + dir.x * r1 + side.x * w * 0.8f, g.y + dir.y * r1 + side.y * w * 0.8f),
				ImVec2(g.x + dir.x * r0 + side.x * w, g.y + dir.y * r0 + side.y * w) };
			draw->AddConvexPolyFilled(q, 4, col);
		}
		draw->AddCircle(g, 4.0f * s, col, 20, 2.2f * s);
		break;
	}
	case Icon_List:
		draw->AddRect(P2(2.0f, 3.0f), P2(14.0f, 13.0f), col, 1.5f * s, 0, 1.3f * s);
		draw->AddLine(P2(4.5f, 6.5f), P2(11.5f, 6.5f), col, 1.3f * s);
		draw->AddLine(P2(4.5f, 9.5f), P2(9.0f, 9.5f), col, 1.3f * s);
		break;
	case Icon_Refresh:
	case Icon_Reset:
	{
		// Three quarters of a circle with an arrow head where it ends.
		const bool cw = icon == Icon_Refresh;
		const float r = 5.0f * s;
		const ImVec2 o = P2(8.0f, 8.5f);
		const float a0 = cw ? -1.2f : 4.35f;
		const float a1 = cw ? a0 + 4.9f : a0 - 4.9f;
		draw->PathArcTo(o, r, (std::min)(a0, a1), (std::max)(a0, a1), 20);
		draw->PathStroke(col, ImDrawFlags_None, 1.4f * s);
		const float ah = cw ? a0 : a0;
		const ImVec2 tip(o.x + std::cos(ah) * r, o.y + std::sin(ah) * r);
		const float d = cw ? 1.0f : -1.0f;
		draw->AddLine(tip, ImVec2(tip.x - 3.2f * s * d, tip.y - 0.6f * s), col, 1.4f * s);
		draw->AddLine(tip, ImVec2(tip.x - 0.4f * s * d, tip.y + 3.2f * s), col, 1.4f * s);
		break;
	}
	case Icon_Pause:
		draw->AddRectFilled(P2(4.0f, 3.0f), P2(7.0f, 13.0f), col);
		draw->AddRectFilled(P2(9.0f, 3.0f), P2(12.0f, 13.0f), col);
		break;
	case Icon_Stop:
		draw->AddRectFilled(P2(4.0f, 4.0f), P2(12.0f, 12.0f), col, 1.0f);
		break;
	case Icon_Pin:
	{
		draw->AddRectFilled(P2(5.0f, 1.8f), P2(11.0f, 3.6f), col, 0.8f);              // head
		const ImVec2 body[4] = { P2(6.2f, 3.6f), P2(9.8f, 3.6f), P2(10.6f, 8.6f), P2(5.4f, 8.6f) };
		draw->AddConvexPolyFilled(body, 4, col);
		draw->AddRectFilled(P2(3.4f, 8.6f), P2(12.6f, 10.2f), col, 0.8f);             // collar
		draw->AddLine(P2(8.0f, 10.2f), P2(8.0f, 14.8f), col, t);                       // needle
		break;
	}
	case Icon_Step:
		draw->AddTriangleFilled(P2(3.5f, 3.0f), P2(10.5f, 8.0f), P2(3.5f, 13.0f), col);
		draw->AddRectFilled(P2(11.0f, 3.0f), P2(13.0f, 13.0f), col);
		break;
	case Icon_Rewind:
		draw->AddTriangleFilled(P2(8.0f, 3.0f), P2(8.0f, 13.0f), P2(1.5f, 8.0f), col);
		draw->AddTriangleFilled(P2(14.5f, 3.0f), P2(14.5f, 13.0f), P2(8.0f, 8.0f), col);
		break;
	case Icon_Record:
		draw->AddCircleFilled(P2(8.0f, 8.0f), 5.0f * s, col, 20);
		break;
	case Icon_Person:
		draw->AddCircle(P2(8.0f, 5.0f), 2.8f * s, col, 16, 1.3f * s);
		draw->PathArcTo(P2(8.0f, 14.5f), 5.5f * s, 3.14159f * 1.08f, 3.14159f * 1.92f, 16);
		draw->PathStroke(col, ImDrawFlags_None, 1.3f * s);
		break;
	case Icon_People:
		draw->AddCircle(P2(6.0f, 5.5f), 2.4f * s, col, 16, 1.2f * s);
		draw->PathArcTo(P2(6.0f, 14.5f), 4.8f * s, 3.14159f * 1.08f, 3.14159f * 1.92f, 16);
		draw->PathStroke(col, ImDrawFlags_None, 1.2f * s);
		draw->AddCircle(P2(11.5f, 6.0f), 2.0f * s, col, 16, 1.2f * s);
		draw->PathArcTo(P2(11.5f, 14.0f), 4.0f * s, 3.14159f * 1.25f, 3.14159f * 1.92f, 16);
		draw->PathStroke(col, ImDrawFlags_None, 1.2f * s);
		break;
	case Icon_Block:
		draw->AddCircle(P2(8.0f, 8.0f), 5.5f * s, col, 20, 1.4f * s);
		draw->AddLine(P2(4.1f, 11.9f), P2(11.9f, 4.1f), col, 1.4f * s);
		break;
	case Icon_Eye:
	{
		draw->PathArcTo(P2(8.0f, 12.5f), 7.5f * s, 3.14159f * 1.22f, 3.14159f * 1.78f, 16);
		draw->PathStroke(col, ImDrawFlags_None, 1.3f * s);
		draw->PathArcTo(P2(8.0f, 3.5f), 7.5f * s, 3.14159f * 0.22f, 3.14159f * 0.78f, 16);
		draw->PathStroke(col, ImDrawFlags_None, 1.3f * s);
		draw->AddCircleFilled(P2(8.0f, 8.0f), 2.0f * s, col, 12);
		break;
	}
	case Icon_Download:
	case Icon_Upload:
	{
		draw->AddLine(P2(2.5f, 13.5f), P2(13.5f, 13.5f), col, t);
		draw->AddLine(P2(8.0f, 2.0f), P2(8.0f, 11.0f), col, t);
		const float y = icon == Icon_Download ? 11.0f : 2.0f;
		const float back = icon == Icon_Download ? -3.5f : 3.5f;
		const ImVec2 head[3] = { P2(4.5f, y + back), P2(8.0f, y), P2(11.5f, y + back) };
		draw->AddPolyline(head, 3, col, ImDrawFlags_None, t);
		break;
	}
	case Icon_Grid:
		for (int i = 0; i < 4; ++i)
		{
			const float x = (i % 2) ? 9.0f : 2.5f, y = (i / 2) ? 9.0f : 2.5f;
			draw->AddRect(P2(x, y), P2(x + 4.5f, y + 4.5f), col, 1.0f * s, 0, 1.2f * s);
		}
		break;
	case Icon_Note:
		draw->AddLine(P2(6.0f, 12.0f), P2(6.0f, 3.0f), col, 1.3f * s);
		draw->AddLine(P2(6.0f, 3.0f), P2(13.0f, 1.8f), col, 1.3f * s);
		draw->AddLine(P2(13.0f, 1.8f), P2(13.0f, 10.5f), col, 1.3f * s);
		draw->AddCircleFilled(P2(4.3f, 12.2f), 2.0f * s, col, 12);
		draw->AddCircleFilled(P2(11.3f, 10.8f), 2.0f * s, col, 12);
		break;
	case Icon_Swap:
		draw->AddLine(P2(2.0f, 5.0f), P2(13.0f, 5.0f), col, 1.3f * s);
		draw->AddLine(P2(13.0f, 5.0f), P2(10.0f, 2.0f), col, 1.3f * s);
		draw->AddLine(P2(13.0f, 5.0f), P2(10.0f, 8.0f), col, 1.3f * s);
		draw->AddLine(P2(14.0f, 11.0f), P2(3.0f, 11.0f), col, 1.3f * s);
		draw->AddLine(P2(3.0f, 11.0f), P2(6.0f, 8.0f), col, 1.3f * s);
		draw->AddLine(P2(3.0f, 11.0f), P2(6.0f, 14.0f), col, 1.3f * s);
		break;
	case Icon_Cup:
		draw->PathLineTo(P2(4.0f, 2.5f));
		draw->PathLineTo(P2(12.0f, 2.5f));
		draw->PathArcTo(P2(8.0f, 6.0f), 4.0f * s, 0.0f, 3.14159f, 12);
		draw->PathStroke(col, ImDrawFlags_Closed, 1.3f * s);
		draw->AddLine(P2(8.0f, 10.0f), P2(8.0f, 13.0f), col, 1.3f * s);
		draw->AddLine(P2(5.0f, 13.5f), P2(11.0f, 13.5f), col, 1.3f * s);
		break;
	case Icon_Chart:
		draw->AddLine(P2(2.0f, 14.0f), P2(14.0f, 14.0f), col, 1.3f * s);
		draw->AddRectFilled(P2(3.0f, 8.0f), P2(5.5f, 13.0f), col);
		draw->AddRectFilled(P2(6.8f, 5.0f), P2(9.3f, 13.0f), col);
		draw->AddRectFilled(P2(10.6f, 2.0f), P2(13.1f, 13.0f), col);
		break;
	case Icon_Calendar:
		draw->AddRect(P2(2.0f, 3.0f), P2(14.0f, 14.0f), col, 1.5f * s, 0, 1.3f * s);
		draw->AddLine(P2(2.0f, 6.5f), P2(14.0f, 6.5f), col, 1.3f * s);
		draw->AddLine(P2(5.0f, 1.5f), P2(5.0f, 4.5f), col, 1.3f * s);
		draw->AddLine(P2(11.0f, 1.5f), P2(11.0f, 4.5f), col, 1.3f * s);
		break;
	case Icon_Question:
		draw->AddCircle(P2(8.0f, 8.0f), 6.0f * s, col, 20, 1.3f * s);
		draw->PathArcTo(P2(8.0f, 6.3f), 2.0f * s, 3.14159f, 3.14159f * 2.4f, 12);
		draw->PathLineTo(P2(8.0f, 9.6f));
		draw->PathStroke(col, ImDrawFlags_None, 1.3f * s);
		draw->AddCircleFilled(P2(8.0f, 11.6f), 0.9f * s, col, 8);
		break;
	case Icon_Monitor:
		draw->AddRect(P2(1.5f, 2.5f), P2(14.5f, 11.0f), col, 1.0f * s, 0, 1.3f * s);
		draw->AddLine(P2(8.0f, 11.0f), P2(8.0f, 14.0f), col, 1.3f * s);
		draw->AddLine(P2(5.0f, 14.0f), P2(11.0f, 14.0f), col, 1.3f * s);
		break;
	case Icon_Bot:
		draw->AddRect(P2(2.5f, 4.5f), P2(13.5f, 13.5f), col, 2.0f * s, 0, 1.3f * s);
		draw->AddCircleFilled(P2(5.8f, 8.8f), 1.1f * s, col, 8);
		draw->AddCircleFilled(P2(10.2f, 8.8f), 1.1f * s, col, 8);
		draw->AddLine(P2(8.0f, 4.5f), P2(8.0f, 1.8f), col, 1.3f * s);
		break;
	case Icon_Film:
		draw->AddRect(P2(1.5f, 2.5f), P2(14.5f, 13.5f), col, 1.5f * s, 0, 1.3f * s);
		draw->AddTriangleFilled(P2(6.0f, 5.5f), P2(11.0f, 8.0f), P2(6.0f, 10.5f), col);
		break;
	case Icon_Bug:
		draw->AddRect(P2(4.5f, 4.0f), P2(11.5f, 14.0f), col, 3.5f * s, 0, 1.3f * s);
		draw->AddLine(P2(8.0f, 7.0f), P2(8.0f, 14.0f), col, 1.2f * s);
		draw->AddLine(P2(1.5f, 7.0f), P2(4.5f, 7.0f), col, 1.2f * s);
		draw->AddLine(P2(11.5f, 7.0f), P2(14.5f, 7.0f), col, 1.2f * s);
		draw->AddLine(P2(1.5f, 11.0f), P2(4.5f, 11.0f), col, 1.2f * s);
		draw->AddLine(P2(11.5f, 11.0f), P2(14.5f, 11.0f), col, 1.2f * s);
		break;
	case Icon_OpenOut:
	{
		const ImVec2 box[4] = { P2(7.0f, 3.0f), P2(3.0f, 3.0f), P2(3.0f, 13.0f), P2(13.0f, 13.0f) };
		draw->AddPolyline(box, 4, col, ImDrawFlags_None, 1.3f * s);
		draw->AddLine(P2(13.0f, 13.0f), P2(13.0f, 9.0f), col, 1.3f * s);
		draw->AddLine(P2(8.0f, 8.0f), P2(13.5f, 2.5f), col, 1.3f * s);
		draw->AddLine(P2(9.0f, 2.5f), P2(13.5f, 2.5f), col, 1.3f * s);
		draw->AddLine(P2(13.5f, 2.5f), P2(13.5f, 7.0f), col, 1.3f * s);
		break;
	}
	case Icon_Star:
	case Icon_StarFilled:
	{
		ImVec2 pts[10];
		for (int k = 0; k < 10; ++k)
		{
			const float a = -1.5707963f + k * 0.6283185f;
			const float r = (k % 2 == 0 ? 6.5f : 2.7f) * s;
			pts[k] = ImVec2(c.x + std::cos(a) * r, c.y + 0.6f * s + std::sin(a) * r);
		}
		if (icon == Icon_StarFilled)
			draw->AddConcavePolyFilled(pts, 10, col);
		else
			draw->AddPolyline(pts, 10, col, ImDrawFlags_Closed, 1.3f * s);
		break;
	}
	case Icon_Keyboard:
		draw->AddRect(P2(0.5f, 4.0f), P2(15.5f, 12.5f), col, 1.5f * s, 0, 1.2f * s);
		for (int i = 0; i < 5; ++i)
			draw->AddLine(P2(3.0f + i * 2.5f, 6.8f), P2(4.0f + i * 2.5f, 6.8f), col, 1.4f * s);
		draw->AddLine(P2(5.0f, 9.8f), P2(11.0f, 9.8f), col, 1.4f * s);
		break;
	}
}

bool IconButton(const char* id, Icon icon, float side, ImU32 colour, const char* tooltip, bool framed, bool disabled)
{
	const ImVec2 size(side, side);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (disabled) { ImGui::BeginDisabled(); }
	const bool pressed = ImGui::InvisibleButton(id, size);
	if (disabled) { ImGui::EndDisabled(); }
	const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float r = 5.0f * Em();
	if (framed || (hovered && !disabled))
		draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + side), hovered && !disabled ? FieldHover() : Field(), r);
	DrawIcon(draw, icon, ImVec2(pos.x + side * 0.5f, pos.y + side * 0.5f), (std::min)(16.0f * Em(), side * 0.62f),
		disabled ? Faint(0.6f) : colour);
	if (hovered && tooltip && *tooltip)
		ImGui::SetTooltip("%s", tooltip);
	return pressed && !disabled;
}

void DrawBrand(ImDrawList* draw, Brand brand, const ImVec2& center, float size, ImU32 colour)
{
	const char* key = brand == Brand_GitHub ? "brand_github" : brand == Brand_Discord ? "brand_discord" : "brand_steam";
	ImTextureID tex = PaletteThumbnails::FindCached(key);
	if (!tex)
	{
		// White, the logo's shape in the alpha: tinted when drawn.
		const uint8_t* mask = brand == Brand_GitHub ? BrandIcons::kGithub : brand == Brand_Discord ? BrandIcons::kDiscord : BrandIcons::kSteam;
		std::vector<unsigned int> px(BrandIcons::kSize * BrandIcons::kSize);
		for (size_t i = 0; i < px.size(); ++i) px[i] = ((unsigned int)mask[i] << 24) | 0x00FFFFFFu;
		tex = PaletteThumbnails::GetFromPixels(key, px.data(), BrandIcons::kSize, BrandIcons::kSize);
		if (!tex) return;
	}
	const float h = size * 0.5f;
	draw->AddImage(ImTextureRef(tex), ImVec2(center.x - h, center.y - h), ImVec2(center.x + h, center.y + h), ImVec2(0, 0), ImVec2(1, 1), colour);
}

bool BrandButton(const char* id, Brand brand, float side, const char* tooltip)
{
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const bool pressed = ImGui::InvisibleButton(id, ImVec2(side, side));
	const bool hovered = ImGui::IsItemHovered();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + side), hovered ? FieldHover() : Field(), 5.0f * Em());
	DrawBrand(draw, brand, ImVec2(pos.x + side * 0.5f, pos.y + side * 0.5f), side * 0.66f, hovered ? Text() : Soft());
	if (hovered && tooltip && *tooltip) ImGui::SetTooltip("%s", tooltip);
	if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
	return pressed;
}

bool IconTextButton(const char* id, Icon icon, const char* label, bool accent, bool disabled)
{
	const float em = Em();
	const float h = ImGui::GetFrameHeight();
	const float iconW = 16.0f * em;
	const ImVec2 textSize = ImGui::CalcTextSize(label, nullptr, true);
	const ImVec2 size(10.0f * em + iconW + 6.0f * em + textSize.x + 10.0f * em, h);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (disabled) { ImGui::BeginDisabled(); }
	const bool pressed = ImGui::InvisibleButton(id, size);
	if (disabled) { ImGui::EndDisabled(); }
	const bool hovered = ImGui::IsItemHovered() && !disabled;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const ImU32 bg = accent ? (hovered ? C(P().accentHover, 1.0f) : Accent()) : (hovered ? FieldHover() : Field());
	draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), bg, 5.0f * em);
	const ImU32 fg = disabled ? Faint() : accent ? C(P().accentText, 1.0f) : Text();
	DrawIcon(draw, icon, ImVec2(pos.x + 10.0f * em + iconW * 0.5f, pos.y + h * 0.5f), iconW * 0.85f, disabled ? Faint() : (accent ? fg : Soft()));
	draw->AddText(ImVec2(pos.x + 10.0f * em + iconW + 6.0f * em, pos.y + (h - textSize.y) * 0.5f), fg, label, ImGui::FindRenderedTextEnd(label));
	return pressed && !disabled;
}

bool Button(const char* label, bool accent, bool disabled, float height)
{
	const DbTheme::Palette& p = P();
	if (accent)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, p.accent);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.accentHover);
		ImGui::PushStyleColor(ImGuiCol_Text, p.accentText);
	}
	if (disabled) { ImGui::BeginDisabled(); }
	const bool pressed = ImGui::Button(label, ImVec2(0.0f, height));
	if (disabled) { ImGui::EndDisabled(); }
	if (accent) { ImGui::PopStyleColor(3); }
	return pressed && !disabled;
}

bool Switch(const char* id, bool* value, float scale)
{
	const float em = Em() * scale;
	const ImVec2 size(34.0f * em, 18.0f * em);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const bool pressed = ImGui::InvisibleButton(id, size);
	if (pressed) { *value = !*value; }
	const bool hovered = ImGui::IsItemHovered();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float r = size.y * 0.5f;
	draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
		*value ? Good(hovered ? 0.85f : 1.0f) : (hovered ? FieldHover() : Field()), r);
	const float knobR = r - 2.0f * em;
	const float knobX = *value ? pos.x + size.x - r : pos.x + r;
	draw->AddCircleFilled(ImVec2(knobX, pos.y + r), knobR, *value ? IM_COL32(255, 255, 255, 255) : Soft(), 20);
	return pressed;
}

namespace
{
	// The shared look of the two steppers: [-] text [+], returns -1 / +1 / 0.
	int StepperFrame(const char* id, const char* text)
	{
		const float em = Em();
		const float h = 22.0f * em;
		const float side = 22.0f * em;
		const float mid = (std::max)(30.0f * em, ImGui::CalcTextSize(text).x + 8.0f * em);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		ImGui::PushID(id);
		draw->AddRectFilled(pos, ImVec2(pos.x + side * 2 + mid, pos.y + h), Field(), 5.0f * em);
		int step = 0;
		const bool minus = ImGui::InvisibleButton("##minus", ImVec2(side, h));
		const bool minusHover = ImGui::IsItemHovered();
		ImGui::SameLine(0.0f, 0.0f);
		ImGui::InvisibleButton("##value", ImVec2(mid, h));
		ImGui::SameLine(0.0f, 0.0f);
		const bool plus = ImGui::InvisibleButton("##plus", ImVec2(side, h));
		const bool plusHover = ImGui::IsItemHovered();
		if (minusHover) draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + h), FieldHover(), 5.0f * em);
		if (plusHover) draw->AddRectFilled(ImVec2(pos.x + side + mid, pos.y), ImVec2(pos.x + side * 2 + mid, pos.y + h), FieldHover(), 5.0f * em);
		const float lineH = ImGui::GetTextLineHeight();
		draw->AddLine(ImVec2(pos.x + side * 0.5f - 3.5f * em, pos.y + h * 0.5f), ImVec2(pos.x + side * 0.5f + 3.5f * em, pos.y + h * 0.5f), Soft(), 1.5f * em);
		const float px = pos.x + side + mid + side * 0.5f;
		draw->AddLine(ImVec2(px - 3.5f * em, pos.y + h * 0.5f), ImVec2(px + 3.5f * em, pos.y + h * 0.5f), Soft(), 1.5f * em);
		draw->AddLine(ImVec2(px, pos.y + h * 0.5f - 3.5f * em), ImVec2(px, pos.y + h * 0.5f + 3.5f * em), Soft(), 1.5f * em);
		const float tw = ImGui::CalcTextSize(text).x;
		draw->AddText(ImVec2(pos.x + side + (mid - tw) * 0.5f, pos.y + (h - lineH) * 0.5f), Text(), text);
		ImGui::PopID();
		// Holding a side repeats, like ImGui's own InputInt buttons.
		if (minus || (minusHover && ImGui::IsMouseDown(0) && ImGui::GetIO().MouseDownDuration[0] > 0.4f && ImGui::IsMouseClicked(0, true))) step = -1;
		if (plus || (plusHover && ImGui::IsMouseDown(0) && ImGui::GetIO().MouseDownDuration[0] > 0.4f && ImGui::IsMouseClicked(0, true))) step = 1;
		return step;
	}
}

bool Stepper(const char* id, int* value, int min, int max, const char* format)
{
	char text[32];
	snprintf(text, sizeof(text), format, *value);
	const int step = StepperFrame(id, text);
	if (step == 0) { return false; }
	const int next = (std::max)(min, (std::min)(max, *value + step));
	if (next == *value) { return false; }
	*value = next;
	return true;
}

bool StepperF(const char* id, float* value, float min, float max, float step, const char* format)
{
	char text[32];
	snprintf(text, sizeof(text), format, *value);
	const int dir = StepperFrame(id, text);
	if (dir == 0) { return false; }
	float next = *value + dir * step;
	next = std::round(next * 100.0f) / 100.0f;
	next = (std::max)(min, (std::min)(max, next));
	if (next == *value) { return false; }
	*value = next;
	return true;
}

bool Check(const char* id, bool* value, const char* tooltip)
{
	const float em = Em();
	const float box = 14.0f * em;
	const float lineH = ImGui::GetFrameHeight();
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const bool pressed = ImGui::InvisibleButton(id, ImVec2(box, lineH));
	if (pressed) { *value = !*value; }
	const bool hovered = ImGui::IsItemHovered();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const ImVec2 a(pos.x, pos.y + (lineH - box) * 0.5f);
	const ImVec2 b(a.x + box, a.y + box);
	draw->AddRectFilled(a, b, *value ? (hovered ? C(P().accentHover, 1.0f) : Accent()) : (hovered ? FieldHover() : Field()), 3.0f * em);
	if (!*value) { draw->AddRect(a, b, Faint(0.7f), 3.0f * em, 0, 1.0f); }
	if (*value)
	{
		const ImVec2 tick[3] = { ImVec2(a.x + box * 0.24f, a.y + box * 0.52f), ImVec2(a.x + box * 0.43f, a.y + box * 0.72f), ImVec2(a.x + box * 0.78f, a.y + box * 0.30f) };
		draw->AddPolyline(tick, 3, IM_COL32(255, 255, 255, 255), ImDrawFlags_None, 2.0f * em);
	}
	if (hovered && tooltip && *tooltip) { ImGui::SetTooltip("%s", tooltip); }
	return pressed;
}

bool Dot(const char* id, bool on, const char* tooltip)
{
	const float em = Em();
	const float side = 14.0f * em;
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const float lineH = ImGui::GetFrameHeight();
	const bool pressed = ImGui::InvisibleButton(id, ImVec2(side, lineH));
	const bool hovered = ImGui::IsItemHovered();
	const ImVec2 c(pos.x + side * 0.5f, pos.y + lineH * 0.5f);
	ImGui::GetWindowDrawList()->AddCircleFilled(c, 4.0f * em + (hovered ? 1.0f : 0.0f), on ? Accent() : Line(), 16);
	if (hovered && tooltip && *tooltip) { ImGui::SetTooltip("%s", tooltip); }
	return pressed;
}

void BeginCard(const char* id, float width, float height, float padding, bool row)
{
	// A child window: ImGui then knows the card's own edges, so widths, wrapping and right-aligned
	// items work inside it as they do in any window. Its colour follows last frame's hover.
	const float em = Em();
	const ImGuiID storageId = ImGui::GetID(id);
	ImGuiStorage* storage = ImGui::GetStateStorage();
	const bool wasHovered = height > 0.0f && storage->GetBool(storageId, false);
	g_cards[g_cardDepth].row = row;
	g_cards[g_cardDepth].height = height;
	g_cards[g_cardDepth].id = storageId;
	g_cards[g_cardDepth].hovered = wasHovered;
	++g_cardDepth;
	ImVec4 bg = row ? (wasHovered ? P().rowHover : P().row) : P().panel;
	bg.w *= kCardAlpha;
	ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
	const float pad = padding >= 0.0f ? padding : 10.0f * em;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
	ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
	ImGuiChildFlags flags = ImGuiChildFlags_AlwaysUseWindowPadding;
	if (height <= 0.0f) { flags |= ImGuiChildFlags_AutoResizeY; }
	ImGui::BeginChild(id, ImVec2(width > 0.0f ? width : 0.0f, height > 0.0f ? height : 0.0f), flags,
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	ImGui::PopStyleVar(3);
	ImGui::PopStyleColor();
}

void EndCard()
{
	IM_ASSERT(g_cardDepth > 0);
	CardState& card = g_cards[--g_cardDepth];
	if (g_veil > 0.0f)
	{
		const ImVec2 pos = ImGui::GetWindowPos();
		const ImVec2 size = ImGui::GetWindowSize();
		// The card's own colour as it was drawn (its own hover, not the card before it: the
		// last-card hover still belongs to the previous card here, and lit the Wake-up tile up
		// whenever the mouse was on the master switch's card).
		const ImVec4& bg = card.row ? (card.hovered ? P().rowHover : P().row) : P().panel;
		ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), C(bg, g_veil), 7.0f * Em());
	}
	ImGui::EndChild();
	g_lastCard = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
	g_lastCardHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
		ImGui::IsMouseHoveringRect(g_lastCard.Min, g_lastCard.Max);
	if (card.height > 0.0f)
		ImGui::GetStateStorage()->SetBool(card.id, g_lastCardHovered);
}

bool LastCardHovered() { return g_lastCardHovered; }

void SetVeil(float amount) { g_veil = amount; }

bool LastCardClicked()
{
	// A click on the card itself, not on one of the controls inside it.
	return g_lastCardHovered && ImGui::IsMouseClicked(0) && !ImGui::IsAnyItemHovered() && !ImGui::IsAnyItemActive();
}

void TextEllipsis(ImDrawList* draw, const ImVec2& pos, float maxX, const char* text, ImU32 colour)
{
	if (!text || !*text)
		return;
	if (colour == 0)
		colour = ImGui::GetColorU32(ImGuiCol_Text);
	ImFont* font = ImGui::GetFont();
	const float size = ImGui::GetFontSize();
	const char* end = ImGui::FindRenderedTextEnd(text);
	if (pos.x + ImGui::CalcTextSize(text, end).x <= maxX)
	{
		draw->AddText(font, size, pos, colour, text, end);
		return;
	}
	const char* dots = "...";
	const float dotsW = ImGui::CalcTextSize(dots).x;
	const char* cut = text;
	font->CalcTextSizeA(size, (std::max)(1.0f, maxX - pos.x - dotsW), 0.0f, text, end, &cut);
	while (cut > text && cut[-1] == ' ')
		--cut;
	draw->AddText(font, size, pos, colour, text, cut);
	draw->AddText(font, size, ImVec2(pos.x + ImGui::CalcTextSize(text, cut).x, pos.y), colour, dots);
}

void Hint(const char* text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, P().textFaint);
	ImGui::TextWrapped("%s", text);
	ImGui::PopStyleColor();
}

void CardTitle(const char* title, const char* unavailableReason)
{
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(title);
	if (unavailableReason && *unavailableReason)
	{
		ImGui::SameLine(0.0f, 8.0f * Em());
		ImGui::PushStyleColor(ImGuiCol_Text, P().textFaint);
		ImGui::TextUnformatted(unavailableReason);
		ImGui::PopStyleColor();
	}
}

void SameLineRight(float width)
{
	// On the line of the last item, ending at the right edge - or, when that would overlap the
	// last item, right-aligned on the next line.
	const float right = ImGui::GetWindowContentRegionMax().x;
	const float lastEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetStyle().ItemSpacing.x;
	if (lastEnd <= right - width)
	{
		ImGui::SameLine(right - width);
	}
	else
	{
		ImGui::SetCursorPosX((std::max)(ImGui::GetStyle().WindowPadding.x, right - width));
	}
}

void ItemTip(const char* text, bool evenDisabled)
{
	if (!text || !*text)
		return;
	ImGuiHoveredFlags flags = ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_NoSharedDelay;
	if (evenDisabled)
		flags |= ImGuiHoveredFlags_AllowWhenDisabled;
	if (ImGui::IsItemHovered(flags))
	{
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
		ImGui::TextUnformatted(text);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

void RowTip(const char* id, const ImVec2& rowStart, float height, const char* tooltip)
{
	ImGuiWindow* window = ImGui::GetCurrentWindow();
	const float right = window->Pos.x + ImGui::GetWindowContentRegionMax().x;
	const ImRect bb(rowStart, ImVec2(right, rowStart.y + height));
	const ImGuiID rowId = window->GetID(id);
	// Registered after the row's own controls and without taking up space: only so the row can
	// ask "is the mouse resting on me", including over the controls inside it.
	if (!ImGui::ItemAdd(bb, rowId, nullptr, ImGuiItemFlags_NoNav))
		return;
	const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem | ImGuiHoveredFlags_AllowWhenDisabled);
	if (hovered)
		window->DrawList->AddRectFilled(ImVec2(bb.Min.x - 4.0f * Em(), bb.Min.y), ImVec2(bb.Max.x + 4.0f * Em(), bb.Max.y), IM_COL32(255, 255, 255, 10), 4.0f * Em());
	if (tooltip && *tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem | ImGuiHoveredFlags_AllowWhenDisabled |
			ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_NoSharedDelay))
	{
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
		ImGui::TextUnformatted(tooltip);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

namespace
{
	bool OptionRow(const char* id, bool* value, const char* name, const char* desc, const char* tooltip, float nameWidth, bool check)
	{
		const float em = Em();
		const ImVec2 start = ImGui::GetCursorScreenPos();
		const float rowH = 24.0f * em;
		ImGui::PushID(id);
		const float switchH = check ? ImGui::GetFrameHeight() : 15.0f * em;
		ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + (rowH - (check ? ImGui::GetFrameHeight() : switchH)) * 0.5f));
		const bool changed = check ? Check("##v", value, nullptr) : Switch("##v", value, 28.0f / 34.0f);
		const float lineH = ImGui::GetTextLineHeight();
		const float textY = start.y + (rowH - lineH) * 0.5f;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float nameX = ImGui::GetItemRectMax().x + 8.0f * em;
		const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
		const float alpha = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
		draw->AddText(ImVec2(nameX, textY), Text(alpha), name);
		const float nameW = ImGui::CalcTextSize(name).x;
		const float descX = nameX + (std::max)(nameW, nameWidth) + 8.0f * em;
		const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
		if (desc && *desc && descX < right)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(Faint(alpha)));
			TextEllipsis(draw, ImVec2(descX, textY), right, desc);
			ImGui::PopStyleColor();
		}
		// The name is part of the control: clicking it flips the setting too.
		ImGui::SetCursorScreenPos(ImVec2(nameX, start.y));
		if (ImGui::InvisibleButton("##name", ImVec2((std::max)(1.0f, nameW), rowH)))
		{
			*value = !*value;
			ImGui::PopID();
			ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rowH));
			ImGui::Dummy(ImVec2(0.0f, 0.0f));
			return true;
		}
		RowTip("##row", start, rowH, tooltip);
		ImGui::PopID();
		ImGui::SetCursorScreenPos(start);
		ImGui::Dummy(ImVec2(1.0f, rowH - ImGui::GetStyle().ItemSpacing.y));
		return changed;
	}
}

bool OptionSwitch(const char* id, bool* value, const char* name, const char* desc, const char* tooltip, float nameWidth)
{
	return OptionRow(id, value, name, desc, tooltip, nameWidth, false);
}

bool OptionCheck(const char* id, bool* value, const char* name, const char* desc, const char* tooltip, float nameWidth)
{
	return OptionRow(id, value, name, desc, tooltip, nameWidth, true);
}

bool Tile(const char* id, Icon icon, const char* name, const char* desc, const char* tooltip,
	bool open, float width, float height, const char* keys, bool disabled)
{
	const float em = Em();
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (disabled) { ImGui::BeginDisabled(); }
	const bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height));
	if (disabled) { ImGui::EndDisabled(); }
	const bool hovered = ImGui::IsItemHovered() && !disabled;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
	draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), hovered ? RowHover(kCardAlpha) : Row(kCardAlpha), 7.0f * em);
	const float pad = 8.0f * em;
	const float lineH = ImGui::GetTextLineHeight();
	const float iconS = 14.0f * em;
	DrawIcon(draw, icon, ImVec2(pos.x + pad + iconS * 0.5f, pos.y + pad + lineH * 0.5f), iconS, Soft(a));
	const float right = pos.x + width - pad - 14.0f * em;
	const ImVec2 namePos(pos.x + pad + iconS + 6.0f * em, pos.y + pad);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(Text(a)));
	TextEllipsis(draw, namePos, right, name);
	ImGui::PopStyleColor();
	DrawIcon(draw, Icon_OpenOut, ImVec2(pos.x + width - pad - 5.0f * em, pos.y + pad + lineH * 0.5f), 11.0f * em, Faint(a));
	float y = namePos.y + lineH + 7.0f * em;
	const float textRight = pos.x + width - pad - (open ? 10.0f * em : 0.0f);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(Faint(a)));
	if (desc && *desc && y + lineH <= pos.y + height)
	{
		TextEllipsis(draw, ImVec2(pos.x + pad, y), textRight, desc);
		y += lineH + 4.0f * em;
	}
	if (keys && *keys && y + lineH <= pos.y + height)
		TextEllipsis(draw, ImVec2(pos.x + pad, y), textRight, keys);
	ImGui::PopStyleColor();
	if (open)
		draw->AddCircleFilled(ImVec2(pos.x + width - pad - 3.0f * em, pos.y + height - pad - 3.0f * em), 3.0f * em, Good(), 12);
	ItemTip(tooltip);
	return pressed && !disabled;
}

namespace
{
	bool g_chipFirst = true;
	float g_chipStartX = 0.0f;
}

void BeginChips()
{
	g_chipFirst = true;
}

bool Chip(const char* label, bool on, const char* tooltip, bool disabled)
{
	const float em = Em();
	const float h = 20.0f * em;
	const float gap = 4.0f * em;
	const ImVec2 textSize = ImGui::CalcTextSize(label, nullptr, true);
	const float w = textSize.x + 16.0f * em;
	if (!g_chipFirst)
	{
		const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
		if (ImGui::GetItemRectMax().x + gap + w <= right)
			ImGui::SameLine(0.0f, gap);
		else
		{
			// Rows of chips sit close together, each starting under the first chip.
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + gap);
			ImGui::SetCursorPosX(g_chipStartX);
		}
	}
	else
	{
		g_chipStartX = ImGui::GetCursorPosX();
	}
	g_chipFirst = false;
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (disabled) { ImGui::BeginDisabled(); }
	const bool pressed = ImGui::InvisibleButton(label, ImVec2(w, h));
	if (disabled) { ImGui::EndDisabled(); }
	const bool hovered = ImGui::IsItemHovered() && !disabled;
	const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
		on ? Accent((hovered ? 0.5f : 0.35f) * a) : (hovered ? FieldHover() : Field(a)), h * 0.5f);
	draw->AddText(ImVec2(pos.x + 8.0f * em, pos.y + (h - textSize.y) * 0.5f), on ? Text(a) : Soft(a), label, ImGui::FindRenderedTextEnd(label));
	ItemTip(tooltip);
	return pressed && !disabled;
}

bool Segment(const char* id, const char* const* labels, int count, int* index, bool disabled)
{
	const float em = Em();
	const float h = 24.0f * em;
	const float inner = 20.0f * em;
	const float padX = 9.0f * em;
	float total = 4.0f * em;
	for (int i = 0; i < count; ++i)
		total += ImGui::CalcTextSize(labels[i]).x + padX * 2.0f + (i ? 2.0f * em : 0.0f);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
	draw->AddRectFilled(pos, ImVec2(pos.x + total, pos.y + h), Panel(a), 6.0f * em);
	bool changed = false;
	float x = pos.x + 2.0f * em;
	ImGui::PushID(id);
	if (disabled) { ImGui::BeginDisabled(); }
	for (int i = 0; i < count; ++i)
	{
		const float w = ImGui::CalcTextSize(labels[i]).x + padX * 2.0f;
		ImGui::SetCursorScreenPos(ImVec2(x, pos.y + 2.0f * em));
		ImGui::PushID(i);
		if (ImGui::InvisibleButton("##seg", ImVec2(w, inner)) && *index != i)
		{
			*index = i;
			changed = true;
		}
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		const bool on = *index == i;
		if (on || hovered)
			draw->AddRectFilled(ImVec2(x, pos.y + 2.0f * em), ImVec2(x + w, pos.y + 2.0f * em + inner), on ? Field(a) : RowHover(a), 4.0f * em);
		draw->AddText(ImVec2(x + padX, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f), on ? Text(a) : Soft(a), labels[i]);
		x += w + 2.0f * em;
	}
	if (disabled) { ImGui::EndDisabled(); }
	ImGui::PopID();
	ImGui::SetCursorScreenPos(pos);
	ImGui::Dummy(ImVec2(total, h));
	return changed;
}

void KeyTag(const char* key)
{
	const float em = Em();
	const ImVec2 size = ImGui::CalcTextSize(key);
	const float h = ImGui::GetTextLineHeight() + 4.0f * em;
	const float w = (std::max)(20.0f * em, size.x + 8.0f * em);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const float y = pos.y + (ImGui::GetFrameHeight() - h) * 0.5f;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(ImVec2(pos.x, y), ImVec2(pos.x + w, y + h), Field(), 3.0f * em);
	draw->AddText(ImVec2(pos.x + (w - size.x) * 0.5f, y + 2.0f * em), Soft(), key);
	ImGui::Dummy(ImVec2(w, ImGui::GetFrameHeight()));
}

void BeginBanner(const char* id, ImU32 tint)
{
	const float em = Em();
	ImVec4 c = ImGui::ColorConvertU32ToFloat4(tint);
	ImGui::PushStyleColor(ImGuiCol_ChildBg, c);
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 8.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
	ImGui::BeginChild(id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
	ImGui::PopStyleVar(3);
	ImGui::PopStyleColor();
}

void EndBanner()
{
	ImGui::EndChild();
}

bool BeginPicker(const char* id, ImVec2* size)
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float em = Em();
	if (size->x <= 0.0f || size->y <= 0.0f)
		*size = ImVec2((std::min)(1200.0f * em, display.x * 0.92f), (std::min)(900.0f * em, display.y * 0.9f));
	// Sized and centred every frame: the size from what the user dragged it to, the position
	// from the size, so a resize grows it evenly around the centre.
	ImGui::SetNextWindowSize(*size, ImGuiCond_Appearing);
	ImGui::SetNextWindowSizeConstraints(ImVec2(320.0f * em, 240.0f * em), ImVec2(display.x, display.y));
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	// BeginPopup would make it auto-resize, which is what stops a popup from being resizable.
	if (!ImGui::BeginPopupEx(ImGui::GetID(id), ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings))
		return false;
	*size = ImGui::GetWindowSize();
	return true;
}
}
