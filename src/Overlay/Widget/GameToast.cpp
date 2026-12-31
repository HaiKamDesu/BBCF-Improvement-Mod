#include "GameToast.h"

namespace GameToast
{
	namespace
	{
		// Last frame each slot drew, and how tall it was then.
		int g_shownFrame[Slot_Count] = {};
		float g_height[Slot_Count] = {};
		bool g_shownAtAll[Slot_Count] = {};
	}

	bool Begin(const char* id, Slot slot, float widthOrZero, bool accentBorder)
	{
		const float em = LabUi::Em();
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const int frame = ImGui::GetFrameCount();
		float y = display.y * 0.19f;   // just under the round timer
		for (int s = 0; s < slot; ++s)
		{
			if (g_shownAtAll[s] && frame - g_shownFrame[s] <= 1)
				y += g_height[s] + 6.0f * em;
		}
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, y), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
		ImGui::SetNextWindowBgAlpha(0.94f);
		if (widthOrZero > 0.0f)
			ImGui::SetNextWindowSizeConstraints(ImVec2(widthOrZero, 0.0f), ImVec2(widthOrZero, display.y * 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
		ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(accentBorder ? LabUi::Accent(0.85f) : LabUi::Line()));
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
			| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav
			| ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse;
		const bool open = ImGui::Begin(id, nullptr, flags);
		if (open)
		{
			g_shownAtAll[slot] = true;
			g_shownFrame[slot] = frame;
			g_height[slot] = ImGui::GetWindowHeight();
		}
		return open;
	}

	void End(Slot)
	{
		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(2);
	}

	void Header(LabUi::Icon icon, const std::string& text, ImU32 colour, bool wrap)
	{
		const float em = LabUi::Em();
		const float side = ImGui::GetFrameHeight();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.75f, LabUi::Accent());
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::AlignTextToFramePadding();
		if (wrap) ImGui::PushTextWrapPos(0.0f);
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colour), "%s", text.c_str());
		if (wrap) ImGui::PopTextWrapPos();
	}
}
