#pragma once
#include "IWindow.h"

#include <string>
#include <vector>

// The Jukebox's toast (2026-12-15): listening-party requests and answers shown over the game,
// whatever is open, under the round timer where it is seen but covers little. The owner answers
// a request from it (play now, play next, no) or opens the Jukebox; after a few seconds untouched
// it shrinks to a small pill, and a new request opens it again. Hidden while the Jukebox is open
// (its sharing bar shows the same). The cursor shows only while the mouse is used on it.
class JukeboxToastWindow : public IWindow
{
public:
	JukeboxToastWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0);
	~JukeboxToastWindow() override = default;
	void Update() override;
	bool WantsMouseCursor() const override { return m_wantCursor; }

protected:
	void Draw() override {}

private:
	struct Shown { std::string text; bool good = true; double until = 0.0; };
	std::vector<Shown> m_notices;
	uint32_t m_lastTopId = 0;      // the newest request seen (a new one opens the toast)
	double m_expandedAt = 0.0;     // when it last opened or was used
	bool m_collapsed = false;
	bool m_wantCursor = false;
	double m_mouseMovedAt = -100.0;
	float m_lastMouseX = -1.0f, m_lastMouseY = -1.0f;
};
