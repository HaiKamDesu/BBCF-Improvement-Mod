#pragma once
#include "IWindow.h"

#include <string>

// The In-game window (F2; the Online window until 2026-12-14): both sides with their palettes,
// names, mod versions and connection icons, the stage and the music, and folded below the room's
// players, whose side any lag is on (the full PC & connection stats stay in PerfStatsWindow,
// Ctrl+F2) and the game mode. Offline it has the sides, stage, music and game mode.
//
// Section open/closed state is kept in menus.ini next to the window's position and size
// (RegisterLayoutSettings), like the mod menu's own layout.
class RoomWindow : public IWindow
{
public:
	RoomWindow(const std::string& windowTitle, bool windowClosable,
		ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse),
		m_origWindowTitle(windowTitle)
	{
		// The content scrolls in a child above the pinned Now playing (Draw), not the window.
	}

	~RoomWindow() override = default;

	// Must run before the first ImGui frame (that is when menus.ini is parsed).
	static void RegisterLayoutSettings();

protected:
	void BeforeDraw() override;
	void Draw() override;

private:
	void DrawContent();
	void DrawSides();
	void DrawStageAndMusic();
	void DrawRoom();
	void DrawConnection();
	void DrawGameMode();
	void DrawPreviewSwitch();
	void DrawNowPlayingFooter();

	const std::string m_origWindowTitle;
	float m_lastFooterHeight = 0.0f;   // Now playing at the bottom, as of the last frame
	bool m_contentScrollbar = false;   // the content above it shows its scrollbar
};
