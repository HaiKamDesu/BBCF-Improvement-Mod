#pragma once

#include "MainMenuNav.h"

#include <string>

class ScrWindow;

namespace MainMenu
{
	void DrawGamePage(const PageContext& ctx);
	void DrawTrainingPage(const PageContext& ctx);
	void DrawOverlaysPage(const PageContext& ctx);
	void DrawOnlinePage(const PageContext& ctx);
	void DrawReplaysPage(const PageContext& ctx);
	void DrawLookAndSoundPage(const PageContext& ctx);
	void DrawControllersPage(const PageContext& ctx);

	void DrawPage(PageId page, const PageContext& ctx);

	// The freeze / frame-step hotkeys. Polled from WindowManager::HandleButtons so they work
	// with the mod menu shut; the Overlays page only draws their buttons.
	void TickFreezeAndStepHotkeys();
	// The "paused by the mod, press <key> to unpause" toast under the round timer.
	void DrawFreezeToast();
	// "Game muted by the mod, press <key> to unmute" while the mute hotkey has the game muted.
	void DrawMuteToast();

	// A training file dropped or opened from outside (FileImport): the current setup is saved to
	// `backupPath` first (the same export as the Training page's), then the file replaces it.
	// `message` says what happened, for a notification.
	bool ImportTrainingFileWithBackup(ScrWindow* scr, const std::string& path, const std::string& backupPath, std::string& message);
}
