#pragma once

#include "Overlay/Window/IWindow.h"
#include "Core/interfaces.h"
#include "Core/Settings.h"
#include "Game/CharData.h"
#include "FrameHistory.h"

#include <imgui.h>

class FrameHistoryWindow : public IWindow {
public:
	float width = 12.;
	float height = 20.;
	float spacing = 6.;
	int last_frame = 0;

	int maxHistoryFrames = HISTORY_DEPTH_DEFAULT;
	FrameHistory history;

	FrameHistoryWindow(const std::string& windowTitle, bool windowClosable,
		ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoTitleBar)
		: IWindow(windowTitle, windowClosable, windowFlags) {
			width = g_modVals.frame_history_width;
			height = g_modVals.frame_history_height;
			spacing = g_modVals.frame_history_spacing;
		}

	void Update() override;

	// Only while it is genuinely on screen. Update() stops drawing outside a training or
	// replay match but never closes itself, so IsOpen() stays true for the whole session -
	// and this window self-opens from settings.ini, so that used to mean a cursor from the
	// title screen onwards.
	bool WantsMouseCursor() const override;

	// Shown or hidden by a feature regardless of "Show frame bar" (the TAS editor shows it,
	// its presentation playback hides it), without touching the setting: -1 follows the
	// setting, 0 hides, 1 shows.
	void SetForced(int forced) { m_forced = forced; }
	int GetForced() const { return m_forced; }
protected:
	void BeforeDraw() override;
	void Draw() override;
	void AfterDraw() override;
	bool hasWorldTimeMoved();
private:
	int m_forced = -1;
};
