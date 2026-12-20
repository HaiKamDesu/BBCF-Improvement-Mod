#pragma once
#include "IWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"

#include <string>

// Asks once whether to run the game in 4 GB mode (LargeAddressSpace is -1 until answered) and
// explains exactly what accepting does before it does it (src/Core/LaaExe.h).
class LargeAddressPopupWindow : public IWindow
{
public:
	LargeAddressPopupWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~LargeAddressPopupWindow() override = default;
	void Update() override;

	// The answers, in the order the cards show them.
	enum Choice { Choice_Restart = 0, Choice_NotNow = 1, Choice_Never = 2 };
	// The question and its three answers, shared with the setup wizard. error: why the last
	// attempt to switch failed (empty if none). atFinish: the wizard restarts the game when it
	// finishes, not at once, and says so.
	static void DrawBody(int* selection, const std::string& error, bool atFinish);
	// Does what the answer says, exactly as the OK button does. Choice_Restart does not return
	// when it works (the game closes and starts again); when it fails it returns false with
	// the reason in error. The other answers return true.
	static bool Apply(int selection, std::string& error);
	// The answer in a few words, for the wizard's summary.
	static const char* AnswerName(int selection);
protected:
	void Draw() override;
	WindowContainer* m_pWindowContainer = nullptr;
	std::string m_error;
	int m_selection = Choice_Restart;
};
