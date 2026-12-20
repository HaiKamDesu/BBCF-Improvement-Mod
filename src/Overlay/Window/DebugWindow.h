#pragma once
#include "IWindow.h"

#include <string>

class DebugWindow : public IWindow
{
public:
	DebugWindow(const std::string& windowTitle, bool windowClosable,
		ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags) {}
	~DebugWindow() override = default;

protected:
	void BeforeDraw() override { ImGui::SetNextWindowBgAlpha(0.97f); }
	void Draw() override;

private:
	void DrawImGuiSection();
	void DrawResearchSection();
	void DrawGameValuesSection();
	void DrawRoomSection();
	void DrawEntityTreeSection();
	void DrawSpectatorSyncSection();
	void DrawSettingsSection();
	void DrawNotificationSection();

	bool m_showDemoWindow = false;
};
