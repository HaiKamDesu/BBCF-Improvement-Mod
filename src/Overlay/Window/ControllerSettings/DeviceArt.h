#pragma once

// Vector drawings for the Controllers page: a small icon per device type, the game-input
// display (direction gate + A/B/C/D, like the in-game training input display), and a picture
// of the device itself with every control lit while it is held and labelled with the game
// button it sends. Drawn with ImDrawList so nothing has to ship as an image.

#include "Input/LocalInputManager.h"

#include "imgui.h"

namespace DeviceArt
{
	enum class IconStyle
	{
		Keyboard,
		XboxPad,
		PlayStationPad,
		NintendoPad,
		ArcadeStick,
		GenericPad,
	};

	IconStyle StyleFor(const LocalInput::DeviceView& device);

	// Draws into the current window at `pos`, `height` tall (width = height * 1.6).
	void DrawIcon(ImDrawList* draw, ImVec2 pos, float height, IconStyle style, ImU32 color);

	// What the game sees: a direction gate with the numpad notation and lit A B C D, then the
	// other buttons as chips. Reserves its own space (ImGui::Dummy).
	void DrawGameInput(uint32_t buttons, float height);

	// One game input as a small button prompt in the same look as DrawGameInput, for lists of
	// bindings: a direction is the gate with the ball pushed that way, A B C D (and the A+B..
	// macros) are the game-coloured face buttons side by side, anything else a chip with its
	// short name (AP, SP, FN1, FN2, RST). `pos` is the top-left of a `height` tall row; `held`
	// rings it in the activity colour. Draws only; returns the width it used.
	float DrawInputGlyph(ImDrawList* draw, ImVec2 pos, float height, uint32_t buttons, bool held = false);

	// The device with its controls lit and named as printed on it (DeviceModels.h), each
	// labelled with the game button it sends, sized to `width`. Reserves its own space.
	void DrawDevice(const LocalInput::DeviceView& device, const LocalInput::Mapping& mapping, float width);

	// The accent used for activity (a lit tile, a lit header dot, the selected side).
	ImU32 PlayerColor(LocalInput::Side side, float alpha = 1.0f);
}
