#include "TasInputListWindow.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/TasManager.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"

#include <algorithm>
#include <cfloat>

void TasInputListWindow::Update() {
    TasManager& manager = TasManager::Instance();

    // The list is a companion to the editor, so it follows it: closed outright when TAS mode
    // ends, and skipped without closing while a presentation hides the TAS interface, so it
    // comes back exactly as the user left it.
    if (!manager.IsActive()) {
        if (IsOpen()) {
            Close();
        }
        m_list.ClearSelection();
        return;
    }
    if (manager.IsPlaying() && manager.IsPlaybackUiHidden()) {
        return;
    }

    IWindow::Update();
}

void TasInputListWindow::BeforeDraw() {
    const float em = LabUi::Em();
    // Tall and narrow by default: this is a list of frames, not a table of data.
    ImGui::SetNextWindowSize(ImVec2(300.0f * em, 520.0f * em), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(230.0f * em, 200.0f * em), ImVec2(FLT_MAX, FLT_MAX));
    // A working window over the match: solid, like the editor it belongs to.
    ImGui::SetNextWindowBgAlpha(0.97f);
}

void TasInputListWindow::Draw() {
    LabUi::Scope look;
    TasManager& manager = TasManager::Instance();
    if (!manager.IsActive()) {
        LabUi::Hint(L("TAS mode is not active.").c_str());
        return;
    }

    const float em = LabUi::Em();
    const float side = ImGui::GetFrameHeight();

    // One line on top: where the match is in the movie (the playhead, in the accent like its rule in
    // the list), then how to use the list as the hover of a "?" at the right end - the list
    // has more gestures than it has room to label.
    const size_t count = manager.GetFrameCount();
    const size_t playhead = (std::min)(manager.GetCursor(), count);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Accent()), "%u", static_cast<unsigned int>(playhead));
    ImGui::SameLine(0.0f, 4.0f * em);
    ImGui::TextDisabled("/ %u", static_cast<unsigned int>(count));
    LabUi::ItemTip(L("Where the match is in the movie, out of how many frames it has. The coloured line in the list is the same place: everything above it has been played.").c_str());

    // Follow, at the right end of the same line rather than on a line of its own.
    const std::string followLabel = L("Follow playhead");
    const std::string followTip = L("Keeps the list scrolled to the current frame. Turn it off to read through the list while it plays.");
    const float switchW = 34.0f * 0.82f * em;
    const float switchH = 18.0f * 0.82f * em;
    const float groupW = switchW + 6.0f * em + ImGui::CalcTextSize(followLabel.c_str()).x + 8.0f * em + side;
    LabUi::SameLineRight(groupW);
    const float lineY = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(lineY + (side - switchH) * 0.5f);
    bool follow = m_list.FollowPlayhead();
    if (LabUi::Switch("##tas_list_follow", &follow, 0.82f)) {
        m_list.SetFollowPlayhead(follow);
    }
    LabUi::ItemTip(followTip.c_str());
    ImGui::SameLine(0.0f, 6.0f * em);
    ImGui::SetCursorPosY(lineY);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(followLabel.c_str());
    LabUi::ItemTip(followTip.c_str());
    ImGui::SameLine(0.0f, 8.0f * em);
    ImGui::SetCursorPosY(lineY);
    LabUi::IconButton("##tas_list_help", LabUi::Icon_Question, side, LabUi::Soft(), nullptr, false);
    LabUi::ItemTip(L("Click a frame number to go to that frame. Ctrl+click and Shift+click select several; drag a frame number to move the selected frames. Double-click an input to retype it as notation (5, 3C, 2AB). Right-click for insert, duplicate, delete, copy and undo. Del deletes the selection, Ctrl+C copies it, Ctrl+Z and Ctrl+Y undo and redo.").c_str());

    ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
    m_list.Draw(m_document, false);
}
