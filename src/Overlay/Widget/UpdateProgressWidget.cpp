#include "Overlay/Seasonal.h"
#include "UpdateProgressWidget.h"

#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"

#include <cstdio>

namespace
{
	float WrappedHeight(const std::string& text, float wrapWidth)
	{
		if (text.empty())
			return 0.0f;
		return ImGui::CalcTextSize(text.c_str(), nullptr, false, wrapWidth).y;
	}

	// The bar: thin, in the accent, rounded (the seasonal looks add their stripes to it).
	float BarHeight() { return 8.0f * LabUi::Em(); }

	void Wrapped(ImU32 colour, const std::string& text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
		ImGui::TextWrapped("%s", text.c_str());
		ImGui::PopStyleColor();
	}
}

bool UpdateProgressWidget::IsBusy(const Updater::UpdateUiSnapshot& snapshot)
{
	return snapshot.state == Updater::UpdateUiState_Downloading ||
		snapshot.state == Updater::UpdateUiState_Verifying ||
		snapshot.state == Updater::UpdateUiState_Staging ||
		snapshot.state == Updater::UpdateUiState_LaunchingUpdater;
}

float UpdateProgressWidget::EstimateHeight(const Updater::UpdateUiSnapshot& snapshot,
	float wrapWidth, bool includeAutoApplyReason)
{
	const float spacing = ImGui::GetStyle().ItemSpacing.y;
	float height = 0.0f;

	if (!snapshot.statusText.empty())
		height += spacing + WrappedHeight(snapshot.statusText, wrapWidth);
	if (IsBusy(snapshot))
		height += spacing + BarHeight();
	if (!snapshot.errorText.empty())
		height += spacing + WrappedHeight(snapshot.errorText, wrapWidth);
	if (includeAutoApplyReason && !snapshot.autoApplySupported && !snapshot.autoApplyDisabledReason.empty())
		height += spacing + WrappedHeight(snapshot.autoApplyDisabledReason, wrapWidth);

	return height;
}

void UpdateProgressWidget::Draw(const Updater::UpdateUiSnapshot& snapshot, bool includeAutoApplyReason)
{
	const bool busy = IsBusy(snapshot);
	if (!snapshot.statusText.empty())
	{
		ImGui::Spacing();
		// While it runs, the percentage sits at the right end of the status line.
		if (busy)
		{
			char percent[16];
			snprintf(percent, sizeof(percent), "%d%%", snapshot.progressPercent);
			const float pw = ImGui::CalcTextSize(percent).x;
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float right = at.x + ImGui::GetContentRegionAvail().x;
			ImGui::GetWindowDrawList()->AddText(ImVec2(right - pw, at.y), LabUi::Accent(), percent);
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - pw - 8.0f * LabUi::Em());
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextUnformatted(snapshot.statusText.c_str());
			ImGui::PopStyleColor();
			ImGui::PopTextWrapPos();
		}
		else
		{
			Wrapped(LabUi::Soft(), snapshot.statusText);
		}
	}

	if (busy)
	{
		ImGui::Spacing();
		const float em = LabUi::Em();
		ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::ColorConvertU32ToFloat4(LabUi::Field()));
		ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImGui::ColorConvertU32ToFloat4(LabUi::Accent()));
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
		Seasonal::ProgressBar(snapshot.progressPercent / 100.0f, ImVec2(-1, BarHeight()), "");
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor(2);
	}

	if (!snapshot.errorText.empty())
	{
		ImGui::Spacing();
		Wrapped(LabUi::Bad(), snapshot.errorText);
	}

	if (includeAutoApplyReason && !snapshot.autoApplySupported && !snapshot.autoApplyDisabledReason.empty())
	{
		ImGui::Spacing();
		Wrapped(LabUi::Faint(), snapshot.autoApplyDisabledReason);
	}
}
