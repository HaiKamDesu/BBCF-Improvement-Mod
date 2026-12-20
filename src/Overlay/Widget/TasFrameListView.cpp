#include "TasFrameListView.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/TasDocument.h"
#include "Overlay/imgui_utils.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

// Already-played rows keep their meaning but drop back, so "where am I" is legible at a
// glance without having to find the playhead line first.
constexpr float kPlayedDim = 0.45f;

const char* kFramePayload = "TAS_FRAME_BLOCK";

// Rows a little taller than a text line: they are click and drag targets, and the arrow
// glyph needs room to read.
float RowHeight() {
    return ImGui::GetTextLineHeight() + 6.0f * LabUi::Em();
}

} // namespace

float TasFrameListView::DrawInput(ImDrawList* draw, const ImVec2& pos, float height, uint16_t packed,
    float alpha, bool withDigit) {
    const float em = LabUi::Em();
    int direction = packed & 0x0F;
    if (direction < 1 || direction > 9) {
        direction = 5;
    }
    // A/B/C/D occupy 0xF0 and AP (taunt) occupies 0x100: what you scan a combo for.
    const bool hasButton = (packed & 0x1F0) != 0;

    // The arrow, in a small square: the numpad digit as the direction it means.
    const float box = (std::min)(height, ImGui::GetTextLineHeight() + 2.0f * em);
    const ImVec2 boxMin(pos.x, pos.y + (height - box) * 0.5f);
    const ImVec2 centre(boxMin.x + box * 0.5f, boxMin.y + box * 0.5f);
    if (direction == 5) {
        draw->AddCircleFilled(centre, 1.8f * em, LabUi::Faint(alpha), 10);
    } else {
        draw->AddRectFilled(boxMin, ImVec2(boxMin.x + box, boxMin.y + box), LabUi::Field(alpha), 3.0f * em);
        const int column = (direction - 1) % 3;   // 0 back, 1 middle, 2 forward
        const int row = (direction - 1) / 3;      // 0 down, 1 middle, 2 up
        float dx = static_cast<float>(column - 1);
        float dy = static_cast<float>(1 - row);
        const float length = std::sqrt(dx * dx + dy * dy);
        dx /= length;
        dy /= length;
        const float reach = box * 0.32f;
        const ImVec2 tail(centre.x - dx * reach, centre.y - dy * reach);
        const ImVec2 tip(centre.x + dx * reach, centre.y + dy * reach);
        const ImU32 colour = LabUi::Text(alpha);
        draw->AddLine(tail, tip, colour, 1.6f * em);
        // The head: two short strokes back from the tip, 45 degrees either side.
        const float head = box * 0.24f;
        const float c = 0.7071f;
        const ImVec2 left(tip.x - head * (dx * c - dy * c), tip.y - head * (dy * c + dx * c));
        const ImVec2 right(tip.x - head * (dx * c + dy * c), tip.y - head * (dy * c - dx * c));
        draw->AddLine(tip, left, colour, 1.6f * em);
        draw->AddLine(tip, right, colour, 1.6f * em);
    }

    float x = boxMin.x + box + 4.0f * em;
    const float textY = pos.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
    const std::string text = TasManager::FormatInput(static_cast<uint16_t>((packed & ~0x0F) | direction));
    if (withDigit) {
        const char digit[2] = { text[0], '\0' };
        draw->AddText(ImVec2(x, textY), direction == 5 && !hasButton ? LabUi::Faint(alpha) : LabUi::Soft(alpha), digit);
        x += ImGui::CalcTextSize(digit).x + 1.0f * em;
    }
    if (hasButton) {
        const char* buttons = text.c_str() + 1;
        draw->AddText(ImVec2(x, textY), LabUi::Gold(alpha), buttons);
        x += ImGui::CalcTextSize(buttons).x;
    }
    return x - pos.x;
}

void TasFrameListView::ClearSelection() {
    m_selection.clear();
    m_hasSelectionAnchor = false;
}

bool TasFrameListView::SelectionBlock(size_t index, size_t& outStart, size_t& outCount) const {
    outStart = index;
    outCount = 1;
    if (m_selection.size() < 2 || m_selection.find(index) == m_selection.end()) {
        return false;
    }

    const size_t first = *m_selection.begin();
    const size_t last = *m_selection.rbegin();
    if (last - first + 1 != m_selection.size()) {
        // A broken-up selection has no single place to land, so only the row under the
        // cursor travels.
        return false;
    }

    outStart = first;
    outCount = m_selection.size();
    return true;
}

void TasFrameListView::HandleSelectionClick(size_t index, bool ctrlHeld, bool shiftHeld) {
    if (shiftHeld && m_hasSelectionAnchor) {
        const size_t from = (std::min)(m_selectionAnchor, index);
        const size_t to = (std::max)(m_selectionAnchor, index);
        m_selection.clear();
        for (size_t i = from; i <= to; ++i) {
            m_selection.insert(i);
        }
        return;
    }

    if (ctrlHeld) {
        if (m_selection.find(index) != m_selection.end()) {
            m_selection.erase(index);
        } else {
            m_selection.insert(index);
        }
        m_selectionAnchor = index;
        m_hasSelectionAnchor = true;
        return;
    }

    m_selection.clear();
    m_selection.insert(index);
    m_selectionAnchor = index;
    m_hasSelectionAnchor = true;
}

void TasFrameListView::CommitCellEdit(ITasDocument& doc) {
    if (m_editingRow < 0) {
        return;
    }

    std::vector<uint16_t> parsed;
    const char* text = m_editBuffer[0] ? m_editBuffer : "5";
    if (TasManager::TryParseCommand(text, &parsed) && parsed.size() == 1) {
        TasFrameInput frame = doc.GetFrame(static_cast<size_t>(m_editingRow));
        if (m_editingPlayer == 0) {
            frame.p1 = parsed[0];
        } else {
            frame.p2 = parsed[0];
        }
        doc.SetFrame(static_cast<size_t>(m_editingRow), frame);
    }

    m_editingRow = -1;
}

namespace {
std::vector<TasFrameInput> g_clipboard;
std::string g_clipboardSource;
}

size_t TasFrameListView::ClipboardFrames() { return g_clipboard.size(); }
const std::string& TasFrameListView::ClipboardSource() { return g_clipboardSource; }

void TasFrameListView::Copy(const ITasDocument& doc) {
    // The selection, or the whole recording when nothing is selected.
    std::vector<TasFrameInput> frames;
    if (m_selection.empty()) {
        for (size_t i = 0; i < doc.FrameCount(); ++i) frames.push_back(doc.GetFrame(i));
    } else {
        for (size_t i : m_selection) if (i < doc.FrameCount()) frames.push_back(doc.GetFrame(i));
    }
    if (frames.empty()) return;
    g_clipboard = frames;
    g_clipboardSource = doc.ClipboardSourceName();
}

void TasFrameListView::Paste(ITasDocument& doc) {
    if (g_clipboard.empty()) return;
    // After the selection (its last frame), else at the end.
    const size_t at = m_selection.empty() ? doc.FrameCount() : *m_selection.rbegin() + 1;
    if (doc.InsertFrames(at, g_clipboard)) {
        SelectRange(at, g_clipboard.size());
    }
}

void TasFrameListView::DeleteSelection(ITasDocument& doc) {
    // Erase from the back so the earlier indices stay valid as the list shrinks.
    for (auto it = m_selection.rbegin(); it != m_selection.rend(); ++it) {
        doc.DeleteFrames(*it, 1);
    }
    ClearSelection();
}

void TasFrameListView::SelectRange(size_t start, size_t count) {
    m_selection.clear();
    for (size_t i = 0; i < count; ++i) {
        m_selection.insert(start + i);
    }
    m_selectionAnchor = start;
    m_hasSelectionAnchor = count > 0;
}

void TasFrameListView::DrawCell(ITasDocument& doc, size_t index, int player, unsigned short packed, bool played) {
    ImGui::PushID(player);

    const bool editing = (m_editingRow == static_cast<int>(index) && m_editingPlayer == player);
    if (editing) {
        if (m_editingJustOpened) {
            ImGui::SetKeyboardFocusHere();
            m_editingJustOpened = false;
        }
        ImGui::SetNextItemWidth(-1.0f);
        // Its own id, not the cell's "##cell": the double-click that opens it leaves the cell's
        // selectable active (the button is still down), and an input sharing that id took the
        // stale activation as its own, then read its end as "deactivated" and closed again on
        // the next frame - so double-clicking a frame never opened the editor.
        const bool done = ImGui::InputText("##cell_edit", m_editBuffer, sizeof(m_editBuffer),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        if (done || ImGui::IsItemDeactivated()) {
            CommitCellEdit(doc);
        }
        ImGui::PopID();
        return;
    }

    const std::string text = TasManager::FormatInput(packed);
    // Transparent selectable: the cell is a click target, but the row background already
    // carries the selection highlight and a second one on top reads as noise. What it
    // shows is drawn over it: the arrow and the notation.
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.06f));
    if (ImGui::Selectable("##cell", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0.0f, RowHeight()))) {
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            m_editingRow = static_cast<int>(index);
            m_editingPlayer = player;
            m_editingJustOpened = true;
            std::snprintf(m_editBuffer, sizeof(m_editBuffer), "%s", text.c_str());
        } else {
            const ImGuiIO& io = ImGui::GetIO();
            HandleSelectionClick(index, io.KeyCtrl, io.KeyShift);
        }
    }
    ImGui::PopStyleColor(2);
    DrawInput(ImGui::GetWindowDrawList(), ImVec2(ImGui::GetItemRectMin().x + 2.0f * LabUi::Em(), ImGui::GetItemRectMin().y),
        ImGui::GetItemRectSize().y, packed, played ? kPlayedDim : 1.0f);
    LabUi::ItemTip(L("Double-click to retype this frame.").c_str(), false);
    DrawContextMenu(doc, index);

    ImGui::PopID();
}

void TasFrameListView::DrawContextMenu(ITasDocument& doc, size_t index) {
    if (!ImGui::BeginPopupContextItem("##tas_row_menu")) {
        return;
    }

    // Right-clicking outside the selection acts on the row under the cursor instead.
    if (m_selection.find(index) == m_selection.end()) {
        m_selection.clear();
        m_selection.insert(index);
        m_selectionAnchor = index;
        m_hasSelectionAnchor = true;
    }

    const size_t first = m_selection.empty() ? index : *m_selection.begin();

    ImGui::TextDisabled(Messages.u_frames_selected(), static_cast<unsigned int>(m_selection.size()));
    ImGui::Separator();

    if (ImGui::MenuItem(L("Go to this frame").c_str())) {
        doc.GoToFrame(index);
    }

    ImGui::Separator();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::InputInt(L("Frames").c_str(), &m_insertCount);
    if (m_insertCount < 1) {
        m_insertCount = 1;
    }
    if (ImGui::MenuItem(L("Insert neutral above").c_str())) {
        doc.InsertNeutral(first, static_cast<size_t>(m_insertCount));
        ClearSelection();
    }
    if (ImGui::MenuItem(L("Insert neutral below").c_str())) {
        doc.InsertNeutral(index + 1, static_cast<size_t>(m_insertCount));
        ClearSelection();
    }

    ImGui::Separator();
    if (ImGui::MenuItem(L("Duplicate").c_str())) {
        size_t start = index;
        size_t count = 1;
        SelectionBlock(index, start, count);
        doc.DuplicateFrames(start, count);
        ClearSelection();
    }
    if (ImGui::MenuItem(L("Delete").c_str(), "Del")) {
        DeleteSelection(doc);
    }
    if (ImGui::MenuItem(L("Copy").c_str(), "Ctrl+C")) {
        if (m_selection.empty()) SelectRange(index, 1);
        Copy(doc);
    }
    {
        const std::string pasteLabel = g_clipboard.empty() ? L("Paste below")
            : FormatText(L("Paste %u frame(s) below").c_str(), static_cast<unsigned int>(g_clipboard.size()));
        if (ImGui::MenuItem(pasteLabel.c_str(), "Ctrl+V", false, !g_clipboard.empty())) {
            if (m_selection.empty()) SelectRange(index, 1);
            Paste(doc);
        }
    }

    ImGui::Separator();
    if (ImGui::MenuItem(L("Undo").c_str(), "Ctrl+Z", false, doc.CanUndo())) {
        doc.Undo();
        ClearSelection();
    }
    if (ImGui::MenuItem(L("Redo").c_str(), "Ctrl+Y", false, doc.CanRedo())) {
        doc.Redo();
        ClearSelection();
    }

    ImGui::EndPopup();
}

void TasFrameListView::DrawRow(ITasDocument& doc, size_t index, size_t playhead, size_t count,
    Rule& playheadRule, Rule& dropRule) {

    const TasFrameInput frame = doc.GetFrame(index);
    const bool played = index < playhead;
    const bool selected = m_selection.find(index) != m_selection.end();

    ImGui::TableNextRow(0, RowHeight());
    if (played) {
        // Darken the whole row, frame number included, so played frames read as spent
        // without losing the colour that says what they were.
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, IM_COL32(0, 0, 0, 70));
    } else if (index == playhead) {
        // The next frame to play: the row the playhead rule sits on.
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, LabUi::Accent(0.14f));
    }
    if (selected) {
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, LabUi::Accent(0.34f));
    }

    ImGui::TableSetColumnIndex(0);
    ImGui::PushID(static_cast<int>(index));

    char label[32];
    std::snprintf(label, sizeof(label), "%u", static_cast<unsigned int>(index));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    if (ImGui::Selectable("##idx", false, 0, ImVec2(0.0f, RowHeight()))) {
        const ImGuiIO& io = ImGui::GetIO();
        HandleSelectionClick(index, io.KeyCtrl, io.KeyShift);
        if (!io.KeyCtrl && !io.KeyShift) {
            doc.GoToFrame(index);
        }
    }
    ImGui::PopStyleColor();
    {
        // Right-aligned, so the digits line up however long the movie gets.
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        const float w = ImGui::CalcTextSize(label).x;
        const ImU32 colour = index == playhead ? LabUi::Accent()
            : (played ? LabUi::Faint(0.7f) : LabUi::Soft());
        ImGui::GetWindowDrawList()->AddText(ImVec2(max.x - w - 6.0f * LabUi::Em(),
            min.y + (max.y - min.y - ImGui::GetTextLineHeight()) * 0.5f), colour, label);
    }

    // Reordering. The payload names the row that was grabbed; what actually travels is
    // decided on the drop, so a contiguous multi-selection moves as one block.
    if (ImGui::BeginDragDropSource(0)) {
        const size_t payload = index;
        ImGui::SetDragDropPayload(kFramePayload, &payload, sizeof(payload));
        size_t start = index;
        size_t blockCount = 1;
        SelectionBlock(index, start, blockCount);
        ImGui::Text(Messages.Move_u_frames(), static_cast<unsigned int>(blockCount));
        ImGui::EndDragDropSource();
    }
    const ImVec2 rowMin = ImGui::GetItemRectMin();
    const ImVec2 rowMax = ImGui::GetItemRectMax();
    const float rowRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;

    if (ImGui::BeginDragDropTarget()) {
        // AcceptBeforeDelivery hands the payload over while the mouse is still down, which is
        // what lets the drop rule be drawn before anything is committed.
        if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kFramePayload,
            ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect)) {

            // Which half of the row the cursor is over decides whether the block lands above
            // or below it, so the very end of the list is reachable and the rule sits
            // exactly where the frames will go.
            const bool below = ImGui::GetMousePos().y > (rowMin.y + rowMax.y) * 0.5f;
            const size_t target = below ? index + 1 : index;

            const size_t from = *static_cast<const size_t*>(payload->Data);
            size_t start = from;
            size_t blockCount = 1;
            SelectionBlock(from, start, blockCount);

            // Landing inside the block being dragged, or exactly where it already sits,
            // changes nothing - so do not promise a move that will not happen.
            const bool noop = (target >= start && target <= start + blockCount);
            if (!noop) {
                dropRule.y = below ? rowMax.y : rowMin.y;
                dropRule.left = rowMin.x;
                dropRule.right = rowRight;
            }

            if (payload->IsDelivery() && !noop) {
                size_t landedAt = start;
                if (doc.MoveFrames(start, blockCount, target, &landedAt)) {
                    // Keep the moved frames selected so they can be dragged again or acted
                    // on straight away.
                    SelectRange(landedAt, blockCount);
                }
                // A refused move leaves the selection alone: nothing changed, so the user's
                // selection should not vanish either.
            }
        }
        ImGui::EndDragDropTarget();
    }

    DrawContextMenu(doc, index);

    if (index == playhead) {
        playheadRule.y = rowMin.y;
        playheadRule.left = rowMin.x;
        playheadRule.right = rowRight;
    } else if (playhead >= count && index + 1 == count) {
        // Everything has been played: the rule belongs under the last row.
        playheadRule.y = rowMax.y;
        playheadRule.left = rowMin.x;
        playheadRule.right = rowRight;
    }

    ImGui::TableSetColumnIndex(1);
    DrawCell(doc, index, 0, frame.p1, played);

    if (doc.HasSecondPlayer()) {
        ImGui::TableSetColumnIndex(2);
        DrawCell(doc, index, 1, frame.p2, played);
    }

    ImGui::PopID();
}

void TasFrameListView::Draw(ITasDocument& doc, bool showFollowToggle) {
    const size_t count = doc.FrameCount();
    const size_t playhead = doc.Playhead();

    if (showFollowToggle) {
        const std::string tip = L("Keeps the list scrolled to the current frame. Turn it off to read through the list while it plays.");
        const float switchHeight = 18.0f * 0.82f * LabUi::Em();
        const float lineY = ImGui::GetCursorPosY();
        ImGui::SetCursorPosY(lineY + (ImGui::GetFrameHeight() - switchHeight) * 0.5f);
        LabUi::Switch("##tas_follow", &m_followPlayhead, 0.82f);
        LabUi::ItemTip(tip.c_str());
        ImGui::SameLine(0.0f, 6.0f * LabUi::Em());
        ImGui::SetCursorPosY(lineY);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(L("Follow playhead").c_str());
        LabUi::ItemTip(tip.c_str());
    }

    if (count == 0) {
        LabUi::Hint(L("No frames yet.").c_str());
        return;
    }

    const bool focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (focused && m_editingRow < 0) {
        const ImGuiIO& io = ImGui::GetIO();
        if (!m_selection.empty() && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
            DeleteSelection(doc);
        }
        // The context menu advertises these, so they have to work without opening it.
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C)) {
            Copy(doc);
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V)) {
            Paste(doc);
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z)) {
            doc.Undo();
            ClearSelection();
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y)) {
            doc.Redo();
            ClearSelection();
        }
    }

    ImGui::BeginChild("##tas_input_rows", ImVec2(0.0f, 0.0f), false);

    Rule playheadRule;
    Rule dropRule;

    const int columns = doc.HasSecondPlayer() ? 3 : 2;
    // The table in the page's tones: alternate rows barely apart, the header a panel strip
    // with faint labels, no grid lines - the rows' own colours carry the structure.
    ImGui::PushStyleColor(ImGuiCol_TableRowBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row(0.45f)));
    ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImGui::ColorConvertU32ToFloat4(LabUi::Row(0.8f)));
    ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(4.0f * LabUi::Em(), 0.0f));
    if (ImGui::BeginTable("##tas_input_table", columns,
        ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY)) {

        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 44.0f * LabUi::Em());
        ImGui::TableSetupColumn(doc.HasSecondPlayer() ? "P1" : L("Input").c_str(),
            ImGuiTableColumnFlags_WidthStretch);
        if (doc.HasSecondPlayer()) {
            ImGui::TableSetupColumn("P2", ImGuiTableColumnFlags_WidthStretch);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
        ImGui::TableHeadersRow();
        ImGui::PopStyleColor();

        // A movie can run to thousands of frames; only build the rows actually on screen.
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(count));

        // The playhead row has to be built for SetScrollHereY to have something to scroll
        // to. After frames are appended it sits well outside the clipped range, which is
        // exactly why following it used to fail at the moment the movie grew.
        const size_t followRow = (playhead >= count) ? count - 1 : playhead;
        const bool playheadMoved = (!m_hasLastPlayhead || m_lastPlayhead != playhead);
        if (m_followPlayhead && playheadMoved) {
            clipper.IncludeItemByIndex(static_cast<int>(followRow));
        }

        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const size_t index = static_cast<size_t>(row);
                DrawRow(doc, index, playhead, count, playheadRule, dropRule);

                if (index == followRow && m_followPlayhead && playheadMoved) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    const float headerBottom = ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMin().y
        + ImGui::GetTextLineHeightWithSpacing();
    ImDrawList* drawList = ImGui::GetWindowDrawList();

    const float em = LabUi::Em();
    const auto drawRule = [&](const Rule& rule, ImU32 colour, float thickness) {
        if (!rule.valid() || rule.y < headerBottom) {
            return;
        }
        drawList->AddLine(ImVec2(rule.left, rule.y), ImVec2(rule.right, rule.y), colour, thickness);
        // A caret on the left edge so the rule reads as a position rather than a separator.
        drawList->AddTriangleFilled(
            ImVec2(rule.left, rule.y - 5.0f * em),
            ImVec2(rule.left, rule.y + 5.0f * em),
            ImVec2(rule.left + 7.0f * em, rule.y),
            colour);
    };

    // The accent for where the match is, gold for where a dragged block will land, so the two
    // rules never get confused.
    drawRule(playheadRule, LabUi::Accent(), 2.0f * em);
    // Drawn last and heavier: while dragging, this is the line the eye needs.
    drawRule(dropRule, LabUi::Gold(), 3.0f * em);

    ImGui::EndChild();

    m_lastPlayhead = playhead;
    m_hasLastPlayhead = true;

    if (doc.IsBusy()) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Accent()), "%s", L("Seeking...").c_str());
    } else if (!doc.Error().empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
        ImGui::TextWrapped("%s", doc.Error().c_str());
        ImGui::PopStyleColor();
    }
}
