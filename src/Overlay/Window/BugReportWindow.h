#pragma once
#include "IWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"

// The "Report a bug" dialog (Core/BugReport does the work). One modal, drawn by whichever
// host opened it:
//  - this window, at the top level: the F1 menu's footer button, and the "the game crashed
//    last time" offer it raises by itself at start-up;
//  - the Settings popup, nested inside it (Settings > Debug): a second top-level modal would
//    evict the Settings popup from ImGui's popup slot (see ShouldDeferExclusivePopup), and
//    with it any unsaved change.
namespace BugReportUi
{
	enum class Host { None, Window, Settings };

	// Opens the dialog in the given host (afterCrash: start with the crash offer).
	void RequestOpen(Host host, bool afterCrash = false);
	// The Settings popup calls this inside its own popup every frame.
	void DrawInSettings();
	// "Report a bug" with its icon, for the footer and the Settings line.
	const char* ButtonTooltip();
}

class BugReportWindow : public IWindow
{
public:
	BugReportWindow(const std::string& windowTitle, bool windowClosable,
		WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
	~BugReportWindow() override = default;
	void Update() override;

protected:
	void Draw() override {}
	WindowContainer* m_pWindowContainer = nullptr;
	bool m_crashChecked = false;
	int m_framesSeen = 0;
};
