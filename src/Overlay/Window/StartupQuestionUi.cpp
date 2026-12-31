#include "StartupQuestionUi.h"

#include "Core/Localization.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Widget/LabUi.h"

#include <algorithm>
#include <cfloat>
#include <string>

namespace StartupUi
{

bool BeginDialog(const char* id, float widthEm)
{
	const float em = LabUi::Em();
	ImGui::OpenPopup(id);

	// Fixed width, the height fitted to the content, and centred every frame: a pivot needs a
	// size, and an auto-fitted popup has none on the frame it appears, so centring only once
	// (ImGuiCond_Appearing) left it off-centre (docs/ImGuiModalCentering.md). Every frame, it is
	// right from the second frame on - and the first is hidden while it measures.
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float width = (std::min)(widthEm * em, display.x * 0.94f);
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 16.0f * em));
	{ ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel()); bg.w = 0.98f; ImGui::PushStyleColor(ImGuiCol_PopupBg, bg); }

	// BeginPopupModal's return value has to be honoured: when it is false there is no window
	// scope to draw into or to EndPopup.
	const bool open = ImGui::BeginPopupModal(id, NULL,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(2);
	if (open)
		Seasonal::WindowBack();
	return open;
}

void EndDialog(bool closeNow)
{
	Seasonal::WindowFront();
	if (closeNow)
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

void LineIcon(LabUi::Icon icon, ImU32 colour, float size)
{
	const ImVec2 at = ImGui::GetCursorScreenPos();
	const float h = ImGui::GetFrameHeight();
	LabUi::DrawIcon(ImGui::GetWindowDrawList(), icon, ImVec2(at.x + size * 0.5f, at.y + h * 0.5f), size, colour);
	ImGui::Dummy(ImVec2(size, h));
	ImGui::SameLine();
}

namespace
{
	void Pill(const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 size = ImGui::CalcTextSize(text);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetFrameHeight();
		const float ph = size.y + 4.0f * em;
		const float y = pos.y + (h - ph) * 0.5f;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec4 c = ImGui::ColorConvertU32ToFloat4(colour);
		draw->AddRectFilled(ImVec2(pos.x, y), ImVec2(pos.x + size.x + 14.0f * em, y + ph),
			ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.18f)), ph * 0.5f);
		draw->AddText(ImVec2(pos.x + 7.0f * em, y + 2.0f * em), colour, text);
		ImGui::Dummy(ImVec2(size.x + 14.0f * em, h));
	}

	// One answer card (see Choice). Returns true when it was clicked, on its button or anywhere
	// else on it.
	bool ChoiceCard(const char* id, const Choice& c, bool selected, float width, float height)
	{
		const float em = LabUi::Em();
		const float pad = 12.0f * em;
		LabUi::BeginCard(id, width, height, pad);
		const ImVec2 cardMin = ImGui::GetWindowPos();
		LineIcon(c.icon, c.colour, 18.0f * em);
		// The name, cut short with "..." before the radio mark if it would reach it (three
		// answers side by side leave little room).
		const float r = 6.0f * em;
		const ImVec2 centre(cardMin.x + width - pad - r, cardMin.y + pad + ImGui::GetFrameHeight() * 0.5f);
		{
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float maxX = centre.x - r - 6.0f * em;
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(at.x, at.y + ImGui::GetStyle().FramePadding.y),
				maxX, c.name, selected ? c.colour : LabUi::Text());
			ImGui::Dummy(ImVec2((std::max)(1.0f, maxX - at.x), ImGui::GetFrameHeight()));
		}

		// The radio mark in the top-right corner: filled in the answer's colour when selected.
		{
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (selected)
			{
				draw->AddCircleFilled(centre, r, c.colour, 20);
				draw->AddCircleFilled(centre, r * 0.42f, LabUi::Panel(), 16);
			}
			else
			{
				draw->AddCircle(centre, r, LabUi::Faint(), 20, 1.2f * em);
			}
		}

		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(c.meaning);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();

		// The button at the card's foot, the full width of it.
		const float bottom = height - pad - ImGui::GetFrameHeight();
		if (ImGui::GetCursorPosY() < bottom)
			ImGui::SetCursorPosY(bottom);
		if (selected)
		{
			const ImVec4 col = ImGui::ColorConvertU32ToFloat4(c.colour);
			ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(col.x, col.y, col.z, 0.30f));
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(col.x, col.y, col.z, 0.40f));
			ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(col.x, col.y, col.z, 0.50f));
		}
		bool pressed = ImGui::Button(c.button, ImVec2(-FLT_MIN, 0.0f));
		if (selected)
			ImGui::PopStyleColor(3);
		LabUi::EndCard();
		if (LabUi::LastCardHovered())
		{
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			if (c.tooltip && *c.tooltip && !ImGui::IsAnyItemHovered())
				LabUi::ItemTip(c.tooltip);
		}
		if (LabUi::LastCardClicked())
			pressed = true;

		// The selected answer is outlined, in its own colour.
		if (selected)
		{
			ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
				c.colour, 7.0f * em, 0, 1.5f * em);
		}
		return pressed;
	}
}

void Heading(LabUi::Icon icon, ImU32 colour, const char* title, const char* pill, ImU32 pillColour, const char* pillTip)
{
	const float em = LabUi::Em();
	LineIcon(icon, colour, 22.0f * em);
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.35f);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(title);
	ImGui::PopFont();
	if (pill && *pill)
	{
		// At the right edge. Not LabUi::SameLineRight: SameLine(offset) adds the group offset,
		// and in the wizard the page is drawn inside a group.
		// When it does not fit beside the title, it goes on the line below, still on the right.
		ImGui::SameLine();
		const float w = ImGui::CalcTextSize(pill).x + 14.0f * em;
		const float x = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - w;
		if (ImGui::GetCursorScreenPos().x + 8.0f * em > x)
			ImGui::NewLine();
		ImGui::SetCursorScreenPos(ImVec2(x, ImGui::GetCursorScreenPos().y));
		Pill(pill, pillColour);
		if (pillTip && *pillTip)
			LabUi::ItemTip(pillTip);
	}
	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
}

void Lead(const char* text)
{
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(text);
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
}

bool Choices(const char* id, const Choice* choices, int count, int* selected)
{
	if (count <= 0)
		return false;
	const float em = LabUi::Em();
	const float gap = 10.0f * em;
	const float pad = 12.0f * em;
	const float cardW = (ImGui::GetContentRegionAvail().x - gap * (count - 1)) / count;
	const float wrapW = cardW - pad * 2.0f;
	float textH = 0.0f;
	for (int i = 0; i < count; ++i)
		textH = (std::max)(textH, ImGui::CalcTextSize(choices[i].meaning, nullptr, false, wrapW).y);
	const ImGuiStyle& style = ImGui::GetStyle();
	// All as tall as the tallest needs, so the buttons line up.
	const float cardH = pad * 2.0f + ImGui::GetFrameHeight() * 2.0f + textH + style.ItemSpacing.y * 2.0f + 6.0f * em;

	ImGui::PushID(id);
	bool changed = false;
	for (int i = 0; i < count; ++i)
	{
		if (i > 0)
			ImGui::SameLine(0.0f, gap);
		ImGui::PushID(i);
		if (ChoiceCard("##choice", choices[i], *selected == i, cardW, cardH) && *selected != i)
		{
			*selected = i;
			changed = true;
		}
		ImGui::PopID();
	}
	ImGui::PopID();
	return changed;
}

void Benefit(LabUi::Icon icon, const char* name, const char* text)
{
	const float em = LabUi::Em();
	LineIcon(icon, LabUi::Soft(), 14.0f * em);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(name);
	ImGui::SameLine(0.0f, 8.0f * em);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(text);
	ImGui::PopTextWrapPos();
	ImGui::PopStyleColor();
}

void ColouredWrapped(ImU32 colour, const char* text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextUnformatted(text);
	ImGui::PopTextWrapPos();
	ImGui::PopStyleColor();
}

bool AccentButton(const char* label, float width)
{
	const float em = LabUi::Em();
	const ImVec4 a = ImGui::ColorConvertU32ToFloat4(LabUi::Accent());
	ImGui::PushStyleColor(ImGuiCol_Button, a);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4((std::min)(a.x * 1.15f, 1.0f), (std::min)(a.y * 1.15f, 1.0f), (std::min)(a.z * 1.15f, 1.0f), a.w));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, a);
	ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
	const bool pressed = ImGui::Button(label, ImVec2(width, ImGui::GetFrameHeight() + 4.0f * em));
	ImGui::PopStyleColor(4);
	return pressed;
}

bool OkButton()
{
	const float em = LabUi::Em();
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
	const float okW = 140.0f * em;
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (ImGui::GetContentRegionAvail().x - okW) * 0.5f);
	return AccentButton((L("OK") + "##startup_ok").c_str(), okW);
}

}
