#pragma once
#include "IWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/WindowContainer/WindowContainer.h"

#include <functional>
#include <string>
#include <vector>

// The setup wizard for new players (Kam 2026-12-16): the start-up questions one page at a time,
// between a welcome page and a "you're all set" page, with Back / Next and a step counter. It is
// shown INSTEAD of the separate question popups when none of them has been answered yet
// (IsNewPlayer); someone who already answered some keeps getting only the popups for the rest.
//
// Each question page draws the popup's own body (ReplayDBPopupWindow::DrawBody and the others),
// with the same answer selected, and Finish saves each answer through the popup's own Save, so
// a question can never read or save differently here. Adding a question = one AddQuestion call
// in Start().
//
// Finish writes SetupWizardDone=1. Closing it early (x or Esc) saves nothing, so the popups ask
// the questions at the next start.
class SetupWizardWindow : public IWindow
{
public:
	SetupWizardWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~SetupWizardWindow() override = default;
	void Update() override;

	// No start-up question answered yet and the wizard never finished.
	static bool IsNewPlayer();
	// Builds the pages and opens. askWine: add the Wine/Proton controller tools question.
	void Start(bool askWine);

protected:
	void Draw() override;

private:
	struct Step
	{
		std::string name;                       // short, under its dot in the progress row (English: L() at draw)
		std::string title;                      // the question's name, in the lists
		LabUi::Icon icon = LabUi::Icon_Question;
		std::function<void()> draw;              // the page's body
		std::function<std::string()> answer;     // questions only: the selected answer, in words
		std::function<bool()> save;              // questions only: false = could not (stay open)
	};
	void AddQuestion(const std::string& name, const std::string& title, LabUi::Icon icon, std::function<void()> draw,
		std::function<std::string()> answer, std::function<bool()> save);
	void DrawWelcome();
	void DrawDone();
	void DrawProgress(float width);
	void Finish();

	WindowContainer* m_pWindowContainer = nullptr;
	std::vector<Step> m_steps;
	std::vector<float> m_heights;   // each page's measured height (0 = not yet)
	int m_current = 0;
	bool m_started = false;
	bool m_saved = false;           // Finish ran (and the 4 GB restart did not happen)

	// The answers, preselected as the popups preselect them.
	int m_upload = 1;
	int m_wine = 0;
	int m_palette = 1;
	bool m_share = true;
	bool m_listen = true;
	int m_laa = 0;
	bool m_askLaa = false;
	std::string m_laaError;
};
