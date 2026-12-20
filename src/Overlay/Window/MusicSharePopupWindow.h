#pragma once
#include "IWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"

// The music-sharing question, asked once (MusicShareAsked): sharing your music and listening
// along, both switched on when it opens; OK saves them.
class MusicSharePopupWindow : public IWindow
{
public:
	MusicSharePopupWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~MusicSharePopupWindow() override = default;
	void Update() override;
	static bool ShouldAskAtStart();
	// The question and its two switches, shared with the setup wizard.
	static void DrawBody(bool* share, bool* listen);
	// Saves both answers (and that the question was answered) exactly as the OK button does.
	static void Save(bool share, bool listen);
protected:
	void Draw() override;
	WindowContainer* m_pWindowContainer = nullptr;
	bool m_started = false;
	bool m_share = true;
	bool m_listen = true;
};
