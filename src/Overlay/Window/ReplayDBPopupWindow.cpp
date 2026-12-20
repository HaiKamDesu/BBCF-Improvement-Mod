#include "ReplayDBPopupWindow.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"

#include "Core/info.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"

#include <string>

// The uploads question (the mod's LabUi look). The two answers sit side by side, each saying in
// one sentence what happens to your matches; clicking one selects it and OK saves the selection
// (Kam 2026-12-16). At game start "Keep it on" is selected; opened from the Uploads tile, the
// current answer is. What the database is for, and where to change the answer later, sit below.
// The body is shared with the setup wizard (SetupWizardWindow).

void ReplayDBPopupWindow::Save(int value)
{
	Settings::changeSetting("UploadReplayData", std::to_string(value));
	Settings::settingsIni.uploadReplayData = value;
	g_modVals.uploadReplayData = value;
	Settings::changeSetting("UploadReplayDataAskedIn", MOD_VERSION);
	Settings::settingsIni.uploadReplayDataAskedIn = MOD_VERSION;
}

const char* ReplayDBPopupWindow::AnswerName(int value)
{
	return value > 0 ? L("Upload my matches").c_str() : L("Keep them private").c_str();
}

bool ReplayDBPopupWindow::ShouldAskAtStart()
{
	const int upload = Settings::settingsIni.uploadReplayData;
	return upload == -1 || (upload == 0 && Settings::settingsIni.uploadReplayDataAskedIn != MOD_VERSION);
}

void ReplayDBPopupWindow::Update()
{
	if (!m_windowOpen)
	{
		m_atStart = false;
		m_selection = -1;
		return;
	}

	// One popup at a time: nothing stops two modals fighting for ImGui's single popup slot
	// otherwise (WindowContainer::ShouldDeferExclusivePopup). No wrapper Begin either: all of
	// it lives inside the modal.
	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_ReplayDBPopup))
		return;

	BeforeDraw();
	Draw();
	AfterDraw();
}

void ReplayDBPopupWindow::DrawBody(int* selection, bool statePill)
{
	const float em = LabUi::Em();
	const int upload = Settings::settingsIni.uploadReplayData;

	// ---- Heading: what is being asked, and the answer so far ----
	// The same words as the Uploads tile on the Replays page.
	const std::string state = upload > 0 ? L("your matches: on")
		: upload == 0 ? L("your matches: off") : L("not chosen yet");
	const ImU32 stateColour = upload > 0 ? LabUi::Good() : upload == 0 ? LabUi::Soft() : LabUi::Gold();
	StartupUi::Heading(LabUi::Icon_Upload, LabUi::Accent(), L("Replay uploads").c_str(),
		statePill ? state.c_str() : nullptr, stateColour,
		L("Your current answer. It is saved as UploadReplayData in settings.ini.").c_str());
	StartupUi::Lead(L("Should the replays of your finished online matches be sent to the community replay database?").c_str());

	// ---- The two answers, side by side and of equal weight ----
	const StartupUi::Choice choices[] = {
		{ LabUi::Icon_Upload, LabUi::Good(), L("Upload my matches").c_str(),
			L("Each finished online match you play is sent to the public community replay database, where anyone can find, watch and learn from it.").c_str(),
			L("Keep it on").c_str() },
		{ LabUi::Icon_Block, LabUi::Soft(), L("Keep them private").c_str(),
			L("Nothing is sent. A match is only uploaded when both players allow it, so with this off your opponent cannot upload your matches either.").c_str(),
			L("Turn it off").c_str() },
	};
	int index = *selection == 0 ? 1 : 0;
	if (StartupUi::Choices("##upload", choices, 2, &index))
		*selection = index == 0 ? 1 : 0;

	// ---- What the database is for ----
	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	ImGui::TextUnformatted(L("What uploading gives everyone").c_str());
	ImGui::PopStyleColor();
	StartupUi::Benefit(LabUi::Icon_Swap, L("Sharing").c_str(), L("matches pass between players without sending files around.").c_str());
	StartupUi::Benefit(LabUi::Icon_People, L("Learning").c_str(), L("a growing collection of real matches to study and analyse.").c_str());
	StartupUi::Benefit(LabUi::Icon_Grid, L("Matchups").c_str(), L("search by character to find any matchup.").c_str());
	StartupUi::Benefit(LabUi::Icon_Download, L("Backup").c_str(), L("your matches stay available after the game's 100-replay limit.").c_str());

	ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
	LabUi::Hint(L("Browse the database with the Replay browser on the mod menu's Replays page. This has no effect on performance or stability, and you can change your answer any time: the Uploads tile on that page, the Replay Database window, or UploadReplayData in settings.ini.").c_str());
}

void ReplayDBPopupWindow::Draw()
{
	LabUi::Scope look;
	if (!StartupUi::BeginDialog(Messages.Enable_Disable_Automatic_Replay_Uploads(), 600.0f))
		return;

	const int upload = Settings::settingsIni.uploadReplayData;
	if (m_selection < 0)
		m_selection = (m_atStart || upload < 0) ? 1 : (upload > 0 ? 1 : 0);

	DrawBody(&m_selection, true);

	// ---- OK, bottom middle: saves the selected answer ----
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
