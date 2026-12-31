#pragma once

#include "LabUi.h"

#include "imgui.h"

#include <string>

// The small toasts shown over the game just under the round timer (the Jukebox's, the freeze
// notice): one look and one place for all of them. Each has a slot; a slot's toast goes under
// every lower slot's toast that showed last frame, so two at once stack instead of overlapping.
namespace GameToast
{
	enum Slot
	{
		Slot_Freeze,    // "paused by the mod": nearest the timer, it is about the match itself
		Slot_Mute,      // "game muted by the mod"
		Slot_Jukebox,
		Slot_Count
	};

	// Opens the toast's window (pass ImGui::End's result to End). widthOrZero: a fixed width,
	// or 0 to fit the content. accentBorder: the coloured border of a toast that wants an answer.
	bool Begin(const char* id, Slot slot, float widthOrZero, bool accentBorder);
	void End(Slot slot);

	// A row: an icon in the accent colour and a line of text beside it.
	// wrap: the text breaks at the window's width (only in a fixed-width toast).
	void Header(LabUi::Icon icon, const std::string& text, ImU32 colour, bool wrap = false);
}
