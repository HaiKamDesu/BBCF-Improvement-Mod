#pragma once

#include "Overlay/Widget/LabUi.h"

#include <imgui.h>

// The pieces every start-up question is drawn from (Kam 2026-12-16): the replay uploads,
// palette sharing, music sharing, Wine/Proton and 4 GB mode questions, as popups and as steps of
// the setup wizard. Each question's popup class has a static DrawBody that draws the question and
// its answers with these, and a static Save; the popup adds an OK button under the body and the
// wizard adds Back / Next, so the two never word or lay out a question differently.
//
// The rule for every question: the answers are selectable cards with the recommended one
// already selected, and one OK button (bottom middle) saves the selection. Clicking straight
// through keeps the defaults.
namespace StartupUi
{
	// The modal frame of a question popup: fixed width, fitted height, centred every frame, the
	// panel colour, opaque. Returns true when it is open; call EndDialog then.
	bool BeginDialog(const char* id, float widthEm);
	// closeNow: the answer was saved, close the popup.
	void EndDialog(bool closeNow);

	// An icon the height of a text line; the line continues after it.
	void LineIcon(LabUi::Icon icon, ImU32 colour, float size);

	// The question's heading: an icon and the title a size up. With a pill, the answer so far
	// is shown at the right end of the line (tip: hover text on it).
	void Heading(LabUi::Icon icon, ImU32 colour, const char* title,
		const char* pill = nullptr, ImU32 pillColour = 0, const char* pillTip = nullptr);

	// The question in a sentence or two, wrapped, with a little space after it.
	void Lead(const char* text);

	// One answer: an icon in its colour, a name, one or two sentences on what it means, and the
	// button at the foot that selects it (clicking anywhere on the card selects it too).
	struct Choice
	{
		LabUi::Icon icon;
		ImU32 colour;
		const char* name;
		const char* meaning;
		const char* button;
		const char* tooltip = nullptr;   // optional hover text on the card
	};

	// The answers side by side, equal width and height. *selected is the index of the selected
	// one; returns true when a click changed it.
	bool Choices(const char* id, const Choice* choices, int count, int* selected);

	// A faint "what it is for" line: icon, name, then the sentence.
	void Benefit(LabUi::Icon icon, const char* name, const char* text);

	// A coloured line of text, wrapped (warnings, errors).
	void ColouredWrapped(ImU32 colour, const char* text);

	// A filled accent button (OK, Next, Finish).
	bool AccentButton(const char* label, float width);

	// OK, bottom middle of the dialog. Returns true when pressed.
	bool OkButton();
}
