#pragma once
#include "imgui.h"

// The look of the replay database window (the replay browser and its statistics pages). Every
// colour is a plain token so the same design can be rebuilt one to one as a web page (CSS custom
// properties of the same names): surfaces, three text weights, one accent, good / bad / gold.
// One look ("Midnight").
namespace DbTheme
{
	struct Palette
	{
		ImVec4 accent, accentHover, accentText;   // accentText: text drawn on the accent
		ImVec4 good, bad, gold;
		ImVec4 text, textSoft, textFaint;
		ImVec4 windowBg, panel, row, rowHover, field, fieldHover, line;
		ImVec4 barTrack;                          // the empty part of a bar
	};
	const Palette& P();

	ImU32 Col(const ImVec4& c, float alpha = 1.0f);
	// From bad (0) through neutral to good (1), for win rates.
	ImVec4 RateColour(double rate);

	// A checkbox / radio button of the ordinary size: the window's roomy frame padding (Scope)
	// would make the box and the circle as tall as a big button. On a line with taller controls
	// it sits on their middle.
	bool Checkbox(const char* label, bool* v);
	bool RadioButton(const char* label, bool active);

	// Pushes the window's look onto every ImGui control; pops it when it goes out of scope.
	struct Scope
	{
		Scope();
		~Scope();
	};
}
