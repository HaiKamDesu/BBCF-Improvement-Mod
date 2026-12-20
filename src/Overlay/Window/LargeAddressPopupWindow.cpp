#include "LargeAddressPopupWindow.h"

#include "Core/LaaExe.h"
#include "Core/Localization.h"
#include "Core/RuntimePlatform.h"
#include "Core/Settings.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"
#include "Overlay/imgui_utils.h"

#include <imgui.h>

#include <string>

// Whether to run the game in 4 GB mode (LargeAddressSpace is -1 until answered), and exactly
// what accepting does before it does it (src/Core/LaaExe.h). Same rule as every start-up
// question: "Restart in 4 GB mode" is selected when it opens and OK does what is selected. The
// body is shared with the setup wizard (SetupWizardWindow), where it is the last question and
// the restart happens when the wizard finishes.

namespace
{
	// One point of a list: a small accent dot, then the text wrapped beside it.
	void Point(const char* text)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float line = ImGui::GetTextLineHeight();
		ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 5.0f * em, p.y + line * 0.5f), 2.5f * em, LabUi::Accent(), 12);
		ImGui::SetCursorScreenPos(ImVec2(p.x + 16.0f * em, p.y));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::TextWrapped("%s", text);
		ImGui::PopStyleColor();
	}
}

bool LargeAddressPopupWindow::Apply(int selection, std::string& error)
{
	switch (selection)
	{
	case Choice_Restart:
		// Does not return when it works: the game closes and the updater starts it again.
		LaaExe::AcceptAndRestart(error);
		return false;
	case Choice_Never:
		Settings::changeSetting("LargeAddressSpace", "0");
		Settings::settingsIni.largeAddressSpace = 0;
		return true;
	default:
		// Not now: nothing is saved, so the question comes back the next time the game starts.
		return true;
	}
}

const char* LargeAddressPopupWindow::AnswerName(int selection)
{
	return selection == Choice_Restart ? L("4 GB mode").c_str()
		: selection == Choice_Never ? L("2 GB, don't ask again").c_str() : L("Ask me next time").c_str();
}

void LargeAddressPopupWindow::Update()
{
	if (!m_windowOpen)
	{
		m_selection = Choice_Restart;
		return;
	}

	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_LargeAddressPopup))
		return;

	BeforeDraw();
	// Everything lives in the modal; see PaletteSharePopupWindow::Update for why there is no
	// wrapper window.
	Draw();
	AfterDraw();
}

void LargeAddressPopupWindow::DrawBody(int* selection, const std::string& error, bool atFinish)
{
	const float em = LabUi::Em();
	StartupUi::Heading(LabUi::Icon_Chart, LabUi::Accent(), L("Run the game in 4 GB mode?").c_str(),
		L("Fewer crashes in long sessions").c_str(), LabUi::Good());
	StartupUi::Lead(L("BBCF is a 32-bit game and only gets 2 GB of memory. In long sessions that memory runs out, and the game closes by itself when a match or a replay loads.").c_str());

	const StartupUi::Choice choices[] = {
		{ LabUi::Icon_Refresh, LabUi::Good(), L("Use 4 GB mode").c_str(),
			atFinish ? L("Recommended. When you press Finish the game closes and starts again by itself, once, with 4 GB.").c_str()
				: L("Recommended. The game closes and starts again by itself, once, right now, with 4 GB.").c_str(),
			L("Restart in 4 GB mode").c_str() },
		{ LabUi::Icon_Calendar, LabUi::Soft(), L("Not now").c_str(),
			L("Nothing changes. You are asked again the next time the game starts.").c_str(),
			L("Ask me next time").c_str() },
		{ LabUi::Icon_Block, LabUi::Soft(), L("Don't ask again").c_str(),
			L("The game stays at 2 GB. You can still turn 4 GB mode on later in Settings.").c_str(),
			L("Stay at 2 GB").c_str() },
	};
	StartupUi::Choices("##laa", choices, 3, selection);

	// What accepting does, in a card of its own.
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
	LabUi::BeginCard("##laa_what", 0.0f, 0.0f, 12.0f * em, true);
	{
		ImGui::TextUnformatted(L("What 4 GB mode changes").c_str());
		ImGui::Dummy(ImVec2(1.0f, 1.0f * em));
		for (const char* line : {
			"The mod changes one setting in the header of BBCF.exe so Windows gives it 4 GB. Nothing else in the file changes.",
			"Your saves, settings and Steam (overlay, recording, playtime) work as before.",
			"If Steam's \"Verify integrity of game files\" puts the original BBCF.exe back, the mod sets it again and restarts the game once." })
		{
			Point(L(line).c_str());
		}
	}
	LabUi::EndCard();

	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
	LabUi::Hint(L("Uninstalling the mod puts BBCF.exe back exactly as Steam installed it. You can turn this off at any time in the mod's Settings (4 GB mode).").c_str());
	if (IsWineOrProton())
	{
		// The relaunch leans on job objects, AppCompat registry keys and a firewall COM
		// call, none of which has been run in a prefix. Warn, but let them choose.
		ImGui::Spacing();
		StartupUi::ColouredWrapped(LabUi::Gold(), L("You are running the game through Wine or Proton. 4 GB mode has not been tested there. If the game does not start afterwards, set LargeAddressSpace=0 in settings.ini.").c_str());
	}
	if (!error.empty())
	{
		ImGui::Spacing();
		StartupUi::ColouredWrapped(LabUi::Bad(), (L("Could not switch to 4 GB mode:") + " " + error).c_str());
	}
}

void LargeAddressPopupWindow::Draw()
{
	LabUi::Scope look;
	if (!StartupUi::BeginDialog("##largeaddresspopup", 600.0f))
		return;

	DrawBody(&m_selection, m_error, false);

	bool done = false;
	if (StartupUi::OkButton())
		done = Apply(m_selection, m_error);
	StartupUi::EndDialog(done);
	if (done)
		Close();
}
