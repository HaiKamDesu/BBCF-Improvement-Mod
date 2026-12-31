#include "UnlimitedPlaybackManager.h"
#include "Game/TrainingSide.h"
#include "Hooks/hooks_battle_input.h"

#include "Game/Playbacks/ActionDelay.h"
#include "Game/Playbacks/DummyActionManager.h"
#include "Game/Scr/ScrStateNames.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Game/CharData.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Core/HotkeyManager.h"
#include "Game/gamestates.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <random>
#include <sstream>
#include <deque>
#ifdef BBCF_DEV_TOOLS
#include "Network/TestLink.h"
#include "Game/GhidraDefs.h"
#endif

namespace {
const char* kDefaultProfileName = "default.upl";
const char* kProfileFormatVersionKey = "format_version";
const char* kProfileFormatKindKey = "format_kind";
const char* kProfileFormatKindValue = "unlimited_profile";
const char* kEmbeddedEntryDataKey = "entry_data";
const char kPlaybackHeaderMagic[4] = { 'U', 'P', 'B', '2' };
constexpr int kDedicatedRuntimePlaybackSlot = 4;

std::string FormatLocalized(const char* key, ...) {
    const char* format = L(key).c_str();
    va_list args;
    va_start(args, key);
    const int required = std::vsnprintf(nullptr, 0, format, args);
    va_end(args);

    if (required <= 0) {
        return std::string(format);
    }

    std::string out;
    out.resize(static_cast<size_t>(required) + 1);
    va_start(args, key);
    std::vsnprintf(&out[0], out.size(), format, args);
    va_end(args);
    out.resize(static_cast<size_t>(required));
    return out;
}

bool IsLoopCompletionIdleAction(const std::string& currentAction) {
    static const std::array<const char*, 17> idleActions = {
        "_NEUTRAL",
        "CmnActStand",
        "CmnActStandTurn",
        "CmnActStand2Crouch",
        "CmnActCrouch",
        "CmnActCrouchTurn",
        "CmnActCrouch2Stand",
        "CmnActFWalk",
        "CmnActBWalk",
        "CmnActFDashStop",
        "CmnActBDashStop",
        "CmnActJumpPre",
        "CmnActJumpUpper",
        "CmnActJumpDown",
        "CmnActJumpUpperEnd",
        "CmnActJumpLanding",
        "CmnActLandingStiffEnd",
    };

    return std::find(idleActions.begin(), idleActions.end(), currentAction) != idleActions.end();
}

constexpr int kLoopCompletionMinimumPostInputFrames = 45;
constexpr int kLoopCompletionIdleStableFrames = 12;
constexpr int kLoopCompletionNoActionFallbackFrames = 90;
constexpr int kLoopNativeResetSettleFrames = 45;
// How many observed logic ticks the forced direction+reset combo is held before release.
// Kept minimal (just enough for the game's input poll to register the press) so the held
// direction cannot walk the character off the reset position; the reset itself is also
// detected via the frame-counter rollback and releases the combo immediately.
constexpr int kLoopNativeResetHoldTicks = 2;
constexpr char kLoopPositionSetupToastKey[] = "loop_position_setup";

bool PathExists(const std::string& path) {
    const DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES;
}

bool IsAbsolutePath(const std::string& path) {
    if (path.size() >= 2 && path[1] == ':') {
        return true;
    }
    if (!path.empty() && (path[0] == '\\' || path[0] == '/')) {
        return true;
    }
    return false;
}

std::string JoinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const char tail = a.back();
    if (tail == '/' || tail == '\\') {
        return a + b;
    }
    return a + "/" + b;
}

void EnsureDirectoryRecursive(const std::string& dir) {
    if (dir.empty() || PathExists(dir)) {
        return;
    }

    std::string current;
    current.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        const char ch = dir[i];
        current.push_back(ch);
        if (ch == '/' || ch == '\\') {
            if (!current.empty() && !PathExists(current)) {
                CreateDirectoryA(current.c_str(), nullptr);
            }
        }
    }
    if (!PathExists(current)) {
        CreateDirectoryA(current.c_str(), nullptr);
    }
}

std::string Trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.rfind(prefix, 0) == 0;
}

std::vector<std::string> Split(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, delim)) {
        out.push_back(item);
    }
    return out;
}

char HexDigit(unsigned char value) {
    return value < 10 ? static_cast<char>('0' + value) : static_cast<char>('A' + (value - 10));
}

bool TryParseHexNibble(char c, unsigned char* outValue) {
    if (!outValue) {
        return false;
    }
    if (c >= '0' && c <= '9') {
        *outValue = static_cast<unsigned char>(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        *outValue = static_cast<unsigned char>(10 + (c - 'a'));
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        *outValue = static_cast<unsigned char>(10 + (c - 'A'));
        return true;
    }
    return false;
}

std::string EncodeHex(const std::vector<char>& data) {
    std::string out;
    out.resize(data.size() * 2);
    for (size_t i = 0; i < data.size(); ++i) {
        const unsigned char value = static_cast<unsigned char>(data[i]);
        out[(i * 2) + 0] = HexDigit(static_cast<unsigned char>((value >> 4) & 0xF));
        out[(i * 2) + 1] = HexDigit(static_cast<unsigned char>(value & 0xF));
    }
    return out;
}

uint32_t ComputePlaybackDigest(const std::vector<char>& data) {
    uint32_t hash = 2166136261u;
    for (unsigned char byte : data) {
        hash ^= byte;
        hash *= 16777619u;
    }
    return hash;
}

std::string PreviewPlaybackBytes(const std::vector<char>& data, size_t maxBytes) {
    const size_t count = (std::min)(data.size(), maxBytes);
    std::vector<char> preview(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(count));
    return EncodeHex(preview);
}

std::vector<char> CompactPlaybackBytes(const std::vector<char>& rawBytes) {
    std::vector<char> compact;
    compact.reserve(rawBytes.size() / 2);
    for (size_t i = 0; (i + 1) < rawBytes.size(); i += 2) {
        compact.push_back(rawBytes[i]);
    }
    return compact;
}

std::vector<char> ExpandPlaybackBytes(const std::vector<char>& compactBytes) {
    std::vector<char> raw;
    raw.reserve(compactBytes.size() * 2);
    for (char input : compactBytes) {
        raw.push_back(input);
        raw.push_back(0);
    }
    return raw;
}

bool DecodeHex(const std::string& text, std::vector<char>* outData) {
    if (!outData || (text.size() % 2) != 0) {
        return false;
    }
    outData->clear();
    outData->reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        unsigned char hi = 0;
        unsigned char lo = 0;
        if (!TryParseHexNibble(text[i], &hi) || !TryParseHexNibble(text[i + 1], &lo)) {
            outData->clear();
            return false;
        }
        outData->push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

bool ParsePlaybackBytes(
    const std::vector<char>& data,
    UnlimitedPlaybackManager::CachedPlayback* out,
    bool forceLoadIncompatible,
    std::string* outFailureReason) {
    if (!out) {
        if (outFailureReason) {
            *outFailureReason = L("Invalid playback destination.");
        }
        return false;
    }
    if (data.size() <= 1) {
        if (outFailureReason) {
            *outFailureReason = L("Playback payload was too small.");
        }
        return false;
    }

    const bool hasHeader =
        data.size() >= 8 &&
        data[0] == kPlaybackHeaderMagic[0] &&
        data[1] == kPlaybackHeaderMagic[1] &&
        data[2] == kPlaybackHeaderMagic[2] &&
        data[3] == kPlaybackHeaderMagic[3];

    if (hasHeader) {
        CompatibilityManager::FileVersion detected = {
            static_cast<unsigned char>(data[4]),
            static_cast<unsigned char>(data[5]),
        };
        const auto compatibility = CompatibilityManager::EvaluatePlayback(detected, true);
        if (compatibility.action == CompatibilityManager::Action_Reject) {
            if (outFailureReason) {
                *outFailureReason = FormatLocalized(
                    "Playback rejected: file v%s, code v%s.",
                    CompatibilityManager::ToString(compatibility.detected).c_str(),
                    CompatibilityManager::ToString(compatibility.current).c_str());
            }
            return false;
        }
        if (compatibility.action == CompatibilityManager::Action_Confirm && !forceLoadIncompatible) {
            if (outFailureReason) {
                *outFailureReason = FormatLocalized(
                    "Playback rejected (newer format): file v%s, code v%s.",
                    CompatibilityManager::ToString(compatibility.detected).c_str(),
                    CompatibilityManager::ToString(compatibility.current).c_str());
            }
            return false;
        }
        const unsigned char flags = static_cast<unsigned char>(data[6]);
        out->facingLeft = (flags & 0x1) != 0;
        out->frames.assign(data.begin() + 8, data.end());
    } else {
        // No header: the plain .playback format that Export Playback, the replay capture
        // and the old slot saves all write - one facing byte, then one input byte per frame.
        // The library holds the slot's raw two bytes per frame, so each input gets the zero
        // aux byte PlaybackSlot::load_into_slot gives it.
        out->facingLeft = data[0] != 0;
        out->frames.clear();
        out->frames.reserve((data.size() - 1) * 2);
        for (size_t i = 1; i < data.size(); ++i) {
            out->frames.push_back(data[i]);
            out->frames.push_back(0);
        }
    }

    if (out->frames.size() > static_cast<size_t>(UnlimitedPlaybackManager::kMaxFramesPerPlayback) * 2) {
        out->frames.resize(static_cast<size_t>(UnlimitedPlaybackManager::kMaxFramesPerPlayback) * 2);
    }
    out->loaded = true;
    return true;
}

std::vector<char> SerializePlaybackBytes(bool facingLeft, const std::vector<char>& frames) {
    std::vector<char> data;
    const size_t maxWrite = (std::min)(frames.size(), static_cast<size_t>(UnlimitedPlaybackManager::kMaxFramesPerPlayback) * 2);
    data.reserve(8 + maxWrite);
    data.push_back(kPlaybackHeaderMagic[0]);
    data.push_back(kPlaybackHeaderMagic[1]);
    data.push_back(kPlaybackHeaderMagic[2]);
    data.push_back(kPlaybackHeaderMagic[3]);
    const CompatibilityManager::FileVersion version = CompatibilityManager::CurrentPlaybackVersion();
    data.push_back(static_cast<char>(version.major));
    data.push_back(static_cast<char>(version.minor));
    data.push_back(static_cast<char>(facingLeft ? 0x1 : 0x0));
    data.push_back(static_cast<char>(0));
    data.insert(data.end(), frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(maxWrite));
    return data;
}

bool ReadProfileFormatVersion(
    const std::string& path,
    CompatibilityManager::FileVersion* outVersion,
    bool* outHasExplicitVersion) {
    if (!outVersion || !outHasExplicitVersion) {
        return false;
    }
    *outVersion = { 1, 0 };
    *outHasExplicitVersion = false;

    std::ifstream in(path, std::ios::binary);
    if (!in.good()) {
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto pos = line.find('=');
        if (pos == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, pos));
        const std::string value = Trim(line.substr(pos + 1));
        if (key == kProfileFormatVersionKey) {
            CompatibilityManager::FileVersion parsed;
            if (CompatibilityManager::ParseVersion(value, &parsed)) {
                *outVersion = parsed;
                *outHasExplicitVersion = true;
                return true;
            }
        }
    }
    return false;
}

bool ReadPlaybackFormatVersion(
    const std::string& path,
    CompatibilityManager::FileVersion* outVersion,
    bool* outHasHeader) {
    if (!outVersion || !outHasHeader) {
        return false;
    }
    *outVersion = { 1, 0 };
    *outHasHeader = false;

    std::ifstream file(path, std::ios::binary);
    if (!file.good()) {
        return false;
    }

    char header[8] = {};
    file.read(header, 8);
    const std::streamsize readSize = file.gcount();
    if (readSize < 1) {
        return false;
    }

    if (readSize >= 8 &&
        header[0] == kPlaybackHeaderMagic[0] &&
        header[1] == kPlaybackHeaderMagic[1] &&
        header[2] == kPlaybackHeaderMagic[2] &&
        header[3] == kPlaybackHeaderMagic[3]) {
        *outHasHeader = true;
        outVersion->major = static_cast<unsigned char>(header[4]);
        outVersion->minor = static_cast<unsigned char>(header[5]);
    }

    return true;
}

std::string TriggerKeyName(UnlimitedPlaybackManager::TriggerType t) {
    switch (t) {
    case UnlimitedPlaybackManager::Trigger_Wakeup: return "wakeup";
    case UnlimitedPlaybackManager::Trigger_Gap: return "gap";
    case UnlimitedPlaybackManager::Trigger_OnBlock: return "onblock";
    case UnlimitedPlaybackManager::Trigger_OnHit: return "onhit";
    case UnlimitedPlaybackManager::Trigger_ThrowTech: return "throwtech";
    case UnlimitedPlaybackManager::Trigger_KeyPress: return "keypress";
    case UnlimitedPlaybackManager::Trigger_OnLoop: return "onloop";
    // "onhit" stays the key of the hitstun trigger it has always saved, so existing labs
    // load unchanged.
    case UnlimitedPlaybackManager::Trigger_OnHitRecovery: return "onhitrecovery";
    default: return "unknown";
    }
}

const char* TriggerDisplayName(UnlimitedPlaybackManager::TriggerType t) {
    switch (t) {
    case UnlimitedPlaybackManager::Trigger_Wakeup: return L("Wakeup").c_str();
    case UnlimitedPlaybackManager::Trigger_Gap: return L("Gap").c_str();
    case UnlimitedPlaybackManager::Trigger_OnBlock: return L("On Block").c_str();
    case UnlimitedPlaybackManager::Trigger_OnHit: return L("On Hitstun").c_str();
    case UnlimitedPlaybackManager::Trigger_ThrowTech: return L("Throw Tech").c_str();
    case UnlimitedPlaybackManager::Trigger_KeyPress: return L("Key Press").c_str();
    case UnlimitedPlaybackManager::Trigger_OnLoop: return L("On loop").c_str();
    case UnlimitedPlaybackManager::Trigger_OnHitRecovery: return L("On Hit").c_str();
    default: return L("Unknown").c_str();
    }
}

UnlimitedPlaybackManager::TriggerType ParseTriggerKey(const std::string& s, bool* ok) {
    *ok = true;
    if (s == "wakeup") return UnlimitedPlaybackManager::Trigger_Wakeup;
    if (s == "gap") return UnlimitedPlaybackManager::Trigger_Gap;
    if (s == "onblock") return UnlimitedPlaybackManager::Trigger_OnBlock;
    if (s == "onhit") return UnlimitedPlaybackManager::Trigger_OnHit;
    if (s == "throwtech") return UnlimitedPlaybackManager::Trigger_ThrowTech;
    if (s == "keypress") return UnlimitedPlaybackManager::Trigger_KeyPress;
    if (s == "onloop") return UnlimitedPlaybackManager::Trigger_OnLoop;
    if (s == "onhitrecovery") return UnlimitedPlaybackManager::Trigger_OnHitRecovery;
    *ok = false;
    return UnlimitedPlaybackManager::Trigger_Wakeup;
}
}

UnlimitedPlaybackManager::PlaybackLibrary& UnlimitedPlaybackManager::EditTarget() {
    return m_editTarget ? *m_editTarget : m_library;
}

const UnlimitedPlaybackManager::PlaybackLibrary& UnlimitedPlaybackManager::EditTarget() const {
    return m_editTarget ? *m_editTarget : m_library;
}

void UnlimitedPlaybackManager::SetEditTarget(PlaybackLibrary* library) {
    m_editTarget = library;
}

UnlimitedPlaybackManager::PlaybackLibrary* UnlimitedPlaybackManager::GetEditTarget() {
    return &EditTarget();
}

UnlimitedPlaybackManager& UnlimitedPlaybackManager::Instance() {
    static UnlimitedPlaybackManager instance;
    return instance;
}

UnlimitedPlaybackManager::UnlimitedPlaybackManager() {
    m_mode = Mode_Unlimited;
    for (int i = 0; i < Trigger_Count; ++i) {
        m_triggers[i].enabled = (i != Trigger_KeyPress && i != Trigger_OnLoop);
        m_triggers[i].cooldownFrames = 1;
    }
}

void UnlimitedPlaybackManager::InitializeIfNeeded() {
    if (m_initialized) {
        return;
    }

    EditTarget().path.clear();
    m_lastLoadedProfileFolder.clear();
    // The playback and loop keybinds live in HotkeyManager (settings.ini, rebindable from the
    // Settings window like every other hotkey), not in profiles and not here.
    m_loopSetupSeconds = (std::max)(0.0f, Settings::settingsIni.unlimitedPlaybackLoopSetupSeconds);
    m_loopEndingSeconds = (std::max)(0.0f, Settings::settingsIni.unlimitedPlaybackLoopEndingSeconds);
    m_loopRestartLabState = Settings::settingsIni.unlimitedPlaybackLoopRestartLabState;
    const int savedRestartMode = Settings::settingsIni.unlimitedPlaybackLoopRestartMode;
    m_loopRestartMode = (savedRestartMode >= LoopReset_Middle && savedRestartMode <= LoopReset_Custom)
        ? savedRestartMode
        : LoopReset_Middle;
    m_initialized = true;
}

// Runs from a hook on FUN_0056B1F0 (the game's per-logic-tick Update, confirmed via Ghidra
// decompile - see docs/Research/PlaybackTimingAddendumReport.txt), which calls the per-player
// input consumer (including the native playback-slot reader) before it ever reaches the
// GetFrameCounter hook that Tick() runs from. Firing StartRuntimePlayback() from Tick() means the
// consumer for the current tick has already read the pre-playback state, so the recording's first
// frame is silently skipped and everything starts one real tick late. Running the same write here
// instead lands before that tick's read, matching how the native training menu's own "start
// playback" (also just a write to the same fields, from the menu-input code path) behaves.
// Only "Play Now" is moved here: it's a simple, already-decided user-intent flag with no
// real-time game-state dependency, so checking it one tick earlier carries no risk. The
// trigger-based auto-play paths (wakeup/gap/on-hit/loop/etc.) are NOT moved here because their
// condition checks in Tick() do depend on real-time state that may not be updated yet at this
// earlier point in the frame; they keep their existing (correct, already-tested) detection timing
// and so still have the same one-tick-late start as before - a known follow-up, not fixed by this.
namespace {
    // Sets a flag for as long as it is in scope, so a function with many early returns can
    // mark the whole of itself as "running inside the game's frame update".
    struct HookPhaseGuard {
        bool& flag;
        explicit HookPhaseGuard(bool& f) : flag(f) { flag = true; }
        ~HookPhaseGuard() { flag = false; }
    };
}

void UnlimitedPlaybackManager::RunPreTick() {
    // The other hook entry point, and the same rule applies: this runs from inside the
    // game's own frame update, so nothing reached from here may build a SnapshotApparatus.
    HookPhaseGuard hookPhase(m_inHookTick);

    static bool loggedAlive = false;
    if (!loggedAlive) {
        LOG(7, "[UP][diag] RunPreTick hook is alive (first call).\n");
        loggedAlive = true;
    }
    ExecutePendingPlayNow();
}

// Training test commands (developer builds, TestLink) ----------------------------------------
// What the throw-tech trigger was verified with, kept for the next trigger test. A script
// writes them to BBCF_IM\testlink_cmd.txt (docs/TestLink.md); nothing needs the focus.
//   dev.input <side 0|1> <step>...  queue battle inputs on one side: "6:120 5:2 6BC:3" = hold
//                                    6 for 120 game frames, neutral 2, 6+B+C 3. The side is
//                                    let go once the queue runs out.
//   dev.timestop begin|end|stop      run Izanami's time-stop script commands on P1 (the effect
//                                    phases 2/3, 4 -> 1, 5 that move the training counter).
//   dev.topt <TRI_name> <value>      set a vanilla training-menu item through the game's own
//                                    setter (TRI_ThrowReject 1 = the dummy techs every throw;
//                                    it only does with TRI_CounterHit 0, see FUN_006CD070).
#ifdef BBCF_DEV_TOOLS
namespace TrainingTestCommands {
    struct Step { uint16_t packed; int frames; };
    std::deque<Step> g_queue[2];
    int g_left[2] = {};
    bool g_on[2] = {};
    int g_lastFrame = -1;
    int g_traceLeft = 0;
    std::string g_traceLast;

    uint16_t ParseToken(const std::string& t, int* frames) {
        uint16_t packed = 5; *frames = 1;
        size_t colon = t.find(':');
        std::string head = colon == std::string::npos ? t : t.substr(0, colon);
        if (colon != std::string::npos) *frames = atoi(t.c_str() + colon + 1);
        for (char c : head) {
            if (c >= '1' && c <= '9') packed = static_cast<uint16_t>(c - '0');
        }
        for (char c : head) {
            if (c == 'A' || c == 'a') packed += 16;
            if (c == 'B' || c == 'b') packed += 32;
            if (c == 'C' || c == 'c') packed += 64;
            if (c == 'D' || c == 'd') packed += 128;
        }
        return packed;
    }
    void Register() {
        static bool done = false;
        if (done || !TestLink::TestCopy()) return;
        done = true;
        TestLink::RegisterCommand("dev.input", [](const std::string& args) {
            std::istringstream in(args);
            int side = 0; in >> side; side = side ? 1 : 0;
            std::string tok;
            while (in >> tok) { int f = 1; uint16_t p = ParseToken(tok, &f); g_queue[side].push_back({ p, (std::max)(1, f) }); }
            LOG(1, "[TestCmd] dev.input: %u steps queued on side %d\n", (unsigned)g_queue[side].size(), side);
        });
        TestLink::RegisterCommand("dev.timestop", [](const std::string& args) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
            void* obj = g_interfaces.player1.GetData();
            typedef void(__fastcall* CmdFn)(void*);
            uintptr_t rva = args == "begin" ? ADDR_TimestopEffect_Begin : args == "end" ? ADDR_TimestopEffect_End : ADDR_TimestopEffect_Stop;
            LOG(1, "[TestCmd] dev.timestop %s obj=%p\n", args.c_str(), obj);
            if (obj) reinterpret_cast<CmdFn>(base + rva)(obj);
        });
        // "dev.stat <side 0|1> <hp> <heat>": that player's health and heat (10000 = full), -1 keeps one
        // (an Astral Heat in training needs a full gauge and the opponent at 35% or less).
        TestLink::RegisterCommand("dev.stat", [](const std::string& args) {
            int side = 0, hp = -1, heat = -1;
            sscanf_s(args.c_str(), "%d %d %d", &side, &hp, &heat);
            CharData* c = side ? g_interfaces.player2.GetData() : g_interfaces.player1.GetData();
            if (!c) return;
            if (hp >= 0) c->currentHP = hp;
            if (heat >= 0) c->heatMeter = heat;
            LOG(1, "[TestCmd] dev.stat: P%d hp %d/%d heat %d\n", side + 1, c->currentHP, c->maxHP, c->heatMeter);
        });
        // "dev.trace <frames>": for that many game frames, a line whenever either player's action changes
        // (frame, actions, health, heat, hitstop), to see what a dev.input sequence did.
        TestLink::RegisterCommand("dev.trace", [](const std::string& args) {
            g_traceLeft = atoi(args.c_str());
            g_traceLast.clear();
        });
        TestLink::RegisterCommand("dev.topt", [](const std::string& args) {
            char name[32] = {}; int value = 0;
            sscanf_s(args.c_str(), "%31s %d", name, (unsigned)sizeof(name), &value);
            typedef void(__stdcall* SetByNameFn)(const char*, int);
            typedef int(__stdcall* GetByNameFn)(const char*);
            const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
            char buf[32] = {}; strncpy_s(buf, sizeof(buf), name, _TRUNCATE);
            const int before = reinterpret_cast<GetByNameFn>(base + ADDR_TrainingMenuItem_GetByName)(buf);
            reinterpret_cast<SetByNameFn>(base + ADDR_TrainingMenuItem_SetByName)(buf, value);
            const int after = reinterpret_cast<GetByNameFn>(base + ADDR_TrainingMenuItem_GetByName)(buf);
            LOG(1, "[TestCmd] dev.topt: %s %d -> %d -> %d\n", buf, before, value, after);
        });
    }
    void Tick(bool inMatch) {
        Register();
        if (!inMatch || !g_gameVals.pFrameCount) return;
        const int frame = *g_gameVals.pFrameCount;
        const bool newFrame = frame != g_lastFrame;
        g_lastFrame = frame;
        if (newFrame && g_traceLeft > 0) {
            --g_traceLeft;
            CharData* a = g_interfaces.player1.GetData();
            CharData* b = g_interfaces.player2.GetData();
            if (a && b) {
                const std::string now = std::string(a->currentAction) + " / " + b->currentAction;
                if (now != g_traceLast) {
                    g_traceLast = now;
                    LOG(1, "[TestCmd] trace f=%d %s | hp %d/%d heat %d/%d hs %d/%d\n", frame, now.c_str(), a->currentHP, b->currentHP,
                        a->heatMeter, b->heatMeter, a->hitstop, b->hitstop);
                }
            }
        }
        for (int side = 0; side < 2; ++side) {
            if (!newFrame) break;
            if (g_on[side]) {
                if (--g_left[side] > 0) continue;
                g_on[side] = false;
            }
            if (!g_queue[side].empty()) {
                Step s = g_queue[side].front(); g_queue[side].pop_front();
                OverrideBattleInputPacked(side, s.packed, 0);
                g_on[side] = true; g_left[side] = s.frames;
            }
            else if (IsBattleInputOverrideActive(side)) {
                ClearBattleInputOverride(side);
            }
        }
    }
}
#endif

void UnlimitedPlaybackManager::Tick() {
    // Marks everything below as running inside the game's frame update, so nothing reached
    // from here builds a SnapshotApparatus. RAII because Tick has a dozen early returns.
    // See CanBuildSnapshotApparatusHere.
    HookPhaseGuard hookPhase(m_inHookTick);

    InitializeIfNeeded();
    PruneExpiredToasts();

    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
#ifdef BBCF_DEV_TOOLS
    TrainingTestCommands::Tick(inTrainingMatch);
#endif

    if (!inTrainingMatch) {
        if (m_runtimeSlotRestorePending || m_runtimeSlotBackupValid) {
            LOG(1, "[UP] Leaving training match; stopping playback and restoring runtime slot.\n");
        }
        // Match-end cleanup now runs from MatchState::OnMatchEnd while the training block is still valid.
        // Once we're out of training, only clear our own bookkeeping and avoid touching native playback state.
        ResetRuntimePlaybackState(true);
        m_pendingPlayNowRequested = false;
        m_lastObservedFrame = -1;
        m_prevWakeupCondition = false;
        m_prevGapCondition = false;
        m_prevOnBlockCondition = false;
        m_prevOnHitCondition = false;
        m_prevOnHitRecoveryCondition = false;
        m_prevThrowTechCondition = false;
        m_timedPrevAction.clear();
        m_triggerEvents = {};
        m_triggerEventsFrame = -1;
        // An action waiting out its delay belongs to the match that just ended.
        for (TriggerConfig& config : m_triggers) {
            config.pendingActionFrame = -1;
            config.pendingActionIndex = -1;
            config.pendingActionOwner = nullptr;
        }
        m_timedWindowTrigger = -1;
        m_timedWindowState = nullptr;
        m_timedActionableFrame = -1;
        m_gapActionableFrame = -1;
        m_recActionableFrame = -1;
        m_traceFramesLeft = 0;
        m_traceLogged = false;
        m_traceSkipped = 0;
        m_probeActive = false;
        StopLoop(nullptr);
        ClearLoopCustomSnapshot();
    } else {
        TryRestoreRuntimeSlotAfterPlayback();
        // NOTE: the "Play Now" pending request is now executed from RunPreTick() (hooked earlier
        // in the frame, before the game's active-slot playback input read), not here - see
        // RunPreTick() for why.
        LogSlot4PlaybackDiagnostics();
    }

    // Where every trigger's window is this frame, computed before the arming gates below so
    // the frame history bar can show a wakeup's start and end with nothing armed at all.
    if (inTrainingMatch && g_gameVals.pFrameCount) {
        UpdateTriggerTiming(*g_gameVals.pFrameCount);
    }

    if (!inTrainingMatch || !m_triggerRuntimeEnabled || m_profileRuntimeSuppressedUntilReset) {
        return;
    }

    if (!g_gameVals.pFrameCount) {
        return;
    }

    if (!m_keyPressTriggerArmed && !HotkeyManager::IsDown(HotkeyManager::Hotkey_UnlimitedPlaybackTrigger)) {
        LogRuntimeGateState("Tick arming key-press triggers");
        m_keyPressTriggerArmed = true;
        LOG(1, "[UP] Key-press triggers armed.\n");
    }

    const int frame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
    if (m_lastObservedFrame >= 0 && frame < m_lastObservedFrame) {
        ForceResetTriggers(L("Trigger runtime resynced after training reset.").c_str());
        if (m_loopActive) {
            m_loopPhaseStartFrame = frame;
        }
        if (m_loopNativeResetPulseActive) {
            // The training reset we forced just happened; drop the held combo this very tick
            // so the direction key cannot walk the character off the reset position.
            m_loopNativeResetHoldTicksLeft = 0;
        }
    }
    m_lastObservedFrame = frame;

    // Every frame, not on edit. The dummy-action table is what says which triggers are
    // armed, and a modal finishing its configuration changes that answer - hanging the
    // update off the UI would mean actions only worked while their menu was open.
    DummyActionManager::Instance().SyncTriggerEnable();

    // What the two sides think is armed, logged only when it changes. The point is to make a
    // trigger that does nothing say which link is broken - the action, the enable flag, or
    // the firing condition - rather than being silent about all three.
    {
        DummyActionManager& actions = DummyActionManager::Instance();
        char state[Trigger_Count * 32 + 1] = {};
        int used = 0;
        for (int i = 0; i < Trigger_Count; ++i) {
            const DummyActionManager::Trigger& slot =
                actions.Get(static_cast<TriggerType>(i));
            used += sprintf_s(state + used, sizeof(state) - used, "%s%d:n%u/on%d/run%d/en%d",
                i ? " " : "",
                i,
                static_cast<unsigned int>(slot.actions.size()),
                slot.enabled ? 1 : 0,
                actions.IsRunnable(static_cast<TriggerType>(i)) ? 1 : 0,
                m_triggers[i].enabled ? 1 : 0);
        }
        static std::string lastState;
        if (lastState != state) {
            lastState = state;
            LOG(1, "[UP][ACTIONS] %s\n", state);
        }
    }

    ProcessPendingActionDelays(frame);
    ReassertPendingBurst(frame);

    // The loop used to be gated on Trigger_OnLoop being *armed* and then returned, so
    // merely having a loop action configured silently disabled all six other triggers -
    // which is why a wakeup or on-hit action stopped working as soon as a loop was set up.
    // Triggers are meant to be independent, so the loop is now just another one of them.
    // Polled whenever a loop is configured, running or not.
    if (m_triggers[Trigger_OnLoop].enabled) {
        ProcessLoopHotkey(frame);
    }

    if (m_loopActive) {
        ProcessLoopTick(frame);

        // The one exception: while the loop is physically resetting the lab it overrides
        // inputs and moves the characters, so letting another trigger fire into that would
        // fight it for the CF slot and land the action somewhere meaningless.
        if (m_loopPhase == LoopPhase_PositionSetup || m_loopPhase == LoopPhase_Ending) {
            return;
        }
    }

    TryFireTrigger(Trigger_KeyPress, frame);
    TryFireTrigger(Trigger_Wakeup, frame);
    TryFireTrigger(Trigger_Gap, frame);
    TryFireTrigger(Trigger_OnBlock, frame);
    TryFireTrigger(Trigger_OnHit, frame);
    TryFireTrigger(Trigger_OnHitRecovery, frame);
    TryFireTrigger(Trigger_ThrowTech, frame);
}

void UnlimitedPlaybackManager::OnMatchInit() {
    InitializeIfNeeded();
    LogRuntimeGateState("OnMatchInit before reset");
    ResetTriggerRuntimeState(!m_profileRuntimeSuppressedUntilReset);
    LogRuntimeGateState("OnMatchInit after reset");
}

void UnlimitedPlaybackManager::ForceResetTriggers(const char* toastText) {
    LogRuntimeGateState("ForceResetTriggers before clear suppression");
    m_profileRuntimeSuppressedUntilReset = false;
    ResetTriggerRuntimeState(true);
    LogRuntimeGateState("ForceResetTriggers after reset");
    const char* text = toastText;
    if (!text) {
        text = L("Trigger runtime state reset.").c_str();
    }
    if (text[0] != '\0') {
        PushToast(text);
    }
}

void UnlimitedPlaybackManager::ResetTriggerRuntimeState(bool enableRuntime) {
    LOG(1,
        "[UP][STATE] ResetTriggerRuntimeState begin enableRuntime=%d oldEnabled=%d oldSuppressed=%d oldArmed=%d oldLastFrame=%d entries=%u cache=%u mode=%d\n",
        enableRuntime ? 1 : 0,
        m_triggerRuntimeEnabled ? 1 : 0,
        m_profileRuntimeSuppressedUntilReset ? 1 : 0,
        m_keyPressTriggerArmed ? 1 : 0,
        m_lastObservedFrame,
        static_cast<unsigned int>(EditTarget().entries.size()),
        static_cast<unsigned int>(EditTarget().cache.size()),
        m_mode);
    m_triggerRuntimeEnabled = enableRuntime;
    m_lastObservedFrame = -1;
    for (int i = 0; i < Trigger_Count; ++i) {
        m_triggers[i].lastTriggeredFrame = -999999;
        // A countdown left over from before the reset would fire into a match that has
        // moved on, so it goes with the rest of the runtime state.
        m_triggers[i].pendingActionFrame = -1;
        m_triggers[i].pendingActionIndex = -1;
        m_triggers[i].pendingActionOwner = nullptr;
    }

    m_prevWakeupCondition = false;
    m_prevGapCondition = false;
    m_prevOnBlockCondition = false;
    m_prevOnHitCondition = false;
    m_prevOnHitRecoveryCondition = false;
    m_prevThrowTechCondition = false;
    m_keyPressTriggerArmed = false;
    m_timedPrevAction.clear();
    LogRuntimeGateState("ResetTriggerRuntimeState end");
}

void UnlimitedPlaybackManager::LogRuntimeGateState(const char* tag) const {
    const int frame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : -1;
    const int gameMode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;
    const int gameState = g_gameVals.pGameState ? *g_gameVals.pGameState : -1;
    LOG(1,
        "[UP][STATE] %s mode=%d enabled=%d suppressed=%d armed=%d frame=%d gameMode=%d gameState=%d entries=%u cache=%u activeProfile='%s'\n",
        tag ? tag : "(null)",
        m_mode,
        m_triggerRuntimeEnabled ? 1 : 0,
        m_profileRuntimeSuppressedUntilReset ? 1 : 0,
        m_keyPressTriggerArmed ? 1 : 0,
        frame,
        gameMode,
        gameState,
        static_cast<unsigned int>(EditTarget().entries.size()),
        static_cast<unsigned int>(EditTarget().cache.size()),
        EditTarget().path.c_str());
}

void UnlimitedPlaybackManager::LogEntryCacheSummary(const char* tag) const {
    LOG(1,
        "[UP][DATA] %s entries=%u cache=%u activeProfile='%s'\n",
        tag ? tag : "(null)",
        static_cast<unsigned int>(EditTarget().entries.size()),
        static_cast<unsigned int>(EditTarget().cache.size()),
        EditTarget().path.c_str());

    for (size_t i = 0; i < EditTarget().entries.size(); ++i) {
        const auto& entry = EditTarget().entries[i];
        const auto cacheIt = EditTarget().cache.find(entry.id);
        const bool cacheLoaded = cacheIt != EditTarget().cache.end() && cacheIt->second.loaded;
        const unsigned int frameBytes = cacheLoaded ? static_cast<unsigned int>(cacheIt->second.frames.size()) : 0U;
        const int facing = cacheLoaded ? (cacheIt->second.facingLeft ? 1 : 0) : -1;
        LOG(1,
            "[UP][DATA]   idx=%u id='%s' name='%s' enabled=%d weight=%.3f rel='%s' cacheLoaded=%d frameBytes=%u facing=%d digest=0x%08X preview='%s' trig=[%d,%d,%d,%d,%d,%d,%d]\n",
            static_cast<unsigned int>(i),
            entry.id.c_str(),
            entry.name.c_str(),
            entry.enabled ? 1 : 0,
            entry.weight,
            entry.relativePath.c_str(),
            cacheLoaded ? 1 : 0,
            frameBytes,
            facing,
            cacheLoaded ? ComputePlaybackDigest(cacheIt->second.frames) : 0U,
            cacheLoaded ? PreviewPlaybackBytes(cacheIt->second.frames, 16).c_str() : "",
            entry.triggerEnabled[0] ? 1 : 0,
            entry.triggerEnabled[1] ? 1 : 0,
            entry.triggerEnabled[2] ? 1 : 0,
            entry.triggerEnabled[3] ? 1 : 0,
            entry.triggerEnabled[4] ? 1 : 0,
            entry.triggerEnabled[5] ? 1 : 0,
            entry.triggerEnabled[6] ? 1 : 0);
    }
}

void UnlimitedPlaybackManager::DebugLogState(const char* tag) const {
    LogRuntimeGateState(tag);
    LogEntryCacheSummary(tag);
}

void UnlimitedPlaybackManager::OnMatchEnd() {
    InitializeIfNeeded();
    m_triggerRuntimeEnabled = false;
    const bool hasRuntimeOwnership =
        m_runtimeSlotRestorePending ||
        m_runtimeSlotBackupValid ||
        m_runtimeActiveSlotBackupValid ||
        m_runtimePlaybackTypeBackupValid;

    if (hasRuntimeOwnership) {
        LOG(1, "[UP] OnMatchEnd cleanup: stopping playback and discarding runtime slot restore.\n");
        if (m_runtimePlaybackManager.playback_control_p) {
            m_runtimePlaybackManager.set_playback_control(0);
        }
        m_runtimePlaybackManager.set_playback_position(0);
        if (m_runtimeActiveSlotBackupValid) {
            const int restoredSlot = m_runtimeActiveSlotBackup + 1;
            if (restoredSlot >= 1 && restoredSlot <= 4) {
                m_runtimePlaybackManager.set_active_slot(restoredSlot);
            }
        }
        if (m_runtimePlaybackTypeBackupValid) {
            m_runtimePlaybackManager.set_playback_type(m_runtimePlaybackTypeBackup);
        }
    }
    m_runtimeSlotBackupFrames.clear();
    m_runtimeSlotBackupValid = false;
    m_runtimeSlotRestorePending = false;
    m_runtimeSlotNumber = 1;
    m_runtimeActiveSlotBackupValid = false;
    m_runtimeActiveSlotBackup = 0;
    m_runtimePlaybackTypeBackupValid = false;
    m_runtimePlaybackTypeBackup = 0;
    m_lastObservedFrame = -1;
    m_prevWakeupCondition = false;
    m_prevGapCondition = false;
    m_prevOnBlockCondition = false;
    m_prevOnHitCondition = false;
    m_prevOnHitRecoveryCondition = false;
    m_prevThrowTechCondition = false;
    m_keyPressTriggerArmed = false;
    StopLoop(nullptr);
    ClearLoopCustomSnapshot();
}

int UnlimitedPlaybackManager::GetMode() const {
    return m_mode;
}

void UnlimitedPlaybackManager::SetMode(int mode) {
    if (mode < Mode_Default || mode > Mode_Unlimited) {
        mode = Mode_Default;
    }
    m_mode = mode;
}

int UnlimitedPlaybackManager::GetSelectionMode() const {
    return EditTarget().selectionMode;
}

void UnlimitedPlaybackManager::SetSelectionMode(int mode) {
    if (mode < Selection_Random || mode > Selection_NonRepeatingRandom) {
        mode = Selection_Random;
    }
    EditTarget().selectionMode = mode;
    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
}

bool UnlimitedPlaybackManager::GetAutoMirrorOnSideSwap() const {
    return m_autoMirrorOnSideSwap;
}

void UnlimitedPlaybackManager::SetAutoMirrorOnSideSwap(bool enabled) {
    m_autoMirrorOnSideSwap = enabled;
}

float UnlimitedPlaybackManager::GetLoopSetupSeconds() const {
    return m_loopSetupSeconds;
}

void UnlimitedPlaybackManager::SetLoopSetupSeconds(float seconds) {
    m_loopSetupSeconds = (std::max)(0.0f, seconds);
}

float UnlimitedPlaybackManager::GetLoopEndingSeconds() const {
    return m_loopEndingSeconds;
}

void UnlimitedPlaybackManager::SetLoopEndingSeconds(float seconds) {
    m_loopEndingSeconds = (std::max)(0.0f, seconds);
}

bool UnlimitedPlaybackManager::GetLoopRestartLabState() const {
    return m_loopRestartLabState;
}

void UnlimitedPlaybackManager::SetLoopRestartLabState(bool enabled) {
    m_loopRestartLabState = enabled;
}

int UnlimitedPlaybackManager::GetLoopRestartMode() const {
    return m_loopRestartMode;
}

void UnlimitedPlaybackManager::SetLoopRestartMode(int mode) {
    if (mode < LoopReset_Middle || mode > LoopReset_Custom) {
        mode = LoopReset_Middle;
    }
    m_loopRestartMode = mode;
}

bool UnlimitedPlaybackManager::IsLoopActive() const {
    return m_loopActive;
}

bool UnlimitedPlaybackManager::GetLoopSetupCountdown(float* outRemainingSeconds, float* outTotalSeconds) const {
    if (m_loopSetupFreezeActive) {
        // Frozen: the game's frame counter stands still, the countdown is real time.
        const float total = m_loopSetupSeconds;
        const float remaining = total - (GetTickCount64() - m_loopSetupFreezeStartMs) / 1000.0f;
        if (remaining <= 0.0f || total <= 0.0f) {
            return false;
        }
        if (outRemainingSeconds) { *outRemainingSeconds = remaining; }
        if (outTotalSeconds) { *outTotalSeconds = total; }
        return true;
    }
    if (!m_loopActive || m_loopPhase != LoopPhase_Setup || !m_loopRestartAppliedForCycle || !g_gameVals.pFrameCount) {
        return false;
    }

    const int totalFrames = LoopSecondsToFrames(m_loopSetupSeconds);
    if (totalFrames <= 0) {
        return false;
    }

    const int endFrame = m_loopPhaseStartFrame + totalFrames;
    const int remainingFrames = (std::max)(0, endFrame - static_cast<int>(*g_gameVals.pFrameCount));
    if (remainingFrames <= 0) {
        return false;
    }

    if (outRemainingSeconds) {
        *outRemainingSeconds = static_cast<float>(remainingFrames) / 60.0f;
    }
    if (outTotalSeconds) {
        *outTotalSeconds = static_cast<float>(totalFrames) / 60.0f;
    }
    return true;
}

bool UnlimitedPlaybackManager::HasLoopCustomSnapshot() const {
    return m_loopCustomSnapshotSlotIndex >= 0 ||
        (!m_loopCustomSnapshotBytes.empty() && m_loopCustomSnapshotSize > 0);
}

bool UnlimitedPlaybackManager::IsLoopSnapshotReadyForMode(int mode) const {
    return HasLoopCustomSnapshot() && m_loopSnapshotSourceMode == mode;
}

bool UnlimitedPlaybackManager::IsLoopPositionSetupActive() const {
    return m_loopActive && m_loopPhase == LoopPhase_PositionSetup;
}

const std::vector<UnlimitedPlaybackManager::PlaybackEntry>& UnlimitedPlaybackManager::GetEntries() const {
    return EditTarget().entries;
}

std::vector<UnlimitedPlaybackManager::PlaybackEntry>& UnlimitedPlaybackManager::GetEntriesMutable() {
    return EditTarget().entries;
}

UnlimitedPlaybackManager::TriggerConfig& UnlimitedPlaybackManager::GetTrigger(TriggerType type) {
    return m_triggers[type];
}

const UnlimitedPlaybackManager::TriggerConfig& UnlimitedPlaybackManager::GetTrigger(TriggerType type) const {
    return m_triggers[type];
}

CompatibilityManager::Result UnlimitedPlaybackManager::ProbePlaybackCompatibility(const std::string& playbackPath) const {
    CompatibilityManager::FileVersion detected = { 1, 0 };
    bool hasHeader = false;
    if (!ReadPlaybackFormatVersion(playbackPath, &detected, &hasHeader)) {
        CompatibilityManager::Result r;
        r.action = CompatibilityManager::Action_Reject;
        r.detected = detected;
        r.current = CompatibilityManager::CurrentPlaybackVersion();
        r.reason = L("Could not read playback file.");
        r.canForce = false;
        return r;
    }
    return CompatibilityManager::EvaluatePlayback(detected, hasHeader);
}

bool UnlimitedPlaybackManager::AddPlaybackFile(const std::string& sourcePath, const std::string& displayName, bool forceLoadIncompatible) {
    InitializeIfNeeded();

    std::string src = sourcePath;
    if (!PathExists(src)) {
        PushToast(L("File not found."));
        return false;
    }

    CachedPlayback playback;
    if (!ReadPlaybackFile(src, &playback, forceLoadIncompatible)) {
        PushToast(L("Invalid playback file."));
        return false;
    }

    std::string fallbackName = sourcePath;
    const size_t slash = fallbackName.find_last_of("/\\");
    if (slash != std::string::npos) {
        fallbackName = fallbackName.substr(slash + 1);
    }
    const size_t dot = fallbackName.find_last_of('.');
    if (dot != std::string::npos) {
        fallbackName = fallbackName.substr(0, dot);
    }

    PlaybackEntry entry;
    entry.id = MakeEntryId();
    entry.name = displayName.empty() ? fallbackName : displayName;
    entry.relativePath = BuildUniqueRelativePath(entry.name);
    entry.enabled = true;
    entry.weight = 1.0f;
    EditTarget().entries.push_back(entry);
    EditTarget().cache[entry.id] = playback;

    PushToast(L("Playback imported."));
    return true;
}

bool UnlimitedPlaybackManager::ReadSlotRecording(int slot, std::vector<char>* outRawFrames,
    bool* outFacingLeft) const {
    if (!outRawFrames || !outFacingLeft || slot < 1 || slot > 4) {
        return false;
    }
    if (!TryReadBorrowedSlot(slot, outRawFrames, outFacingLeft)) {
        PlaybackSlot pslot(slot);
        *outRawFrames = pslot.get_slot_buffer_raw();
        *outFacingLeft = pslot.get_facing_direction() != 0;
    }
    if (outRawFrames->size() > static_cast<size_t>(kMaxFramesPerPlayback) * 2) {
        outRawFrames->resize(static_cast<size_t>(kMaxFramesPerPlayback) * 2);
    }
    return !outRawFrames->empty();
}

bool UnlimitedPlaybackManager::ReadPlaybackFileRecording(const std::string& path,
    std::vector<char>* outRawFrames, bool* outFacingLeft) {
    if (!outRawFrames || !outFacingLeft || path.empty()) {
        return false;
    }
    CachedPlayback playback;
    // Forced, as when a File action plays it: the user already accepted any version
    // mismatch when they picked the file.
    if (!ReadPlaybackFile(path, &playback, true) || !playback.loaded) {
        return false;
    }
    *outRawFrames = playback.frames;
    *outFacingLeft = playback.facingLeft;
    if (outRawFrames->size() > static_cast<size_t>(kMaxFramesPerPlayback) * 2) {
        outRawFrames->resize(static_cast<size_t>(kMaxFramesPerPlayback) * 2);
    }
    return !outRawFrames->empty();
}

bool UnlimitedPlaybackManager::CaptureSlotToLibrary(int slot, const std::string& displayName) {
    InitializeIfNeeded();

    if (slot < 1 || slot > 4) {
        PushToast(L("Slot must be between 1 and 4."));
        return false;
    }

    std::vector<char> frames;
    bool facingLeft = false;
    // While the runtime has this slot borrowed it holds our temporary playback data, not
    // the user's recording -- read what is going to be restored to it instead.
    if (!TryReadBorrowedSlot(slot, &frames, &facingLeft)) {
        PlaybackSlot pslot(slot);
        frames = pslot.get_slot_buffer_raw();
        facingLeft = pslot.get_facing_direction() != 0;
    }
    if (frames.size() > static_cast<size_t>(kMaxFramesPerPlayback) * 2) {
        frames.resize(static_cast<size_t>(kMaxFramesPerPlayback) * 2);
    }

    const std::string baseName = displayName.empty() ? FormatLocalized("Slot %d", slot) : displayName;

    PlaybackEntry entry;
    entry.id = MakeEntryId();
    entry.name = baseName;
    entry.relativePath = BuildUniqueRelativePath(baseName);
    entry.enabled = true;
    entry.weight = 1.0f;
    EditTarget().entries.push_back(entry);
    CachedPlayback playback;
    playback.loaded = true;
    playback.facingLeft = facingLeft;
    playback.frames = frames;
    EditTarget().cache[entry.id] = playback;

    PushToast(L("Captured slot to library."));
    return true;
}

bool UnlimitedPlaybackManager::StartReplayRecording(bool recordP1) {
    InitializeIfNeeded();

    if (!IsReplayMatchActive()) {
        PushToast(L("Start replay recording only while a replay match is active."));
        return false;
    }

    m_replayRecordingActive = true;
    m_replayRecordingAsP1 = recordP1;
    m_replayRecordingStartFrame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
    m_replayRecordingRound = static_cast<int>(*(GetBbcfBaseAdress() + 0x11C034C));
    PushToast(FormatLocalized("Replay recording started: %s.", recordP1 ? "P1" : "P2"));
    return true;
}

bool UnlimitedPlaybackManager::StopReplayRecordingToBuffer(
    std::vector<char>* outTrimmed, char* outFacing) {
    InitializeIfNeeded();

    if (!outTrimmed || !outFacing) {
        return false;
    }
    if (!m_replayRecordingActive) {
        PushToast(L("No replay recording in progress."));
        return false;
    }
    if (!IsReplayMatchActive()) {
        CancelReplayRecording(L("Replay recording cancelled (left replay match).").c_str());
        return false;
    }

    const int endFrame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
    if (endFrame <= m_replayRecordingStartFrame) {
        CancelReplayRecording(L("Replay recording cancelled (too short).").c_str());
        return false;
    }

    const int recordedPlayer = m_replayRecordingAsP1 ? 0 : 1;
    std::vector<char> frames;
    if (!BuildPlaybackFramesFromReplayRange(m_replayRecordingRound,
            m_replayRecordingStartFrame, endFrame, recordedPlayer, &frames)) {
        CancelReplayRecording(L("Replay recording cancelled (failed reading replay frames).").c_str());
        return false;
    }

    const bool facingLeft = m_replayRecordingAsP1
        ? (g_interfaces.player1.GetData() && g_interfaces.player1.GetData()->facingLeft2 != 0)
        : (g_interfaces.player2.GetData() && g_interfaces.player2.GetData()->facingLeft2 != 0);

    // Frames come back in the slot's raw two-bytes-per-frame layout; a playback file holds
    // one byte per frame after its facing byte.
    *outTrimmed = PlaybackManager::raw_to_trimmed(frames);
    *outFacing = facingLeft ? 1 : 0;

    m_replayRecordingActive = false;
    m_replayRecordingAsP1 = true;
    m_replayRecordingRound = 0;
    m_replayRecordingStartFrame = 0;

    LOG(1, "[UP] Replay capture stopped: %u frames, facing %d\n",
        static_cast<unsigned int>(outTrimmed->size()), static_cast<int>(*outFacing));
    return !outTrimmed->empty();
}

bool UnlimitedPlaybackManager::StopReplayRecordingAndSave(const std::string& displayName) {
    InitializeIfNeeded();

    if (!m_replayRecordingActive) {
        PushToast(L("No replay recording in progress."));
        return false;
    }

    if (!IsReplayMatchActive()) {
        CancelReplayRecording(L("Replay recording cancelled (left replay match).").c_str());
        return false;
    }

    const int endFrame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
    if (endFrame <= m_replayRecordingStartFrame) {
        CancelReplayRecording(L("Replay recording cancelled (too short).").c_str());
        return false;
    }

    const int recordedPlayer = m_replayRecordingAsP1 ? 0 : 1;
    std::vector<char> frames;
    if (!BuildPlaybackFramesFromReplayRange(m_replayRecordingRound, m_replayRecordingStartFrame, endFrame, recordedPlayer, &frames)) {
        CancelReplayRecording(L("Replay recording cancelled (failed reading replay frames).").c_str());
        return false;
    }

    bool facingLeft = false;
    if (m_replayRecordingAsP1) {
        facingLeft = g_interfaces.player1.GetData() && g_interfaces.player1.GetData()->facingLeft2 != 0;
    } else {
        facingLeft = g_interfaces.player2.GetData() && g_interfaces.player2.GetData()->facingLeft2 != 0;
    }

    const std::string baseName = displayName.empty()
        ? FormatLocalized("Replay %s", m_replayRecordingAsP1 ? "P1" : "P2")
        : displayName;

    PlaybackEntry entry;
    entry.id = MakeEntryId();
    entry.name = baseName;
    entry.relativePath = BuildUniqueRelativePath(baseName);
    entry.enabled = true;
    entry.weight = 1.0f;
    EditTarget().entries.push_back(entry);
    CachedPlayback playback;
    playback.loaded = true;
    playback.facingLeft = facingLeft;
    playback.frames = frames;
    EditTarget().cache[entry.id] = playback;

    m_replayRecordingActive = false;
    m_replayRecordingAsP1 = true;
    m_replayRecordingRound = 0;
    m_replayRecordingStartFrame = 0;

    PushToast(L("Replay recording saved to library."));
    return true;
}

void UnlimitedPlaybackManager::CancelReplayRecording(const char* reason) {
    m_replayRecordingActive = false;
    m_replayRecordingAsP1 = true;
    m_replayRecordingRound = 0;
    m_replayRecordingStartFrame = 0;
    if (reason && reason[0] != '\0') {
        PushToast(reason);
    }
}

bool UnlimitedPlaybackManager::IsReplayRecording() const {
    return m_replayRecordingActive;
}

bool UnlimitedPlaybackManager::IsReplayRecordingAsP1() const {
    return m_replayRecordingAsP1;
}

int UnlimitedPlaybackManager::GetReplayRecordingStartFrame() const {
    return m_replayRecordingStartFrame;
}

bool UnlimitedPlaybackManager::RemoveEntryByIndex(size_t idx) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size()) {
        return false;
    }

    EditTarget().cache.erase(EditTarget().entries[idx].id);
    EditTarget().entries.erase(EditTarget().entries.begin() + idx);
    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
    PushToast(L("Entry removed."));
    return true;
}

int UnlimitedPlaybackManager::RemoveEntriesByIndices(const std::vector<size_t>& indices) {
    InitializeIfNeeded();

    std::vector<size_t> sortedIndices(indices.begin(), indices.end());
    std::sort(sortedIndices.begin(), sortedIndices.end());

    int removedCount = 0;
    for (auto it = sortedIndices.rbegin(); it != sortedIndices.rend(); ++it) {
        const size_t idx = *it;
        if (idx >= EditTarget().entries.size()) {
            continue;
        }
        EditTarget().cache.erase(EditTarget().entries[idx].id);
        EditTarget().entries.erase(EditTarget().entries.begin() + static_cast<std::ptrdiff_t>(idx));
        ++removedCount;
    }
    if (removedCount > 0) {
        for (int i = 0; i < Trigger_Count; ++i) {
            m_sequentialIndex[i] = 0;
            m_nonRepeatPools[i].clear();
        }
        PushToast(removedCount == 1 ? L("Entry removed.") : FormatText(L("%d entries removed.").c_str(), removedCount));
    }
    return removedCount;
}

bool UnlimitedPlaybackManager::MoveEntry(size_t fromIdx, size_t toIdx) {
    InitializeIfNeeded();

    if (fromIdx >= EditTarget().entries.size() || toIdx >= EditTarget().entries.size() || fromIdx == toIdx) {
        return false;
    }

    PlaybackEntry entry = std::move(EditTarget().entries[fromIdx]);
    EditTarget().entries.erase(EditTarget().entries.begin() + static_cast<std::ptrdiff_t>(fromIdx));
    EditTarget().entries.insert(EditTarget().entries.begin() + static_cast<std::ptrdiff_t>(toIdx), std::move(entry));
    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
    PushToast(L("Slot moved."));
    return true;
}

bool UnlimitedPlaybackManager::MoveEntries(const std::vector<size_t>& fromIndicesSorted, size_t insertionIndex, size_t* outInsertedAt) {
    InitializeIfNeeded();

    if (fromIndicesSorted.empty() || insertionIndex > EditTarget().entries.size()) {
        return false;
    }
    for (size_t idx : fromIndicesSorted) {
        if (idx >= EditTarget().entries.size()) {
            return false;
        }
    }

    std::vector<bool> isMoved(EditTarget().entries.size(), false);
    for (size_t idx : fromIndicesSorted) {
        isMoved[idx] = true;
    }

    size_t removedBeforeInsertion = 0;
    for (size_t idx : fromIndicesSorted) {
        if (idx < insertionIndex) {
            ++removedBeforeInsertion;
        }
    }

    std::vector<PlaybackEntry> moved;
    moved.reserve(fromIndicesSorted.size());
    std::vector<PlaybackEntry> remaining;
    remaining.reserve(EditTarget().entries.size() - fromIndicesSorted.size());
    for (size_t i = 0; i < EditTarget().entries.size(); ++i) {
        if (isMoved[i]) {
            moved.push_back(std::move(EditTarget().entries[i]));
        } else {
            remaining.push_back(std::move(EditTarget().entries[i]));
        }
    }

    size_t insertAt = insertionIndex - removedBeforeInsertion;
    if (insertAt > remaining.size()) {
        insertAt = remaining.size();
    }

    remaining.insert(
        remaining.begin() + static_cast<std::ptrdiff_t>(insertAt),
        std::make_move_iterator(moved.begin()),
        std::make_move_iterator(moved.end()));
    EditTarget().entries = std::move(remaining);

    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
    if (outInsertedAt) {
        *outInsertedAt = insertAt;
    }
    PushToast(L("Slots moved."));
    return true;
}

void UnlimitedPlaybackManager::SetEntriesEnabled(const std::vector<size_t>& indices, bool enabled) {
    InitializeIfNeeded();

    for (size_t idx : indices) {
        if (idx < EditTarget().entries.size()) {
            EditTarget().entries[idx].enabled = enabled;
        }
    }
    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
}

void UnlimitedPlaybackManager::SetAllEntriesEnabled(bool enabled) {
    InitializeIfNeeded();

    for (auto& entry : EditTarget().entries) {
        entry.enabled = enabled;
    }
    for (int i = 0; i < Trigger_Count; ++i) {
        m_sequentialIndex[i] = 0;
        m_nonRepeatPools[i].clear();
    }
    PushToast(enabled ? L("All slots enabled.") : L("All slots disabled."));
}

bool UnlimitedPlaybackManager::RenameEntry(size_t idx, const std::string& newName) {
    if (idx >= EditTarget().entries.size() || newName.empty()) {
        return false;
    }

    EditTarget().entries[idx].name = newName;
    PushToast(L("Entry renamed."));
    return true;
}

bool UnlimitedPlaybackManager::LoadActionIntoSlot(TriggerType trigger, size_t actionIndex, int slot) {
    InitializeIfNeeded();
    if (slot < 1 || slot > 4) {
        return false;
    }
    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
    if (!inTrainingMatch) {
        PushToast(L("Sending to a CF slot works only during a training match."));
        return false;
    }
    ResolvedAction resolved;
    if (!ResolveTriggerAction(trigger, &resolved, static_cast<int>(actionIndex)) || resolved.frames.empty()) {
        PushToast(L("That action has no inputs to send."));
        return false;
    }
    int facingToLoad = resolved.facingLeft ? 1 : 0;
    bool currentFacingLeft = false;
    if (TryGetCurrentFacingLeft(&currentFacingLeft) && currentFacingLeft != resolved.facingLeft) {
        if (!m_triggers[trigger].autoMirror) {
            facingToLoad = currentFacingLeft ? 1 : 0;
        }
    }
    m_runtimePlaybackManager.load_raw_into_slot(resolved.frames, facingToLoad, slot);
    AbsorbExternalSlotWriteRaw(slot, resolved.frames, facingToLoad != 0);
    PushToast(FormatLocalized("Sent to CF slot %d.", slot));
    return true;
}

bool UnlimitedPlaybackManager::LoadEntryIntoSlot(size_t idx, int slot) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size() || slot < 1 || slot > 4) {
        return false;
    }

    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
    if (!inTrainingMatch) {
        PushToast(L("Sending to a CF slot works only during a training match."));
        return false;
    }

    const auto& entry = EditTarget().entries[idx];
    auto it = EditTarget().cache.find(entry.id);
    if (it == EditTarget().cache.end() || !it->second.loaded) {
        PushToast(L("Failed loading entry."));
        return false;
    }

    std::vector<char> frames = it->second.frames;
    int facingToLoad = it->second.facingLeft ? 1 : 0;
    bool currentFacingLeft = false;
    if (TryGetCurrentFacingLeft(&currentFacingLeft) && currentFacingLeft != it->second.facingLeft) {
        if (!m_autoMirrorOnSideSwap) {
            facingToLoad = currentFacingLeft ? 1 : 0;
        }
    }

    m_runtimePlaybackManager.load_raw_into_slot(frames, facingToLoad, slot);
    // Keep the write if the runtime happens to have this very slot borrowed, instead of
    // letting the pending restore quietly undo it.
    AbsorbExternalSlotWriteRaw(slot, frames, facingToLoad != 0);
    PushToast(L("Entry loaded into slot."));
    return true;
}

bool UnlimitedPlaybackManager::SaveEntryFromSlot(size_t idx, int slot) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size() || slot < 1 || slot > 4) {
        return false;
    }

    std::vector<char> frames;
    bool facingLeft = false;
    // While the runtime has this slot borrowed it holds our temporary playback data, not
    // the user's recording -- read what is going to be restored to it instead.
    if (!TryReadBorrowedSlot(slot, &frames, &facingLeft)) {
        PlaybackSlot pslot(slot);
        frames = pslot.get_slot_buffer_raw();
        facingLeft = pslot.get_facing_direction() != 0;
    }
    if (frames.size() > static_cast<size_t>(kMaxFramesPerPlayback) * 2) {
        frames.resize(static_cast<size_t>(kMaxFramesPerPlayback) * 2);
    }

    const std::string relPath = EnsureEntryLibraryRelativePath(idx);
    (void)relPath;
    CachedPlayback playback;
    playback.loaded = true;
    playback.facingLeft = facingLeft;
    playback.frames = frames;
    EditTarget().cache[EditTarget().entries[idx].id] = playback;
    PushToast(L("Entry overwritten from slot."));
    return true;
}

bool UnlimitedPlaybackManager::ReadEntryPlayback(size_t idx, bool* outFacingLeft, std::vector<char>* outFrames) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size() || !outFacingLeft || !outFrames) {
        return false;
    }

    const auto& entry = EditTarget().entries[idx];
    auto it = EditTarget().cache.find(entry.id);
    if (it == EditTarget().cache.end() || !it->second.loaded) {
        return false;
    }

    *outFacingLeft = it->second.facingLeft;
    *outFrames = CompactPlaybackBytes(it->second.frames);
    return true;
}

bool UnlimitedPlaybackManager::WriteEntryPlayback(size_t idx, bool facingLeft, const std::vector<char>& frames) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size()) {
        return false;
    }

    std::vector<char> clampedFrames = frames;
    if (clampedFrames.size() > static_cast<size_t>(kMaxFramesPerPlayback)) {
        clampedFrames.resize(kMaxFramesPerPlayback);
    }

    const std::string relPath = EnsureEntryLibraryRelativePath(idx);
    (void)relPath;
    CachedPlayback playback;
    playback.loaded = true;
    playback.facingLeft = facingLeft;
    playback.frames = ExpandPlaybackBytes(clampedFrames);
    EditTarget().cache[EditTarget().entries[idx].id] = playback;
    PushToast(L("Entry saved."));
    return true;
}

bool UnlimitedPlaybackManager::SaveEntryToFile(size_t idx, const std::string& outputPath) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size() || outputPath.empty()) {
        return false;
    }

    const auto& entry = EditTarget().entries[idx];
    const auto it = EditTarget().cache.find(entry.id);
    if (it == EditTarget().cache.end() || !it->second.loaded) {
        PushToast(L("Failed saving entry to file."));
        return false;
    }

    if (!WritePlaybackFile(outputPath, it->second.facingLeft, it->second.frames)) {
        PushToast(L("Failed saving entry to file."));
        return false;
    }

    PushToast(L("Entry saved to file."));
    return true;
}

bool UnlimitedPlaybackManager::IsReplayMatchActive() const {
    return g_gameVals.pGameMode && g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_ReplayTheater) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        !g_interfaces.player1.IsCharDataNullPtr() &&
        !g_interfaces.player2.IsCharDataNullPtr();
}

bool UnlimitedPlaybackManager::BuildPlaybackFramesFromReplayRange(
    int round,
    int startFrame,
    int endFrameExclusive,
    int recordedPlayer,
    std::vector<char>* outFrames) const {
    if (!outFrames || endFrameExclusive <= startFrame) {
        return false;
    }
    if (recordedPlayer < 0 || recordedPlayer > 1) {
        return false;
    }
    if (round < 0 || round > 2) {
        return false;
    }

    const int frameCount = (std::min)(endFrameExclusive - startFrame, kMaxFramesPerPlayback);
    if (frameCount <= 0) {
        return false;
    }

    char* base = GetBbcfBaseAdress();
    char* replayBase = base + 0x115B470 + 0x8d4;
    char* playerBase = replayBase + (0x7080 * recordedPlayer) + (0xE100 * round);
    outFrames->clear();
    outFrames->reserve(static_cast<size_t>(frameCount) * 2);
    for (int i = 0; i < frameCount; ++i) {
        const int frame = startFrame + i;
        char* recordedInput = playerBase + frame * 2;
        outFrames->push_back(recordedInput[0]);
        outFrames->push_back(recordedInput[1]);
    }
    return true;
}

bool UnlimitedPlaybackManager::PlayEntryNow(size_t idx) {
    InitializeIfNeeded();

    if (idx >= EditTarget().entries.size()) {
        return false;
    }

    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
    if (!inTrainingMatch) {
        PushToast(L("Play now works only during a training match."));
        return false;
    }

    const auto& entry = EditTarget().entries[idx];
    auto it = EditTarget().cache.find(entry.id);
    if (it == EditTarget().cache.end() || !it->second.loaded) {
        PushToast(L("Failed loading entry."));
        return false;
    }

    // Defer the actual playback start to Tick() (the game's own logic-tick hook) instead of
    // firing it here, which runs from the render/Present hook (UI button click). Starting
    // playback off the logic tick can misalign the first sampled frame by one tick relative to
    // the native playback engine, which is enough to break tightly-timed inputs like microdashes.
    m_pendingPlayNowIndex = idx;
    m_pendingPlayNowRequested = true;
    LOG(7, "[UP][diag] PlayEntryNow queued idx=%u\n", static_cast<unsigned int>(idx));
    return true;
}

void UnlimitedPlaybackManager::ExecutePendingPlayNow() {
    if (m_pendingPlayActionRequested) {
        m_pendingPlayActionRequested = false;
        const TriggerType trigger = static_cast<TriggerType>(m_pendingPlayActionTrigger);
        ResolvedAction resolved;
        if (!ResolveTriggerAction(trigger, &resolved, static_cast<int>(m_pendingPlayActionIndex))) {
            PushToast(L("Nothing to play for this trigger."));
        }
        else if (m_runtimeSlotBackupValid || m_runtimeSlotRestorePending) {
            PushToast(L("Something is already playing."));
        }
        else {
            const int frame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0;
            ExecuteResolvedAction(trigger, resolved, frame);
        }
    }
    if (!m_pendingPlayNowRequested) {
        return;
    }
    LOG(7, "[UP][diag] ExecutePendingPlayNow: consuming pending request, idx=%u\n",
        static_cast<unsigned int>(m_pendingPlayNowIndex));
    m_pendingPlayNowRequested = false;

    const size_t idx = m_pendingPlayNowIndex;
    if (idx >= EditTarget().entries.size()) {
        LOG(7, "[UP][diag] ExecutePendingPlayNow: idx out of range (entries=%u)\n",
            static_cast<unsigned int>(EditTarget().entries.size()));
        return;
    }

    const auto& entry = EditTarget().entries[idx];
    auto it = EditTarget().cache.find(entry.id);
    if (it == EditTarget().cache.end() || !it->second.loaded) {
        LOG(7, "[UP][diag] ExecutePendingPlayNow: cache miss/not loaded for entry '%s'\n", entry.name.c_str());
        PushToast(L("Failed loading entry."));
        return;
    }

    std::vector<char> frames = it->second.frames;
    int facingToLoad = it->second.facingLeft ? 1 : 0;
    bool mirrored = false;
    bool currentFacingLeft = false;
    if (TryGetCurrentFacingLeft(&currentFacingLeft) && currentFacingLeft != it->second.facingLeft) {
        mirrored = m_autoMirrorOnSideSwap;
        if (!m_autoMirrorOnSideSwap) {
            facingToLoad = currentFacingLeft ? 1 : 0;
        }
    }

    BackupRuntimeSlotIfNeeded();
    StartRuntimePlayback(frames, facingToLoad);
    m_runtimeSlotRestorePending = true;
    LOG(1, "[UP] PlayEntryNow started entry='%s' frames=%u facing=%d mirrored=%d\n",
        entry.name.c_str(),
        static_cast<unsigned int>(frames.size()),
        facingToLoad,
        mirrored ? 1 : 0);
    PushToast(FormatLocalized("Played: %s%s", entry.name.c_str(), mirrored ? L(" (mirrored)").c_str() : ""));
}

// DEV-ONLY DIAGNOSTIC (compiled out entirely unless DEBUG_LOG_LEVEL is bumped to 7 in logger.h):
// traces raw slot-4 playback stepping (native playback_position + the two bytes it's currently
// reading, plus both players' action/blockstun/hitstun) regardless of whether playback was
// started via "Play Now" or via native menu playback into CF slot 4 - lets us diff both against
// each other frame-by-frame. Useful again any time Unlimited Playback timing is suspected to have
// drifted from native training-menu playback; kept rather than deleted for that reason.
void UnlimitedPlaybackManager::LogSlot4PlaybackDiagnostics() {
#if DEBUG_LOG_LEVEL >= 7
    if (!m_runtimePlaybackManager.playback_control_p || !m_runtimePlaybackManager.active_slot_p ||
        !m_runtimePlaybackManager.bbcf_base_adress) {
        return;
    }

    short control = 0;
    std::memcpy(&control, m_runtimePlaybackManager.playback_control_p, sizeof(short));
    int activeSlot = -1;
    std::memcpy(&activeSlot, m_runtimePlaybackManager.active_slot_p, sizeof(int));

    const bool slot4Active = (control == 3) && (activeSlot == 3); // active_slot is 0-indexed
    if (!slot4Active) {
        if (m_diagSlot4WasActive) {
            LOG(7, "[UP][diag] slot4 playback ended. lastPos=%d\n", m_diagSlot4LastLoggedPosition);
        }
        m_diagSlot4WasActive = false;
        m_diagSlot4LastLoggedPosition = -2;
        return;
    }

    const int position = *reinterpret_cast<int*>(m_runtimePlaybackManager.bbcf_base_adress + 0x13AD940);

    if (!m_diagSlot4WasActive) {
        LOG(7, "[UP][diag] slot4 playback started. viaRuntimeTrigger=%d\n",
            m_runtimeSlotRestorePending ? 1 : 0);
        m_diagSlot4WasActive = true;
    }

    {
        // Log every tick unconditionally (no dedup on position change) - a dedup gate here
        // previously hid whether a position was ever actually observed vs. skipped when it
        // advanced more than once between two samples, which matters for pinning down exactly
        // when each tick's real observation happens relative to position advancement.
        char inputByte = 0;
        char auxByte = 0;
        if (m_runtimePlaybackManager.slots.size() >= 4 &&
            m_runtimePlaybackManager.slots[3].start_of_slot_inputs_p && position >= 0) {
            inputByte = *(m_runtimePlaybackManager.slots[3].start_of_slot_inputs_p + position * 2);
            auxByte = *(m_runtimePlaybackManager.slots[3].start_of_slot_inputs_p + position * 2 + 1);
        }
        const int frame = g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : -1;

        const char* p1Action = "";
        int p1ActionTime = -1, p1Blockstun = -1, p1Hitstun = -1;
        const char* p2Action = "";
        int p2ActionTime = -1, p2Blockstun = -1, p2Hitstun = -1;
        if (!g_interfaces.player1.IsCharDataNullPtr()) {
            const auto* p1 = g_interfaces.player1.GetData();
            p1Action = p1->currentAction;
            p1ActionTime = p1->actionTime;
            p1Blockstun = p1->blockstun;
            p1Hitstun = p1->hitstun;
        }
        if (!TrainingSide::Dummy().IsCharDataNullPtr()) {
            const auto* p2 = g_interfaces.player2.GetData();
            p2Action = p2->currentAction;
            p2ActionTime = p2->actionTime;
            p2Blockstun = p2->blockstun;
            p2Hitstun = p2->hitstun;
        }

        LOG(7, "[UP][diag] frame=%d pbPos=%d input=0x%02X aux=0x%02X | p1=%s t=%d bs=%d hs=%d | p2=%s t=%d bs=%d hs=%d\n",
            frame, position, static_cast<unsigned char>(inputByte), static_cast<unsigned char>(auxByte),
            p1Action, p1ActionTime, p1Blockstun, p1Hitstun,
            p2Action, p2ActionTime, p2Blockstun, p2Hitstun);
        m_diagSlot4LastLoggedPosition = position;
    }
#endif
}

void UnlimitedPlaybackManager::ClearAll() {
    CancelReplayRecording(nullptr);
    m_triggerRuntimeEnabled = false;
    m_mode = Mode_Unlimited;
    EditTarget().entries.clear();
    EditTarget().cache.clear();
    for (int i = 0; i < Trigger_Count; ++i) {
        m_triggers[i].enabled = (i != Trigger_KeyPress && i != Trigger_OnLoop);
        m_triggers[i].cooldownFrames = 1;
        m_triggers[i].lastTriggeredFrame = -999999;
    }
    StopLoop(nullptr);
    ClearLoopCustomSnapshot();
    m_autoMirrorOnSideSwap = true;
    PushToast(L("Unlimited playback config cleared."));
}

bool UnlimitedPlaybackManager::SaveProfile(const std::string& profilePath) {
    std::string p = profilePath;
    if (!IsAbsolutePath(p)) {
        p = JoinPath(GetProfileFolder(), profilePath);
    }
    const size_t slash = p.find_last_of("/\\");
    if (slash != std::string::npos) {
        EnsureDirectoryRecursive(p.substr(0, slash));
    }

    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out.good()) {
        PushToast(L("Failed to save profile."));
        return false;
    }

    out << kProfileFormatKindKey << "=" << kProfileFormatKindValue << "\n";
    out << kProfileFormatVersionKey << "=" << CompatibilityManager::ToString(CompatibilityManager::CurrentProfileVersion()) << "\n";
    out << "version=1\n";
    out << "mode=" << m_mode << "\n";
    out << "selection_mode=" << EditTarget().selectionMode << "\n";
    out << "auto_mirror_side_swap=" << (m_autoMirrorOnSideSwap ? 1 : 0) << "\n";
    for (int i = 0; i < Trigger_Count; ++i) {
        out << "trigger." << TriggerKeyName(static_cast<TriggerType>(i)) << ".enabled=" << (m_triggers[i].enabled ? 1 : 0) << "\n";
        out << "trigger." << TriggerKeyName(static_cast<TriggerType>(i)) << ".cooldown=" << m_triggers[i].cooldownFrames << "\n";
        // keyCode is stored in settings.ini, not in profile files.
    }

    for (const auto& e : EditTarget().entries) {
        out << "entry="
            << e.id << "|"
            << e.name << "|"
            << e.relativePath << "|"
            << (e.enabled ? 1 : 0) << "|"
            << e.weight;
        for (int i = 0; i < Trigger_Count; ++i) {
            out << "|" << (e.triggerEnabled[i] ? 1 : 0);
        }
        out << "\n";

        CachedPlayback playback;
        bool havePlayback = false;
        const auto cacheIt = EditTarget().cache.find(e.id);
        if (cacheIt != EditTarget().cache.end() && cacheIt->second.loaded) {
            playback = cacheIt->second;
            havePlayback = true;
        }

        if (!havePlayback || !playback.loaded) {
            PushToast(FormatLocalized("Profile save failed: entry data missing for '%s'.", e.name.c_str()));
            return false;
        }

        const std::vector<char> serialized = SerializePlaybackBytes(playback.facingLeft, playback.frames);
        out << kEmbeddedEntryDataKey << "="
            << e.id << "|"
            << EncodeHex(serialized) << "\n";
    }

    out.close();
    EditTarget().path = p;
    PushToast(L("Profile saved."));
    return true;
}

CompatibilityManager::Result UnlimitedPlaybackManager::ProbeProfileCompatibility(const std::string& profilePath) const {
    std::string p = profilePath;
    if (!IsAbsolutePath(p)) {
        p = JoinPath(GetProfileFolder(), profilePath);
    }

    CompatibilityManager::FileVersion detected = { 0, 0 };
    bool hasExplicitVersion = false;
    if (!ReadProfileFormatVersion(p, &detected, &hasExplicitVersion)) {
        CompatibilityManager::Result r;
        r.action = CompatibilityManager::Action_Reject;
        r.detected = detected;
        r.current = CompatibilityManager::CurrentProfileVersion();
        r.reason = L("Could not read profile file.");
        r.canForce = false;
        return r;
    }

    return CompatibilityManager::EvaluateProfile(detected);
}

// Reads a library file into `out`, touching no manager state, so a library can be loaded
// for one trigger without disturbing the one the window is editing.
//
// Per-trigger flags a file may carry are handed back through `extras` rather than applied:
// which entries a trigger may use is decided by which library is assigned to it, not by
// flags stored inside the file. Only LoadProfile, which still restores a whole working set,
// has any use for them.
bool UnlimitedPlaybackManager::ParseLibraryFile(const std::string& resolvedPath,
    bool forceLoadIncompatible, PlaybackLibrary* out, LibraryFileExtras* extras) {
    if (!out || !PathExists(resolvedPath)) {
        return false;
    }
    const std::string& p = resolvedPath;

    std::ifstream in(p, std::ios::binary);
    if (!in.good()) {
        PushToast(L("Failed to open profile."));
        return false;
    }

    const CompatibilityManager::Result compatibility = ProbeProfileCompatibility(p);
    if (compatibility.action == CompatibilityManager::Action_Reject) {
        PushToast(FormatLocalized(
            "Profile compatibility rejected (file v%s, code v%s).",
            CompatibilityManager::ToString(compatibility.detected).c_str(),
            CompatibilityManager::ToString(compatibility.current).c_str()));
        return false;
    }
    if (compatibility.action == CompatibilityManager::Action_Confirm && !forceLoadIncompatible) {
        PushToast(FormatLocalized(
            "Profile version mismatch requires confirmation (file v%s, code v%s).",
            CompatibilityManager::ToString(compatibility.detected).c_str(),
            CompatibilityManager::ToString(compatibility.current).c_str()));
        return false;
    }
    std::vector<PlaybackEntry> parsedEntries;
    std::unordered_map<std::string, std::string> embeddedEntryDataHex;
    std::array<TriggerConfig, Trigger_Count> parsedTriggers = m_triggers;
    int parsedSelectionMode = EditTarget().selectionMode;
    bool parsedAutoMirror = m_autoMirrorOnSideSwap;

    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto pos = line.find('=');
        if (pos == std::string::npos) {
            continue;
        }

        const std::string key = Trim(line.substr(0, pos));
        const std::string value = Trim(line.substr(pos + 1));

        if (key == "mode") {
            continue;
        }
        if (key == kProfileFormatVersionKey || key == kProfileFormatKindKey || key == "version") {
            continue;
        }
        if (key == "selection_mode") {
            parsedSelectionMode = std::atoi(value.c_str());
            continue;
        }
        if (key == "auto_mirror_side_swap") {
            parsedAutoMirror = std::atoi(value.c_str()) != 0;
            continue;
        }

        if (StartsWith(key, "trigger.")) {
            auto parts = Split(key, '.');
            if (parts.size() != 3) {
                continue;
            }
            bool ok = false;
            const TriggerType t = ParseTriggerKey(parts[1], &ok);
            if (!ok) {
                continue;
            }
            if (parts[2] == "enabled") {
                parsedTriggers[t].enabled = std::atoi(value.c_str()) != 0;
            } else if (parts[2] == "cooldown") {
                parsedTriggers[t].cooldownFrames = (std::max)(1, std::atoi(value.c_str()));
            } else if (parts[2] == "key") {
                // keyCode lives in settings.ini; silently ignore legacy .key fields in profiles.
            }
            continue;
        }

        if (key == "entry") {
            auto parts = Split(value, '|');
            if (parts.size() < 5) {
                continue;
            }

            PlaybackEntry e;
            e.id = parts[0];
            e.name = parts[1];
            e.relativePath = parts[2];
            e.enabled = std::atoi(parts[3].c_str()) != 0;
            e.weight = static_cast<float>(std::atof(parts[4].c_str()));
            const size_t triggerStartIndex = 5;

            if (e.id.empty()) {
                e.id = MakeEntryId();
            }

            for (int i = 0; i < Trigger_Count; ++i) {
                const size_t idx = triggerStartIndex + static_cast<size_t>(i);
                if (idx < parts.size()) {
                    e.triggerEnabled[i] = std::atoi(parts[idx].c_str()) != 0;
                }
            }
            if (e.weight <= 0.0f) {
                e.weight = 0.01f;
            }
            parsedEntries.push_back(e);
            continue;
        }

        if (key == kEmbeddedEntryDataKey) {
            const size_t split = value.find('|');
            if (split == std::string::npos) {
                continue;
            }
            const std::string entryId = value.substr(0, split);
            const std::string encodedData = value.substr(split + 1);
            if (!entryId.empty() && !encodedData.empty()) {
                embeddedEntryDataHex[entryId] = encodedData;
            }
        }
    }

    std::unordered_map<std::string, CachedPlayback> parsedCache;
    for (const auto& e : parsedEntries) {
        const auto embeddedIt = embeddedEntryDataHex.find(e.id);
        if (embeddedIt == embeddedEntryDataHex.end()) {
            PushToast(FormatLocalized("Profile load failed: embedded playback missing for '%s'.", e.name.c_str()));
            return false;
        }

        std::vector<char> embeddedBytes;
        CachedPlayback playback;
        std::string failureReason;
        if (DecodeHex(embeddedIt->second, &embeddedBytes) &&
            ParsePlaybackBytes(embeddedBytes, &playback, forceLoadIncompatible, &failureReason)) {
            parsedCache[e.id] = playback;
            LOG(1,
                "[UP][DIAG] Parsed profile entry id='%s' name='%s' frameBytes=%u facing=%d digest=0x%08X preview='%s'\n",
                e.id.c_str(),
                e.name.c_str(),
                static_cast<unsigned int>(playback.frames.size()),
                playback.facingLeft ? 1 : 0,
                ComputePlaybackDigest(playback.frames),
                PreviewPlaybackBytes(playback.frames, 16).c_str());
        } else if (!failureReason.empty()) {
            PushToast(FormatLocalized("Profile load failed for '%s': %s", e.name.c_str(), failureReason.c_str()));
            return false;
        } else {
            PushToast(FormatLocalized("Profile load failed for '%s'.", e.name.c_str()));
            return false;
        }
    }

    out->entries = std::move(parsedEntries);
    out->cache = std::move(parsedCache);
    out->selectionMode = parsedSelectionMode;
    out->path = p;
    if (extras) {
        extras->triggers = parsedTriggers;
        extras->autoMirror = parsedAutoMirror;
        extras->valid = true;
    }
    return true;
}

bool UnlimitedPlaybackManager::LoadProfile(const std::string& profilePath, bool forceLoadIncompatible) {
    std::string p = profilePath;
    if (!IsAbsolutePath(p)) {
        p = JoinPath(GetProfileFolder(), profilePath);
    }

    if (!PathExists(p)) {
        return false;
    }

    LOG(1, "[UP][STATE] LoadProfile begin path='%s' force=%d\n", p.c_str(), forceLoadIncompatible ? 1 : 0);
    DebugLogState("LoadProfile begin");

    PlaybackLibrary parsed;
    LibraryFileExtras extras;
    if (!ParseLibraryFile(p, forceLoadIncompatible, &parsed, &extras)) {
        return false;
    }

    EditTarget() = std::move(parsed);
    if (extras.valid) {
        m_triggers = extras.triggers;
    }
    SetMode(Mode_Unlimited);
    SetSelectionMode(EditTarget().selectionMode);
    SetAutoMirrorOnSideSwap(extras.autoMirror);
    const size_t slash = p.find_last_of("/\\");
    if (slash != std::string::npos) {
        m_lastLoadedProfileFolder = p.substr(0, slash);
    } else {
        m_lastLoadedProfileFolder.clear();
    }


    ResetRuntimePlaybackState(true);
    ForceResetTriggers(L("Profile loaded. Trigger runtime synced.").c_str());
    DebugLogState("LoadProfile end");
    return true;
}

std::string UnlimitedPlaybackManager::GetActiveProfilePath() const {
    return EditTarget().path;
}

void UnlimitedPlaybackManager::SetActiveProfilePath(const std::string& path) {
    EditTarget().path = path;
}

std::string UnlimitedPlaybackManager::GetStatusText() const {
    return m_statusText;
}

const std::deque<UnlimitedPlaybackManager::ToastMessage>& UnlimitedPlaybackManager::GetToasts() const {
    return m_toasts;
}

void UnlimitedPlaybackManager::PruneExpiredToasts() {
    const unsigned long long now = GetTickCount64();
    for (auto it = m_toasts.begin(); it != m_toasts.end();) {
        if (!it->sticky && (now - it->createdAtMs) > it->durationMs) {
            it = m_toasts.erase(it);
        } else {
            ++it;
        }
    }
}

void UnlimitedPlaybackManager::PushToast(const std::string& text, unsigned long long durationMs) {
    ToastMessage t;
    t.text = text;
    t.durationMs = durationMs;
    t.createdAtMs = GetTickCount64();
    m_toasts.push_back(t);
    if (m_toasts.size() > 8) {
        m_toasts.pop_front();
    }
    m_statusText = text;
}

void UnlimitedPlaybackManager::PushStickyToast(const std::string& key, const std::string& text) {
    if (key.empty()) {
        return;
    }

    for (auto& toast : m_toasts) {
        if (toast.sticky && toast.key == key) {
            toast.text = text;
            toast.createdAtMs = GetTickCount64();
            toast.durationMs = 0;
            m_statusText = text;
            return;
        }
    }

    ToastMessage t;
    t.key = key;
    t.text = text;
    t.createdAtMs = GetTickCount64();
    t.durationMs = 0;
    t.sticky = true;
    m_toasts.push_back(t);
    if (m_toasts.size() > 8) {
        m_toasts.pop_front();
    }
    m_statusText = text;
}

void UnlimitedPlaybackManager::RemoveStickyToast(const std::string& key) {
    if (key.empty()) {
        return;
    }

    for (auto it = m_toasts.begin(); it != m_toasts.end(); ++it) {
        if (it->sticky && it->key == key) {
            m_toasts.erase(it);
            break;
        }
    }
}

void UnlimitedPlaybackManager::EnsureFolders() {
    EnsureDirectoryRecursive(GetProfileFolder());
}

std::string UnlimitedPlaybackManager::GetLibraryFolder() const {
    return GamePath("BBCF_IM/unlimited_playbacks/library");
}

std::string UnlimitedPlaybackManager::GetProfileFolder() const {
    return GamePath("BBCF_IM/unlimited_playbacks/profiles");
}

std::string UnlimitedPlaybackManager::MakeEntryId() {
    ++m_entrySerial;
    return "entry_" + std::to_string(static_cast<unsigned long long>(::GetTickCount64())) + "_" + std::to_string(m_entrySerial);
}

std::string UnlimitedPlaybackManager::SanitizeFileName(const std::string& input) const {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        if ((c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') ||
            c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "playback";
    }
    return out;
}

std::string UnlimitedPlaybackManager::BuildUniqueRelativePath(const std::string& preferredName) const {
    std::string base = SanitizeFileName(preferredName);
    if (base.size() > 48) {
        base.resize(48);
    }

    int suffix = 0;
    while (true) {
        std::string candidate = base;
        if (suffix > 0) {
            candidate += "_" + std::to_string(suffix);
        }
        candidate += ".playback";
        bool exists = false;
        for (size_t i = 0; i < EditTarget().entries.size(); ++i) {
            if (EditTarget().entries[i].relativePath == candidate) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            return candidate;
        }
        ++suffix;
    }
}

std::string UnlimitedPlaybackManager::EnsureEntryLibraryRelativePath(size_t idx) {
    if (idx >= EditTarget().entries.size()) {
        return "";
    }
    if (EditTarget().entries[idx].relativePath.empty() || IsAbsolutePath(EditTarget().entries[idx].relativePath)) {
        EditTarget().entries[idx].relativePath = BuildUniqueRelativePath(EditTarget().entries[idx].name.empty() ? "playback" : EditTarget().entries[idx].name);
    }
    return EditTarget().entries[idx].relativePath;
}

bool UnlimitedPlaybackManager::ReadPlaybackFile(const std::string& fullPath, CachedPlayback* out, bool forceLoadIncompatible) {
    std::ifstream file(fullPath, std::ios::binary);
    if (!file.good()) {
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    file.seekg(0, std::ios::beg);

    if (size <= 1) {
        return false;
    }

    std::vector<char> data(static_cast<size_t>(size));
    file.read(&data[0], size);
    if (!file.good() && !file.eof()) {
        return false;
    }

    std::string failureReason;
    const bool ok = ParsePlaybackBytes(data, out, forceLoadIncompatible, &failureReason);
    if (!ok && !failureReason.empty()) {
        PushToast(failureReason);
    }
    return ok;
}

bool UnlimitedPlaybackManager::WritePlaybackFile(const std::string& fullPath, bool facingLeft, const std::vector<char>& frames) {
    const size_t slash = fullPath.find_last_of("/\\");
    if (slash != std::string::npos) {
        EnsureDirectoryRecursive(fullPath.substr(0, slash));
    }

    std::ofstream out(fullPath, std::ios::binary | std::ios::trunc);
    if (!out.good()) {
        return false;
    }

    const std::vector<char> serialized = SerializePlaybackBytes(facingLeft, frames);
    if (!serialized.empty()) {
        out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    }

    return out.good();
}

bool UnlimitedPlaybackManager::TryFireTrigger(TriggerType trigger, int currentFrame) {
    auto& config = m_triggers[trigger];

    // Why a trigger did not fire, logged only when the reason changes. Every one of these
    // was previously a silent return, which is why a dead trigger gave nothing to go on.
    const char* reject = nullptr;
    if (!config.enabled) {
        reject = "not armed";
    } else if ((currentFrame - config.lastTriggeredFrame) < (std::max)(1, config.cooldownFrames)) {
        reject = "cooling down";
    } else if (config.pendingActionFrame >= 0) {
        // Firing again would replace the action that is still waiting out its delay.
        reject = "an action is still waiting on its delay";
    } else if (Settings::settingsIni.triggerTimingProbe) {
        // The probe owns the dummy's inputs; a trigger firing on top would corrupt both.
        reject = "the trigger timing probe is on (settings.ini TriggerTimingProbe)";
    } else if (m_runtimeSlotBackupValid || m_runtimeSlotRestorePending) {
        reject = "a CF slot is still borrowed";
    }
    static const char* lastReject[Trigger_Count] = {};
    if (lastReject[trigger] != reject) {
        lastReject[trigger] = reject;
        LOG(1, "[UP][GATE] %s: %s\n", TriggerDisplayName(trigger),
            reject ? reject : "clear, waiting on its condition");
    }
    if (reject) {
        return false;
    }

    bool shouldFire = false;
    switch (trigger) {
    // ConsumePress, not WasPressed: this runs from a game-frame hook, which can tick more
    // than once per rendered frame, and one press must fire the trigger once.
    case Trigger_KeyPress: shouldFire = m_keyPressTriggerArmed &&
        HotkeyManager::ConsumePress(HotkeyManager::Hotkey_UnlimitedPlaybackTrigger); break;
    case Trigger_Wakeup: shouldFire = ShouldTriggerWakeup(); break;
    case Trigger_Gap: shouldFire = ShouldTriggerGap(); break;
    case Trigger_OnBlock: shouldFire = ShouldTriggerOnBlock(); break;
    case Trigger_OnHit: shouldFire = ShouldTriggerOnHit(); break;
    case Trigger_OnHitRecovery: shouldFire = ShouldTriggerOnHitRecovery(); break;
    case Trigger_ThrowTech: shouldFire = ShouldTriggerThrowTech(); break;
    default: break;
    }

    if (!shouldFire) {
        return false;
    }

    LOG(1, "[UP] Trigger condition met: %s\n", TriggerDisplayName(trigger));
    PushToast(FormatLocalized("Trigger detected: %s", TriggerDisplayName(trigger)));
    m_triggerEvents[trigger].detected = true;
    // Trace the frames the inputs land on, whichever trigger it was.
    m_traceFramesLeft = 12;

    // The action is picked now and waits out whatever is left of its delay (a late delay,
    // or the difference between its delay and the earliest one on the trigger) as a pending
    // action, which also starts the cooldown: the trigger must not re-detect while it waits.
    return StartResolvedAction(trigger, currentFrame);
}

int UnlimitedPlaybackManager::TriggerLead(TriggerType trigger) const {
    if (!DummyActionManager::CanFireEarly(trigger)) {
        return 0;
    }
    return ActionDelay::Lead(DummyActionManager::Instance().EarliestTimingDelay(trigger));
}

void UnlimitedPlaybackManager::ProcessPendingActionDelays(int currentFrame) {
    for (int i = 0; i < Trigger_Count; ++i) {
        TriggerConfig& config = m_triggers[i];
        if (config.pendingActionFrame < 0 || currentFrame < config.pendingActionFrame) {
            continue;
        }
        const TriggerType trigger = static_cast<TriggerType>(i);
        const int index = config.pendingActionIndex;
        const void* owner = config.pendingActionOwner;
        config.pendingActionFrame = -1;
        config.pendingActionIndex = -1;
        config.pendingActionOwner = nullptr;

        // Disarmed mid-countdown: drop it rather than play something the trigger is no longer set to.
        if (!config.enabled) {
            continue;
        }
        // The dummy the action was picked for has to still be the dummy: a side swap or a
        // replay takeover during the wait would otherwise send one character to a state
        // looked up in someone else's script, or feed inputs to the wrong side.
        if (TrainingSide::Dummy().IsCharDataNullPtr()
            || static_cast<const void*>(TrainingSide::Dummy().GetData()) != owner) {
            LOG(1, "[UP] Dropped delayed action #%d on '%s': the dummy changed while it waited.\n",
                index + 1, TriggerDisplayName(trigger));
            continue;
        }
        // Resolved again rather than kept from the moment it was picked, for the reasons on
        // TriggerConfig::pendingActionIndex.
        ResolvedAction resolved;
        if (!ResolveTriggerAction(trigger, &resolved, index)) {
            LOG(1, "[UP] Dropped delayed action #%d on '%s': it no longer resolves to anything.\n",
                index + 1, TriggerDisplayName(trigger));
            continue;
        }
        resolved.delayFrames = 0;
        resolved.timingApplied = true;
        if (!ExecuteResolvedAction(trigger, resolved, currentFrame)) {
            LOG(1, "[UP] Dropped delayed action '%s' on '%s': it could not start (is a CF slot still borrowed?).\n",
                resolved.name.c_str(), TriggerDisplayName(trigger));
            continue;
        }
        LOG(1, "[UP] Delayed action '%s' played on '%s'.\n",
            resolved.name.c_str(), TriggerDisplayName(trigger));
    }
}

bool UnlimitedPlaybackManager::ForceDummyAnimation(const scrState* state) {
    if (!state || !state->addr || TrainingSide::Dummy().IsCharDataNullPtr()) {
        return false;
    }
    auto* dummy = TrainingSide::Dummy().GetData();
    memcpy(&(dummy->nextScriptLineLocationInMemory), &(state->addr), 4);
    dummy->frameCounterCurrentSprite = dummy->frameLengthCurrentSprite2 - 1;
    return true;
}

// Preview one animation immediately. Deliberately not routed through StartResolvedAction: that
// belongs to a trigger, updates its bookkeeping and reads its configured action. This is the bare
// script jump - the same pair of writes the animation branch of StartResolvedAction performs - so
// picking a move in the animation config window can show it without saving anything first.
bool UnlimitedPlaybackManager::PlayAnimationNow(scrState* state) {
    if (!ForceDummyAnimation(state)) {
        return false;
    }

    LOG(1, "[UP] Previewed animation '%s' on the dummy.\n", state->name.c_str());
    PushToast(FormatLocalized("Playing: %s", ScrStateNames::Display(state->name).c_str()));
    return true;
}

bool UnlimitedPlaybackManager::StartResolvedAction(TriggerType trigger, int currentFrame) {
    ResolvedAction resolved;
    if (!ResolveTriggerAction(trigger, &resolved)) {
        LOG(1, "[UP] Trigger '%s' fired but resolved to nothing: actions=%u\n",
            TriggerDisplayName(trigger),
            static_cast<unsigned int>(DummyActionManager::Instance().Get(trigger).actions.size()));
        PushToast(L("Nothing to play for this trigger."));
        return false;
    }

    // When it plays. The condition was caught `lead` frames before the delay-0 moment (fewer
    // if the state was shorter than that); the action waits until its own delay comes round.
    const DummyActionManager& actions = DummyActionManager::Instance();
    const DummyActionManager::Trigger& slot = actions.Get(trigger);
    if (resolved.actionIndex >= 0 && static_cast<size_t>(resolved.actionIndex) < slot.actions.size()) {
        const DummyActionManager::Action& action = slot.actions[static_cast<size_t>(resolved.actionIndex)];
        const int configured = actions.EffectiveDelay(trigger, action);
        const int timing = ActionDelay::ForTiming(configured, DummyActionManager::HeldForActionable(action));
        const int lead = TriggerLead(trigger);
        const int toActionable = DummyActionManager::CanFireEarly(trigger)
            ? m_triggerEvents[trigger].framesToActionable : 0;
        resolved.delayFrames = ActionDelay::Wait(lead, toActionable, timing);
        resolved.timingApplied = true;
        LOG(1, "[UP][TIMING] %s: action #%d '%s' delay %d (%s), lead %d, %d frame(s) to actionable; caught on game frame %d, starts in %d frame(s), first input on game frame %d\n",
            TriggerDisplayName(trigger), resolved.actionIndex + 1, resolved.name.c_str(), configured,
            action.delayOverride ? "own" : "trigger", lead, toActionable, currentFrame,
            resolved.delayFrames, currentFrame + resolved.delayFrames + 1);
    }
    return ExecuteResolvedAction(trigger, resolved, currentFrame);
}

bool UnlimitedPlaybackManager::PlayActionNow(TriggerType trigger, size_t actionIndex) {
    InitializeIfNeeded();
    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
    if (!inTrainingMatch) {
        PushToast(L("Play now works only during a training match."));
        return false;
    }
    if (actionIndex >= DummyActionManager::Instance().Get(trigger).actions.size()) {
        return false;
    }
    m_pendingPlayActionTrigger = static_cast<int>(trigger);
    m_pendingPlayActionIndex = actionIndex;
    m_pendingPlayActionRequested = true;
    return true;
}

// Lights the action's row in the panel. Stamped both when a delayed action is picked and when
// it plays, so the row shows which one was chosen and then when it actually went.
void UnlimitedPlaybackManager::MarkActionFired(TriggerConfig& config, int actionIndex) {
    if (actionIndex < 0) {
        return;
    }
    config.lastFiredActionIndex = actionIndex;
    config.lastFiredActionMs = GetTickCount64();
}

bool UnlimitedPlaybackManager::ExecuteResolvedAction(TriggerType trigger, ResolvedAction& resolved,
    int currentFrame) {
    TriggerConfig& config = m_triggers[trigger];

    // Only the playback sources have frames. An animation or a burst carries a script state
    // instead, so checking for frames before the animation branch below rejected every one
    // of them - which is what made animations and burst look completely broken.
    if (!resolved.animation && resolved.frames.empty()) {
        LOG(1, "[UP] Trigger '%s' resolved to an empty frame buffer (%s)\n",
            TriggerDisplayName(trigger), resolved.sourceLabel);
        return false;
    }

    // An animation forces the dummy's state on the spot: unlike inputs, nothing buffers it until
    // the game allows a move. Fired early (a negative trigger delay, which is for buffered
    // inputs), it played in the middle of a tech's hop - the dummy hopped and attacked in the
    // air. So it waits for the frame before the first actionable one (forced now, it starts on
    // that frame), the way a perfectly buffered reversal comes out. A late delay still counts.
    if (resolved.animation && !resolved.viaActionOverride && resolved.actionIndex >= 0 && !resolved.timingApplied) {
        const int toActionable = m_triggerEvents[trigger].framesToActionable;
        if (toActionable > 1) {
            LOG(1, "[UP] Animation '%s' on '%s' held %d frame(s) for the first actionable frame\n",
                resolved.name.c_str(), TriggerDisplayName(trigger), toActionable - 1);
            resolved.delayFrames += toActionable - 1;
        }
    }

    // What is left of the action's delay, whatever its source (StartResolvedAction works it
    // out); the action is resolved again and played by ProcessPendingActionDelays.
    if (resolved.delayFrames > 0 && resolved.actionIndex >= 0) {
        if (TrainingSide::Dummy().IsCharDataNullPtr()) {
            return false;
        }
        config.pendingActionFrame = currentFrame + resolved.delayFrames;
        config.pendingActionIndex = resolved.actionIndex;
        config.pendingActionOwner = static_cast<const void*>(TrainingSide::Dummy().GetData());
        config.lastTriggeredFrame = currentFrame;
        config.lastFiredMs = GetTickCount64();
        m_triggerEvents[trigger].fired = true;
        MarkActionFired(config, resolved.actionIndex);
        LOG(1, "[UP] Trigger queued %s '%s' in %d frame(s) trigger='%s'\n",
            resolved.sourceLabel, resolved.name.c_str(), resolved.delayFrames, TriggerDisplayName(trigger));
        PushToast(FormatLocalized("Triggered [%s]: %s in %df",
            TriggerDisplayName(trigger), resolved.name.c_str(), resolved.delayFrames));
        return true;
    }

    // An animation is not inputs: it forces the dummy's script straight to a state, so it
    // borrows no CF slot and needs no mirroring - a script state has no handedness.
    if (resolved.animation) {
        if (TrainingSide::Dummy().IsCharDataNullPtr()) {
            return false;
        }
        auto* p2 = TrainingSide::Dummy().GetData();
        if (resolved.viaActionOverride) {
            // The game reads this and performs the action itself, which is what makes a
            // burst come out of hitstun rather than being cut short by it.
            memcpy(&(p2->set_action_override), &(resolved.animation->name[0]), 20);
            if (resolved.animation->name.find("Burst") != std::string::npos) {
                m_burstOverrideStartFrame = currentFrame;
                m_burstOverrideUntilFrame = currentFrame + 60;
                m_burstOverrideReasserts = 0;
            }
        }
        else {
            ForceDummyAnimation(resolved.animation);
        }
        config.lastTriggeredFrame = currentFrame;
        config.lastFiredMs = GetTickCount64();
        m_triggerEvents[trigger].fired = true;
        MarkActionFired(config, resolved.actionIndex);
        LOG(1, "[UP] Trigger forced animation '%s' trigger='%s'\n",
            resolved.name.c_str(), TriggerDisplayName(trigger));
        PushToast(FormatLocalized("Triggered [%s]: %s",
            TriggerDisplayName(trigger), resolved.name.c_str()));
        return true;
    }

    // Only the playback sources borrow a slot, so the check belongs here rather than
    // blocking an animation that needs no slot at all.
    if (m_runtimeSlotBackupValid || m_runtimeSlotRestorePending) {
        return false;
    }

    // Mirroring is the game's own: it flips a buffer whose stored facing differs from the
    // side being played on. So "mirror" means leave the stored facing alone, and "do not
    // mirror" means overwrite it with the current side so it plays literally.
    int facingToLoad = resolved.facingLeft ? 1 : 0;
    bool mirrored = false;
    bool currentFacingLeft = false;
    if (TryGetCurrentFacingLeft(&currentFacingLeft) && currentFacingLeft != resolved.facingLeft) {
        mirrored = config.autoMirror;
        if (!config.autoMirror) {
            facingToLoad = currentFacingLeft ? 1 : 0;
        }
    }

    BackupRuntimeSlotIfNeeded();
    StartRuntimePlayback(resolved.frames, facingToLoad);
    m_runtimeSlotRestorePending = true;
    config.lastFiredMs = GetTickCount64();
    m_triggerEvents[trigger].fired = true;
    MarkActionFired(config, resolved.actionIndex);
    LOG(1, "[UP] Trigger started source='%s' name='%s' trigger='%s' frames=%u facing=%d mirrored=%d\n",
        resolved.sourceLabel,
        resolved.name.c_str(),
        TriggerDisplayName(trigger),
        static_cast<unsigned int>(resolved.frames.size()),
        facingToLoad,
        mirrored ? 1 : 0);

    config.lastTriggeredFrame = currentFrame;
    PushToast(FormatLocalized("Triggered [%s]: %s%s",
        TriggerDisplayName(trigger),
        resolved.name.c_str(),
        mirrored ? L(" (mirrored)").c_str() : ""));
    return true;
}

// Turns whatever a trigger is set to into frames the runtime can play.
//
// This is the point of folding the three old systems together: a recorded playback, a typed
// notation, a file and a CF slot all end up as the same thing - a frame buffer handed to
// StartRuntimePlayback - so only one of them needs to know anything about triggers. Animation
// is the exception and does not come through here at all: it forces a script state rather
// than feeding inputs, so it stays with the dummy-action tick that already knows how.
bool UnlimitedPlaybackManager::ResolveTriggerAction(TriggerType trigger, ResolvedAction* out,
    int actionIndex) {
    if (!out) {
        return false;
    }
    DummyActionManager& actions = DummyActionManager::Instance();
    const DummyActionManager::Action* picked = nullptr;
    if (actionIndex >= 0) {
        const DummyActionManager::Trigger& slot = actions.Get(trigger);
        if (static_cast<size_t>(actionIndex) >= slot.actions.size()) {
            return false;
        }
        picked = &slot.actions[static_cast<size_t>(actionIndex)];
    }
    else {
        // The trigger's own picking order over the actions that are on and runnable - what
        // a Playback Library used to do between its entries, done here between actions of
        // any kind.
        picked = actions.Pick(trigger);
    }
    if (!picked) {
        return false;
    }
    const DummyActionManager::Action& action = *picked;
    {
        const DummyActionManager::Trigger& slot = actions.Get(trigger);
        out->actionIndex = static_cast<int>(picked - slot.actions.data());
    }
    // When it plays is the caller's to say: a trigger firing times it from the action's
    // delay (StartResolvedAction), a "play now" plays it now.
    out->delayFrames = 0;

    switch (action.source) {
    case DummyActionManager::Source_Recording:
    {
        // A copy of a recording slot, taken when the action was added, so it plays the
        // same whatever has been recorded since.
        if (action.recordingFrames.empty()) {
            return false;
        }
        out->frames = action.recordingFrames;
        out->facingLeft = action.recordingFacingLeft;
        out->name = action.recordingName.empty()
            ? FormatLocalized("CF slot %d", action.cfSlot) : action.recordingName;
        out->sourceLabel = "recording";
        return true;
    }

    case DummyActionManager::Source_Notation:
    {
        if (action.notationFrames.empty()) {
            return false;
        }
        out->frames = action.notationFrames;
        // Notation is authored as if facing RIGHT, so "6" is toward the opponent. Reporting
        // it as facing-right is what lets the existing mirror path do its job: the game
        // flips a buffer whose recorded facing differs from the current one, which is how
        // recorded playbacks work on either side.
        //
        // Reporting the dummy's own facing here instead - which this did at first - meant
        // the facings never differed, so nothing was ever mirrored and the motion came out
        // reversed for a left-facing dummy.
        out->facingLeft = false;
        out->name = action.notation;
        out->sourceLabel = "notation";
        return true;
    }

    case DummyActionManager::Source_File:
    {
        if (action.filePath.empty()) {
            return false;
        }
        CachedPlayback playback;
        // Forced: a trigger firing mid-lab is the wrong moment to refuse over a version
        // mismatch the user already accepted when they picked the file.
        if (!ReadPlaybackFile(action.filePath, &playback, true) || !playback.loaded) {
            return false;
        }
        out->frames = playback.frames;
        out->facingLeft = playback.facingLeft;
        out->name = action.fileName;
        out->sourceLabel = "file";
        return true;
    }

    case DummyActionManager::Source_Burst:
    {
        // Replaces the old "Burst on hit" toggle. Ground and air bursts are separate states,
        // picked the same way that code picked them.
        if (TrainingSide::Dummy().IsCharDataNullPtr()) {
            return false;
        }
        if (TrainingSide::Dummy().states.empty()) {
            // Nothing has parsed the dummy's script yet. ScrWindow::DummyFeaturesInUse
            // reports burst as needing it, so this is a frame or two at match start rather
            // than a permanent state - say so once instead of silently doing nothing.
            static bool warned = false;
            if (!warned) {
                warned = true;
                LOG(1, "[UP] Burst is armed but the dummy's script is not parsed yet.\n");
            }
            return false;
        }
        const bool airborne = TrainingSide::Dummy().GetData()->position_y > 0;
        const char* wanted = airborne ? "CmnActAirBurstBegin" : "CmnActBurstBegin";
        for (scrState* state : TrainingSide::Dummy().states) {
            if (state && state->name == wanted) {
                out->animation = state;
                out->viaActionOverride = true;
                out->name = state->name;
                out->sourceLabel = "burst";
                return true;
            }
        }
        return false;
    }

    case DummyActionManager::Source_Animation:
    {
        if (action.animations.empty()) {
            return false;
        }
        // The pointers belong to whichever dummy they were last matched against. The re-match
        // after a side swap runs from the overlay's tick, not this one, so for a frame they
        // can still point into the other character's script - refuse rather than use them.
        if (!actions.AnimationsResolvedFor(TrainingSide::Dummy().GetData())) {
            LOG(1, "[UP] Animation on '%s' skipped: its moves are not matched against this dummy yet.\n",
                TriggerDisplayName(trigger));
            return false;
        }
        // More than one and the dummy picks at random, which is what the old panel did for
        // the four triggers it supported.
        const size_t pick = action.animations.size() == 1
            ? 0 : (static_cast<size_t>(std::rand()) % action.animations.size());
        scrState* state = action.animations[pick];
        if (!state) {
            return false;
        }
        out->animation = state;
        out->name = state->name;
        out->sourceLabel = "animation";
        return true;
    }

    case DummyActionManager::Source_CfSlot:
    {
        if (action.cfSlot < 1 || action.cfSlot > 4) {
            return false;
        }
        std::vector<char> frames;
        bool facingLeft = false;
        // While the runtime has a slot borrowed it holds our own temporary playback, not
        // whatever the user recorded, so ask for the backup first - same order as
        // CaptureSlotToLibrary.
        if (!TryReadBorrowedSlot(action.cfSlot, &frames, &facingLeft)) {
            PlaybackSlot pslot(action.cfSlot);
            frames = pslot.get_slot_buffer_raw();
            facingLeft = pslot.get_facing_direction() != 0;
        }
        if (frames.empty()) {
            return false;
        }
        out->frames = std::move(frames);
        out->facingLeft = facingLeft;
        out->name = FormatLocalized("CF slot %d", action.cfSlot);
        out->sourceLabel = "cf slot";
        return true;
    }

    default:
        break;
    }
    return false;
}

// The loop's start/stop key. Deliberately separate from ProcessLoopTick: this has to be
// polled while the loop is NOT running, which is the whole point of a start key. It used to
// sit at the top of ProcessLoopTick, and once that was gated on the loop actually running -
// so a configured loop would stop hijacking every other trigger - the loop could no longer
// be started at all.
void UnlimitedPlaybackManager::ProcessLoopHotkey(int currentFrame) {
    if (!HotkeyManager::ConsumePress(HotkeyManager::Hotkey_UnlimitedPlaybackLoop)) {
        return;
    }
    if (m_loopActive) {
        StopLoop(L("Playback loop stopped.").c_str());
    } else {
        StartLoop(currentFrame);
    }
}

void UnlimitedPlaybackManager::ProcessLoopTick(int currentFrame) {
    if (m_loopNativeResetPulseActive) {
        NeutralizeNativeTrainingResetDirections(static_cast<LoopResetMode>(m_loopRestartMode));
        if (m_loopNativeResetHoldTicksLeft > 0) {
            --m_loopNativeResetHoldTicksLeft;
            return;
        }
        ReleaseNativeTrainingResetCombo();
        // Reset combo released; give the game time to finish the training reset (which can
        // also roll the frame counter back) before auto-capturing the position snapshot.
        m_loopPositionSetupSettleTicksLeft = kLoopNativeResetSettleFrames;
    }

    if (!m_loopActive) {
        return;
    }

    if (m_loopPhase == LoopPhase_PositionSetup) {
        ProcessLoopPositionSetup(currentFrame);
        return;
    }

    if (m_loopPhase == LoopPhase_Setup) {
        if (!m_loopRestartAppliedForCycle) {
            ApplyLoopRestart();
            if (m_loopNativeResetPulseActive) {
                return;
            }
            m_loopRestartAppliedForCycle = true;
            m_loopPhaseStartFrame = currentFrame;
        }
        // Every cycle, the first included (it starts already at the reset position, without a
        // restart): frozen like a save-state load, so no frame runs and nothing is buffered.
        // TickLoopSetupFreeze counts the time down and lets the game go.
        const bool freezeSetup = Settings::settingsIni.unlimitedPlaybackLoopSetupFreeze && LoopSecondsToFrames(m_loopSetupSeconds) > 0;
        if (freezeSetup && !m_loopSetupFreezeActive && !m_loopSetupFreezeDone) {
            m_loopSetupFreezeActive = true;
            m_loopSetupFreezeStartMs = GetTickCount64();
            g_gameVals.isFrameFrozen = true;
            LOG(1, "[UP] Loop setup: game frozen for %.2f s at frame %d\n", m_loopSetupSeconds, currentFrame);
            return;
        }
        if (m_loopSetupFreezeActive) {
            return;
        }
        const bool setupOver = freezeSetup
            ? m_loopSetupFreezeDone
            : (currentFrame - m_loopPhaseStartFrame) >= LoopSecondsToFrames(m_loopSetupSeconds);
        if (setupOver) {
            m_loopSetupFreezeDone = false;
            if (TryStartLoopPlayback()) {
                m_loopPhase = LoopPhase_Playing;
                m_loopPhaseStartFrame = currentFrame;
            } else {
                StopLoop(L("Playback loop stopped: no eligible playback.").c_str());
            }
        }
        return;
    }

    if (m_loopPhase == LoopPhase_Playing) {
        ObserveLoopPlaybackActionState();
        if (!m_runtimeSlotRestorePending && !m_runtimeSlotBackupValid) {
            if (m_loopPlaybackInputEndedFrame < 0) {
                m_loopPlaybackInputEndedFrame = currentFrame;
            }
            if (IsLoopPlaybackAnimationComplete(currentFrame)) {
                m_loopPhase = LoopPhase_Ending;
                m_loopPhaseStartFrame = currentFrame;
            }
        }
        return;
    }

    if (m_loopPhase == LoopPhase_Ending) {
        if ((currentFrame - m_loopPhaseStartFrame) >= LoopSecondsToFrames(m_loopEndingSeconds)) {
            m_loopPhase = LoopPhase_Setup;
            m_loopPhaseStartFrame = currentFrame;
            m_loopRestartAppliedForCycle = false;
        }
    }
}

bool UnlimitedPlaybackManager::CanBuildSnapshotApparatusHere() const {
    // See RunDeferredSetup. Building one while we are inside the game's frame update is
    // what crashed the loop; every other caller (the overlay's own draw pass, and
    // RunDeferredSetup) is fine.
    if (m_inHookTick) {
        m_loopSnapshotPrepareRequested = true;
        return false;
    }
    return true;
}

void UnlimitedPlaybackManager::RunDeferredSetup() {
    // Read from disk here rather than at construction: this is the overlay's phase, so file
    // IO is fine, and it happens before anything can fire.
    DummyActionManager::Instance().EnsureLoaded();

    const bool inTrainingMatch =
        g_gameVals.pGameMode && g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        !g_interfaces.player1.IsCharDataNullPtr() &&
        !g_interfaces.player2.IsCharDataNullPtr();

    if (!inTrainingMatch) {
        // Nothing to prepare, and a request must not survive to fire a loop at some
        // unrelated later moment.
        m_loopSnapshotPrepareRequested = false;
        m_loopStartRequested = false;
        return;
    }

    if (m_loopSnapshotPrepareRequested) {
        m_loopSnapshotPrepareRequested = false;
        EnsureLoopSnapshotApparatus(true);
    }

    if (m_loopStartRequested && m_loopSnapshotApparatus) {
        m_loopStartRequested = false;
        StartLoop(g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : 0);
    }
}

void UnlimitedPlaybackManager::StartLoop(int currentFrame) {
    if (!TriggerHasSomethingToPlay(Trigger_OnLoop)) {
        PushToast(L("Playback loop not started: no eligible playback."));
        return;
    }
    if (m_loopRestartLabState &&
        m_loopRestartMode == LoopReset_Custom &&
        !IsLoopSnapshotReadyForMode(LoopReset_Custom)) {
        PushToast(L("Playback loop not started: custom snapshot missing."));
        return;
    }

    // The snapshot apparatus cannot be built from here. Its constructor NOPs three sites in
    // the game and calls the game's own network init, and Tick() - which is where a loop
    // hotkey arrives - runs from inside the naked asm hook GetFrameCounter(), between its
    // pushad and popad, mid-frame. Calling that init from there killed the game twice.
    //
    // So ask for it and start once it exists: RunDeferredSetup builds it from the overlay,
    // after the windows are drawn, which is the phase the training save states use and the
    // only one this has ever been safely entered from.
    if (m_loopRestartLabState && !EnsureLoopSnapshotApparatus(true)) {
        m_loopStartRequested = true;
        PushToast(L("Preparing the lab snapshot for the loop..."));
        return;
    }

    ResetRuntimePlaybackState(false);
    m_loopActive = true;
    m_loopRestartAppliedForCycle = false;
    ResetLoopPlaybackCompletionState();
    if (m_loopRestartLabState &&
        m_loopRestartMode != LoopReset_Custom &&
        !IsLoopSnapshotReadyForMode(m_loopRestartMode)) {
        BeginLoopPositionSetup(currentFrame);
    } else {
        m_loopPhase = LoopPhase_Setup;
        m_loopPhaseStartFrame = currentFrame;
    }
    PushToast(L("Playback loop started."));
}

void UnlimitedPlaybackManager::BeginLoopPositionSetup(int currentFrame) {
    ClearLoopCustomSnapshot();
    m_loopPhase = LoopPhase_PositionSetup;
    m_loopPhaseStartFrame = currentFrame;
    m_loopPositionSetupSettleTicksLeft = -1;
    PushStickyToast(kLoopPositionSetupToastKey, L("Setting up loop reset position - inputs are overridden for a moment..."));
    LOG(1, "[UP] Loop position setup started (mode=%d).\n", m_loopRestartMode);
    StartNativeTrainingResetCombo(static_cast<LoopResetMode>(m_loopRestartMode));
}

void UnlimitedPlaybackManager::ProcessLoopPositionSetup(int currentFrame) {
    if (m_loopPositionSetupSettleTicksLeft < 0) {
        // Still holding the forced reset combo; the pulse block at the top of
        // ProcessLoopTick releases it and starts the settle countdown.
        return;
    }
    if (m_loopPositionSetupSettleTicksLeft > 0) {
        --m_loopPositionSetupSettleTicksLeft;
        return;
    }

    m_loopPositionSetupSettleTicksLeft = -1;
    RemoveStickyToast(kLoopPositionSetupToastKey);
    if (!CaptureLoopSnapshotInternal()) {
        StopLoop(L("Playback loop stopped: reset position snapshot failed.").c_str());
        return;
    }
    m_loopSnapshotSourceMode = m_loopRestartMode;
    LOG(1, "[UP] Loop position setup complete (mode=%d); snapshot captured.\n", m_loopRestartMode);
    PushToast(L("Loop reset position saved."));
    // We are already sitting at the reset position, so skip this first cycle's restore.
    m_loopPhase = LoopPhase_Setup;
    m_loopPhaseStartFrame = currentFrame;
    m_loopRestartAppliedForCycle = true;
}

void UnlimitedPlaybackManager::EndLoopSetupFreeze() {
    if (!m_loopSetupFreezeActive) {
        return;
    }
    m_loopSetupFreezeActive = false;
    g_gameVals.isFrameFrozen = false;
}

void UnlimitedPlaybackManager::TickLoopSetupFreeze() {
    if (!m_loopSetupFreezeActive) {
        return;
    }
    const bool inTraining = g_gameVals.pGameMode && g_gameVals.pGameState &&
        *g_gameVals.pGameMode == GameMode_Training && *g_gameVals.pGameState == GameState_InMatch;
    if (!m_loopActive || m_loopPhase != LoopPhase_Setup || !inTraining) {
        EndLoopSetupFreeze();
        return;
    }
    if (GetTickCount64() - m_loopSetupFreezeStartMs >= (unsigned long long)(m_loopSetupSeconds * 1000.0f)) {
        EndLoopSetupFreeze();
        m_loopSetupFreezeDone = true;   // the next game frame starts the playback
        LOG(1, "[UP] Loop setup: unfrozen after %llu ms at frame %d\n", GetTickCount64() - m_loopSetupFreezeStartMs,
            g_gameVals.pFrameCount ? *g_gameVals.pFrameCount : -1);
    }
}

void UnlimitedPlaybackManager::StopLoop(const char* reason) {
    // A start still waiting for its snapshot must not fire after the user has stopped.
    m_loopStartRequested = false;
    EndLoopSetupFreeze();
    m_loopSetupFreezeDone = false;
    const bool wasActive = m_loopActive;
    const bool inTrainingMatch =
        g_gameVals.pGameMode &&
        g_gameVals.pGameState &&
        (*g_gameVals.pGameMode == GameMode_Training) &&
        (*g_gameVals.pGameState == GameState_InMatch) &&
        (GetGameSceneStatus() >= GameSceneStatus_Running) &&
        !TrainingSide::Dummy().IsCharDataNullPtr();
    if (inTrainingMatch) {
        ResetRuntimePlaybackState(false);
    }
    m_loopActive = false;
    m_loopPhase = LoopPhase_Idle;
    m_loopPhaseStartFrame = -1;
    m_loopRestartAppliedForCycle = false;
    m_loopPositionSetupSettleTicksLeft = -1;
    RemoveStickyToast(kLoopPositionSetupToastKey);
    ResetLoopPlaybackCompletionState();
    ReleaseNativeTrainingResetCombo();
    if (wasActive && reason && reason[0] != '\0') {
        PushToast(reason);
    }
}

bool UnlimitedPlaybackManager::TryStartLoopPlayback() {
    // On Loop is a trigger like any other, so it resolves through the same path: whatever
    // the loop is set to - a library, a notation, a file, a slot - arrives here as frames.
    ResolvedAction resolved;
    if (!ResolveTriggerAction(Trigger_OnLoop, &resolved)) {
        return false;
    }

    int facingToLoad = resolved.facingLeft ? 1 : 0;
    bool mirrored = false;
    bool currentFacingLeft = false;
    if (TryGetCurrentFacingLeft(&currentFacingLeft) && currentFacingLeft != resolved.facingLeft) {
        mirrored = m_autoMirrorOnSideSwap;
        if (!m_autoMirrorOnSideSwap) {
            facingToLoad = currentFacingLeft ? 1 : 0;
        }
    }

    BackupRuntimeSlotIfNeeded();
    StartRuntimePlayback(resolved.frames, facingToLoad);
    m_runtimeSlotRestorePending = true;
    ResetLoopPlaybackCompletionState();
    PushToast(FormatLocalized("Loop played: %s%s",
        resolved.name.c_str(),
        mirrored ? L(" (mirrored)").c_str() : ""));
    return true;
}

// Cheap pre-check for "is this trigger going to be able to play anything", without doing the
// work of actually resolving it. Used before starting a loop, which is a lot of setup to go
// through only to find there was nothing to play.
bool UnlimitedPlaybackManager::TriggerHasSomethingToPlay(TriggerType trigger) {
    return DummyActionManager::Instance().IsRunnable(trigger);
}

void UnlimitedPlaybackManager::ResetLoopPlaybackCompletionState() {
    m_loopPlaybackObservedNonIdle = false;
    m_loopPlaybackInputEndedFrame = -1;
    m_loopPlaybackIdleSinceFrame = -1;
}

void UnlimitedPlaybackManager::ObserveLoopPlaybackActionState() {
    if (!g_interfaces.player1.IsCharDataNullPtr()) {
        const auto* p1 = g_interfaces.player1.GetData();
        if (p1 && !IsLoopCompletionIdleAction(std::string(p1->currentAction))) {
            m_loopPlaybackObservedNonIdle = true;
        }
    }

    if (!TrainingSide::Dummy().IsCharDataNullPtr()) {
        const auto* p2 = TrainingSide::Dummy().GetData();
        if (p2 && !IsLoopCompletionIdleAction(std::string(p2->currentAction))) {
            m_loopPlaybackObservedNonIdle = true;
        }
    }
}

bool UnlimitedPlaybackManager::IsLoopPlaybackAnimationComplete(int currentFrame) {
    if (m_loopPlaybackInputEndedFrame < 0) {
        return false;
    }

    bool anyPlayerAvailable = false;
    bool allAvailablePlayersIdle = true;

    if (!g_interfaces.player1.IsCharDataNullPtr()) {
        const auto* p1 = g_interfaces.player1.GetData();
        if (p1) {
            anyPlayerAvailable = true;
            const bool p1Idle = IsLoopCompletionIdleAction(std::string(p1->currentAction));
            if (!p1Idle) {
                m_loopPlaybackObservedNonIdle = true;
                allAvailablePlayersIdle = false;
            }
        }
    }

    if (!TrainingSide::Dummy().IsCharDataNullPtr()) {
        const auto* p2 = TrainingSide::Dummy().GetData();
        if (p2) {
            anyPlayerAvailable = true;
            const bool p2Idle = IsLoopCompletionIdleAction(std::string(p2->currentAction));
            if (!p2Idle) {
                m_loopPlaybackObservedNonIdle = true;
                allAvailablePlayersIdle = false;
            }
        }
    }

    if (!anyPlayerAvailable) {
        return true;
    }

    if (!allAvailablePlayersIdle) {
        m_loopPlaybackIdleSinceFrame = -1;
        return false;
    }

    const int framesSinceInputEnd = currentFrame - m_loopPlaybackInputEndedFrame;
    if (framesSinceInputEnd < kLoopCompletionMinimumPostInputFrames) {
        return false;
    }

    if (m_loopPlaybackIdleSinceFrame < 0) {
        m_loopPlaybackIdleSinceFrame = currentFrame;
    }
    const int stableIdleFrames = currentFrame - m_loopPlaybackIdleSinceFrame;
    if (m_loopPlaybackObservedNonIdle) {
        return stableIdleFrames >= kLoopCompletionIdleStableFrames;
    }

    // If the slot never drove either player into a non-idle action, do not hang the loop forever.
    return framesSinceInputEnd >= kLoopCompletionNoActionFallbackFrames;
}

bool UnlimitedPlaybackManager::EnsureLoopSnapshotApparatus(bool preserveCustomSnapshot) {
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        if (!preserveCustomSnapshot) {
            ClearLoopCustomSnapshot();
        }
        return false;
    }

    if (!m_loopSnapshotApparatus) {
        if (!CanBuildSnapshotApparatusHere()) {
            return false;
        }
        m_loopSnapshotApparatus = new SnapshotApparatus();
        m_loopSnapshotApparatus->ReserveSlots("playback_loop", 1);
        return m_loopSnapshotApparatus != nullptr;
    }

    if (!m_loopSnapshotApparatus->check_if_valid(g_interfaces.player1.GetData(), g_interfaces.player2.GetData())) {
        if (!CanBuildSnapshotApparatusHere()) {
            return false;
        }
        delete m_loopSnapshotApparatus;
        m_loopSnapshotApparatus = new SnapshotApparatus();
        m_loopSnapshotApparatus->ReserveSlots("playback_loop", 1);
        if (!preserveCustomSnapshot) {
            ClearLoopCustomSnapshot();
        }
    }
    return m_loopSnapshotApparatus != nullptr;
}

bool UnlimitedPlaybackManager::CaptureLoopSnapshotInternal() {
    if (!EnsureLoopSnapshotApparatus()) {
        return false;
    }

    const bool nativeOk = m_loopSnapshotApparatus->save_snapshot(nullptr);
    if (!nativeOk) {
        ClearLoopCustomSnapshot();
        return false;
    }
    m_loopCustomSnapshotSlotIndex = m_loopSnapshotApparatus->last_saved_slot();
    m_loopCustomSnapshotSize = m_loopSnapshotApparatus->get_last_saved_snapshot_size();

    m_loopCustomSnapshotBytes.clear();
    return true;
}

bool UnlimitedPlaybackManager::CaptureLoopCustomSnapshot() {
    InitializeIfNeeded();
    if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
        PushToast(L("Custom loop snapshot failed: lab state unavailable."));
        return false;
    }
    if (!CaptureLoopSnapshotInternal()) {
        PushToast(L("Custom loop snapshot failed."));
        return false;
    }
    m_loopSnapshotSourceMode = LoopReset_Custom;

    PushToast(L("Custom loop snapshot captured for this lab session."));
    return true;
}

bool UnlimitedPlaybackManager::LoadLoopCustomSnapshot() {
    InitializeIfNeeded();
    return RestoreLoopCustomSnapshot(true);
}

void UnlimitedPlaybackManager::ClearLoopCustomSnapshot() {
    m_loopCustomSnapshotBytes.clear();
    m_loopCustomSnapshotSize = 0;
    m_loopCustomSnapshotSlotIndex = -1;
    m_loopSnapshotSourceMode = -1;
}

bool UnlimitedPlaybackManager::RestoreLoopCustomSnapshot(bool showToast) {
    if (!HasLoopCustomSnapshot() || !EnsureLoopSnapshotApparatus(true)) {
        if (showToast) {
            PushToast(L("Custom loop snapshot missing."));
        }
        return false;
    }

    if (m_loopCustomSnapshotSlotIndex >= 0) {
        const bool ok = m_loopSnapshotApparatus->load_snapshot_index(m_loopCustomSnapshotSlotIndex);
        if (showToast) {
            PushToast(ok ? L("Custom loop snapshot loaded.") : L("Custom loop snapshot load failed."));
        }
        if (ok) {
            return true;
        }
    }

    if (!m_loopCustomSnapshotBytes.empty() && m_loopCustomSnapshotSize > 0) {
        const bool ok = m_loopSnapshotApparatus->load_snapshot_sized(
            m_loopCustomSnapshotBytes.data(),
            static_cast<size_t>(m_loopCustomSnapshotSize));
        if (showToast) {
            PushToast(ok ? L("Custom loop snapshot loaded.") : L("Custom loop snapshot load failed."));
        }
        return ok;
    }

    if (showToast) {
        PushToast(L("Custom loop snapshot load failed."));
    }
    return false;
}

bool UnlimitedPlaybackManager::ApplyLoopRestart() {
    if (!m_loopRestartLabState) {
        return true;
    }

    const bool ok = RestoreLoopCustomSnapshot(false);
    if (!ok && HasLoopCustomSnapshot()) {
        PushToast(L("Custom loop snapshot load failed."));
    }
    return ok;
}

void UnlimitedPlaybackManager::StartNativeTrainingResetCombo(LoopResetMode mode) {
    ReleaseNativeTrainingResetCombo();
    CaptureNativeTrainingResetInputSnapshot(mode);
    NeutralizeNativeTrainingResetDirections(mode);

    WORD directionVk = 0;
    WORD alternateDirectionVk = 0;
    if (mode == LoopReset_Left) {
        directionVk = VK_LEFT;
        alternateDirectionVk = 'A';
    } else if (mode == LoopReset_Right) {
        directionVk = VK_RIGHT;
        alternateDirectionVk = 'D';
    } else {
        directionVk = VK_DOWN;
        alternateDirectionVk = 'S';
    }

    m_loopNativeResetKeys = { directionVk, alternateDirectionVk, VK_BACK };
    SendNativeTrainingResetKey(directionVk, true);
    SendNativeTrainingResetKey(alternateDirectionVk, true);
    SendNativeTrainingResetKey(VK_BACK, true);
    m_loopNativeResetPulseActive = true;
    m_loopNativeResetHoldTicksLeft = kLoopNativeResetHoldTicks;
}

void UnlimitedPlaybackManager::CaptureNativeTrainingResetInputSnapshot(LoopResetMode mode) {
    static const std::array<WORD, 8> directionKeys = {
        VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, 'A', 'D', 'W', 'S',
    };

    WORD keepPrimary = VK_DOWN;
    WORD keepAlternate = 'S';
    if (mode == LoopReset_Left) {
        keepPrimary = VK_LEFT;
        keepAlternate = 'A';
    } else if (mode == LoopReset_Right) {
        keepPrimary = VK_RIGHT;
        keepAlternate = 'D';
    }

    m_loopNativeResetRestoreKeys.clear();
    for (WORD key : directionKeys) {
        if (key == keepPrimary || key == keepAlternate) {
            continue;
        }
        if ((GetAsyncKeyState(key) & 0x8000) != 0) {
            m_loopNativeResetRestoreKeys.push_back(key);
        }
    }
}

void UnlimitedPlaybackManager::NeutralizeNativeTrainingResetDirections(LoopResetMode mode) {
    static const std::array<WORD, 8> directionKeys = {
        VK_LEFT, VK_RIGHT, VK_UP, VK_DOWN, 'A', 'D', 'W', 'S',
    };

    WORD keepPrimary = VK_DOWN;
    WORD keepAlternate = 'S';
    if (mode == LoopReset_Left) {
        keepPrimary = VK_LEFT;
        keepAlternate = 'A';
    } else if (mode == LoopReset_Right) {
        keepPrimary = VK_RIGHT;
        keepAlternate = 'D';
    }

    for (WORD key : directionKeys) {
        if (key != keepPrimary && key != keepAlternate) {
            SendNativeTrainingResetKey(key, false);
        }
    }
}

void UnlimitedPlaybackManager::ReleaseNativeTrainingResetCombo() {
    if (!m_loopNativeResetPulseActive) {
        return;
    }

    SendNativeTrainingResetKey(m_loopNativeResetKeys[2], false);
    SendNativeTrainingResetKey(m_loopNativeResetKeys[1], false);
    SendNativeTrainingResetKey(m_loopNativeResetKeys[0], false);
    for (WORD key : m_loopNativeResetRestoreKeys) {
        SendNativeTrainingResetKey(key, true);
    }
    m_loopNativeResetKeys = {};
    m_loopNativeResetRestoreKeys.clear();
    m_loopNativeResetPulseActive = false;
    m_loopNativeResetHoldTicksLeft = 0;
}

void UnlimitedPlaybackManager::SendNativeTrainingResetKey(WORD virtualKey, bool keyDown) const {
    INPUT input = {};
    input.type = INPUT_KEYBOARD;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyA(virtualKey, MAPVK_VK_TO_VSC));
    input.ki.dwFlags = KEYEVENTF_SCANCODE | (keyDown ? 0 : KEYEVENTF_KEYUP);
    if (virtualKey == VK_LEFT || virtualKey == VK_RIGHT || virtualKey == VK_UP || virtualKey == VK_DOWN) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    SendInput(1, &input, sizeof(INPUT));
}

int UnlimitedPlaybackManager::LoopSecondsToFrames(float seconds) const {
    if (seconds <= 0.0f) {
        return 0;
    }
    return static_cast<int>(std::ceil(seconds * 60.0f));
}

void UnlimitedPlaybackManager::BackupRuntimeSlotIfNeeded() {
    if (m_runtimeSlotRestorePending || m_runtimeSlotBackupValid) {
        return;
    }

    m_runtimeActiveSlotBackupValid = false;
    m_runtimeActiveSlotBackup = 0;
    if (m_runtimePlaybackManager.active_slot_p) {
        m_runtimeActiveSlotBackup = *reinterpret_cast<int*>(m_runtimePlaybackManager.active_slot_p);
        m_runtimeActiveSlotBackupValid = true;
    }
    m_runtimePlaybackTypeBackupValid = false;
    m_runtimePlaybackTypeBackup = 0;
    if (m_runtimePlaybackManager.bbcf_base_adress) {
        m_runtimePlaybackTypeBackup =
            static_cast<int>(*(m_runtimePlaybackManager.bbcf_base_adress + 0x902BDC + 0x54 + 0xc + 0x4));
        m_runtimePlaybackTypeBackupValid = true;
    }
    m_runtimeSlotNumber = kDedicatedRuntimePlaybackSlot;
    {
        PlaybackSlot pslot(kDedicatedRuntimePlaybackSlot);
        m_runtimeSlotBackupFrames = pslot.get_slot_buffer_raw();
        m_runtimeSlotBackupFacingLeft = pslot.get_facing_direction() != 0;
    }
    m_runtimeSlotBackupValid = true;
}

int UnlimitedPlaybackManager::GetBorrowedCfSlot() const {
    if (!m_runtimeSlotBackupValid && !m_runtimeSlotRestorePending) {
        return 0;
    }
    return m_runtimeSlotNumber;
}

bool UnlimitedPlaybackManager::AbsorbExternalSlotWrite(int slot, const std::vector<char>& trimmedFrames, bool facingLeft) {
    std::vector<char> clampedFrames = trimmedFrames;
    if (clampedFrames.size() > static_cast<size_t>(kMaxFramesPerPlayback)) {
        clampedFrames.resize(kMaxFramesPerPlayback);
    }
    return AbsorbExternalSlotWriteRaw(slot, ExpandPlaybackBytes(clampedFrames), facingLeft);
}

bool UnlimitedPlaybackManager::AbsorbExternalSlotWriteRaw(int slot, const std::vector<char>& rawFrames, bool facingLeft) {
    if (!m_runtimeSlotBackupValid || slot != m_runtimeSlotNumber) {
        return false;
    }

    std::vector<char> clampedFrames = rawFrames;
    if (clampedFrames.size() > static_cast<size_t>(kMaxFramesPerPlayback) * 2) {
        clampedFrames.resize(static_cast<size_t>(kMaxFramesPerPlayback) * 2);
    }

    // The pending restore is what the slot will end up holding, so the write has to land
    // there too -- otherwise the restore overwrites it and the save looks like a no-op.
    m_runtimeSlotBackupFrames = clampedFrames;
    m_runtimeSlotBackupFacingLeft = facingLeft;
    LOG(1, "[UP] Absorbed external write to borrowed slot %d into pending restore. rawBytes=%u facing=%d\n",
        slot,
        static_cast<unsigned int>(clampedFrames.size()),
        facingLeft ? 1 : 0);
    return true;
}

bool UnlimitedPlaybackManager::ReadBorrowedCfSlot(int slot, std::vector<char>* outTrimmedFrames, char* outFacing) const {
    std::vector<char> rawFrames;
    bool facingLeft = false;
    if (!outTrimmedFrames || !outFacing || !TryReadBorrowedSlot(slot, &rawFrames, &facingLeft)) {
        return false;
    }
    *outTrimmedFrames = CompactPlaybackBytes(rawFrames);
    *outFacing = facingLeft ? 1 : 0;
    return true;
}

bool UnlimitedPlaybackManager::TryReadBorrowedSlot(int slot, std::vector<char>* outRawFrames, bool* outFacingLeft) const {
    if (!m_runtimeSlotBackupValid || slot != m_runtimeSlotNumber || !outRawFrames || !outFacingLeft) {
        return false;
    }
    *outRawFrames = m_runtimeSlotBackupFrames;
    *outFacingLeft = m_runtimeSlotBackupFacingLeft;
    return true;
}

void UnlimitedPlaybackManager::TryRestoreRuntimeSlotAfterPlayback() {
    if (!m_runtimeSlotRestorePending || !m_runtimeSlotBackupValid) {
        return;
    }

    int playbackControl = 0;
    if (!m_runtimePlaybackManager.playback_control_p) {
        return;
    }
    std::memcpy(&playbackControl, m_runtimePlaybackManager.playback_control_p, sizeof(short));
    if (playbackControl == 3) {
        return;
    }

    LOG(1, "[UP] Cleared runtime playback borrow after playback. backupSlot=%d backupFrames=%u backupFacing=%d\n",
        m_runtimeActiveSlotBackupValid ? (m_runtimeActiveSlotBackup + 1) : -1,
        static_cast<unsigned int>(m_runtimeSlotBackupFrames.size()),
        m_runtimeSlotBackupFacingLeft ? 1 : 0);
    if (m_runtimePlaybackManager.playback_control_p) {
        m_runtimePlaybackManager.set_playback_control(0);
    }
    m_runtimePlaybackManager.set_playback_position(0);
    m_runtimePlaybackManager.load_raw_into_slot(
        m_runtimeSlotBackupFrames,
        m_runtimeSlotBackupFacingLeft ? 1 : 0,
        m_runtimeSlotNumber);
    if (m_runtimeActiveSlotBackupValid) {
        const int restoredSlot = m_runtimeActiveSlotBackup + 1;
        if (restoredSlot >= 1 && restoredSlot <= 4) {
            m_runtimePlaybackManager.set_active_slot(restoredSlot);
        }
    }
    if (m_runtimePlaybackTypeBackupValid) {
        m_runtimePlaybackManager.set_playback_type(m_runtimePlaybackTypeBackup);
    }
    m_runtimeSlotBackupFrames.clear();
    m_runtimeSlotBackupValid = false;
    m_runtimeSlotRestorePending = false;
    m_runtimeSlotNumber = 1;
    m_runtimeActiveSlotBackupValid = false;
    m_runtimeActiveSlotBackup = 0;
    m_runtimePlaybackTypeBackupValid = false;
    m_runtimePlaybackTypeBackup = 0;
}

void UnlimitedPlaybackManager::ResetRuntimePlaybackState(bool discardBackupOnly) {
    if (!discardBackupOnly && m_runtimePlaybackManager.playback_control_p) {
        m_runtimePlaybackManager.set_playback_control(0);
    }
    if (!discardBackupOnly) {
        m_runtimePlaybackManager.set_playback_position(0);
    }
    if (!discardBackupOnly && m_runtimeSlotBackupValid) {
        m_runtimePlaybackManager.load_raw_into_slot(
            m_runtimeSlotBackupFrames,
            m_runtimeSlotBackupFacingLeft ? 1 : 0,
            m_runtimeSlotNumber);
        if (m_runtimeActiveSlotBackupValid) {
            const int restoredSlot = m_runtimeActiveSlotBackup + 1;
            if (restoredSlot >= 1 && restoredSlot <= 4) {
                m_runtimePlaybackManager.set_active_slot(restoredSlot);
            }
        }
        if (m_runtimePlaybackTypeBackupValid) {
            m_runtimePlaybackManager.set_playback_type(m_runtimePlaybackTypeBackup);
        }
        LOG(1, "[UP] Restored runtime slot during cleanup. frames=%u facing=%d\n",
            static_cast<unsigned int>(m_runtimeSlotBackupFrames.size()),
            m_runtimeSlotBackupFacingLeft ? 1 : 0);
    }
    m_runtimeSlotBackupFrames.clear();
    m_runtimeSlotBackupValid = false;
    m_runtimeSlotRestorePending = false;
    m_runtimeSlotNumber = 1;
    m_runtimeActiveSlotBackupValid = false;
    m_runtimeActiveSlotBackup = 0;
    m_runtimePlaybackTypeBackupValid = false;
    m_runtimePlaybackTypeBackup = 0;
}

void UnlimitedPlaybackManager::StartRuntimePlayback(const std::vector<char>& frames, int facingToLoad) {
    int beforeControl = -1;
    int beforeActiveSlot = -1;
    int beforePosition = -1;
    if (m_runtimePlaybackManager.playback_control_p) {
        beforeControl = static_cast<int>(*reinterpret_cast<short*>(m_runtimePlaybackManager.playback_control_p));
    }
    if (m_runtimePlaybackManager.active_slot_p) {
        beforeActiveSlot = *reinterpret_cast<int*>(m_runtimePlaybackManager.active_slot_p);
    }
    if (m_runtimePlaybackManager.bbcf_base_adress) {
        beforePosition = *reinterpret_cast<int*>(m_runtimePlaybackManager.bbcf_base_adress + 0x13AD940);
    }
    // Bytes and frames both, because they are not the same number and confusing the two is
    // exactly what made a notation action play for a single frame: the slot layout is two
    // bytes per frame, so load_raw_into_slot takes the count as size() / 2.
    LOG(1, "[UP] StartRuntimePlayback before: pbCtrl=%d activeSlot=%d pbPos=%d facing=%d bytes=%u frames=%u\n",
        beforeControl,
        beforeActiveSlot,
        beforePosition,
        facingToLoad,
        static_cast<unsigned int>(frames.size()),
        static_cast<unsigned int>(frames.size() / 2));

    // The buffer itself, so a playback that comes out wrong can be checked against what the
    // notation or recording was supposed to be, rather than inferred from the result.
    {
        std::string preview;
        const size_t shown = frames.size() < 40 ? frames.size() : 40;
        for (size_t i = 0; (i + 1) < shown; i += 2) {
            char one[16];
            sprintf_s(one, "%s%u", preview.empty() ? "" : " ",
                static_cast<unsigned int>(static_cast<unsigned char>(frames[i])));
            preview += one;
        }
        LOG(1, "[UP] StartRuntimePlayback inputs: %s%s\n", preview.c_str(),
            frames.size() > shown ? " ..." : "");
    }

    m_runtimePlaybackManager.set_playback_control(0);
    m_runtimePlaybackManager.load_raw_into_slot(frames, facingToLoad, m_runtimeSlotNumber);
    m_runtimePlaybackManager.set_active_slot(m_runtimeSlotNumber);
    m_runtimePlaybackManager.set_playback_type(0);
    // Position must be written AFTER the control transition to 3 (set_playback_control() calls
    // the native training-state setter, which appears to touch the playback cursor as part of
    // entering state 3).
    //
    // Writing -1, not 0: measured via live logging (see docs/Research - UnlimitedPlaybackManager
    // diagnostics) that starting at position 0 makes the native per-tick consumer read frame 1 as
    // its first applied input, not frame 0 - a consistent, constant one-index offset for the
    // entire playback (not a one-time startup delay; a real recorded frame is silently never
    // applied). This is consistent with the consumer using pre-increment semantics (increment the
    // cursor, THEN read at the new value) - so it needs to start one below the first real index.
    // Native training-menu-triggered playback does not exhibit this, implying its own reset state
    // already sits at -1 before the consumer's first increment.
    m_runtimePlaybackManager.set_playback_control(3);
    m_runtimePlaybackManager.set_playback_position(-1);

    int afterControl = -1;
    int afterActiveSlot = -1;
    int afterPosition = -1;
    if (m_runtimePlaybackManager.playback_control_p) {
        afterControl = static_cast<int>(*reinterpret_cast<short*>(m_runtimePlaybackManager.playback_control_p));
    }
    if (m_runtimePlaybackManager.active_slot_p) {
        afterActiveSlot = *reinterpret_cast<int*>(m_runtimePlaybackManager.active_slot_p);
    }
    if (m_runtimePlaybackManager.bbcf_base_adress) {
        afterPosition = *reinterpret_cast<int*>(m_runtimePlaybackManager.bbcf_base_adress + 0x13AD940);
    }
    LOG(1, "[UP] StartRuntimePlayback after: pbCtrl=%d activeSlot=%d pbPos=%d\n",
        afterControl,
        afterActiveSlot,
        afterPosition);
}

bool UnlimitedPlaybackManager::TryGetCurrentFacingLeft(bool* outFacingLeft) const {
    if (!outFacingLeft || TrainingSide::Dummy().IsCharDataNullPtr()) {
        return false;
    }

    const auto* p2 = TrainingSide::Dummy().GetData();
    if (!p2) {
        return false;
    }

    int facing = p2->facingLeft2;
    if (facing != 0 && facing != 1) {
        facing = p2->facingLeft;
    }

    *outFacingLeft = facing != 0;
    return true;
}

unsigned char UnlimitedPlaybackManager::MirrorDirectionalNibble(unsigned char dir) const {
    switch (dir) {
    case 1: return 3;
    case 3: return 1;
    case 4: return 6;
    case 6: return 4;
    case 7: return 9;
    case 9: return 7;
    default: return dir;
    }
}

void UnlimitedPlaybackManager::MirrorPlaybackInputsInPlace(std::vector<char>& frames) const {
    for (size_t i = 0; (i + 1) < frames.size(); i += 2) {
        unsigned char input = static_cast<unsigned char>(frames[i]);
        const unsigned char dir = input & 0x0F;
        const unsigned char mirroredDir = MirrorDirectionalNibble(dir);
        input = static_cast<unsigned char>((input & 0xF0) | mirroredDir);
        frames[i] = static_cast<char>(input);
    }
}

std::vector<size_t> UnlimitedPlaybackManager::BuildCandidates(const PlaybackLibrary& library) {
    // PlaybackEntry::triggerEnabled is deliberately not consulted. Which entries a trigger
    // may use is now decided by which library it names, so filtering again by a flag inside
    // the entry would silently hide entries from a library that was picked on purpose.
    std::vector<size_t> candidates;
    for (size_t i = 0; i < library.entries.size(); ++i) {
        const auto& e = library.entries[i];
        if (!e.enabled || e.weight <= 0.0f) {
            continue;
        }
        auto cacheIt = library.cache.find(e.id);
        if (cacheIt == library.cache.end() || !cacheIt->second.loaded) {
            continue;
        }
        candidates.push_back(i);
    }
    return candidates;
}

// The dummy. Every trigger condition reads the dummy through this so the side it lives on
// can be changed in one place.
static const CharData* DummyData() {
    return TrainingSide::Dummy().IsCharDataNullPtr() ? nullptr : TrainingSide::Dummy().GetData();
}

// Whether a state is one the dummy can act from, for deciding that a timed state ran to its
// natural end rather than being interrupted. Only used to decide what to learn from.
static bool IsNeutralStateName(const std::string& name) {
    static const char* const neutral[] = {
        "CmnActStand", "CmnActCrouch", "CmnActJump", "CmnActFWalk", "CmnActBWalk",
        "CmnActJumpPre", "CmnActUkemiLandNLanding", "CmnActStandTurn", "CmnActCrouchTurn",
    };
    for (const char* n : neutral) {
        if (name == n) {
            return true;
        }
    }
    return false;
}

// The dummy's states each trigger times itself off, and the ENGINE rule that decides the
// first frame a move can start in each. Proven from the disassembly (2026-09-27), see
// docs/Research/TriggerTimingInvestigation.md "The first-actionable rule":
//
//   - Every state entry clears the move-type mask CharData+0x2264 (EnableAll(0), vtable +0xADC,
//     from FUN_005975C0). The move gate FUN_005D0690 lets a non-neutral state start a move only
//     when the move's type bit is in that mask (type 1 normal -> 0x1000, type 2 special/super
//     -> 0x2000, dashes 0x8/0x40, jumps 0x100, walks 0x4/0x20; the Whiff*Cancel setters
//     FUN_005CE2E0..FUN_005CE7D4).
//   - Only the common-action handler of the state sets those bits. Each CmnAct* state has one
//     (dispatch FUN_005D18D0, vtable +0x10C0 + slot), run from FUN_00581B50 right after
//     actionTime is incremented, and the move check (vtable +0x24, FUN_005D11F0) runs after it
//     in the same object update (FUN_005746D0). So a bit set "at actionTime K" lets a move
//     start ON frame K, replacing it.
//   - A state whose handler sets nothing is left by its script end; the next state
//     (CmnActStand) enables everything at entry, so the first move starts on frame L+1.
enum TimingRule {
    // CmnActF/BDown2Stand, both FUN_005BE340 (vtable +0x1158 / +0x113C), every character:
    // actionTime 14 -> WhiffSpecialCancel (specials, distortions, astral heat);
    // actionTime 20 -> normals, dashes, jumps, overdrive. Walks only after the script end.
    Rule_Getup,
    // CmnActUkemiLandN (FUN_005C0640 dir 0): enables nothing; the hop ends on landing (physics,
    // so its length is measured) into CmnActUkemiLandNLanding.
    Rule_NeutralTech,
    // CmnActUkemiLandNLanding (FUN_005BD580): actionTime 2 -> specials, normals, dashes, jumps,
    // overdrive; walks from 6.
    Rule_TechLanding,
    // CmnActUkemiLandF/B (FUN_005C0640 dir +-1): enables no move; the per-frame handler cuts the
    // script's 200-frame hold to 25 - actionTime, so the next sprite starts on frame 25.
    Rule_Roll,
    // CmnActUkemiStagger (FUN_005BD6C0: overdrive only): script end.
    Rule_ScriptEnd,
    // CmnActLockReject / CmnActAirLockReject, the throw tech (one handler, FUN_005BFF10; the air
    // flag only picks the entry animation). Enables no move, and its per-frame branch (phase 3,
    // 0x5C01A3) sets the current sprite's length to 29 - actionTime through vtable +0x830, the
    // call the roll uses. So the state runs exactly 29 frames for every character, whatever its
    // script says (Ragna's ground one is 25, his air one 23, Jin's 48), and the dummy acts on
    // frame 30. Measured 2026-12-18: 29 frames, ground and air.
    Rule_ThrowReject,
};
static const int kGetupSpecialsAt = 14;   // FUN_005BE340: cmp [ebx+160h],0Eh at 0x5BE3D3
static const int kGetupNormalsAt = 20;    // FUN_005BE340: cmp eax,14h at 0x5BE40B
static const int kTechLandingActsAt = 2;  // FUN_005BD580: actionTime == 2
static const int kRollNextSpriteAt = 25;  // FUN_005C0640: len = 0x19 - actionTime
static const int kThrowRejectFrames = 29; // FUN_005BFF10: len = 0x1D - actionTime at 0x5C01A3

struct TimedState {
    const char* name;
    UnlimitedPlaybackManager::TriggerType trigger;
    TimingRule rule;
    // What the old hand-tuned table fired on, used only while the state's length is unknown.
    int fallbackActionTime;
};
static const TimedState kTimedStates[] = {
    { "CmnActFDown2Stand",       UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_Getup,        14 },
    { "CmnActBDown2Stand",       UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_Getup,        14 },
    { "CmnActUkemiLandN",        UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_NeutralTech,   0 },
    { "CmnActUkemiLandNLanding", UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_TechLanding,   1 },
    { "CmnActUkemiLandF",        UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_Roll,         30 },
    { "CmnActUkemiLandB",        UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_Roll,         30 },
    { "CmnActUkemiStagger",      UnlimitedPlaybackManager::Trigger_Wakeup,    Rule_ScriptEnd,     7 },
    { "CmnActLockReject",        UnlimitedPlaybackManager::Trigger_ThrowTech, Rule_ThrowReject,  29 },
    { "CmnActAirLockReject",     UnlimitedPlaybackManager::Trigger_ThrowTech, Rule_ThrowReject,  29 },
};

static const TimedState* FindTimedState(const std::string& name) {
    for (const TimedState& ts : kTimedStates) {
        if (name == ts.name) {
            return &ts;
        }
    }
    return nullptr;
}

bool UnlimitedPlaybackManager::NeedsDummyScriptForTiming() const {
    return m_timingEventsWanted
        || Settings::settingsIni.triggerTimingProbe
        || m_triggers[Trigger_Wakeup].enabled
        || m_triggers[Trigger_ThrowTech].enabled;
}

// Neutral tech (CmnActUkemiLandN) is a hop: the engine ends the state when the character
// lands, not when its sprites run out. Ragna's script is 20 frames and Tager's 33, and both
// were measured at 31 frames in game (DEBUG.txt 2026-09-27, "[UP][TIMING] CmnActUkemiLandN
// ran 31 frames (script says 20)" then "(script says 33)"). Physics, not a rule, so this one
// state keeps using what was observed once a character's own hop has been watched.
static const int kMeasuredNeutralTechFrames = 31;

static const scrState* FindDummyScriptState(const char* stateName) {
    for (const scrState* state : TrainingSide::Dummy().states) {
        if (state && state->name == stateName) {
            return state;
        }
    }
    return nullptr;
}

int UnlimitedPlaybackManager::PredictStateFrames(const CharData* dummy, const char* stateName,
    const char** outSource) const {
    if (outSource) { *outSource = "none"; }
    if (!dummy || !stateName) {
        return -1;
    }
    char key[64];
    _snprintf_s(key, sizeof(key), _TRUNCATE, "%d:%s", dummy->charIndex, stateName);
    const auto learned = m_learnedStateFrames.find(key);
    const TimedState* ts = FindTimedState(stateName);
    if (ts && ts->rule == Rule_ThrowReject) {
        // Fixed by the engine, not the script (see Rule_ThrowReject).
        if (outSource) { *outSource = "engine: a throw tech runs 29 frames"; }
        return kThrowRejectFrames;
    }
    if (ts && ts->rule == Rule_NeutralTech) {
        if (learned != m_learnedStateFrames.end()) {
            if (outSource) { *outSource = "measured (this character)"; }
            return learned->second;
        }
        if (outSource) { *outSource = "measured"; }
        return kMeasuredNeutralTechFrames;
    }
    const scrState* state = FindDummyScriptState(stateName);
    if (state && state->frames > 0) {
        if (ts && ts->rule == Rule_Roll && state->longest_sprite >= 100) {
            // The held sprite starts on frame offset+1; the handler sets its length to
            // 25 - actionTime there, so the next sprite starts on frame 25 (or the frame after,
            // when the hold starts later than 24 and the length comes out <= 0).
            const int offset = static_cast<int>(state->longest_sprite_offset);
            const int after = static_cast<int>(state->frames) - offset - static_cast<int>(state->longest_sprite);
            if (after >= 0) {
                if (outSource) { *outSource = "script + roll rule"; }
                return (std::max)(kRollNextSpriteAt, offset + 2) - 1 + after;
            }
        }
        else if (state->longest_sprite < 100) {
            if (outSource) { *outSource = "script"; }
            return static_cast<int>(state->frames);
        }
    }
    // No script to read (not parsed yet): what was observed, else unknown.
    if (learned != m_learnedStateFrames.end()) {
        if (outSource) { *outSource = "observed"; }
        return learned->second;
    }
    return -1;
}

int UnlimitedPlaybackManager::PredictActionableAt(const CharData* dummy, const char* stateName,
    const char** outSource, bool normals) const {
    if (outSource) { *outSource = "none"; }
    if (!dummy || !stateName) {
        return -1;
    }
    const TimedState* ts = FindTimedState(stateName);
    if (!ts) {
        return -1;
    }
    if (ts->rule == Rule_TechLanding) {
        if (outSource) { *outSource = "engine: tech landing acts on frame 2"; }
        return kTechLandingActsAt;
    }
    const char* lenSource = "none";
    const int length = PredictStateFrames(dummy, stateName, &lenSource);
    switch (ts->rule) {
    case Rule_Getup: {
        const int at = normals ? kGetupNormalsAt : kGetupSpecialsAt;
        if (length > 0 && length + 1 < at) {
            // A getup shorter than the cancel point (Amane's 16 for normals) ends first.
            if (outSource) { *outSource = "engine: getup ends before its cancel point"; }
            return length + 1;
        }
        if (outSource) {
            *outSource = normals ? "engine: getup normals/dash/jump from frame 20"
                                 : "engine: getup specials from frame 14";
        }
        return at;
    }
    case Rule_NeutralTech:
        if (length <= 0) {
            return -1;
        }
        // The hop hands over to its landing on frame length+1, which acts on its own frame 2.
        if (outSource) { *outSource = "engine: landing frame 2 after the measured hop"; }
        return length + 1 + (kTechLandingActsAt - 1);
    case Rule_Roll:
    case Rule_ScriptEnd:
    case Rule_ThrowReject:
    default:
        if (length <= 0) {
            return -1;
        }
        if (outSource) {
            *outSource = (ts->rule == Rule_Roll) ? "engine: roll ends (no cancel), frame after"
                : (ts->rule == Rule_ThrowReject) ? "engine: throw tech ends (no cancel), frame after"
                                                 : "engine: no cancel, frame after the script end";
        }
        return length + 1;
    }
}

// The probe's playback: a fresh A or B press on every frame, alternating so every frame is a
// new press edge for one of them (the button codes need the press edge, or a press no older
// than 5 frames that is still held - FUN_005CA700 / FUN_0057E860).
static std::vector<char> BuildProbeFrames(int count) {
    std::vector<char> frames;
    frames.reserve(static_cast<size_t>(count + 4) * 2);
    for (int i = 0; i < count; ++i) {
        frames.push_back(static_cast<char>((i % 2) == 0 ? 0x15 : 0x25)); // 5A, 5B
        frames.push_back(0);
    }
    for (int i = 0; i < 4; ++i) {
        frames.push_back(static_cast<char>(5));
        frames.push_back(0);
    }
    return frames;
}

void UnlimitedPlaybackManager::StartTimingProbe(const char* stateName, int charIndex, int currentFrame,
    int predictedFirst, int predictedSpecials, int playFrames) {
    if (m_probeActive) {
        return;
    }
    if (m_runtimeSlotBackupValid || m_runtimeSlotRestorePending) {
        LOG(1, "[UP][PROBE] %s window at game frame %d skipped: the playback slot is still borrowed\n",
            stateName, currentFrame);
        return;
    }
    bool facingLeft = false;
    TryGetCurrentFacingLeft(&facingLeft);
    const int count = (std::min)((std::max)(playFrames, 16), kMaxFramesPerPlayback - 8);
    BackupRuntimeSlotIfNeeded();
    StartRuntimePlayback(BuildProbeFrames(count), facingLeft ? 1 : 0);
    m_runtimeSlotRestorePending = true;
    m_probeActive = true;
    m_probeState = stateName;
    m_probeCharIndex = charIndex;
    m_probeWindowStart = currentFrame;
    m_probePredicted = predictedFirst;
    m_probePredictedSpecials = predictedSpecials;
    m_probeDeadline = currentFrame + count + 4;
    LOG(1, "[UP][PROBE] started on %s (char %d) at game frame %d: A/B on alternate frames for %d frames, "
        "first press on frame 2 of the state (the playback is read from the next tick); rule predicts a normal on frame %d%s\n",
        stateName, charIndex, currentFrame, count, predictedFirst,
        predictedSpecials > 0 && predictedSpecials != predictedFirst
            ? FormatText(" (specials from frame %d, which A/B cannot show)", predictedSpecials).c_str() : "");
}

void UnlimitedPlaybackManager::UpdateTimingProbe(int currentFrame, const std::string& action, int actionTime) {
    if (!m_probeActive) {
        return;
    }
    // A move is any state that is not a common action: NmlAtk5A, NmlAtk5B, a special...
    const bool moved = action.find("CmnAct") != 0;
    const int frameOfState = currentFrame - m_probeWindowStart + 1;
    if (moved) {
        LOG(1, "[UP][PROBE] %s (char %d): first move started on frame %d of the state, rule predicted %d - %s (move %s at=%d)\n",
            m_probeState.c_str(), m_probeCharIndex, frameOfState, m_probePredicted,
            frameOfState == m_probePredicted ? "OK" : "MISMATCH", action.c_str(), actionTime);
    }
    else if (currentFrame > m_probeDeadline) {
        LOG(1, "[UP][PROBE] %s (char %d): no move by frame %d of the state, rule predicted %d - MISMATCH (dummy now %s)\n",
            m_probeState.c_str(), m_probeCharIndex, frameOfState, m_probePredicted, action.c_str());
    }
    else {
        return;
    }
    m_probeActive = false;
    // Stop feeding presses; TryRestoreRuntimeSlotAfterPlayback puts the slot back next tick.
    if (m_runtimePlaybackManager.playback_control_p) {
        m_runtimePlaybackManager.set_playback_control(0);
    }
}

void UnlimitedPlaybackManager::UpdateTriggerTiming(int currentFrame) {
    // The events describe one game frame. The hook can tick more than once per rendered
    // frame, so they are cleared when the frame number moves, not on every call.
    if (currentFrame != m_triggerEventsFrame) {
        m_triggerEvents = {};
        m_triggerEventsFrame = currentFrame;
    }

    const CharData* dummy = DummyData();
    if (!dummy) {
        m_timedPrevAction.clear();
        m_probeActive = false;
        return;
    }
    const std::string action = dummy->currentAction;
    const int actionTime = dummy->actionTime;
    const bool entered = (action != m_timedPrevAction);
    const bool probeOn = Settings::settingsIni.triggerTimingProbe;

    // The state being left and how far it got, captured BEFORE the bookkeeping below moves on
    // to the new state. The first cut read m_timedPrevAction after overwriting it, so every
    // exit was reported as "left <new state> after its frame 1 into <new state>" and the real
    // exit (FDown2Stand -> AntiAirC) was never looked at.
    const std::string leftState = entered ? m_timedPrevAction : std::string();
    const int leftAfter = m_timedLastActionTime;

    if (entered && !leftState.empty() && leftAfter > 0) {
        const TimedState* left = FindTimedState(leftState);
        if (left) {
            const bool intoNeutral = IsNeutralStateName(action);
            const bool intoMove = !intoNeutral && !FindTimedState(action)
                && dummy->hitstun == 0 && dummy->blockstun == 0
                && action.find("CmnAct") != 0;
            char key[64];
            _snprintf_s(key, sizeof(key), _TRUNCATE, "%d:%s", dummy->charIndex, leftState.c_str());
            LOG(1, "[UP][TIMING] left %s after its frame %d into %s on game frame %d%s\n",
                leftState.c_str(), leftAfter, action.c_str(), currentFrame,
                intoMove ? " (a move)" : (intoNeutral ? " (neutral)" : ""));

            // Clean end into neutral: the length the rule used, checked against what ran.
            if (intoNeutral && left->rule != Rule_TechLanding) {
                const char* source = "none";
                const int predicted = PredictStateFrames(dummy, leftState.c_str(), &source);
                if (left->rule == Rule_NeutralTech) {
                    m_learnedStateFrames[key] = leftAfter; // physics: measured, not predicted
                }
                else {
                    m_learnedStateFrames[key] = leftAfter; // used only while the script is unread
                    if (predicted > 0 && predicted != leftAfter) {
                        LOG(1, "[UP][TIMING] MISMATCH: %s (char %d) ran %d frames, the rule says %d via %s\n",
                            leftState.c_str(), dummy->charIndex, leftAfter, predicted, source);
                    }
                    else {
                        LOG(1, "[UP][TIMING] %s ran %d frames (rule says %d via %s) -> %s\n",
                            leftState.c_str(), leftAfter, predicted, source, action.c_str());
                    }
                }
            }
            // Into a move: it replaced frame leftAfter+1. Earlier than the rule is impossible
            // if the rule is right; later just means the input came late.
            if (intoMove) {
                const int startedAt = leftAfter + 1;
                const char* source = "none";
                const int earliest = PredictActionableAt(dummy, leftState.c_str(), &source, false);
                const auto known = m_learnedActionableAt.find(key);
                if (known == m_learnedActionableAt.end() || startedAt < known->second) {
                    m_learnedActionableAt[key] = startedAt;
                }
                if (earliest > 0 && startedAt < earliest) {
                    LOG(1, "[UP][TIMING] MISMATCH: %s started out of %s (char %d) on its frame %d; the rule says no move before frame %d via %s\n",
                        action.c_str(), leftState.c_str(), dummy->charIndex, startedAt, earliest, source);
                }
                else {
                    LOG(1, "[UP][TIMING] %s started on frame %d of %s (char %d); rule: first move possible on frame %d via %s\n",
                        action.c_str(), startedAt, leftState.c_str(), dummy->charIndex, earliest, source);
                }
            }
        }
    }

    if (entered) {
        m_timedPrevAction = action;
        m_timedPrevActionTime = actionTime;
        m_timedLastActionTime = 0;
    }
    m_timedLastActionTime = (std::max)(m_timedLastActionTime, actionTime);

    UpdateTimingProbe(currentFrame, action, actionTime);

    // Inside a timed state: where its first actionable frame is from here.
    const TimedState* ts = FindTimedState(action);
    if (ts && entered) {
        // The window opens when the game moves the dummy into the state. A forced animation
        // restarts actionTime without changing currentAction and must not reopen it.
        const char* source = "none";
        const int actionableAt = PredictActionableAt(dummy, ts->name, &source, false);
        const char* normSource = "none";
        const int normalsAt = PredictActionableAt(dummy, ts->name, &normSource, true);
        const char* lenSource = "none";
        const int predicted = PredictStateFrames(dummy, ts->name, &lenSource);
        // A neutral tech's landing continues the tech's window rather than opening another.
        const bool continuesTech = (ts->rule == Rule_TechLanding
            && m_timedWindowState && strcmp(m_timedWindowState, "CmnActUkemiLandN") == 0);
        if (continuesTech) {
            // The hop's length is physics; now that it has landed, the actionable frame is
            // known exactly: this landing's frame 2.
            m_timedActionableFrame = currentFrame + (kTechLandingActsAt - actionTime);
            LOG(1, "[UP][TIMING] %s landed on game frame %d: first actionable frame is game frame %d (landing frame %d)\n",
                m_timedWindowState, currentFrame, m_timedActionableFrame, kTechLandingActsAt);
            if (m_probeActive && m_probeState == m_timedWindowState) {
                m_probePredicted = m_timedActionableFrame - m_probeWindowStart + 1;
                m_probePredictedSpecials = m_probePredicted;
            }
        }
        else {
            m_triggerEvents[ts->trigger].windowStart = true;
            m_timedWindowTrigger = ts->trigger;
            m_timedWindowState = ts->name;
            m_timedWindowStartFrame = currentFrame;
            m_timedActionableFrame = actionableAt > 0 ? currentFrame + (actionableAt - actionTime) : -1;
            // One line per window, so a run can be checked from the log alone.
            LOG(1, "[UP][TIMING] window opened: %s (char %d) frame=%d actionTime=%d length=%d via %s firstActionable=frame %d of the state (game frame %d) via %s; normals from frame %d\n",
                ts->name, dummy->charIndex, currentFrame, actionTime, predicted, lenSource,
                actionableAt, m_timedActionableFrame, source, normalsAt);
            if (probeOn) {
                StartTimingProbe(ts->name, dummy->charIndex, currentFrame, normalsAt, actionableAt,
                    (normalsAt > 0 ? normalsAt : 40) + 12);
            }
        }
    }
    if (m_timedWindowTrigger >= 0) {
        TriggerFrameEvents& ev = m_triggerEvents[m_timedWindowTrigger];
        ev.stateName = m_timedWindowState;
        // Still in the hop when the predicted landing comes: this hop is longer than the one
        // measured. Nothing can start before the landing's frame 2, and the landing is at the
        // earliest next frame, so the first actionable frame moves with it until it lands
        // (continuesTech above then sets it exactly). Without this the window closed in the
        // air: an early action went off mid-hop and the landing opened a second window.
        if (ts && ts->rule == Rule_NeutralTech && m_timedWindowState
            && strcmp(m_timedWindowState, ts->name) == 0
            && m_timedActionableFrame >= 0 && currentFrame + kTechLandingActsAt > m_timedActionableFrame) {
            LOG(1, "[UP][TIMING] %s still airborne on its frame %d: first actionable frame moved from game frame %d to %d\n",
                ts->name, actionTime, m_timedActionableFrame, currentFrame + kTechLandingActsAt);
            m_timedActionableFrame = currentFrame + kTechLandingActsAt;
        }
        if (m_timedActionableFrame >= 0) {
            ev.framesToActionable = m_timedActionableFrame - currentFrame;
            if (currentFrame == m_timedActionableFrame) {
                ev.actionable = true;
                LOG(1, "[UP][TIMING] first actionable frame of %s: game frame %d, dummy now in %s (actionTime %d)\n",
                    m_timedWindowState, currentFrame, action.c_str(), actionTime);
            }
        }
        // The window closes once its actionable frame has passed, or the dummy is in no
        // timed state and nothing is predicted.
        if ((m_timedActionableFrame >= 0 && currentFrame > m_timedActionableFrame)
            || (m_timedActionableFrame < 0 && !ts)) {
            m_timedWindowTrigger = -1;
            m_timedWindowState = nullptr;
            m_timedActionableFrame = -1;
            ev.framesToActionable = -1;
        }
        else if (ev.framesToActionable < 0) {
            ev.framesToActionable = -1;
        }
    }

    // Per-frame trace of the dummy while a window is open and for a few frames after a
    // firing: the state, the playback cursor our inputs are read from, the input the game
    // took for the dummy this tick, and the CharData words the move gate FUN_005D0690 reads.
    // f2264 is the one that decides it: the move-type mask the state's handler enables
    // (0x2000 specials, 0x1000 normals, 0x8/0x40 dashes, 0x100 jumps, 0x4/0x20 walks).
    if (m_timedWindowTrigger >= 0 || m_traceFramesLeft > 0 || m_probeActive) {
        const unsigned char* raw = reinterpret_cast<const unsigned char*>(dummy);
        const auto word = [raw](size_t offset) { return *reinterpret_cast<const unsigned int*>(raw + offset); };
        const int pbPos = m_runtimePlaybackManager.bbcf_base_adress
            ? *reinterpret_cast<int*>(m_runtimePlaybackManager.bbcf_base_adress + 0x13AD940) : -99;
        const unsigned int input =
            static_cast<unsigned int>(GetLastObservedBattleInputPacked(static_cast<uint32_t>(TrainingSide::DummyIndex())));
        const unsigned int f2264 = word(0x2264);
        // Every frame only with developer features: debug logs are on for everyone (9.1) and
        // this was 3600 lines a minute of DEBUG.txt in training. Otherwise a line is written when
        // the state, the move mask or the dummy's input changes (the frames a decision shows up
        // on), with how many identical frames it skipped.
        const bool changed = !m_traceLogged || action != m_traceLastAction
            || f2264 != m_traceLastMask || input != m_traceLastInput;
        if (Settings::settingsIni.enableInDevelopmentFeatures || changed) {
            LOG(1, "[UP][TRACE] f=%d %s at=%d pbPos=%d in=0x%03X f2264=%08X f25C=%08X f260=%08X f225C=%08X f516C=%d f24974=%08X (+%d same)\n",
                currentFrame, action.c_str(), actionTime, pbPos, input,
                f2264, word(0x25C), word(0x260), word(0x225C), static_cast<int>(word(0x516C)), word(0x24974),
                m_traceSkipped);
            m_traceLogged = true;
            m_traceLastAction = action;
            m_traceLastMask = f2264;
            m_traceLastInput = input;
            m_traceSkipped = 0;
        }
        else {
            ++m_traceSkipped;
        }
        if (m_traceFramesLeft > 0) { --m_traceFramesLeft; }
    }
    else if (m_traceLogged) {
        // The trace ended: the next window starts with a full line.
        if (m_traceSkipped > 0) {
            LOG(1, "[UP][TRACE] f=%d trace closed (+%d same)\n", currentFrame, m_traceSkipped);
        }
        m_traceLogged = false;
        m_traceSkipped = 0;
    }

    // Countdowns. The guard handlers (FUN_005BF1D0, the *GuardLoop states) re-enable the
    // walk/dash/normal/special/jump masks every frame from blockstun == 0, and blockstun b
    // means b stuck frames left including this one, so the first free frame is b frames on.
    {
        const int blockstun = dummy->blockstun;
        TriggerFrameEvents& gap = m_triggerEvents[Trigger_Gap];
        TriggerFrameEvents& onBlock = m_triggerEvents[Trigger_OnBlock];
        if (blockstun > 0 && action.find("Guard") != std::string::npos) {
            if (blockstun > m_timedPrevBlockstun) {
                gap.windowStart = true;
                // Probe the block gap too: A/B presses in blockstun do nothing (no barrier or
                // crush trigger - those need two buttons on one frame).
                if (probeOn && !m_probeActive && m_timedPrevBlockstun == 0) {
                    StartTimingProbe("block gap", dummy->charIndex, currentFrame, blockstun + 1, blockstun + 1,
                        blockstun + 12);
                }
                else if (m_probeActive && m_probeState == "block gap") {
                    // Topped up by another hit: the prediction moves with it.
                    m_probePredicted = (currentFrame - m_probeWindowStart + 1) + blockstun;
                    m_probePredictedSpecials = m_probePredicted;
                    m_probeDeadline = (std::max)(m_probeDeadline, currentFrame + blockstun + 8);
                }
            }
            gap.framesToActionable = blockstun;
            if (blockstun == 1) { m_gapActionableFrame = currentFrame + 1; }
        }
        if (currentFrame == m_gapActionableFrame) {
            gap.actionable = true;
            gap.framesToActionable = 0;
            m_gapActionableFrame = -1;
        }
        if (blockstun > 0 && m_timedPrevBlockstun == 0) {
            onBlock.windowStart = true;
            onBlock.actionable = true;
            onBlock.framesToActionable = 0;
        }
        m_timedPrevBlockstun = blockstun;
    }
    {
        const int hitstun = dummy->hitstun;
        TriggerFrameEvents& rec = m_triggerEvents[Trigger_OnHitRecovery];
        TriggerFrameEvents& onHit = m_triggerEvents[Trigger_OnHit];
        static const char* const endsInWakeup[] = { "Loop", "Bound", "CmnActBDownCrash", "CmnActBDownDown" };
        bool knockedDown = false;
        for (const char* token : endsInWakeup) {
            if (action.find(token) != std::string::npos) {
                knockedDown = true;
                break;
            }
        }
        const bool teching = action.find("CmnActUkemi") != std::string::npos;
        if (hitstun > 0 && !knockedDown && !teching) {
            if (hitstun > m_timedPrevHitstun) {
                rec.windowStart = true;
            }
            rec.framesToActionable = hitstun;
            if (hitstun == 1) { m_recActionableFrame = currentFrame + 1; }
        }
        if (currentFrame == m_recActionableFrame) {
            rec.actionable = true;
            rec.framesToActionable = 0;
            m_recActionableFrame = -1;
        }
        if (hitstun > 0 && m_timedPrevHitstun == 0) {
            onHit.windowStart = true;
            onHit.actionable = true;
            onHit.framesToActionable = 0;
        }
        m_timedPrevHitstun = hitstun;
    }
}

bool UnlimitedPlaybackManager::ShouldTriggerWakeup() {
    const CharData* dummy = DummyData();
    if (!dummy) {
        return false;
    }

    // Fires so the first input lands 'lead' frames before the state's first actionable frame
    // - the first frame the engine lets a move start (kTimedStates: frame 14 of a getup for
    // specials, the frame after the script end for a stagger, the landing's frame 2 for a
    // neutral tech...). Delay 0 puts the first input ON that frame.
    //
    // While a state's length is not known, the old hand-tuned actionTime constants stand in,
    // which is exactly the behaviour that only worked for some characters.
    const std::string currentAction = dummy->currentAction;
    const TimedState* ts = FindTimedState(currentAction);
    if (!ts || ts->trigger != Trigger_Wakeup) {
        m_prevWakeupCondition = false;
        return false;
    }
    // The same guard the old table had: only a state the game itself moved the dummy into.
    // Forcing an animation restarts actionTime without changing currentAction, and matching
    // again on the way back through the same number is how this fired forever.
    if (currentAction == dummy->lastAction) {
        m_prevWakeupCondition = false;
        return false;
    }

    const int lead = TriggerLead(Trigger_Wakeup);
    const TriggerFrameEvents& ev = m_triggerEvents[Trigger_Wakeup];
    bool cond;
    if (ev.framesToActionable >= 0) {
        // framesToActionable counts to the first frame a move can START. The playback this
        // starts is read from the next tick on (cursor at -1, pre-increment consumer), so
        // firing lead+1 frames out puts the first input exactly `lead` frames before the
        // actionable frame - and a delay of 0 puts it ON that frame.
        cond = (ev.framesToActionable == lead + 1)
            // A lead longer than the state is asking for a frame that does not exist; the
            // earliest that can be honoured is the frame the state began on.
            || (ev.windowStart && ev.framesToActionable < lead + 1);
    }
    else if (ts->fallbackActionTime > 0) {
        cond = (dummy->actionTime == (std::max)(1, ts->fallbackActionTime - lead));
    }
    else {
        cond = false;
    }

    const bool edge = (cond && !m_prevWakeupCondition);
    m_prevWakeupCondition = cond;
    if (edge) {
        const char* source = "none";
        const int predicted = PredictStateFrames(dummy, ts->name, &source);
        const char* actSource = "none";
        const int actionableAt = PredictActionableAt(dummy, ts->name, &actSource);
        LOG(1, "[UP][TIMING] Wakeup fires: state=%s actionTime=%d on game frame %d; first input on game frame %d; first actionable frame %d of the state (game frame %d) via %s; lead=%d (delay %d); length=%d via %s%s\n",
            currentAction.c_str(), dummy->actionTime, m_triggerEventsFrame, m_triggerEventsFrame + 1,
            actionableAt, m_timedActionableFrame, actSource, lead,
            m_triggers[Trigger_Wakeup].delayFrames, predicted, source,
            ev.framesToActionable >= 0 ? "" : " [FALLBACK CONSTANT]");
        m_traceFramesLeft = 12;
    }
    return edge;
}

bool UnlimitedPlaybackManager::ShouldTriggerGap() {
    const CharData* p2 = DummyData();
    if (!p2) {
        return false;
    }

    // The moment blocking ENDS. blockstun counts down, so 1 is its last frame - acting on
    // that frame is what comes out on the first actionable one. Waiting for it to reach 0
    // costs a frame, because the guard state can skip its own end state on a frame-1 mash.
    //
    // A negative delay pulls that earlier still: a reversal needs its motion delivered
    // BEFORE the gap so the button lands on the first actionable frame rather than several
    // after it. Only possible because blockstun is a countdown, i.e. the gap is knowable in
    // advance - which is why a negative delay means nothing on the other triggers.
    const std::string currentAction = p2->currentAction;
    // Caught on the frame blockstun reaches 1 + lead, or on its first frame if it starts
    // below that: a lead set by one action that wants to be very early must not stop the
    // trigger from firing at all on a short blockstun (StartResolvedAction then waits only
    // what is left).
    const int lead = TriggerLead(Trigger_Gap);
    const bool cond = (p2->blockstun >= 1 && p2->blockstun <= 1 + lead
        && currentAction.find("Guard") != std::string::npos);

    const bool edge = (cond && !m_prevGapCondition);
    m_prevGapCondition = cond;
    return edge;
}

bool UnlimitedPlaybackManager::ShouldTriggerOnBlock() {
    const CharData* p2 = DummyData();
    if (!p2) {
        return false;
    }

    // The moment the dummy STARTS blocking - the rising edge of blockstun.
    //
    // This used to fire on the falling edge, i.e. as blockstun ended, which is the gap
    // trigger's job: the two were a frame apart and did the same thing, and the comment
    // here described gap behaviour. "On Block" now means what it says.
    const bool cond = p2->blockstun > 0;

    const bool edge = (cond && !m_prevOnBlockCondition);
    m_prevOnBlockCondition = cond;
    return edge;
}

bool UnlimitedPlaybackManager::ShouldTriggerOnHit() {
    const CharData* p2 = DummyData();
    if (!p2) {
        return false;
    }

    const bool cond = p2->hitstun > 0;

    // Which edge depends on how the action is delivered, and getting this wrong is what made
    // "burst on hit" fire at the end of a combo instead of straight away.
    //
    // A burst is an action override: the game is handed the state name and comes out with it
    // as soon as bursting is legal, so it wants the moment the dummy is FIRST hit - the
    // rising edge - exactly as the old burst-on-hit toggle did. That is what makes it break
    // the combo rather than wait politely for the end of it.
    //
    // Input playback is the opposite: inputs fed during hitstun are simply eaten, so it has
    // to wait for hitstun to end (the falling edge) to come out at all.
    // "On Hit" means the moment the dummy IS hit, for every source - not once the combo is
    // over. Typing an overdrive into it is asking for the same thing a burst is, and the
    // reversal it lets you lab is the one that comes out of hitstun, which needs the inputs
    // delivered while the dummy is still in it so the game buffers them.
    //
    // This is the shape the old burst-on-hit toggle used, and it is a LEVEL test with a
    // latch rather than an edge: a hit landing on a dummy that is already in hitstun still
    // arms the action, which an edge test would miss entirely.
    const std::string currentAction = p2->currentAction;
    const bool alreadyBursting = currentAction.find("CmnActBurst") != std::string::npos;
    const bool teching = currentAction.find("CmnActUkemi") != std::string::npos;

    if (!cond) {
        // Out of hitstun: re-arm for the next combo. The original used a 700-frame cooldown,
        // which both allowed a second go inside one long combo and blocked the next combo.
        m_onHitBurstLatched = false;
    }
    m_prevOnHitCondition = cond;

    if (!cond || alreadyBursting || teching || m_onHitBurstLatched) {
        return false;
    }
    m_onHitBurstLatched = true;
    return true;
}

// The action override (+0x2040) is the game's own pending-action request: the game writes
// its own requests there too (FUN_00582000 copies a name into it), so a single write can be
// replaced before it is acted on. On a counter hit the burst written on the first hitstun
// frame never came out (Naoto vs Ragna, 2026-10-16): the hit queues more of its own reaction,
// and a launch makes the ground burst picked on that first frame the wrong one in the air.
// So keep asking, with the burst that fits where the dummy is now, until it starts bursting,
// leaves hitstun, or a second has passed.
void UnlimitedPlaybackManager::ReassertPendingBurst(int currentFrame) {
    if (m_burstOverrideUntilFrame < 0) {
        return;
    }
    CharData* const dummy = TrainingSide::Dummy().IsCharDataNullPtr() ? nullptr : TrainingSide::Dummy().GetData();
    if (dummy == nullptr) {
        m_burstOverrideUntilFrame = -1;
        return;
    }
    const std::string action = dummy->currentAction;
    const int waited = currentFrame - m_burstOverrideStartFrame;
    if (action.find("Burst") != std::string::npos) {
        if (m_burstOverrideReasserts > 0) {
            LOG(1, "[UP] Burst came out %d frame(s) after the trigger, after %d re-request(s)\n",
                waited, m_burstOverrideReasserts);
        }
        m_burstOverrideUntilFrame = -1;
        return;
    }
    if (dummy->hitstun <= 0 || currentFrame > m_burstOverrideUntilFrame) {
        LOG(1, "[UP] Burst never came out: %s %d frame(s) after the trigger (action '%s', hitstun %d, %d re-request(s))\n",
            dummy->hitstun <= 0 ? "hitstun ended" : "gave up", waited, action.c_str(), dummy->hitstun,
            m_burstOverrideReasserts);
        m_burstOverrideUntilFrame = -1;
        return;
    }
    const char* const wanted = dummy->position_y > 0 ? "CmnActAirBurstBegin" : "CmnActBurstBegin";
    if (strncmp(dummy->set_action_override, wanted, sizeof(dummy->set_action_override)) != 0) {
        char request[sizeof(dummy->set_action_override)] = {};
        strncpy_s(request, wanted, _TRUNCATE);
        memcpy(dummy->set_action_override, request, 20);
        if (m_burstOverrideReasserts++ == 0) {
            LOG(1, "[UP] Burst request was replaced (override now '%.20s', action '%s'); asking again for %s\n",
                dummy->set_action_override, action.c_str(), wanted);
        }
    }
}

bool UnlimitedPlaybackManager::ShouldTriggerOnHitRecovery() {
    const CharData* p2 = DummyData();
    if (!p2) {
        return false;
    }

    // The moment the dummy stops being hit: the last frame of hitstun, the way libre's
    // lab had it. A combo keeps topping hitstun up so it never gets there; a reset or a
    // dropped combo lets it run out, and that is when this fires - "can I act again yet".
    //
    // Hitstun is a countdown, so this can be anticipated exactly like the block gap: a
    // negative delay fires that many frames before the dummy can act, which is how a
    // reversal's motion gets in so the attack lands on the first frame it can.
    //
    // A knockdown or a bounce does not end in the dummy acting - it ends on the floor, and
    // getting up from there is On Wakeup's job - so those states are left out, along with
    // a tech in progress.
    const std::string currentAction = p2->currentAction;
    static const std::array<const char*, 4> endsInWakeup = {
        "Loop", "Bound", "CmnActBDownCrash", "CmnActBDownDown"
    };
    bool knockedDown = false;
    for (const char* token : endsInWakeup) {
        if (currentAction.find(token) != std::string::npos) {
            knockedDown = true;
            break;
        }
    }
    const bool teching = currentAction.find("CmnActUkemi") != std::string::npos;
    // As the gap: caught at 1 + lead, or on hitstun's first frame if it is shorter.
    const int lead = TriggerLead(Trigger_OnHitRecovery);
    const bool cond = !knockedDown && !teching && p2->hitstun >= 1 && p2->hitstun <= 1 + lead;

    const bool edge = (cond && !m_prevOnHitRecoveryCondition);
    m_prevOnHitRecoveryCondition = cond;
    return edge;
}

bool UnlimitedPlaybackManager::ShouldTriggerThrowTech() {
    const CharData* dummy = DummyData();
    if (!dummy) {
        return false;
    }

    // A tech is the dummy entering CmnActLockReject (ground) or CmnActAirLockReject (air), and
    // only the side that techs goes there: the throw tech check (FUN_005B8260) moves the
    // thrown character LockWait -> LockReject, and the thrower stays in its ThrowExe until the
    // reject's push knocks it into CmnActGuardBreakStand/Air. So the player teching the
    // dummy's throw, a whiff, and a throw that lands never put the dummy in these states.
    //
    // The state runs 29 frames for every character (Rule_ThrowReject) and the dummy acts on
    // frame 30, which is the delay-0 moment, the same "first frame it can act" convention as the
    // wakeup; a negative delay counts back from there, and -28 or lower fires on the frame of
    // the tech itself. The window is opened once per entry by UpdateTriggerTiming, so this
    // fires once per tech.
    const std::string currentAction = dummy->currentAction;
    const TimedState* ts = FindTimedState(currentAction);
    const int lead = TriggerLead(Trigger_ThrowTech);
    bool cond = false;
    if (ts && ts->trigger == Trigger_ThrowTech) {
        const TriggerFrameEvents& ev = m_triggerEvents[Trigger_ThrowTech];
        if (ev.framesToActionable >= 0) {
            // Same convention as the wakeup: first input lands `lead` frames before the
            // first frame a move can start.
            cond = (ev.framesToActionable == lead + 1)
                || (ev.windowStart && ev.framesToActionable < lead + 1);
        }
    }

    const bool edge = (cond && !m_prevThrowTechCondition);
    m_prevThrowTechCondition = cond;
    if (edge && ts) {
        const TriggerFrameEvents& ev = m_triggerEvents[Trigger_ThrowTech];
        const char* source = "none";
        const int predicted = PredictStateFrames(dummy, ts->name, &source);
        LOG(1, "[UP][TIMING] Throw tech fires: state=%s (from %s) actionTime=%d framesToActionable=%d lead=%d (delay %d) predicted=%d via %s\n",
            currentAction.c_str(), dummy->lastAction, dummy->actionTime,
            ev.framesToActionable, lead, m_triggers[Trigger_ThrowTech].delayFrames, predicted, source);
        m_traceFramesLeft = 12;
    }
    return edge;
}
