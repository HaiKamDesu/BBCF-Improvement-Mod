#include "hooks_battle_input.h"
#include "HookManager.h"
#include "hooks_system_input.h"
#include "Core/logger.h"
#include "Core/RuntimePlatform.h"
#include "Core/interfaces.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Game/gamestates.h"

#include <array>
#include "Game/TrainingTools.h"

namespace
{
    constexpr uint16_t INPUT_BUTTON_A = 16;
    constexpr uint16_t INPUT_BUTTON_B = 32;
    constexpr uint16_t INPUT_BUTTON_C = 64;
    constexpr uint16_t INPUT_BUTTON_D = 128;
    constexpr uint16_t INPUT_BUTTON_TAUNT = 256;
    constexpr uint16_t INPUT_BUTTON_SPECIAL = 512;

    constexpr uint16_t INPUT_DIRECTION_NEUTRAL = 5;

    constexpr size_t MAX_BATTLE_PLAYERS = 2;

    struct OverrideState
    {
        bool active = false;
        uint16_t packedValue = INPUT_DIRECTION_NEUTRAL;
        uint32_t framesRemaining = 0; // 0 = infinite
        uint32_t lastConsumedFrame = 0;
        bool hasConsumedFrame = false;
    };
    std::array<OverrideState, MAX_BATTLE_PLAYERS> g_overrideState{};
    std::array<uint16_t, MAX_BATTLE_PLAYERS> g_lastObservedPacked{ INPUT_DIRECTION_NEUTRAL, INPUT_DIRECTION_NEUTRAL };
    std::array<uint16_t, MAX_BATTLE_PLAYERS> g_lastAppliedPacked{ INPUT_DIRECTION_NEUTRAL, INPUT_DIRECTION_NEUTRAL };

    struct BattleInputDiagnosticEntry
    {
        uint32_t rawSlot = UINT32_MAX;
        uintptr_t targetAddress = 0;
        uint16_t lastPacked = UINT16_MAX;
        uint32_t remaining = 32;
        bool initialized = false;
    };

    // Keep P1/P2 candidates separate by the actual writer slot and destination.
    std::array<BattleInputDiagnosticEntry, 8> g_battleInputDiagnostics{};
    std::array<uint16_t, MAX_BATTLE_PLAYERS> g_lastLoggedOverride{ UINT16_MAX, UINT16_MAX };
    uint32_t g_overrideLogBudget = 64;

    // LogBattleInputs: every change of the value the game stores, per writer slot.
    std::array<uint16_t, MAX_BATTLE_PLAYERS> g_lastLoggedBattleInput{ UINT16_MAX, UINT16_MAX };
    std::array<uint32_t, MAX_BATTLE_PLAYERS> g_battleInputTicks{};

    void LogBattleInputChange(size_t side, uint16_t packed)
    {
        ++g_battleInputTicks[side];
        if (packed == g_lastLoggedBattleInput[side])
            return;
        g_lastLoggedBattleInput[side] = packed;
        char buttons[8] = {};
        int n = 0;
        if (packed & INPUT_BUTTON_A) buttons[n++] = 'A';
        if (packed & INPUT_BUTTON_B) buttons[n++] = 'B';
        if (packed & INPUT_BUTTON_C) buttons[n++] = 'C';
        if (packed & INPUT_BUTTON_D) buttons[n++] = 'D';
        if (packed & INPUT_BUTTON_TAUNT) buttons[n++] = 'P';
        if (packed & INPUT_BUTTON_SPECIAL) buttons[n++] = 'S';
        const int mode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;
        LOG(1, "[BattleInput] P%u %u%s tick %u mode %d (%s)\n", (unsigned)side + 1, (unsigned)(packed & 0xF), buttons,
            g_battleInputTicks[side], mode, Settings::settingsIni.newControllerSystem ? "mod input" : "game input");
    }

    uint16_t BuildDirectionFromState(const InputState& state)
    {
        const bool up = state.up && !state.down;
        const bool down = state.down && !state.up;
        const bool left = state.left && !state.right;
        const bool right = state.right && !state.left;

        if (up && left) { return 7; }
        if (up && right) { return 9; }
        if (down && left) { return 1; }
        if (down && right) { return 3; }
        if (up) { return 8; }
        if (down) { return 2; }
        if (left) { return 4; }
        if (right) { return 6; }
        return INPUT_DIRECTION_NEUTRAL;
    }

    // Input delay ------------------------------------------------------------------
    // Holds the local player's inputs back by a few frames so offline play can be practised
    // at the delay a net match runs at. BBCF's netcode adds a hardcoded 2 frames of input
    // delay whatever the ping (ggpo_set_frame_delay(2) from 0x4E598C - see
    // docs/Research/OnlineSimulationTrainingFeasibility.md), so this is the part of "online
    // feel" that can be reproduced offline honestly. Rollback depth and timesync hitches
    // are the rest of it, and neither is simulated here.
    //
    // Two scopes (Settings: TrainingInputDelay frames, InputDelayAllOfflineModes):
    //  - training only, while the Training page's master switch is on (the 8.x/9.0 behaviour);
    //  - every offline battle mode (InputDelayAllOfflineModes), switch or not. See
    //    IsOfflineDelayMode for the list.
    //
    // Online can never be reached. This hook sits inside BattleInputWrite (0x00559FE0), the
    // OFFLINE writer; online battles (ranked, player rooms, spectating) write their input
    // words through BattleInputWrite_Alt (0x0055A3E0, called from Online_BattleFrame), which is
    // not hooked (docs/Decompilation/Controllers.md). On top of that the mode list below leaves
    // out Online (15) and Replay theater (11), whose recorded words do pass through this writer.
    //
    // Only the human sides are delayed: the training dummy, the CPU, and a Ghost Bot (a CPU
    // side in versus whose input the bot overrides AFTER this stage) are never held back, so a
    // recorded playback is never captured through the delay and then replayed through it again.
    constexpr size_t MAX_INPUT_DELAY_FRAMES = 10;

    struct InputDelayLine
    {
        // One slot more than the delay itself: this frame's input is queued before the
        // one that has finished waiting is taken out.
        uint16_t queued[MAX_INPUT_DELAY_FRAMES + 1] = {};
        size_t count = 0;
    };
    std::array<InputDelayLine, MAX_BATTLE_PLAYERS> g_inputDelay{};

    // What the writer pass in progress delays, decided when it reaches side 0. BattleInputWrite
    // is called once per battle logic tick (its only caller is Battle_FrameTick 0x0056B1F0) and
    // walks side 0 then side 1, and every path through it ends at the hooked call, so one pass is
    // one game frame for the delay line. Counting passes, rather than keying on
    // g_gameVals.pFrameCount, matters outside training: that counter is Izanami's time-stop
    // effect timer and sits at 0 after her time stop until the next reset (memory note
    // reference_pframecount_is_timestop_timer), which would freeze a line keyed on it.
    struct InputDelayPass
    {
        size_t depth = 0;          // frames, 0 = off this pass
        uint32_t sideMask = 0;     // bit 0 = P1, bit 1 = P2
    };
    InputDelayPass g_delayPass{};
    uint32_t g_delayLastTrainingFrame = 0;
    int g_delayLastTrainingPhase = -1;
    ULONGLONG g_delayResetPressMs = 0;
    bool g_delayHasTrainingFrame = false;

    // Last logged scope, so the log says when the delay starts or stops applying.
    int g_delayLoggedMode = -1;
    size_t g_delayLoggedDepth = 0;
    uint32_t g_delayLoggedMask = 0;

    // The offline battle modes the "every offline mode" scope covers (engine+0x108, see
    // docs/Decompilation/Scenes.md "Game modes"). 1 is every ladder: Arcade, Score Attack and
    // Speed Star. Left out: Tutorial (7) and Challenge (8), whose lessons and demos are scripted
    // through this same writer; Replay theater (11); the attract demo (12); Online (15);
    // the unmapped 3 and 0x11.
    bool IsOfflineDelayMode(int mode)
    {
        switch (mode)
        {
        case GameMode_Arcade:     // also Score Attack and Speed Star
        case GameMode_Story:
        case GameMode_Versus:     // two players, versus the CPU, Ghost Bots
        case GameMode_Training:
        case GameMode_Abyss:
            return true;
        default:
            return false;
        }
    }

    // The side the local player controls (engine+0x1688, FUN_0047E9C0).
    uint32_t LocalSideMask(const char* engine)
    {
        return *reinterpret_cast<const int32_t*>(engine + 0x1688) != 0 ? 2u : 1u;
    }

    // Which sides a person plays. Training: the local side (the other one is the dummy,
    // whatever drives it). Elsewhere: the player blocks' human flags (Engine_IsSideHuman
    // 0x0047DF90: engine + 0x118 + side*0x710 == 1), so a CPU side - and a Ghost Bot, which
    // only ever changes the slot's flag at +0x1648 - is left alone, and offline versus between
    // two people delays both. No flagged side at all falls back to the local side.
    uint32_t HumanSideMask(int mode)
    {
        const char* engine = GetBbcfBaseAdress() + ADDR_EngineSingleton;
        if (mode == GameMode_Training)
        {
            return LocalSideMask(engine);
        }
        uint32_t mask = 0;
        for (uint32_t side = 0; side < MAX_BATTLE_PLAYERS; ++side)
        {
            if (*reinterpret_cast<const int32_t*>(engine + 0x118 + side * 0x710) == 1)
            {
                mask |= 1u << side;
            }
        }
        return mask != 0 ? mask : LocalSideMask(engine);
    }

    void BeginInputDelayPass()
    {
        g_delayPass = InputDelayPass{};
        const int mode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;

        int configured = Settings::settingsIni.trainingInputDelay;
        if (configured < 0) { configured = 0; }
        if (configured > static_cast<int>(MAX_INPUT_DELAY_FRAMES)) { configured = static_cast<int>(MAX_INPUT_DELAY_FRAMES); }

        // Training with the Training page's master switch on (TrainingTools.h), or any offline
        // battle mode when the delay is set to apply everywhere.
        const bool inScope =
            configured > 0 &&
            ((mode == GameMode_Training && TrainingTools::Enabled()) ||
             (Settings::settingsIni.inputDelayAllOfflineModes && IsOfflineDelayMode(mode)));

        const size_t depth = inScope ? static_cast<size_t>(configured) : 0;
        const uint32_t mask = inScope ? HumanSideMask(mode) : 0;

        if (depth != g_delayLoggedDepth || mask != g_delayLoggedMask || (depth > 0 && mode != g_delayLoggedMode))
        {
            if (depth > 0)
            {
                LOG(1, "[InputDelay] holding inputs back %u f on%s%s in game mode %d (%s)\n",
                    static_cast<unsigned int>(depth),
                    (mask & 1u) ? " P1" : "", (mask & 2u) ? " P2" : "", mode,
                    Settings::settingsIni.inputDelayAllOfflineModes ? "every offline mode" : "training tools");
            }
            else
            {
                LOG(1, "[InputDelay] not applied in game mode %d\n", mode);
            }
            g_delayLoggedMode = mode;
            g_delayLoggedDepth = depth;
            g_delayLoggedMask = mask;
        }

        // Frozen with the freeze-frame hotkey, the player is holding a button and stepping
        // the game forward one frame at a time. A delay line makes that unusable: the press
        // that should come out on the very next stepped frame instead sits in the queue for
        // as many steps as the delay is deep, and steps are hand-driven, so it reads as the
        // input having been eaten. The delay is there to reproduce online timing, and there
        // is no online timing to reproduce while the game is not running.
        const bool bypassWhileFrozen =
            Settings::settingsIni.trainingInputDelayIgnoreWhenFrozen && g_gameVals.isFrameFrozen;

        if (depth == 0 || bypassWhileFrozen)
        {
            for (auto& line : g_inputDelay) { line = InputDelayLine{}; }
            g_delayHasTrainingFrame = false;
            return;
        }

        // Training only: a frame counter that jumped means a save state was loaded or the
        // positions were reset. Whatever is in flight belongs to the timeline that was abandoned,
        // so it is dropped instead of being replayed into the new one. A counter that did not
        // move is not a jump (see InputDelayPass on why it can stand still).
        //
        // The counter is Izanami's time-stop effect timer, phase one int before it (the phases
        // are listed in ScrWindow::TickTrainingResetSwap). Each phase change of her time stop
        // (start 2, fade 4, faded 1, and an early stop straight back to 5 from 2/3) zeroes it in
        // the middle of the round; those are not new timelines, and clearing there ate the
        // inputs held into and out of her time stop. A reset lands in 5 at 0 too, so a drop into
        // 5 from an active time stop counts as one only with the reset button pressed lately.
        if (mode == GameMode_Training && g_gameVals.pFrameCount)
        {
            const uint32_t frame = *g_gameVals.pFrameCount;
            const int phase = reinterpret_cast<const int*>(g_gameVals.pFrameCount)[-1];
            if (PollTrainingResetPressed())
            {
                g_delayResetPressMs = GetTickCount64();
            }
            if (g_delayHasTrainingFrame && frame != g_delayLastTrainingFrame && frame != g_delayLastTrainingFrame + 1)
            {
                const bool activeBefore = g_delayLastTrainingPhase == 2 || g_delayLastTrainingPhase == 3;
                const bool resetPressed = g_delayResetPressMs != 0 && GetTickCount64() - g_delayResetPressMs <= 3000;
                const bool timeStopStep = frame <= 1 && phase != g_delayLastTrainingPhase &&
                    (phase != 5 || (activeBefore && !resetPressed));
                if (timeStopStep)
                {
                    LOG(2, "[InputDelay] counter %u -> %u is the time-stop effect (phase %d -> %d); line kept\n",
                        g_delayLastTrainingFrame, frame, g_delayLastTrainingPhase, phase);
                }
                else
                {
                    LOG(2, "[InputDelay] counter %u -> %u (phase %d -> %d): reset or save state; line cleared\n",
                        g_delayLastTrainingFrame, frame, g_delayLastTrainingPhase, phase);
                    for (auto& line : g_inputDelay) { line.count = 0; }
                    g_delayResetPressMs = 0;
                }
            }
            g_delayLastTrainingFrame = frame;
            g_delayLastTrainingPhase = phase;
            g_delayHasTrainingFrame = true;
        }
        else
        {
            g_delayHasTrainingFrame = false;
        }

        g_delayPass.depth = depth;
        g_delayPass.sideMask = mask;
    }

    uint16_t ApplyInputDelay(size_t player, uint16_t packedInput)
    {
        if (player == 0)
        {
            BeginInputDelayPass();
        }

        InputDelayLine& line = g_inputDelay[player];
        if (g_delayPass.depth == 0 || (g_delayPass.sideMask & (1u << player)) == 0)
        {
            line = InputDelayLine{};
            return packedInput;
        }

        const size_t depth = g_delayPass.depth;

        // Turning the delay down mid-session leaves more in flight than the new depth
        // wants; the oldest go, so the change takes effect now rather than after a
        // backlog of stale inputs has drained.
        while (line.count > depth)
        {
            for (size_t i = 1; i < line.count; ++i)
            {
                line.queued[i - 1] = line.queued[i];
            }
            --line.count;
        }

        line.queued[line.count++] = packedInput;

        uint16_t output = INPUT_DIRECTION_NEUTRAL;
        if (line.count > depth)
        {
            output = line.queued[0];
            for (size_t i = 1; i < line.count; ++i)
            {
                line.queued[i - 1] = line.queued[i];
            }
            --line.count;
        }
        return output;
    }

    uint16_t __cdecl ProcessBattleInput(
        uint16_t packedInput,
        uint32_t playerIndex,
        uintptr_t targetAddress,
        uint16_t previousValue)
    {
        // This normalization remains for the existing override API only. Diagnostics
        // retain the raw writer slot and destination so P2 can be identified directly.
        const size_t normalizedPlayer = playerIndex == 0 ? 0 : 1;

        g_lastObservedPacked[normalizedPlayer] = packedInput;
        if (g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training)
        {
            BattleInputDiagnosticEntry* diagnostic = nullptr;
            for (auto& entry : g_battleInputDiagnostics)
            {
                if (entry.initialized &&
                    entry.rawSlot == playerIndex &&
                    entry.targetAddress == targetAddress)
                {
                    diagnostic = &entry;
                    break;
                }
            }

            if (!diagnostic)
            {
                for (auto& entry : g_battleInputDiagnostics)
                {
                    if (!entry.initialized)
                    {
                        entry.initialized = true;
                        entry.rawSlot = playerIndex;
                        entry.targetAddress = targetAddress;
                        diagnostic = &entry;
                        break;
                    }
                }
            }

            if (diagnostic &&
                diagnostic->remaining > 0 &&
                packedInput != diagnostic->lastPacked)
            {
                --diagnostic->remaining;
                diagnostic->lastPacked = packedInput;
                LOG(1,
                    "[TAS][BattleInputProbe] raw_slot=%u target=0x%08X previous=%u observed=%u frame=%u remaining=%u\n",
                    playerIndex,
                    static_cast<unsigned int>(targetAddress),
                    previousValue,
                    packedInput,
                    g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0,
                    diagnostic->remaining);
            }
        }

        // The delay runs before the override so an injected input (TAS, dummy playback)
        // still lands on the frame it was scheduled for: what is being delayed is the
        // human holding the pad, not the tooling standing in for one.
        packedInput = ApplyInputDelay(normalizedPlayer, packedInput);

        OverrideState& overrideState = g_overrideState[normalizedPlayer];
        if (overrideState.active)
        {
            // A finite override lasts for complete game frames. The same input
            // can be written more than once during one frame.
            const uint32_t currentFrame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
            if (overrideState.framesRemaining > 0 &&
                overrideState.hasConsumedFrame &&
                overrideState.lastConsumedFrame != currentFrame)
            {
                --overrideState.framesRemaining;
                if (overrideState.framesRemaining == 0)
                {
                    overrideState.active = false;
                }
            }

            if (overrideState.active)
            {
                const uint16_t originalInput = packedInput;
                packedInput = overrideState.packedValue;
                overrideState.lastConsumedFrame = currentFrame;
                overrideState.hasConsumedFrame = true;
                if (g_overrideLogBudget > 0 &&
                    g_lastLoggedOverride[normalizedPlayer] != packedInput)
                {
                    --g_overrideLogBudget;
                    g_lastLoggedOverride[normalizedPlayer] = packedInput;
                    LOG(1,
                        "[TAS][BattleOverride] raw_slot=%u target=0x%08X original=%u applied=%u frame=%u remaining=%u\n",
                        playerIndex,
                        static_cast<unsigned int>(targetAddress),
                        originalInput,
                        packedInput,
                        currentFrame,
                        overrideState.framesRemaining);
                }
            }
        }

        g_lastAppliedPacked[normalizedPlayer] = packedInput;
        if (Settings::settingsIni.logBattleInputs)
            LogBattleInputChange(normalizedPlayer, packedInput);
        return packedInput;
    }

    DWORD battleInputWrite_JmpBack = 0;

    // Absolute target of the call instruction the hook replaces, resolved from its
    // rel32 before the site is patched. The hook has to perform that call itself.
    DWORD battleInputOriginalCall = 0;
}

uint16_t InputState::ToPackedValue() const
{
    uint16_t packed = BuildDirectionFromState(*this);

    if (A) { packed += INPUT_BUTTON_A; }
    if (B) { packed += INPUT_BUTTON_B; }
    if (C) { packed += INPUT_BUTTON_C; }
    if (D) { packed += INPUT_BUTTON_D; }
    if (taunt) { packed += INPUT_BUTTON_TAUNT; }
    if (special) { packed += INPUT_BUTTON_SPECIAL; }

    return packed;
}

InputState InputState::FromPackedValue(uint16_t packed)
{
    InputState state{};

    switch (packed & 0xF)
    {
    case 1:
        state.down = true;
        state.left = true;
        break;
    case 2:
        state.down = true;
        break;
    case 3:
        state.down = true;
        state.right = true;
        break;
    case 4:
        state.left = true;
        break;
    case 5:
        break;
    case 6:
        state.right = true;
        break;
    case 7:
        state.up = true;
        state.left = true;
        break;
    case 8:
        state.up = true;
        break;
    case 9:
        state.up = true;
        state.right = true;
        break;
    default:
        break;
    }

    state.A = (packed & INPUT_BUTTON_A) != 0;
    state.B = (packed & INPUT_BUTTON_B) != 0;
    state.C = (packed & INPUT_BUTTON_C) != 0;
    state.D = (packed & INPUT_BUTTON_D) != 0;
    state.taunt = (packed & INPUT_BUTTON_TAUNT) != 0;
    state.special = (packed & INPUT_BUTTON_SPECIAL) != 0;

    return state;
}

void OverrideBattleInput(uint32_t playerIndex, const InputState& state, uint32_t framesToHold)
{
    OverrideBattleInputPacked(playerIndex, state.ToPackedValue(), framesToHold);
}

void OverrideBattleInputPacked(uint32_t playerIndex, uint16_t packedValue, uint32_t framesToHold)
{
    if (playerIndex >= MAX_BATTLE_PLAYERS)
    {
        return;
    }

    OverrideState& overrideState = g_overrideState[playerIndex];
    overrideState.active = true;
    overrideState.packedValue = packedValue;
    overrideState.framesRemaining = framesToHold;
    overrideState.lastConsumedFrame = 0;
    overrideState.hasConsumedFrame = false;
}

void ClearBattleInputOverride(uint32_t playerIndex)
{
    if (playerIndex >= MAX_BATTLE_PLAYERS)
    {
        return;
    }

    OverrideState& overrideState = g_overrideState[playerIndex];
    overrideState.active = false;
    overrideState.framesRemaining = 0;
    overrideState.lastConsumedFrame = 0;
    overrideState.hasConsumedFrame = false;
    overrideState.packedValue = INPUT_DIRECTION_NEUTRAL;
}

bool IsBattleInputOverrideActive(uint32_t playerIndex)
{
    if (playerIndex >= MAX_BATTLE_PLAYERS)
    {
        return false;
    }

    return g_overrideState[playerIndex].active;
}

InputState GetLastObservedBattleInput(uint32_t playerIndex)
{
    if (playerIndex >= MAX_BATTLE_PLAYERS)
    {
        return InputState{};
    }

    return InputState::FromPackedValue(g_lastObservedPacked[playerIndex]);
}

InputState GetLastAppliedBattleInput(uint32_t playerIndex)
{
    if (playerIndex >= MAX_BATTLE_PLAYERS)
    {
        return InputState{};
    }

    return InputState::FromPackedValue(g_lastAppliedPacked[playerIndex]);
}

int GetBattleInputDelayFrames()
{
    return static_cast<int>(g_delayPass.depth);
}

uint16_t GetLastObservedBattleInputPacked(uint32_t playerIndex)
{
    return playerIndex < MAX_BATTLE_PLAYERS ? g_lastObservedPacked[playerIndex] : INPUT_DIRECTION_NEUTRAL;
}

uint16_t GetLastAppliedBattleInputPacked(uint32_t playerIndex)
{
    return playerIndex < MAX_BATTLE_PLAYERS ? g_lastAppliedPacked[playerIndex] : INPUT_DIRECTION_NEUTRAL;
}

void __declspec(naked) BattleInputWrite_Hook()
{
    __asm {
        // Site: 0x0055A338, the thiscall at the common tail of the two-player input
        // loop. Both write paths have converged here, ESI points at the player's
        // input object (stride 0x1C) with the finished packed word at offset 0, ECX
        // has already been loaded with it and EBX is the player index.
        //
        // Do NOT move this back to 0x0055A333: eleven branches in the loop jump to
        // 0x0055A336, which is three bytes inside a 5-byte JMP placed at 0x0055A333.
        // Those paths land mid-instruction and the process dies on a CRT abort.
        pushad
        movzx eax, word ptr[esi]
        push eax // previousValue
        push esi // targetAddress
        push ebx // playerIndex
        push eax // packedInput
        call ProcessBattleInput
        add esp, 16
        mov word ptr[esi], ax
        popad

        // ORIGINAL instruction: call <consume input object> (thiscall, ECX = ESI).
        call dword ptr[battleInputOriginalCall]

        jmp battleInputWrite_JmpBack
    }
}

bool Hook_BattleInput()
{
    if (!IsControllerHooksRuntimeAllowed()) {
        LOG(1, "Hook_BattleInput skipped by runtime controller gate\n");
        return false;
    }

    // The 5 bytes we take over are the call at the tail of the two-player input loop
    // (static 0x0055A338). Resolve the site first without patching it, so the call's
    // rel32 can be read while it is still the original instruction.
    const DWORD siteAddress = HookManager::RegisterHook(
        "BattleInputWriteSite",
        "\xE8\x00\x00\x00\x00\x8B\x45\xF0\x81\x45\xF4\x78\x49\x02\x00\x83\xC0\x04\x43\x83\xC6\x1C",
        "x????xxxxxxxxxxxxxxxxx",
        5);

    if (siteAddress == 0)
    {
        LOG(0, "FAILED TO LOCATE BattleInputWrite HOOK SITE\n");
        return false;
    }

    const int32_t callDisplacement = *reinterpret_cast<const int32_t*>(siteAddress + 1);
    battleInputOriginalCall = static_cast<DWORD>(siteAddress + 5 + callDisplacement);
    LOG(1, "BattleInputWrite site 0x%08X, original call target 0x%08X\n",
        siteAddress, battleInputOriginalCall);

    battleInputWrite_JmpBack = HookManager::SetHook(
        "BattleInputWrite",
        siteAddress,
        5,
        &BattleInputWrite_Hook
    );

    if (battleInputWrite_JmpBack == 0)
    {
        battleInputOriginalCall = 0;
        LOG(0, "FAILED TO INSTALL BattleInputWrite HOOK\n");
        return false;
    }

    LOG(1, "BattleInputWrite hook installed OK\n");
    return true;
}

bool IsBattleInputHookInstalled()
{
    return battleInputWrite_JmpBack != 0;
}
