#pragma once

#include <Windows.h>

// Who has the foreground, the activation and the keyboard focus, from the moment the game
// window exists. Written for "on some boots the keyboard does not reach the game and clicks on
// it make the Windows error sound, until I alt-tab out and back in": each of the pieces that
// decide that (the foreground window, the game thread's active and focus windows, the game's
// own 'application active' flag, the mod's keyboard gate) is logged whenever it changes, with
// the messages that changed it, so one log of a bad boot says which piece was wrong.
// The cause found that way (the game's boot-time hide/show leaving its window with no focus)
// is repaired by OnGameWindowMessage.
namespace GameFocus
{
	// Starts the watcher. Called with the game window once it is known; later calls are no-ops.
	void Start(HWND gameWindow);

	// Activation and focus messages sent to the game's main thread (from the WH_CALLWNDPROC hook).
	void OnSentMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

	// Called by the game window's WndProc on the game's main thread for every message (from
	// HandleControllerWndProcMessage). Puts the keyboard focus back on the game window when it is
	// its thread's active window with no focus (see the .cpp).
	void OnGameWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);

	// Dev test (TestLink "focus.lose", game thread): makes the game window its thread's active
	// window with no keyboard focus, the state the repair above undoes.
	void LoseFocusForTest();

	// A top-level window being created in this process (from the CreateWindowExW hook).
	void OnTopLevelWindowCreated(HWND hwnd, LPCWSTR className, DWORD style, DWORD exStyle, HMODULE callerModule);
}
