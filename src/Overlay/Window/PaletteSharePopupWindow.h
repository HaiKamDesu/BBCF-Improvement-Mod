#pragma once
#include "IWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"

// One-time popup asking the user whether opponents may download their custom
// palettes (AllowPaletteDownloads is -1 until they answer).
class PaletteSharePopupWindow : public IWindow
{
public:
	PaletteSharePopupWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~PaletteSharePopupWindow() override = default;
	void Update() override;
	// The question and its two answers (selection: 1 share, 0 don't), shared with the setup wizard.
	static void DrawBody(int* selection);
	// Saves an answer exactly as the OK button does.
	static void Save(int value);
	// The answer in a few words, for the wizard's summary.
	static const char* AnswerName(int value);
protected:
	void Draw() override;
	WindowContainer* m_pWindowContainer = nullptr;
	int m_selection = -1;   // -1 until the window first draws
};
