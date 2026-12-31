#include "Overlay/Seasonal.h"
#include "ScrWindow.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/Window/ReplayExtrasWindow.h"

#include "Overlay/Widget/HotkeyBindWidget.h"

#include "Overlay/Window/TasWindow.h"
#include "Game/Scr/ScrStateNames.h"
#include "Overlay/Window/DummyActionsPanel.h"
#include "Game/Playbacks/DummyActionManager.h"

#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/NativeFileDialog.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/TrainingSide.h"
#include "Game/characters.h"
#include "Game/ReplayStates/FrameState.h"
#include "Game/ReplayFiles/ReplayFile.h"
#include "Game/ReplayFiles/ReplayList.h"
#include "Game/ReplayFiles/ReplayFileManager.h"
#include "Game/Menus/TrainingSetupMenu.h"
#include "Game/ScenesManager/ScenesManager.h"
#include "Game/TasManager.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Overlay/WindowManager.h"
#include "Overlay/Window/HitboxOverlay.h"
#include "Overlay/imgui_utils.h"
#include "Psapi.h"
#include <ctime>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <array>
#include "Core/info.h"
#include <windows.h>
#include "Game/Playbacks/PlaybackManager.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/ReplayTakeover/ReplayTakeoverFeatureFlags.h"
#include "Hooks/hooks_battle_input.h"
#include "Hooks/hooks_system_input.h"
#include "Core/logger.h"
#include "Overlay/imgui_utils.h"
#include <cstdlib>
#include <ctime>
#include <algorithm>
#include "Game/TrainingTools.h"
#include "Network/TestLink.h"




void ScrWindow::Draw()
{
    if (m_showDemoWindow)
    {
        ImGui::ShowDemoWindow(&m_showDemoWindow);
    }
    // Everything this window used to host now lives in the mod menu's Training, Replays and
    // Online pages, which call the section bodies below directly. The window itself is kept
    // only as the owner of that state; nothing opens it any more.
    ImGui::TextWrapped("%s", L("These tools moved into the mod menu.").c_str());
}
void ScrWindow::DrawComboDataButton() {
    if (ImGui::Button("Combo Data"))
    {
        ScrWindow::m_pWindowContainer->GetWindow(WindowType_ComboData)->ToggleOpen();
    }
    ImGui::ShowHelpMarkerSameLine(Messages.Combo_data_button_tooltip());
}
void ScrWindow::DrawReplayPlaybackCaptureBody(const char* idScope, bool compact)
{
    static const char* kToken = "ScrWindowReplayCapture";
    // Visible label before ##, host-unique id after it, so two hosts drawing this in one
    // frame do not both claim the same modal.
    const std::string whosePopupId = L("Capture whose inputs?") + std::string("##") + (idScope ? idScope : "");
    static std::vector<char> s_captured;
    static char s_capturedFacing = 0;
    static std::string s_status;

    UnlimitedPlaybackManager& mgr = UnlimitedPlaybackManager::Instance();

    const bool inReplayMatch =
        g_gameVals.pGameMode && g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_ReplayTheater) &&
        (*g_gameVals.pGameState == GameState_InMatch);
    const bool busy = NativeFileDialog::IsOpen();

    const std::string captureTip =
        L("Records one player's inputs from the replay as it plays, then saves them as a playback file. Start it where you want the capture to begin and stop it where you want it to end.");

    if (!mgr.IsReplayRecording())
    {
        // One button in a compact host, its record dot in red; the explanation is its hover,
        // and while it cannot be pressed the hover says why. The "(while watching a replay)"
        // aside is dropped, because that is what the greyed-out button already says.
        if (compact)
        {
            if (ReplayExtras::ToolButton("##capture", LabUi::Icon_Record, L("Capture inputs").c_str(),
                    LabUi::Bad(), false, !inReplayMatch || busy))
            {
                ImGui::OpenPopup(whosePopupId.c_str());
            }
            LabUi::ItemTip(inReplayMatch
                ? captureTip.c_str()
                : L("Open a replay to capture a stretch of it.").c_str());
        }
        else
        {
            ImGui::BeginDisabled(!inReplayMatch || busy);
            if (ImGui::Button(L("Capture playback from replay").c_str()))
            {
                ImGui::OpenPopup(whosePopupId.c_str());
            }
            ImGui::EndDisabled();
            ImGui::ShowHelpMarkerSameLine(captureTip.c_str());

            if (!inReplayMatch)
            {
                const std::string note = L("(while watching a replay)");
                ImGui::SameLineOrWrap(ImGui::CalcTextSize(note.c_str()).x);
                ImGui::TextDisabled("%s", note.c_str());
            }
        }

        const ImVec2 display = ImGui::GetIO().DisplaySize;
        if (display.x > 0.0f && display.y > 0.0f)
        {
            ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
        if (ImGui::BeginPopupModal(whosePopupId.c_str(), nullptr,
                ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextUnformatted(
                L("Recording starts now and runs until you stop it.").c_str());
            ImGui::VerticalSpacing(6);
            if (LabUi::Button(L("Player 1").c_str(), true))
            {
                if (mgr.StartReplayRecording(true)) { s_status.clear(); }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (LabUi::Button(L("Player 2").c_str(), true))
            {
                if (mgr.StartReplayRecording(false)) { s_status.clear(); }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (LabUi::Button(L("Cancel").c_str()))
            {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (!compact && !s_status.empty())
        {
            ImGui::TextDisabled("%s", s_status.c_str());
        }
    }
    else
    {
        bool stopPressed = false;
        bool cancelPressed = false;
        if (compact)
        {
            // Row 1 of two: a red record dot, what is being recorded, and since when.
            const float em = LabUi::Em();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float h = ImGui::GetFrameHeight();
            LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Record,
                ImVec2(at.x + 7.0f * em, at.y + h * 0.5f), 12.0f * em, LabUi::Bad());
            ImGui::Dummy(ImVec2(14.0f * em, h));
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
            ImGui::TextUnformatted(L("Capturing").c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", FormatText(L("%s, from frame %d").c_str(),
                mgr.IsReplayRecordingAsP1() ? L("Player 1").c_str() : L("Player 2").c_str(),
                mgr.GetReplayRecordingStartFrame()).c_str());

            // Row 2: save it (the main action) or throw it away.
            stopPressed = ReplayExtras::ToolButton("##capture_stop", LabUi::Icon_Stop,
                L("Stop and Save...").c_str(), LabUi::Text(), true, busy);
            LabUi::ItemTip(L("Stops recording and asks where to save the captured inputs as a playback file.").c_str());
            ImGui::SameLine();
            cancelPressed = ReplayExtras::ToolButton("##capture_cancel", LabUi::Icon_Close,
                L("Cancel").c_str(), LabUi::Soft());
            LabUi::ItemTip(L("Throws the capture away and stops recording.").c_str());
        }
        else
        {
            ImGui::TextDisabled(L("Recording %s inputs from frame %d...").c_str(),
                mgr.IsReplayRecordingAsP1() ? "P1" : "P2",
                mgr.GetReplayRecordingStartFrame());

            ImGui::BeginDisabled(busy);
            stopPressed = ImGui::Button(L("Stop and Save...").c_str());
            ImGui::EndDisabled();
            ImGui::SameLine();
            cancelPressed = ImGui::Button(L("Cancel").c_str());
        }

        if (stopPressed && !busy)
        {
            // Stopped here, not after the picker answers: the replay keeps playing while a
            // dialog is up, so the captured range would grow by however long the user spent
            // typing a filename.
            if (mgr.StopReplayRecordingToBuffer(&s_captured, &s_capturedFacing))
            {
                NativeFileDialog::Request request;
                request.save = true;
                request.title = L("Save the captured playback");
                request.filters.push_back({ L("Playback file"), "*.playback" });
                request.defaultExtension = "playback";
                request.initialPath = "replay_capture.playback";
                if (!NativeFileDialog::Open(kToken, request))
                {
                    s_status = L("Could not open the save dialog. The capture was kept.");
                }
            }
            else
            {
                s_status = L("Nothing was captured.");
            }
        }
        else if (cancelPressed)
        {
            mgr.CancelReplayRecording();
            s_captured.clear();
        }
    }

    // The picker answers on a later frame; the capture is already in hand by then.
    NativeFileDialog::Result result;
    if (NativeFileDialog::Consume(kToken, &result))
    {
        if (result.accepted && !s_captured.empty())
        {
            if (PlaybackManager::save_playback_to_path(result.path, s_captured, s_capturedFacing))
            {
                s_status = FormatText(L("Saved %u frames.").c_str(),
                    static_cast<unsigned int>(s_captured.size()));
                LOG(1, "[ReplayCapture] wrote %u frames to '%s'\n",
                    static_cast<unsigned int>(s_captured.size()), result.path.c_str());
            }
            else
            {
                s_status = L("That playback could not be saved.");
                LOG(2, "[ReplayCapture] failed to write '%s'\n", result.path.c_str());
            }
        }
        else if (!result.accepted)
        {
            s_status = L("Save cancelled - the capture was discarded.");
        }
        s_captured.clear();
    }
}

namespace
{
    // Owner token for this pair of pickers, so a result here is never confused with the
    // library window's own dialogs.
    const char* kTransferToken = "ScrWindowPlaybackTransfer";
    // contextId, handed back with the result, says which of the two flows answered.
    const int kImportPick = 0;
    const int kExportPick = 1;

    int s_slot = 1;
    bool s_openImportSlot = false;
    bool s_openExportSlot = false;
    bool s_openEditSlot = false;
    std::vector<char> s_importFrames;
    char s_importFacing = 0;
    std::string s_importName;
    std::string s_transferStatus;
}

// Which character each recording slot was recorded on (the game does not keep it): noted when
// a slot's contents change in training (the dummy, P2, is who records), with a fingerprint of
// the recording, so a note never outlives what it was about. BBCF_IM/slot_characters.ini.
namespace
{
    struct SlotNote { uint32_t sum = 0; size_t frames = 0; int character = -1; };
    SlotNote g_slotNotes[4];
    bool g_slotNotesLoaded = false;

    uint32_t SlotSum(const std::vector<char>& b)
    {
        uint32_t h = 2166136261u;
        for (char c : b) h = (h ^ (uint8_t)c) * 16777619u;
        return h ^ (uint32_t)b.size();
    }

    std::string SlotNotesPath() { return GamePath("BBCF_IM/slot_characters.ini"); }

    void LoadSlotNotes()
    {
        if (g_slotNotesLoaded) return;
        g_slotNotesLoaded = true;
        std::ifstream f(utf8_to_utf16(SlotNotesPath()));
        int slot = 0; unsigned long sum = 0, frames = 0; int character = -1; char bar;
        while (f >> slot >> bar >> sum >> bar >> frames >> bar >> character)
            if (slot >= 1 && slot <= 4) g_slotNotes[slot - 1] = { (uint32_t)sum, (size_t)frames, character };
    }

    void SaveSlotNotes()
    {
        std::ofstream f(utf8_to_utf16(SlotNotesPath()), std::ios::trunc);
        for (int i = 0; i < 4; ++i)
            if (g_slotNotes[i].character >= 0)
                f << (i + 1) << "|" << g_slotNotes[i].sum << "|" << g_slotNotes[i].frames << "|" << g_slotNotes[i].character << "\n";
    }
}

// The character slot `slot` (1-4) was recorded on, or -1 when not known.
int ScrWindow::SlotCharacter(int slot)
{
    LoadSlotNotes();
    if (slot < 1 || slot > 4) return -1;
    const std::vector<char> buf = playback_manager.slots[slot - 1].get_slot_buffer();
    const SlotNote& n = g_slotNotes[slot - 1];
    return !buf.empty() && n.sum == SlotSum(buf) ? n.character : -1;
}

void ScrWindow::TrackSlotCharacters()
{
    LoadSlotNotes();
    static int s_tick = 0;
    if (++s_tick % 30 != 0) return;   // twice a second is plenty
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training || g_interfaces.player2.IsCharDataNullPtr()) return;
    const int dummy = g_interfaces.player2.GetData()->charIndex;
    bool changed = false;
    static bool s_seen[4] = {};   // watched this session (an empty slot counts: what comes next is recorded here)
    for (int i = 0; i < 4; ++i)
    {
        const std::vector<char> buf = playback_manager.slots[i].get_slot_buffer();
        if (buf.empty()) { s_seen[i] = true; continue; }
        const uint32_t sum = SlotSum(buf);
        SlotNote& n = g_slotNotes[i];
        if (n.sum == sum) continue;
        // New contents. A slot first seen with something already in it (recorded before the
        // mod knew) stays unknown rather than guessed; one that changes while we watch was
        // just recorded (or loaded) here, by the dummy.
        n = { sum, buf.size(), s_seen[i] ? dummy : -1 };
        changed = true;
        s_seen[i] = true;
    }
    if (changed) SaveSlotNotes();
}

void ScrWindow::RequestPlaybackTransfer(int which)
{
    const bool inTraining = g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
    if (!inTraining || NativeFileDialog::IsOpen())
        return;
    if (which == 0)
    {
        NativeFileDialog::Request request;
        request.title = L("Choose a playback file to import");
        request.filters.push_back({ L("Playback file"), "*.playback" });
        request.defaultExtension = "playback";
        request.contextId = kImportPick;
        NativeFileDialog::Open(kTransferToken, request);
    }
    else if (which == 1)
        s_openExportSlot = true;
    else if (which == 2)
        s_openEditSlot = true;   // opened from DrawPlaybackTransferPopups (it has the window list)
}

const std::string& ScrWindow::PlaybackTransferStatus()
{
    return s_transferStatus;
}

void ScrWindow::DrawPlaybackTransferPopups()
{
    std::string& s_status = s_transferStatus;
    const char* kToken = kTransferToken;
    // Both pickers answer here, on a later frame, because the dialog runs on its own thread.
    NativeFileDialog::Result result;
    if (NativeFileDialog::Consume(kToken, &result) && result.accepted)
    {
        if (result.contextId == kImportPick)
        {
            // Read and checked BEFORE asking which slot, so an unreadable file is refused
            // rather than being turned into a slot choice that then fails.
            if (PlaybackManager::load_playback_from_path(result.path, &s_importFrames, &s_importFacing))
            {
                const size_t at = result.path.find_last_of("/\\");
                s_importName = at == std::string::npos ? result.path : result.path.substr(at + 1);
                s_openImportSlot = true;
                s_status.clear();
            }
            else
            {
                s_status = L("That file could not be read as a playback.");
                LOG(2, "[PlaybackTransfer] import failed to read '%s'\n", result.path.c_str());
            }
        }
        else if (result.contextId == kExportPick)
        {
            std::vector<char> trimmed = playback_manager.slots[s_slot - 1].get_slot_buffer();
            const char facing = playback_manager.slots[s_slot - 1].get_facing_direction();
            if (PlaybackManager::save_playback_to_path(result.path, trimmed, facing))
            {
                s_status = FormatText(L("Exported slot %d, %u frames.").c_str(),
                    s_slot, static_cast<unsigned int>(trimmed.size()));
            }
            else
            {
                s_status = L("That playback could not be saved.");
                LOG(2, "[PlaybackTransfer] export failed to write '%s'\n", result.path.c_str());
            }
        }
    }

    const auto drawSlotChooser = [this](const char* title, const char* prompt, int* slot, const char* goLabel, bool emptyOk) -> int {
        // Returns 1 to go ahead, -1 to cancel, 0 while still open. The four slots as cards,
        // each with what it holds; double-click one to go ahead with it.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        if (display.x > 0.0f && display.y > 0.0f)
        {
            ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
        LabUi::Scope look;
        ImGui::SetNextWindowBgAlpha(0.98f);
        if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
        {
            return 0;
        }
        const float em = LabUi::Em();
        int answer = 0;
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", title);
        ImGui::TextDisabled("%s", prompt);
        ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
        // Wide enough for "1024 frames (17.1 s)", with the recorded character's sprite on the left.
        const float pic = 48.0f * em;
        const float cardW = (std::max)(150.0f * em, ImGui::CalcTextSize("0000 frames (00.0 s)").x + pic + 26.0f * em), cardH = 64.0f * em;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (int i = 1; i <= 4; ++i)
        {
            if (i > 1) { ImGui::SameLine(0.0f, 6.0f * em); }
            const size_t frames = playback_manager.slots[i - 1].get_slot_buffer().size();
            const bool usable = emptyOk || frames > 0;
            ImGui::PushID(i);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const bool pressed = ImGui::InvisibleButton("##slotcard", ImVec2(cardW, cardH));
            const bool hovered = ImGui::IsItemHovered();
            const bool on = *slot == i;
            draw->AddRectFilled(p, ImVec2(p.x + cardW, p.y + cardH), on ? LabUi::Accent(0.30f) : hovered && usable ? LabUi::RowHover() : LabUi::Row(), 7.0f * em);
            if (on) draw->AddRect(p, ImVec2(p.x + cardW, p.y + cardH), LabUi::Accent(), 7.0f * em, 0, 1.5f * em);
            const int character = frames ? SlotCharacter(i) : -1;
            float tx = p.x + 10.0f * em;
            if (character >= 0)
            {
                CharacterIcon::Draw(draw, character, ImVec2(p.x + 6.0f * em, p.y + 6.0f * em), ImVec2(p.x + 6.0f * em + pic, p.y + cardH - 6.0f * em));
                tx = p.x + pic + 14.0f * em;
            }
            const std::string name = FormatText(L("Slot %d").c_str(), i);
            const float textTop = p.y + (cardH - ImGui::GetTextLineHeight() * 2.0f - 6.0f * em) * 0.5f;
            draw->AddText(ImVec2(tx, textTop), usable ? LabUi::Text() : LabUi::Faint(), name.c_str());
            const std::string what = frames == 0 ? L("empty")
                : FormatText(L("%u frames (%.1f s)").c_str(), static_cast<unsigned int>(frames), frames / 60.0);
            draw->AddText(ImVec2(tx, textTop + ImGui::GetTextLineHeight() + 6.0f * em), frames ? LabUi::Soft() : LabUi::Faint(), what.c_str());
            if (pressed && usable) *slot = i;
            if (hovered && usable && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) { *slot = i; answer = 1; }
            if (hovered && !usable) ImGui::SetTooltip("%s", L("Nothing recorded in this slot.").c_str());
            ImGui::PopID();
        }
        ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
        const bool chosenUsable = emptyOk || playback_manager.slots[*slot - 1].get_slot_buffer().size() > 0;
        if (LabUi::Button(goLabel, true, !chosenUsable)) { answer = 1; }
        ImGui::SameLine(0.0f, 6.0f * em);
        if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape)) { answer = -1; }
        if (answer != 0) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return answer;
    };

    const std::string importTitle = L("Import into which slot?");
    if (s_openImportSlot)
    {
        ImGui::OpenPopup(importTitle.c_str());
        s_openImportSlot = false;
    }
    const int importAnswer = drawSlotChooser(importTitle.c_str(),
        s_importName.empty() ? L("Choose a slot.").c_str()
                             : FormatText(L("Loading '%s'.").c_str(), s_importName.c_str()).c_str(),
        &s_slot, L("Import").c_str(), true);
    if (importAnswer == 1)
    {
        playback_manager.load_into_slot(s_importFrames, s_importFacing, s_slot);
        s_status = FormatText(L("Imported '%s' into slot %d, %u frames.").c_str(),
            s_importName.c_str(), s_slot, static_cast<unsigned int>(s_importFrames.size()));
        LOG(1, "[PlaybackTransfer] imported '%s' into slot %d (%u frames)\n",
            s_importName.c_str(), s_slot, static_cast<unsigned int>(s_importFrames.size()));
        s_importFrames.clear();
    }
    else if (importAnswer == -1)
    {
        s_importFrames.clear();
    }

    // Edit goes straight into the editor (Kam 2026-12-15): its slot buttons pick the slot, so
    // a "which slot?" question before it was a click for nothing.
    if (s_openEditSlot)
    {
        s_openEditSlot = false;
        if (auto* editor = ScrWindow::m_pWindowContainer->GetWindow<TasWindow>(WindowType_Tas))
            s_status = editor->OpenPlaybackSlot(s_slot < 1 || s_slot > 4 ? 1 : s_slot) ? std::string()
                : L("That slot could not be opened for editing.");
    }

    // Export asks for the slot first, then where to put it.
    const std::string exportTitle = L("Export which slot?");
    if (s_openExportSlot)
    {
        ImGui::OpenPopup(exportTitle.c_str());
        s_openExportSlot = false;
    }
    if (drawSlotChooser(exportTitle.c_str(), L("Choose a slot to write out to a file.").c_str(), &s_slot, L("Export...").c_str(), false) == 1)
    {
        NativeFileDialog::Request request;
        request.save = true;
        request.title = L("Save the playback file");
        request.filters.push_back({ L("Playback file"), "*.playback" });
        request.defaultExtension = "playback";
        request.initialPath = FormatText("slot%d.playback", s_slot);
        request.contextId = kExportPick;
        NativeFileDialog::Open(kToken, request);
    }
}

bool ScrWindow::TasToolActive()
{
    return TasManager::Instance().IsActive();
}

void ScrWindow::ToggleTasTool()
{
    TasManager& tas = TasManager::Instance();
    if (tas.IsActive())
    {
        tas.Exit();
        ScrWindow::m_pWindowContainer->GetWindow(WindowType_Tas)->Close();
    }
    else
    {
        tas.Enter();
        if (tas.IsActive())
        {
            ScrWindow::m_pWindowContainer->GetWindow(WindowType_Tas)->Open();
        }
    }
}

std::string ScrWindow::TasToolError()
{
    TasManager& tas = TasManager::Instance();
    return tas.IsActive() ? std::string() : tas.GetError();
}

std::string ScrWindow::SnapshotUnavailableReason() const
{
    // Training only. Since 8.6 the keys work without the menu open, and nothing checked the
    // mode: F9 loaded a state in a versus match, which could undo a lost round in an offline
    // set (and would desync an online one).
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training)
        return L("Save states only work in training mode.");
    if (*(bbcf_base_adress + 0x8F7758) != 0)
        return L("You cannot use this feature while searching for a ranked match.");
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr())
        return L("You must be in a mode where state can be saved.");
    return std::string();
}

void ScrWindow::DrawInputBufferButton() {
    if (ImGui::Button("Input Buffer P1"))
    {
        ScrWindow::m_pWindowContainer->GetWindow(WindowType_InputBufferP1)->ToggleOpen();
    }
    ImGui::ShowHelpMarkerSameLine(Messages.Input_buffer_button_tooltip());
    ImGui::SameLineOrWrap(ImGui::ButtonWidth("Input Buffer P2"));
    if (ImGui::Button("Input Buffer P2"))
    {
        ScrWindow::m_pWindowContainer->GetWindow(WindowType_InputBufferP2)->ToggleOpen();
    }
    ImGui::ShowHelpMarkerSameLine(Messages.Input_buffer_button_tooltip());
}
void ScrWindow::RollWakeupType() {
    wakeup_needs_roll = false;
    std::vector<int> selected_index = {};
    for (int i = 0; i < kWakeupTypeCount; i++) {
        if (wakeup_types_selected[i]) {
            selected_index.push_back(i);
        }
    }
    wakeup_type = selected_index.empty() ? 0 : selected_index[std::rand() % selected_index.size()];
}

bool ScrWindow::s_emergencyTechOverridden = false;
int32_t ScrWindow::s_savedEmergencyTech = 0;

void ScrWindow::RestoreEmergencyTech() {
    if (!s_emergencyTechOverridden) {
        return;
    }
    TrainingSetupMenu* menu = (TrainingSetupMenu*)(GetBbcfBaseAdress() + 0x902BDC);
    menu->emergency_roll = s_savedEmergencyTech;
    s_emergencyTechOverridden = false;
}

void ScrWindow::check_wakeup_delay() {
    TrainingSetupMenu* menu = (TrainingSetupMenu*)(ScrWindow::bbcf_base_adress + 0x902BDC);
    if (wakeup_needs_roll) {
        RollWakeupType();
    }

    // The override owns the menu's Emergency Technical item (TRI_QuickUkemi: 0 off, 1 on,
    // 2 random): on when this knockdown's pick is Emergency, off otherwise so it cannot cut a
    // delayed wake-up short. The game decides it at landing, before DownLoop, which is why the
    // pick has to be made ahead of the knockdown. The menu's own value is kept and put back
    // when the override is switched off.
    if (!s_emergencyTechOverridden) {
        s_savedEmergencyTech = menu->emergency_roll;
        s_emergencyTechOverridden = true;
    }
    const bool emergencyPick = wakeup_type == kWakeupTypeEmergency;
    menu->emergency_roll = emergencyPick ? 1 : 0;

    auto current_action = std::string(TrainingSide::Dummy().GetData()->currentAction);

    // An emergency tech never reaches DownLoop, so the knockdown ends here instead: roll the
    // next pick on the way in.
    const bool in_ukemi = current_action.find("Ukemi") != std::string::npos;
    if (in_ukemi && !wakeup_in_ukemi_last) {
        wakeup_needs_roll = true;
    }
    wakeup_in_ukemi_last = in_ukemi;

    auto action_time = TrainingSide::Dummy().GetData()->actionTime;
    /*finds the random "skew" both for positiveand negative "skews".Yes I know this doesnt fit 
    the true statistical definition of skew but I couldn't think of a better name fuck off*/
    static int wakeup_delay_random_skew = 0;
    //this is necessary to make sure people dont get stuck in unreacheable action_times when changing the skew
    if (ScrWindow::wakeup_delay_skew_change_flag) {
        wakeup_delay_random_skew = 0;
        ScrWindow::wakeup_delay_skew_change_flag = false;
    }
    
    if (ScrWindow::wakeup_delay_skew && !wakeup_delay_random_skew) {
        wakeup_delay_random_skew = (std::rand() % std::abs(ScrWindow::wakeup_delay_skew))
                                                            * (ScrWindow::wakeup_delay_skew / std::abs(ScrWindow::wakeup_delay_skew));
    }
    //searches for CmnActFDownLoop and CmnActBDownLoop, this state after 10f is the one that allows for non emergency tech action
    auto wakeup_action_trigger_find = current_action.find("DownLoop");
    if (ScrWindow::wakeup_type
        && wakeup_action_trigger_find != std::string::npos
        && action_time == 10 + ScrWindow::wakeup_delay + wakeup_delay_random_skew) {
        // Emergency was picked but this knockdown did not allow it: get up neutral rather
        // than handing the game a wake-up value it does not have.
        menu->wake_up = emergencyPick ? 1 : wakeup_type;
        wakeup_delay_random_skew = 0;
        wakeup_needs_roll = true;
    }
    else {
        menu->wake_up = 0;
    }

}
// Body of "Training > Wake-up". The enable flag is a class member rather than a local
// static so Tick() can keep enforcing the override every frame: the section used to be
// permanently on screen inside the old States window, so nobody noticed that it only
// applied while it was being drawn. Now that it lives behind a menu page, it has to work
// with the menu closed.
bool ScrWindow::s_wakeupOverrideEnabled = false;

void ScrWindow::GetTrainingSetup(TrainingSetup* out) const
{
    if (!out) { return; }
    out->swapSidesOnReset = s_swapCoordsToggle;
    out->wakeupOverride = s_wakeupOverrideEnabled;
    out->wakeupDelay = wakeup_delay;
    out->wakeupSkew = wakeup_delay_skew;
    for (int i = 0; i < kWakeupTypeCount; ++i) { out->wakeupTypes[i] = wakeup_types_selected[i]; }
}

void ScrWindow::ApplyTrainingSetup(const TrainingSetup& setup)
{
    s_swapCoordsToggle = setup.swapSidesOnReset;
    s_wakeupOverrideEnabled = setup.wakeupOverride;
    wakeup_delay = (std::max)(0, (std::min)(39, setup.wakeupDelay));
    wakeup_delay_skew = (std::max)(-39, (std::min)(39, setup.wakeupSkew));
    // The skew's random pick is regenerated from scratch, as when the control changes it.
    wakeup_delay_skew_change_flag = true;
    for (int i = 0; i < kWakeupTypeCount; ++i) { wakeup_types_selected[i] = setup.wakeupTypes[i]; }
    // Picks again from the new set (nothing ticked = no override) before the next knockdown.
    RollWakeupType();
}

void ScrWindow::ApplySavedTrainingState(const std::vector<std::pair<std::string, std::string>>& saved)
{
    TrainingSetup setup;
    GetTrainingSetup(&setup);
    for (const auto& kv : saved)
    {
        const std::string& key = kv.first;
        const std::string& value = kv.second;
        if (key == "swapsides")            { setup.swapSidesOnReset = atoi(value.c_str()) != 0; }
        else if (key == "wakeupoverride")  { setup.wakeupOverride = atoi(value.c_str()) != 0; }
        else if (key == "wakeupdelay")     { setup.wakeupDelay = atoi(value.c_str()); }
        else if (key == "wakeupskew")      { setup.wakeupSkew = atoi(value.c_str()); }
        else if (key == "wakeuptypes")
        {
            for (int i = 0; i < kWakeupTypeCount; ++i) { setup.wakeupTypes[i] = i < (int)value.size() && value[i] == '1'; }
        }
        else if (key == "snapshotsetup")
        {
            const float seconds = static_cast<float>(atof(value.c_str()));
            wait_before_exec_s = seconds < 0.0f ? 0.0f : (seconds > 30.0f ? 30.0f : seconds);
        }
    }
    ApplyTrainingSetup(setup);
}

// Per-frame work that used to happen as a side effect of drawing the States window, and so
// must not depend on any menu page being visible.
void ScrWindow::Tick() {
    // The dummy's random wake-up/gap picks use std::rand; this used to be seeded the first
    // time the States window drew itself, which no longer happens.
    static bool random_seeded = false;
    if (!random_seeded) {
        std::srand(static_cast<unsigned int>(std::time(nullptr)));
        random_seeded = true;
    }

    WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
    if (!container)
        return;

    ScrWindow* self = container->GetWindow<ScrWindow>(WindowType_Scr);
    if (!self)
        return;

    // The switch lasts one visit to training: leaving the mode turns it off (TrainingTools.h).
    TrainingTools::TrackGameMode(g_gameVals.pGameMode ? *g_gameVals.pGameMode == GameMode_Training : false);
    self->TrackSlotCharacters();

    // The training setup is remembered across sessions (TrainingTools.h): loaded once, written
    // when it changes.
    {
        TrainingTools::Pairs state;
        TrainingSetup setup;
        self->GetTrainingSetup(&setup);
        state.push_back({ "swapsides", setup.swapSidesOnReset ? "1" : "0" });
        state.push_back({ "wakeupoverride", setup.wakeupOverride ? "1" : "0" });
        state.push_back({ "wakeupdelay", std::to_string(setup.wakeupDelay) });
        state.push_back({ "wakeupskew", std::to_string(setup.wakeupSkew) });
        std::string types;
        for (int i = 0; i < kWakeupTypeCount; ++i) { types += setup.wakeupTypes[i] ? '1' : '0'; }
        state.push_back({ "wakeuptypes", types });
        char snapshot[32];
        snprintf(snapshot, sizeof(snapshot), "%.2f", self->wait_before_exec_s);
        state.push_back({ "snapshotsetup", snapshot });
        TrainingTools::Update(state, [](const TrainingTools::Pairs& saved) {
            WindowContainer* c = WindowManager::GetInstance().GetWindowContainer();
            ScrWindow* scr = c ? c->GetWindow<ScrWindow>(WindowType_Scr) : nullptr;
            if (scr) { scr->ApplySavedTrainingState(saved); }
        });
    }

    // The training tools switch (TrainingTools.h): while it is off the override stands still.
    if (self->s_wakeupOverrideEnabled && TrainingTools::Enabled()
        && g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training
        && !g_interfaces.player1.IsCharDataNullPtr()
        && !g_interfaces.player2.IsCharDataNullPtr()) {
        self->check_wakeup_delay();
    }
    else {
        RestoreEmergencyTech();
    }

    // Only the countdown runs here. The hotkeys are polled from WindowManager::HandleButtons
    // instead, because WasPressed is an edge computed by HotkeyManager::Update and this
    // function runs before it - and, worse, keeps running when Render() bails out for the
    // Steam overlay or a minimized window, which would leave a stale press edge re-firing
    // every frame. The countdown does belong here: it clears isFrameFrozen, so it has to
    // keep advancing exactly in those cases.
    self->TickSetupDelay();
    UnlimitedPlaybackManager::Instance().TickLoopSetupFreeze();
    self->TickDummyActions();
    self->TickReplayTakeover();

    TickLocalReplayRedirect();
}

// The save-state controls live on a mod-menu page. Binding their hotkeys to the buttons
// meant a bind only worked while that page was on screen, and the setup-delay countdown -
// the thing that clears isFrameFrozen - only advanced while it was being drawn, so closing
// the menu mid-delay left the game frozen. Both now run from Tick() every frame.

SnapshotApparatus* ScrWindow::EnsureTrainingSnapshot()
{
    if (snap_apparatus == nullptr) {
        snap_apparatus = new SnapshotApparatus();
        snap_apparatus->ReserveSlots("training_states", 1);
    }
    else if (!snap_apparatus->check_if_valid(g_interfaces.player1.GetData(),
        g_interfaces.player2.GetData())) {
        delete snap_apparatus;
        snap_apparatus = new SnapshotApparatus();
        snap_apparatus->ReserveSlots("training_states", 1);
    }
    return snap_apparatus;
}

bool ScrWindow::HasTrainingSnapshot() const
{
    return snap_apparatus && snap_apparatus->snapshot_count != 0;
}

bool ScrWindow::HasReplayTakeoverSnapshot() const
{
    return snap_apparatus_takeover && snap_apparatus_takeover->snapshot_count > 0;
}

void ScrWindow::BeginSetupDelay(float seconds)
{
    if (seconds <= 0) {
        return;
    }
    g_gameVals.isFrameFrozen = true;
    is_setup_time_running = true;
    base_time = seconds;
    setup_delay_total = seconds;
    setup_delay_last_tick = GetTickCount64();
}

void ScrWindow::TickSetupDelay()
{
    if (!is_setup_time_running) {
        return;
    }

    // Wall-clock rather than ImGui's frame delta: this runs outside the draw pass, where
    // DeltaTime belongs to whatever frame ImGui last built. The game is frozen while the
    // delay runs, so a frame-count clock would not advance either.
    const unsigned long long now = GetTickCount64();
    if (setup_delay_last_tick != 0 && now > setup_delay_last_tick) {
        base_time -= (now - setup_delay_last_tick) / 1000.0f;
    }
    setup_delay_last_tick = now;

    if (base_time < 0) {
        g_gameVals.isFrameFrozen = false;
        is_setup_time_running = false;
    }
}

bool ScrWindow::GetSetupDelayCountdown(float* remaining, float* total) const
{
    if (!is_setup_time_running || setup_delay_total <= 0) {
        return false;
    }
    if (remaining) { *remaining = base_time; }
    if (total) { *total = setup_delay_total; }
    return true;
}

namespace
{
    // Dev builds, in a TestLink copy: "scr.ui setup" shows the save-state setup countdown for
    // five seconds, "scr.ui takeover" opens the takeover dialog where it is drawn (the Replay
    // tools window, in a replay or in training) - for screenshots of each.
    ULONGLONG g_devSetupUntil = 0;
    bool g_devTakeover = false;

    void RegisterScrDevCommands()
    {
#ifdef BBCF_DEV_TOOLS
        static bool s_registered = false;
        if (s_registered || !TestLink::TestCopy())
            return;
        s_registered = true;
        TestLink::RegisterCommand("scr.ui", [](const std::string& what) {
            if (what == "setup") g_devSetupUntil = GetTickCount64() + 5000;
            else if (what == "takeover") g_devTakeover = true;
        });
#endif
    }
}

void DrawSaveStateSetupDelayStandalone()
{
    RegisterScrDevCommands();
    WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
    if (!container) {
        return;
    }
    ScrWindow* scr = container->GetWindow<ScrWindow>(WindowType_Scr);
    if (!scr) {
        return;
    }
    // "scr.ui takeover" outside a replay: the dialog drawn from here, with nothing to open it.
    static bool s_devTakeoverHost = false;
    if (g_devTakeover) {
        s_devTakeoverHost = !g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
    }
    if (s_devTakeoverHost) {
        const bool opening = g_devTakeover;
        scr->DrawTakeoverSetupModal("##takeover_setup_dev");
        if (!opening && !ImGui::IsPopupOpen("##takeover_setup_dev")) {
            s_devTakeoverHost = false;
        }
    }

    float remaining = 0.0f;
    float total = 0.0f;
    if (!scr->GetSetupDelayCountdown(&remaining, &total)) {
        if (GetTickCount64() >= g_devSetupUntil) {
            return;
        }
        total = 5.0f;
        remaining = (g_devSetupUntil - GetTickCount64()) / 1000.0f;
    }

    // Not a modal. A focused ImGui window sets WantCaptureKeyboard, which freezes the game's
    // keyboard state, and the whole point of this pause is to get your hands into position.
    // A card high on the screen (2026-12-16 restyle): a pause mark, what is happening, the
    // seconds left in large type, and a bar that empties as the time runs out.
    LabUi::Scope look;
    const float em = LabUi::Em();
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.3f),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(360.0f * em, 0.0f), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f * em);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel(0.96f)));
    const bool visible = ImGui::Begin("##savestate_setup_delay", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
    if (visible) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float side = 30.0f * em;
        const float lineH = ImGui::GetTextLineHeight();
        draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Field(), 32);
        LabUi::DrawIcon(draw, LabUi::Icon_Pause, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 14.0f * em, LabUi::Accent());
        const float tx = p.x + side + 10.0f * em;
        const float ty = p.y + (side - lineH * 2.0f - 2.0f * em) * 0.5f;
        // The seconds, large, at the right.
        const std::string secs = FormatText("%.1fs", remaining);
        ImFont* font = ImGui::GetFont();
        const float big = ImGui::GetFontSize() * 1.6f;
        const ImVec2 size = font->CalcTextSizeA(big, FLT_MAX, 0.0f, secs.c_str());
        draw->AddText(font, big, ImVec2(p.x + w - size.x, p.y + (side - size.y) * 0.5f), LabUi::Text(), secs.c_str());
        const float textRight = p.x + w - size.x - 10.0f * em;
        LabUi::TextEllipsis(draw, ImVec2(tx, ty), textRight, L("Get into position").c_str(), LabUi::Text());
        LabUi::TextEllipsis(draw, ImVec2(tx, ty + lineH + 2.0f * em), textRight, L("Paused after loading the state").c_str(), LabUi::Faint());
        // The bar.
        const float barY = p.y + side + 10.0f * em;
        const float barH = 4.0f * em;
        const float fraction = total > 0.0f ? (std::max)(0.0f, (std::min)(1.0f, remaining / total)) : 0.0f;
        draw->AddRectFilled(ImVec2(p.x, barY), ImVec2(p.x + w, barY + barH), LabUi::Field(), barH * 0.5f);
        if (fraction > 0.0f) {
            draw->AddRectFilled(ImVec2(p.x, barY), ImVec2(p.x + w * fraction, barY + barH), LabUi::Accent(), barH * 0.5f);
        }
        ImGui::Dummy(ImVec2(w, side + 10.0f * em + barH));
    }
    ImGui::End();
}

void ScrWindow::SaveTrainingState()
{
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        LOG(2, "[SaveState] refused: not in training mode\n");
        return;
    }
    if (*(bbcf_base_adress + 0x8F7758) != 0) {
        LOG(2, "[SaveState] save refused: searching for a ranked match\n");
        return;
    }
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        LOG(2, "[SaveState] save refused: char data not available\n");
        return;
    }
    LOG(2, "[SaveState] saving\n");

    SnapshotApparatus* apparatus = EnsureTrainingSnapshot();
    if (apparatus) {
        apparatus->save_snapshot(0);
    }
}

void ScrWindow::LoadTrainingState()
{
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        LOG(2, "[SaveState] refused: not in training mode\n");
        return;
    }
    if (*(bbcf_base_adress + 0x8F7758) != 0) {
        return;
    }
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        return;
    }
    if (!HasTrainingSnapshot()) {
        LOG(2, "[SaveState] load refused: nothing saved yet\n");
        return;
    }

    LOG(2, "[SaveState] loading\n");
    SnapshotApparatus* apparatus = EnsureTrainingSnapshot();
    if (apparatus) {
        apparatus->load_snapshot(0);
    }
    if (g_gameVals.pFrameCount) {
        g_gameVals.framesToReach = *g_gameVals.pFrameCount;
    }
    BeginSetupDelay(wait_before_exec_s);
}

namespace {

// The facing value the game will compare a playback slot's facing byte against.
//
// Worked out from the one place in the mod that has always got this right: Unlimited
// Playback's TryGetCurrentFacingLeft, which reads P2 - and in Unlimited Playback P2 is the
// dummy, i.e. the character the playback drives. So the comparison target is the character
// EXECUTING the playback, not the side the human is on.
//
// That distinction is invisible in ordinary training, where the human is always P1 and the
// dummy is always P2, and it is exactly what a takeover breaks: taking over as P2 flips the
// training side, so the playback now drives P1. Reading the human's side there gives the
// opposite answer, the game mirrors a stream that was already correct, and the playback
// comes out backwards. Reported 2026-09-21 with that precise setup - replay paused with P1
// on the right, taken over as P2 - and it is the whole of the old "Fix playback" button.
//
// facingLeft2 (CharData +0x2260) is the field annotated as the playback-flip comparand;
// facingLeft (+0x0264) is the fallback for the frames where it holds neither 0 nor 1, which
// is the same validation Unlimited Playback does.
int PlaybackFacingOf(const CharData* charData)
{
    if (!charData)
    {
        return 0;
    }
    int facing = charData->facingLeft2;
    if (facing != 0 && facing != 1)
    {
        facing = charData->facingLeft;
    }
    return facing != 0 ? 1 : 0;
}

// Whoever the replay is driving: the side you did NOT take over.
const CharData* ReplayDrivenCharData(bool asP1)
{
    return asP1 ? g_interfaces.player2.GetData() : g_interfaces.player1.GetData();
}

} // namespace

void ScrWindow::LoadReplayTakeoverState()
{
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        return;
    }
    if (!HasReplayTakeoverSnapshot()) {
        return;
    }
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        return;
    }
    // Only inside the takeover it was saved for. Pressed later in an ordinary Training match
    // (the takeover over, other characters), it put the replay's match back over this one:
    // another pair's character state restored into these, which crashed the game.
    if (!takeover_active) {
        LOG(1, "[Takeover] load ignored: no takeover running\n");
        return;
    }
    if (!snap_apparatus_takeover->check_if_valid(g_interfaces.player1.GetData(), g_interfaces.player2.GetData())) {
        LOG(1, "[Takeover] load ignored: the takeover point belongs to another match\n");
        return;
    }

    snap_apparatus_takeover->load_snapshot(0);

    // Decide the mirroring HERE, after the snapshot is back, rather than keeping whatever
    // was worked out when the takeover was first started. The facing byte a playback slot
    // carries is read against the side you are on, so the only value that can be right is
    // the one read from the state the playback is about to run against - and that state is
    // whatever load_snapshot just put back, not whatever was on screen when a button was
    // pressed several restarts ago.
    if (!facing_left_takeover_overridden)
    {
        facing_left_replay_takeover = PlaybackFacingOf(ReplayDrivenCharData(takeover_as_p1));
    }

    // The diagnostic line for the "playback comes out mirrored" reports. Everything the
    // decision is made from, so a DEBUG.txt says which of the inputs was wrong rather than
    // only that the answer was. Cheap: once per takeover load, not per frame.
    {
        const CharData* p1 = g_interfaces.player1.GetData();
        const CharData* p2 = g_interfaces.player2.GetData();
        LOG(1, "[Takeover] load: asP1=%d mirror=%d(override=%d) "
               "replayDrivenFacing=%d yourFacing=%d "
               "p1.facingLeft=%d p1.facingLeft2=%d p2.facingLeft=%d p2.facingLeft2=%d "
               "trainingSide=%d slotForP1=%d slotForP2=%d frames=%u\n",
            takeover_as_p1 ? 1 : 0,
            facing_left_replay_takeover,
            facing_left_takeover_overridden ? 1 : 0,
            // Both candidates, so one log line settles it if this is still wrong: the value
            // used is replayDrivenFacing, and the old broken behaviour was yourFacing.
            PlaybackFacingOf(ReplayDrivenCharData(takeover_as_p1)),
            PlaybackFacingOf(takeover_as_p1 ? p1 : p2),
            p1 ? (int)p1->facingLeft : -1, p1 ? (int)p1->facingLeft2 : -1,
            p2 ? (int)p2->facingLeft : -1, p2 ? (int)p2->facingLeft2 : -1,
            // Same three bytes SaveTakeoverInputBinding captures; spelled out here because
            // their named constants live further down the file.
            (int)(unsigned char)*(GetBbcfBaseAdress() + 0x891A38),
            (int)(unsigned char)*(GetBbcfBaseAdress() + 0x8929A4),
            (int)(unsigned char)*(GetBbcfBaseAdress() + 0x8929A8),
            (unsigned)replay_action_load.size());
    }

    playback_manager.load_into_slot(replay_action_load, facing_left_replay_takeover, 1);
    playback_manager.set_active_slot(1);
    playback_manager.set_playback_type(0); //forces playback type to be "normal" instead of "random"
    playback_manager.set_playback_position(0); //makes sure the playback is in frame zero
    playback_manager.set_playback_control(3); //activates the playback
    BeginSetupDelay(wait_before_exec_s2);
}

void ScrWindow::TickSaveStateHotkeys()
{
    // Latch only. See the header for why the work is not done from here.
    if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_SaveState)) {
        pending_save_state = true;
        LOG(2, "[SaveState] save requested by hotkey\n");
    }
    if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_LoadState)) {
        pending_load_state = true;
        LOG(2, "[SaveState] load requested by hotkey\n");
    }
    if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_LoadReplayState)) {
        pending_load_replay_state = true;
        LOG(2, "[SaveState] replay-takeover load requested by hotkey\n");
    }
}

void ScrWindow::RunPendingSaveStateRequests()
{
    // First: it ends with a state load of its own, which the block below then runs.
    if (pending_takeover_reconfigure >= 0) {
        const bool asP1 = pending_takeover_reconfigure == 0;
        pending_takeover_reconfigure = -1;
        ReconfigureReplayTakeover(asP1);
    }
    if (pending_save_state) {
        pending_save_state = false;
        SaveTrainingState();
    }
    if (pending_load_state) {
        pending_load_state = false;
        LoadTrainingState();
    }
    if (pending_load_replay_state) {
        pending_load_replay_state = false;
        LoadReplayTakeoverState();
    }
}

bool ScrWindow::s_swapCoordsToggle = false;

void ScrWindow::TickTrainingResetSwap() {
    // Holding a direction while pressing the reset bind, where that direction is set to
    // "Swap sides" (ResetLab*Action settings - Up by default), toggles the always-swap
    // ("P2 mode") checkbox, mirroring how the native reset treats directions: only what's
    // held at the PRESS moment matters, releasing during the fadeout is fine.
    //
    // The press edge is read here from the game's logical action words
    // (PollTrainingResetPressed). The DIRECTION is not read here at all: the
    // TrainingResetDirection hook (hooks_system_input.cpp) runs inside the game's own reset
    // step on the same frame, reads the direction with the game's own controller call, and
    // leaves its decision for ConsumeLastResetPressDecision. That hook is also what keeps
    // Down from resetting to the middle when it is the swap key.
    //
    // The toggle is then applied only when the reset actually executes (frame counter
    // drops), armed for a few seconds from the press: this keeps the visual change in
    // sync with the reset, and discards phantom presses (e.g. if some controller
    // object shares the action bit with pause, pausing never drops the counter, so an
    // armed press simply expires).
    //
    // Driven from EndScene (every rendered frame - the battle-frame-counter hook goes
    // idle during the reset limbo). EndScene also fires before the game resolves
    // g_gameVals' pointers (null until then), hence the guards.
    if (!g_gameVals.pGameMode || !g_gameVals.pGameState || !g_gameVals.pFrameCount) {
        return;
    }

    // In a training match only. gameMode stays Training on its character select, where the
    // timer below can read 5 with no characters built: the swap then wrote through a player
    // pointer that did not exist yet (Scumplank 2026-10-16, crash entering training with the
    // always-swap toggle left on).
    if (*g_gameVals.pGameMode != GameMode_Training || *g_gameVals.pGameState != GameState_InMatch) {
        return;
    }

    // *pFrameCount is not a battle frame counter. The GetFrameCounter hook sits in
    // FUN_004D2400, the tick of the game's one BG_EffectMikadoTokitome (vtable 0x947168) -
    // Izanami's time-stop background effect - and the "frame count" is that effect's
    // phase timer at +0x0C, with its phase at +0x08 (FUN_004D2350/2370/23E0/2400):
    //   5 = stopped     set with timer 0 by StopTimestopEffect (0x58F4D0), and by
    //                   FUN_005DA5C0 on every round start / training reset
    //   2 -> 3 = active set by TimestopEffect (0x58F610), timer 0, 2 becomes 3 next tick
    //   4 = fading out  set from 3 by EndTimestopEffect (0x58F390), timer 0
    //   1 = faded       set by the effect's own update once the fade-out finishes, timer 0
    //                   (seen in-game ~14 ticks after 4; it stays 1 until the next reset)
    // The timer runs every battle tick and is zeroed at every reset, which is why it works as
    // "frames since reset" - until Izanami stops time. Her time-stop supers restart it, and
    // when it reached 5 again the swap below teleported both characters mid-super.
    // So a drop only counts as a reset when the phase says so: only a reset lands in 5, so a
    // drop into any other phase is the effect starting, ending or finishing its fade, and a
    // drop into 5 out of an active time stop is her
    // StopTimestopEffect (Astral, Burst DD, other DD), unless a reset was pressed.
    const int phase = reinterpret_cast<const int*>(g_gameVals.pFrameCount)[-1];

    static int last_frame_count = -1;
    static int last_phase = -1;
    static ULONGLONG armed_at_ms = 0;
    static bool armed_swap = false;
    static bool last_drop_was_timestop = false;

    int current_frame_count = *g_gameVals.pFrameCount;

    // EndScene can run more than once per game tick (seen in a 4 GB mode session, two calls
    // ~12 ms apart on the same tick), so nothing here may assume one call per tick. The press
    // edge stays set for the whole tick, and the old code re-armed on every call: the first
    // call consumed the hook's verdict, the second found none and overwrote armed_swap with
    // false, so Up+reset never toggled.
    if (PollTrainingResetPressed()) {
        armed_at_ms = GetTickCount64();
    }
    // The direction was read by the TrainingResetDirection hook inside the game's own reset
    // step, with the game's own controller read; this is its verdict. It is taken whenever
    // the hook left one, which only happens on a reset press the game accepted, so it does
    // not depend on this call landing on the press edge. Without the hook (it failed to
    // install) there is no trustworthy direction, so no swap - the game then does exactly what
    // it always did.
    ResetLabDecision decision;
    if (ConsumeLastResetPressDecision(&decision)) {
        armed_at_ms = GetTickCount64();
        armed_swap = decision.swapSides;
    }

    if (last_frame_count != -1 && current_frame_count < last_frame_count) {
        constexpr ULONGLONG kArmWindowMs = 3000;
        const bool reset_pressed = armed_at_ms != 0 && GetTickCount64() - armed_at_ms <= kArmWindowMs;
        const bool timestop_phase = phase != 5;
        const bool timestop_cancelled = phase == 5 && (last_phase == 2 || last_phase == 3) && !reset_pressed;
        last_drop_was_timestop = timestop_phase || timestop_cancelled;

        if (last_drop_was_timestop) {
            LOG(1, "[ResetSwap] frame counter %d -> %d is the time-stop effect (phase %d -> %d), not a reset\n",
                last_frame_count, current_frame_count, last_phase, phase);
        }
        else {
            // The reset actually executed. Honor the direction captured at press time.
            if (reset_pressed && armed_swap) {
                s_swapCoordsToggle = !s_swapCoordsToggle;
                LOG(1, "[ResetSwap] swap-direction+reset detected - always-swap-coordinates toggled %s\n",
                    s_swapCoordsToggle ? "ON" : "OFF");
            }
            armed_at_ms = 0;
            armed_swap = false;
        }
    }

    const int previous_frame_count = last_frame_count;
    last_frame_count = current_frame_count;
    last_phase = phase;

    // Once per reset: when the timer reaches 5, not on every call that sees it there. Two
    // calls on the tick where it read 5 swapped twice, which put both characters back.
    const bool reached_swap_frame = current_frame_count >= 5
        && previous_frame_count >= 0 && previous_frame_count < 5;
    if (s_swapCoordsToggle && TrainingTools::Enabled() && reached_swap_frame && !last_drop_was_timestop) {
        LOG(1, "[ResetSwap] swapping sides after reset\n");
        ScrWindow::swap_character_coordinates();
    }
}

void ScrWindow::swap_character_coordinates() {
    CharData* p1 = g_interfaces.player1.GetData();
    CharData* p2 = g_interfaces.player2.GetData();
    if (p1 == nullptr || p2 == nullptr) {
        return;
    }
    auto posx1 = p1->position_x;
    auto posy1 = p1->position_y;
    p1->facingLeft = !p1->facingLeft;
    p1->position_x = p2->position_x;
    p1->position_y = p2->position_y;
    p2->position_x = posx1;
    p2->position_y = posy1;
    p2->facingLeft = !p2->facingLeft;
    // +0x2260 is the input side: which input buffer the commands are read from, and what
    // every state change copies back into facingLeft (FUN_005CF1E0). The game's own reset
    // writes both to the same value (FUN_005C7CD0); flipping only facingLeft left the input
    // side stale until a character's script re-evaluated it, so a dummy that never had to
    // would turn back on its next state change - e.g. when Izanami's time stop ends and
    // TimeStopFinish hits it next to her - and the push sent them through each other.
    p1->facingLeft2 = p1->facingLeft;
    p2->facingLeft2 = p2->facingLeft;
}
bool find_substring_in_vector(std::vector<std::string> string_vector, std::string substr) {
    for (auto& str : string_vector) {
        if (substr.find(str) != std::string::npos) {
            return true;
        }
    };
    return false;
}
void ScrWindow::EnsureDummyScriptLoadedForUi()
{
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        return;
    }
    if (g_interfaces.player2.IsCharDataNullPtr() || g_interfaces.player1.IsCharDataNullPtr()) {
        return;
    }
    WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
    if (!container) {
        return;
    }
    ScrWindow* self = container->GetWindow<ScrWindow>(WindowType_Scr);
    if (!self) {
        return;
    }
    self->EnsureDummyScriptFresh(true);
}

bool ScrWindow::DummyFeaturesInUse() const
{
    // Whether anything the dummy does needs the dummy's script parsed.
    //
    // Animation obviously does - it forces one of those states. So does BURST, which is why
    // it did nothing at all: it finds CmnActBurstBegin by name in the parsed state list, and
    // with only a burst armed nothing ever asked for the parse, so the list was empty and
    // every burst resolved to nothing. The log said so plainly once it was asked:
    // "Trigger 'On Hit' fired but resolved to nothing: source=5".
    for (DummyActionManager::TriggerType trigger : DummyActionManager::TriggerOrder()) {
        for (const DummyActionManager::Action& action : DummyActionManager::Instance().Get(trigger).actions) {
            if (action.source == DummyActionManager::Source_Animation
                || action.source == DummyActionManager::Source_Burst) {
                return true;
            }
        }
    }
    // The wakeup and throw-tech triggers time themselves off the length of the dummy's own
    // getup and tech states, which only the parsed script knows.
    return UnlimitedPlaybackManager::Instance().NeedsDummyScriptForTiming();
}

bool ScrWindow::EnsureDummyScriptFresh(bool allowReparse)
{
    if (p2_old_char_data == (void*)TrainingSide::Dummy().GetData()) {
        return true;
    }

    // The dummy changed (or this is the first look). Everything parsed for the previous one
    // points into that character's script memory, so drop it all before anything can hand a
    // stale address to the game.
    gap_register = {};
    gap_register_delays = {};
    wakeup_register = {};
    wakeup_register_delays = {};
    onhit_register = {};
    onhit_register_delays = {};
    throwtech_register = {};
    throwtech_register_delays = {};
    burst_action = nullptr;
    air_burst_action = nullptr;
    // The dummy-action table holds scrState* of its own for animation actions, pointing into
    // the same script memory, so it has to be told too.
    DummyActionsPanel::OnDummyScriptReloaded();
    states_wakeup_frame_to_do_action = 0;
    states_wakeup_random_pos = 0;
    states_gap_frame_to_do_action = 0;
    states_gap_random_pos = 0;
    states_throwtech_frame_to_do_action = 0;
    states_throwtech_random_pos = 0;

    if (!allowReparse) {
        // Left stale deliberately: p2_old_char_data is not updated, so the next caller that
        // is allowed to parse still sees the change and does the work.
        return false;
    }

    std::vector<scrState*> states = parse_scr_guarded(GetBbcfBaseAdress(), TrainingSide::DummyPlayerNum());
    // Frees the previous character's states; everything above has let go of them.
    TrainingSide::Dummy().SetScrStates(states);
    p2_old_char_data = (void*)TrainingSide::Dummy().GetData();
    for (auto& state : states) {
        if (state->name == "CmnActBurstBegin") {
            burst_action = state;
        }
        if (state->name == "CmnActAirBurstBegin") {
            air_burst_action = state;
        }
    }
    // Animation actions hold their moves by name, so they can be pointed at this character's
    // script now that it is parsed. This is what makes a saved animation action work after a
    // restart, and survive a character swap.
    DummyActionManager::Instance().ResolveAnimations(states, p2_old_char_data);
    return true;
}

// Everything the dummy does on its own each frame. This used to live at the bottom of
// DrawDummyActionsBody, which means it only ran while the mod menu was open on the
// Training page - so a registered wakeup or gap action, burst-on-hit and the Naoto EN
// toggle all silently stopped the moment you closed the menu to actually play.
void ScrWindow::TickDummyActions()
{
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        return;
    }
    if (g_interfaces.player2.IsCharDataNullPtr() || g_interfaces.player1.IsCharDataNullPtr()) {
        return;
    }
    if (!g_gameVals.pFrameCount) {
        return;
    }

    // Cheap when nothing changed. On a swap this drops the stale registers unconditionally,
    // and only re-parses when the dummy is actually set up to do something - the parse is
    // the expensive part, and nobody who never opened the menu should pay for it.
    EnsureDummyScriptFresh(DummyFeaturesInUse());

    // Actions restored from disk hold their moves by name and arrive after the script was
    // already parsed, so there is no character swap left for the resolve to ride along with.
    // Asked every frame, done once per character - including when it matches nothing,
    // because a character without the saved move must not be retried forever.
    {
        DummyActionManager& actions = DummyActionManager::Instance();
        const void* charData = static_cast<const void*>(TrainingSide::Dummy().GetData());
        if (!TrainingSide::Dummy().states.empty() && actions.NeedsAnimationResolve(charData))
        {
            actions.ResolveAnimations(TrainingSide::Dummy().states, charData);
        }
    }

    // Animation actions are no longer mirrored into these registers. They fire through
    // UnlimitedPlaybackManager's own trigger path now, alongside every other source, which
    // is what lets them be used on all seven triggers instead of the four this function
    // knows about. Syncing as well would fire them twice.

    // Naoto's EN specials need the flag held down, not toggled, so it is rewritten every
    // frame while on and cleared once on the way off. Driven by whichever animation action
    // asks for it, rather than a loose toggle on a panel that no longer exists.
    //
    // Only for Naoto. The field is his EN flag but it is the dash buffer on everyone else, so
    // a Naoto lab loaded with another dummy must not write it - neither the flag nor the
    // clear on the way off, which would land on whoever replaced him.
    const bool dummyIsNaoto = TrainingSide::Dummy().GetData()->charIndex == CharIndex_Naoto;
    bool wantNaotoEn = false;
    for (DummyActionManager::TriggerType trigger : DummyActionManager::TriggerOrder()) {
        for (const DummyActionManager::Action& action : DummyActionManager::Instance().Get(trigger).actions) {
            if (action.source == DummyActionManager::Source_Animation && action.naotoEnSpecials) {
                wantNaotoEn = true;
                break;
            }
        }
        if (wantNaotoEn) { break; }
    }
    wantNaotoEn = wantNaotoEn && dummyIsNaoto;
    if (wantNaotoEn) {
        memset(&TrainingSide::Dummy().GetData()->slot2_or_slot4, 0x00000018, 4);
    }
    else if (wantNaotoEn != dummy_naoto_en_specials_old && dummyIsNaoto) {
        memset(&TrainingSide::Dummy().GetData()->slot2_or_slot4, 0, 4);
    }
    dummy_naoto_en_specials_old = wantNaotoEn;

    // The old burst-on-hit toggle lived here. It is now a source you can point the On Hit
    // trigger at ("Burst"), which is the same mechanism - an action override the game acts
    // on - reached the same way as every other kind of dummy action.

        static const std::vector<std::tuple<std::string, int>> wakeup_length_pairs{
            //{"CmnActUkemiLandN",30} ,
           {"CmnActUkemiLandNLanding",1},
            {"CmnActUkemiLandF",30 },
            {"CmnActUkemiLandB",30 },
            {"CmnActFDown2Stand", 14},
            {"CmnActBDown2Stand", 14},
            {"CmnActUkemiStagger",7} }; //this in theory should be an on hit trigger, but its an ukemi so i'll consider it wakeup due to how it works
        //"CmnActFDown2Stand", 14 seems to be 20 so far
        //"CmnActFDown2Stand", 14
        if (!wakeup_register.empty()) {

            for (std::tuple<std::string, int> wakeup_length_pair : wakeup_length_pairs) {
                auto name = std::get<0>(wakeup_length_pair);
                auto len = std::get<1>(wakeup_length_pair);
                if (g_interfaces.player2.GetData()->currentAction == name
                    &&
                    g_interfaces.player2.GetData()->actionTime == len
                    &&
                    g_interfaces.player2.GetData()->lastAction != name
                    ) {
                    states_wakeup_random_pos = std::rand() % wakeup_register.size();
                    states_wakeup_frame_to_do_action = *g_gameVals.pFrameCount + wakeup_register_delays[states_wakeup_random_pos];

                    
                }
                //the hitstun check is necessary to make sure it doesnt trigger once the action is already stopped by a hit before it triggers, in the case of delayed ones
                // this used to be a check on the histun, but since sometimes the hitstun isn't reset upon knockdown it wouldn't trigger the action in some situations when it should,
                // so it'll filter out being interrupted by checking if the state itself the character is in is one of hitstun, It doesn't seem like it triggers a 1f delay as I was concerned,
                // but could be wrong
                if (states_wakeup_frame_to_do_action && std::string(g_interfaces.player2.GetData()->currentAction).find("CmnActHit") == std::string::npos){
                    //old_way && (states_wakeup_frame_to_do_action)
                   // ||
               //     hitstun_0 && (states_wakeup_frame_to_do_action && g_interfaces.player2.GetData()->hitstun == 0)
               //     || 
             //       curr_action_not_ukemi && (states_wakeup_frame_to_do_action && std::string(g_interfaces.player2.GetData()->currentAction).find("CmnActHit") == std::string::npos)
             //      {
                 


                     if (*g_gameVals.pFrameCount == states_wakeup_frame_to_do_action) {
                        memcpy(&(g_interfaces.player2.GetData()->nextScriptLineLocationInMemory), &(wakeup_register[states_wakeup_random_pos]->addr), 4);
                        g_interfaces.player2.GetData()->frameCounterCurrentSprite = g_interfaces.player2.GetData()->frameLengthCurrentSprite2 -1;
                        //memcpy(&(g_interfaces.player2.GetData()->currentAction), &(wakeup_register[states_wakeup_random_pos]->name[0]), 20);
                        states_wakeup_frame_to_do_action = 0;
                        states_wakeup_random_pos = 0;
                        break;
                    }
                    else if (*g_gameVals.pFrameCount > states_wakeup_frame_to_do_action) {
                        states_wakeup_frame_to_do_action = 0;
                        states_wakeup_random_pos = 0;
                        break;
                    }

                }
            }
        }

        if (!throwtech_register.empty()) {
            auto throwtech_action_trigger_find = std::string(g_interfaces.player2.GetData()->currentAction).find("LockReject");

                
                if (g_interfaces.player2.GetData()->timeAfterTechIsPerformed == 29 && throwtech_action_trigger_find != std::string::npos){
                    states_throwtech_random_pos = std::rand() % throwtech_register.size();
                    states_throwtech_frame_to_do_action = *g_gameVals.pFrameCount + throwtech_register_delays[states_throwtech_random_pos];


                }
               
                if (*g_gameVals.pFrameCount == states_throwtech_frame_to_do_action) {
                    memcpy(&(g_interfaces.player2.GetData()->nextScriptLineLocationInMemory), &(throwtech_register[states_throwtech_random_pos]->addr), 4);
                    g_interfaces.player2.GetData()->frameCounterCurrentSprite = g_interfaces.player2.GetData()->frameLengthCurrentSprite2 - 1;
                    //memcpy(&(g_interfaces.player2.GetData()->currentAction), &(wakeup_register[states_wakeup_random_pos]->name[0]), 20);
                    states_throwtech_frame_to_do_action = 0;
                    states_throwtech_random_pos = 0;
                }
                else if (*g_gameVals.pFrameCount > states_throwtech_frame_to_do_action && states_throwtech_frame_to_do_action != 0) {
                    states_throwtech_frame_to_do_action = 0;
                    states_throwtech_random_pos = 0;
                };

                }
            
        
        if (!gap_register.empty()) {
            // Note that you can't rely on "GuardEnd" to be there, it can be skipped if there
            // is a mash frame 1

            std::string curr_action = g_interfaces.player2.GetData()->currentAction;
            std::string prev_action = g_interfaces.player2.GetData()->lastAction;
            int prev_blockstun = g_interfaces.player2.GetData()->blockstun;

            if (
                // Doing it this way is necessary because otherwise you have a 1f delay, due to GuardEnd being skipped on frame 1 mash
                // blockstun for now seems to be the most reliable metric
                (g_interfaces.player2.GetData()->blockstun == 1
                    &&
                    curr_action.find("Guard") != std::string::npos

                    )


                ) {


                states_gap_random_pos = std::rand() % gap_register.size();
                states_gap_frame_to_do_action = *g_gameVals.pFrameCount + gap_register_delays[states_gap_random_pos];


            }
            //the hitstun check is necessary to make sure it doesnt trigger once the action is already stopped by a hit before it triggers, in the case of delayed ones
            if (states_gap_frame_to_do_action && g_interfaces.player2.GetData()->hitstun == 0) {



                if (*g_gameVals.pFrameCount == states_gap_frame_to_do_action) {
                    memcpy(&(g_interfaces.player2.GetData()->nextScriptLineLocationInMemory), &(gap_register[states_gap_random_pos]->addr), 4);
                    g_interfaces.player2.GetData()->frameCounterCurrentSprite = g_interfaces.player2.GetData()->frameLengthCurrentSprite2 - 1;
                    //memcpy(&(g_interfaces.player2.GetData()->currentAction), &(gap_register[state_gap_random_pos]->name[0]), 20);
                    states_gap_frame_to_do_action = 0;
                    states_gap_random_pos = 0;

                }
                else if (*g_gameVals.pFrameCount > states_gap_frame_to_do_action) {
                    states_gap_frame_to_do_action = 0;
                    states_gap_random_pos = 0;
                }

            }
        }

        if (!onhit_register.empty()) {
            int random_pos = std::rand() % onhit_register.size();
            static std::vector<std::string>loops_bound{ "Loop" , "Bound", "CmnActBDownCrash", "CmnActBDownDown"};/*necessary to stop the on hit actions from activating in a ukemi situation, once ukemi
                                                                                              comes into play it becomes a wakeup action.
                                                                                              Only reason CmdActBDownCrash is being fully specified and not as a substring is because 
                                                                                              a lot of moves prob have "Crash" in the name*/
            std::string curr_action = g_interfaces.player2.GetData()->currentAction;
            
            if ((g_interfaces.player2.GetData()->hitstun == 1) & !find_substring_in_vector(loops_bound,curr_action)) {
                memcpy(&(g_interfaces.player2.GetData()->nextScriptLineLocationInMemory), &(onhit_register[random_pos]->addr), 4);
                memcpy(&(g_interfaces.player2.GetData()->currentAction), &(onhit_register[random_pos]->name[0]), 20);
            }


        }
    
}

std::string interpret_move(char move) {
    //auto button_bits = move & ((4 << 1) - 1);
    auto button_bits = move & 0xf0;
    auto direction_bits = move & 0x0f;
    //auto direction_bits = move & ((8 << 1) - 1);
    std::string move_t{ "" };
    switch (direction_bits) {
    case 0x5:
        move_t += "Neutral";
        break;
    case 0x4:
        move_t += "Left";
        break;
    case 0x1:
        move_t += "DownLeft";
        break;
    case 0x2:
        move_t += "Down";
        break;
    case 0x3:
        move_t += "DownRight";
        break;
    case 0x6:
        move_t += "Right";
        break;
    case 0x9:
        move_t += "UpRight";
        break;
    case 0x8:
        move_t += "Up";
        break;
    case 0x7:
        move_t += "UpLeft";
        break;
    }
    switch (button_bits) {
    case 0x10:
        move_t += "+A";
        break;
    case 0x20:
        move_t += "+B";
        break;
    case 0x40:
        move_t += "+C";
        break;
    case 0x80:
        move_t += "+D";
        break;
    case 0x30:
        move_t += "+A+B";
        break;
    case 0x50:
        move_t += "+A+C";
        break;
    case 0x90:
        move_t += "+A+D";
        break;
    case 0x60:
        move_t += "+B+C";
        break;
    case 0xA0:
        move_t += "+B+D";
        break;
    case 0xC0:
        move_t += "+C+D";
        break;
    case 0xB0:
        move_t += "+A+B+D";
        break;
    case 0x70:
        move_t += "+A+B+D";
        break;
    case 0xD0:
        move_t += "+A+C+D";
        break;
    case 0xE0:
        move_t += "+B+C+D";
        break;
    case 0xF0:
        move_t += "+A+B+C+D";
        break;
    }

    return move_t;
}



void treat_random_slot_checkbox(std::vector<int> &slot_vec, bool slot_toggle, int slot_num) {
    if (slot_toggle) {
        slot_vec.push_back(slot_num);
    }
    else {
        auto iterator = std::find(slot_vec.begin(), slot_vec.end(), slot_num);
        if (iterator != slot_vec.end()) {
            slot_vec.erase(std::find(slot_vec.begin(), slot_vec.end(), slot_num));
        }
    }
};
void ScrWindow::draw_playback_slot_section(int slot) {
    ImGui::PushID(int("slot") + slot);
    char* fpath;
    switch (slot)
    {
    case 1:
        fpath = fpath_s1;
        break;
    case 2:
        fpath = fpath_s2;
        break;
    case 3:
        fpath = fpath_s3;
        break;
    case 4:
        fpath = fpath_s4;
        break;

    default:
        fpath = fpath_s1;
        break;
    }
    PlaybackSlot selected_slot = playback_manager.slots[slot - 1];
   

    int facing_direction;
    memcpy(&facing_direction, selected_slot.facing_direction_p, 4);



    std::vector<char> slot_recording_frames = selected_slot.get_slot_buffer();
    if (ImGui::Button("Save")) {
        playback_manager.save_to_file(slot_recording_frames, facing_direction, fpath);
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Save_playback_tooltip());
    ImGui::SameLine();
    if (ImGui::Button("Load")) {
        playback_manager.load_from_file_into_slot(fpath,slot);

    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Load_playback_tooltip());
    ImGui::SameLine();
    if (ImGui::Button("Trim Playback")) {
        slot_recording_frames = playback_manager.trim_playback(slot_recording_frames);
        playback_manager.load_into_slot(slot_recording_frames, slot);
        //load_trimmed_playback(slot_recording_frames, selected_slot.frame_len_slot_p, start_of_slot_inputs);
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Trim_playback_tooltip());

    ImGui::InputText("File Path", fpath, 1200);// IM_ARRAYSIZE(fpath));
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_file_path_tooltip());
    ImGui::TextWrapped("All input files expect the .playback extension now, please add the extension to your old playback files. You can still load the files with .playback extension without writing the extension in the field.");
    ImGui::TextWrapped("If the field isn't accepting keyboard input, try alt-tabbing out and back in, if that doesn't work copy and paste should still work(or restarting the game)");
    if (ImGui::Button("Set as gap action")) {
        slot_gap = slot;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_set_gap_tooltip());
    ImGui::SameLine();
    if (ImGui::Button("Set as wakeup action")) {
        slot_wakeup = slot;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_set_wakeup_tooltip());
    if (ImGui::Button("Set as onblock action")) {
        slot_onblock = slot;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_set_onblock_tooltip());

    ImGui::SameLine();
    if (ImGui::Button("Set as onhit action::experimental")) {
        slot_onhit = slot;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_set_onhit_tooltip());
    ImGui::SameLine();
    if (ImGui::Button("Set as tech action")) {
        slot_throwtech = slot;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_set_tech_tooltip());
    if (ImGui::Button("Reset")) {
        slot_gap = 0;
        slot_wakeup = 0;
        slot_onblock = 0;
        slot_onhit = 0;
        slot_throwtech = 0;
    }
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_reset_tooltip());
    ImGui::InputInt("Buffer frames", &slot_buffer[slot-1]);
    ImGui::SameLine();
    ImGui::ShowHelpMarker(Messages.Playback_buffer_frames_tooltip());
    ImGui::TextWrapped("Buffer frames only works currently with wakeup actions");
    ImGui::Separator();
    auto old_val = 0; auto frame_counter = 0;
    for (auto el : slot_recording_frames) {
        frame_counter++;
        if (old_val != el) {
            std::string move_string = interpret_move(el);
            ImGui::Text("frame %d: %s (0x%x)", frame_counter, move_string.c_str(), el);
            old_val = el;
        }
    }
    ImGui::PopID();
};
bool compareFiles(const std::string& p1, const std::string& p2) {
    std::ifstream f1(p1, std::ifstream::binary | std::ifstream::ate);
    std::ifstream f2(p2, std::ifstream::binary | std::ifstream::ate);

    if (f1.fail() || f2.fail()) {
        return false; //file problem
    }

    if (f1.tellg() != f2.tellg()) {
        return false; //size mismatch
    }

    //seek back to beginning and use std::equal to compare contents
    f1.seekg(0, std::ifstream::beg);
    f2.seekg(0, std::ifstream::beg);
    return std::equal(std::istreambuf_iterator<char>(f1.rdbuf()),
        std::istreambuf_iterator<char>(),
        std::istreambuf_iterator<char>(f2.rdbuf()));
}

void set_local_replay(char* replayname, int fname_size_max) {
    int bbcf_base = (int)GetBbcfBaseAdress();
    uintptr_t replay_file_template = bbcf_base + 0x4AA66C;
    WriteToProtectedMemory(replay_file_template, replayname, fname_size_max);

}
void restore_replays(int fname_size_max) {
    int bbcf_base = (int)GetBbcfBaseAdress();
    uintptr_t replay_file_template = bbcf_base + 0x4AA66C;
    char* original_name = "replay%02d.dat\0\0replay_list.dat";

    WriteToProtectedMemory(replay_file_template, original_name, fname_size_max);

}


#include <wininet.h> // only for InternetCanonicalizeUrlA


// The replay-file redirect is a patch on the game's replay filename template, so it has to
// be re-applied (and undone on the way out of the theater) every frame, not only while the
// Replays page happens to be open.
bool ScrWindow::s_localReplayLoaded = false;
std::string ScrWindow::s_localReplayLoadedName = "";

void ScrWindow::TickLocalReplayRedirect() {
    const int FNAME_SIZE_MAX = 31;
    if (!g_gameVals.pGameMode || !s_localReplayLoaded)
        return;

    if (*g_gameVals.pGameMode != GameMode_ReplayTheater) {
        restore_replays(FNAME_SIZE_MAX);
    }
    else {
        set_local_replay(&s_localReplayLoadedName[0], FNAME_SIZE_MAX);
    }
}

// (The replay files UI that was here is now the replay browser: Overlay/Window/ReplayBrowserWindow.)



unsigned int count_entities(bool unk_status2) {
    if (!g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr()) {
        std::vector<int*> entities{};
        std::vector<CharData**> entities_char_data{};
        for (int i = 0; i < 252; i++) {
            entities.push_back((g_gameVals.pEntityList + i));
            //entities_char_data.push_back((CharData*)(g_gameVals.pEntityList + i));
        }
        for (auto entity_ptr : entities) {
            entities_char_data.push_back((CharData**)entity_ptr);
        }
        auto tst = entities_char_data[0];
        auto r = 0;
        for (auto entity : entities_char_data) {
            if ((*entity)->unknownStatus1 != NULL) {
                if (unk_status2) {
                    if ((*entity)->unknown_status2 != NULL && (*entity)->unknown_status2 == 2) {
                        r++;
                    }
                }
                else {
                    r++;
                }
            }
        }
        return r;
        //auto tst = &entities_char_data[0]->frame_count_minus_1;
    }
    return 0;
}

  

namespace
{
    // Taking over rebinds which controller slot each side reads, so that whichever side
    // you take over is driven by your P1 device. Those are game globals that persist for
    // the rest of the session: leaving them rewritten means P1 and P2 input sources stay
    // swapped in ordinary Training and Versus afterwards, until something else happens to
    // set them back. So the originals are kept and put back on the way out.
    struct TakeoverInputBinding
    {
        unsigned char trainingSide;
        unsigned char slotForP1;
        unsigned char slotForP2;
        bool saved = false;
    };

    TakeoverInputBinding g_savedInputBinding;

    const int kTrainingSideOffset = 0x891A38;
    const int kSlotForP2Offset    = 0x8929A8;
    const int kSlotForP1Offset    = 0x8929A4;

    // Which controller slot drives the character during a takeover.
    //
    // Takeover binds whichever side you took over to one slot, so that a single player can
    // take over either side without swapping pads. Slot 0 is the natural choice and is
    // also the only one that merges the keyboard in, which is why it is the default - but
    // a pad configured as player 2 lives in slot 1 and is then completely dead during a
    // takeover, which is the whole of the "takeover is keyboard only" report.
    //
    // Merging both slots so any pad works regardless would have to happen inside the
    // game's own controller read, since that is the only place both pads exist as mapped
    // BBCF inputs; the mod's battle-input hook is per player, and during a takeover the
    // other player IS the replay playback.
    // Same control as the Settings window's hotkey rows: click it, then press the key or the
    // controller button. Writes straight to the real binding, so this is the setting, not a
    // copy of it.
    void DrawTakeoverHotkeyRow(const char* label, HotkeyManager::Action action, float column)
    {
        HotkeyBinding binding = HotkeyManager::GetBinding(action);

        std::string warning;
        const HotkeyManager::Action conflict = HotkeyManager::FindConflict(binding, action);
        if (conflict != HotkeyManager::Hotkey_Count) {
            warning = FormatText(L("Already used by \"%s\". Pressing it will do both.").c_str(),
                HotkeyManager::DisplayName(conflict));
        }
        else if (HotkeyManager::IsControllerBinding(binding)) {
            warning = L("Controller button: this also works during a match, so pick one you never press while playing.");
        }

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        LabUi::ItemTip(L("Puts everything back to the moment you took over. The same key as in the Settings window's Hotkeys: changing it here changes it there.").c_str());
        ImGui::SameLine(column);
        if (ImGuiHotkey::BindWidget(HotkeyManager::IniKey(action), binding,
            HotkeyManager::DefaultBindingString(action),
            warning.empty() ? nullptr : warning.c_str())) {
            // Persists to settings.ini and re-arms controller polling for the new binding.
            HotkeyManager::SetBinding(action, binding);
        }
    }

    unsigned char TakeoverInputSlot()
    {
        return Settings::settingsIni.takeoverInputSlot == 1 ? 1 : 0;
    }

    void SaveTakeoverInputBinding(char* bbcf_base)
    {
        // Only the first takeover of a session captures the real values; a second one
        // would otherwise save the rebound state as if it were the original.
        if (g_savedInputBinding.saved)
            return;
        g_savedInputBinding.trainingSide = *(bbcf_base + kTrainingSideOffset);
        g_savedInputBinding.slotForP1    = *(bbcf_base + kSlotForP1Offset);
        g_savedInputBinding.slotForP2    = *(bbcf_base + kSlotForP2Offset);
        g_savedInputBinding.saved = true;
    }

    void RestoreTakeoverInputBinding(char* bbcf_base)
    {
        if (!g_savedInputBinding.saved)
            return;
        *(bbcf_base + kTrainingSideOffset) = g_savedInputBinding.trainingSide;
        *(bbcf_base + kSlotForP1Offset)    = g_savedInputBinding.slotForP1;
        *(bbcf_base + kSlotForP2Offset)    = g_savedInputBinding.slotForP2;
        g_savedInputBinding.saved = false;
    }
}

// The takeover used to be four buttons and a rule nobody could have guessed: press
// "Takeover as P1", then press "Load Replay State", then press "Fix playback" if it came
// out mirrored. It is one button and one dialog now - the two other steps were things the
// mod already knew how to do for itself.
void ScrWindow::DrawReplayTakeoverBody(const char* idScope, bool compact) {
    const std::string setupPopupId = std::string("##takeover_setup_") + (idScope ? idScope : "");

    // The library-based BETA tool is a separate feature with its own window; it earns a link
    // from the mod menu, not a line in a window that is meant to stay out of the way.
#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
    if (!compact) {
        if (ImGui::Button("Unlimited Replay Takeover (BETA)")) {
            ScrWindow::m_pWindowContainer->GetWindow(WindowType_UnlimitedReplayTakeover)->ToggleOpen();
        }
        ImGui::SameLine();
        ImGui::ShowHelpMarker(Messages.Unlimited_replay_takeover_tooltip());
        ImGui::SameLine();
        ImGui::TextDisabled("Capture replay situations into a training library.");
        ImGui::Separator();
    }
#endif

    if (*(bbcf_base_adress + 0x8F7758) != 0) { // searching for a ranked match
        ImGui::TextWrapped("%s", L("You cannot use this feature while searching for a ranked match.").c_str());
        return;
    }

    if (!g_gameVals.pGameMode || g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        ImGui::TextWrapped("%s", L("Cannot access replay takeover outside of a replay.").c_str());
        return;
    }

    const bool inReplay = *g_gameVals.pGameMode == GameMode_ReplayTheater;
    const bool inTraining = *g_gameVals.pGameMode == GameMode_Training;
    const bool running = inTraining && takeover_active;

    const std::string takeover = L("Takeover from here");
    const std::string restart = L("Restart from takeover point");
    const std::string back = L("Return to replay");
    const std::string takeoverTip =
        L("Stops the replay at this exact moment and hands you one of the two players. The other side keeps doing everything it did in the replay.");
    const std::string restartTip = FormatText(
        L("Puts everything back to the moment you took over and starts the recorded side again. Hotkey: %s. This also happens by itself whenever a round ends, so a KO never kicks you out to character select.").c_str(),
        HotkeyManager::DisplayString(
            HotkeyManager::GetBinding(HotkeyManager::Hotkey_LoadReplayState)).c_str());

    // A compact host gets three rows at most and no prose. Which three depends on what is
    // happening: once you are inside a takeover the other controls are meaningless, so the
    // window stops offering them and becomes a takeover panel instead.
    if (compact) {
        if (running) {
            const float em = LabUi::Em();
            const ImU32 accent = LabUi::Accent();

            // 1: what mode you are in and which side is yours.
            {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float h = ImGui::GetFrameHeight();
                LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Person,
                    ImVec2(at.x + 7.0f * em, at.y + h * 0.5f), 14.0f * em, accent);
                ImGui::Dummy(ImVec2(14.0f * em, h));
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(accent));
                ImGui::TextUnformatted(L("Takeover mode").c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::TextDisabled("%s", (takeover_as_p1
                    ? L("- you are Player 1")
                    : L("- you are Player 2")).c_str());
            }

            // 2: the three things you can do from here, and the key that does the same as
            // Restart, so it can be used without the mouse.
            if (ReplayExtras::ToolButton("##takeover_restart", LabUi::Icon_Reset, L("Restart").c_str(), LabUi::Text(), true)) {
                pending_load_replay_state = true;
            }
            LabUi::ItemTip(restartTip.c_str());

            ImGui::SameLine();
            if (ReplayExtras::ToolButton("##takeover_back", LabUi::Icon_Film, L("Back to replay").c_str(), LabUi::Soft())) {
                EndReplayTakeover();
            }
            LabUi::ItemTip(Messages.Return_to_replay_tooltip());

            ImGui::SameLine();
            if (LabUi::IconButton("##takeover_settings", LabUi::Icon_Gear, ImGui::GetFrameHeight(), LabUi::Soft(), nullptr)) {
                // Opens on what is actually running, so Apply with nothing changed is a
                // no-op rather than a surprise side swap.
                takeover_modal_side = takeover_as_p1 ? 0 : 1;
                ImGui::OpenPopup(setupPopupId.c_str());
            }
            LabUi::ItemTip((L("Settings") + "\n\n" +
                L("Change which side you play, the setup time, or the hotkey - and take the same moment over again with the new settings.")).c_str());

            const std::string key = HotkeyManager::DisplayString(
                HotkeyManager::GetBinding(HotkeyManager::Hotkey_LoadReplayState));
            LabUi::SameLineRight((std::max)(20.0f * em, ImGui::CalcTextSize(key.c_str()).x + 8.0f * em));
            LabUi::KeyTag(key.c_str());
            LabUi::ItemTip(FormatText(L("Restart hotkey: %s").c_str(), key.c_str()).c_str());

            DrawTakeoverSetupModal(setupPopupId.c_str());
            return;
        }

        // One button; the explanation is its hover, and while it cannot be pressed the hover
        // says why.
        if (ReplayExtras::ToolButton("##takeover", LabUi::Icon_Play, L("Take over").c_str(),
                LabUi::Accent(), false, !inReplay)) {
            ImGui::OpenPopup(setupPopupId.c_str());
        }
        LabUi::ItemTip(inReplay
            ? takeoverTip.c_str()
            : L("Open a replay to take one over from where it is.").c_str());

        DrawTakeoverSetupModal(setupPopupId.c_str());
        return;
    }

    if (inReplay) {
        if (ImGui::Button(takeover.c_str())) {
            ImGui::OpenPopup(setupPopupId.c_str());
        }
        ImGui::ShowHelpMarkerSameLine(takeoverTip.c_str());

        // Same window as the button, which is what BeginPopupModal requires.
        DrawTakeoverSetupModal(setupPopupId.c_str());
        return;
    }

    if (running) {
        ImGui::TextWrapped("%s", (takeover_as_p1
            ? L("You are playing as Player 1. Player 2 is replaying the recorded match.")
            : L("You are playing as Player 2. Player 1 is replaying the recorded match.")).c_str());

        if (ImGui::Button(restart.c_str())) {
            pending_load_replay_state = true;
        }
        ImGui::ShowHelpMarkerSameLine(restartTip.c_str());

        ImGui::SameLineOrWrap(ImGui::ButtonWidth(back.c_str()));
        if (ImGui::Button(back.c_str())) {
            EndReplayTakeover();
        }
        ImGui::ShowHelpMarkerSameLine(Messages.Return_to_replay_tooltip());

        // The old "Fix playback" button was a coin flip the user had to make: the mirroring
        // is worked out from the side you took over now (see BeginReplayTakeover). This is
        // kept only as a diagnostic for the case that turns out to be wrong somewhere, and
        // only for people who have already opted into unfinished tooling.
        if (Settings::settingsIni.enableInDevelopmentFeatures) {
            bool mirrored = facing_left_replay_takeover != 0;
            if (ImGui::Checkbox(L("Mirror the recorded inputs (diagnostic)").c_str(), &mirrored)) {
                facing_left_replay_takeover = mirrored ? 1 : 0;
                // From here on the automatic decision stops touching it, otherwise the next
                // state load would work it out again and undo the flip on the spot.
                facing_left_takeover_overridden = true;
                pending_load_replay_state = true;
            }
        }
        return;
    }

    ImGui::TextWrapped("%s", L("Open a replay and press \"Takeover from here\".").c_str());
}

namespace
{
    // One side to play, as a card like the slot picker's: the character's sprite, "Player 1/2",
    // and the character's name; filled with the accent while picked.
    bool TakeoverSideCard(const char* id, int side, bool on, float width)
    {
        const float em = LabUi::Em();
        const float height = 58.0f * em;
        const float pic = 44.0f * em;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height));
        const bool hovered = ImGui::IsItemHovered();
        draw->AddRectFilled(p, ImVec2(p.x + width, p.y + height),
            on ? LabUi::Accent(0.30f) : hovered ? LabUi::RowHover() : LabUi::Row(), 7.0f * em);
        if (on) {
            draw->AddRect(p, ImVec2(p.x + width, p.y + height), LabUi::Accent(), 7.0f * em, 0, 1.5f * em);
        }
        Player& player = side == 0 ? g_interfaces.player1 : g_interfaces.player2;
        const int character = player.IsCharDataNullPtr() ? -1 : player.GetData()->charIndex;
        float tx = p.x + 12.0f * em;
        if (character >= 0) {
            // P1 faces right, P2 left, as they stand at the start of a round.
            CharacterIcon::Draw(draw, character, ImVec2(p.x + 6.0f * em, p.y + 6.0f * em),
                ImVec2(p.x + 6.0f * em + pic, p.y + height - 6.0f * em), side == 0);
            tx = p.x + pic + 14.0f * em;
        }
        const std::string name = side == 0 ? L("Player 1") : L("Player 2");
        const std::string who = character >= 0 ? getCharacterNameByIndexA(character) : std::string();
        const float lineH = ImGui::GetTextLineHeight();
        const float top = p.y + (height - (who.empty() ? lineH : lineH * 2.0f + 4.0f * em)) * 0.5f;
        LabUi::TextEllipsis(draw, ImVec2(tx, top), p.x + width - 8.0f * em, name.c_str(), LabUi::Text());
        if (!who.empty()) {
            LabUi::TextEllipsis(draw, ImVec2(tx, top + lineH + 4.0f * em), p.x + width - 8.0f * em, who.c_str(), LabUi::Soft());
        }
        return pressed;
    }
}

// P1/P2, how long the game freezes for afterwards, and the key that puts you back at the
// takeover point - everything the feature has, in the one dialog you already have open.
// Nothing else to press: the state load the user used to have to remember is part of
// accepting this.
void ScrWindow::DrawTakeoverSetupModal(const char* popupId) {
    // The mod's current look (2026-12-16), whether the Replays page or the replay tools window
    // draws it: no title bar, a header, side cards, a stepper and the buttons at the bottom right.
    LabUi::Scope look;
    const float em = LabUi::Em();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    // Always centred: it fits its content, and an auto-sized window has no size on the frame
    // it appears, so an Appearing-only pivot would land it off-centre. See
    // docs/ImGuiModalCentering.md.
    ImGui::SetNextWindowSize(ImVec2(540.0f * em, 0.0f), ImGuiCond_Always);
    if (display.x > 0.0f && display.y > 0.0f) {
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    }

    if (g_devTakeover) {
        g_devTakeover = false;
        ImGui::OpenPopup(popupId);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 9.0f * em);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.45f));
    const bool open = ImGui::BeginPopupModal(popupId, nullptr,
        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    if (!open) {
        return;
    }

    const bool reconfiguring = takeover_active;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    bool close = false;

    // Header: the mark, the title and what it does, an x to close.
    {
        const float side = 30.0f * em;
        const float closeSide = 22.0f * em;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float right = p.x + ImGui::GetContentRegionAvail().x;
        const float lineH = ImGui::GetTextLineHeight();
        const float rowH = (std::max)(side, lineH * 2.0f + 2.0f * em);
        draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + rowH * 0.5f), side * 0.5f, LabUi::Field(), 32);
        LabUi::DrawIcon(draw, LabUi::Icon_Person, ImVec2(p.x + side * 0.5f, p.y + rowH * 0.5f), 15.0f * em, LabUi::Accent());
        const float tx = p.x + side + 10.0f * em;
        const float textY = p.y + (rowH - lineH * 2.0f - 2.0f * em) * 0.5f;
        LabUi::TextEllipsis(draw, ImVec2(tx, textY), right - closeSide - 8.0f * em,
            (reconfiguring ? L("Takeover settings") : L("Take over this replay")).c_str(), LabUi::Text());
        LabUi::TextEllipsis(draw, ImVec2(tx, textY + lineH + 2.0f * em), right - closeSide - 8.0f * em,
            (reconfiguring ? L("Takes the same moment over again with these settings.")
                : L("You play one side; the other replays what it did.")).c_str(), LabUi::Faint());
        ImGui::SetCursorScreenPos(ImVec2(right - closeSide, p.y + (rowH - closeSide) * 0.5f));
        if (LabUi::IconButton("##takeover_close", LabUi::Icon_Close, closeSide, LabUi::Soft(),
                L("Close without changing anything").c_str(), false)) {
            close = true;
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + rowH));
        ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
    }

    // Which side you play.
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
    ImGui::TextUnformatted(L("Play as").c_str());
    ImGui::PopStyleColor();
    {
        const float gap = 8.0f * em;
        const float cardW = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
        if (TakeoverSideCard("##side_p1", 0, takeover_modal_side == 0, cardW)) {
            takeover_modal_side = 0;
        }
        ImGui::SameLine(0.0f, gap);
        if (TakeoverSideCard("##side_p2", 1, takeover_modal_side == 1, cardW)) {
            takeover_modal_side = 1;
        }
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f * em));

    // The pause, and the key that restarts: one rounded block, a row each.
    const float column = 215.0f * em;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row()));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 8.0f * em));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::BeginChild("##takeover_options", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(L("Setup time").c_str());
    LabUi::ItemTip(L("The game freezes for this long once you are in, so you can get your hands into position. 0 starts immediately.").c_str());
    ImGui::SameLine(column);
    float setup = Settings::settingsIni.replayTakeoverSetupSeconds;
    if (LabUi::StepperF("##takeover_setup", &setup, 0.0f, 10.0f, 0.25f, "%.2fs")) {
        // Kept in the draft only; written to settings.ini when the dialog is accepted, so
        // stepping through values does not rewrite the file once per click.
        Settings::settingsIni.replayTakeoverSetupSeconds = setup;
    }
    LabUi::ItemTip(L("The game freezes for this long once you are in, so you can get your hands into position. 0 starts immediately.").c_str());

    // The same bind widget the Settings window uses, so a stick or hitbox button can be
    // bound here too, and it writes to the same setting - this is not a second binding.
    DrawTakeoverHotkeyRow(L("Restart from takeover point").c_str(),
        HotkeyManager::Hotkey_LoadReplayState, column);
    ImGui::EndChild();

    ImGui::Dummy(ImVec2(0.0f, 6.0f * em));

    // Cancel and the main button, at the bottom right.
    const std::string cancel = L("Cancel");
    const std::string accept = reconfiguring ? L("Apply") : L("Take over");
    const float buttonsW = ImGui::ButtonWidth(cancel.c_str()) + 6.0f * em + ImGui::ButtonWidth(accept.c_str());
    ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - buttonsW));
    if (LabUi::Button(cancel.c_str()) ||
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive())) {
        close = true;
    }
    ImGui::SameLine(0.0f, 6.0f * em);
    if (LabUi::Button(accept.c_str(), true)) {
        char setupText[32];
        snprintf(setupText, sizeof(setupText), "%g", Settings::settingsIni.replayTakeoverSetupSeconds);
        Settings::changeSetting("ReplayTakeoverSetupSeconds", setupText);
        if (reconfiguring) {
            pending_takeover_reconfigure = takeover_modal_side;
        } else {
            BeginReplayTakeover(takeover_modal_side == 0);
        }
        ImGui::CloseCurrentPopup();
    }
    if (close) {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void ScrWindow::BeginReplayTakeover(bool asP1) {
    char* bbcf_base = GetBbcfBaseAdress();

    if (!g_gameVals.pGameMode || !g_gameVals.pFrameCount) {
        return;
    }
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        return;
    }

    SnapshotApparatus* apparatus = EnsureTakeoverSnapshot();
    if (!apparatus) {
        return;
    }

    const char current_round = *(bbcf_base + 0x11C034C);

    *g_gameVals.pGameMode = GameMode_Training;
    apparatus->save_snapshot(0);

    // The side you did not take is the one the replay drives, so that is the input stream
    // to read. Formula for the start of a player's inputs in a round:
    //   bbcf_base + 0x115B470 + 0x8d4 + (0x7080 * player) + (0xE100 * round)
    const int player_to_playback = asP1 ? 1 : 0;
    char* rpstart = bbcf_base + 0x115B470 + 0x8d4 + (0x7080 * player_to_playback) + (0xE100 * current_round);

    replay_action_load.clear();
    replay_action_load.reserve(0x400);
    for (int i = 0; i < 0x400; i++) {
        replay_action_load.push_back(*(rpstart + (*g_gameVals.pFrameCount + i) * 2));
    }

    // The facing byte a playback slot carries is read against the character the playback
    // DRIVES - here, the side you did not take over. An earlier version of this claimed the
    // comparison was against the training side and stored your own facing; that is the same
    // answer only while the human is P1, and it is why taking over as P2 came out mirrored
    // every time. See PlaybackFacingOf.
    //
    // Provisional: LoadReplayTakeoverState decides this again once the snapshot is back,
    // which is the value that actually reaches the slot.
    facing_left_replay_takeover = PlaybackFacingOf(ReplayDrivenCharData(asP1));
    // A fresh takeover starts from the automatic answer again, whatever the diagnostic
    // checkbox was left on for the previous one.
    facing_left_takeover_overridden = false;

    SaveTakeoverInputBinding(bbcf_base);
    *(bbcf_base + kTrainingSideOffset) = asP1 ? 0 : 1;
    // Your side reads the chosen slot; the replay's side keeps the other one, so the two
    // never point at the same device.
    *(bbcf_base + (asP1 ? kSlotForP1Offset : kSlotForP2Offset)) = TakeoverInputSlot();
    *(bbcf_base + (asP1 ? kSlotForP2Offset : kSlotForP1Offset)) = 1 - TakeoverInputSlot();

    takeover_active = true;
    takeover_as_p1 = asP1;
    takeover_round_reset_armed = false;
    wait_before_exec_s2 = Settings::settingsIni.replayTakeoverSetupSeconds;

    LOG(1, "[Takeover] begin asP1=%d round=%d frame=%d facing=%d\n",
        asP1 ? 1 : 0, (int)current_round, *g_gameVals.pFrameCount, facing_left_replay_takeover);

    // No second button press: being in takeover mode is the point of having pressed it.
    //
    // Latched rather than run from here. This is the middle of the draw pass; loading a
    // snapshot and arming the setup freeze belongs in the phase right after it, which is
    // where the hotkey path has always done it (WindowManager: RunPendingSaveStateRequests).
    // Doing it inline left the freeze to be undone by the rest of the frame, which is why
    // the setup time stopped pausing anything.
    pending_load_replay_state = true;
}

void ScrWindow::ReconfigureReplayTakeover(bool asP1) {
    if (!takeover_active || !snap_apparatus_takeover) {
        return;
    }

    // Back to the replay first, which restores the exact frame the takeover was taken at,
    // then take it over again. The input binding is left alone: SaveTakeoverInputBinding
    // only captures the first time, so the pads the user actually started with survive.
    playback_manager.set_playback_control(0);
    if (g_gameVals.pGameMode) {
        *g_gameVals.pGameMode = GameMode_ReplayTheater;
    }
    snap_apparatus_takeover->load_snapshot(0);

    LOG(1, "[Takeover] reconfiguring to asP1=%d\n", asP1 ? 1 : 0);
    BeginReplayTakeover(asP1);
}

void ScrWindow::EndReplayTakeover() {
    // Stop the playback before going back, or the replay inherits a running dummy action.
    playback_manager.set_playback_control(0);
    RestoreTakeoverInputBinding(GetBbcfBaseAdress());

    if (g_gameVals.pGameMode) {
        *g_gameVals.pGameMode = GameMode_ReplayTheater;
    }
    if (snap_apparatus_takeover) {
        snap_apparatus_takeover->load_snapshot(0);
        // back at the replay: the takeover point is spent (a new takeover saves its own)
        snap_apparatus_takeover->clear_count();
    }

    takeover_active = false;
    takeover_round_reset_armed = false;
    LOG(1, "[Takeover] returned to replay\n");
}

SnapshotApparatus* ScrWindow::EnsureTakeoverSnapshot() {
    if (snap_apparatus_takeover == nullptr) {
        snap_apparatus_takeover = new SnapshotApparatus();
        snap_apparatus_takeover->ReserveSlots("replay_takeover", 1);
    }
    else if (!snap_apparatus_takeover->check_if_valid(g_interfaces.player1.GetData(),
        g_interfaces.player2.GetData())) {
        delete snap_apparatus_takeover;
        snap_apparatus_takeover = new SnapshotApparatus();
        snap_apparatus_takeover->ReserveSlots("replay_takeover", 1);
    }
    return snap_apparatus_takeover;
}

// Runs every frame from Tick(), not from the menu page: the two things it does have to keep
// happening while the mod menu is shut, which is when people actually play.
void ScrWindow::TickReplayTakeover() {
    if (!takeover_active) {
        return;
    }
    if (!g_gameVals.pGameMode || *g_gameVals.pGameMode != GameMode_Training) {
        return;
    }

    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        // The match went away underneath us. Give the pads back rather than leaving the
        // takeover's input binding in place for whatever the user does next.
        RestoreTakeoverInputBinding(GetBbcfBaseAdress());
        takeover_active = false;
        takeover_round_reset_armed = false;
        if (snap_apparatus_takeover) {
            snap_apparatus_takeover->clear_count();   // that match is gone: never load its state again
        }
        LOG(1, "[Takeover] match ended underneath the takeover; bindings restored\n");
        return;
    }

    // A takeover only swaps the game MODE. Underneath it is still the replay's versus match,
    // so a KO still counts a round and the second one ends the match into character select -
    // which is where a takeover session used to die with no way back. Reload the takeover
    // point instead, which is what you wanted the moment the dummy died anyway.
    if (g_gameVals.pMatchState) {
        const int matchState = *g_gameVals.pMatchState;
        const bool roundOver = matchState == MatchState_FinishSign ||
            matchState == MatchState_WinLoseSign ||
            matchState == MatchState_VictoryScreen;

        if (roundOver && !takeover_round_reset_armed) {
            takeover_round_reset_armed = true;
            LOG(1, "[Takeover] round ended (matchState=%d); reloading the takeover point\n", matchState);
            // Tick() runs from a mid-frame hook; the reload goes through the same latch the
            // hotkey uses so the snapshot is never loaded from in there.
            pending_load_replay_state = true;
        }
        else if (matchState == MatchState_Fight) {
            takeover_round_reset_armed = false;
        }
    }

    // Keeps the clock off the match, the same way the menu page used to while it was open.
    if (g_gameVals.pMatchTimer) {
        *g_gameVals.pMatchTimer = 3597;
    }
}

// The room's rematch rule, as chips on the Online page's Player rooms card. Greyed with the
// reason when there is no room to change.
void ScrWindow::DrawRoomSettingsBody() {
    const char* items[] = { "None", "No limit", "FT2", "FT3", "FT5", "FT10" };
    const int amounts[] = { 0, -1, 2, 3, 5, 10 };

    const bool inRoom = g_gameVals.pRoom && g_gameVals.pRoom->roomStatus != RoomStatus_Unavailable
        && RoomManager::GetRoomSettingsStaticBaseAdress();

    int currentItem = -1;
    if (inRoom) {
        switch (g_gameVals.pRoom->rematch) {
        case RoomRematch::RematchType_Disabled: currentItem = 0; break;
        case RoomRematch::RematchType_Unlimited: currentItem = 1; break;
        case RoomRematch::RematchType_Ft2: currentItem = 2; break;
        case RoomRematch::RematchType_Ft3: currentItem = 3; break;
        case RoomRematch::RematchType_Ft5: currentItem = 4; break;
        case RoomRematch::RematchType_Ft10: currentItem = 5; break;
        default: break;
        }
    }

    const ImVec2 rowStart = ImGui::GetCursorScreenPos();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(L("Rematch").c_str());
    ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + 144.0f * LabUi::Em());
    if (!inRoom) {
        ImGui::TextDisabled("%s", L("Join or host a room to change these.").c_str());
        LabUi::RowTip("##rematch_row", rowStart, ImGui::GetFrameHeight(), Messages.Rematch_settings_tooltip());
        return;
    }
    LabUi::BeginChips();
    for (int i = 0; i < IM_ARRAYSIZE(items); ++i) {
        ImGui::PushID(i);
        if (LabUi::Chip(L(items[i]).c_str(), currentItem == i, Messages.Rematch_settings_tooltip()) && currentItem != i) {
            g_interfaces.pRoomManager->ChangeRematchAmnt(amounts[i]);
        }
        ImGui::PopID();
    }
}
