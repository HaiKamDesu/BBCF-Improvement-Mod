#pragma once
#include "imgui.h"

#include <functional>
#include <string>

// Pictures the overlay draws for a file rather than for the screen (the Ghost Bot card): the
// same ImGui draw lists, fonts and textures as the overlay, drawn into a render target of their
// own size (not the game window's), read back and saved as a PNG.
//
// The frame's part is short: building the draw list (inside the ImGui frame, so the fonts bake
// the glyphs it asks for and the textures it uses are kept that frame), and one draw plus one
// read-back after the overlay. Encoding and writing the PNG run on a worker thread.
struct IDirect3DDevice9;

namespace OffscreenImage
{
	// The device (the one the ImGui backend draws with), once the overlay is up.
	void Initialize(IDirect3DDevice9* device);

	// The font pictures are drawn in: DroidSans with M+ merged in for Japanese, the same at every
	// menu size, so a picture looks the same on every PC. Set by WindowManager when it loads the
	// overlay's fonts; nullptr until then (the overlay's default font is used).
	void SetFont(ImFont* font);
	ImFont* Font();

	// Draws the picture: called once a frame until it returns true on two frames in a row (the
	// first builds the glyphs and loads what the picture shows, the second is the one saved).
	// Return false while something it shows is still loading (it is asked again next frame).
	using DrawFn = std::function<bool(ImDrawList* draw, ImVec2 size)>;
	// Called when the file is written or the picture failed (on the worker thread or the
	// render thread; error is empty on success).
	using DoneFn = std::function<void(bool ok, const std::string& error)>;

	// Starts one: false (nothing started) when one is already being made.
	// maxWaitFrames: how long a DrawFn that keeps returning false is waited for. Past it the
	// picture fails (done gets ok = false); one with something missing is never saved.
	bool Request(int width, int height, const std::string& pngPath, DrawFn draw, DoneFn done, int maxWaitFrames = 1800);
	bool Busy();

	// WindowManager: inside the frame, just before ImGui::Render.
	void BuildPending();
	// WindowManager: after the overlay is rendered into the frame.
	void RenderPending();
}
