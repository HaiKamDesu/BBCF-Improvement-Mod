#pragma once

#include "imgui.h"

// The look of the Training page (2026-12-13 redesign, the "dashboard"): the Ghost Bots window's
// palette (DbTheme, which follows the seasonal themes) with tighter spacing, and a few controls
// drawn from plain shapes - icons, a switch, a -/+ stepper, a dot toggle - so the page needs no
// icon font. Sizes follow the current font, so every menu size scales the same way.
namespace LabUi
{
	enum Icon
	{
		Icon_Import,    // arrow down into a tray
		Icon_Export,    // arrow up out of a tray
		Icon_More,      // three dots
		Icon_Play,      // triangle
		Icon_Edit,      // pencil
		Icon_Close,     // x
		Icon_Plus,      // +
		Icon_Settings,  // two sliders
		Icon_List,      // a sheet with lines (the TAS tool)
		Icon_Refresh,   // circular arrow, clockwise
		Icon_Reset,     // circular arrow, anticlockwise
		Icon_Pause,     // two bars
		Icon_Step,      // triangle and a bar (step forward)
		Icon_Rewind,    // two triangles pointing back
		Icon_Record,    // filled circle (drawn in the colour given)
		Icon_Person,    // head and shoulders
		Icon_People,    // two people
		Icon_Block,     // circle with a slash
		Icon_Eye,
		Icon_Download,  // arrow down onto a line
		Icon_Upload,    // arrow up off a line
		Icon_Grid,      // four squares
		Icon_Note,      // music note
		Icon_Swap,      // two opposite arrows
		Icon_Cup,       // trophy
		Icon_Chart,     // three bars
		Icon_Calendar,
		Icon_Question,  // ? in a circle
		Icon_Monitor,   // a PC screen
		Icon_Bot,       // a robot head
		Icon_Film,      // a screen with a play triangle
		Icon_Bug,
		Icon_OpenOut,   // box with an arrow out of it (opens a window)
		Icon_Keyboard,
		Icon_Star,      // outline (the colour given)
		Icon_StarFilled,
		Icon_Trash,     // a bin with a lid
		Icon_Volume,    // a speaker with two sound waves
		Icon_Stop,      // a square
		Icon_Pin,       // a pushpin (pinned: drawn in the accent)
		Icon_Gear,      // a cog (settings)
		Icon_Muted,     // a speaker with an x beside it
	};

	// Pushes the page's colours and spacing; pops them when it goes out of scope.
	struct Scope
	{
		Scope();
		~Scope();
	};

	// Inside a Scope: puts the look from before it back, for a dialog that was laid out for the
	// mod's normal style (fixed sizes, help markers) and is opened from a redesigned page.
	struct Unscoped
	{
		Unscoped();
		~Unscoped();
	private:
		bool m_active = false;
		int m_helpMarkers = 0;
	};

	// Unit for sizes: 1.0 at the 13 px default font.
	float Em();

	// PushFont(nullptr, size) for a size in on-screen pixels (GetFontSize() * k, Em() * k, a box
	// height...). ImGui 1.92 multiplies the size given to PushFont by the global font scales (the
	// Mod GUI scale is style.FontScaleMain), so passing GetFontSize() * k straight in applied the
	// scale twice. Pop with ImGui::PopFont().
	void PushFontPx(float px);

	// The palette's colours as draw-list colours.
	ImU32 Text(float alpha = 1.0f);
	ImU32 Soft(float alpha = 1.0f);
	ImU32 Faint(float alpha = 1.0f);
	ImU32 Accent(float alpha = 1.0f);
	ImU32 Good(float alpha = 1.0f);
	ImU32 Bad(float alpha = 1.0f);
	ImU32 Gold(float alpha = 1.0f);
	ImU32 Panel(float alpha = 1.0f);
	ImU32 Row(float alpha = 1.0f);
	ImU32 RowHover(float alpha = 1.0f);
	ImU32 Field(float alpha = 1.0f);
	ImU32 FieldHover(float alpha = 1.0f);
	ImU32 Line(float alpha = 1.0f);

	void DrawIcon(ImDrawList* draw, Icon icon, const ImVec2& center, float size, ImU32 colour);

	// A square button with an icon; framed = drawn on a field-coloured square, otherwise only its
	// hover shows. Tooltip when hovered (also while disabled). Returns true when clicked.
	bool IconButton(const char* id, Icon icon, float side, ImU32 colour, const char* tooltip,
		bool framed = true, bool disabled = false);

	// A button with an icon and a label; accent = the page's main colour.
	// The sites' own logos (GitHub, Discord, Steam), for links to them.
	enum Brand { Brand_GitHub, Brand_Discord, Brand_Steam };
	void DrawBrand(ImDrawList* draw, Brand brand, const ImVec2& center, float size, ImU32 colour);
	bool BrandButton(const char* id, Brand brand, float side, const char* tooltip);

	bool IconTextButton(const char* id, Icon icon, const char* label, bool accent = false, bool disabled = false);

	// A plain button in the page's look; accent = filled with the accent colour.
	bool Button(const char* label, bool accent = false, bool disabled = false, float height = 0.0f);

	// An on/off switch (height = the text line plus a little). Returns true when it changed.
	bool Switch(const char* id, bool* value, float scale = 1.0f);

	// [-] value [+]. Returns true when the value changed; clamps to [min, max].
	bool Stepper(const char* id, int* value, int min, int max, const char* format);
	bool StepperF(const char* id, float* value, float min, float max, float step, const char* format);

	// A checkbox in the page's look: a rounded square, filled with the accent when on.
	bool Check(const char* id, bool* value, const char* tooltip);

	// A small round toggle (the on/off of one action among several). Returns true when clicked.
	bool Dot(const char* id, bool on, const char* tooltip);

	// A rounded panel the content below goes in, until EndCard. Draws its background behind the
	// content once it knows its height (channel split). height 0 = fit the content.
	void BeginCard(const char* id, float width = 0.0f, float height = 0.0f, float padding = -1.0f, bool row = true);
	void EndCard();
	// While > 0, every card ends with a layer of its own colour over its content at this opacity:
	// the content reads dimmed while the card stays solid and its popups stay as they are.
	void SetVeil(float amount);
	// True while the mouse is over the last card (for hover backgrounds and click-to-open).
	bool LastCardHovered();
	bool LastCardClicked();

	// Faint text, wrapped at the content width.
	void Hint(const char* text);

	// One line of text at `pos`, cut with "..." where it would pass maxX. Unlike
	// ImGui::RenderTextEllipsis it does not clip the glyphs to the line box, which shaved the
	// tops, tails and left edges off letters ("y", "w"). colour 0 = the current text colour.
	void TextEllipsis(ImDrawList* draw, const ImVec2& pos, float maxX, const char* text, ImU32 colour = 0);

	// How opaque the cards are. A little below the window, so the game still shows through
	// faintly, but clearly more solid than the menu's own background.
	constexpr float kCardAlpha = 0.84f;

	// The title of a card: the name, then (faint) why it is unavailable here, if it is.
	void CardTitle(const char* title, const char* unavailableReason = nullptr);
	// Puts the next item on this line, ending `width` before the card's right edge (stack
	// several by adding their widths and gaps).
	void SameLineRight(float width);
	// A tooltip that wraps; for hover text set on the item just drawn.
	void ItemTip(const char* text, bool evenDisabled = true);

	// One setting on one line: switch (or checkbox), name, and a faint one-line description that
	// stops at the card edge. The long explanation shows when the mouse rests on the row.
	// nameWidth > 0 lines up the descriptions of several rows. Returns true when it changed.
	bool OptionSwitch(const char* id, bool* value, const char* name, const char* desc, const char* tooltip, float nameWidth = 0.0f);
	bool OptionCheck(const char* id, bool* value, const char* name, const char* desc, const char* tooltip, float nameWidth = 0.0f);
	// The hover tooltip for a whole row: everything from rowStart to the card edge, at this height.
	void RowTip(const char* id, const ImVec2& rowStart, float height, const char* tooltip);

	// A tile that opens something: icon, name, a faint line, an "opens a window" mark, and a
	// green dot while what it opens is open. keys: an optional second faint line.
	bool Tile(const char* id, Icon icon, const char* name, const char* desc, const char* tooltip,
		bool open, float width, float height, const char* keys = nullptr, bool disabled = false);

	// Chips that wrap with the card: BeginChips, then one Chip per option.
	void BeginChips();
	bool Chip(const char* label, bool on, const char* tooltip = nullptr, bool disabled = false);

	// A row of options of which one is picked. Returns true when *index changed.
	bool Segment(const char* id, const char* const* labels, int count, int* index, bool disabled = false);

	// A key name in a small box, like a keycap.
	void KeyTag(const char* key);

	// A picker window (the stage and song pickers): a popup that is resizable, remembers its
	// size, and stays centred on the screen. EndPopup when it returns true.
	bool BeginPicker(const char* id, ImVec2* rememberedSize);

	// A card tinted with a colour, for "something is running" strips at the top of a page.
	void BeginBanner(const char* id, ImU32 tint);
	void EndBanner();
}
