#include "ProfileRestorePanel.h"

#include "Core/Localization.h"
#include "Core/SaveDataSafety.h"
#include "Core/utils.h"
#include "Network/ProfileSync.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/NotificationBar/NotificationBar.h"

#include "imgui.h"

#include <algorithm>
#include <string>
#include <vector>

namespace
{
	void ColouredWrapped(ImU32 colour, const std::string& text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
		ImGui::TextWrapped("%s", text.c_str());
		ImGui::PopStyleColor();
	}

	// The panel's header: a chevron, the title in the "bad" colour and a faint rule, like the
	// Settings window's own headings. Click to open or close; remembered while the game runs.
	bool Header(const char* title)
	{
		const float em = LabUi::Em();
		ImGuiStorage* storage = ImGui::GetStateStorage();
		const ImGuiID id = ImGui::GetID("##profile_restore_header");
		bool open = storage->GetBool(id, false);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = ImGui::GetTextLineHeight() + 12.0f * em;
		if (ImGui::InvisibleButton("##profile_restore_header", ImVec2(w, h)))
		{
			open = !open;
			storage->SetBool(id, open);
		}
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), hovered ? LabUi::Bad(0.16f) : LabUi::Bad(0.08f), 6.0f * em);
		const float cy = p.y + h * 0.5f, c = 3.5f * em;
		const ImVec2 cc(p.x + 12.0f * em, cy);
		if (open)
			draw->AddTriangleFilled(ImVec2(cc.x - c, cc.y - c * 0.6f), ImVec2(cc.x + c, cc.y - c * 0.6f), ImVec2(cc.x, cc.y + c * 0.8f), LabUi::Bad());
		else
			draw->AddTriangleFilled(ImVec2(cc.x - c * 0.6f, cc.y - c), ImVec2(cc.x + c * 0.8f, cc.y), ImVec2(cc.x - c * 0.6f, cc.y + c), LabUi::Bad());
		LabUi::DrawIcon(draw, LabUi::Icon_Reset, ImVec2(p.x + 30.0f * em, cy), 14.0f * em, LabUi::Bad());
		draw->AddText(ImVec2(p.x + 44.0f * em, cy - ImGui::GetTextLineHeight() * 0.5f), LabUi::Bad(), title);
		return open;
	}

	// A button filled with the "bad" colour, for the answer that cannot be taken back.
	bool DangerButton(const char* label)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.80f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.95f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
		const bool pressed = LabUi::Button(label);
		ImGui::PopStyleColor(4);
		return pressed;
	}

	// A restore waiting for its moment: a gold strip with what will happen and a Cancel.
	bool PendingStrip(const char* id, const std::string& text)
	{
		const float em = LabUi::Em();
		LabUi::BeginBanner(id, LabUi::Gold(0.14f));
		const std::string cancel = L("Cancel");
		const float cancelW = ImGui::CalcTextSize(cancel.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - cancelW - 12.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::TextWrapped("%s", text.c_str());
		ImGui::PopStyleColor();
		ImGui::PopTextWrapPos();
		LabUi::SameLineRight(cancelW);
		const bool pressed = LabUi::Button(cancel.c_str());
		LabUi::EndBanner();
		return pressed;
	}
}

void ProfileRestorePanel::Draw()
{
	const float em = LabUi::Em();
	ImGui::Dummy(ImVec2(1.0f, 8.0f * em));
	if (!Header(L("Restore from a pre-update copy (cannot be undone)").c_str()))
	{
		return;
	}
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
	ImGui::TextWrapped("%s", L("Only for when an update has broken your profile. The first time each mod version runs, it copies your local save data before the game starts, and your network profile the first time it downloads it. Restoring puts that copy back and throws away everything you earned since.").c_str());
	ImGui::PopStyleColor();
	ColouredWrapped(LabUi::Bad(), L("A restore cannot be undone."));
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	const std::string pendingProfile = ProfileSync::PendingSnapshotRestore();
	const std::string pendingLocal = SaveDataSafety::PendingLocalRestore();
	if (!pendingProfile.empty() &&
		PendingStrip("##profile_restore_pending", FormatText(L("Network profile from before %s will be restored the next time you enter Network mode.").c_str(), pendingProfile.c_str())))
	{
		ProfileSync::CancelSnapshotRestore();
	}
	if (!pendingLocal.empty() &&
		PendingStrip("##local_restore_pending", FormatText(L("Local save data from before %s will be restored the next time you start the game.").c_str(), pendingLocal.c_str())))
	{
		SaveDataSafety::CancelLocalRestore();
	}

	const std::vector<SaveDataSafety::Snapshot> snapshots = SaveDataSafety::List();
	if (snapshots.empty())
	{
		ImGui::TextDisabled("%s", L("No copy has been taken yet. One is taken the next time the game starts.").c_str());
		return;
	}

	// Re-armed every time the window opens: the box must be ticked on purpose each time.
	static bool s_understood = false;
	if (ImGui::IsWindowAppearing())
	{
		s_understood = false;
	}
	LabUi::OptionCheck("##profile_restore_understood", &s_understood, L("I understand a restore cannot be undone").c_str(),
		L("the restore buttons stay off until this is ticked").c_str(), nullptr);

	static std::string s_confirmVersion;
	static bool s_confirmProfile = false;
	for (const SaveDataSafety::Snapshot& snapshot : snapshots)
	{
		ImGui::PushID(snapshot.version.c_str());
		const bool hasProfile = ProfileSync::IsInstalled() && ProfileSync::HasSnapshot(snapshot.version);
		bool openConfirm = false;

		// One card per copy: when it was taken on the left, the two restores on the right.
		LabUi::BeginCard("##snapshot", 0.0f, 0.0f, 10.0f * em, true);
		{
			ImGui::AlignTextToFramePadding();
			ImGui::Text(L("Before %s, taken %04u-%02u-%02u %02u:%02u").c_str(), snapshot.version.c_str(),
				snapshot.takenLocal.wYear, snapshot.takenLocal.wMonth, snapshot.takenLocal.wDay,
				snapshot.takenLocal.wHour, snapshot.takenLocal.wMinute);

			const std::string profileLabel = L("Restore network profile");
			const std::string localLabel = L("Restore local save data");
			const float buttonPad = 10.0f * em + 16.0f * em + 6.0f * em + 10.0f * em;
			const float buttonsW = ImGui::CalcTextSize(profileLabel.c_str()).x + ImGui::CalcTextSize(localLabel.c_str()).x + buttonPad * 2.0f + 6.0f * em;
			LabUi::SameLineRight(buttonsW);
			if (LabUi::IconTextButton("##restore_profile", LabUi::Icon_People, profileLabel.c_str(), false, !s_understood || !hasProfile))
			{
				s_confirmVersion = snapshot.version;
				s_confirmProfile = true;
				openConfirm = true;
			}
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::IconTextButton("##restore_local", LabUi::Icon_Reset, localLabel.c_str(), false, !s_understood || !snapshot.hasLocalSave))
			{
				s_confirmVersion = snapshot.version;
				s_confirmProfile = false;
				openConfirm = true;
			}
			if (!hasProfile)
			{
				LabUi::Hint(L("No network profile copy for this Steam account in this snapshot yet. It is taken the first time you enter Network mode with this version.").c_str());
			}
		}
		LabUi::EndCard();
		// Opened out here: the card is a child window, and the popup is looked up in this one.
		if (openConfirm)
			ImGui::OpenPopup("##profile_restore_confirm");

		ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
		bg.w = 1.0f;
		ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * em, 16.0f * em));
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		const bool confirmOpen = ImGui::BeginPopupModal("##profile_restore_confirm", nullptr,
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
		ImGui::PopStyleVar();
		if (confirmOpen)
		{
			const float width = 420.0f * em;
			// The head: what is about to be replaced, in the "bad" colour.
			{
				const float side = 34.0f * em;
				const ImVec2 p = ImGui::GetCursorScreenPos();
				ImDrawList* draw = ImGui::GetWindowDrawList();
				draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Bad(0.18f), 32);
				LabUi::DrawIcon(draw, s_confirmProfile ? LabUi::Icon_People : LabUi::Icon_Reset, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 17.0f * em, LabUi::Bad());
				ImGui::Dummy(ImVec2(side, side));
				ImGui::SameLine(0.0f, 10.0f * em);
				ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, p.y + (side - ImGui::GetFontSize() * 1.2f) * 0.5f));
				ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
				ImGui::TextUnformatted(s_confirmProfile ? L("Restore your network profile?").c_str() : L("Restore your local save data?").c_str());
				ImGui::PopFont();
				ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + side));
				ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
			}
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
			ImGui::TextWrapped(s_confirmProfile
				? L("Replace your network profile with the copy taken before %s? It happens the next time you enter Network mode. Everything you earned since that copy is lost.").c_str()
				: L("Replace your local save data with the copy taken before %s? It happens the next time you start the game. Everything you earned since that copy is lost.").c_str(),
				s_confirmVersion.c_str());
			ImGui::Spacing();
			ColouredWrapped(LabUi::Bad(), L("This cannot be undone."));
			ImGui::PopTextWrapPos();
			ImGui::Dummy(ImVec2(width, 6.0f * em));
			// Cancel first and focused: the default answer is not to do it.
			if (ImGui::IsWindowAppearing())
			{
				ImGui::SetKeyboardFocusHere();
			}
			if (LabUi::Button(L("Cancel").c_str()))
			{
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine(0.0f, 6.0f * em);
			if (DangerButton(L("Restore, I understand it cannot be undone").c_str()))
			{
				const bool ok = s_confirmProfile
					? ProfileSync::ScheduleSnapshotRestore(s_confirmVersion)
					: SaveDataSafety::ScheduleLocalRestore(s_confirmVersion);
				if (!ok && g_notificationBar != nullptr)
				{
					g_notificationBar->AddNotification("%s", L("Couldn't schedule the restore. Check DEBUG.txt.").c_str());
				}
				s_understood = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
		ImGui::PopID();
	}
}
