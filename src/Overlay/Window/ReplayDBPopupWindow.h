#pragma once
#include "IWindow.h"
#include "Core/utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"

class ReplayDBPopupWindow : public IWindow
{
public:
	ReplayDBPopupWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~ReplayDBPopupWindow() override = default;
	void Update() override;
	// The question as the game starts: "Keep it on" is selected when it opens.
	void OpenAtStart() { m_atStart = true; m_selection = -1; Open(); }
	// Whether the game should ask at start: never answered, or off and not yet asked in this version.
	static bool ShouldAskAtStart();
	// The question and its two answers (selection: 1 upload, 0 private), shared with the setup
	// wizard. statePill: show the answer saved so far at the right of the heading.
	static void DrawBody(int* selection, bool statePill);
	// Saves an answer exactly as the OK button does.
	static void Save(int value);
	// The answer in a few words, for the wizard's summary.
	static const char* AnswerName(int value);
protected:
	void Draw();
	WindowContainer* m_pWindowContainer = nullptr;
	bool m_atStart = false;
	int m_selection = -1;   // 1 on, 0 off; -1 until the window first draws
};

