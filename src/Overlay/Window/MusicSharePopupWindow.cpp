#include "MusicSharePopupWindow.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"

#include <imgui.h>

#include <string>

// The music-sharing question: two switches, both on when it opens, and OK saves them. The body
// is shared with the setup wizard (SetupWizardWindow).

bool MusicSharePopupWindow::ShouldAskAtStart()
{
	return !Settings::settingsIni.musicShareAsked;
}

void MusicSharePopupWindow::Save(bool share, bool listen)
{
	Settings::settingsIni.musicShareOn = share;
	Settings::changeSetting("MusicShareOn", share ? "1" : "0");
	Settings::settingsIni.musicListenAlong = listen;
	Settings::changeSetting("MusicListenAlong", listen ? "1" : "0");
	Settings::settingsIni.musicShareAsked = true;
	Settings::changeSetting("MusicShareAsked", "1");
}

void MusicSharePopupWindow::Update()
{
	if (!m_windowOpen)
	{
		m_started = false;
		return;
	}
	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_MusicSharePopup))
		return;

	BeforeDraw();
	Draw();
	AfterDraw();
}

void MusicSharePopupWindow::DrawBody(bool* share, bool* listen)
{
	StartupUi::Heading(LabUi::Icon_Note, LabUi::Accent(), L("Music with other players").c_str());
	StartupUi::Lead(L("Online, the player who picks the music can share it, so everyone in the match hears the same songs - their own songs included.").c_str());

	LabUi::BeginCard("##music_share_choices");
	LabUi::OptionSwitch("##ms_share", share, L("Share my music").c_str(), L("others hear the songs you play").c_str(),
		L("When you pick the music, the other players can hear it too. Songs they do not have are sent to them through Steam, only to players in your match or room.").c_str());
	LabUi::OptionSwitch("##ms_listen", listen, L("Listen along").c_str(), L("hear what the other player shares").c_str(),
		L("When the other player picks the music and shares it, you hear it with them. Songs you do not have are downloaded from them through Steam.").c_str());
	LabUi::EndCard();

	ImGui::Dummy(ImVec2(0.0f, 2.0f * LabUi::Em()));
	LabUi::Hint(L("You can change both any time from the Jukebox (F10) or Settings > Online > Listening party, and block anyone from the party window.").c_str());
}

void MusicSharePopupWindow::Draw()
{
	if (!m_started)
	{
		m_share = true;
		m_listen = true;
		m_started = true;
	}

	LabUi::Scope look;
	if (!StartupUi::BeginDialog("###MusicSharePopup", 540.0f))
		return;

	DrawBody(&m_share, &m_listen);

	bool done = false;
	if (StartupUi::OkButton())
	{
		Save(m_share, m_listen);
		done = true;
	}
	StartupUi::EndDialog(done);
	if (done)
		Close();
}
