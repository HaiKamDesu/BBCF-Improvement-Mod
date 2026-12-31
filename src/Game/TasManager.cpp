#include "TasManager.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Game/gamestates.h"
#include "Game/CharData.h"
#include "Game/SnapshotApparatus/SnapshotSlotPool.h"
#include "Game/characters.h"
#include "Hooks/hooks_battle_input.h"
#include "Network/TestLink.h"
#include "Overlay/Window/FrameHistory/FrameHistoryWindow.h"
#include "Overlay/WindowManager.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>
namespace {
// One savestate is 10.06 MiB and the game's ring holds ten, so a state per frame is not on
// the table (a single second of frames would be 600 MB in a 2 GB address space). Keyframes
// every kKeyframeInterval frames make a nearby seek cheap; anything further back replays
// from the base state, which is correct either way, just slower.
constexpr unsigned int kKeyframeInterval = 60;
constexpr int kTasBaseSlot = 0;          // editing base B, after 60 neutral frames
constexpr int kTasPlaybackBaseSlot = 1;  // playback base A, before the lead-in
constexpr int kTasFirstKeyframeSlot = 2;
constexpr int kTasKeyframeSlotCount = 4;
constexpr int kTasSlotRequest = kTasFirstKeyframeSlot + kTasKeyframeSlotCount;
// Deep enough to walk back a bad editing session, small enough to stay trivial in memory:
// a 10,000 frame movie is 40 KB, so this ceiling is a couple of megabytes at worst.
constexpr size_t kUndoDepth = 64;

// TAS Movie length is not artificially capped.
constexpr unsigned int kPresentationLeadInFrames = 60;
constexpr unsigned int kPresentationLeadOutFrames = 240;
constexpr const char* kTasMovieHeaderV1 = "BBCF_TAS_MOVIE_V1";
constexpr const char* kTasMovieHeaderV2 = "BBCF_TAS_MOVIE_V2";

// Matching the packed values used by hooks_battle_input.h (taunt = 256).
constexpr uint16_t kInputButtonTaunt = 256;

uint16_t ButtonValue(char button) {
    switch (button) {
    case 'A': return 16;
    case 'B': return 32;
    case 'C': return 64;
    case 'D': return 128;
    default: return 0;
    }
}

std::string HumanInput(uint16_t packed) {
    return TasManager::FormatInput(packed);
}

bool ParseHumanInput(const std::string& text, uint16_t* result) {
    if (!result) return false;
    uint16_t value = 0;
    bool sawDirection = false;

    // Same implied neutral as the command parser: a frame written with no direction is 5. The
    // format always writes one, but the file's own header tells a human they can leave it out, so
    // reading it back has to accept what that invites them to type.
    const auto implyNeutralDirection = [&]() {
        if (!sawDirection) {
            value = 5;
            sawDirection = true;
        }
    };

    for (size_t i = 0; i < text.size(); ) {
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(text[i])));
        if (ch >= '1' && ch <= '9') {
            if (sawDirection) return false;
            value = static_cast<uint16_t>(ch - '0');
            sawDirection = true;
            ++i;
        } else if (ch == 'A' && i + 1 < text.size() &&
                   static_cast<char>(std::toupper(static_cast<unsigned char>(text[i + 1]))) == 'P') {
            // "ap" = taunt button. Checked before the single 'A' branch so 5ap does not
            // get parsed as "5A" followed by an invalid 'p'.
            if (value & kInputButtonTaunt) return false;
            implyNeutralDirection();
            value = static_cast<uint16_t>(value + kInputButtonTaunt);
            i += 2;
        } else if (ch == 'A' || ch == 'B' || ch == 'C' || ch == 'D') {
            if (value & ButtonValue(ch)) return false;
            implyNeutralDirection();
            value = static_cast<uint16_t>(value + ButtonValue(ch));
            ++i;
        } else if (ch != ' ' && ch != '\t') {
            return false;
        } else {
            ++i;
        }
    }
    if (!sawDirection) return false;
    *result = value;
    return true;
}
}

TasManager& TasManager::Instance() {
    static TasManager instance;
    return instance;
}

TasManager::~TasManager() {
    ClearInputOverride();
    ClearSnapshot();
}

bool TasManager::IsInTrainingMatch() const {
    return g_gameVals.pGameMode && g_gameVals.pGameState &&
        *g_gameVals.pGameMode == GameMode_Training &&
        *g_gameVals.pGameState == GameState_InMatch &&
        !g_interfaces.player1.IsCharDataNullPtr() &&
        !g_interfaces.player2.IsCharDataNullPtr();
}

void TasManager::SetError(const char* message) {
    m_error = message ? message : "Unknown error.";
    m_status.clear();
}

void TasManager::ClearInputOverride() {
    ClearBattleInputOverride(0);
    ClearBattleInputOverride(1);
    m_hasScheduledInput = false;
    m_scheduledInput = TasFrameInput{};
}

int TasManager::GetKeyframeCount() const {
    int count = 0;
    for (const Keyframe& keyframe : m_keyframes) {
        if (keyframe.valid) {
            ++count;
        }
    }
    return count;
}

void TasManager::InvalidateKeyframesAfter(size_t frame) {
    for (Keyframe& keyframe : m_keyframes) {
        if (keyframe.valid && keyframe.movieFrame > frame) {
            keyframe.valid = false;
            keyframe.sectionCheckpoint = false;
        }
    }
}

void TasManager::InvalidateSectionCheckpointsBefore(size_t frame) {
    for (Keyframe& keyframe : m_keyframes) {
        // A checkpoint at `frame` is the state immediately before that frame executes, so it
        // remains valid when that frame itself is edited. Only checkpoints after it depend on
        // the changed input.
        if (keyframe.valid && keyframe.sectionCheckpoint && keyframe.movieFrame > frame) {
            keyframe.valid = false;
            keyframe.sectionCheckpoint = false;
        }
    }
}

void TasManager::ClearKeyframes() {
    // A/B occupy slots 1/0; keyframes occupy slots 2..5.
    m_keyframes.assign(static_cast<size_t>(kTasKeyframeSlotCount), Keyframe{});
    m_pendingKeyframeSlot = -1;
    m_nextKeyframeSlot = 0;
}

int TasManager::FindKeyframeFor(size_t targetFrame) const {
    int best = -1;
    size_t bestFrame = 0;
    for (size_t i = 0; i < m_keyframes.size(); ++i) {
        const Keyframe& keyframe = m_keyframes[i];
        if (!keyframe.valid || keyframe.movieFrame > targetFrame) {
            continue;
        }
        if (best == -1 || keyframe.movieFrame > bestFrame) {
            best = static_cast<int>(i);
            bestFrame = keyframe.movieFrame;
        }
    }
    return best;
}

void TasManager::CaptureKeyframeIfDue(bool deferUntilFrameIncrement) {
    if (m_keyframes.empty() || !m_snapshotOwner || m_playhead == 0) {
        return;
    }

    const bool atSection = std::any_of(m_sections.begin(), m_sections.end(),
        [this](const TasSection& section) {
            return section.frame < (std::numeric_limits<size_t>::max)() &&
                section.frame + 1 == m_playhead;
        });
    if (!atSection && m_playhead % kKeyframeInterval != 0) {
        return;
    }

    for (Keyframe& keyframe : m_keyframes) {
        if (keyframe.valid && keyframe.movieFrame == m_playhead) {
            if (atSection) keyframe.sectionCheckpoint = true;
            return;
        }
    }

    size_t slot = m_keyframes.size();
    if (atSection) {
        // Prefer an unused periodic slot, and never evict another section checkpoint.
        for (size_t i = 0; i < m_keyframes.size(); ++i) {
            if (!m_keyframes[i].valid || !m_keyframes[i].sectionCheckpoint) {
                slot = i;
                break;
            }
        }
    } else {
        for (size_t offset = 0; offset < m_keyframes.size(); ++offset) {
            const size_t candidate = (m_nextKeyframeSlot + offset) % m_keyframes.size();
            if (!m_keyframes[candidate].sectionCheckpoint) {
                slot = candidate;
                break;
            }
        }
    }
    if (slot == m_keyframes.size()) {
        return;
    }

    if (deferUntilFrameIncrement) {
        m_pendingKeyframeSlot = static_cast<int>(slot);
        m_pendingKeyframeFrame = m_playhead;
        m_pendingKeyframeIsSection = atSection;
        return;
    }
    if (!m_snapshotOwner->save_snapshot_index(kTasFirstKeyframeSlot + static_cast<int>(slot))) {
        LOG(1, "[TAS] keyframe capture failed at frame %u\n", static_cast<unsigned int>(m_playhead));
        return;
    }
    m_keyframes[slot].movieFrame = m_playhead;
    m_keyframes[slot].valid = true;
    m_keyframes[slot].sectionCheckpoint = atSection;
    m_nextKeyframeSlot = slot + 1;
    LOG(1, "[TAS] %s checkpoint slot=%u movieFrame=%u\n",
        atSection ? "section" : "periodic",
        static_cast<unsigned int>(slot), static_cast<unsigned int>(m_playhead));
}

void TasManager::ClearSnapshot() {
    // Dropping the apparatus releases its reserved slots, so every keyframe held in them
    // is gone too. Covers import, exit and any base-state reset.
    ClearKeyframes();
    delete m_snapshotBuffer;
    m_snapshotBuffer = nullptr;
    m_snapshotSize = 0;
    delete m_snapshotOwner;
    m_snapshotOwner = nullptr;
    m_baseFrame = 0;
    m_playbackBaseReady = false;
    m_playbackBaseFrame = 0;
    m_baseLeadInRemaining = 0;
    m_capturePlaybackBaseAfterIncrement = false;
    m_finalizeBasePairAfterIncrement = false;
    m_finalizePresentationLeadInAfterIncrement = false;
    m_finishMovieAfterIncrement = false;
}

void TasManager::Enter() {
    if (m_active) {
        return;
    }
    if (!IsInTrainingMatch()) {
        SetError(L("TAS mode is available only during a training match.").c_str());
        return;
    }
    // Every TAS input goes through OverrideBattleInputPacked, which only reaches the game
    // via the BattleInputWrite hook. That hook is skipped when controller hooks are
    // disabled, so without it playback would run and silently do nothing.
    if (!IsBattleInputHookInstalled()) {
        SetError(L("TAS mode needs the controller hooks. Enable EnableControllerHooks in settings.ini and restart the game.").c_str());
        return;
    }

    m_active = true;
    m_runState = TasRunState::Idle;
    m_playhead = 0;
    m_runTarget = 0;
    m_presentationFramesRemaining = 0;
    m_presentationMode = false;
    m_lastScheduledFrame = 0;
    m_movie.clear();
    m_sections.clear();
    m_commandFrames.clear();
    m_commandCursor = 0;
    m_inputsParsed = false;
    m_rerecordCount = 0;
    m_error.clear();
    m_status.clear();

    auto& overrides = ControllerOverrideManager::GetInstance();
    m_p2KeyboardOverrideWasEnabled = overrides.IsMultipleKeyboardOverrideEnabled();
    if (m_p2KeyboardOverrideWasEnabled) {
        overrides.SetMultipleKeyboardOverrideEnabled(false);
    }
    LOG(1, "[TAS] entered movie mode frame=%u\n", GetCurrentFrame());

    auto* frameHistory = WindowManager::GetInstance().GetWindowContainer()
        ->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);
    // Shown for the whole session whatever "Show frame bar" says; the setting is not written.
    if (frameHistory) {
        frameHistory->SetForced(1);
        m_frameHistoryForcedByTas = true;
    }
}

void TasManager::Exit() {
    m_liveRecording = false;
    m_liveRecordingFrames.clear();
    m_liveRecordingOpponentFrames.clear();
    m_liveRecordingHasFrame = false;
    ClearInputOverride();
    if (m_p2KeyboardOverrideWasEnabled) {
        ControllerOverrideManager::GetInstance().SetMultipleKeyboardOverrideEnabled(true);
    }
    m_p2KeyboardOverrideWasEnabled = false;

    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    if (m_frameHistoryForcedByTas) {
        auto* frameHistory = WindowManager::GetInstance().GetWindowContainer()
            ->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);
        if (frameHistory) {
            frameHistory->SetForced(-1); // back to "Show frame bar"
        }
    }

    m_frameHistoryForcedByTas = false;
    m_playbackUiHidden = false;
    m_frameHistoryForcedBeforePlayback = kFrameHistoryNothingSaved;
    m_runState = TasRunState::Idle;
    m_active = false;
    m_playhead = 0;
    m_runTarget = 0;
    m_presentationFramesRemaining = 0;
    m_presentationMode = false;
    m_lastScheduledFrame = 0;
    m_movie.clear();
    m_commandFrames.clear();
    m_commandCursor = 0;
    m_inputsParsed = false;
    m_error.clear();
    m_status.clear();
    ClearSnapshot();
}

void TasManager::ScheduleMovieFrame() {
    if (m_playhead >= m_movie.size()) {
        ClearInputOverride();
        return;
    }
    m_scheduledInput = m_movie[m_playhead];
    m_hasScheduledInput = true;
    OverrideBattleInputPacked(0, m_scheduledInput.p1, 1);
    OverrideBattleInputPacked(1, m_scheduledInput.p2, 1);
}

void TasManager::ScheduleNeutralFrame() {
    m_scheduledInput = TasFrameInput{};
    m_hasScheduledInput = true;
    OverrideBattleInputPacked(0, m_scheduledInput.p1, 1);
    OverrideBattleInputPacked(1, m_scheduledInput.p2, 1);
}

bool TasManager::BeginMovieRun(TasRunState state, size_t target) {
    if (!m_active || !g_gameVals.pFrameCount || target > m_movie.size()) {
        return false;
    }
    m_runState = state;
    m_runTarget = target;
    m_lastScheduledFrame = *g_gameVals.pFrameCount;
    LOG(1, "[TAS] run state=%d playhead=%u target=%u movie=%u frame=%u\n",
        static_cast<int>(state), static_cast<unsigned int>(m_playhead),
        static_cast<unsigned int>(target), static_cast<unsigned int>(m_movie.size()),
        m_lastScheduledFrame);
    if (m_playhead >= m_runTarget) {
        FinishMovieRun(false);
        return true;
    }
    ScheduleMovieFrame();
    g_gameVals.isFrameFrozen = true;
    g_gameVals.framesToReach = m_lastScheduledFrame + 1;
    return true;
}

void TasManager::FinishMovieRun(bool completed) {
    ClearInputOverride();
    m_runTarget = m_playhead;
    m_runState = completed ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
    LOG(1, "[TAS] run finished completed=%d playhead=%u movie=%u frame=%u\n",
        completed ? 1 : 0, static_cast<unsigned int>(m_playhead),
        static_cast<unsigned int>(m_movie.size()), GetCurrentFrame());
    g_gameVals.isFrameFrozen = !completed;
    g_gameVals.framesToReach = completed ? 0 : GetCurrentFrame();

    if (completed && m_autoLoadAfterPlayback && HasBaseSnapshot()) {
        LoadBaseSnapshot();
        m_playhead = 0;
        m_runState = TasRunState::PausedAtMovieFrame;
    }
}

#ifdef BBCF_DEV_TOOLS
// "tas.test <step>" (developer builds, TestLink; docs/TestLink.md): drives the TAS session
// without its window, for checking what entering, playback and leaving do to the frame bar.
//   enter | savebase | neutral <frames> | play | present | stop | exit | state
// Each step logs "[TasTest] <step>: active, run state, frame bar forced/open, setting".
namespace {
void TasTestState(const char* step) {
    TasManager& tas = TasManager::Instance();
    auto* frameHistory = WindowManager::GetInstance().GetWindowContainer()
        ->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);
    LOG(1, "[TasTest] %s: active=%d playing=%d base=%d movie=%u bar forced=%d open=%d setting=%d\n", step,
        tas.IsActive() ? 1 : 0, tas.IsPlaybackRunning() ? 1 : 0, tas.HasBaseSnapshot() ? 1 : 0,
        static_cast<unsigned int>(tas.GetRecordedFrameCount()),
        frameHistory ? frameHistory->GetForced() : -9, frameHistory && frameHistory->IsOpen() ? 1 : 0,
        Settings::settingsIni.frameHistoryEnabled ? 1 : 0);
}
void RegisterTasTestCommand() {
    static bool done = false;
    if (done || !TestLink::TestCopy()) return;
    done = true;
    TestLink::RegisterCommand("tas.test", [](const std::string& args) {
        std::istringstream in(args);
        std::string step;
        in >> step;
        TasManager& tas = TasManager::Instance();
        if (step == "enter") tas.Enter();
        else if (step == "savebase") tas.SaveBaseSnapshot();
        else if (step == "neutral") { size_t n = 60; in >> n; tas.InsertNeutralFrames(tas.GetRecordedFrameCount(), n); }
        else if (step == "play") tas.StartPlayback(false);
        else if (step == "present") tas.StartPlayback(true);
        else if (step == "stop") tas.StopPlayback(false);
        else if (step == "exit") tas.Exit();
        TasTestState(step.c_str());
    });
}
}
#endif

void TasManager::Update() {
#ifdef BBCF_DEV_TOOLS
    RegisterTasTestCommand();
#endif
    if (m_active && !IsInTrainingMatch()) {
        Exit();
        return;
    }
    if (!m_active || !g_gameVals.pFrameCount) {
        return;
    }

    // GetFrameCounter invokes us immediately before incrementing the game's frame count.
    // The input hooks have therefore finished the current frame, and currentFrame + 1
    // is the exact movie position after this callback returns.
    // Recording is mutually exclusive with playback (StartLiveRecording refuses while a
    // run is going), so it gets the frame to itself and nothing below it can be reached.
    if (m_liveRecording) {
        SampleLiveRecordingFrame();
        return;
    }

    const unsigned int currentFrame = *g_gameVals.pFrameCount;
    if (m_runState == TasRunState::WaitingBaseLeadInBoundary) {
        m_runState = TasRunState::PreparingBaseLeadIn;
        m_capturePlaybackBaseAfterIncrement = true;
        return;
    }
    if (m_runState == TasRunState::PreparingBaseLeadIn) {
        if (m_baseLeadInRemaining > 0) --m_baseLeadInRemaining;
        if (m_baseLeadInRemaining == 0) {
            m_finalizeBasePairAfterIncrement = true;
            ClearInputOverride();
        } else {
            ScheduleNeutralFrame();
        }
        return;
    }
    if (m_runState == TasRunState::PresentationLeadIn) {
        if (m_baseLeadInRemaining > 0) --m_baseLeadInRemaining;
        if (m_baseLeadInRemaining == 0) {
            m_finalizePresentationLeadInAfterIncrement = true;
            ClearInputOverride();
        } else {
            ScheduleNeutralFrame();
        }
        return;
    }
    if (m_runState == TasRunState::PresentationLeadOut) {
        if (m_presentationFramesRemaining > 0) {
            --m_presentationFramesRemaining;
        }
        if (m_presentationFramesRemaining == 0) {
            m_finishMovieAfterIncrement = true;
            m_finishMovieCompleted = true;
            return;
        }
        ScheduleNeutralFrame();
        g_gameVals.isFrameFrozen = false;
        g_gameVals.framesToReach = 0;
        return;
    }

    if (m_runState != TasRunState::PlayingMovie && m_runState != TasRunState::ReplayingMovie) {
        return;
    }

    ++m_playhead;
    m_lastScheduledFrame = currentFrame + 1;
    CaptureKeyframeIfDue(true);
    if (m_playhead >= m_runTarget || m_playhead >= m_movie.size()) {
        m_finishMovieAfterIncrement = true;
        m_finishMovieCompleted = m_runState == TasRunState::PlayingMovie && m_playhead >= m_movie.size();
        return;
    }

    ScheduleMovieFrame();
    if (m_runState == TasRunState::PlayingMovie) {
        g_gameVals.isFrameFrozen = false;
        g_gameVals.framesToReach = 0;
    } else {
        g_gameVals.isFrameFrozen = true;
        g_gameVals.framesToReach = currentFrame + 2;
    }
}

void TasManager::StartMovieFrames() {
    m_presentationFramesRemaining = 0;
    m_runState = TasRunState::PlayingMovie;
    m_runTarget = m_movie.size();
    m_lastScheduledFrame = GetCurrentFrame();
    ScheduleMovieFrame();
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    LOG(1, "[TAS] continuous playback started playhead=%u target=%u movie=%u frame=%u\n",
        static_cast<unsigned int>(m_playhead), static_cast<unsigned int>(m_runTarget),
        static_cast<unsigned int>(m_movie.size()), m_lastScheduledFrame);
}

void TasManager::StartPresentationLeadOut() {
    ClearInputOverride();
    m_runState = TasRunState::PresentationLeadOut;
    m_presentationFramesRemaining = kPresentationLeadOutFrames;
    ScheduleNeutralFrame();
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    LOG(1, "[TAS] presentation lead-out started frames=%u\n", kPresentationLeadOutFrames);
}

void TasManager::StartPlayback(bool presentationMode) {
    if (IsPlaybackRunning() || m_liveRecording) {
        SetError(L("Stop the current run before starting playback.").c_str());
        return;
    }
    if (!HasBaseSnapshot()) {
        SetError(L("Save a base state before playback.").c_str());
        return;
    }
    if (!m_active || m_movie.empty()) {
        SetError(L("Edit movie input first.").c_str());
        return;
    }

    // Preview picks up from wherever the playhead is, so you can watch just the tail of a
    // combo you are working on. Presentation is a recording of the whole thing, and playing
    // from the very end has nowhere to go, so both of those restart from the base state.
    const bool restartFromBase = presentationMode || m_playhead >= m_movie.size();
    if (restartFromBase) {
        if (presentationMode ? !LoadPlaybackBaseSnapshot() : !LoadBaseSnapshot()) {
            return;
        }
        m_playhead = 0;
    }
    m_presentationMode = presentationMode;

    m_playbackUiHidden = presentationMode;
    auto* frameHistory = WindowManager::GetInstance().GetWindowContainer()
        ->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);
    if (frameHistory) {
        m_frameHistoryForcedBeforePlayback = frameHistory->GetForced();
        frameHistory->SetForced(0);
    }

    if (presentationMode) {
        ClearInputOverride();
        m_runState = TasRunState::PresentationLeadIn;
        m_runTarget = m_movie.size();
        m_baseLeadInRemaining = kPresentationLeadInFrames;
        ScheduleNeutralFrame();
        g_gameVals.isFrameFrozen = false;
        g_gameVals.framesToReach = 0;
        LOG(1, "[TAS] presentation lead-in started frames=%u movie=%u\n",
            kPresentationLeadInFrames, static_cast<unsigned int>(m_movie.size()));
    } else {
        StartMovieFrames();
    }
    m_error.clear();
}

void TasManager::StopPlayback(bool completed) {
    if (m_runState == TasRunState::WaitingForNetSession) {
        CancelPendingBaseSave();
        return;
    }
    if (IsPreparingBase()) {
        SetError(L("Wait for the base state to finish saving.").c_str());
        return;
    }
    const bool restoreB = m_runState == TasRunState::PresentationLeadIn;
    m_baseLeadInRemaining = 0;
    m_finalizePresentationLeadInAfterIncrement = false;
    m_pendingKeyframeSlot = -1;
    m_finishMovieAfterIncrement = false;
    m_playbackUiHidden = false;
    m_presentationFramesRemaining = 0;
    m_presentationMode = false;
    auto* frameHistory = WindowManager::GetInstance().GetWindowContainer()
        ->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);
    // Only what StartPlayback saved: a stop with no playback started leaves the bar alone.
    if (frameHistory && m_frameHistoryForcedBeforePlayback != kFrameHistoryNothingSaved) {
        frameHistory->SetForced(m_frameHistoryForcedBeforePlayback);
    }
    m_frameHistoryForcedBeforePlayback = kFrameHistoryNothingSaved;
    if (restoreB) {
        m_runState = TasRunState::PausedAtMovieFrame;
        LoadBaseSnapshot();
        return;
    }
    FinishMovieRun(completed);
}

void TasManager::EditAndAdvanceFrames(int count) {
    if (m_liveRecording) {
        SetError(L("Stop the recording before committing input.").c_str());
        return;
    }
    if (IsPlaybackRunning()) {
        SetError(L("Cannot advance frames during playback.").c_str());
        return;
    }
    if (!m_active || !HasBaseSnapshot() || count <= 0) {
        SetError(L("Save a base state before editing movie input.").c_str());
        return;
    }
    if (!m_inputsParsed && !ParseInputs()) {
        return;
    }

    const size_t frameCount = static_cast<size_t>(count);
    if (frameCount > (std::numeric_limits<size_t>::max)() - m_playhead) {
        SetError(L("Movie frame count exceeds the addressable size limit.").c_str());
        return;
    }
    PushUndoState();
    const size_t end = m_playhead + frameCount;
    if (m_playhead < m_movie.size()) {
        // This is the destructive edit the UI warns about: everything after the playhead
        // is replaced, which is exactly what makes a rerecord rather than an undo.
        LOG(1, "[TAS] overwrite at frame %u: movie %u -> %u frames\n",
            static_cast<unsigned int>(m_playhead),
            static_cast<unsigned int>(m_movie.size()),
            static_cast<unsigned int>(end));
        m_movie.resize(m_playhead);
        m_sections.erase(std::remove_if(m_sections.begin(), m_sections.end(),
            [this](const TasSection& section) { return section.frame >= m_playhead; }),
            m_sections.end());
        InvalidateSectionCheckpointsBefore(m_playhead);
        InvalidateKeyframesAfter(m_playhead);
        ++m_rerecordCount;
    }
    if (m_movie.size() < end) {
        m_movie.resize(end, TasFrameInput{});
    }
    for (size_t i = m_playhead; i < end; ++i) {
        if (m_commandCursor < m_commandFrames.size()) {
            m_movie[i] = m_commandFrames[m_commandCursor++];
        } else {
            m_movie[i] = TasFrameInput{};
        }
    }
    BeginMovieRun(TasRunState::ReplayingMovie, end);
    m_error.clear();
}

bool TasManager::CanEditMovie() const {
    return m_active && !IsPlaybackRunning() && !m_liveRecording;
}

void TasManager::PushUndoState() {
    m_undoStack.push_back(MovieState{ m_movie, m_sections, m_playhead });
    if (m_undoStack.size() > kUndoDepth) {
        m_undoStack.erase(m_undoStack.begin());
    }
    m_redoStack.clear();
}

void TasManager::ResyncAfterEdit(size_t firstChangedFrame) {
    InvalidateKeyframesAfter(firstChangedFrame);

    if (m_playhead > m_movie.size()) {
        m_playhead = m_movie.size();
    }
    // Frames the match has already played were rewritten, so the state on screen was produced
    // by input that no longer exists. Replay to the same position from the stored movie.
    if (firstChangedFrame < m_playhead && HasBaseSnapshot()) {
        SeekToFrame(m_playhead);
    }
}

bool TasManager::InsertNeutralFrames(size_t index, size_t count) {
    if (!CanEditMovie() || count == 0) {
        return false;
    }
    if (index > m_movie.size()) {
        index = m_movie.size();
    }
    PushUndoState();
    m_movie.insert(m_movie.begin() + static_cast<ptrdiff_t>(index), count, TasFrameInput{});
    for (TasSection& section : m_sections) {
        if (section.frame >= index) section.frame += count;
    }
    InvalidateSectionCheckpointsBefore(index);
    if (index <= m_playhead) {
        m_playhead += count;
    }
    LOG(1, "[TAS] insert %u neutral frame(s) at %u -> %u frames\n",
        static_cast<unsigned int>(count), static_cast<unsigned int>(index),
        static_cast<unsigned int>(m_movie.size()));
    ResyncAfterEdit(index);
    m_error.clear();
    return true;
}

bool TasManager::DeleteFrames(size_t index, size_t count) {
    if (!CanEditMovie() || count == 0 || index >= m_movie.size()) {
        return false;
    }
    count = (std::min)(count, m_movie.size() - index);
    PushUndoState();
    m_movie.erase(m_movie.begin() + static_cast<ptrdiff_t>(index),
        m_movie.begin() + static_cast<ptrdiff_t>(index + count));
    m_sections.erase(std::remove_if(m_sections.begin(), m_sections.end(),
        [index, count](const TasSection& section) {
            return section.frame >= index && section.frame < index + count;
        }), m_sections.end());
    InvalidateSectionCheckpointsBefore(index);
    for (TasSection& section : m_sections) {
        if (section.frame >= index + count) section.frame -= count;
    }
    if (m_playhead > index) {
        m_playhead -= (std::min)(count, m_playhead - index);
    }
    LOG(1, "[TAS] delete %u frame(s) at %u -> %u frames\n",
        static_cast<unsigned int>(count), static_cast<unsigned int>(index),
        static_cast<unsigned int>(m_movie.size()));
    ResyncAfterEdit(index);
    m_error.clear();
    return true;
}

bool TasManager::MoveFrames(size_t fromIndex, size_t count, size_t toIndex, size_t* outNewIndex) {
    if (!CanEditMovie() || count == 0 || fromIndex >= m_movie.size()) {
        return false;
    }
    count = (std::min)(count, m_movie.size() - fromIndex);
    if (toIndex > m_movie.size()) {
        toIndex = m_movie.size();
    }
    // Dropping inside the block being moved, or exactly where it already is, is a no-op.
    if (toIndex >= fromIndex && toIndex <= fromIndex + count) {
        return false;
    }

    PushUndoState();
    const std::vector<TasFrameInput> block(m_movie.begin() + static_cast<ptrdiff_t>(fromIndex),
        m_movie.begin() + static_cast<ptrdiff_t>(fromIndex + count));
    m_movie.erase(m_movie.begin() + static_cast<ptrdiff_t>(fromIndex),
        m_movie.begin() + static_cast<ptrdiff_t>(fromIndex + count));

    const size_t insertAt = toIndex > fromIndex ? toIndex - count : toIndex;
    m_movie.insert(m_movie.begin() + static_cast<ptrdiff_t>(insertAt), block.begin(), block.end());
    InvalidateSectionCheckpointsBefore((std::min)(fromIndex, toIndex));
    for (TasSection& section : m_sections) {
        const size_t frame = section.frame;
        if (frame >= fromIndex && frame < fromIndex + count) {
            section.frame = insertAt + (frame - fromIndex);
        } else if (toIndex > fromIndex && frame >= fromIndex + count && frame < toIndex) {
            section.frame -= count;
        } else if (toIndex < fromIndex && frame >= toIndex && frame < fromIndex) {
            section.frame += count;
        }
    }
    std::sort(m_sections.begin(), m_sections.end(), [](const TasSection& a, const TasSection& b) {
        return a.frame < b.frame;
    });

    if (outNewIndex) {
        *outNewIndex = insertAt;
    }
    LOG(1, "[TAS] move %u frame(s) from %u to %u\n",
        static_cast<unsigned int>(count), static_cast<unsigned int>(fromIndex),
        static_cast<unsigned int>(insertAt));
    ResyncAfterEdit((std::min)(fromIndex, insertAt));
    m_error.clear();
    return true;
}

bool TasManager::SetFrameInput(size_t index, TasFrameInput input) {
    if (!CanEditMovie() || index >= m_movie.size()) {
        return false;
    }
    PushUndoState();
    m_movie[index] = input;
    // Retyping a frame changes the frame contents but does not delete the frame itself.
    // A marker attached to this frame must therefore remain attached to it.
    InvalidateSectionCheckpointsBefore(index);
    ResyncAfterEdit(index);
    m_error.clear();
    return true;
}

bool TasManager::DuplicateFrames(size_t index, size_t count) {
    if (!CanEditMovie() || count == 0 || index >= m_movie.size()) {
        return false;
    }
    count = (std::min)(count, m_movie.size() - index);
    PushUndoState();
    const std::vector<TasFrameInput> block(m_movie.begin() + static_cast<ptrdiff_t>(index),
        m_movie.begin() + static_cast<ptrdiff_t>(index + count));
    m_movie.insert(m_movie.begin() + static_cast<ptrdiff_t>(index + count), block.begin(), block.end());
    ResyncAfterEdit(index + count);
    m_error.clear();
    return true;
}

bool TasManager::Undo() {
    if (!CanEditMovie() || m_undoStack.empty()) {
        return false;
    }
    m_redoStack.push_back(MovieState{ m_movie, m_sections, m_playhead });
    const MovieState state = m_undoStack.back();
    m_undoStack.pop_back();
    m_movie = state.movie;
    m_sections = state.sections;
    m_playhead = (std::min)(state.playhead, m_movie.size());
    ClearKeyframes();
    if (HasBaseSnapshot()) {
        SeekToFrame(m_playhead);
    }
    m_status = L("Undone.");
    return true;
}

bool TasManager::Redo() {
    if (!CanEditMovie() || m_redoStack.empty()) {
        return false;
    }
    m_undoStack.push_back(MovieState{ m_movie, m_sections, m_playhead });
    const MovieState state = m_redoStack.back();
    m_redoStack.pop_back();
    m_movie = state.movie;
    m_sections = state.sections;
    m_playhead = (std::min)(state.playhead, m_movie.size());
    ClearKeyframes();
    if (HasBaseSnapshot()) {
        SeekToFrame(m_playhead);
    }
    m_status = L("Redone.");
    return true;
}

void TasManager::ResetParsedInputs() {
    if (!m_active) {
        return;
    }
    if (!m_inputsParsed && !ParseInputs()) {
        return;
    }

    for (auto& frame : m_commandFrames) {
        frame = TasFrameInput{};
    }
    m_commandCursor = 0;
    m_error.clear();
    m_status = L("Parsed inputs reset to neutral.");
}

void TasManager::ResetMovie() {
    if (!m_active) {
        return;
    }
    StopPlayback(false);
    if (HasBaseSnapshot()) {
        LoadBaseSnapshot();
    }
    ClearInputOverride();
    m_movie.clear();
    m_sections.clear();
    ClearKeyframes();
    m_undoStack.clear();
    m_redoStack.clear();
    m_playhead = 0;
    m_runTarget = 0;
    m_commandCursor = 0;
    m_runState = TasRunState::Idle;
    m_error.clear();
    m_status = L("Movie reset.");
}

bool TasManager::AdvanceOneFrame() {
    return AdvanceFrames(1);
}

bool TasManager::AdvanceFrames(int count) {
    if (count <= 0) {
        return true;
    }
    if (IsPlaybackRunning()) {
        SetError(L("Cannot advance frames during playback.").c_str());
        return false;
    }
    EditAndAdvanceFrames(count);
    return m_error.empty();
}

bool TasManager::SeekToFrame(size_t targetFrame) {
    // StopLiveRecording clears the flag before it seeks the match back, so its own seek
    // still gets through here.
    if (m_liveRecording) {
        SetError(L("Stop the recording before moving through the combo.").c_str());
        return false;
    }
    if (IsPlaying()) {
        SetError(L("Cannot seek during playback.").c_str());
        return false;
    }
    if (!m_active || !HasBaseSnapshot()) {
        SetError(L("Save a base state before seeking.").c_str());
        return false;
    }
    if (targetFrame > m_movie.size()) {
        targetFrame = m_movie.size();
    }
    const int keyframe = FindKeyframeFor(targetFrame);
    if (keyframe >= 0 && m_keyframes[keyframe].movieFrame > 0) {
        // Restart from the nearest keyframe and re-simulate only the remainder.
        if (m_snapshotOwner->load_snapshot_index(kTasFirstKeyframeSlot + keyframe)) {
            ClearInputOverride();
            m_playhead = m_keyframes[keyframe].movieFrame;
            m_runTarget = m_playhead;
            m_lastScheduledFrame = GetCurrentFrame();
            g_gameVals.isFrameFrozen = true;
            g_gameVals.framesToReach = GetCurrentFrame();
            if (m_playhead == targetFrame) {
                m_runState = TasRunState::PausedAtMovieFrame;
                m_status = L("Seek complete.");
                return true;
            }
            m_status = L("Seeking...");
            return BeginMovieRun(TasRunState::ReplayingMovie, targetFrame);
        }
        LOG(1, "[TAS] keyframe load failed, falling back to the base state\n");
    }

    if (!LoadBaseSnapshot()) {
        return false;
    }

    // LoadBaseSnapshot leaves the playhead at 0, which is already the answer for a seek
    // to the start; anything further is re-simulated from the stored input.
    if (targetFrame == 0) {
        ClearInputOverride();
        m_runTarget = 0;
        m_runState = m_movie.empty() ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
        m_status = L("At the start of the movie.");
        return true;
    }

    m_status = L("Seeking...");
    return BeginMovieRun(TasRunState::ReplayingMovie, targetFrame);
}

bool TasManager::SeekRelative(int delta) {
    if (delta == 0) {
        return true;
    }
    if (delta > 0) {
        return AdvanceOrExtend(delta);
    }

    const size_t amount = static_cast<size_t>(-static_cast<long long>(delta));
    const size_t target = amount >= m_playhead ? 0 : m_playhead - amount;
    if (target == m_playhead) {
        return true;
    }
    return SeekToFrame(target);
}

bool TasManager::AdvanceOrExtend(int count) {
    if (count <= 0) {
        return true;
    }
    if (IsPlaybackRunning()) {
        SetError(L("Cannot seek during playback.").c_str());
        return false;
    }
    if (!m_active || !HasBaseSnapshot()) {
        SetError(L("Save a base state before seeking.").c_str());
        return false;
    }

    const size_t target = m_playhead + static_cast<size_t>(count);
    if (target > m_movie.size()) {
        // Running off the end is not an error: the combo simply gets that many idle frames,
        // which is what waiting looks like in a movie.
        m_movie.resize(target, TasFrameInput{});
    }

    // Forward movement never needs a reload - the match is already at m_playhead, so the
    // frames in between are simply played out from here.
    m_status.clear();
    return BeginMovieRun(TasRunState::ReplayingMovie, target);
}

// A recorded frame comes straight off the game's packed input word, which carries bits the
// notation cannot express (the SPECIAL macro button, and a direction nibble the game is free
// to leave at 0). Anything the composer could not parse back is dropped here, so the text
// this produces is always valid and always round-trips.
static uint16_t SanitizeRecordedInput(uint16_t packed) {
    const uint16_t direction = static_cast<uint16_t>(packed & 0x0F);
    const uint16_t buttons = static_cast<uint16_t>(packed & 0x1F0); // A B C D + taunt
    return static_cast<uint16_t>((direction >= 1 && direction <= 9 ? direction : 5) | buttons);
}

size_t TasManager::GetLiveRecordingFrameLimit() {
    // 60 seconds. Long enough for any combo, and short enough that the notation it produces
    // still fits the composer's text field even if every frame carries buttons.
    return 3600;
}

bool TasManager::StartLiveRecording(int player, std::vector<uint16_t> opponentFrames) {
    if (m_liveRecording || (player != 0 && player != 1)) {
        return false;
    }
    if (!m_active) {
        SetError(L("TAS mode is not active.").c_str());
        return false;
    }
    if (IsPlaybackRunning()) {
        SetError(L("Cannot record while playback is running.").c_str());
        return false;
    }
    // Stopping seeks back to where the editor was, and committing the capture re-simulates
    // from the base state. Both need one, so there is no point starting without it.
    if (!HasBaseSnapshot()) {
        SetError(L("Save a base state before recording live input.").c_str());
        return false;
    }
    if (!IsInTrainingMatch()) {
        SetError(L("TAS mode is available only during a training match.").c_str());
        return false;
    }
    if (!IsBattleInputHookInstalled()) {
        SetError(L("TAS mode needs the controller hooks. Enable EnableControllerHooks in settings.ini and restart the game.").c_str());
        return false;
    }

    m_liveRecording = true;
    m_liveRecordingPlayer = player;
    m_liveRecordingReturnFrame = m_playhead;
    m_liveRecordingHasFrame = false;
    m_liveRecordingLastFrame = 0;
    m_liveRecordingFrames.clear();
    m_liveRecordingOpponentFrames = std::move(opponentFrames);

    // Hand the pad back: the recorded player must be free of any override, and the match has
    // to actually run, which it does not after a commit leaves it frozen on a frame.
    ClearInputOverride();
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    m_error.clear();
    m_status = L("Recording live input. Press Stop to put it in the text field.");
    LOG(1, "[TAS] live recording started player=%d from movie frame %u\n",
        player, static_cast<unsigned int>(m_liveRecordingReturnFrame));
    return true;
}

void TasManager::StopLiveRecording() {
    if (!m_liveRecording) {
        return;
    }
    m_liveRecording = false;
    ClearInputOverride();
    LOG(1, "[TAS] live recording stopped player=%d frames=%u\n",
        m_liveRecordingPlayer, static_cast<unsigned int>(m_liveRecordingFrames.size()));

    // The frames the user just played were a capture, not a commit, so the match goes back
    // to where the editor left it. The movie is untouched either way.
    SeekToFrame(m_liveRecordingReturnFrame);
}

std::string TasManager::TakeLiveRecordingNotation(size_t maxChars) {
    std::string notation;
    size_t kept = 0;
    for (uint16_t packed : m_liveRecordingFrames) {
        const std::string token = FormatInput(packed);
        // Cutting mid-token would leave notation the composer rejects, so a frame either
        // fits whole or ends the string.
        if (notation.size() + token.size() > maxChars) {
            break;
        }
        notation += token;
        ++kept;
    }
    if (kept < m_liveRecordingFrames.size()) {
        m_status = L("The recording was longer than the text field holds and was cut short.");
    }
    m_liveRecordingFrames.clear();
    m_liveRecordingHasFrame = false;
    return notation;
}

void TasManager::SampleLiveRecordingFrame() {
    const unsigned int frame = *g_gameVals.pFrameCount;
    if (m_liveRecordingHasFrame && m_liveRecordingLastFrame == frame) {
        return;
    }
    m_liveRecordingLastFrame = frame;
    m_liveRecordingHasFrame = true;

    if (m_liveRecordingFrames.size() >= GetLiveRecordingFrameLimit()) {
        StopLiveRecording();
        m_status = L("Recording stopped at the frame limit.");
        return;
    }

    m_liveRecordingFrames.push_back(
        SanitizeRecordedInput(GetLastObservedBattleInputPacked(static_cast<uint32_t>(m_liveRecordingPlayer))));

    // Hold the other player to its own typed command, which is what a commit will give it.
    // Past the end of that command it goes neutral, matching how EditAndAdvanceFrames pads.
    const uint32_t other = m_liveRecordingPlayer == 0 ? 1u : 0u;
    const size_t index = m_liveRecordingFrames.size() - 1;
    const uint16_t otherPacked = index < m_liveRecordingOpponentFrames.size()
        ? m_liveRecordingOpponentFrames[index]
        : static_cast<uint16_t>(5);
    OverrideBattleInputPacked(other, otherPacked, 1);
}

void TasManager::ResumeGame() {
    if (m_runState == TasRunState::WaitingForNetSession) {
        CancelPendingBaseSave();
        return;
    }
    if (IsPreparingBase()) {
        SetError(L("Wait for the base state to finish saving.").c_str());
        return;
    }
    if (m_runState == TasRunState::PresentationLeadIn) {
        StopPlayback(false);
        return;
    }
    ClearInputOverride();
    m_presentationFramesRemaining = 0;
    m_presentationMode = false;
    m_runTarget = m_playhead;
    m_runState = m_movie.empty() ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
}

bool TasManager::SaveBaseSnapshot() {
    if (!m_active || !IsInTrainingMatch()) {
        SetError(L("Enter a training match and enable TAS mode first.").c_str());
        return false;
    }
    if (IsPlaybackRunning() || m_liveRecording) {
        SetError(L("Finish the current run before saving a base state.").c_str());
        return false;
    }
    if (!m_snapshotOwner || !m_snapshotOwner->check_if_valid(
        g_interfaces.player1.GetData(), g_interfaces.player2.GetData())) {
        delete m_snapshotOwner;
        m_snapshotOwner = new SnapshotApparatus();
        if (!m_snapshotOwner->ReserveSlots("tas_editor", kTasSlotRequest)) {
            delete m_snapshotOwner;
            m_snapshotOwner = nullptr;
            m_snapshotSize = 0;
            m_playbackBaseReady = false;
            ClearKeyframes();
            SetError(L("Could not reserve the TAS snapshot slots.").c_str());
            return false;
        }
    }
    if (!m_snapshotOwner->EnsureNetInit()) {
        if (!SnapshotApparatus::IsWaitingOnNetSession()) {
            SetError(L("Base-state save failed.").c_str());
            return false;
        }
        // BBCF cannot set its savestates up while its ranked search sits in a matchmaking
        // lobby, and the search moves between lobbies on its own. So rather than fail, hold
        // the request and let PollPendingBaseSave start it in the next gap.
        //
        // The match is frozen meanwhile, so the base is the moment the user asked for rather
        // than wherever they had moved to by the time the gap came. The freeze only stops
        // the battle update; the search keeps cycling lobbies under it (measured 2026-10-04:
        // left one lobby and entered the next while TAS held the match frozen), and the poll
        // runs from the render loop, so the wait still ends.
        m_waitFrozeMatch = !g_gameVals.isFrameFrozen;
        m_waitPrevFramesToReach = g_gameVals.framesToReach;
        ClearInputOverride();
        g_gameVals.isFrameFrozen = true;
        g_gameVals.framesToReach = GetCurrentFrame();
        m_runState = TasRunState::WaitingForNetSession;
        m_netSessionWaitStartMs = GetTickCount();
        m_error.clear();
        m_status = L("Waiting for the game's ranked search to leave its lobby...");
        LOG(1, "[TAS] base save waiting: netSessionKind=%d (ranked search in a lobby)\n",
            SnapshotApparatus::GetNetSessionKind());
        return true;
    }
    ClearInputOverride();
    ClearKeyframes();
    m_snapshotSize = 0;
    m_playbackBaseReady = false;
    m_capturePlaybackBaseAfterIncrement = false;
    m_finalizeBasePairAfterIncrement = false;
    m_finalizePresentationLeadInAfterIncrement = false;
    m_finishMovieAfterIncrement = false;
    m_baseLeadInRemaining = 0;
    m_playhead = 0;
    m_runTarget = 0;
    m_presentationMode = false;
    m_presentationFramesRemaining = 0;
    m_runState = TasRunState::WaitingBaseLeadInBoundary;
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    m_error.clear();
    m_status = L("Saving the base state...");
    return true;
}

void TasManager::PollPendingBaseSave() {
    if (m_runState != TasRunState::WaitingForNetSession) {
        return;
    }
    if (!m_active || !IsInTrainingMatch()) {
        CancelPendingBaseSave();
        return;
    }
    if (SnapshotApparatus::IsWaitingOnNetSession()) {
        return;
    }
    LOG(1, "[TAS] ranked search left its lobby after %lu ms; saving the base state\n",
        static_cast<unsigned long>(GetTickCount() - m_netSessionWaitStartMs));
    // SaveBaseSnapshot redoes every check (the players may have changed while waiting) and
    // now finds the init possible, so it goes straight on to the lead-in.
    const bool waitFrozeMatch = m_waitFrozeMatch;
    const unsigned int waitPrevFramesToReach = m_waitPrevFramesToReach;
    m_runState = m_movie.empty() ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
    const bool started = SaveBaseSnapshot();
    if (m_runState == TasRunState::WaitingForNetSession) {
        // Back in a lobby between the check and the init: keep waiting, and keep what the
        // first freeze has to restore on Cancel rather than the frozen state it found.
        m_waitFrozeMatch = waitFrozeMatch;
        m_waitPrevFramesToReach = waitPrevFramesToReach;
        return;
    }
    m_waitFrozeMatch = false;
    // On success the lead-in has already unfrozen the match. On failure, do not leave it
    // frozen on the user's behalf.
    if (!started && waitFrozeMatch) {
        g_gameVals.isFrameFrozen = false;
        g_gameVals.framesToReach = waitPrevFramesToReach;
    }
}

void TasManager::CancelPendingBaseSave() {
    if (m_runState != TasRunState::WaitingForNetSession) {
        return;
    }
    LOG(1, "[TAS] base save cancelled while waiting for the ranked search\n");
    // Hand the match back the way it was before the wait froze it.
    if (m_waitFrozeMatch) {
        g_gameVals.isFrameFrozen = false;
        g_gameVals.framesToReach = m_waitPrevFramesToReach;
    }
    m_waitFrozeMatch = false;
    m_runState = m_movie.empty() ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
    m_status.clear();
}

unsigned int TasManager::GetNetSessionWaitSeconds() const {
    if (m_runState != TasRunState::WaitingForNetSession) {
        return 0;
    }
    return static_cast<unsigned int>((GetTickCount() - m_netSessionWaitStartMs) / 1000);
}

bool TasManager::LoadBaseSnapshot() {
    if (!m_active || !IsInTrainingMatch() || !HasBaseSnapshot()) {
        SetError(L("No native base state is available.").c_str());
        return false;
    }
    if (IsPlaybackRunning() || m_liveRecording) {
        SetError(L("Stop the current run before restoring the base state.").c_str());
        return false;
    }
    ClearInputOverride();
    m_presentationFramesRemaining = 0;
    if (!m_snapshotOwner->load_snapshot_index(kTasBaseSlot)) {
        SetError(L("Native base-state load failed.").c_str());
        return false;
    }

    m_playhead = 0;
    m_runTarget = 0;
    m_lastScheduledFrame = GetCurrentFrame();
    m_runState = m_movie.empty() ? TasRunState::Idle : TasRunState::PausedAtMovieFrame;
    g_gameVals.isFrameFrozen = true;
    g_gameVals.framesToReach = GetCurrentFrame();
    m_error.clear();
    return true;
}

bool TasManager::AddSection(size_t frame, const std::string& name) {
    if (!CanEditMovie() || name.empty() || frame > m_movie.size()) {
        return false;
    }
    const auto it = std::lower_bound(m_sections.begin(), m_sections.end(), frame,
        [](const TasSection& section, size_t value) { return section.frame < value; });
    if (it != m_sections.end() && it->frame == frame) {
        return false;
    }
    PushUndoState();
    m_sections.insert(it, TasSection{ frame, name });
    if (frame + 1 == m_playhead) {
        CaptureKeyframeIfDue();
    }
    return true;
}

bool TasManager::RemoveSection(size_t index) {
    if (!CanEditMovie() || index >= m_sections.size()) {
        return false;
    }
    PushUndoState();
    m_sections.erase(m_sections.begin() + static_cast<ptrdiff_t>(index));
    return true;
}

int TasManager::FindSectionAtOrBefore(size_t frame) const {
    int found = -1;
    for (size_t i = 0; i < m_sections.size(); ++i) {
        if (m_sections[i].frame > frame) {
            break;
        }
        found = static_cast<int>(i);
    }
    return found;
}

bool TasManager::ExportMovie(const std::string& path, bool includeInitialConditions) {
    if (m_movie.empty() || path.empty()) {
        SetError(m_movie.empty() ? "There is no movie to export." : "Choose an export filename.");
        return false;
    }
    std::ofstream output(path.c_str(), std::ios::out | std::ios::trunc);
    if (!output) {
        SetError(L("Could not open the TAS file for writing.").c_str());
        return false;
    }
    output << kTasMovieHeaderV2 << '\n';
    output << "frames " << m_movie.size() << '\n';
    if (includeInitialConditions) {
        output << "initial_conditions\n";
        output << "p1_character " << (g_interfaces.player1.GetData() ? getCharacterNameByIndexA(g_interfaces.player1.GetData()->charIndex) : "Unknown") << '\n';
        output << "p2_character " << (g_interfaces.player2.GetData() ? getCharacterNameByIndexA(g_interfaces.player2.GetData()->charIndex) : "Unknown") << '\n';
        output << "base_frame " << m_baseFrame << '\n';
        output << "cursor " << m_playhead << '\n';
        output << "base_snapshot " << (HasBaseSnapshot() ? "available_current_process_only" : "not_saved") << '\n';
        output << "end_initial_conditions\n";
    }
    if (!m_sections.empty()) {
        output << "sections\n";
        for (const TasSection& section : m_sections) {
            output << "section " << section.frame << ' ' << section.name << '\n';
        }
        output << "end_sections\n";
    }
    output << "# Inputs use numpad notation: 7 8 9 / 4 5 6 / 1 2 3; suffixes A B C D are buttons, ap is the taunt button.\n";
    output << "# A frame with no direction written is neutral, so \"D\" means the same as \"5D\".\n";
    for (size_t i = 0; i < m_movie.size(); ++i) {
        output << i << " | P1=" << HumanInput(m_movie[i].p1)
               << " | P2=" << HumanInput(m_movie[i].p2) << '\n';
    }
    if (!output) {
        SetError(L("Failed while writing the TAS file.").c_str());
        return false;
    }
    m_error.clear();
    {
        char formatted[512];
        std::snprintf(formatted, sizeof(formatted), Messages.Exported_s(), path.c_str());
        m_status = formatted;
    }
    LOG(1, "[TAS] exported movie path=%s frames=%u\n", path.c_str(), static_cast<unsigned int>(m_movie.size()));
    return true;
}

bool TasManager::ImportMovie(const std::string& path) {
    std::ifstream input(path.c_str());
    if (!input) {
        SetError(L("Could not open the selected TAS file.").c_str());
        return false;
    }
    std::string header;
    if (!std::getline(input, header)) {
        SetError(L("The TAS file is empty.").c_str());
        return false;
    }
    if (!header.empty() && header.back() == '\r') header.pop_back();
    std::string framesLabel;
    size_t declaredCount = 0;
    if (header == kTasMovieHeaderV1) {
        if (!(input >> framesLabel >> declaredCount) || framesLabel != "frames" || declaredCount == 0) {
            SetError(L("The V1 TAS file has an invalid frame count.").c_str());
            return false;
        }
    } else if (header == kTasMovieHeaderV2) {
        if (!(input >> framesLabel >> declaredCount) || framesLabel != "frames" || declaredCount == 0) {
            SetError(L("The V2 TAS file has an invalid frame count.").c_str());
            return false;
        }
        std::string line;
        std::vector<TasSection> importedSections;
        std::getline(input, line);
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            if (line == "initial_conditions") {
                while (std::getline(input, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line == "end_initial_conditions") break;
                }
                continue;
            }
            if (line == "sections") {
                while (std::getline(input, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line == "end_sections") break;
                    if (line.rfind("section ", 0) != 0) continue;
                    std::istringstream sectionStream(line.substr(8));
                    size_t frame = 0;
                    if (!(sectionStream >> frame)) continue;
                    std::string name;
                    std::getline(sectionStream, name);
                    if (!name.empty() && name.front() == ' ') name.erase(0, 1);
                    if (!name.empty() && frame <= declaredCount) {
                        importedSections.push_back(TasSection{ frame, name });
                    }
                }
                continue;
            }
            break;
        }
        std::stable_sort(importedSections.begin(), importedSections.end(), [](const TasSection& a, const TasSection& b) {
            return a.frame < b.frame;
        });
        for (size_t i = 1; i < importedSections.size(); ++i) {
            if (importedSections[i - 1].frame == importedSections[i].frame) {
                SetError(L("The V2 TAS file contains duplicate sections.").c_str());
                return false;
            }
        }
        if (input && !line.empty() && line[0] != '#') {
            std::vector<TasFrameInput> imported;
            for (size_t expected = 0; expected < declaredCount; ++expected) {
                if (expected != 0 && !std::getline(input, line)) {
                    SetError(L("The V2 TAS file is missing frame data.").c_str());
                    return false;
                }
                if (!line.empty() && line.back() == '\r') line.pop_back();
                const size_t firstBar = line.find(" | P1=");
                const size_t secondBar = line.find(" | P2=", firstBar == std::string::npos ? 0 : firstBar + 6);
                if (firstBar == std::string::npos || secondBar == std::string::npos) {
                    SetError(L("The V2 TAS file contains an invalid frame.").c_str());
                    return false;
                }
                std::istringstream indexStream(line.substr(0, firstBar));
                size_t index = 0;
                if (!(indexStream >> index) || index != expected) {
                    SetError(L("The V2 TAS file contains an invalid frame index.").c_str());
                    return false;
                }
                const std::string p1Text = line.substr(firstBar + 6, secondBar - (firstBar + 6));
                const std::string p2Text = line.substr(secondBar + 6);
                uint16_t p1 = 0, p2 = 0;
                if (!ParseHumanInput(p1Text, &p1) || !ParseHumanInput(p2Text, &p2)) {
                    SetError(L("The V2 TAS file contains an invalid input.").c_str());
                    return false;
                }
                imported.push_back(TasFrameInput{p1, p2});
            }
            if (imported.size() != declaredCount) {
                SetError(L("The V2 TAS file is missing frame data.").c_str());
                return false;
            }
            ClearInputOverride(); ClearSnapshot(); m_movie.swap(imported); m_sections.swap(importedSections);
            m_playhead = 0; m_runTarget = 0; m_presentationFramesRemaining = 0;
            m_presentationMode = false; m_runState = TasRunState::Idle;
            m_error.clear(); {
        char formatted[512];
        std::snprintf(formatted, sizeof(formatted),
            Messages.Imported_s_Save_a_matching_base_state_before_playback(), path.c_str());
        m_status = formatted;
    }
            return true;
        }
        SetError(L("The V2 TAS file contains no frame data.").c_str());
        return false;
    } else {
        SetError(L("The TAS file has an unknown format.").c_str());
        return false;
    }
    std::vector<TasFrameInput> imported;
    imported.reserve(declaredCount);
    for (size_t expectedIndex = 0; expectedIndex < declaredCount; ++expectedIndex) {
        size_t index = 0; unsigned int p1 = 0, p2 = 0;
        if (!(input >> index >> p1 >> p2) || index != expectedIndex || p1 > UINT16_MAX || p2 > UINT16_MAX ||
            (p1 & 0xF) < 1 || (p1 & 0xF) > 9 || (p2 & 0xF) < 1 || (p2 & 0xF) > 9) {
            SetError(L("The V1 TAS file contains an invalid frame.").c_str()); return false;
        }
        imported.push_back(TasFrameInput{static_cast<uint16_t>(p1), static_cast<uint16_t>(p2)});
    }
    ClearInputOverride(); ClearSnapshot(); m_movie.swap(imported); m_sections.clear();
    m_playhead = 0; m_runTarget = 0; m_presentationFramesRemaining = 0;
    m_presentationMode = false; m_runState = TasRunState::Idle;
    m_error.clear(); {
        char formatted[512];
        std::snprintf(formatted, sizeof(formatted),
            Messages.Imported_s_Save_a_matching_base_state_before_playback(), path.c_str());
        m_status = formatted;
    }
    LOG(1, "[TAS] imported movie path=%s frames=%u\n", path.c_str(), static_cast<unsigned int>(m_movie.size()));
    return true;
}

bool TasManager::TryParseCommand(const std::string& text, std::vector<uint16_t>* out) {
    if (!out) {
        return false;
    }
    out->clear();
    uint16_t pendingButtons = 0;
    bool sawDirection = false;

    // A command that opens with a button has no direction written in front of it, which is how
    // people actually write a button-only frame: "D", "ABCD", "ap" for the taunt. Neutral is what
    // the game reads when no direction is held, so an implied 5 is both the obvious reading and
    // the correct one. Without this the parser rejected the whole command.
    const auto startImpliedNeutralFrame = [&]() {
        if (!sawDirection || out->empty()) {
            out->push_back(5);
            sawDirection = true;
        }
    };

    // 360 and 720 are the usual names for one and two full circles, written as the circle a
    // 360-command super needs: 412369874 and 41236987412369874. 0 is not a direction, so neither
    // can be read any other way, and anything they precede attaches to their last frame (8).
    static const struct { const char* name; const char* motion; } kCircles[] = {
        { "360", "412369874" },
        { "720", "41236987412369874" },
    };

    for (size_t i = 0; i < text.size(); ) {
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(text[i])));
        const char* circle = nullptr;
        for (const auto& entry : kCircles) {
            if (text.compare(i, 3, entry.name) == 0) {
                circle = entry.motion;
                break;
            }
        }
        if (circle != nullptr) {
            if (pendingButtons && !out->empty()) {
                out->back() = static_cast<uint16_t>(out->back() + pendingButtons);
                pendingButtons = 0;
            }
            for (const char* d = circle; *d != '\0'; ++d) {
                out->push_back(static_cast<uint16_t>(*d - '0'));
            }
            sawDirection = true;
            i += 3;
        } else if (ch >= '1' && ch <= '9') {
            if (pendingButtons && !out->empty()) {
                out->back() = static_cast<uint16_t>(out->back() + pendingButtons);
                pendingButtons = 0;
            }
            out->push_back(static_cast<uint16_t>(ch - '0'));
            sawDirection = true;
            ++i;
        } else if (ch == 'A' && i + 1 < text.size() &&
                   static_cast<char>(std::toupper(static_cast<unsigned char>(text[i + 1]))) == 'P') {
            // "ap" = taunt button attached to the current frame. Checked before the single
            // 'A' branch so 5ap does not get parsed as "5A" followed by an invalid 'p'.
            if (pendingButtons & kInputButtonTaunt) {
                return false;
            }
            startImpliedNeutralFrame();
            pendingButtons = static_cast<uint16_t>(pendingButtons + kInputButtonTaunt);
            i += 2;
        } else if (ch == 'A' || ch == 'B' || ch == 'C' || ch == 'D') {
            startImpliedNeutralFrame();
            pendingButtons = static_cast<uint16_t>(pendingButtons + ButtonValue(ch));
            ++i;
        } else if (ch != ' ' && ch != ',' && ch != '-') {
            return false;
        } else {
            ++i;
        }
    }
    if (pendingButtons && !out->empty()) {
        out->back() = static_cast<uint16_t>(out->back() + pendingButtons);
    }
    return !out->empty();
}

bool TasManager::ParseInputs() {
    std::vector<uint16_t> p1;
    std::vector<uint16_t> p2;
    if (!TryParseCommand(m_p1Text, &p1)) {
        SetError(L("Invalid P1 input. Use examples such as 5C, 28D, 623C, 656, 5ap, or D on its own.").c_str());
        return false;
    }
    if (!TryParseCommand(m_p2Text, &p2)) {
        SetError(L("Invalid P2 input. Use examples such as 5C, 28D, 623C, 656, 5ap, or D on its own.").c_str());
        return false;
    }

    const size_t frameCount = p1.size() > p2.size() ? p1.size() : p2.size();
    m_commandFrames.assign(frameCount, TasFrameInput{});
    for (size_t i = 0; i < frameCount; ++i) {
        m_commandFrames[i].p1 = i < p1.size() ? p1[i] : 5;
        m_commandFrames[i].p2 = i < p2.size() ? p2[i] : 5;
    }
    m_commandCursor = 0;
    m_inputsParsed = true;
    m_error.clear();
    return true;
}

bool TasManager::SetInputText(const std::string& p1, const std::string& p2) {
    m_p1Text = p1;
    m_p2Text = p2;
    return ParseInputs();
}

std::string TasManager::FormatInput(uint16_t packed) {
    std::string result(1, static_cast<char>('0' + (packed & 0x0F)));
    if (packed & 16) result += 'A';
    if (packed & 32) result += 'B';
    if (packed & 64) result += 'C';
    if (packed & 128) result += 'D';
    if (packed & kInputButtonTaunt) result += "ap";
    return result;
}

TasFrameInput TasManager::GetMovieFrame(size_t index) const {
    return index < m_movie.size() ? m_movie[index] : TasFrameInput{};
}

TasFrameInput TasManager::GetCommandInput() const {
    if (m_commandCursor >= m_commandFrames.size()) {
        return TasFrameInput{};
    }
    return m_commandFrames[m_commandCursor];
}

TasFrameInput TasManager::GetMovieInput() const {
    return m_playhead < m_movie.size() ? m_movie[m_playhead] : TasFrameInput{};
}

TasFrameInput TasManager::GetCurrentInput() const {
    return IsEditingRecording() || IsPlaying() || m_runState == TasRunState::ReplayingMovie
        ? GetMovieInput() : GetCommandInput();
}

TasFrameInput TasManager::GetCurrentPlaybackInput() const {
    return m_hasScheduledInput ? m_scheduledInput : GetMovieInput();
}

TasFrameInput TasManager::GetLastRecordedInput() const {
    return m_movie.empty() ? TasFrameInput{} : m_movie.back();
}

unsigned int TasManager::GetCurrentFrame() const {
    return g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
}


bool TasManager::LoadPlaybackBaseSnapshot() {
    if (!HasBaseSnapshot() || !IsInTrainingMatch() || IsPlaybackRunning()) return false;
    ClearInputOverride();
    if (!m_snapshotOwner->load_snapshot_index(kTasPlaybackBaseSlot)) {
        SetError(L("Playback base-state load failed.").c_str());
        return false;
    }
    m_playhead = 0;
    m_lastScheduledFrame = GetCurrentFrame();
    return true;
}

void TasManager::AbortBaseLeadIn() {
    ClearInputOverride();
    m_snapshotSize = 0;
    m_playbackBaseReady = false;
    m_baseLeadInRemaining = 0;
    m_capturePlaybackBaseAfterIncrement = false;
    m_finalizeBasePairAfterIncrement = false;
    m_runState = TasRunState::Idle;
    g_gameVals.isFrameFrozen = false;
    g_gameVals.framesToReach = 0;
    SetError(L("Base-state save failed.").c_str());
}

void TasManager::FinalizeFrameAfterIncrement() {
    if (!m_active) return;
    if (m_capturePlaybackBaseAfterIncrement) {
        m_capturePlaybackBaseAfterIncrement = false;
        if (!m_snapshotOwner || !m_snapshotOwner->save_snapshot_index(kTasPlaybackBaseSlot) ||
            m_snapshotOwner->get_last_saved_snapshot_size() <= 0) {
            AbortBaseLeadIn();
            return;
        }
        m_playbackBaseFrame = GetCurrentFrame();
        m_playbackBaseReady = true;
        m_baseLeadInRemaining = kPresentationLeadInFrames;
        ScheduleNeutralFrame();
    }
    if (m_finalizeBasePairAfterIncrement) {
        m_finalizeBasePairAfterIncrement = false;
        if (!m_playbackBaseReady || GetCurrentFrame() - m_playbackBaseFrame != kPresentationLeadInFrames ||
            !m_snapshotOwner->save_snapshot_index(kTasBaseSlot)) {
            AbortBaseLeadIn();
            return;
        }
        m_snapshotSize = m_snapshotOwner->get_last_saved_snapshot_size();
        if (m_snapshotSize <= 0) {
            AbortBaseLeadIn();
            return;
        }
        m_baseFrame = GetCurrentFrame();
        m_playhead = 0;
        m_runTarget = 0;
        m_lastScheduledFrame = m_baseFrame;
        m_runState = TasRunState::PausedAtMovieFrame;
        g_gameVals.isFrameFrozen = true;
        g_gameVals.framesToReach = m_baseFrame;
        m_status = L("Base state saved.");
    }
    if (m_finalizePresentationLeadInAfterIncrement) {
        m_finalizePresentationLeadInAfterIncrement = false;
        if (m_runState != TasRunState::PresentationLeadIn) return;
        if (GetCurrentFrame() != m_baseFrame) {
            StopPlayback(false);
            SetError(L("Presentation lead-in did not reach the editor base frame.").c_str());
            return;
        }
        StartMovieFrames();
    }
    if (m_pendingKeyframeSlot >= 0) {
        const int slot = m_pendingKeyframeSlot;
        m_pendingKeyframeSlot = -1;
        if (m_snapshotOwner && static_cast<size_t>(slot) < m_keyframes.size() &&
            m_snapshotOwner->save_snapshot_index(kTasFirstKeyframeSlot + slot)) {
            m_keyframes[slot].movieFrame = m_pendingKeyframeFrame;
            m_keyframes[slot].valid = true;
            m_keyframes[slot].sectionCheckpoint = m_pendingKeyframeIsSection;
            m_nextKeyframeSlot = static_cast<size_t>(slot) + 1;
        }
    }
    if (m_finishMovieAfterIncrement) {
        m_finishMovieAfterIncrement = false;
        if (m_runState == TasRunState::PresentationLeadOut) {
            StopPlayback(true);
        } else if (m_finishMovieCompleted && m_presentationMode) {
            StartPresentationLeadOut();
        } else if (m_finishMovieCompleted) {
            StopPlayback(false);
            m_status = L("Preview finished and paused at the movie end.");
        } else {
            FinishMovieRun(false);
        }
    }
}
