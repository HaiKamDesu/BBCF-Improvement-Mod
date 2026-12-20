#include "PaletteSharePopupWindow.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"

#include <imgui.h>

#include <string>

// Whether opponents may keep a copy of your custom palette (AllowPaletteDownloads is -1 until
// answered). Same rule as every start-up question: "share" is selected when it opens and OK
// saves the selection. The body is shared with the setup wizard (SetupWizardWindow).

void PaletteSharePopupWindow::Save(int value)
{
	Settings::changeSetting("AllowPaletteDownloads", std::to_string(value));
	Settings::settingsIni.allowPaletteDownloads = value;
	g_modVals.allowPaletteDownloads = value;
}

const char* PaletteSharePopupWindow::AnswerName(int value)
{
	return value > 0 ? L("Others can keep a copy").c_str() : L("Others can only see it").c_str();
}

void PaletteSharePopupWindow::Update()
{
	if (!m_windowOpen)
	{
		m_selection = -1;
		return;
	}

	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_PaletteSharePopup))
		return;

	BeforeDraw();
	// No wrapper Begin: everything this window draws lives inside the modal in Draw(), so a
	// wrapper is an empty title-less ImGui window - a small box in the corner with nothing in
	// it, which cannot be moved, resized or closed and which the mod menu hotkey does not
	// touch. UpdateNotifierWindow has always done it this way.
	Draw();
	AfterDraw();
}

void PaletteSharePopupWindow::DrawBody(int* selection)
{
	StartupUi::Heading(LabUi::Icon_Download, LabUi::Accent(), Messages.Share_your_custom_palettes());
	StartupUi::Lead(L("Online, players who also use the Improvement Mod already see the custom palette you use. Should they be able to keep a copy of it too?").c_str());

	const StartupUi::Choice choices[] = {
		{ LabUi::Icon_Download, LabUi::Good(), L("Others can keep a copy").c_str(),
			L("They get a button to save your palette and use it themselves.").c_str(),
			Messages.Yes_share_them() },
		{ LabUi::Icon_Eye, LabUi::Soft(), L("Others can only see it").c_str(),
			L("They can still see it during the match, but they cannot keep it.").c_str(),
			Messages.No_dont_share() },
	};
	int index = *selection == 0 ? 1 : 0;
	if (StartupUi::Choices("##palette_share", choices, 2, &index))
		*selection = index == 0 ? 1 : 0;

	ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
	LabUi::Hint(L("You can change this any time: F1 > Look & Sound > Manage palettes.").c_str());
}

void PaletteSharePopupWindow::Draw()
{
	LabUi::Scope look;
	if (!StartupUi::BeginDialog("###palette_share_popup", 540.0f))
		return;

	if (m_selection < 0)
		m_selection = Settings::settingsIni.allowPaletteDownloads == 0 ? 0 : 1;

	DrawBody(&m_selection);

	bool done = false;
	if (StartupUi::OkButton())
	{
		Save(m_selection == 0 ? 0 : 1);
		done = true;
	}
	StartupUi::EndDialog(done);
	if (done)
		Close();
}
