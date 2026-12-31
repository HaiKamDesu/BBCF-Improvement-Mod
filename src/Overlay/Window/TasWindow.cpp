#include "TasWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/TasFrameListView.h"

#include "Core/HotkeyManager.h"
#include "Core/Localization.h"
#include "Core/NativeFileDialog.h"
#include "Core/interfaces.h"
#include "Core/utils.h"
#include "Game/TasManager.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"

#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstring>

// The TAS combo editor (reworked 2026-12-15 in the Training page's look): a state pill on
// top, then one card per part of the job in the order it is done - the starting point, the
// timeline (transport, the frames around the playhead, the whole movie as a bar), the input
// being added, sections, playback, and the movie file. Short labels; what each control does
// in full is its hover.

namespace {

ImVec4 V4(ImU32 colour) {
    return ImGui::ColorConvertU32ToFloat4(colour);
}

void ColouredWrapped(ImU32 colour, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, V4(colour));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

// True inside a BeginDisabled block. The hand-drawn controls here pick their colours
// themselves, so they have to ask; ImGui's own widgets fade by themselves.
bool BlockDisabled() {
    return (ImGui::GetCurrentContext()->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0;
}

// Continue the current row when the next item still fits, otherwise start a new one. ImGui
// has no flow layout, so without this every control row runs off the edge as soon as the
// window is made narrow.
void FlowSameLine(float nextWidth) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float rowRight = ImGui::GetItemRectMax().x + style.ItemSpacing.x + nextWidth;
    const float contentRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    if (rowRight <= contentRight) {
        ImGui::SameLine();
    }
}

// Widths of the kit's controls, for right-aligning and flowing them.
float ButtonWidth(const std::string& label) {
    return ImGui::CalcTextSize(label.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

float IconTextWidth(const std::string& label) {
    const float em = LabUi::Em();
    return 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(label.c_str()).x + 10.0f * em;
}

float KeyTagWidth(const std::string& key) {
    const float em = LabUi::Em();
    return (std::max)(20.0f * em, ImGui::CalcTextSize(key.c_str()).x + 8.0f * em);
}

std::string HotkeyText(HotkeyManager::Action action) {
    return HotkeyManager::DisplayString(HotkeyManager::GetBinding(action));
}

// --- transport -------------------------------------------------------------------------

enum class Glyph { ToStart, Back10, Back1, Forward1, Forward10, ToEnd };

// Drawn on a 16-unit square, like the kit's icons: triangles for direction, a bar for "stop
// at a frame" - one triangle and a bar is one frame, two triangles are ten.
void DrawGlyph(ImDrawList* draw, Glyph glyph, const ImVec2& centre, float size, ImU32 colour) {
    const float u = size / 16.0f;
    const auto at = [&](float x, float y) { return ImVec2(centre.x + (x - 8.0f) * u, centre.y + (y - 8.0f) * u); };
    const auto right = [&](float x) { draw->AddTriangleFilled(at(x, 3.5f), at(x + 6.0f, 8.0f), at(x, 12.5f), colour); };
    const auto left = [&](float x) { draw->AddTriangleFilled(at(x + 6.0f, 3.5f), at(x, 8.0f), at(x + 6.0f, 12.5f), colour); };
    const auto bar = [&](float x) { draw->AddRectFilled(at(x, 3.5f), at(x + 1.8f, 12.5f), colour); };
    switch (glyph) {
    case Glyph::ToStart:   bar(1.5f); left(3.5f); left(8.5f); break;
    case Glyph::Back10:    left(2.0f); left(8.0f); break;
    case Glyph::Back1:     bar(3.5f); left(6.5f); break;
    case Glyph::Forward1:  right(3.5f); bar(10.7f); break;
    case Glyph::Forward10: right(2.0f); right(8.0f); break;
    case Glyph::ToEnd:     right(1.5f); right(6.5f); bar(12.7f); break;
    }
}

bool TransportButton(const char* id, Glyph glyph, float side, bool disabled, const std::string& tip) {
    disabled = disabled || BlockDisabled();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    if (disabled) ImGui::BeginDisabled();
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(side, side));
    if (disabled) ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered() && !disabled;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float em = LabUi::Em();
    draw->AddRectFilled(pos, ImVec2(pos.x + side, pos.y + side), hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
    DrawGlyph(draw, glyph, ImVec2(pos.x + side * 0.5f, pos.y + side * 0.5f), (std::min)(16.0f * em, side * 0.62f),
        disabled ? LabUi::Faint(0.6f) : LabUi::Text());
    LabUi::ItemTip(tip.c_str());
    return pressed && !disabled;
}

// The big one in the middle: play, or stop while playing. Filled with the accent.
bool PlayButton(bool playing, float width, float height, bool disabled, const std::string& tip) {
    disabled = disabled || BlockDisabled();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    if (disabled) ImGui::BeginDisabled();
    const bool pressed = ImGui::InvisibleButton("##tas_play", ImVec2(width, height));
    if (disabled) ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered() && !disabled;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float em = LabUi::Em();
    const ImU32 bg = disabled ? LabUi::Field() : (playing ? LabUi::Bad(hovered ? 0.85f : 1.0f) : LabUi::Accent(hovered ? 0.85f : 1.0f));
    draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), bg, 5.0f * em);
    LabUi::DrawIcon(draw, playing ? LabUi::Icon_Stop : LabUi::Icon_Play, ImVec2(pos.x + width * 0.5f, pos.y + height * 0.5f),
        (std::min)(16.0f * em, height * 0.62f), disabled ? LabUi::Faint(0.6f) : IM_COL32(255, 255, 255, 255));
    LabUi::ItemTip(tip.c_str());
    return pressed && !disabled;
}

// What the editor is doing, as a tinted pill with a dot.
void StatePill(const std::string& label, ImU32 colour) {
    const float em = LabUi::Em();
    const float h = ImGui::GetFrameHeight();
    const ImVec2 textSize = ImGui::CalcTextSize(label.c_str());
    const float w = 10.0f * em + 7.0f * em + 6.0f * em + textSize.x + 11.0f * em;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec4 c = V4(colour);
    draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.18f)), h * 0.5f);
    draw->AddCircleFilled(ImVec2(pos.x + 10.0f * em + 3.5f * em, pos.y + h * 0.5f), 3.5f * em, colour, 14);
    draw->AddText(ImVec2(pos.x + 10.0f * em + 7.0f * em + 6.0f * em, pos.y + (h - textSize.y) * 0.5f), LabUi::Text(), label.c_str());
    ImGui::Dummy(ImVec2(w, h));
}

// ---------------------------------------------------------------------------------------

std::string NextTasFileName() {
    for (unsigned int number = 1;; ++number) {
        char name[64]{};
        std::snprintf(name, sizeof(name), "tas_movie_%u.txt", number);
        if (GetFileAttributesA(name) == INVALID_FILE_ATTRIBUTES) return name;
    }
}

constexpr const char* kFileDialogOwner = "tas_window";
constexpr int kFileDialogSaveMovie = 0;
constexpr int kFileDialogLoadMovie = 1;

// "1 frames" reads as a bug, and Spanish has the same problem, so the singular is its
// own string rather than a formatted count.
std::string FrameCountLabel(int count) {
    if (count == 1) {
        return L("1 frame");
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), Messages.u_frames(), static_cast<unsigned int>((std::max)(count, 0)));
    return buffer;
}

// An empty field means "no input this frame" rather than an error, which is what a user
// typing a P2 command and leaving P1 alone expects.
const char* TextOrNeutral(const char* text) {
    return (text && text[0]) ? text : "5";
}

} // namespace

int TasWindow::ParsedFrameCount(const char* text) {
    std::vector<uint16_t> frames;
    if (!TasManager::TryParseCommand(TextOrNeutral(text), &frames)) {
        return -1;
    }
    return static_cast<int>(frames.size());
}


bool TasWindow::OpenPlaybackSlot(int cfSlot) {
    m_playbackEditor.SetLiveApply(true);
    if (!m_playbackEditor.OpenCfSlot(cfSlot)) {
        return false;
    }
    m_mode = Mode::Playback;
    m_focusRequested = true;
    Open();
    return true;
}

void TasWindow::LeavePlaybackMode() {
    m_playbackEditor.Close();
    m_mode = Mode::Tas;
}

void TasWindow::Update() {
    if (m_mode == Mode::Playback) {
        // Nothing here is tied to a match: no TAS mode to keep alive, no playback to watch,
        // no hotkeys that would move a movie that is not loaded. Closing the window leaves
        // playback mode, so the next open is the ordinary TAS editor again.
        if (!IsOpen()) {
            LeavePlaybackMode();
            return;
        }
        IWindow::Update();
        return;
    }

    TasManager& manager = TasManager::Instance();
    if (!manager.IsActive()) {
        if (IsOpen()) {
            manager.Exit();
        }
        return;
    }
    manager.PollPendingBaseSave();

    if (manager.IsPlaying() && manager.IsPlaybackUiHidden()) {
        if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_TasParse)) {
            manager.StopPlayback();
        }
        return;
    }
    if (!IsOpen()) {
        manager.Exit();
        return;
    }

    // Undo/redo are fixed shortcuts rather than rebindable hotkeys: they mean the same
    // thing everywhere, and they apply while either TAS window has focus. Suppressed while
    // a text field has the keyboard so typing in a command box is not hijacked.
    const ImGuiIO& io = ImGui::GetIO();
    if (io.KeyCtrl && !io.WantTextInput) {
        if (ImGui::IsKeyPressed(ImGuiKey_Z)) {
            if (io.KeyShift) {
                manager.Redo();
            } else {
                manager.Undo();
            }
        } else if (ImGui::IsKeyPressed(ImGuiKey_Y)) {
            manager.Redo();
        }
    }

    if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_TasParse)) {
        manager.SetInputText(TextOrNeutral(m_p1Input), TextOrNeutral(m_p2Input));
    }
    if (!manager.IsPlaybackRunning() && HotkeyManager::WasPressed(HotkeyManager::Hotkey_TasRewind)) {
        manager.SeekRelative(-m_frameCount);
    }
    if (!manager.IsPlaybackRunning() && HotkeyManager::WasPressed(HotkeyManager::Hotkey_TasAdvance)) {
        // Only steps forward through what already exists; adding frames is a click, so the
        // hotkey can never silently overwrite the tail of a combo.
        if (manager.GetCursor() < manager.GetFrameCount()) {
            manager.SeekRelative(m_frameCount);
        } else {
            manager.AdvanceFrames(m_frameCount);
        }
    }
    IWindow::Update();
}

void TasWindow::BeforeDraw() {
    // The part after ### is the identity, and the two modes deliberately do not share one.
    //
    // They did at first, which meant a single entry in menus.ini and therefore a single saved size
    // and position between them: size the TAS movie the way you want it, open a recording slot, and
    // that mode inherited the movie's geometry and then overwrote it on the way back. It read as
    // the window refusing to remember a size at all. They are different shapes - the movie carries
    // a transport and two players, the slot carries neither - so they get an entry each, the way
    // they did when the recording slot had its own window class.
    m_windowTitle = (m_mode == Mode::Playback
        ? L("Playback editor") + "###TasPlaybackEditor"
        : L("TAS combo editor") + "###Tas");

    // Opened from a modal (the library's entry editor) or from a button on another window,
    // the editor would otherwise appear behind whatever opened it.
    if (m_focusRequested) {
        ImGui::SetNextWindowFocus();
        m_focusRequested = false;
    }

    const float em = LabUi::Em();
    ImGui::SetNextWindowBgAlpha(0.97f);   // a working window: solid, like the rest of the new look

    if (m_mode == Mode::Playback) {
        SetWindowFlag(ImGuiWindowFlags_AlwaysVerticalScrollbar);
        ImGui::SetNextWindowSize(ImVec2(620.0f, 0.0f), ImGuiCond_FirstUseEver);
        // Playback mode is a list, and a list in a window that auto-fits its content has no
        // height to fill. A floor keeps it a usable size whatever the TAS editor left behind.
        ImGui::SetNextWindowSizeConstraints(ImVec2(520.0f * em, 460.0f), ImVec2(FLT_MAX, FLT_MAX));
        return;
    }

    // The editor is as tall as what it shows (measured last frame), so it never carries empty
    // space or a scrollbar it does not need; only the width is the user's. Taller than the
    // screen, it stops there and scrolls.
    ClearWindowFlag(ImGuiWindowFlags_AlwaysVerticalScrollbar);
    ImGui::SetNextWindowSize(ImVec2(470.0f * em, 0.0f), ImGuiCond_FirstUseEver);
    const float minWidth = 380.0f * em;
    if (m_contentHeight > 0.0f) {
        const float screen = ImGui::GetIO().DisplaySize.y * 0.92f;
        const float height = (std::min)(m_contentHeight, screen > 0.0f ? screen : m_contentHeight);
        ImGui::SetNextWindowSizeConstraints(ImVec2(minWidth, height), ImVec2(FLT_MAX, height));
    } else {
        ImGui::SetNextWindowSizeConstraints(ImVec2(minWidth, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
    }
}

void TasWindow::Draw() {
    if (m_mode == Mode::Playback) {
        DrawPlaybackMode();
        return;
    }

    LabUi::Scope look;
    TasManager& manager = TasManager::Instance();

    // The picker outlives the click that opened it, so the answer is collected here rather
    // than next to the button.
    NativeFileDialog::Result fileResult;
    if (NativeFileDialog::Consume(kFileDialogOwner, &fileResult) && fileResult.accepted) {
        if (fileResult.contextId == kFileDialogSaveMovie) {
            manager.ExportMovie(fileResult.path, m_includeInitialConditions);
        } else if (fileResult.contextId == kFileDialogLoadMovie) {
            manager.ImportMovie(fileResult.path);
        }
    }

    if (!manager.IsActive()) {
        m_recordingPlayer = -1;
        DrawInactiveState(manager);
        return;
    }

    const bool recording = manager.IsLiveRecording();
    // Nothing downstream of the base state can do anything without one, so rather than
    // letting the user click buttons that only produce an error, the whole editor is
    // disabled (and veiled) until the situation has been captured.
    const bool ready = manager.HasBaseSnapshot();
    constexpr float kVeil = 0.55f;

    DrawStatusStrip(manager);
    DrawRecordingBanner(manager);

    ImGui::BeginDisabled(recording);
    LabUi::SetVeil(recording ? kVeil : 0.0f);
    DrawBaseStateSection(manager);
    LabUi::SetVeil(0.0f);
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!ready);
    // The composer stays live during a capture because it owns the Stop button; everything
    // that would move the match or the movie underneath the capture does not.
    ImGui::BeginDisabled(recording);
    LabUi::SetVeil(!ready || recording ? kVeil : 0.0f);
    DrawTimeline(manager);
    ImGui::EndDisabled();
    LabUi::SetVeil(!ready ? kVeil : 0.0f);
    DrawComposer(manager);
    // The overwrite popup commits the edit during this draw pass. Process it before drawing
    // sections so labels removed by the commit disappear immediately instead of after the next
    // frame or after clicking another timeline row.
    if (m_openInsertWarning) {
        ImGui::OpenPopup("##tas_insert_warning");
        m_openInsertWarning = false;
    }
    DrawInsertWarningPopup(manager);
    ImGui::BeginDisabled(recording);
    LabUi::SetVeil(!ready || recording ? kVeil : 0.0f);
    DrawSections(manager);
    DrawPlaybackSection(manager);
    LabUi::SetVeil(0.0f);
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    DrawFileSection(manager);
    DrawFooter(manager);

    if (m_openHelp) {
        ImGui::OpenPopup("##tas_help");
        m_openHelp = false;
    }
    DrawHelpPopup();

    // Measured for next frame's height (BeforeDraw): where the content ended, plus the
    // window's bottom padding. The cursor counts from the window's top, title bar included.
    m_contentHeight = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y;
}

void TasWindow::DrawInactiveState(TasManager& manager) {
    if (IsOpen()) {
        Close();
    }
    LabUi::Hint(L("TAS mode is not active.").c_str());
    if (LabUi::Button(L("Enter TAS mode").c_str(), true)) {
        manager.Enter();
    }
    if (!manager.GetError().empty()) {
        ColouredWrapped(LabUi::Bad(), manager.GetError());
    }
}

void TasWindow::DrawStatusStrip(TasManager& manager) {
    const float em = LabUi::Em();
    const TasRunState state = manager.GetRunState();

    ImU32 colour = LabUi::Good();
    std::string label = L("Editing");
    if (manager.IsLiveRecording()) {
        colour = LabUi::Bad();
        label = FormatText(L("Recording P%d").c_str(), manager.GetLiveRecordingPlayer() + 1);
    } else if (manager.IsPlaying()) {
        colour = LabUi::Accent();
        label = manager.IsPlaybackUiHidden() ? L("Presentation") : L("Preview");
    } else if (state == TasRunState::ReplayingMovie) {
        colour = LabUi::Accent();
        label = L("Replaying");
    } else if (manager.IsWaitingForNetSession()) {
        colour = LabUi::Gold();
        label = L("Waiting for the ranked search");
    } else if (!manager.HasBaseSnapshot()) {
        colour = LabUi::Gold();
        label = L("No base state");
    }
    StatePill(label, colour);

    // The match's own frame counter, faint: the movie's position is the timeline's business.
    ImGui::SameLine(0.0f, 10.0f * em);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled(Messages.Frame_u(), manager.GetCurrentFrame());
    LabUi::ItemTip(L("The match's own frame counter.").c_str());

    // Right end: rerecords (once there are any), then help.
    const float side = ImGui::GetFrameHeight();
    std::string rerecords;
    if (manager.GetRerecordCount() > 0) {
        char text[64];
        std::snprintf(text, sizeof(text), Messages.Rerecords_u(), manager.GetRerecordCount());
        rerecords = text;
    }
    const float rerecordsWidth = rerecords.empty() ? 0.0f : ImGui::CalcTextSize(rerecords.c_str()).x + 10.0f * em;
    LabUi::SameLineRight(rerecordsWidth + side);
    if (!rerecords.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", rerecords.c_str());
        ImGui::SameLine(0.0f, 10.0f * em);
    }
    if (LabUi::IconButton("##tas_help_open", LabUi::Icon_Question, side, LabUi::Soft(), nullptr, false)) {
        m_openHelp = true;
    }
    LabUi::ItemTip(L("How the TAS editor works").c_str());
}

void TasWindow::DrawRecordingBanner(TasManager& manager) {
    if (!manager.IsLiveRecording()) {
        return;
    }
    const float em = LabUi::Em();
    const int player = manager.GetLiveRecordingPlayer();

    LabUi::BeginBanner("##tas_recording", LabUi::Bad(0.18f));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Record, ImVec2(pos.x + 7.0f * em, pos.y + h * 0.5f), 12.0f * em, LabUi::Bad());
    ImGui::Dummy(ImVec2(14.0f * em, h));
    ImGui::SameLine(0.0f, 6.0f * em);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(FormatText(L("Recording P%d").c_str(), player + 1).c_str());
    ImGui::SameLine(0.0f, 10.0f * em);
    ImGui::TextDisabled("%s", FrameCountLabel(static_cast<int>(manager.GetLiveRecordingFrameCount())).c_str());

    const std::string stop = L("Stop");
    LabUi::SameLineRight(IconTextWidth(stop));
    if (LabUi::IconTextButton("##tas_rec_stop", LabUi::Icon_Stop, stop.c_str(), true)) {
        manager.StopLiveRecording();
    }
    LabUi::ItemTip(L("Stop recording and put what you played into the box as notation.").c_str());
    LabUi::Hint(L("Play the match now. The other player holds what its own box says.").c_str());
    LabUi::EndBanner();
}

void TasWindow::DrawBaseStateSection(TasManager& manager) {
    const float em = LabUi::Em();
    LabUi::BeginCard("##tas_base");

    if (manager.IsWaitingForNetSession()) {
        // Worded so a long wait reads as what it is: the game's matchmaking, not the mod.
        const unsigned int seconds = manager.GetNetSessionWaitSeconds();
        LabUi::CardTitle(L("Base state").c_str());
        ImGui::SameLine(0.0f, 8.0f * em);
        ImGui::TextDisabled("%us", seconds);
        ColouredWrapped(LabUi::Gold(), L("Waiting for the game's ranked search to leave its lobby..."));
        LabUi::Hint(L("BBCF cannot set up savestates while its ranked search is sitting in a matchmaking lobby. This is a limitation of the game, not the mod. The match is paused until then, and the base state saves by itself as soon as the search leaves the lobby, usually within seconds.").c_str());
        if (seconds >= 30) {
            ColouredWrapped(LabUi::Gold(), L("This is taking unusually long. BBCF's ranked search sometimes gets stuck in one lobby and stops finding opponents altogether. Removing the ranked entry and setting it again fixes both."));
        }
        if (LabUi::Button(L("Cancel").c_str())) {
            manager.CancelPendingBaseSave();
        }
        LabUi::EndCard();
        return;
    }

    if (!manager.HasBaseSnapshot()) {
        LabUi::CardTitle(L("Base state").c_str());
        const std::string save = L("Save base state");
        LabUi::SameLineRight(ButtonWidth(save));
        if (LabUi::Button(save.c_str(), true)) {
            manager.SaveBaseSnapshot();
        }
        LabUi::ItemTip(L("Captures positions, health, meter and everything else as the starting point of the combo. Every playback and every rewind returns here, so save it before you type any input.").c_str());
        LabUi::Hint(L("Set the match up the way you want the combo to start, then save a base state.").c_str());
        LabUi::EndCard();
        return;
    }

    LabUi::CardTitle(L("Base state").c_str());
    ImGui::SameLine(0.0f, 10.0f * em);
    ImGui::TextDisabled(Messages.Saved_at_frame_u(), manager.GetBaseFrame());
    LabUi::ItemTip(L("Every playback and every rewind restores this moment.").c_str());

    const std::string restore = L("Restore");
    const std::string resave = L("Re-save");
    LabUi::SameLineRight(IconTextWidth(restore) + 6.0f * em + IconTextWidth(resave));
    if (LabUi::IconTextButton("##tas_restore", LabUi::Icon_Reset, restore.c_str())) {
        manager.LoadBaseSnapshot();
    }
    LabUi::ItemTip(L("Jumps the match back to the base state without touching the movie.").c_str());
    ImGui::SameLine(0.0f, 6.0f * em);
    if (LabUi::IconTextButton("##tas_resave", LabUi::Icon_Refresh, resave.c_str())) {
        manager.SaveBaseSnapshot();
    }
    LabUi::ItemTip(L("Replaces the base state with the current moment. The movie you have recorded is kept, but it will no longer line up with the new starting point.").c_str());
    LabUi::EndCard();
}

void TasWindow::DrawTimeline(TasManager& manager) {
    const float em = LabUi::Em();
    LabUi::BeginCard("##tas_timeline");

    const size_t count = manager.GetFrameCount();
    const size_t playhead = manager.GetCursor();
    const bool seeking = manager.IsSeeking();
    const bool playing = manager.IsPlaying();
    const bool busy = seeking || playing;

    // Title row: the name, where the playhead is (big, in the accent - the colour of the playhead
    // everywhere), and the input list at the right end.
    LabUi::CardTitle(L("Timeline").c_str());
    ImGui::SameLine(0.0f, 12.0f * em);
    if (seeking) {
        ImGui::TextColored(V4(LabUi::Accent()), Messages.Seeking_u_u(),
            static_cast<unsigned int>(playhead), static_cast<unsigned int>(manager.GetRunTarget()));
    } else {
        ImGui::TextColored(V4(LabUi::Accent()), "%u", static_cast<unsigned int>(playhead));
        ImGui::SameLine(0.0f, 4.0f * em);
        ImGui::TextDisabled("/ %s", FrameCountLabel(static_cast<int>(count)).c_str());
    }
    LabUi::ItemTip((L("Moving around never deletes anything. Frames are only replaced when you commit new input.") + "\n\n" +
        L("Seeking reloads a savestate and replays the stored input from there. Keyframes are taken every 60 frames so a nearby jump only replays a little; jumping far back replays from the start, which takes about a second per 60 frames.")).c_str());

    IWindow* list = m_pWindowContainer->GetWindow(WindowType_TasInputList);
    const bool listOpen = list && list->IsOpen();
    const std::string listLabel = L("Input list");
    LabUi::SameLineRight(IconTextWidth(listLabel));
    // Accent-filled while the list is open, so it reads as a toggle.
    if (LabUi::IconTextButton("##tas_list", LabUi::Icon_List, listLabel.c_str(), listOpen) && list) {
        list->ToggleOpen();
    }
    LabUi::ItemTip(L("Opens the whole movie as a vertical list, one row per frame. It is a separate window so you can make it tall and put it wherever you like.").c_str());

    // Transport: centred, the play button wider than the steps around it, and the two step
    // hotkeys as keycaps at the right end.
    const float side = ImGui::GetFrameHeight() + 2.0f * em;
    const float gap = 4.0f * em;
    const float playWidth = side * 1.8f;
    const float rowWidth = side * 6.0f + playWidth + gap * 6.0f;
    const std::string backKey = HotkeyText(HotkeyManager::Hotkey_TasRewind);
    const std::string forwardKey = HotkeyText(HotkeyManager::Hotkey_TasAdvance);
    const float keysWidth = KeyTagWidth(backKey) + 4.0f * em + KeyTagWidth(forwardKey);
    const float available = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(0.0f, 1.0f * em));
    if (rowWidth + (keysWidth + 12.0f * em) * 2.0f <= available) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (available - rowWidth) * 0.5f);
    }

    if (TransportButton("##tas_start", Glyph::ToStart, side, busy || playhead == 0, L("Jump to the start"))) {
        manager.SeekToFrame(0);
    }
    ImGui::SameLine(0.0f, gap);
    if (TransportButton("##tas_back10", Glyph::Back10, side, busy || playhead == 0, L("Back 10 frames"))) {
        manager.SeekRelative(-10);
    }
    ImGui::SameLine(0.0f, gap);
    if (TransportButton("##tas_back1", Glyph::Back1, side, busy || playhead == 0, L("Back 1 frame"))) {
        manager.SeekRelative(-1);
    }
    ImGui::SameLine(0.0f, gap);
    if (playing) {
        if (PlayButton(true, playWidth, side, false, L("Stop playback"))) {
            manager.StopPlayback();
        }
    } else if (PlayButton(false, playWidth, side, count == 0 || seeking,
        L("Play from the current frame to the end, then freeze there. At the end of the combo it plays from the start instead."))) {
        manager.StartPlayback(false);
    }
    // Forward is never disabled by the end: running past it appends that many neutral
    // frames, so stepping forward at the end of the combo is just another way to wait.
    ImGui::SameLine(0.0f, gap);
    if (TransportButton("##tas_fwd1", Glyph::Forward1, side, busy, L("Forward 1 frame. Past the end of the combo this adds an idle frame."))) {
        manager.SeekRelative(1);
    }
    ImGui::SameLine(0.0f, gap);
    if (TransportButton("##tas_fwd10", Glyph::Forward10, side, busy, L("Forward 10 frames. Past the end of the combo this adds idle frames."))) {
        manager.SeekRelative(10);
    }
    ImGui::SameLine(0.0f, gap);
    if (TransportButton("##tas_end", Glyph::ToEnd, side, busy || playhead >= count, L("Jump to the end"))) {
        manager.AdvanceOrExtend(static_cast<int>(count - playhead));
    }

    LabUi::SameLineRight(keysWidth);
    const float keysY = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(keysY + (side - ImGui::GetFrameHeight()) * 0.5f);
    LabUi::KeyTag(backKey.c_str());
    LabUi::ItemTip(L("Hotkey: steps back by the Advance count.").c_str());
    ImGui::SameLine(0.0f, 4.0f * em);
    ImGui::SetCursorPosY(keysY + (side - ImGui::GetFrameHeight()) * 0.5f);
    LabUi::KeyTag(forwardKey.c_str());
    LabUi::ItemTip(L("Hotkey: steps forward by the Advance count. At the end of the movie it adds frames, like Advance.").c_str());

    ImGui::Dummy(ImVec2(0.0f, 1.0f * em));
    DrawFrameStrip(manager, busy);
    DrawScrubBar(manager, busy);

    LabUi::EndCard();
}

void TasWindow::DrawFrameStrip(TasManager& manager, bool busy) {
    const float em = LabUi::Em();
    const size_t count = manager.GetFrameCount();
    const size_t playhead = (std::min)(manager.GetCursor(), count);
    const bool disabled = busy || BlockDisabled();

    const float labelWidth = 24.0f * em;
    const float cellWidth = 34.0f * em;
    const float gap = 2.0f * em;
    const float rowHeight = ImGui::GetTextLineHeight() + 6.0f * em;
    const float smallFont = ImGui::GetFontSize() * 0.8f;
    const float topHeight = smallFont + 3.0f * em;
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = topHeight + rowHeight * 2.0f + gap;

    // Every frame, then one empty slot after the last (where new input goes). The playhead
    // sits a third of the way in, so what was just played and what comes next both show.
    const int visible = (std::max)(3, static_cast<int>((width - labelWidth) / cellWidth));
    const int slots = static_cast<int>(count) + 1;
    int first = static_cast<int>(playhead) - visible / 3;
    first = (std::max)(0, (std::min)(first, slots - visible));
    const int last = (std::min)(slots, first + visible);

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    if (disabled) ImGui::BeginDisabled();
    const bool pressed = ImGui::InvisibleButton("##tas_strip", ImVec2(width, height));
    if (disabled) ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered() && !disabled;

    const ImVec2 mouse = ImGui::GetMousePos();
    int hoveredSlot = -1;
    if (hovered && mouse.x >= origin.x + labelWidth) {
        hoveredSlot = first + static_cast<int>((mouse.x - origin.x - labelWidth) / cellWidth);
        if (hoveredSlot >= last) {
            hoveredSlot = -1;
        }
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImFont* font = ImGui::GetFont();
    const auto cellX = [&](int slot) { return origin.x + labelWidth + (slot - first) * cellWidth; };

    for (int p = 0; p < 2; ++p) {
        const float y = origin.y + topHeight + p * (rowHeight + gap);
        const char* name = p == 0 ? "P1" : "P2";
        draw->AddText(ImVec2(origin.x, y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Faint(), name);
    }

    for (int i = first; i < last; ++i) {
        const float x = cellX(i);
        const bool played = i < static_cast<int>(playhead);
        const bool isEnd = i == static_cast<int>(count);

        // Frame numbers every ten frames and at the playhead, small, along the top.
        if (i % 10 == 0 || i == static_cast<int>(playhead)) {
            char number[16];
            std::snprintf(number, sizeof(number), "%d", i);
            draw->AddText(font, smallFont, ImVec2(x + 2.0f * em, origin.y),
                i == static_cast<int>(playhead) ? LabUi::Accent() : LabUi::Faint(), number);
        }

        const TasFrameInput frame = isEnd ? TasFrameInput{} : manager.GetMovieFrame(static_cast<size_t>(i));
        for (int p = 0; p < 2; ++p) {
            const float y = origin.y + topHeight + p * (rowHeight + gap);
            const ImVec2 a(x, y);
            const ImVec2 b(x + cellWidth - gap, y + rowHeight);
            if (isEnd) {
                // Not a frame yet: an outline where the next one will go.
                draw->AddRect(a, b, hoveredSlot == i ? LabUi::Soft(0.6f) : LabUi::Line(), 4.0f * em, 0, 1.0f);
                continue;
            }
            const ImU32 bg = hoveredSlot == i ? LabUi::FieldHover() : (played ? LabUi::Field(0.45f) : LabUi::Field());
            draw->AddRectFilled(a, b, bg, 4.0f * em);
            TasFrameListView::DrawInput(draw, ImVec2(x + 3.0f * em, y), rowHeight, p == 0 ? frame.p1 : frame.p2,
                played ? 0.5f : 1.0f, false);
        }
    }

    // Sections: a gold mark on the boundary after the frame they belong to.
    const float rowsTop = origin.y + topHeight - 1.0f * em;
    const float rowsBottom = origin.y + height;
    for (const TasSection& section : manager.GetSections()) {
        const int boundary = static_cast<int>(section.frame) + 1;
        if (boundary < first || boundary > last) {
            continue;
        }
        const float x = cellX(boundary) - gap * 0.5f;
        draw->AddLine(ImVec2(x, rowsTop), ImVec2(x, rowsBottom), LabUi::Gold(0.75f), 1.5f * em);
        draw->AddTriangleFilled(ImVec2(x, rowsTop), ImVec2(x + 6.0f * em, rowsTop + 3.0f * em), ImVec2(x, rowsTop + 6.0f * em), LabUi::Gold());
    }

    // Where a seek is heading, faintly, and the playhead itself: an accent line between the
    // last played frame and the next one, with a cap on top.
    if (manager.IsSeeking()) {
        const int target = static_cast<int>(manager.GetRunTarget());
        if (target >= first && target <= last) {
            const float x = cellX(target) - gap * 0.5f;
            draw->AddLine(ImVec2(x, rowsTop), ImVec2(x, rowsBottom), LabUi::Accent(0.4f), 2.0f * em);
        }
    }
    {
        const float x = cellX(static_cast<int>(playhead)) - gap * 0.5f;
        const ImU32 colour = disabled && !busy ? LabUi::Faint() : LabUi::Accent();
        draw->AddLine(ImVec2(x, rowsTop + 2.0f * em), ImVec2(x, rowsBottom), colour, 2.0f * em);
        draw->AddTriangleFilled(ImVec2(x - 4.5f * em, rowsTop - 1.0f * em), ImVec2(x + 4.5f * em, rowsTop - 1.0f * em),
            ImVec2(x, rowsTop + 4.0f * em), colour);
    }

    if (pressed && hoveredSlot >= 0) {
        manager.SeekToFrame(static_cast<size_t>(hoveredSlot));
    }
    if (hoveredSlot >= 0 && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_NoSharedDelay)) {
        ImGui::BeginTooltip();
        if (hoveredSlot == static_cast<int>(count)) {
            ImGui::TextUnformatted(L("Click to go to the end of the movie.").c_str());
        } else {
            const TasFrameInput frame = manager.GetMovieFrame(static_cast<size_t>(hoveredSlot));
            ImGui::Text(Messages.Frame_u(), static_cast<unsigned int>(hoveredSlot));
            ImGui::TextDisabled("P1 %s    P2 %s", TasManager::FormatInput(frame.p1).c_str(), TasManager::FormatInput(frame.p2).c_str());
            ImGui::TextDisabled("%s", L("Go to this frame").c_str());
        }
        ImGui::EndTooltip();
    }
}

void TasWindow::DrawScrubBar(TasManager& manager, bool busy) {
    const float em = LabUi::Em();
    const size_t count = manager.GetFrameCount();
    const size_t playhead = (std::min)(manager.GetCursor(), count);
    const bool disabled = busy || count == 0 || BlockDisabled();

    // The whole movie in one bar. Applied on release rather than live, because every drag
    // position would otherwise kick off a fresh re-simulation.
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = 18.0f * em;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    if (disabled) ImGui::BeginDisabled();
    ImGui::InvisibleButton("##tas_scrub", ImVec2(width, height));
    if (disabled) ImGui::EndDisabled();

    const float left = origin.x + 7.0f * em;
    const float right = origin.x + width - 7.0f * em;
    const auto xAt = [&](size_t frame) {
        return count == 0 ? left : left + (right - left) * static_cast<float>(frame) / static_cast<float>(count);
    };
    const auto frameAt = [&](float x) {
        const float t = (std::max)(0.0f, (std::min)(1.0f, (x - left) / (std::max)(1.0f, right - left)));
        return static_cast<int>(t * static_cast<float>(count) + 0.5f);
    };

    if (!disabled && ImGui::IsItemActive()) {
        m_scrubActive = true;
        m_scrubTarget = frameAt(ImGui::GetMousePos().x);
    }
    if (m_scrubActive && ImGui::IsItemDeactivated()) {
        m_scrubActive = false;
        if (static_cast<size_t>((std::max)(m_scrubTarget, 0)) != playhead) {
            manager.SeekToFrame(static_cast<size_t>((std::max)(m_scrubTarget, 0)));
        }
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float cy = origin.y + height * 0.5f;
    draw->AddRectFilled(ImVec2(left, cy - 3.0f * em), ImVec2(right, cy + 3.0f * em), LabUi::Field(), 3.0f * em);
    if (count > 0) {
        draw->AddRectFilled(ImVec2(left, cy - 3.0f * em), ImVec2(xAt(playhead), cy + 3.0f * em),
            disabled && !busy ? LabUi::Faint(0.4f) : LabUi::Accent(0.55f), 3.0f * em);
        for (const TasSection& section : manager.GetSections()) {
            const float x = xAt((std::min)(section.frame + 1, count));
            draw->AddLine(ImVec2(x, cy - 6.0f * em), ImVec2(x, cy + 6.0f * em), LabUi::Gold(), 2.0f * em);
        }
    }
    if (manager.IsSeeking()) {
        const float x = xAt((std::min)(manager.GetRunTarget(), count));
        draw->AddCircle(ImVec2(x, cy), 5.0f * em, LabUi::Accent(0.6f), 16, 1.5f * em);
    }
    draw->AddCircleFilled(ImVec2(xAt(playhead), cy), 6.0f * em, disabled && !busy ? LabUi::Faint() : LabUi::Accent(), 18);
    if (m_scrubActive) {
        const size_t target = static_cast<size_t>((std::max)(m_scrubTarget, 0));
        draw->AddCircleFilled(ImVec2(xAt(target), cy), 5.0f * em, LabUi::Text(0.9f), 18);
        ImGui::SetTooltip(Messages.Frame_u(), static_cast<unsigned int>(target));
    } else {
        LabUi::ItemTip(L("Drag to move through the combo. Release to jump there.").c_str());
    }
}

void TasWindow::DrawSections(TasManager& manager) {
    const float em = LabUi::Em();
    LabUi::BeginCard("##tas_sections");

    const auto& sections = manager.GetSections();
    const size_t current = manager.GetCursor();
    const int active = manager.FindSectionAtOrBefore(current);

    LabUi::CardTitle(L("Sections").c_str());
    ImGui::SameLine(0.0f, 10.0f * em);
    ImGui::TextColored(V4(active >= 0 ? LabUi::Gold() : LabUi::Faint()), "%s",
        active >= 0 ? sections[static_cast<size_t>(active)].name.c_str() : L("No section").c_str());
    ImGui::SameLine(0.0f, 6.0f * em);
    ImGui::TextDisabled("(%u/%u)", static_cast<unsigned int>(current), static_cast<unsigned int>(manager.GetFrameCount()));

    const bool locked = manager.IsPlaybackRunning() || manager.IsLiveRecording();
    const size_t cursor = manager.GetCursor();
    const std::string add = L("Add section");
    ImGui::SetNextItemWidth(-(IconTextWidth(add) + ImGui::GetStyle().ItemSpacing.x));
    ImGui::InputTextWithHint("##tas_section_name", L("section name").c_str(), m_sectionName, sizeof(m_sectionName));
    ImGui::SameLine();
    if (LabUi::IconTextButton("##tas_section_add", LabUi::Icon_Plus, add.c_str(), false,
        locked || cursor == 0 || m_sectionName[0] == '\0' || BlockDisabled())) {
        // The cursor points at the next frame to be edited. A marker belongs to the frame
        // immediately before it: after completing frame 70, the cursor is already at 71.
        if (manager.AddSection(cursor - 1, m_sectionName)) {
            m_sectionName[0] = '\0';
        }
    }
    LabUi::ItemTip(L("Add markers at important points in a long combo. Clicking one jumps straight to that frame without changing the movie.").c_str());

    // One row per marker: the frame (faint), the name, and an x. The row is the jump.
    const float rowHeight = ImGui::GetTextLineHeight() + 8.0f * em;
    const float closeSide = rowHeight;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (size_t i = 0; i < sections.size(); ++i) {
        const TasSection& section = sections[i];
        ImGui::PushID(static_cast<int>(i));
        const bool off = locked || BlockDisabled();
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float rowWidth = ImGui::GetContentRegionAvail().x - closeSide - 4.0f * em;
        if (off) ImGui::BeginDisabled();
        const bool jump = ImGui::InvisibleButton("##jump", ImVec2(rowWidth, rowHeight));
        if (off) ImGui::EndDisabled();
        const bool hovered = ImGui::IsItemHovered() && !off;
        const bool isActive = static_cast<int>(i) == active;
        draw->AddRectFilled(pos, ImVec2(pos.x + rowWidth, pos.y + rowHeight),
            hovered ? LabUi::RowHover() : (isActive ? LabUi::Gold(0.12f) : LabUi::Field(0.5f)), 4.0f * em);
        draw->AddRectFilled(ImVec2(pos.x, pos.y + 3.0f * em), ImVec2(pos.x + 2.5f * em, pos.y + rowHeight - 3.0f * em), LabUi::Gold(), 1.0f * em);
        char frameText[16];
        std::snprintf(frameText, sizeof(frameText), "%u", static_cast<unsigned int>(section.frame));
        const float textY = pos.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
        draw->AddText(ImVec2(pos.x + 10.0f * em, textY), LabUi::Faint(), frameText);
        LabUi::TextEllipsis(draw, ImVec2(pos.x + 52.0f * em, textY), pos.x + rowWidth - 6.0f * em, section.name.c_str(), LabUi::Text());
        LabUi::ItemTip(L("Go to this frame").c_str(), false);
        if (jump) {
            // The marker belongs to the completed frame; resume editing at the next frame.
            manager.SeekToFrame((std::min)(section.frame + 1, manager.GetFrameCount()));
        }
        ImGui::SameLine(0.0f, 4.0f * em);
        const bool remove = LabUi::IconButton("##remove", LabUi::Icon_Close, closeSide, LabUi::Soft(), L("Remove").c_str(), false, off);
        ImGui::PopID();
        if (remove) {
            manager.RemoveSection(i);
            break;
        }
    }
    if (sections.empty()) {
        LabUi::Hint(L("Add markers at important points in a long combo. Clicking one jumps straight to that frame without changing the movie.").c_str());
    }
    LabUi::EndCard();
}

void TasWindow::DrawComposer(TasManager& manager) {
    const float em = LabUi::Em();
    LabUi::BeginCard("##tas_composer");

    const bool busy = manager.IsPlaybackRunning();

    LabUi::CardTitle(L("Add input").c_str());
    LabUi::ItemTip(L("Directions use the numpad layout, 7 8 9 over 4 5 6 over 1 2 3, with 5 as neutral. Letters A B C D attach to the direction right before them, so 623C is 6, then 2, then 3 with C held. Press Help for the full reference.").c_str());
    // The queue hotkey, as a keycap at the right end of the title.
    const std::string parseKey = HotkeyText(HotkeyManager::Hotkey_TasParse);
    LabUi::SameLineRight(KeyTagWidth(parseKey));
    LabUi::KeyTag(parseKey.c_str());
    LabUi::ItemTip(L("Hotkey: reads both boxes into the queue, for Advance and the step hotkey to use. During a presentation it stops the playback.").c_str());

    ImGui::BeginDisabled(busy);

    const int p1Frames = DrawComposerRow(manager, 0, "P1", "##tas_p1",
        L("numpad notation, e.g. 623C"), m_p1Input, sizeof(m_p1Input));
    const int p2Frames = DrawComposerRow(manager, 1, "P2", "##tas_p2",
        L("leave empty for neutral"), m_p2Input, sizeof(m_p2Input));

    LabUi::Hint(L("Numpad notation: 5 is neutral, 623C is three frames. One digit is one frame.").c_str());

    const bool valid = p1Frames >= 0 && p2Frames >= 0;
    const int commitFrames = (std::max)(p1Frames, p2Frames);

    ImGui::BeginDisabled(manager.IsLiveRecording());
    char commitLabel[160];
    if (commitFrames == 1) {
        std::snprintf(commitLabel, sizeof(commitLabel), "%s", L("Commit 1 frame").c_str());
    } else {
        std::snprintf(commitLabel, sizeof(commitLabel), Messages.Commit_u_frames(),
            static_cast<unsigned int>((std::max)(commitFrames, 0)));
    }
    if (LabUi::Button(commitLabel, true, !valid || commitFrames <= 0)) {
        if (manager.GetCursor() < manager.GetFrameCount()) {
            m_pendingCommitFrames = commitFrames;
            m_openInsertWarning = true;
        } else {
            CommitTypedInput(manager, commitFrames);
        }
    }
    LabUi::ItemTip(L("Appends the typed input to the timeline and plays those frames. This is the main action: type, commit, repeat.").c_str());

    // Waiting: a count and Advance, at the right end of the same row.
    const std::string advance = L("Advance");
    const float stepperWidth = 22.0f * em * 2.0f + (std::max)(30.0f * em, ImGui::CalcTextSize("9999").x + 8.0f * em);
    const float waitWidth = stepperWidth + 6.0f * em + ButtonWidth(advance);
    LabUi::SameLineRight(waitWidth);
    const float rowY = ImGui::GetCursorPosY();
    ImGui::SetCursorPosY(rowY + (ImGui::GetFrameHeight() - 22.0f * em) * 0.5f);
    LabUi::Stepper("##tas_frame_count", &m_frameCount, 1, 9999, "%d");
    if (m_frameCount < 1) {
        m_frameCount = 1;
    }
    LabUi::ItemTip(L("How many frames Advance adds, and how far the step hotkeys move.").c_str());
    ImGui::SameLine(0.0f, 6.0f * em);
    ImGui::SetCursorPosY(rowY);
    if (LabUi::Button(advance.c_str())) {
        if (manager.GetCursor() < manager.GetFrameCount()) {
            m_pendingCommitFrames = m_frameCount;
            m_openInsertWarning = true;
        } else {
            manager.AdvanceFrames(m_frameCount);
        }
    }
    LabUi::ItemTip(L("Adds this many frames using whatever is left of the typed input, then neutral. Use it to wait between moves. To move around without changing anything, use the transport buttons above.").c_str());

    ImGui::EndDisabled();

    const size_t queued = manager.GetQueuedFrameCount();
    const size_t consumed = manager.GetQueueCursor();
    if (queued > consumed) {
        ImGui::TextDisabled(Messages.Typed_but_not_committed_yet_u(), static_cast<unsigned int>(queued - consumed));
    }

    ImGui::EndDisabled();
    LabUi::EndCard();
}

int TasWindow::DrawComposerRow(TasManager& manager, int player, const char* label,
    const char* id, const std::string& hint, char* buffer, size_t bufferSize) {
    const float em = LabUi::Em();
    const bool recording = manager.IsLiveRecording();
    const bool recordingThis = recording && manager.GetLiveRecordingPlayer() == player;

    // A recording can end without the user pressing Stop - the frame limit trips, or the
    // training match ends - so the capture is collected here, on whichever frame it turns
    // out to have stopped, instead of inside the button handler.
    if (m_recordingPlayer == player && !recording) {
        m_recordingPlayer = -1;
        const std::string notation = manager.TakeLiveRecordingNotation(bufferSize - 1);
        // An empty capture would blank a field the user may have typed into, so a
        // recording that caught nothing leaves the row alone.
        if (!notation.empty()) {
            std::snprintf(buffer, bufferSize, "%s", notation.c_str());
        }
    }

    const float side = ImGui::GetFrameHeight();
    const float labelWidth = 24.0f * em;
    // Wide enough for the longest badge either way, so the field does not change size
    // when the count gains a digit or a recording starts.
    const float badgeWidth = (std::max)(ImGui::CalcTextSize(FrameCountLabel(999).c_str()).x,
        ImGui::CalcTextSize(L("invalid").c_str()).x) + 6.0f * em;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;

    ImGui::PushID(player);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(V4(LabUi::Soft()), "%s", label);
    ImGui::SameLine(labelWidth + ImGui::GetStyle().WindowPadding.x);

    // The field is what the capture lands in, so it is read-only for as long as one is
    // running rather than letting the user type into a value about to be overwritten.
    ImGui::SetNextItemWidth(-(side * 2.0f + spacing * 3.0f + badgeWidth));
    ImGui::BeginDisabled(recording);
    ImGui::InputTextWithHint(id, hint.c_str(), buffer, bufferSize);
    ImGui::EndDisabled();
    if (recordingThis) {
        // The field the capture is going into, outlined in red.
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), LabUi::Bad(), 5.0f * em, 0, 1.5f * em);
    }

    ImGui::SameLine();
    const bool off = BlockDisabled();
    if (LabUi::IconButton("##pad", LabUi::Icon_Grid, side, LabUi::Soft(), nullptr, true, recording || off)) {
        m_padButtons = 0;
        ImGui::OpenPopup("##tas_pad");
    }
    LabUi::ItemTip(L("Input pad: build the notation by clicking directions and buttons.").c_str());
    DrawInputPad(player, buffer, bufferSize);

    ImGui::SameLine();
    // While one player is being recorded the other player's button is dead: only one
    // capture at a time, and only the row that owns it can stop it.
    if (LabUi::IconButton("##rec", recordingThis ? LabUi::Icon_Stop : LabUi::Icon_Record, side, LabUi::Bad(), nullptr, true,
        (recording && !recordingThis) || off)) {
        if (recordingThis) {
            manager.StopLiveRecording();
        } else {
            // The opponent has to replay its own typed command while this one is being
            // played live, or the capture would be recorded against something a commit
            // never reproduces. Invalid notation there simply means neutral.
            std::vector<uint16_t> opponentFrames;
            const char* opponentText = player == 0 ? m_p2Input : m_p1Input;
            if (!TasManager::TryParseCommand(TextOrNeutral(opponentText), &opponentFrames)) {
                opponentFrames.clear();
            }
            if (manager.StartLiveRecording(player, std::move(opponentFrames))) {
                m_recordingPlayer = player;
            }
        }
    }
    LabUi::ItemTip(recordingThis
        ? L("Stop recording and put what you played into the box as notation.").c_str()
        : (L("Record") + "\n\n" + L("Play this player yourself and capture it as notation you can edit before committing. The other player replays its own typed command meanwhile.")).c_str());

    // The badge, right-aligned: how many frames the box holds, or that it does not parse.
    const int frames = ParsedFrameCount(buffer);
    std::string badge;
    ImU32 badgeColour = LabUi::Good();
    if (recordingThis) {
        char text[64];
        std::snprintf(text, sizeof(text), L("rec %u").c_str(), static_cast<unsigned int>(manager.GetLiveRecordingFrameCount()));
        badge = text;
        badgeColour = LabUi::Bad();
    } else if (frames < 0) {
        badge = L("invalid");
        badgeColour = LabUi::Bad();
    } else {
        badge = FrameCountLabel(frames);
        badgeColour = LabUi::Soft();
    }
    ImGui::SameLine();
    const float badgeTextWidth = ImGui::CalcTextSize(badge.c_str()).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, badgeWidth - badgeTextWidth));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(V4(badgeColour), "%s", badge.c_str());
    ImGui::PopID();
    return frames;
}

void TasWindow::DrawInputPad(int player, char* buffer, size_t bufferSize) {
    if (!ImGui::BeginPopup("##tas_pad")) {
        return;
    }
    const float em = LabUi::Em();
    ImDrawList* draw = ImGui::GetWindowDrawList();

    ImGui::TextDisabled("%s", FormatText(L("P%d input pad").c_str(), player + 1).c_str());

    // Writes one frame: the direction, with the buttons picked so far held on it. A box that
    // only holds the default single neutral is replaced rather than added to.
    const auto write = [&](int direction) {
        std::string token(1, static_cast<char>('0' + direction));
        if (m_padButtons & 0x10) token += 'A';
        if (m_padButtons & 0x20) token += 'B';
        if (m_padButtons & 0x40) token += 'C';
        if (m_padButtons & 0x80) token += 'D';
        if (m_padButtons & 0x100) token += "ap";
        std::string text = buffer;
        if (text == "5") {
            text.clear();
        }
        text += token;
        if (text.size() < bufferSize) {
            std::snprintf(buffer, bufferSize, "%s", text.c_str());
        }
        m_padButtons = 0;
    };

    // The numpad: 7 8 9 over 4 5 6 over 1 2 3, each key showing the direction it means.
    const int keys[3][3] = { { 7, 8, 9 }, { 4, 5, 6 }, { 1, 2, 3 } };
    const float cell = 30.0f * em;
    const float glyph = ImGui::GetTextLineHeight() + 2.0f * em;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (c > 0) ImGui::SameLine(0.0f, 3.0f * em);
            const int direction = keys[r][c];
            ImGui::PushID(direction);
            const ImVec2 pos = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##dir", ImVec2(cell, cell))) {
                write(direction);
            }
            const bool hovered = ImGui::IsItemHovered();
            draw->AddRectFilled(pos, ImVec2(pos.x + cell, pos.y + cell), hovered ? LabUi::FieldHover() : LabUi::Row(), 5.0f * em);
            TasFrameListView::DrawInput(draw, ImVec2(pos.x + (cell - glyph) * 0.5f, pos.y), cell,
                static_cast<uint16_t>(direction), 1.0f, false);
            char digit[2] = { static_cast<char>('0' + direction), '\0' };
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 0.75f, ImVec2(pos.x + 3.0f * em, pos.y + 2.0f * em), LabUi::Faint(), digit);
            ImGui::PopID();
        }
    }

    // The buttons: toggles, held on the next direction written.
    const struct { const char* label; uint16_t bit; } buttons[] = {
        { "A", 0x10 }, { "B", 0x20 }, { "C", 0x40 }, { "D", 0x80 }, { "ap", 0x100 },
    };
    ImGui::Dummy(ImVec2(0.0f, 1.0f * em));
    LabUi::BeginChips();
    for (const auto& button : buttons) {
        if (LabUi::Chip(button.label, (m_padButtons & button.bit) != 0, button.bit == 0x100 ? L("Taunt").c_str() : nullptr)) {
            m_padButtons ^= button.bit;
        }
    }

    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 200.0f * em);
    LabUi::Hint(L("Pick buttons first, then a direction: each direction is one frame, with the picked buttons held on it.").c_str());
    ImGui::PopTextWrapPos();

    if (LabUi::Button(L("Erase last").c_str(), false, buffer[0] == '\0')) {
        // Back to the previous frame: the buttons, then the direction they were on.
        std::string text = buffer;
        while (!text.empty() && !std::isdigit(static_cast<unsigned char>(text.back()))) {
            text.pop_back();
        }
        if (!text.empty()) {
            text.pop_back();
        }
        while (!text.empty() && (text.back() == ' ' || text.back() == ',' || text.back() == '-')) {
            text.pop_back();
        }
        std::snprintf(buffer, bufferSize, "%s", text.c_str());
    }
    ImGui::SameLine(0.0f, 6.0f * em);
    if (LabUi::Button(L("Clear").c_str(), false, buffer[0] == '\0')) {
        buffer[0] = '\0';
    }
    ImGui::EndPopup();
}

void TasWindow::DrawPlaybackSection(TasManager& manager) {
    LabUi::BeginCard("##tas_playback");

    const bool hasMovie = manager.GetFrameCount() > 0;
    const bool busy = manager.IsPlaybackRunning();
    const bool off = BlockDisabled();

    LabUi::CardTitle(L("Playback").c_str());

    // Reset at the right end of the title row, away from the buttons that only play.
    const float side = ImGui::GetFrameHeight();
    LabUi::SameLineRight(side);
    if (LabUi::IconButton("##tas_reset", LabUi::Icon_Trash, side, LabUi::Bad(), nullptr, true, !hasMovie || busy || off)) {
        manager.ResetMovie();
    }
    LabUi::ItemTip((L("Reset movie") + "\n\n" +
        L("Deletes every recorded frame and returns to the base state. The base state itself is kept.")).c_str());

    if (manager.IsPlaying()) {
        if (LabUi::IconTextButton("##tas_stop", LabUi::Icon_Stop, L("Stop playback").c_str(), true)) {
            manager.StopPlayback();
        }
    } else {
        const std::string preview = L("Preview");
        // Filled with the accent only while it can be pressed: a filled button reads as "go".
        const bool previewOff = !hasMovie || busy || off;
        if (LabUi::IconTextButton("##tas_preview", LabUi::Icon_Play, preview.c_str(), !previewOff, previewOff)) {
            manager.StartPlayback(false);
        }
        LabUi::ItemTip(L("Restores the base state, plays the whole combo, then freezes on the last frame so you can keep adding to it.").c_str());

        const std::string presentation = L("Presentation");
        FlowSameLine(IconTextWidth(presentation));
        if (LabUi::IconTextButton("##tas_present", LabUi::Icon_Film, presentation.c_str(), false, !hasMovie || busy || off)) {
            manager.StartPlayback(true);
        }
        LabUi::ItemTip(L("For recording video: hides this window, holds neutral for 60 frames, plays the combo, then holds neutral for 240 frames. Press the TAS parse hotkey to stop it early.").c_str());
    }

    const std::string resume = L("Resume game");
    FlowSameLine(ButtonWidth(resume));
    if (LabUi::Button(resume.c_str())) {
        manager.ResumeGame();
    }
    LabUi::ItemTip(L("Unfreezes the match so you can move around normally. The movie is kept.").c_str());

    bool autoLoad = manager.IsAutoLoadAfterPlayback();
    if (LabUi::OptionSwitch("##tas_autoload", &autoLoad, L("Return to base state when playback finishes").c_str(), nullptr,
        L("After a preview ends, jump straight back to the start of the combo instead of staying on the final frame.").c_str())) {
        manager.SetAutoLoadAfterPlayback(autoLoad);
    }
    LabUi::EndCard();
}

void TasWindow::DrawFileSection(TasManager& manager) {
    const float em = LabUi::Em();
    LabUi::BeginCard("##tas_file");

    LabUi::CardTitle(L("Movie file").c_str());
    LabUi::ItemTip((L("Save the combo to a .txt file in the game folder, or load one back.") + "\n\n" +
        L("Movies are plain text. They store the inputs only, not the base state.")).c_str());

    const bool dialogBusy = NativeFileDialog::IsOpen();
    const std::string load = L("Load from file");
    const std::string save = L("Save to file");
    LabUi::SameLineRight(IconTextWidth(load) + 6.0f * em + IconTextWidth(save));
    if (LabUi::IconTextButton("##tas_load", LabUi::Icon_Import, load.c_str(), false, dialogBusy || manager.IsPlaybackRunning())) {
        NativeFileDialog::Request request;
        request.title = L("Load TAS movie");
        request.filters.push_back({ L("TAS Movie (*.txt)"), "*.txt" });
        request.defaultExtension = "txt";
        request.contextId = kFileDialogLoadMovie;
        NativeFileDialog::Open(kFileDialogOwner, request);
    }
    LabUi::ItemTip(L("A movie file does not contain the base state. Save a matching one after loading.").c_str());
    ImGui::SameLine(0.0f, 6.0f * em);
    if (LabUi::IconTextButton("##tas_save", LabUi::Icon_Export, save.c_str(), false, dialogBusy || manager.GetFrameCount() == 0)) {
        NativeFileDialog::Request request;
        request.save = true;
        request.title = L("Save TAS movie");
        request.filters.push_back({ L("TAS Movie (*.txt)"), "*.txt" });
        request.defaultExtension = "txt";
        request.initialPath = NextTasFileName();
        request.contextId = kFileDialogSaveMovie;
        NativeFileDialog::Open(kFileDialogOwner, request);
    }
    LabUi::ItemTip(L("Movies are plain text. They store the inputs only, not the base state.").c_str());

    LabUi::OptionCheck("##tas_conditions", &m_includeInitialConditions, L("Include initial conditions").c_str(), nullptr,
        L("Writes the characters and starting positions into the file as a comment, so you can tell later what the combo was built on.").c_str());
    if (dialogBusy) {
        LabUi::Hint(L("Waiting for the file picker...").c_str());
    }
    LabUi::EndCard();
}

void TasWindow::DrawFooter(TasManager& manager) {
    // What the last action said, then the way out at the right end.
    const std::string exitLabel = L("Exit TAS mode");
    const float exitWidth = ButtonWidth(exitLabel);
    const float textWidth = ImGui::GetContentRegionAvail().x - exitWidth - 12.0f * LabUi::Em();
    const ImVec2 start = ImGui::GetCursorPos();

    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + (std::max)(80.0f, textWidth));
    if (!manager.GetError().empty()) {
        ImGui::AlignTextToFramePadding();
        ColouredWrapped(LabUi::Bad(), manager.GetError());
    } else if (!manager.GetStatus().empty()) {
        ImGui::AlignTextToFramePadding();
        ColouredWrapped(LabUi::Faint(), manager.GetStatus());
    }
    ImGui::PopTextWrapPos();
    const ImVec2 end = ImGui::GetCursorPos();

    ImGui::SetCursorPos(ImVec2(start.x + ImGui::GetContentRegionAvail().x - exitWidth, start.y));
    if (LabUi::Button(exitLabel.c_str())) {
        manager.Exit();
        Close();
    }
    LabUi::ItemTip(L("Leaves TAS mode and closes the editor. The match goes back to normal.").c_str());
    // Below whichever was taller, the message or the button. A long status (a loaded movie's
    // name wraps to two lines) is taller: move to the message's bottom edge and close the move
    // with an item. ImGui 1.92 asserts at End() when SetCursorPos is the last thing that
    // extends the window ("SetCursorPos extends boundaries"), every frame the message shows.
    if (end.y > ImGui::GetCursorPosY()) {
        ImGui::SetCursorPosY(end.y - ImGui::GetStyle().ItemSpacing.y);
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
    }
}

void TasWindow::CommitTypedInput(TasManager& manager, int frameCount) {
    manager.SetInputText(TextOrNeutral(m_p1Input), TextOrNeutral(m_p2Input));
    manager.EditAndAdvanceFrames(frameCount);
}

void TasWindow::DrawInsertWarningPopup(TasManager& manager) {
    const float em = LabUi::Em();
    ImGui::SetNextWindowSize(ImVec2(420.0f * em, 0.0f), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal("##tas_insert_warning", nullptr,
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar)) {
        return;
    }

    const size_t playhead = manager.GetCursor();
    const size_t count = manager.GetFrameCount();
    const unsigned int discarded = static_cast<unsigned int>(count > playhead ? count - playhead : 0);

    ImGui::TextUnformatted(L("Overwrite the rest of the combo?").c_str());
    ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
    ImGui::TextWrapped(Messages.You_are_at_frame_u_of_u_Committing_here_replaces_the_u_frames_after_it(),
        static_cast<unsigned int>(playhead), static_cast<unsigned int>(count), discarded);
    LabUi::Hint(L("This is how re-recording works: the new input becomes the end of the combo.").c_str());
    ImGui::Dummy(ImVec2(0.0f, 4.0f * em));

    const std::string overwrite = L("Overwrite");
    const std::string cancel = L("Cancel");
    ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - (ButtonWidth(overwrite) + 6.0f * em + ButtonWidth(cancel)));
    if (LabUi::Button(cancel.c_str())) {
        m_pendingCommitFrames = 0;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine(0.0f, 6.0f * em);
    if (LabUi::Button(overwrite.c_str(), true)) {
        CommitTypedInput(manager, m_pendingCommitFrames);
        m_pendingCommitFrames = 0;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void TasWindow::DrawHelpPopup() const {
    const float em = LabUi::Em();
    ImGui::SetNextWindowSize(ImVec2(540.0f * em, 0.0f), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal("##tas_help", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar)) {
        return;
    }

    const auto heading = [&](const std::string& text) {
        ImGui::Dummy(ImVec2(0.0f, 3.0f * em));
        ImGui::TextColored(V4(LabUi::Accent()), "%s", text.c_str());
    };

    ImGui::TextUnformatted(L("How the TAS editor works").c_str());

    heading(L("Notation"));
    ImGui::TextWrapped("%s", L("Directions follow the numpad: 7 8 9 on the top row, 4 5 6 in the middle, 1 2 3 on the bottom, and 5 for neutral. Each digit is one frame, so 66 holds forward for two frames and 656 is a dash.").c_str());
    ImGui::TextWrapped("%s", L("A B C D attach to the direction immediately before them: 623C is three frames, the last of them 3 with C held. ap is the taunt button, so 5ap is a neutral taunt. Spaces, commas and dashes are ignored, so 236 - 236C reads the same as 236236C.").c_str());
    ImGui::TextWrapped("%s", L("360 and 720 are shorthand for full circles: 360 is 412369874 and 720 is 41236987412369874, so 360A is a 360 super with A on its last frame.").c_str());

    heading(L("Building a combo"));
    ImGui::TextWrapped("%s", L("1. Set the match up the way the combo should start and save a base state.").c_str());
    ImGui::TextWrapped("%s", L("2. Type a command and press Commit. The frames are added to the timeline and played.").c_str());
    ImGui::TextWrapped("%s", L("3. Repeat. Use Advance to wait a number of frames without pressing anything.").c_str());
    ImGui::TextWrapped("%s", L("4. If a frame was wrong, press Rewind or click that frame in the timeline, then commit the replacement.").c_str());
    LabUi::Hint(L("Rewinding deletes every frame after the point you go back to. That is what makes it a re-record rather than an undo.").c_str());

    heading(L("Recording instead of typing"));
    ImGui::TextWrapped("%s", L("Press Record on the P1 or P2 row to play that player yourself. The match runs while you do, and Stop turns what you played into notation in that row's box - it is not committed, so you can fix a frame or two first and then press Commit like anything else you typed.").c_str());
    ImGui::TextWrapped("%s", L("Stopping puts the match back where the editor was, and the other player holds whatever its own box says while you record, so a capture plays back the way it was made.").c_str());

    heading(L("Hotkeys"));
    ImGui::TextWrapped("%s", L("The three TAS hotkeys can be rebound in the Hotkeys section of the Settings.ini window. They do nothing while you are typing in a text field.").c_str());
    const struct { HotkeyManager::Action action; const char* text; } keys[] = {
        { HotkeyManager::Hotkey_TasParse, "Parse: reads the text fields into the queue." },
        { HotkeyManager::Hotkey_TasAdvance, "Step forward: same as Advance." },
        { HotkeyManager::Hotkey_TasRewind, "Step back: same as Rewind." },
    };
    for (const auto& key : keys) {
        const std::string name = HotkeyText(key.action);
        LabUi::KeyTag(name.c_str());
        ImGui::SameLine(0.0f, 8.0f * em);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(L(key.text).c_str());
    }

    ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
    const std::string close = L("Close");
    ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - ButtonWidth(close));
    if (LabUi::Button(close.c_str(), true)) {
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// --- playback mode -------------------------------------------------------------------
//
// A recording slot edited with the same list as a TAS movie. There is no match involved, so
// there is no transport, no base state and no second player; everything else is the shared
// editor view, which the playback library hosts too.

void TasWindow::DrawPlaybackMode() {
    LabUi::Scope look;   // the mod's current look (cards, buttons), like the pages around it
    switch (m_playbackEditor.Draw()) {
    case TasPlaybackEditorView::Outcome::Closed:
        LeavePlaybackMode();
        Close();
        break;
    case TasPlaybackEditorView::Outcome::Saved:
        // A slot write lands immediately; there is nothing above this to hand it to, so the
        // editor simply stays open on what was just saved.
        break;
    default:
        break;
    }
}
