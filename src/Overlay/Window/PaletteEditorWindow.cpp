#include "PaletteEditorWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Seasonal.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <initializer_list>

#include "Palette/PaletteThumbnails.h"

namespace
{
	// The in-match cell: header, name, sprite, button. Tall enough for a two-line name
	// without the button moving.
	const float kPaletteCellHeight = 190.0f;
	const float kPaletteSpriteHeight = 200.0f;
	// Cells in the picker grid. Big enough that the sprite is the thing you read, not a
	// stamp next to the name.
	const float kPalettePickCellWidth = 130.0f;
	const float kPalettePickSpriteHeight = 152.0f;
}

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Logger/ImGuiLogger.h"
#include "Palette/impl_format.h"
#include "Palette/PaletteBlockList.h"
#include "Overlay/NotificationBar/NotificationBar.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <Shlwapi.h>

#define NUMBER_OF_COLOR_BOXES (IMPL_PALETTE_DATALEN / sizeof(int)) // 256
#define COLUMNS 16

const int COLOR_BLACK = 0xFF000000;
const int COLOR_WHITE = 0xFFFFFFFF;
const ImVec4 COLOR_ONLINE(0.260f, 0.590f, 0.980f, 1.000f);

static char palNameBuf[IMPL_PALNAME_LENGTH] = "";
static char palDescBuf[IMPL_DESC_LENGTH] = "";
static char palCreatorBuf[IMPL_CREATOR_LENGTH] = "";
static bool palBoolEffect = false;

namespace
{
	// The picker's size, remembered across sessions. It is a context menu, and ImGui never
	// saves a popup's size itself (BeginPopup forces NoSavedSettings), so it is kept here
	// and written to the layout ini alongside the other palette UI sizes.
	float g_pickerWidth = 560.0f;
	float g_pickerHeight = 480.0f;

	void* PickerLayout_ReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name)
	{
		return strcmp(name, "Layout") == 0 ? (void*)1 : nullptr;
	}

	void PickerLayout_ReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line)
	{
		float value = 0.0f;
		if (sscanf_s(line, "PickerWidth=%f", &value) == 1 && value > 0.0f)
			g_pickerWidth = value;
		else if (sscanf_s(line, "PickerHeight=%f", &value) == 1 && value > 0.0f)
			g_pickerHeight = value;
	}

	void PickerLayout_WriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
	{
		buf->appendf("[%s][Layout]\n", handler->TypeName);
		buf->appendf("PickerWidth=%.0f\n", g_pickerWidth);
		buf->appendf("PickerHeight=%.0f\n\n", g_pickerHeight);
	}

	// One row of a small menu in the mod's look: an icon, the label, the row lit on hover,
	// faint when it cannot be used. Returns true when clicked.
	bool MenuRow(const char* id, LabUi::Icon icon, ImU32 iconColour, const char* label, bool enabled)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const float w = (std::max)(ImGui::GetContentRegionAvail().x,
			10.0f * em + 16.0f * em + 8.0f * em + ImGui::CalcTextSize(label).x + 14.0f * em);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		if (!enabled) { ImGui::BeginDisabled(); }
		const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
		if (!enabled) { ImGui::EndDisabled(); }
		const bool hovered = enabled && ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), LabUi::RowHover(), 5.0f * em);
		LabUi::DrawIcon(draw, icon, ImVec2(pos.x + 10.0f * em + 8.0f * em, pos.y + h * 0.5f), 14.0f * em,
			enabled ? iconColour : LabUi::Faint(0.6f));
		draw->AddText(ImVec2(pos.x + 10.0f * em + 16.0f * em + 8.0f * em, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
			enabled ? LabUi::Text() : LabUi::Faint(), label);
		return pressed && enabled;
	}

	// A small label on a pill, top-left corner at `corner` (the "Online" mark on a picker tile).
	void PillAt(ImDrawList* draw, const ImVec2& corner, const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 size = ImGui::CalcTextSize(text);
		draw->AddRectFilled(corner, ImVec2(corner.x + size.x + 10.0f * em, corner.y + size.y + 4.0f * em), LabUi::Panel(0.90f), 4.0f * em);
		draw->AddText(ImVec2(corner.x + 5.0f * em, corner.y + 2.0f * em), colour, text);
	}
}

void PaletteEditorWindow::RegisterLayoutSettings()
{
	// AddSettingsHandler asserts on a duplicate, and initialization can run again after a
	// device loss.
	if (ImGui::FindSettingsHandler("BBCFIMPalettePicker"))
		return;

	ImGuiSettingsHandler handler;
	handler.TypeName = "BBCFIMPalettePicker";
	handler.TypeHash = ImHashStr("BBCFIMPalettePicker");
	handler.ReadOpenFn = PickerLayout_ReadOpen;
	handler.ReadLineFn = PickerLayout_ReadLine;
	handler.WriteAllFn = PickerLayout_WriteAll;
	ImGui::AddSettingsHandler(&handler);
}


void PaletteEditorWindow::ClearUndoHistory()
{
	m_history.entries.clear();
	m_history.paletteChanges.clear();
	m_history.gradientChanges.clear();
	m_history.cursor = 0;
}

void PaletteEditorWindow::Undo()
{
	if (m_history.cursor > 0)
	{
		m_history.cursor -= 1;
	}

	if (m_history.cursor < m_history.entries.size())
	{
		HistoryEntry entry = m_history.entries[m_history.cursor];
		switch (entry.changeType)
		{
		case ChangeType::Palette:
		{
			PaletteChange change = m_history.paletteChanges[entry.changeIdx];
			memcpy(m_paletteEditorArray + change.offset, &change.oldValue, sizeof(Color));
			break;
		}

		case ChangeType::Gradient:
		{
			GradientChange& change = m_history.gradientChanges[entry.changeIdx];
			memcpy(m_paletteEditorArray, &change.oldColors[0], change.oldColors.size() * sizeof(Color));
			break;
		}

		default:
			break;
		}
	}
}

void PaletteEditorWindow::Redo()
{
	if (m_history.cursor < m_history.entries.size())
	{
		HistoryEntry entry = m_history.entries[m_history.cursor];
		switch (entry.changeType)
		{
		case ChangeType::Palette:
		{
			PaletteChange change = m_history.paletteChanges[entry.changeIdx];
			memcpy(m_paletteEditorArray + change.offset, &change.newValue, sizeof(Color));
			break;
		}

		case ChangeType::Gradient:
		{
			GradientChange& change = m_history.gradientChanges[entry.changeIdx];
			memcpy(m_paletteEditorArray, &change.newColors[0], change.newColors.size() * sizeof(Color));
			break;
		}

		default:
			break;
		}

		m_history.cursor += 1;
	}
}

void PaletteEditorWindow::ClearRedoEntries()
{
	// If the cursor is not at the end of the history, then erase everything after it
	while (m_history.cursor < m_history.entries.size())
	{
		HistoryEntry last = m_history.entries[m_history.entries.size() - 1];
		switch (last.changeType)
		{
		case ChangeType::Palette:
			m_history.paletteChanges.pop_back();
			break;

		case ChangeType::Gradient:
			m_history.gradientChanges.pop_back();
			break;

		default:
			break;
		}

		m_history.entries.pop_back();
	}
}

void PaletteEditorWindow::RecordPaletteChange(PaletteChange change)
{
	ClearRedoEntries();

	// If there's nothing currently in the list we can push this change and return early.
	if (m_history.entries.size() == 0)
	{
		HistoryEntry entry = { ChangeType::Palette, 0 };
		m_history.entries.push_back(entry);
		m_history.paletteChanges.push_back(change);
		m_history.cursor += 1;
		return;
	}

	// If the last entry isn't a palette change with the same offset we can also push and return
	//early.
	HistoryEntry lastEntry = m_history.entries[m_history.entries.size() - 1];
	if (lastEntry.changeType != ChangeType::Palette || m_history.paletteChanges[lastEntry.changeIdx].offset != change.offset)
	{
		HistoryEntry entry = { ChangeType::Palette, m_history.paletteChanges.size() };
		m_history.paletteChanges.push_back(change);
		m_history.entries.push_back(entry);
		m_history.cursor += 1;
		return;
	}

	// Check the timestamp of the last change; if it's <0.2 seconds. If it is, then update the old 
	// change, otherwise push a new one.
	PaletteChange& previous = m_history.paletteChanges[lastEntry.changeIdx];
	std::time_t now = std::time(nullptr);
	if (std::difftime(now, previous.timestamp) < 0.2)
	{
		previous.timestamp = now;
		previous.newValue = change.newValue;
	}
	else
	{
		HistoryEntry entry = { ChangeType::Palette, m_history.paletteChanges.size() };
		m_history.paletteChanges.push_back(change);
		m_history.entries.push_back(entry);
		m_history.cursor += 1;
	}
}

void PaletteEditorWindow::RecordGradientChange(GradientChange change)
{
	ClearRedoEntries();

	HistoryEntry entry = { ChangeType::Gradient, m_history.gradientChanges.size() };
	m_history.entries.push_back(entry);
	m_history.gradientChanges.push_back(change);
	m_history.cursor += 1;
}

void PaletteEditorWindow::ShowAllPaletteSelections(const std::string& windowID)
{
	// m_customPaletteVector was bound in the constructor, before the background load
	// started, so this is what makes sure it actually holds the palettes by now.
	if (g_interfaces.pPaletteManager != nullptr)
	{
		g_interfaces.pPaletteManager->EnsurePalettesReady();
	}

	if (HasNullPointer())
	{
		return;
	}

	// Localized now; these were hardcoded literals and the only untranslated strings left
	// in this section.
	const char* p1BtnText = Messages.Player_1();
	const char* p2BtnText = Messages.Player_2();
	const std::string p1PopupID = "select1-1" + windowID;
	const std::string p2PopupID = "select2-1" + windowID;

	// Dev preview: this player's side as usual, the other side's cell greyed out. The real
	// other-player cell reads the room's match players, and a preview has no room.
	if (m_previewOnlineSide >= 0)
	{
		auto cell = [&](int side, Player& player, const char* text, const char* popupId) {
			if (m_sideHeader) m_sideHeader(side);
			ImGui::BeginDisabled(m_previewOnlineSide != side);
			ShowPaletteSelectButton(player, text, popupId);
			ImGui::EndDisabled();
		};
		ShowPaletteSelectionColumns(
			[&]() { cell(0, g_interfaces.player1, p1BtnText, p1PopupID.c_str()); },
			[&]() { cell(1, g_interfaces.player2, p2BtnText, p2PopupID.c_str()); });
		return;
	}

	if (g_interfaces.pRoomManager->IsRoomFunctional())
	{
		const uint16_t thisPlayerMatchPlayerIndex = g_interfaces.pRoomManager->GetThisPlayerMatchPlayerIndex();

		ShowPaletteSelectionColumns(
			[&]() {
				if (m_sideHeader) m_sideHeader(0);
				if (thisPlayerMatchPlayerIndex == 0)
					ShowPaletteSelectButton(g_interfaces.player1, p1BtnText, p1PopupID.c_str());
				else
					ShowOnlinePaletteResetButton(g_interfaces.player1, 0, p1BtnText);
			},
			[&]() {
				if (m_sideHeader) m_sideHeader(1);
				if (thisPlayerMatchPlayerIndex == 1)
					ShowPaletteSelectButton(g_interfaces.player2, p2BtnText, p2PopupID.c_str());
				else
					ShowOnlinePaletteResetButton(g_interfaces.player2, 1, p2BtnText);
			});

		return;
	}

	// Offline: both players side by side, each in its own cell.
	ShowPaletteSelectionColumns(
		[&]() { if (m_sideHeader) m_sideHeader(0); ShowPaletteSelectButton(g_interfaces.player1, p1BtnText, p1PopupID.c_str()); },
		[&]() { if (m_sideHeader) m_sideHeader(1); ShowPaletteSelectButton(g_interfaces.player2, p2BtnText, p2PopupID.c_str()); });
}

// Two equal halves with a rule between them. Palettes are a per-player thing and reading
// them as one stacked list meant working out which row belonged to whom.
void PaletteEditorWindow::ShowPaletteSelectionColumns(
	const std::function<void()>& drawLeft, const std::function<void()>& drawRight)
{
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const float total = ImGui::GetContentRegionAvail().x;
	const float columnWidth = (std::max)(120.0f, (total - spacing * 3.0f) * 0.5f);

	// AutoResizeY, so each half is exactly as tall as it needs to be. A fixed height meant
	// a scrollbar inside the section, which is the wrong place to scroll - the page around
	// it already does that.
	const ImGuiChildFlags childFlags = ImGuiChildFlags_AutoResizeY;
	const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

	// On the mod menu's Look & Sound page each half is a card of its own instead of a column
	// with a rule between them.
	if (m_menuLook)
	{
		const float em = LabUi::Em();
		const float gap = 6.0f * em;
		const float cardWidth = (total - gap) * 0.5f;
		ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel());
		bg.w *= LabUi::kCardAlpha;
		ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * em, 8.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
		const ImGuiChildFlags cardFlags = childFlags | ImGuiChildFlags_AlwaysUseWindowPadding;
		ImGui::BeginChild("##pal_left", ImVec2(cardWidth, 0.0f), cardFlags, windowFlags);
		drawLeft();
		ImGui::EndChild();
		ImGui::SameLine(0.0f, gap);
		ImGui::BeginChild("##pal_right", ImVec2(cardWidth, 0.0f), cardFlags, windowFlags);
		drawRight();
		ImGui::EndChild();
		ImGui::PopStyleVar(3);
		ImGui::PopStyleColor();
		return;
	}

	ImGui::BeginGroup();

	ImGui::BeginChild("##pal_left", ImVec2(columnWidth, 0.0f), childFlags, windowFlags);
	drawLeft();
	ImGui::EndChild();

	ImGui::SameLine(0.0f, spacing * 2.0f);

	ImGui::BeginChild("##pal_right", ImVec2(columnWidth, 0.0f), childFlags, windowFlags);
	drawRight();
	ImGui::EndChild();

	ImGui::EndGroup();

	// The divider goes in afterwards, once both halves have been laid out and their
	// height is actually known.
	const ImVec2 groupMin = ImGui::GetItemRectMin();
	const ImVec2 groupMax = ImGui::GetItemRectMax();
	const float midX = groupMin.x + columnWidth + spacing;
	ImGui::GetWindowDrawList()->AddLine(
		ImVec2(midX, groupMin.y + 2.0f), ImVec2(midX, groupMax.y - 2.0f),
		ImGui::GetColorU32(ImGuiCol_Separator));
}

// Centred, wrapped to the cell, ellipsised if it still does not fit. Palette names are
// user-chosen and plenty are longer than a cell; clipping mid-word hides the only thing
// telling one apart from another.
void PaletteEditorWindow::DrawWrappedCellLabel(const char* text, const ImVec2& origin,
	float cellWidth, float labelTop, float labelHeight)
{
	ImDrawList* draw = ImGui::GetWindowDrawList();
	ImFont* font = ImGui::GetFont();
	const float fontSize = ImGui::GetFontSize();
	const float lineHeight = ImGui::GetTextLineHeight();
	const float maxWidth = cellWidth - 4.0f;
	const ImU32 colour = ImGui::GetColorU32(ImGuiCol_Text);
	const int maxLines = (int)(labelHeight / lineHeight);

	draw->PushClipRect(ImVec2(origin.x, origin.y + labelTop),
		ImVec2(origin.x + cellWidth, origin.y + labelTop + labelHeight), true);

	const char* cursor = text;
	const char* end = text + strlen(text);
	for (int line = 0; line < maxLines && cursor < end; line++)
	{
		const char* lineEnd = font->CalcWordWrapPosition(fontSize, cursor, end, maxWidth);
		if (lineEnd == cursor)
			lineEnd = cursor + 1; // a word wider than the cell still has to advance

		const bool lastLine = (line == maxLines - 1);
		std::string piece(cursor, lineEnd);
		if (lastLine && lineEnd < end)
		{
			while (!piece.empty() && ImGui::CalcTextSize((piece + "...").c_str()).x > maxWidth)
				piece.erase(piece.size() - 1);
			piece += "...";
		}

		const ImVec2 size = ImGui::CalcTextSize(piece.c_str());
		draw->AddText(ImVec2(origin.x + (cellWidth - size.x) * 0.5f,
			origin.y + labelTop + line * lineHeight), colour, piece.c_str());

		cursor = lineEnd;
		while (cursor < end && *cursor == ' ')
			cursor++;
	}

	draw->PopClipRect();
}

// Which bytes to draw a palette preview from.
//
// The "Default" entry is a placeholder with an empty colour table - it means "put the
// game's own palette back", not a palette of its own - so drawing it directly gives a
// black silhouette. The real colours are the ones captured when the match started, which
// is whichever in-game colour the player actually picked, so use those instead.
const char* PaletteEditorWindow::PaletteDataForPreview(CharPaletteHandle& charPalHandle,
	CharIndex charIndex, int palIndex)
{
	if (palIndex == 0)
		return g_interfaces.pPaletteManager->GetOrigPalFileAddr(PaletteFile_Character, charPalHandle);
	return m_customPaletteVector[charIndex][palIndex].file0;
}

std::string PaletteEditorWindow::PaletteDisplayName(const IMPL_info_t& palInfo,
	const CharPaletteHandle& charPalHandle)
{
	if (strncmp(palInfo.palName, "Default", IMPL_PALNAME_LENGTH) != 0)
	{
		return std::string(palInfo.palName, strnlen(palInfo.palName, IMPL_PALNAME_LENGTH));
	}

	// Slots are 0-based in memory and 1-based on the character select screen, which is the
	// only numbering the player has ever seen. -1 means match init has not read it yet.
	const int slot = charPalHandle.GetOrigPalIndex();
	if (slot < 0)
	{
		return L("Default");
	}

	return FormatText(L("Color %02d").c_str(), slot + 1);
}

// Centred single line, clipped rather than allowed to widen the cell.
void PaletteEditorWindow::CenteredText(const char* text)
{
	const float width = ImGui::GetContentRegionAvail().x;
	const ImVec2 size = ImGui::CalcTextSize(text);
	if (size.x < width)
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (width - size.x) * 0.5f);
	ImGui::TextUnformatted(text);
}

// Centred and wrapped. Palette names are user-chosen and some are long; wrapping keeps
// them readable where clipping would hide the end of the one thing identifying a palette.
void PaletteEditorWindow::WrappedCenteredText(const char* text)
{
	const float width = ImGui::GetContentRegionAvail().x;
	ImFont* font = ImGui::GetFont();
	const float fontSize = ImGui::GetFontSize();

	const char* cursor = text;
	const char* end = text + strlen(text);
	while (cursor < end)
	{
		const char* lineEnd = font->CalcWordWrapPosition(fontSize, cursor, end, width);
		if (lineEnd == cursor)
			lineEnd = cursor + 1; // a single word wider than the cell still has to advance

		const ImVec2 size = ImGui::CalcTextSize(cursor, lineEnd);
		const float indent = (size.x < width) ? (width - size.x) * 0.5f : 0.0f;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
		ImGui::TextUnformatted(cursor, lineEnd);

		cursor = lineEnd;
		while (cursor < end && *cursor == ' ')
			cursor++;
	}
}

// The character drawn in a palette, into a rectangle of the caller's choosing. Falls back
// to a strip of the palette's own colours when this build has no sprite for the character,
// so a cell is never blank.
// Cache key for a palette's thumbnail. The index alone is not enough for Default: its
// colours are whichever of the game's own palettes the player picked, so P1 and P2 would
// otherwise share one cached texture and the wrong one would win. Fold the bytes in.
void PaletteEditorWindow::PaletteThumbKey(char* out, size_t outSize, int palIndex,
	const char* paletteData)
{
	unsigned int hash = 2166136261u;
	if (palIndex == 0 && paletteData)
	{
		for (int i = 0; i < IMPL_PALETTE_DATALEN; i++)
			hash = (hash ^ (unsigned char)paletteData[i]) * 16777619u;
	}
	sprintf_s(out, outSize, "sel%d_%08x", palIndex, hash);
}

void PaletteEditorWindow::DrawPaletteSpriteAt(CharIndex charIndex, int palIndex,
	const char* paletteData, const ImVec2& origin, float width, float height)
{
	if (!paletteData)
	{
		// Nothing to draw from - out of a match the original palette has no address yet.
		DrawWrappedCellLabel(Messages.No_preview_available(), origin, width, 0.0f, height);
		return;
	}

	char key[64];
	PaletteThumbKey(key, sizeof(key), palIndex, paletteData);

	int texWidth = 0, texHeight = 0;
	const ImTextureID texture =
		PaletteThumbnails::Get((int)charIndex, key, paletteData, &texWidth, &texHeight);

	ImDrawList* draw = ImGui::GetWindowDrawList();

	if (texture && texWidth > 0 && texHeight > 0)
	{
		const float scale = (std::min)(width / texWidth, height / texHeight);
		const float drawnW = texWidth * scale;
		const float drawnH = texHeight * scale;
		const ImVec2 topLeft(origin.x + (width - drawnW) * 0.5f, origin.y + (height - drawnH));
		draw->AddImage(ImTextureRef(texture), topLeft,
			ImVec2(topLeft.x + drawnW, topLeft.y + drawnH));
		// The seasonal look's hat, as on every other character picture in the mod.
		Seasonal::HatOnSprite(draw, (int)charIndex, topLeft, ImVec2(topLeft.x + drawnW, topLeft.y + drawnH));
		return;
	}

	const float swatch = height / 8.0f;
	for (int i = 0; i < 8; i++)
	{
		const unsigned char* bytes = (const unsigned char*)paletteData + (1 + i * 12) * 4;
		draw->AddRectFilled(ImVec2(origin.x + width * 0.25f, origin.y + i * swatch),
			ImVec2(origin.x + width * 0.75f, origin.y + (i + 1) * swatch),
			IM_COL32(bytes[2], bytes[1], bytes[0], 255));
	}
}

// Same thing at the cursor, advancing the layout.
void PaletteEditorWindow::DrawPaletteSprite(CharIndex charIndex, int palIndex,
	const char* paletteData, float height)
{
	// Fill the column rather than sitting in a fixed box with dead space under it: scale
	// to the available width and take whatever height the aspect ratio asks for, capped so
	// a wide sprite cannot push the button off the bottom.
	const float width = ImGui::GetContentRegionAvail().x;

	int texWidth = 0, texHeight = 0;
	if (paletteData)
	{
		char key[64];
		PaletteThumbKey(key, sizeof(key), palIndex, paletteData);
		PaletteThumbnails::Get((int)charIndex, key, paletteData, &texWidth, &texHeight);
	}

	float drawnHeight = height;
	if (texWidth > 0 && texHeight > 0)
		drawnHeight = (std::min)(height, width * (float)texHeight / (float)texWidth);

	DrawPaletteSpriteAt(charIndex, palIndex, paletteData, ImGui::GetCursorScreenPos(),
		width, drawnHeight);
	ImGui::Dummy(ImVec2(width, drawnHeight));
}


void PaletteEditorWindow::OnMatchInit()
{
	if (HasNullPointer())
	{
		return;
	}

	InitializeSelectedCharacters();

	m_selectedCharIndex = (CharIndex)m_playerHandles[0]->GetData()->charIndex;
	m_selectedCharName = m_allSelectedCharNames[0].c_str();
	m_selectedCharPalHandle = &m_playerHandles[0]->GetPalHandle();
	m_selectedPalIndex = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(*m_selectedCharPalHandle);
	CopyImplDataToEditorFields(*m_selectedCharPalHandle);
	m_selectedFile = PaletteFile_Character;

	m_colorEditFlags = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoAlpha;
	m_highlightMode = false;
	m_showAlpha = false;

	ClearUndoHistory();

	CopyPalFileToEditorArray(m_selectedFile, *m_selectedCharPalHandle);
}

void PaletteEditorWindow::Draw()
{
	// m_customPaletteVector was bound in the constructor, before the background load
	// started, so this is what makes sure it actually holds the palettes by now.
	if (g_interfaces.pPaletteManager != nullptr)
	{
		g_interfaces.pPaletteManager->EnsurePalettesReady();
	}

	if (!isPaletteEditingEnabledInCurrentState() || HasNullPointer())
	{
		Close();
		return;
	}

	CheckSelectedPalOutOfBound();

	CharacterSelection();
	PaletteSelection();
	FileSelection();
	EditingModesSelection();
	ShowPaletteBoxes();
	ShowUndoAndRedo();
	SavePaletteToFile();
}

bool PaletteEditorWindow::HasNullPointer()
{
	return g_interfaces.player1.IsCharDataNullPtr() ||
		g_interfaces.player2.IsCharDataNullPtr();
}

void PaletteEditorWindow::InitializeSelectedCharacters()
{
	m_playerHandles[0] = &g_interfaces.player1;
	m_playerHandles[1] = &g_interfaces.player2;

	m_allSelectedCharNames[0] = getCharacterNameByIndexA(m_playerHandles[0]->GetData()->charIndex);
	m_allSelectedCharNames[1] = getCharacterNameByIndexA(m_playerHandles[1]->GetData()->charIndex);
}

void PaletteEditorWindow::CharacterSelection()
{
	LOG(7, "PaletteEditorWindow CharacterSelection\n");

	if (ImGui::Button(Messages.Select_character()))
	{
		ImGui::OpenPopup("select_char_pal");
	}

	ImGui::SameLine();
	ImGui::Text(m_selectedCharName);

	if (ImGui::BeginPopup("select_char_pal"))
	{
		const int NUMBER_OF_CHARS = 2;

		for (int i = 0; i < NUMBER_OF_CHARS; i++)
		{
			ImGui::PushID(i);

			if (ImGui::Selectable(m_allSelectedCharNames[i].c_str()))
			{
				DisableHighlightModes();

				m_selectedCharIndex = (CharIndex)m_playerHandles[i]->GetData()->charIndex;
				m_selectedCharName = m_allSelectedCharNames[i].c_str();
				m_selectedCharPalHandle = &m_playerHandles[i]->GetPalHandle();
				m_selectedPalIndex = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(*m_selectedCharPalHandle);
				CopyPalFileToEditorArray(m_selectedFile, *m_selectedCharPalHandle);
				CopyImplDataToEditorFields(*m_selectedCharPalHandle);
			}

			ImGui::PopID();
		}

		ImGui::EndPopup();
	}
}

void PaletteEditorWindow::PaletteSelection()
{
	LOG(7, "PaletteEditorWindow PaletteSelection\n");

	if (ImGui::Button(Messages.Select_palette()))
	{
		ImGui::OpenPopup("select_custom_pal");
	}

	ImGui::SameLine();
	ImGui::Text(m_customPaletteVector[m_selectedCharIndex][m_selectedPalIndex].palInfo.palName);

	ShowPaletteSelectPopup(*m_selectedCharPalHandle, m_selectedCharIndex, "select_custom_pal");
}

void PaletteEditorWindow::FileSelection()
{
	LOG(7, "PaletteEditorWindow FileSelection\n");

	if (ImGui::Button(Messages.Select_file()))
	{
		ImGui::OpenPopup("select_file_pal");
	}

	ImGui::SameLine();
	ImGui::Text(palFileNames[m_selectedFile]);

	if (ImGui::BeginPopup("select_file_pal"))
	{
		for (int i = 0; i < TOTAL_PALETTE_FILES; i++)
		{
			if (ImGui::Selectable(palFileNames[i]))
			{
				DisableHighlightModes();
				m_selectedFile = (PaletteFile)(i);
				CopyPalFileToEditorArray(m_selectedFile, *m_selectedCharPalHandle);
			}
		}

		ImGui::EndPopup();
	}
}

void PaletteEditorWindow::EditingModesSelection()
{
	LOG(7, "PaletteEditorWindow EditingModesSelection\n");

	ImGui::Separator();
	if (ImGui::Checkbox("Show transparency values", &m_showAlpha))
	{
		m_colorEditFlags = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoAlpha;
		if (m_showAlpha)
		{
			m_colorEditFlags &= ~ImGuiColorEditFlags_NoAlpha;
			m_colorEditFlags |= ImGuiColorEditFlags_AlphaPreview | ImGuiColorEditFlags_AlphaBar;
		}
	}

	ImGui::SameLine();
	int nextLineColumnPosX = ImGui::GetCursorPosX();
	ImGui::Checkbox("Freeze frame", &g_gameVals.isFrameFrozen);

	if (ImGui::Checkbox("Highlight mode", &m_highlightMode))
	{
		if (m_highlightMode)
		{
			// Fill the array with black
			for (int i = 0; i < NUMBER_OF_COLOR_BOXES; i++)
			{
				((int*)m_highlightArray)[i] = COLOR_BLACK;
			}
			g_interfaces.pPaletteManager->ReplacePaletteFile(m_highlightArray, m_selectedFile, *m_selectedCharPalHandle);
		}
		else
		{
			DisableHighlightModes();
		}
	}

	if (ImGui::Button(Messages.Gradient_generator()))
	{
		ImGui::OpenPopup("gradient");
	}

	ShowGradientPopup();

	ImGui::Separator();
}

void PaletteEditorWindow::ShowPaletteBoxes()
{
	LOG(7, "PaletteEditorWindow ShowPaletteBoxes\n");

	ImGui::VerticalSpacing(10);
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2, 2));

	ImGui::TextUnformatted("001 "); ImGui::SameLine();

	for (int i = 0, col = 1; i < NUMBER_OF_COLOR_BOXES; i++)
	{
		ImGui::PushID(i);

		bool pressed = false;
		int curColorBoxOffset = (i * sizeof(int));
		int idx = i + 1;

		PaletteChange potentialChange;
		memcpy(&potentialChange.oldValue, m_paletteEditorArray + curColorBoxOffset, sizeof(Color));
		potentialChange.offset = curColorBoxOffset;

		if (m_highlightMode)
		{
			ImGui::ColorButtonOn32Bit("##PalColorButton", idx, (unsigned char*)m_paletteEditorArray + curColorBoxOffset, m_colorEditFlags);

			if (ImGui::IsItemHovered())
				pressed = true;
		}
		else
		{
			pressed = ImGui::ColorEdit4On32Bit("##PalColorEdit", idx, (unsigned char*)m_paletteEditorArray + curColorBoxOffset, m_colorEditFlags);
		}

		if (pressed)
		{
			if (m_highlightMode)
			{
				UpdateHighlightArray(i);
			}
			else
			{
				memcpy(&potentialChange.newValue, m_paletteEditorArray + curColorBoxOffset, sizeof(Color));
				potentialChange.timestamp = std::time(nullptr);
				RecordPaletteChange(potentialChange);

				g_interfaces.pPaletteManager->ReplacePaletteFile(m_paletteEditorArray, m_selectedFile, *m_selectedCharPalHandle);
			}
		}

		if (col < COLUMNS)
		{
			// Continue the row
			ImGui::SameLine();
			col++;
		}
		else
		{
			// Start a new row
			col = 1;
			if (i < NUMBER_OF_COLOR_BOXES - 1)
			{
				ImGui::Text("%.3d ", i + 2);
				ImGui::SameLine();
			}
		}

		ImGui::PopID();
	}

	ImGui::PopStyleVar();
}

void PaletteEditorWindow::ShowUndoAndRedo()
{
	// Disable undo and redo when highlight mode is enabled
	if (m_highlightMode)
	{
		return;
	}

	if (m_history.cursor == 0)
	{
		ImGui::Text(Messages.Undo());
	}
	else if (ImGui::Button(Messages.Undo()))
	{
		Undo();
		g_interfaces.pPaletteManager->ReplacePaletteFile(m_paletteEditorArray, m_selectedFile, *m_selectedCharPalHandle);
	}

	ImGui::SameLine();

	if (m_history.cursor >= m_history.entries.size())
	{
		ImGui::Text(Messages.Redo());
	}
	else if (ImGui::Button(Messages.Redo()))
	{
		Redo();
		g_interfaces.pPaletteManager->ReplacePaletteFile(m_paletteEditorArray, m_selectedFile, *m_selectedCharPalHandle);
	}
}

void PaletteEditorWindow::DisableHighlightModes()
{
	m_highlightMode = false;
	g_interfaces.pPaletteManager->ReplacePaletteFile(m_paletteEditorArray, m_selectedFile, *m_selectedCharPalHandle);
}

void PaletteEditorWindow::SavePaletteToFile()
{
	static char message[200] = "";

	ImGui::VerticalSpacing(10);
	ImGui::Separator();

	if (m_highlightMode)
	{
		ImGui::TextDisabled(Messages.Cannot_save_with_Highlight_mode_on());
		return;
	}

	struct TextFilters
	{
		static int FilterAllowedChars(ImGuiInputTextCallbackData* data)
		{
			if (data->EventChar < 256 && strchr(" qwertzuiopasdfghjklyxcvbnmQWERTZUIOPASDFGHJKLYXCVBNM0123456789_.()[]!@&+-'^,;{}$=", (char)data->EventChar))
				return 0;
			return 1;
		}
	};


	ImGui::Checkbox(Messages.Save_with_bloom_effect(), &palBoolEffect);
	ImGui::HoverTooltip(Messages.Bloom_effects_cannot_be_changed_until_a_new_round_is_started());
	ImGui::Spacing();

	ImGui::Text(Messages.Palette_name());
	ImGui::PushItemWidth(250);
	ImGui::InputText("##palName", palNameBuf, IMPL_PALNAME_LENGTH, ImGuiInputTextFlags_CallbackCharFilter, TextFilters::FilterAllowedChars);
	ImGui::PopItemWidth();

	ImGui::Text(Messages.Creator_optional());
	ImGui::PushItemWidth(250);
	ImGui::InputText("##palcreator", palCreatorBuf, IMPL_CREATOR_LENGTH, ImGuiInputTextFlags_CallbackCharFilter, TextFilters::FilterAllowedChars);
	ImGui::PopItemWidth();

	ImGui::Text(Messages.Palette_description_optional());
	ImGui::PushItemWidth(250);
	ImGui::InputText("##palDesc", palDescBuf, IMPL_DESC_LENGTH, ImGuiInputTextFlags_CallbackCharFilter, TextFilters::FilterAllowedChars);
	ImGui::PopItemWidth();

	ImGui::Spacing();

	bool pressed = ImGui::Button(Messages.Save_palette(), ImVec2(125, 25));
	ImGui::Text(message);

	static bool show_overwrite_popup = false;

	if (!pressed && !show_overwrite_popup)
		return;

	if (strncmp(palNameBuf, "", IMPL_PALNAME_LENGTH) == 0)
	{
		std::string errorMsg = Messages.Error_no_filename_given();
		strncpy_s(message, errorMsg.c_str(), _TRUNCATE); // memcpy_s ended the process on a long translation and left no terminator
		g_imGuiLogger->Log("[error] Could not save custom palette, no filename was given\n");
		return;
	}

	if (strncmp(palNameBuf, "Default", IMPL_PALNAME_LENGTH) == 0 || strncmp(palNameBuf, "Random", IMPL_PALNAME_LENGTH) == 0)
	{
		std::string errorMsg = Messages.Error_not_a_valid_filename();
		strncpy_s(message, errorMsg.c_str(), _TRUNCATE); // memcpy_s ended the process on a long translation and left no terminator
		g_imGuiLogger->Log("[error] Could not save custom palette: not a valid filename\n");
		return;
	}

	TCHAR pathBuf[MAX_PATH];
	GetModuleFileName(NULL, pathBuf, MAX_PATH);
	std::wstring::size_type pos = std::wstring(pathBuf).find_last_of(L"\\");
	std::wstring wFullPath = std::wstring(pathBuf).substr(0, pos);

	wFullPath += L"\\BBCF_IM\\Palettes\\";
	wFullPath += getCharacterNameByIndexW(m_selectedCharIndex);
	wFullPath += L"\\";

	std::string filenameTemp(palNameBuf);
	std::wstring wFilename(filenameTemp.begin(), filenameTemp.end());
	wFullPath += wFilename;

	if (wFilename.find(IMPL_FILE_EXTENSION_W) == std::wstring::npos)
	{
		wFullPath += IMPL_FILE_EXTENSION_W;
		filenameTemp += IMPL_FILE_EXTENSION;
	}

	if (ShowOverwritePopup(&show_overwrite_popup, wFullPath.c_str(), filenameTemp.c_str()))
	{

		IMPL_data_t curPalData = g_interfaces.pPaletteManager->GetCurrentPalData(*m_selectedCharPalHandle);

		strncpy(curPalData.palInfo.creator, palCreatorBuf, IMPL_CREATOR_LENGTH);
		strncpy(curPalData.palInfo.palName, palNameBuf, IMPL_PALNAME_LENGTH);
		strncpy(curPalData.palInfo.desc, palDescBuf, IMPL_DESC_LENGTH);
		curPalData.palInfo.hasBloom = palBoolEffect;

		std::string messageText = FormatText(Messages.s_saved_successfully(), filenameTemp.c_str());

		if (g_interfaces.pPaletteManager->WritePaletteToFile(m_selectedCharIndex, &curPalData))
		{
			std::string fullPath(wFullPath.begin(), wFullPath.end());
			g_imGuiLogger->Log("[system] Custom palette '%s' successfully saved to:\n'%s'\n", filenameTemp.c_str(), fullPath.c_str());
			memcpy(message, messageText.c_str(), messageText.length() + 1);

			ReloadSavedPalette(palNameBuf);
		}
		else
		{
			g_imGuiLogger->Log("[error] Custom palette '%s' failed to be saved.\n", filenameTemp.c_str());
			std::string failureText = FormatText(Messages.s_save_failed(), filenameTemp.c_str());
			memcpy(message, failureText.c_str(), failureText.length() + 1);
		}
	}
}

void PaletteEditorWindow::ReloadSavedPalette(const char* palName)
{
	// The reload runs on a worker now, so the selection has to happen when it lands rather
	// than on the next line. Waiting here is what this change exists to avoid: saving a
	// palette mid-match would otherwise stall the render thread for the whole re-read.
	const std::string savedName(palName != nullptr ? palName : "");
	const CharIndex charIndex = m_selectedCharIndex;

	// quiet: this reload exists only to register the file just written, so it should not
	// reprint the whole collection into the overlay log.
	g_interfaces.pPaletteManager->ReloadAllPalettes([this, savedName, charIndex]() {
		// The user may have moved on while the reload ran; only take over the selection if
		// they are still on the character they saved for, and there is still a handle.
		if (m_selectedCharIndex != charIndex || m_selectedCharPalHandle == nullptr)
		{
			return;
		}

		m_selectedPalIndex = g_interfaces.pPaletteManager->FindCustomPalIndex(charIndex, savedName.c_str());

		if (m_selectedPalIndex < 0)
		{
			g_imGuiLogger->Log("[error] Saved custom palette couldn't be reloaded. Not found.\n");
			m_selectedPalIndex = 0;
		}

		g_interfaces.pPaletteManager->SwitchPalette(charIndex, *m_selectedCharPalHandle, m_selectedPalIndex);
		CopyPalFileToEditorArray(m_selectedFile, *m_selectedCharPalHandle);
	}, true);
}

bool PaletteEditorWindow::ShowOverwritePopup(bool* p_open, const wchar_t* wFullPath, const char* filename)
{
	bool isOverwriteAllowed = true;

	if (PathFileExists(wFullPath))
	{
		ImGui::OpenPopup("Overwrite?");
		*p_open = true;
	}

	if (ImGui::BeginPopupModal("Overwrite?", NULL, ImGuiWindowFlags_AlwaysAutoResize))
	{
ImGui::Text(Messages.Overwrite_confirmation_prompt(), filename);
		ImGui::Separator();

		if (ImGui::Button(Messages.OK(), ImVec2(120, 0)))
		{
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			*p_open = false;
			isOverwriteAllowed = true;
			return isOverwriteAllowed;
		}

		ImGui::SameLine();
		if (ImGui::Button(Messages.Cancel(), ImVec2(120, 0)))
		{
			ImGui::CloseCurrentPopup();
			*p_open = false;
		}

		ImGui::EndPopup();
		isOverwriteAllowed = false;
	}

	return isOverwriteAllowed;
}

void PaletteEditorWindow::CheckSelectedPalOutOfBound()
{
	if (m_selectedPalIndex != 0 && m_selectedPalIndex >= m_customPaletteVector[m_selectedCharIndex].size())
	{
		// Reset back to default
		m_selectedPalIndex = 0;
		g_interfaces.pPaletteManager->SwitchPalette(m_selectedCharIndex, *m_selectedCharPalHandle, m_selectedPalIndex);
		CopyPalFileToEditorArray(m_selectedFile, *m_selectedCharPalHandle);
	}
}

// The opponent's half of the in-match palette section: what they are wearing, plus reset and
// download.
//
// This used to be a single horizontal strip - "X | Download | Player 2 | <name>" - which was
// fine while the section was two full-width rows of names. Since the section became two
// half-width cells the strip no longer fits in one, and ImGui clips the overflow: the palette
// name, the one thing this half exists to tell you, ran off the right edge of a child with
// scrolling deliberately turned off, so online the opponent's palette simply stopped being
// visible. It is now the same cell as the local player's, so both halves read the same way.
//
// The preview comes from the live palette bytes rather than an index into our own collection,
// because the opponent's palette is whatever their mod sent us and may be a file we do not
// have. Passing index 0 is what makes PaletteThumbKey hash those bytes into the cache key, so
// the thumbnail follows their palette instead of sticking on the first one seen.
void PaletteEditorWindow::ShowOnlinePaletteResetButton(Player& playerHandle, uint16_t matchPlayerIndex, const char* btnText)
{
	CharPaletteHandle& charPalHandle = playerHandle.GetPalHandle();
	CharIndex charIndex = (CharIndex)playerHandle.GetData()->charIndex;

	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	ImGui::PushFont(NULL, ImGui::GetFontSize() * 0.85f);
	CenteredText(btnText);
	ImGui::PopFont();
	ImGui::PopStyleColor();
	ImGui::HoverTooltip(getCharacterNameByIndexA(charIndex).c_str());

	const IMPL_info_t& palInfo = g_interfaces.pPaletteManager->GetCurrentPalInfo(charPalHandle);
	const IMPL_data_t& palData = g_interfaces.pPaletteManager->GetCurrentPalData(charPalHandle);

	ImGui::BeginGroup();
	WrappedCenteredText(PaletteDisplayName(palInfo, charPalHandle).c_str());
	DrawPaletteSprite(charIndex, 0, palData.file0, kPaletteSpriteHeight);
	ImGui::EndGroup();
	ShowHoveredPaletteInfoToolTip(palInfo, charIndex, 0);

	// "Reset palette" read as something done to your own palette; this is the opponent's,
	// and all it does is stop showing the custom one they sent, for this match.
	// The cell can be narrow, and a button clips rather than wraps: take the longest
	// wording that fits. The tooltip carries the full explanation either way.
	auto fitLabel = [](std::initializer_list<const char*> wordings) {
		const float available = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().FramePadding.x * 2.0f;
		const char* chosen = nullptr;
		for (const char* wording : wordings)
		{
			chosen = wording;
			if (ImGui::CalcTextSize(chosen).x <= available)
				break;
		}
		return chosen;
	};
	const std::string resetLong = L("Show original colors");
	const std::string resetMid = L("Original colors");
	const std::string resetShort = L("Original");
	const std::string resetTip = L("Stop showing the custom palette this player sent you, and show their character in the game color they picked instead. Only on your screen, and only for this match. To never load other players' palettes, turn off \"Load other players' custom palettes\" on the Online page.");
	if (!m_menuLook)
	{
		char resetButtonId[80];
		sprintf_s(resetButtonId, "%s##reset%s", fitLabel({ resetLong.c_str(), resetMid.c_str(), resetShort.c_str() }), btnText);
		if (ImGui::Button(resetButtonId, ImVec2(-1.0f, 0.0f)))
		{
			g_interfaces.pPaletteManager->RestoreOrigPal(charPalHandle);
		}
		ImGui::HoverTooltip(L("Stop showing the custom palette this player sent you, and show their character in the game color they picked instead. Only on your screen, and only for this match. To never load other players' palettes, turn off \"Load other players' custom palettes\" on the Online page.").c_str());
	}

	// What they sent, and who they are, for the block buttons below. This cell only exists
	// online, so neither ever shows in training.
	OnlinePaletteManager::ReceivedPaletteView received;
	const bool havePalette = g_interfaces.pOnlinePaletteManager->GetReceivedPalette(matchPlayerIndex, received) &&
		received.data != nullptr;
	// Someone on a stock colour sends it too; that is the game's palette, not theirs to block.
	const bool customPalette = havePalette && received.data->palInfo.palName[0] &&
		_stricmp(received.data->palInfo.palName, "Default") != 0;
	uint64_t steamId = 0;
	std::string steamName;
	const bool knownPlayer = g_interfaces.pOnlinePaletteManager->GetMatchPlayerIdentity(matchPlayerIndex, &steamId, &steamName);
	if (havePalette && received.withheld)
		ImGui::TextDisabledWrapped("%s", L("Their palette is blocked, so you see their original colors.").c_str());

	const OnlinePaletteManager::PaletteDownloadPermission downloadPermission =
		received.withheld ? OnlinePaletteManager::PaletteDownloadPermission::Denied
		: g_interfaces.pOnlinePaletteManager->GetDownloadPermission(matchPlayerIndex);
	const std::string downloadShort = L("Download");
	char downloadButtonId[80];
	sprintf_s(downloadButtonId, "%s##download%s", fitLabel({ Messages.Download_palette(), downloadShort.c_str() }), btnText);

	const std::string downloadBlockedTip = received.withheld ? L("You blocked this palette or player.")
		: downloadPermission == OnlinePaletteManager::PaletteDownloadPermission::Denied
		? std::string(Messages.Palette_download_denied_tooltip())
		: std::string(Messages.Palette_download_unsupported_tooltip());
	if (m_menuLook)
	{
		// Drawn below with the other two icons.
	}
	else if (downloadPermission == OnlinePaletteManager::PaletteDownloadPermission::Granted)
	{
		if (ImGui::Button(downloadButtonId, ImVec2(-1.0f, 0.0f)))
		{
			DownloadOnlinePalette(playerHandle, matchPlayerIndex);
		}
	}
	else
	{
		// Greyed out but not item-disabled, so the explanatory tooltip still shows.
		ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.5f);
		ImGui::Button(downloadButtonId, ImVec2(-1.0f, 0.0f));
		ImGui::PopStyleVar();
		ImGui::HoverTooltip(received.withheld ? L("You blocked this palette or player.").c_str()
			: downloadPermission == OnlinePaletteManager::PaletteDownloadPermission::Denied
			? Messages.Palette_download_denied_tooltip()
			: Messages.Palette_download_unsupported_tooltip());
	}

	// One "Block" button, for what there is to block: this palette, and this player.
	const bool paletteBlocked = havePalette && PaletteBlockList::IsPaletteBlocked(received.hash);
	const bool playerBlocked = knownPlayer && PaletteBlockList::IsUserBlocked(steamId);
	char blockButtonId[64];
	sprintf_s(blockButtonId, "%s##block%s", L("Block").c_str(), btnText);
	char blockMenuId[64];
	sprintf_s(blockMenuId, "##blockmenu%s", btnText);

	const std::string blockTip = L("Never see this player's palettes, or this palette, again. Undo it any time from Palettes > Blocked palettes.");
	if (m_menuLook)
	{
		// The three things you can do about their palette, as one centred row of icons.
		const float em = LabUi::Em();
		const float side = ImGui::GetFrameHeight();
		const float gap = 6.0f * em;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, (ImGui::GetContentRegionAvail().x - side * 3.0f - gap * 2.0f) * 0.5f));
		char id[64];
		sprintf_s(id, "##reset_icon%s", btnText);
		if (LabUi::IconButton(id, LabUi::Icon_Eye, side, LabUi::Soft(), resetTip.c_str()))
			g_interfaces.pPaletteManager->RestoreOrigPal(charPalHandle);
		ImGui::SameLine(0.0f, gap);
		const bool canDownload = downloadPermission == OnlinePaletteManager::PaletteDownloadPermission::Granted;
		sprintf_s(id, "##download_icon%s", btnText);
		if (LabUi::IconButton(id, LabUi::Icon_Download, side, LabUi::Soft(),
				canDownload ? Messages.Download_palette() : downloadBlockedTip.c_str(), true, !canDownload))
			DownloadOnlinePalette(playerHandle, matchPlayerIndex);
		ImGui::SameLine(0.0f, gap);
		sprintf_s(id, "##block_icon%s", btnText);
		if (LabUi::IconButton(id, LabUi::Icon_Block, side, LabUi::Bad(), blockTip.c_str()))
			ImGui::OpenPopup(blockMenuId);
	}
	else
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.09f, 0.10f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.17f, 0.08f, 0.08f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.24f, 0.08f, 0.08f, 1.0f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.34f, 0.34f, 1.0f));
		if (ImGui::Button(blockButtonId, ImVec2(-1.0f, 0.0f)))
			ImGui::OpenPopup(blockMenuId);
		ImGui::PopStyleColor(4);
		ImGui::HoverTooltip(blockTip.c_str());
	}

	// The mod's current look: a heading, then the player and the palette as two rows with
	// icons - the red block mark, or the eye to show them again.
	LabUi::Scope blockLook;
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * LabUi::Em(), 8.0f * LabUi::Em()));
	const bool blockMenuOpen = ImGui::BeginPopup(blockMenuId);
	ImGui::PopStyleVar();
	if (blockMenuOpen)
	{
		ImGui::TextDisabled("%s", L("Their palettes").c_str());
		const std::string userName = steamName.empty() ? L("this player") : steamName;
		const std::string userItem = FormatText((playerBlocked ? L("Unblock user (%s)") : L("Block user (%s)")).c_str(), userName.c_str());
		if (MenuRow("##block_user", playerBlocked ? LabUi::Icon_Eye : LabUi::Icon_Person,
				playerBlocked ? LabUi::Soft() : LabUi::Bad(), userItem.c_str(), knownPlayer))
		{
			ImGui::CloseCurrentPopup();
			if (playerBlocked)
			{
				PaletteBlockList::UnblockUser(steamId);
			}
			else
			{
				PaletteBlockList::BlockUser(steamId, steamName);
				g_notificationBar->AddNotification(FormatText(L("Blocked palettes from %s. Unblock them any time from Palettes > Blocked palettes.").c_str(),
					steamName.c_str()).c_str());
			}
		}
		ImGui::HoverTooltipEvenDisabled(playerBlocked ? FormatText(L("Show %s's palettes again.").c_str(), userName.c_str()).c_str()
			: knownPlayer ? FormatText(L("Never show a custom palette from %s again, whatever they use.").c_str(), userName.c_str()).c_str()
			: L("They are not using the Improvement Mod, so they cannot send palettes.").c_str());

		const std::string paletteName = havePalette && received.data->palInfo.palName[0]
			? std::string(received.data->palInfo.palName, strnlen(received.data->palInfo.palName, IMPL_PALNAME_LENGTH))
			: L("no custom palette");
		const std::string paletteItem = FormatText((paletteBlocked ? L("Unblock palette (%s)") : L("Block palette (%s)")).c_str(), paletteName.c_str());
		if (MenuRow("##block_palette", paletteBlocked ? LabUi::Icon_Eye : LabUi::Icon_Block,
				paletteBlocked ? LabUi::Soft() : LabUi::Bad(), paletteItem.c_str(), customPalette || paletteBlocked))
		{
			ImGui::CloseCurrentPopup();
			if (paletteBlocked)
			{
				PaletteBlockList::UnblockPalette(received.hash);
			}
			else
			{
				PaletteBlockList::BlockPalette(*received.data, charIndex, steamId, steamName);
				g_notificationBar->AddNotification(FormatText(L("Blocked the palette '%s'. Unblock it any time from Palettes > Blocked palettes.").c_str(),
					paletteName.c_str()).c_str());
			}
		}
		ImGui::HoverTooltipEvenDisabled(paletteBlocked ? L("Show this palette again.").c_str()
			: customPalette ? L("Never show this palette again, from anyone. You keep a small picture of it so you can recognise it in the block list; the palette itself is not saved.").c_str()
			: L("They are not using a custom palette.").c_str());
		ImGui::EndPopup();
	}
}

void PaletteEditorWindow::DownloadOnlinePalette(Player& playerHandle, uint16_t matchPlayerIndex)
{
	if (!g_interfaces.pOnlinePaletteManager->CanDownloadPalette(matchPlayerIndex))
		return;

	CharIndex charIndex = (CharIndex)playerHandle.GetData()->charIndex;
	IMPL_data_t curPalData = g_interfaces.pPaletteManager->GetCurrentPalData(playerHandle.GetPalHandle());
	std::string savedPalName;

	if (g_interfaces.pPaletteManager->WriteDownloadedPaletteToFile(charIndex, &curPalData, &savedPalName))
	{
		g_imGuiLogger->Log("[system] Downloaded palette '%s%s' for %s.\n",
			savedPalName.c_str(),
			IMPL_FILE_EXTENSION,
			getCharacterNameByIndexA(charIndex).c_str());

		g_interfaces.pPaletteManager->ReloadAllPalettes(std::function<void()>(), true);
	}
	else
	{
		g_imGuiLogger->Log("[error] Failed to download opponent palette.\n");
	}
}

void PaletteEditorWindow::ShowPaletteSelectButton(Player& playerHandle, const char* btnText, const char* popupID)
{
	CharPaletteHandle& charPalHandle = playerHandle.GetPalHandle();
	int selected_pal_index = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(charPalHandle);
	CharIndex charIndex = (CharIndex)playerHandle.GetData()->charIndex;

	if (charIndex >= getCharactersCount() || m_customPaletteVector[charIndex].size() <= selected_pal_index)
	{
		ImGui::TextUnformatted(Messages.Out_of_bounds());
		return;
	}

	const IMPL_info_t& palInfo = m_customPaletteVector[charIndex][selected_pal_index].palInfo;

	// Which player this is, then what they are wearing, then a picture of it. The name on
	// its own never told you what a palette actually looked like, which is the one thing
	// you want to know when picking one.
	//
	// The player label is small and grey on purpose: it is a heading, and it should not
	// compete with the thing it is labelling.
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	ImGui::PushFont(NULL, ImGui::GetFontSize() * 0.85f);
	CenteredText(btnText);
	ImGui::PopFont();
	ImGui::PopStyleColor();
	ImGui::HoverTooltip(getCharacterNameByIndexA(playerHandle.GetData()->charIndex).c_str());

	// Name and sprite share one hover region, so the palette's details come up wherever on
	// the cell you happen to point at rather than only over the line of text.
	ImGui::BeginGroup();
	WrappedCenteredText(PaletteDisplayName(palInfo, charPalHandle).c_str());
	DrawPaletteSprite(charIndex, selected_pal_index,
		PaletteDataForPreview(charPalHandle, charIndex, selected_pal_index), kPaletteSpriteHeight);
	ImGui::EndGroup();
	ShowHoveredPaletteInfoToolTip(palInfo, charIndex, selected_pal_index);

	if (m_menuLook)
	{
		const std::string change = L("Change") + std::string("##assign");
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(LabUi::Accent()));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(LabUi::Accent(0.85f)));
		if (ImGui::Button(change.c_str(), ImVec2(-1.0f, 0.0f)))
		{
			ImGui::OpenPopup(popupID);
		}
		ImGui::PopStyleColor(2);
		LabUi::ItemTip(L("Pick a palette. Hover one to preview it in the match; close the list without picking to go back.").c_str());
	}
	else if (ImGui::Button(Messages.Assign_Palette(), ImVec2(-1.0f, 0.0f)))
	{
		ImGui::OpenPopup(popupID);
	}

	ShowPaletteSelectPopup(charPalHandle, charIndex, popupID);
}

void PaletteEditorWindow::ShowPaletteSelectPopup(CharPaletteHandle& charPalHandle, CharIndex charIndex, const char* popupID)
{
	static int hoveredPalIndex = 0;
	bool pressed = false;
	int onlinePalsStartIndex = g_interfaces.pPaletteManager->GetOnlinePalsStartIndex(charIndex);

	// The mod's current look (2026-12-16): a header with a search, the palettes as tiles.
	LabUi::Scope look;
	const float em = LabUi::Em();

	// A context menu, as before - it closes when you click away and it does not block the
	// rest of the UI. BeginPopup would force AlwaysAutoResize, which is what stops a popup
	// from being resizable, so this goes through BeginPopupEx and sets the flags itself.
	// The size is seeded on open from the remembered one and read back every frame, since
	// popups are also NoSavedSettings and ImGui will not store it for us.
	const ImGuiID popupIDHash = ImGui::GetCurrentWindow()->GetID(popupID);

	ImGui::SetNextWindowSize(ImVec2(g_pickerWidth, g_pickerHeight), ImGuiCond_Appearing);
	ImGui::SetNextWindowSizeConstraints(ImVec2(260.0f * em, 220.0f * em), ImVec2(FLT_MAX, FLT_MAX));

	ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	bg.w = (std::max)(bg.w, 0.97f);
	ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 10.0f * em));
	const bool open = ImGui::BeginPopupEx(popupIDHash, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
	if (open)
	{
		const ImVec2 pickerSize = ImGui::GetWindowSize();
		if (pickerSize.x != g_pickerWidth || pickerSize.y != g_pickerHeight)
		{
			g_pickerWidth = pickerSize.x;
			g_pickerHeight = pickerSize.y;
			ImGui::MarkIniSettingsDirty();
		}

		const auto& palettes = m_customPaletteVector[charIndex];

		// Header: whose palettes, how many, and a search for when there are a lot of them.
		static char filter[64] = "";
		if (ImGui::IsWindowAppearing())
			filter[0] = 0;
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(getCharacterNameByIndexA(charIndex).c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		// The list holds the "Default" entry (index 0) as well as the files.
		const int fileCount = (std::max)(0, (int)palettes.size() - 1);
		ImGui::TextDisabled("%s", (fileCount == 1 ? L("1 palette") : FormatText(L("%d palettes").c_str(), fileCount)).c_str());
		const float searchW = (std::min)(220.0f * em, (std::max)(100.0f * em, ImGui::GetContentRegionAvail().x * 0.45f));
		LabUi::SameLineRight(searchW);
		ImGui::SetNextItemWidth(searchW);
		ImGui::InputTextWithHint("##palette_pick_search", L("Search...").c_str(), filter, sizeof(filter));
		LabUi::Hint(L("Hover one to preview it in the match; click to keep it.").c_str());
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		// A grid rather than a list of names: the whole point is being able to tell the
		// palettes apart at a glance, which a column of text cannot do. The column count
		// follows the window, so resizing it reflows rather than clipping.
		const float pad = 4.0f * em;
		const float spriteHeight = kPalettePickSpriteHeight * em;
		const float labelHeight = ImGui::GetTextLineHeight() * 2.0f + 4.0f * em;
		const float cellHeight = pad + spriteHeight + labelHeight;
		const float spacing = 6.0f * em;

		ImGui::BeginChild("##palette_grid", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

		const float avail = ImGui::GetContentRegionAvail().x;
		int columns = (int)((avail + spacing) / (kPalettePickCellWidth * em + spacing));
		if (columns < 1)
			columns = 1;

		// Widen the cells to use the whole row rather than leaving a ragged strip on the
		// right; the sprite inside keeps its aspect ratio either way.
		const float cellWidth = (avail - spacing * (columns - 1)) / columns;

		int drawn = 0;
		const auto beginCell = [&]()
		{
			if (drawn % columns != 0)
				ImGui::SameLine(0.0f, spacing);
			drawn++;
		};
		const auto matches = [&](const char* name) {
			if (!filter[0])
				return true;
			std::string a = name, b = filter;
			std::transform(a.begin(), a.end(), a.begin(), ::tolower);
			std::transform(b.begin(), b.end(), b.begin(), ::tolower);
			return a.find(b) != std::string::npos;
		};

		// Random first, as a tile with no sprite - there is nothing to show, because what
		// it lands on is not decided until it is pressed.
		if (!filter[0])
		{
			beginCell();
			ImGui::PushID("random");
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##cell", ImVec2(cellWidth, cellHeight)) && palettes.size() > 1)
			{
				const int current = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(charPalHandle);
				int next = current;
				while (current == next)
					next = rand() % palettes.size();

				pressed = true;
				ApplyPaletteSelection(charPalHandle, charIndex, next);
			}
			const bool hovered = ImGui::IsItemHovered();

			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(origin, ImVec2(origin.x + cellWidth, origin.y + cellHeight),
				hovered ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
			const ImVec2 centre(origin.x + cellWidth * 0.5f, origin.y + pad + spriteHeight * 0.55f);
			draw->AddCircleFilled(centre, 26.0f * em, LabUi::Field(), 32);
			LabUi::DrawIcon(draw, LabUi::Icon_Question, centre, 30.0f * em, hovered ? LabUi::Text() : LabUi::Soft());

			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(hovered ? LabUi::Text() : LabUi::Soft()));
			DrawWrappedCellLabel(Messages.Pick_Random(), ImVec2(origin.x, origin.y + pad), cellWidth,
				spriteHeight + 2.0f * em, labelHeight);
			ImGui::PopStyleColor();

			if (hovered)
				ImGui::SetTooltip("%s", Messages.Random_selection());
			ImGui::PopID();
		}

		const int current = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(charPalHandle);
		for (int i = 0; i < (int)palettes.size(); i++)
		{
			const IMPL_info_t& palInfo = palettes[i].palInfo;
			const std::string displayName = PaletteDisplayName(palInfo, charPalHandle);
			if (!matches(displayName.c_str()))
				continue;

			beginCell();
			ImGui::PushID(i);
			ImGui::BeginGroup();

			const ImVec2 origin = ImGui::GetCursorScreenPos();
			const ImVec2 cellMax(origin.x + cellWidth, origin.y + cellHeight);
			const bool selected = i == current;

			if (ImGui::InvisibleButton("##cell", ImVec2(cellWidth, cellHeight)))
			{
				pressed = true;
				ApplyPaletteSelection(charPalHandle, charIndex, i);
			}
			const bool hovered = ImGui::IsItemHovered();
			if (hovered)
				hoveredPalIndex = i;

			if (ImGui::IsRectVisible(origin, cellMax))
			{
				ImDrawList* draw = ImGui::GetWindowDrawList();
				draw->AddRectFilled(origin, cellMax,
					selected ? LabUi::Accent(0.30f) : hovered ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
				if (selected)
					draw->AddRect(origin, cellMax, LabUi::Accent(), 6.0f * em, 0, 1.5f * em);

				DrawPaletteSpriteAt(charIndex, i, PaletteDataForPreview(charPalHandle, charIndex, i),
					ImVec2(origin.x + pad, origin.y + pad), cellWidth - pad * 2.0f, spriteHeight);

				// Downloaded palettes: marked, in the colour the list always used for them.
				if (i >= onlinePalsStartIndex)
					PillAt(draw, ImVec2(origin.x + 5.0f * em, origin.y + 5.0f * em), L("Online").c_str(),
						ImGui::ColorConvertFloat4ToU32(COLOR_ONLINE));

				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(selected || hovered ? LabUi::Text() : LabUi::Soft()));
				DrawWrappedCellLabel(displayName.c_str(), ImVec2(origin.x, origin.y + pad), cellWidth,
					spriteHeight + 2.0f * em, labelHeight);
				ImGui::PopStyleColor();
			}

			ImGui::EndGroup();

			// The same tooltip the list has always shown: creator, description, bloom,
			// and whether it came from another player.
			ShowHoveredPaletteInfoToolTip(palInfo, charIndex, i);

			ImGui::PopID();
		}
		if (drawn == 0)
			LabUi::Hint(L("No palettes match the search.").c_str());

		ImGui::EndChild();
		ImGui::EndPopup();
	}

	HandleHoveredPaletteSelection(&charPalHandle, charIndex, hoveredPalIndex, popupID, pressed);
}

// Everything that has to happen when a palette is chosen, wherever it was chosen from.
void PaletteEditorWindow::ApplyPaletteSelection(CharPaletteHandle& charPalHandle,
	CharIndex charIndex, int palIndex)
{
	g_interfaces.pPaletteManager->SwitchPalette(charIndex, charPalHandle, palIndex);

	// Keep the editor's own arrays in step if this is the character it has open.
	if (&charPalHandle == m_selectedCharPalHandle)
	{
		m_selectedPalIndex = palIndex;
		CopyPalFileToEditorArray(m_selectedFile, charPalHandle);
		DisableHighlightModes();
		CopyImplDataToEditorFields(charPalHandle);
	}

	if (g_interfaces.pRoomManager->IsRoomFunctional())
	{
		g_interfaces.pOnlinePaletteManager->SendPalettePackets();
	}
}

void PaletteEditorWindow::ShowHoveredPaletteInfoToolTip(const IMPL_info_t& palInfo, CharIndex charIndex, int palIndex)
{
	if (!ImGui::IsItemHovered())
	{
		return;
	}

	const char* creatorText = palInfo.creator;
	const char* descText = palInfo.desc;
	const int creatorLen = strnlen(creatorText, IMPL_CREATOR_LENGTH);
	const int descLen = strnlen(descText, IMPL_DESC_LENGTH);
	bool isOnlinePal = palIndex >= g_interfaces.pPaletteManager->GetOnlinePalsStartIndex(charIndex);
	bool hasBloom = palInfo.hasBloom;

	if (creatorLen || descLen || isOnlinePal || hasBloom)
	{
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(300.0f);

		if (isOnlinePal)
			ImGui::TextColored(COLOR_ONLINE, Messages.ONLINE_PALETTE());

		if (creatorLen)
			ImGui::Text(Messages.Creator_s(), creatorText);

		if (descLen)
			ImGui::Text(Messages.Description_s(), descText);

		if (hasBloom)
			ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), Messages.Has_bloom_effect());

		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

void PaletteEditorWindow::HandleHoveredPaletteSelection(CharPaletteHandle* charPalHandle, CharIndex charIndex, int palIndex, const char* popupID, bool pressed)
{
	static CharPaletteHandle* prevCharHndl = 0;
	static int prevPalIndex = 0;
	static int origPalIndex = 0;
	static bool paletteSwitched = false;
	static char popupIDbkp[32];
	const char* palFileAddr = 0;

	if (pressed)
	{
		paletteSwitched = false;
	}
	else if (!ImGui::IsPopupOpen(popupID) && strcmp(popupIDbkp, popupID) == 0 &&
		paletteSwitched && prevCharHndl == charPalHandle && !pressed)
	{
		palFileAddr = g_interfaces.pPaletteManager->GetCustomPalFile(charIndex, origPalIndex, PaletteFile_Character, *charPalHandle);
		g_interfaces.pPaletteManager->ReplacePaletteFile(palFileAddr, PaletteFile_Character, *charPalHandle);
		paletteSwitched = false;
	}
	else if (ImGui::IsPopupOpen(popupID) && prevPalIndex != palIndex)
	{
		if (!paletteSwitched)
		{
			origPalIndex = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(*charPalHandle);
		}

		palFileAddr = g_interfaces.pPaletteManager->GetCustomPalFile(charIndex, palIndex, PaletteFile_Character, *charPalHandle);
		g_interfaces.pPaletteManager->ReplacePaletteFile(palFileAddr, PaletteFile_Character, *charPalHandle);
		prevPalIndex = palIndex;
		prevCharHndl = charPalHandle;
		paletteSwitched = true;
		strncpy_s(popupIDbkp, popupID, _TRUNCATE);
	}
}

void PaletteEditorWindow::ShowPaletteRandomizerButton(const char* btnID, Player& playerHandle)
{
	int charIndex = playerHandle.GetData()->charIndex;
	char buf[32];
	sprintf_s(buf, " ? ##%s", btnID);

	if (ImGui::Button(buf) && m_customPaletteVector[charIndex].size() > 1)
	{
		CharPaletteHandle& charPalHandle = playerHandle.GetPalHandle();
		int curPalIndex = g_interfaces.pPaletteManager->GetCurrentCustomPalIndex(charPalHandle);
		int newPalIndex = curPalIndex;

		while (curPalIndex == newPalIndex)
		{
			newPalIndex = rand() % m_customPaletteVector[charIndex].size();
		}

		g_interfaces.pPaletteManager->SwitchPalette((CharIndex)charIndex, charPalHandle, newPalIndex);

		if (g_interfaces.pRoomManager->IsRoomFunctional())
		{
			g_interfaces.pOnlinePaletteManager->SendPalettePackets();
		}
	}

	ImGui::HoverTooltip(Messages.Random_selection());
}

void PaletteEditorWindow::CopyToEditorArray(const char* pSrc)
{
	ClearUndoHistory();
	memcpy(m_paletteEditorArray, pSrc, IMPL_PALETTE_DATALEN);
}

void PaletteEditorWindow::CopyPalFileToEditorArray(PaletteFile palFile, CharPaletteHandle& charPalHandle)
{
	const char* fileAddr = g_interfaces.pPaletteManager->GetCurPalFileAddr(palFile, charPalHandle);
	if (fileAddr == nullptr)
	{
		LOG(1, "PaletteEditorWindow::CopyPalFileToEditorArray skipped because palette file %d is not readable\n", (int)palFile);
		return;
	}
	CopyToEditorArray(fileAddr);
}

void PaletteEditorWindow::UpdateHighlightArray(int selectedBoxIndex)
{
	static int previousSelectedBoxIndex = 0;

	if (previousSelectedBoxIndex == selectedBoxIndex)
		return;

	// Set previously pressed box back to black
	((int*)m_highlightArray)[previousSelectedBoxIndex] = COLOR_BLACK;

	// Set currently pressed box to white
	((int*)m_highlightArray)[selectedBoxIndex] = COLOR_WHITE;

	g_interfaces.pPaletteManager->ReplacePaletteFile(m_highlightArray, m_selectedFile, *m_selectedCharPalHandle);

	previousSelectedBoxIndex = selectedBoxIndex;
}

void PaletteEditorWindow::CopyImplDataToEditorFields(CharPaletteHandle& charPalHandle)
{
	const IMPL_info_t& palInfo = g_interfaces.pPaletteManager->GetCurrentPalInfo(charPalHandle);

	std::string newPalName = strncmp(palInfo.palName, "Default", IMPL_PALNAME_LENGTH) == 0
		? ""
		: palInfo.palName;

	strncpy(palNameBuf, newPalName.c_str(), IMPL_PALNAME_LENGTH);
	strncpy(palDescBuf, palInfo.desc, IMPL_DESC_LENGTH);
	strncpy(palCreatorBuf, palInfo.creator, IMPL_CREATOR_LENGTH);
	palBoolEffect = palInfo.hasBloom;
}

void PaletteEditorWindow::ShowGradientPopup()
{
	if (ImGui::BeginPopup("gradient"))
	{
		ImGui::TextUnformatted(Messages.Gradient_generator());

		static int idx1 = 1;
		static int idx2 = 2;
		int minVal_idx2 = idx1 + 1;

		if (idx2 <= idx1)
		{
			idx2 = minVal_idx2;
		}

		ImGui::SliderInt(Messages.Start_index(), &idx1, 1, NUMBER_OF_COLOR_BOXES - 1);
		ImGui::SliderInt(Messages.End_index(), &idx2, minVal_idx2, NUMBER_OF_COLOR_BOXES);

		static int color1 = 0xFFFFFFFF;
		static int color2 = 0xFFFFFFFF;
		int alpha_flag = m_colorEditFlags & ImGuiColorEditFlags_NoAlpha;

		ImGui::ColorEdit4On32Bit(Messages.Start_color(), NULL, (unsigned char*)&color1, alpha_flag);
		ImGui::ColorEdit4On32Bit(Messages.End_color(), NULL, (unsigned char*)&color2, alpha_flag);

		if (ImGui::Button(Messages.Swap_colors()))
		{
			int temp = color2;
			color2 = color1;
			color1 = temp;
		}

		if (ImGui::Button(Messages.Generate_gradient()))
		{
			DisableHighlightModes();
			GenerateGradient(idx1, idx2, color1, color2);
		}

		ImGui::EndPopup();
	}
}

void PaletteEditorWindow::GenerateGradient(int idx1, int idx2, int color1, int color2)
{
	idx1 -= 1;
	idx2 -= 1;



	int steps = idx2 - idx1;
	if (steps < 1)
	{
		return;
	}

	size_t size = steps + 1;
	GradientChange change;
	change.start = idx1;
	change.oldColors.resize(size + 1);
	change.newColors.resize(size);
	memcpy(change.oldColors.data(), m_paletteEditorArray + idx1, size * sizeof(Color));

	float frac = 1.0 / (float)(idx2 - idx1);

	unsigned char a1 = (color1 & 0xFF000000) >> 24;
	unsigned char a2 = (color2 & 0xFF000000) >> 24;
	unsigned char r1 = (color1 & 0xFF0000) >> 16;
	unsigned char r2 = (color2 & 0xFF0000) >> 16;
	unsigned char g1 = (color1 & 0xFF00) >> 8;
	unsigned char g2 = (color2 & 0xFF00) >> 8;
	unsigned char b1 = color1 & 0xFF;
	unsigned char b2 = color2 & 0xFF;

	((int*)m_paletteEditorArray)[idx1] = color1;

	for (int i = 1; i <= steps; i++)
	{
		int a = ((int)((a2 - a1) * i * frac + a1) & 0xFF) << 24;
		int r = ((int)((r2 - r1) * i * frac + r1) & 0xFF) << 16;
		int g = ((int)((g2 - g1) * i * frac + g1) & 0xFF) << 8;
		int b = (int)((b2 - b1) * i * frac + b1) & 0xFF;
		int color = r | g | b;

		((int*)m_paletteEditorArray)[idx1 + i] = color ^ ((int*)m_paletteEditorArray)[idx1 + i] & a;
	}

	memcpy(change.newColors.data(), m_paletteEditorArray + idx1, size * sizeof(Color));
	RecordGradientChange(change);

	g_interfaces.pPaletteManager->ReplacePaletteFile(m_paletteEditorArray, m_selectedFile, *m_selectedCharPalHandle);
}
