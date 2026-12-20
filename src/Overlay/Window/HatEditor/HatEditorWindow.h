#pragma once

// Santa hat editor (developer builds only, BBCF_DEV_TOOLS). A trial of hand-placing a hat on
// every sprite of one character: pick the character, step through its sprites (suggested hats
// come from the head anchors), fix each hat's skeleton, and see the result on the fighters in a
// match with "Show hat in game". Opened from the DEBUG window. Purely local and cosmetic.
#ifdef BBCF_DEV_TOOLS

#include "Overlay/Window/IWindow.h"

class HatEditorWindow : public IWindow
{
public:
	HatEditorWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0)
		: IWindow(windowTitle, windowClosable, windowFlags) {}
	~HatEditorWindow() override = default;

	// The hats on the fighters while "Show hat in game" is on, on the overlay's background draw
	// list. WindowManager calls it every frame, open or not; it does nothing while it is off.
	static void DrawInGame();
	// Autosave and the TestLink commands; WindowManager calls it every frame.
	static void Tick();
	// The window has the keyboard (its keys must not reach the game then).
	static bool Focused();
	// Device reset: the review grid's atlas pages (D3DPOOL_DEFAULT) go; they are made again as drawn.
	static void InvalidateDeviceObjects();

protected:
	void BeforeDraw() override;
	void Draw() override;
};

#endif
