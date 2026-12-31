#include "RankedListConnectionFilter.h"

#include "LobbyFixes.h"
#include "StuckRoomRules.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Game/gamestates.h"
#include "Network/RoomManager.h"
#include "Game/Room/RoomMemberEntry.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "SteamApiWrapper/SteamFriendsWrapper.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"
#include "SteamApiWrapper/SteamMatchmakingWrapper.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

namespace
{
	// Dedicated P2P channel for reachability probes, chosen to be unlikely to
	// collide with whatever channel(s) BBCF's own network protocol uses - if a
	// probe byte does reach the remote client, it should just sit unread on a
	// channel their game never pumps, rather than getting misinterpreted as a
	// real protocol packet.
	constexpr int kProbeChannel = 200;

	// NOTE: earlier versions held the payload before delivering (2s, then 6s
	// for connection sort) to let probes mature. Removed entirely (2026-07-12,
	// per explicit user request for responsiveness): lists now deliver the
	// instant they arrive, and ordering corrections happen live afterward via
	// PollGameListAndApplyOrder()'s in-place permutation rewrites.

	// Reputation lifetimes. A reachable verdict keeps refreshes instant for a
	// while; a probe-confirmed unreachable verdict eventually expires so peers
	// whose network recovered get another chance.
	constexpr unsigned long long kReachableTtlMs = 5 * 60 * 1000;
	constexpr unsigned long long kProbeUnreachableTtlMs = 10 * 60 * 1000;

	// How long a cached real gameTier is trusted for sorting before it's
	// treated as unknown again. Long enough to survive the gap between a
	// brand-new search's delivery and its own row/entry objects resolving
	// (the game only creates those at delivery time, so there's necessarily
	// a lag), short enough that a truly stale reading from long ago (e.g. a
	// player who left and came back much later) doesn't keep winning the
	// sort. See "regressed to fallback-only" section in the progress doc for
	// why an unconditional per-search wipe was tried and reverted instead.
	constexpr unsigned long long kGameTierTtlMs = 45 * 1000;

	// Periodic whole-list reachability recheck (2026-07-12 rework): every
	// interval, every listed candidate - hidden ones included - gets a fresh
	// P2P probe regardless of verdict freshness (session-blocked peers
	// excepted). A peer whose network recovered flips back to Reachable when
	// the probe lands, and the live pass restores their row within ~400ms;
	// one that is still dead just re-confirms. This is what makes hide AND
	// restore fully live instead of "hidden until some long TTL expires".
	constexpr unsigned long long kListRecheckIntervalMs = 15 * 1000;

	// Size of the game's ranked-list row permutation array at listStruct+0xaf4
	// (0x32 entries - both the game's own identity reset FUN_004a5430 and the
	// row renderer FUN_00661060 use exactly 50).
	constexpr int32_t kGamePermSlots = 50;

	// GAMESTEAM_SearchResultNode payload region for live hide/restore swaps:
	// the node is 0x118 bytes (operator_new size in its constructor
	// FUN_0046f680); +0 is the vtable pointer and +4/+8 are the intrusive
	// list next/prev links, all of which must stay put - everything from +0xC
	// up (the exact range the field-initializer FUN_0046dc00 zeroes, plus the
	// +0x114 identity sub-object pointer) is per-row payload and moves as a
	// unit.
	constexpr size_t kNodePayloadOffset = 0xC;
	constexpr size_t kNodePayloadSize = 0x118 - kNodePayloadOffset;

	// The ranked search-result list WIDGET - the UI object owning the
	// scrollbar, cursor and 50 row slots. Built by the game's FUN_0064bfb0
	// ("NetworkRankMatchSearchResultWindow"): a lazy-init UI context singleton
	// (FUN_00643b40, static at RVA 0xEF1ED0, guard bit RVA 0xEF4898) holds a
	// pool pointer at +0x29C4 -> 4 containers of stride 0x15D90 (in-use flag
	// +0x8C, config-string pointer +0x90); the ranked one's config pointer is
	// the static "Rank Match Search Result" string (RVA 0x566238). The widget
	// struct itself sits at container+0x68:
	//   +0x3C     scroll top (first visible row)
	//   +0x40     slot array, 50 x 0x6FC (slot+0x4 = active flag)
	//   +0x15D78  cursor (selected row)
	//   +0x15D80  bottom visible row
	//   +0x15D84  page size - 1 (builder clamps to 10 -> 11 visible rows)
	//   +0x15D88  item count (bounds cursor wrap and the scrollbar)
	// Semantics recovered from the widget's own member functions (cursor-next
	// 0x00648DF0, cursor-prev 0x00648ED0, AddItem 0x006480C0) and the
	// builder's tail (0x0064C126: 15D84/15D80 = min(count-1, 10)).
	constexpr uintptr_t kUiContextRva = 0xEF1ED0;
	constexpr uintptr_t kUiContextGuardRva = 0xEF4898;
	constexpr uintptr_t kUiWidgetPoolOffset = 0x29C4;
	constexpr uintptr_t kUiContainerStride = 0x15D90;
	constexpr uintptr_t kUiContainerInUseOffset = 0x8C;
	constexpr uintptr_t kUiContainerConfigOffset = 0x90;
	constexpr uintptr_t kRankedResultConfigStrRva = 0x566238;
	// "Room Search Result" (VA 0x0096611C): the player room list's widget,
	// built by FUN_0064C160 - byte-for-byte the ranked builder, only the
	// geometry differs, so every widget offset below applies to both.
	constexpr uintptr_t kPlayerRoomResultConfigStrRva = 0x56611C;
	constexpr uintptr_t kUiContainerWidgetOffset = 0x68;
	constexpr uintptr_t kWidgetScrollTopOffset = 0x3C;
	constexpr uintptr_t kWidgetSlotArrayOffset = 0x40;
	constexpr uintptr_t kWidgetSlotStride = 0x6FC;
	constexpr uintptr_t kWidgetCursorOffset = 0x15D78;
	constexpr uintptr_t kWidgetBottomRowOffset = 0x15D80;
	constexpr uintptr_t kWidgetPageM1Offset = 0x15D84;
	constexpr uintptr_t kWidgetCountOffset = 0x15D88;
	constexpr int32_t kWidgetMaxPageM1 = 10;

	// Exact reproduction of the game's own RTT -> Delay-digit bucketing
	// (FUN_004a6620, used by the ranked list row renderer FUN_00661060 to pick
	// icon.hip cell 0x30+tier, an image badge, not a font glyph): negative =
	// unresolved (nothing drawn), <60ms = 4,
	// <100ms = 3, <200ms = 2, <300ms = 1, otherwise 0. Higher = better.
	int GameDelayDigitFromRtt(int rttMs)
	{
		if (rttMs < 0) return -1;
		if (rttMs < 0x3C) return 4;
		if (rttMs < 0x64) return 3;
		if (rttMs < 0xC8) return 2;
		if (rttMs < 0x12C) return 1;
		return 0;
	}

	// A real connection failure hides the peer only briefly - live testing
	// showed one-off transient failures happen to otherwise-fine players, and
	// the periodic whole-list recheck (kListRecheckIntervalMs) means everyone
	// gets a clean-slate re-test regularly anyway. (An earlier design also
	// blocked repeat offenders for the whole session - removed 2026-07-12 per
	// user direction: with continuous rechecking, permanent penalties are
	// unnecessary and only create stale hides.)
	constexpr unsigned long long kReactiveFailHideMs = 2 * 60 * 1000;

	// Raw ranked network state struct (same one RankedProgressWindow.cpp reads
	// unconditionally every frame as "networkState.state/state1"). state==4 is
	// "engaged in ranked networking flow"; state1 discriminates the specific
	// screen. gstate stays GameState_MainMenu (27) throughout. state1's actual
	// meaning per value is validated by RankedAutomationHarness.cpp's
	// IsRankedSearchEntryMenuState/IsRankedSearchResultsState/
	// IsRankedPostSearchBackState - see IsLobbyListLikelyOpen().
	constexpr uintptr_t kRankedNetworkStructRva = 0x008F7958;

	// True only on the RANKED side of the Network menu (state==4). The player
	// room list sits on the same Steam matchmaking calls (observed at state 6
	// while browsing, 7 once joined), so every list, join and room decision in
	// this file is gated on this - the ranked filter must never touch a player
	// room. Unreadable struct = not ranked.
	bool IsInRankedNetworkFlow()
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}
		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (IsBadReadPtr(network, sizeof(int32_t)))
		{
			return false;
		}
		return *reinterpret_cast<const int32_t*>(network) == 4;
	}

	// Player match side of the Network menu (task outer state 6, FUN_004AC6C0).
	// Sub states, decimal: 73 (0x49) searching, 74 (0x4A) room list, 75 (0x4B)
	// requirement-fail dialog, 77 (0x4D) joining, 78 (0x4E) join-error dialog.
	constexpr int32_t kNetTaskPlayerMatch = 6;
	constexpr int32_t kPlayerMatchRoomList = 0x4A;
	constexpr int32_t kPlayerMatchRequirementDialog = 0x4B;
	constexpr int32_t kPlayerMatchJoining = 0x4D;
	constexpr int32_t kPlayerMatchJoinErrorDialog = 0x4E;
	// task+0x1C: 1 while the task waits for a UI request. The room list's
	// confirm (0x00717D90) stores the visible slot at task+0x1EC, clears this
	// and pushes request 1; the task resolves perm[slot] on its next tick.
	constexpr uintptr_t kNetTaskAwaitingInputOffset = 0x1C;

	bool IsInPlayerMatchNetworkFlow()
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}
		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (IsBadReadPtr(network, sizeof(int32_t)))
		{
			return false;
		}
		return *reinterpret_cast<const int32_t*>(network) == kNetTaskPlayerMatch;
	}

	// Game's ranked-search row array layout (RVA/offsets confirmed via
	// FUN_004AAAD0 / FUN_004A8AB0 / FUN_004A6620). See RebuildGameMeasuredRttMap.
	constexpr uintptr_t kRowContainerRva = 0x0065D270;
	constexpr uintptr_t kRowArrayOffset = 0x1510;
	constexpr uintptr_t kRowStride = 0x68;
	constexpr int kMaxRows = 64;
	constexpr uintptr_t kRowOccupied = 0x08;   // != 0 when populated
	constexpr uintptr_t kRowFlags = 0x30;      // bit 0x100 set once session index valid
	constexpr uintptr_t kRowSessionIndex = 0x4C;
	constexpr uintptr_t kRowSideFlag = 0x50;
	constexpr uintptr_t kRowRtt = 0x5C;
	constexpr uintptr_t kSessionSteamIdLo = 0x28;
	constexpr uintptr_t kSessionSteamIdHi = 0x2C;

	// Lazy-construction guard for the row container (bit 0 set once
	// FUN_00469E20 has placement-constructed DAT_00A5D270). If this is unset,
	// the container is all-zero and every row reads as unoccupied regardless
	// of address correctness.
	constexpr uintptr_t kRowContainerInitGuardRva = 0x002224E0;

	// NOTE: a second candidate live connection-quality array (AASTEAM_CNetworker,
	// RVA 0x625788+0x129C) was investigated and diagnostically logged here -
	// confirmed DEAD (128 samples across a full session, always flat zero,
	// never changed). See docs/Research/RankedListConnectionFilter_Progress.md
	// for the full writeup; do not re-add this diagnostic without new evidence.

	// Third candidate, found by working backward from the ranked list's own
	// delay-dot icon-draw call (FUN_00661060, confirmed ranked-specific via
	// the "NTER_RankMatch_NotMatching" string) rather than guessing a data
	// container forward. This is a singleton POINTER slot (not a struct
	// base directly) - base+kRankedListMgrSlotRva holds a pointer to a
	// polymorphic "ranked room-list manager" object; see the progress doc's
	// "found the ACTUAL ranked-list delay-dot render call chain" section for
	// the full vtable-slot-7 call chain. CONFIRMED LIVE via
	// DiagnosticLogRankedListMgrSlot: non-null/stable during real play, and
	// its row count (+0xae8 off the struct returned by vtable slot 7) has
	// matched the real on-screen lobby count exactly across two sessions.
	constexpr uintptr_t kRankedListMgrSlotRva = 0x00897E3C;

	// FUN_004a5450 (Ghidra decompile: EntryPtrWrapperValidator) - a cached
	// intrusive-doubly-linked-list walk. __thiscall: this = the list struct
	// returned by the mgr's vtable slot 7 (NOT the mgr itself), explicit arg
	// = the underlying/logical row index read from that struct's +0xaf4
	// permutation array. Mutates the struct's own traversal cache
	// (+0xaec/+0xaf0) as a side effect - harmless to call ourselves since
	// it's the exact same call the game makes every frame per visible row,
	// using the same real index values, so it only ever reflects a state
	// the game itself would already produce.
	constexpr uintptr_t kWalkRowListRva = 0x000A5450;

	// Cap on how many rows the diagnostic below will read per tick - purely
	// to bound log spam/repeated virtual-call cost, not a real limit on the
	// game's own row count.
	constexpr int kMaxDiagnosticRows = 32;

	// A diagnostic that logs when its text CHANGES, and never merely because
	// time passed.
	//
	// The three ranked-list diagnostics used to re-log on a timer as well as on
	// change ("|| now - last > 1000"), which meant an idle main menu or a
	// training match produced one identical line per second forever - 95% of a
	// reporter's DEBUG.txt by volume, and none of it information. A repeated
	// value carries nothing that the previous line did not already say.
	//
	// This keeps every distinct observation, drops only the duplicates, and
	// reports how long a value held plus how many samples were collapsed into
	// it - so a quiet stretch reads as one line that states its own duration,
	// which is strictly more than a wall of identical lines said.
	class SteadyStateDiagnostic
	{
	public:
		// minIntervalMs bounds how fast a genuinely changing value may log, for
		// fields that move every frame (measured RTT). The newest value is held
		// rather than dropped, and emitted as soon as the floor passes.
		explicit SteadyStateDiagnostic(const char* label, unsigned long long minIntervalMs = 0)
			: m_label(label)
			, m_minIntervalMs(minIntervalMs)
		{
		}

		void Report(const std::string& text)
		{
			const unsigned long long now = GetTickCount64();

			if (m_haveValue && text == m_currentText)
			{
				++m_collapsedSamples;
				return;
			}

			if (m_haveValue && m_minIntervalMs != 0 && now - m_lastLogMs < m_minIntervalMs)
			{
				m_pendingText = text;
				m_havePending = true;
				++m_collapsedSamples;
				return;
			}

			Emit(text, now);
		}

		// Emits a still-pending value once its rate limit has expired, so the
		// last change before a quiet period is never lost. Safe to call every
		// tick; does nothing when there is nothing pending.
		void Tick()
		{
			if (!m_havePending)
			{
				return;
			}

			const unsigned long long now = GetTickCount64();
			if (now - m_lastLogMs < m_minIntervalMs)
			{
				return;
			}

			const std::string text = m_pendingText;
			m_havePending = false;
			Emit(text, now);
		}

		// Closes out the current run when the diagnostic stops being sampled
		// (leaving the screen it belongs to), so a held value ends with an
		// explicit line instead of just going silent mid-log.
		void Close(const char* why)
		{
			Tick();

			if (!m_haveValue)
			{
				return;
			}

			const unsigned long long now = GetTickCount64();
			LOG(1, "[RankedListFilter] %s: %s after %llums (%u samples collapsed), last was: %s\n",
				m_label,
				why,
				now - m_firstSeenMs,
				m_collapsedSamples,
				m_currentText.c_str());

			m_haveValue = false;
			m_havePending = false;
			m_collapsedSamples = 0;
			m_currentText.clear();
		}

	private:
		void Emit(const std::string& text, unsigned long long now)
		{
			// One line per change. The tail says what the value it replaced was
			// doing, which is the part the old timer-driven repeats were an
			// expensive way of not quite telling you.
			if (m_haveValue)
			{
				// "spanned" rather than "held": for a de-duplicated value the
				// samples were identical, but for a rate-limited one they were
				// merely not worth a line each, and this wording is true of both.
				LOG(1, "[RankedListFilter] %s: %s (previous line spanned %llums, %u samples)\n",
					m_label, text.c_str(), now - m_firstSeenMs, m_collapsedSamples);
			}
			else
			{
				LOG(1, "[RankedListFilter] %s: %s\n", m_label, text.c_str());
			}

			m_currentText = text;
			m_haveValue = true;
			m_collapsedSamples = 0;
			m_firstSeenMs = now;
			m_lastLogMs = now;
		}

		const char* m_label;
		unsigned long long m_minIntervalMs;
		std::string m_currentText;
		std::string m_pendingText;
		bool m_haveValue = false;
		bool m_havePending = false;
		unsigned int m_collapsedSamples = 0;
		unsigned long long m_firstSeenMs = 0;
		unsigned long long m_lastLogMs = 0;
	};

	std::string FormatDiagnostic(const char* format, ...)
	{
		char buffer[1024];
		va_list args;
		va_start(args, format);
		const int written = vsnprintf(buffer, sizeof(buffer), format, args);
		va_end(args);
		return written > 0 ? std::string(buffer) : std::string();
	}

	SteadyStateDiagnostic& RowDiagnostic()
	{
		static SteadyStateDiagnostic diagnostic("rowDiag");
		return diagnostic;
	}

	// The manager line carries measured RTT, which moves every frame while a
	// list is on screen, so this one keeps a rate floor. The others describe
	// discrete states and change only when something really happened.
	SteadyStateDiagnostic& RankedListMgrDiagnostic()
	{
		static SteadyStateDiagnostic diagnostic("rankedListMgrDiag", 1000);
		return diagnostic;
	}

	SteadyStateDiagnostic& VisibilityDiagnostic()
	{
		static SteadyStateDiagnostic diagnostic("visibility check");
		return diagnostic;
	}

	// The deep diagnostics below reach into the game's ranked-list manager and
	// call through its vtable. That is only meaningful on the screens where a
	// ranked list can exist, and doing it anywhere else was both pointless and
	// the mod's only per-frame indirect call into game code while sitting in a
	// training match. gstate/state are plain memory reads, so this gate is free.
	bool RankedDiagnosticsAreRelevant(int gstate, int state)
	{
		return gstate == GameState_MainMenu && state == 4;
	}

	// Matchmaking-layer liveness polling (RequestLobbyData round-robin).
	// Spacing bounds the request rate at ~4/s (Steam's limits are
	// undocumented - watch a test session's log for LobbyDataUpdate callbacks
	// drying up, the throttling symptom); the interval is how stale a single
	// lobby's data may get with a full 20-lobby list (20 * 250ms = 5s cycle,
	// matching the interval exactly).
	constexpr unsigned long long kLivenessRequestSpacingMs = 250;
	constexpr unsigned long long kLobbyLivenessIntervalMs = 5 * 1000;
	// Liveness entries whose lobby stopped being listed get pruned; broken-
	// lobby marks are kept much longer (a wedged host keeps its zombie lobby
	// alive for hours) but still pruned eventually as a leak guard.
	constexpr unsigned long long kLivenessPruneMs = 10 * 60 * 1000;
	constexpr unsigned long long kBrokenLobbyPruneMs = 3 * 60 * 60 * 1000;

	const char* ChatRoomEnterResponseName(unsigned int response)
	{
		switch (response)
		{
		case 1: return "Success";
		case 2: return "DoesntExist";
		case 3: return "NotAllowed";
		case 4: return "Full";
		case 5: return "Error";
		case 6: return "Banned";
		case 7: return "Limited";
		case 8: return "ClanDisabled";
		case 9: return "CommunityBan";
		case 10: return "MemberBlockedYou";
		case 11: return "YouBlockedMember";
		default: return "Unknown";
		}
	}
}

RankedListConnectionFilter::RankedListConnectionFilter()
{
}

RankedListConnectionFilter& RankedListConnectionFilter::GetInstance()
{
	static RankedListConnectionFilter instance;
	return instance;
}

void RankedListConnectionFilter::LobbyListResultProxy::Run(void* pvParam)
{
	RankedListConnectionFilter& filter = RankedListConnectionFilter::GetInstance();
	filter.OnLobbyListResultDelivered(pvParam, false, filter.m_pendingApiCall);
}

void RankedListConnectionFilter::LobbyListResultProxy::Run(void* pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall)
{
	RankedListConnectionFilter::GetInstance().OnLobbyListResultDelivered(pvParam, bIOFailure, hSteamAPICall);
}

void RankedListConnectionFilter::OnP2PSessionConnectFail(P2PSessionConnectFail_t* pParam)
{
	if (!pParam)
	{
		return;
	}

	// Steam's own verdict that this peer can't be reached - may arrive well
	// after our short hold window (observed ~20s for true-dead peers). Feeds
	// the reputation cache so the peer vanishes on the next list refresh.
	const uint64_t steamId = pParam->m_steamIDRemote.ConvertToUint64();
	PeerVerdict& verdict = m_verdicts[steamId];
	verdict.kind = PeerVerdict::Kind::ProbeUnreachable;
	verdict.verdictTickMs = GetTickCount64();
	m_probesInFlight.erase(steamId);
	LOG(1, "[RankedListFilter] P2P connect fail steamId=%llu error=%u - marked probe-unreachable\n",
		static_cast<unsigned long long>(steamId), static_cast<unsigned int>(pParam->m_eP2PSessionError));

	if (g_interfaces.pSteamNetworkingWrapper != nullptr)
	{
		g_interfaces.pSteamNetworkingWrapper->CloseP2PSessionWithUser(pParam->m_steamIDRemote);
	}
}

void RankedListConnectionFilter::MarkUnreachable(uint64_t steamId, const char* reason, bool closeSession)
{
	if (steamId == 0)
	{
		return;
	}

	PeerVerdict& verdict = m_verdicts[steamId];
	verdict.reactiveFailCount += 1;
	verdict.lastReactiveFailTickMs = GetTickCount64();

	const char* name = "<unknown>";
	if (g_interfaces.pSteamFriendsWrapper != nullptr)
	{
		const char* const resolved = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(steamId));
		if (resolved != nullptr && resolved[0] != '\0')
		{
			name = resolved;
		}
	}
	if (verdict.lastKnownName.empty() && name[0] != '<')
	{
		verdict.lastKnownName = name;
	}
	LOG(1, "[RankedListFilter] %s steamId=%llu name=\"%s\" - fail #%d (hidden temporarily)\n",
		reason, static_cast<unsigned long long>(steamId), name, verdict.reactiveFailCount);

	if (closeSession && g_interfaces.pSteamNetworkingWrapper != nullptr)
	{
		g_interfaces.pSteamNetworkingWrapper->CloseP2PSessionWithUser(CSteamID(steamId));
	}
}

void RankedListConnectionFilter::OnLobbyListRequestIssued(uint64_t apiCallHandle)
{
	// Track list activity regardless of whether the filter is enabled - the
	// hidden-players window uses this as its "search list is on screen" signal.
	m_lastListRequestTickMs = GetTickCount64();

	// New search supersedes any previous result/remap and any held delivery.
	// The reputation cache (m_verdicts) intentionally persists.
	m_hasRemapResult = false;
	m_reachableLobbies.clear();
	m_candidates.clear();
	m_gameLobbyListHandler = nullptr;
	m_heldApiCall = 0;
	// The game resets its own permutation array (identity) as part of search
	// start, so whatever custom order we wrote is gone with it.
	m_gamePermCustomized = false;
	// Restart the periodic reachability recheck cycle relative to the new
	// search's own delivery-time probes.
	m_lastListRecheckTickMs = 0;
	m_restoreExemptions.clear();
	m_liveHiddenPeers.clear();

	// The player room list requests lobbies through the same call. It gets its
	// own settings and only the sort/hide half of this file (see RoomListKind);
	// any other caller is left to the game untouched.
	if (IsInRankedNetworkFlow())
	{
		m_listKind = RoomListKind::Ranked;
	}
	else if (IsInPlayerMatchNetworkFlow())
	{
		m_listKind = RoomListKind::PlayerRooms;
	}
	else
	{
		m_listKind = RoomListKind::None;
		LOG(1, "[RankedListFilter] lobby-list request outside the ranked and player room screens - not filtered\n");
		m_pipelineState = PipelineState::Idle;
		m_pendingApiCall = 0;
		return;
	}

	// The player room list is captured even with every option off: the
	// delivery is then the game's own list in the game's own order, and
	// having it lets a sort or filter picked while the list is open apply
	// right away instead of on the next search.
	const bool capture = IsPipelineActive() || m_listKind == RoomListKind::PlayerRooms;
	if (!capture || apiCallHandle == 0)
	{
		m_pipelineState = PipelineState::Idle;
		m_pendingApiCall = 0;
		return;
	}

	m_pipelineState = PipelineState::Armed;
	m_pendingApiCall = apiCallHandle;
}

CCallbackBase* RankedListConnectionFilter::SubstituteRegisterCallResult(CCallbackBase* pCallback, uint64_t apiCallHandle)
{
	if (m_pipelineState != PipelineState::Armed ||
		pCallback == nullptr ||
		pCallback == &m_lobbyListProxy ||
		apiCallHandle == 0 ||
		apiCallHandle != m_pendingApiCall)
	{
		return pCallback;
	}

	m_gameLobbyListHandler = pCallback;
	LOG(2, "[RankedListFilter] proxied lobby-list call result (game handler 0x%p, call %llu)\n",
		static_cast<void*>(pCallback), static_cast<unsigned long long>(apiCallHandle));
	return &m_lobbyListProxy;
}

CCallbackBase* RankedListConnectionFilter::SubstituteUnregisterCallResult(CCallbackBase* pCallback, uint64_t apiCallHandle)
{
	if (pCallback != nullptr && pCallback == m_gameLobbyListHandler && apiCallHandle == m_pendingApiCall)
	{
		LOG(2, "[RankedListFilter] game cancelled proxied lobby-list call %llu\n",
			static_cast<unsigned long long>(apiCallHandle));
		m_gameLobbyListHandler = nullptr;
		m_pipelineState = PipelineState::Idle;
		m_pendingApiCall = 0;
		m_heldApiCall = 0;
		return &m_lobbyListProxy;
	}
	return pCallback;
}

void RankedListConnectionFilter::OnLobbyListResultDelivered(void* pvParam, bool bIOFailure, SteamAPICall_t hSteamAPICall)
{
	if (m_pipelineState != PipelineState::Armed ||
		(hSteamAPICall != 0 && m_pendingApiCall != 0 && hSteamAPICall != m_pendingApiCall))
	{
		LOG(2, "[RankedListFilter] ignoring stale lobby-list delivery (call %llu)\n",
			static_cast<unsigned long long>(hSteamAPICall));
		return;
	}

	// NOTE: an earlier version of this function unconditionally wiped every
	// cached gameTier here on every new list. That fixed one real bug (a
	// stale tier from an EARLIER search winning the sort for a player whose
	// brand-new row hadn't resolved yet) but caused a WORSE regression:
	// the game only creates its row/entry objects at the moment we actually
	// deliver a list (that's what triggers its own GetLobbyByIndex calls),
	// so during the hold period before delivery there is nothing fresh to
	// poll for THIS new list yet - and since only the first delivery of a
	// search ever reaches the screen (later in-place recomputations don't -
	// see "MAJOR FINDING" section in the progress doc), wiping the cache
	// here meant NO delivery ever had real tier data again. Live-confirmed:
	// 0 of 3 real deliveries in one full session used real tier data after
	// this wipe was added. Reverted - staleness is now bounded by
	// PeerVerdict::gameTierTickMs + kGameTierTtlMs in SortShownCandidates
	// instead of an unconditional wipe here.

	m_heldIOFailure = bIOFailure;
	m_heldApiCall = (hSteamAPICall != 0) ? hSteamAPICall : m_pendingApiCall;
	if (pvParam != nullptr)
	{
		memcpy(&m_heldResult, pvParam, sizeof(m_heldResult));
	}
	else
	{
		m_heldResult.m_nLobbiesMatching = 0;
	}

	if (bIOFailure || pvParam == nullptr || m_heldResult.m_nLobbiesMatching == 0 ||
		g_interfaces.pSteamMatchmakingWrapper == nullptr)
	{
		// Nothing to evaluate - hand the result straight through.
		BuildCompactedListAndDeliver("nothing to evaluate");
		return;
	}

	ISteamMatchmaking* const raw = g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking;
	for (uint32 i = 0; i < m_heldResult.m_nLobbiesMatching; ++i)
	{
		const CSteamID lobby = raw->GetLobbyByIndex(static_cast<int>(i));
		if (!lobby.IsValid())
		{
			continue;
		}
		LobbyCandidate candidate;
		candidate.lobbyId = lobby.ConvertToUint64();
		candidate.ownerSteamId = g_interfaces.pSteamMatchmakingWrapper->ResolveLobbyOwnerSteamId(lobby);
		const char* const ownerName = raw->GetLobbyData(lobby, "ownerName");
		candidate.ownerName = (ownerName != nullptr) ? ownerName : "";
		// Orphaned lobby: Steam moves ownership to the remaining member when the host leaves, but the
		// lobby data keeps advertising the old host. The game's row shows that old host, while its
		// join goes to whoever Steam says owns the lobby, so clicking "marioara" sent the join to the
		// player marioara had just played (2026-10-19, refused, and the error named him). Only judged
		// when Steam actually resolves the owner; an unresolved owner is normal for search results.
		{
			const char* const advertised = raw->GetLobbyData(lobby, "ownerID");
			if (advertised != nullptr && advertised[0] != '\0')
			{
				candidate.advertisedOwnerSteamId = std::strtoull(advertised, nullptr, 10);
			}
			const CSteamID steamOwner = raw->GetLobbyOwner(lobby);
			candidate.orphaned = steamOwner.IsValid() && candidate.advertisedOwnerSteamId != 0 &&
				steamOwner.ConvertToUint64() != candidate.advertisedOwnerSteamId;
			if (candidate.orphaned)
			{
				LOG(1, "[RankedListFilter] orphaned lobby=%llu: advertises host %llu (%s) but Steam's owner is %llu - the host left; not listed\n",
					static_cast<unsigned long long>(candidate.lobbyId),
					static_cast<unsigned long long>(candidate.advertisedOwnerSteamId),
					candidate.ownerName.empty() ? "?" : candidate.ownerName.c_str(),
					static_cast<unsigned long long>(steamOwner.ConvertToUint64()));
			}
		}
		const char* const hostLevel = raw->GetLobbyData(lobby, "RANK_HOST_LEVEL");
		if (hostLevel != nullptr && hostLevel[0] != '\0')
		{
			char* end = nullptr;
			const long parsedLevel = std::strtol(hostLevel, &end, 10);
			if (end != hostLevel && parsedLevel >= 0 && parsedLevel <= 63)
			{
				candidate.internalRankLevel = static_cast<int>(parsedLevel);
			}
		}
		// NOTE (2026-07-12): an earlier version read the "HOST_NETCOLOR" lobby
		// metadata key here and used it as the connection sort key. That key
		// IS what fills the row entry's +0x74 byte (instruction-level verified
		// against the FUN_0046fcc0 switch jump table) - but +0x74 only drives
		// the row's small colored ICON, not the numeric 0-4 Delay column the
		// user actually compares against. The Delay digit is rendered from
		// entry+0x78 (viewer-measured average RTT, bucketed by FUN_004a6620) -
		// see the progress doc's 2026-07-12 "Delay column source" section.
		// PollGameListAndApplyOrder() now reads that RTT field; no metadata tier read here.
		if (candidate.ownerSteamId != 0 && !candidate.ownerName.empty())
		{
			// Keep the freshest display name on record for the hidden-players UI.
			const auto verdictIt = m_verdicts.find(candidate.ownerSteamId);
			if (verdictIt != m_verdicts.end())
			{
				verdictIt->second.lastKnownName = candidate.ownerName;
			}
		}
		if (m_listKind == RoomListKind::PlayerRooms)
		{
			// Seed the sort keys for the delivery-time order; the live pass
			// replaces them with what the game's node actually holds.
			candidate.members = raw->GetNumLobbyMembers(lobby);
			const char* const memberMax = raw->GetLobbyData(lobby, "PLAYER_MEMBER_MAX");
			if (memberMax != nullptr && memberMax[0] != '\0')
			{
				candidate.memberMax = std::atoi(memberMax);
			}
		}
		m_candidates.push_back(candidate);
		// Reachability probes open a P2P session to the host - ranked only.
		if (m_listKind == RoomListKind::Ranked)
		{
			StartProbeIfNeeded(candidate.ownerSteamId);
		}

		// Seed/refresh the matchmaking-layer liveness entry. Being listed in a
		// fresh delivery counts as existing (Steam just returned it), but the
		// member count still comes from the RequestLobbyData round-robin.
		const unsigned long long nowMs = GetTickCount64();
		LobbyLiveness& liveness = m_lobbyLiveness[candidate.lobbyId];
		liveness.lobbyId = candidate.lobbyId;
		liveness.ownerSteamId = candidate.ownerSteamId;
		liveness.lastListedTickMs = nowMs;
		liveness.exists = true;

		// Broken-lobby recovery signal: the owner is advertising a DIFFERENT
		// lobby id than the one marked broken - their client made a fresh
		// room, so the wedge is over. Clear every stale mark for this owner.
		if (candidate.ownerSteamId != 0)
		{
			for (auto it = m_brokenLobbies.begin(); it != m_brokenLobbies.end();)
			{
				if (it->second.ownerSteamId == candidate.ownerSteamId &&
					it->first != candidate.lobbyId)
				{
					LOG(1, "[RankedListFilter] broken-room mark cleared: owner=%llu (%s) now advertises lobby=%llu (broken one was %llu)\n",
						static_cast<unsigned long long>(candidate.ownerSteamId),
						candidate.ownerName.empty() ? "?" : candidate.ownerName.c_str(),
						static_cast<unsigned long long>(candidate.lobbyId),
						static_cast<unsigned long long>(it->first));
					it = m_brokenLobbies.erase(it);
				}
				else
				{
					++it;
				}
			}
		}
	}

	// Prune liveness entries whose lobby hasn't been listed for a while, and
	// (leak guard only) very old broken marks.
	{
		const unsigned long long nowMs = GetTickCount64();
		for (auto it = m_lobbyLiveness.begin(); it != m_lobbyLiveness.end();)
		{
			if (nowMs - it->second.lastListedTickMs > kLivenessPruneMs)
			{
				it = m_lobbyLiveness.erase(it);
			}
			else
			{
				++it;
			}
		}
		for (auto it = m_brokenLobbies.begin(); it != m_brokenLobbies.end();)
		{
			if (nowMs - it->second.markTickMs > kBrokenLobbyPruneMs)
			{
				it = m_brokenLobbies.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	// Deliver immediately, always - no hold. Hiding uses whatever the
	// reputation cache already knows; anything that resolves in the next few
	// seconds (probes, the game's own Delay measurements) reaches the screen
	// through PollGameListAndApplyOrder()'s live permutation rewrites instead
	// of a pre-delivery wait. This removes the 2s/6s search delay entirely,
	// per explicit user request (2026-07-12).
	LOG(1, "[RankedListFilter] lobby list received: %u lobbies, delivering immediately\n",
		static_cast<unsigned int>(m_heldResult.m_nLobbiesMatching));
	BuildCompactedListAndDeliver("immediate");
}

void RankedListConnectionFilter::StartProbeIfNeeded(uint64_t steamId, bool force)
{
	if (steamId == 0 || m_probesInFlight.find(steamId) != m_probesInFlight.end())
	{
		return;
	}

	const unsigned long long now = GetTickCount64();
	const auto it = m_verdicts.find(steamId);
	if (it != m_verdicts.end())
	{
		const PeerVerdict& verdict = it->second;
		// force (the periodic whole-list recheck) skips the freshness gates:
		// the whole point is re-measuring peers whose verdict is still
		// within TTL, in both directions (restore recovered peers quickly,
		// re-confirm dead ones).
		if (!force)
		{
			if (verdict.kind == PeerVerdict::Kind::Reachable &&
				now - verdict.verdictTickMs < kReachableTtlMs)
			{
				return; // verdict still fresh
			}
			if (verdict.kind == PeerVerdict::Kind::ProbeUnreachable &&
				now - verdict.verdictTickMs < kProbeUnreachableTtlMs)
			{
				return; // verdict still fresh
			}
		}
	}

	m_probesInFlight[steamId] = now;

	if (g_interfaces.pSteamNetworkingWrapper != nullptr)
	{
		const uint8_t probeByte = 0;
		g_interfaces.pSteamNetworkingWrapper->SendP2PPacket(
			CSteamID(steamId), &probeByte, sizeof(probeByte), k_EP2PSendReliable, kProbeChannel);
	}
}

void RankedListConnectionFilter::PollProbes()
{
	if (g_interfaces.pSteamNetworkingWrapper == nullptr || m_probesInFlight.empty())
	{
		return;
	}

	const unsigned long long now = GetTickCount64();
	for (auto it = m_probesInFlight.begin(); it != m_probesInFlight.end();)
	{
		const uint64_t steamId = it->first;
		P2PSessionState_t state = {};
		if (!g_interfaces.pSteamNetworkingWrapper->GetP2PSessionState(CSteamID(steamId), &state))
		{
			++it;
			continue;
		}

		if (state.m_bConnectionActive)
		{
			PeerVerdict& verdict = m_verdicts[steamId];
			verdict.kind = PeerVerdict::Kind::Reachable;
			verdict.verdictTickMs = now;
			// Keep the FIRST establishment time - the periodic whole-list
			// recheck re-probes sessions that are often still open, which
			// resolves in one pump (~16ms) and would otherwise flatten the
			// fallback sort metric for every reachable peer.
			if (verdict.probeElapsedMs == ~0ull)
			{
				verdict.probeElapsedMs = now - it->second;
			}
			verdict.usedRelay = state.m_bUsingRelay != 0;
			LOG(1, "[RankedListFilter] probe steamId=%llu reachable=1 relay=%u elapsedMs=%llu\n",
				static_cast<unsigned long long>(steamId),
				static_cast<unsigned int>(state.m_bUsingRelay),
				verdict.probeElapsedMs);
			it = m_probesInFlight.erase(it);
		}
		else if (state.m_eP2PSessionError != k_EP2PSessionErrorNone)
		{
			PeerVerdict& verdict = m_verdicts[steamId];
			verdict.kind = PeerVerdict::Kind::ProbeUnreachable;
			verdict.verdictTickMs = now;
			LOG(1, "[RankedListFilter] probe steamId=%llu reachable=0 error=%u\n",
				static_cast<unsigned long long>(steamId),
				static_cast<unsigned int>(state.m_eP2PSessionError));
			g_interfaces.pSteamNetworkingWrapper->CloseP2PSessionWithUser(CSteamID(steamId));
			it = m_probesInFlight.erase(it);
		}
		else
		{
			++it; // still connecting - keep polling on future pumps
		}
	}
}

uint8_t* RankedListConnectionFilter::ResolveGameRowListStruct() const
{
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase == 0)
	{
		return nullptr;
	}

	const void* const* const slot =
		reinterpret_cast<const void* const*>(moduleBase + kRankedListMgrSlotRva);
	if (IsBadReadPtr(slot, sizeof(void*)))
	{
		return nullptr;
	}
	const void* const mgr = *slot;
	if (mgr == nullptr || IsBadReadPtr(mgr, sizeof(void*)))
	{
		return nullptr;
	}
	const void* const vtable = *reinterpret_cast<const void* const*>(mgr);
	if (vtable == nullptr || IsBadReadPtr(reinterpret_cast<const uint8_t*>(vtable) + 0x1c, sizeof(void*)))
	{
		return nullptr;
	}

	typedef void*(__thiscall * GetListStructFn)(void*);
	const GetListStructFn getListStruct =
		*reinterpret_cast<const GetListStructFn*>(reinterpret_cast<uintptr_t>(vtable) + 0x1c);
	if (getListStruct == nullptr)
	{
		return nullptr;
	}
	void* const listStruct = getListStruct(const_cast<void*>(mgr));
	if (listStruct == nullptr ||
		IsBadReadPtr(reinterpret_cast<const uint8_t*>(listStruct) + 0xae8, sizeof(int32_t)))
	{
		return nullptr;
	}
	return reinterpret_cast<uint8_t*>(listStruct);
}

void RankedListConnectionFilter::WriteIdentityGamePermutation()
{
	uint8_t* const listStruct = ResolveGameRowListStruct();
	if (listStruct == nullptr)
	{
		return;
	}
	int32_t* const perm = reinterpret_cast<int32_t*>(listStruct + 0xaf4);
	if (IsBadWritePtr(perm, sizeof(int32_t) * kGamePermSlots))
	{
		return;
	}
	// Same write the game's own search-start reset (FUN_004a5430) performs:
	// perm[i] = i for all 50 slots.
	for (int32_t i = 0; i < kGamePermSlots; ++i)
	{
		perm[i] = i;
	}
	m_gamePermCustomized = false;
}

uint8_t* RankedListConnectionFilter::ResolveRankedResultWidget() const
{
	return ResolveResultWidgetByConfig(kRankedResultConfigStrRva);
}

uint8_t* RankedListConnectionFilter::ResolvePlayerRoomResultWidget() const
{
	return ResolveResultWidgetByConfig(kPlayerRoomResultConfigStrRva);
}

uint8_t* RankedListConnectionFilter::ResolveCurrentResultWidget() const
{
	return (m_listKind == RoomListKind::PlayerRooms)
		? ResolvePlayerRoomResultWidget() : ResolveRankedResultWidget();
}

uint8_t* RankedListConnectionFilter::ResolveResultWidgetByConfig(uintptr_t configStrRva) const
{
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase == 0)
	{
		return nullptr;
	}
	// Lazy-init guard first - never touch the context before the game built it.
	const uint8_t* const guard = reinterpret_cast<const uint8_t*>(moduleBase + kUiContextGuardRva);
	if (IsBadReadPtr(guard, 1) || (*guard & 1) == 0)
	{
		return nullptr;
	}
	const uint8_t* const ctx = reinterpret_cast<const uint8_t*>(moduleBase + kUiContextRva);
	if (IsBadReadPtr(ctx + kUiWidgetPoolOffset, sizeof(void*)))
	{
		return nullptr;
	}
	uint8_t* const pool = *reinterpret_cast<uint8_t* const*>(ctx + kUiWidgetPoolOffset);
	if (pool == nullptr)
	{
		return nullptr;
	}
	const void* const rankedConfigStr =
		reinterpret_cast<const void*>(moduleBase + configStrRva);

	for (int i = 0; i < 4; ++i)
	{
		uint8_t* const container = pool + static_cast<uintptr_t>(i) * kUiContainerStride;
		if (IsBadReadPtr(container, kUiContainerConfigOffset + sizeof(void*)))
		{
			return nullptr;
		}
		if (*reinterpret_cast<const int32_t*>(container + kUiContainerInUseOffset) == 0 ||
			*reinterpret_cast<void* const*>(container + kUiContainerConfigOffset) != rankedConfigStr)
		{
			continue;
		}

		uint8_t* const widget = container + kUiContainerWidgetOffset;
		if (IsBadWritePtr(widget + kWidgetCountOffset, sizeof(int32_t)))
		{
			return nullptr;
		}
		return widget;
	}
	return nullptr;
}

void RankedListConnectionFilter::FixupRankedResultWidget(int32_t shownCount)
{
	if (shownCount < 0)
	{
		return;
	}
	uint8_t* const widget = ResolveCurrentResultWidget();
	if (widget == nullptr)
	{
		return;
	}
	{
		int32_t* const count = reinterpret_cast<int32_t*>(widget + kWidgetCountOffset);
		int32_t* const pageM1 = reinterpret_cast<int32_t*>(widget + kWidgetPageM1Offset);
		int32_t* const cursor = reinterpret_cast<int32_t*>(widget + kWidgetCursorOffset);
		int32_t* const bottom = reinterpret_cast<int32_t*>(widget + kWidgetBottomRowOffset);
		int32_t* const scrollTop = reinterpret_cast<int32_t*>(widget + kWidgetScrollTopOffset);

		const int32_t cap = (shownCount < kGamePermSlots) ? shownCount : kGamePermSlots;
		if (*count == cap)
		{
			return; // already consistent - the common case, nothing to write
		}
		LOG(1, "[RankedListFilter] widget fixup: count %d -> %d (cursor=%d top=%d)\n",
			*count, cap, *cursor, *scrollTop);
		*count = cap;
		const int32_t lastIndex = cap > 0 ? cap - 1 : 0;
		const int32_t newPageM1 = (lastIndex < kWidgetMaxPageM1) ? lastIndex : kWidgetMaxPageM1;
		*pageM1 = newPageM1;
		if (*cursor > lastIndex)
		{
			*cursor = lastIndex;
		}
		if (*cursor < 0)
		{
			*cursor = 0;
		}
		// Keep the visible window valid: top in [0, count-1-pageM1], bottom =
		// top + pageM1, cursor within [top, bottom].
		int32_t maxTop = lastIndex - newPageM1;
		if (maxTop < 0)
		{
			maxTop = 0;
		}
		if (*scrollTop > maxTop)
		{
			*scrollTop = maxTop;
		}
		if (*scrollTop < 0)
		{
			*scrollTop = 0;
		}
		if (*cursor < *scrollTop)
		{
			*scrollTop = *cursor;
		}
		if (*cursor > *scrollTop + newPageM1)
		{
			*scrollTop = *cursor - newPageM1;
		}
		*bottom = *scrollTop + newPageM1;

		// Per-slot active flags: exactly the rows 0..count-1, like the
		// builder leaves them. (Re-activated slots past a game rebuild that
		// used a shrunk count get their info-string pointer refreshed by the
		// game's own next rebuild; the renderer reads row content live from
		// the entries, not from the slots.)
		for (int32_t slot = 0; slot < kGamePermSlots; ++slot)
		{
			uint8_t* const slotPtr = widget + kWidgetSlotArrayOffset +
				static_cast<uintptr_t>(slot) * kWidgetSlotStride;
			if (IsBadWritePtr(slotPtr + 4, sizeof(int32_t)))
			{
				break;
			}
			*reinterpret_cast<int32_t*>(slotPtr + 4) = (slot < cap) ? 1 : 0;
		}
		return;
	}
}

namespace
{
	// The live row permutation/payload swaps below are only safe while the user is
	// actually BROWSING the results list: state==4 && state1 in {36,38,39}
	// (RankedAutomationHarness::IsRankedSearchResultsState). Every other state1 in
	// the ranked flow is a window where the game is resolving or re-resolving a
	// clicked row through these same structures:
	//   - 40-42: click pressed, state machine still latching perm[cursor] into the
	//     connect request (FUN_004a89d0 runs from a later state-machine tick, not
	//     the input frame itself - state1=42 observed live between 39 and 43).
	//   - 43-48: the connect/confirmation resolution band (the ONLY band the
	//     previous fix froze - too narrow, reproduced wrong-player again
	//     2026-07-19 22:09, DEBUG.txt: clicked HYUCKUMEN, popup showed
	//     castroluisangel99).
	//   - 30/31/34: entry menu / post-confirm screens. The list is not visible,
	//     deliveries still arrive in the background, and the connect flow keeps
	//     re-resolving its latched row index every frame - mutating here can
	//     retarget a pending connection to a different player.
	// So: freeze in ALL ranked states except the browsable-list band. When the
	// struct is unreadable or state!=4 (not in the ranked flow at all), don't
	// freeze - preserves the pre-existing cleanup behavior outside ranked.
	bool IsRankedListSafeToMutate()
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return true;
		}

		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (IsBadReadPtr(network, 0x08))
		{
			return true;
		}

		const int32_t state = *reinterpret_cast<const int32_t*>(network + 0x00);
		const int32_t state1 = *reinterpret_cast<const int32_t*>(network + 0x04);
		if (state == kNetTaskPlayerMatch)
		{
			// Player room list: browsing is 0x4A while the task is waiting for
			// input. The click clears task+0x1C in the UI handler and the task
			// reads perm[task+0x1EC] on its next tick (0x4ACA45), then again
			// when 0x4D latches the join (0x4A89FB) - both through perm, so
			// holding perm and the payloads still from the click to the end of
			// the join is all the click needs. 0x4B/0x4D/0x4E (dialogs, join)
			// fall outside and freeze too.
			if (state1 != kPlayerMatchRoomList ||
				IsBadReadPtr(network + kNetTaskAwaitingInputOffset, sizeof(int32_t)))
			{
				return false;
			}
			return *reinterpret_cast<const int32_t*>(network + kNetTaskAwaitingInputOffset) == 1;
		}
		if (state != 4)
		{
			return true;
		}
		return state1 == 36 || state1 == 38 || state1 == 39;
	}
}

void RankedListConnectionFilter::OnRankedRowClickLatch(void* screenCtrl)
{
	// Called by the JMP hook on the game's row-click latch (FUN_004a89d0, VA
	// 0x4A89D0) at the exact moment the game is about to read
	// perm[screenCtrl+0x1EC] as the clicked row. The game keeps that +0x1EC
	// selection index SEPARATE from the list widget's cursor
	// (widget+0x15D78): they move together under normal input, but the mod's
	// widget-cursor writes (the live-shrink clamp and cursor-follow) only
	// touch the widget copy, so the two drift apart and the click resolves a
	// different row than the highlighted one (live-proven 2026-07-19
	// 23:25:07: widget cursor 3 = Honk highlighted, game joined CassetteCase
	// from display slot 7). Rewriting +0x1EC from the widget cursor here
	// makes the click always resolve exactly the highlighted row.
	if (screenCtrl == nullptr)
	{
		return;
	}
	int32_t* const ctrlCursor =
		reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(screenCtrl) + 0x1EC);
	if (IsBadWritePtr(ctrlCursor, sizeof(int32_t)))
	{
		return;
	}
	uint8_t* const widget = ResolveCurrentResultWidget();
	if (widget == nullptr ||
		IsBadReadPtr(widget + kWidgetCursorOffset, sizeof(int32_t)) ||
		IsBadReadPtr(widget + kWidgetCountOffset, sizeof(int32_t)))
	{
		LOG(1, "[RankedListFilter] click latch: widget unresolvable, ctrl cursor %d left as-is\n",
			*ctrlCursor);
		return;
	}
	const int32_t widgetCursor = *reinterpret_cast<const int32_t*>(widget + kWidgetCursorOffset);
	const int32_t widgetCount = *reinterpret_cast<const int32_t*>(widget + kWidgetCountOffset);
	if (widgetCursor < 0 || widgetCursor >= kGamePermSlots ||
		(widgetCount > 0 && widgetCursor >= widgetCount))
	{
		LOG(1, "[RankedListFilter] click latch: widget cursor %d out of range (count=%d), ctrl cursor %d left as-is\n",
			widgetCursor, widgetCount, *ctrlCursor);
		return;
	}
	if (*ctrlCursor != widgetCursor)
	{
		LOG(1, "[RankedListFilter] click latch: ctrl cursor %d -> widget cursor %d (desync corrected)\n",
			*ctrlCursor, widgetCursor);
		*ctrlCursor = widgetCursor;
	}
	else
	{
		LOG(1, "[RankedListFilter] click latch: cursor %d (already in sync)\n", widgetCursor);
	}
}

int32_t RankedListConnectionFilter::ResolveClickedLogicalRow(void* screenCtrl)
{
	// Vanilla-exact fallback: whatever the game itself would have pushed.
	int32_t fallback = 0;
	if (screenCtrl != nullptr)
	{
		const int32_t* const ctrlCursor = reinterpret_cast<const int32_t*>(
			reinterpret_cast<const uint8_t*>(screenCtrl) + 0x1EC);
		if (!IsBadReadPtr(ctrlCursor, sizeof(int32_t)))
		{
			fallback = *ctrlCursor;
		}
	}

	// The game frees the list widget within ~30ms of the click leaving the
	// browsable band, BEFORE this latch runs (live-proven 23:49:43), so live
	// resolution here usually fails. The cache below is refreshed every live
	// pass tick and one final time at freeze-engage (the click itself); a
	// fresh cache is authoritative for which row was highlighted.
	const auto cachedOrFallback = [this, fallback](const char* why) -> int32_t
	{
		const unsigned long long now = GetTickCount64();
		if (m_pendingClickLogicalRow >= 0 && m_pendingClickCacheTickMs != 0 &&
			now - m_pendingClickCacheTickMs < 3000)
		{
			LOG(1, "[RankedListFilter] click push: %s - using cached logical %d (slot %d, %llums old)%s\n",
				why, m_pendingClickLogicalRow, m_pendingClickCursorSlot,
				now - m_pendingClickCacheTickMs,
				(m_pendingClickLogicalRow == fallback) ? " (no change)" : " (CORRECTED)");
			return m_pendingClickLogicalRow;
		}
		LOG(1, "[RankedListFilter] click push: %s and no fresh cache - keeping game index %d\n",
			why, fallback);
		return fallback;
	};

	uint8_t* const widget = ResolveCurrentResultWidget();
	uint8_t* const listStruct = ResolveGameRowListStruct();
	if (widget == nullptr || listStruct == nullptr ||
		IsBadReadPtr(widget + kWidgetCursorOffset, sizeof(int32_t)) ||
		IsBadReadPtr(widget + kWidgetCountOffset, sizeof(int32_t)))
	{
		return cachedOrFallback("widget/list unresolvable");
	}
	const int32_t slot = *reinterpret_cast<const int32_t*>(widget + kWidgetCursorOffset);
	const int32_t count = *reinterpret_cast<const int32_t*>(widget + kWidgetCountOffset);
	const int32_t* const perm = reinterpret_cast<const int32_t*>(listStruct + 0xaf4);
	if (slot < 0 || slot >= kGamePermSlots || (count > 0 && slot >= count) ||
		IsBadReadPtr(perm, sizeof(int32_t) * kGamePermSlots))
	{
		return cachedOrFallback("widget cursor out of range");
	}
	const int32_t logical = perm[slot];
	if (logical < 0 || logical >= kGamePermSlots)
	{
		return cachedOrFallback("perm[cursor] invalid");
	}
	LOG(1, "[RankedListFilter] click push: game index %d -> logical %d (widget cursor slot %d)%s\n",
		fallback, logical, slot, (fallback == logical) ? " (no change)" : " (CORRECTED)");
	return logical;
}

void RankedListConnectionFilter::LogClickResolutionSnapshot()
{
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	uint8_t* const listStruct = ResolveGameRowListStruct();
	if (moduleBase == 0 || listStruct == nullptr)
	{
		return;
	}

	const int32_t count = *reinterpret_cast<const int32_t*>(listStruct + 0xae8);

	// The game's click handler (FUN_004a89d0) latches perm[cursor] as a byte
	// into the connect-request struct at listStruct+0x3D8: row index at +0x36D
	// (abs +0x745), request type at +0x374 (abs +0x74C, 1 = row-connect). At
	// freeze-engage time the latch may or may not have run yet - both reads
	// are logged so either ordering is attributable.
	int32_t latchedRow = -1;
	int32_t requestType = -1;
	if (!IsBadReadPtr(listStruct + 0x745, 1))
	{
		latchedRow = *reinterpret_cast<const uint8_t*>(listStruct + 0x745);
	}
	if (!IsBadReadPtr(listStruct + 0x74C, sizeof(int32_t)))
	{
		requestType = *reinterpret_cast<const int32_t*>(listStruct + 0x74C);
	}

	int32_t cursor = -1;
	int32_t scrollTop = -1;
	uint8_t* const widget = ResolveCurrentResultWidget();
	if (widget != nullptr && !IsBadReadPtr(widget + kWidgetCursorOffset, sizeof(int32_t)))
	{
		cursor = *reinterpret_cast<const int32_t*>(widget + kWidgetCursorOffset);
		scrollTop = *reinterpret_cast<const int32_t*>(widget + kWidgetScrollTopOffset);
	}

	const int32_t* const perm = reinterpret_cast<const int32_t*>(listStruct + 0xaf4);
	int32_t cursorPhys = -1;
	if (!IsBadReadPtr(perm, sizeof(int32_t) * kGamePermSlots) &&
		cursor >= 0 && cursor < kGamePermSlots)
	{
		cursorPhys = perm[cursor];
	}

	// Resolve both the cursor's row and the latched row to steamId+name so a
	// wrong-player popup can be pinned to either "latch != cursor" (cursor
	// desync) or "latch == cursor but resolved elsewhere later" (post-latch
	// mutation / game repopulate).
	typedef void* (__thiscall * WalkRowListFn)(void*, int32_t);
	const WalkRowListFn walkRowList = reinterpret_cast<WalkRowListFn>(moduleBase + kWalkRowListRva);
	uint64_t cursorSteamId = 0;
	uint64_t latchedSteamId = 0;
	const auto readRowSteamId = [&](int32_t physical) -> uint64_t
	{
		if (physical < 0 || physical >= kGamePermSlots)
		{
			return 0;
		}
		void* const entry = walkRowList(listStruct, physical);
		if (entry == nullptr || IsBadReadPtr(entry, 0x118))
		{
			return 0;
		}
		const void* const idSubObj = *reinterpret_cast<void* const*>(reinterpret_cast<uint8_t*>(entry) + 0x114);
		if (idSubObj == nullptr ||
			IsBadReadPtr(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc, sizeof(uint32_t) * 2))
		{
			return 0;
		}
		const uint32_t lo = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc);
		const uint32_t hi = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0x10);
		return (static_cast<uint64_t>(hi) << 32) | lo;
	};
	cursorSteamId = readRowSteamId(cursorPhys);
	latchedSteamId = readRowSteamId(latchedRow);
	const auto nameOf = [this](uint64_t steamId) -> const char*
	{
		if (steamId == 0)
		{
			return "?";
		}
		for (const LobbyCandidate& candidate : m_candidates)
		{
			if (candidate.ownerSteamId == steamId && !candidate.ownerName.empty())
			{
				return candidate.ownerName.c_str();
			}
		}
		return "?";
	};

	const unsigned long long now = GetTickCount64();
	// Final cache refresh at the click itself: the game frees the list widget
	// within ~30ms of leaving the browsable band (live-proven 23:49:43: this
	// snapshot resolved cursor=5/perm fine, the push hook 33ms later couldn't
	// resolve the widget anymore). This is the last moment resolution works,
	// and the push hook consumes this cache when live resolution fails.
	if (cursor >= 0 && cursorPhys >= 0 && cursorPhys < kGamePermSlots)
	{
		m_pendingClickLogicalRow = cursorPhys;
		m_pendingClickCursorSlot = cursor;
		m_pendingClickCacheTickMs = now;
	}
	LOG(1, "[RankedListFilter] click snapshot: cursor=%d top=%d count=%d perm[cursor]=%d cursorRow=%llu(%s) latchedRow=%d reqType=%d latchedTarget=%llu(%s) msSinceMutation=%llu msSinceDelivery=%llu\n",
		cursor, scrollTop, count, cursorPhys,
		static_cast<unsigned long long>(cursorSteamId), nameOf(cursorSteamId),
		latchedRow, requestType,
		static_cast<unsigned long long>(latchedSteamId), nameOf(latchedSteamId),
		m_lastMutationTickMs != 0 ? now - m_lastMutationTickMs : 0ull,
		m_lastDeliveryTickMs != 0 ? now - m_lastDeliveryTickMs : 0ull);
}

void RankedListConnectionFilter::PollGameListAndApplyOrder()
{
	// A player room list is only touched on the player match screens. Once a
	// room is joined (task 7) or the menu is left, the list is dead weight the
	// game may still read back; the next search starts from identity anyway.
	if (m_listKind == RoomListKind::PlayerRooms && !IsInPlayerMatchNetworkFlow())
	{
		return;
	}
	const bool safeToMutate = IsRankedListSafeToMutate();
	if (m_liveOrderFrozen == safeToMutate)
	{
		// Log freeze engage/release once per transition, not per 400ms tick -
		// and only while the pipeline is actually doing something, so menu
		// navigation with the features off doesn't spam the log.
		m_liveOrderFrozen = !safeToMutate;
		if (m_hasRemapResult && IsPipelineActive())
		{
			LOG(1, "[RankedListFilter] live mutations %s (list %s browsable)\n",
				m_liveOrderFrozen ? "FROZEN" : "resumed",
				m_liveOrderFrozen ? "not" : "is");
			if (m_liveOrderFrozen)
			{
				// A freeze engage right after the browsable band is (almost
				// always) a row click - dump everything needed to attribute a
				// wrong-player report to a specific hole: what the cursor was
				// on, what the game latched, and how fresh our last mutation
				// was relative to the click.
				LogClickResolutionSnapshot();
			}
		}
	}
	if (!safeToMutate)
	{
		// A row click is being resolved (or a connect is pending, or the list
		// screen simply isn't the one on screen) - leave the permutation, node
		// payloads, row count and widget untouched so whatever row memory the
		// game reads back matches what the user actually clicked.
		return;
	}

	if (!m_hasRemapResult || m_candidates.empty() || !IsPipelineActive())
	{
		// Features were turned off (or nothing delivered): put everything
		// back the way the game expects it, once - identity permutation,
		// the full game-authored row count, and the widget bounds. All-live
		// filtering means turning the features off restores the full list
		// immediately, no refresh needed.
		if (m_gamePermCustomized)
		{
			WriteIdentityGamePermutation();
			if (m_gameListOrigCount > 0)
			{
				uint8_t* const listStructOff = ResolveGameRowListStruct();
				if (listStructOff != nullptr &&
					!IsBadWritePtr(listStructOff + 0xae8, sizeof(int32_t)))
				{
					*reinterpret_cast<int32_t*>(listStructOff + 0xae8) = m_gameListOrigCount;
					m_gameListLastCountWritten = m_gameListOrigCount;
					FixupRankedResultWidget(m_gameListOrigCount);
				}
			}
			m_liveHiddenPeers.clear();
			m_lastHiddenCount = 0;
		}
		return;
	}

	const unsigned long long now = GetTickCount64();
	if (now - m_lastLiveOrderTickMs < 400)
	{
		return;
	}
	m_lastLiveOrderTickMs = now;

	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	uint8_t* const listStruct = ResolveGameRowListStruct();
	if (moduleBase == 0 || listStruct == nullptr)
	{
		return;
	}
	int32_t* const countField = reinterpret_cast<int32_t*>(listStruct + 0xae8);
	if (IsBadWritePtr(countField, sizeof(int32_t)))
	{
		return;
	}
	const int32_t countRead = *countField;

	// --- Count resync: learn the game-authored full row count. ---
	// The game's populate pass (FUN_0046d890) rewrites node payloads and the
	// count on its own tick shortly after each delivery (and again on
	// spontaneous repopulates, e.g. lobby-metadata updates re-running it from
	// the cached records). Any count value we did not write ourselves is
	// game-authored and defines the true full list size. While a resync is
	// pending right after a delivery, the count may still be a stale value
	// from before the populate pass - hands off until it is unambiguous.
	if (m_gameListResyncPending)
	{
		if (countRead != m_gameListLastCountWritten || now - m_lastDeliveryTickMs > 1500)
		{
			// Either the populate pass visibly ran (count differs from
			// whatever we last wrote), or enough time passed that it
			// certainly ran and its kept-count merely coincides with the old
			// value. Both ways the current count is game-authored.
			m_gameListOrigCount = countRead;
			m_gameListLastCountWritten = countRead;
			m_gameListResyncPending = false;
		}
		else
		{
			return;
		}
	}
	else if (countRead != m_gameListLastCountWritten)
	{
		// The game changed the count outside a delivery we know about
		// (spontaneous repopulate, or the search-start clear zeroing it).
		// Re-learn it. A spontaneous repopulate also resurrects any rows we
		// had hidden - the partition below re-hides them within this pass.
		m_gameListOrigCount = countRead;
		m_gameListLastCountWritten = countRead;
	}

	const int32_t orig = (m_gameListOrigCount < kGamePermSlots) ? m_gameListOrigCount : kGamePermSlots;
	if (orig <= 0)
	{
		return;
	}
	int32_t* const perm = reinterpret_cast<int32_t*>(listStruct + 0xaf4);
	if (IsBadWritePtr(perm, sizeof(int32_t) * kGamePermSlots))
	{
		return;
	}

	typedef void* (__thiscall * WalkRowListFn)(void*, int32_t);
	const WalkRowListFn walkRowList = reinterpret_cast<WalkRowListFn>(moduleBase + kWalkRowListRva);

	// Pass 1: walk ALL delivered rows (0..orig-1, including any currently
	// parked past a shrunk count - the node chain is a physical pool the
	// walker traverses without bounds checks, and tail nodes still hold the
	// payloads parked there) and harvest node pointer, Steam64 identity
	// (entry+0x114 -> +0xc/+0x10, attached synchronously at populate) and
	// Delay RTT (entry+0x78, resolves asynchronously, -1 until then).
	struct LiveRow
	{
		uint8_t* node = nullptr;
		uint64_t steamId = 0;
		int32_t rttMs = -1;        // entry+0x78, -1 until the game resolves it
		int16_t rttFilter = 0;     // entry+0x10a, RANK_RTT_FILTER (host requirement)
		int16_t areaFilter = 0;    // entry+0x5e, RANK_AREA_FILTER (secondary requirement)
		uint8_t netColor = 0xFF;   // entry+0x74, HOST_NETCOLOR - the row's native square icon
		// Player rooms only (same node class, room fields; parsed by FUN_0046FCC0):
		int32_t sessionFlag = 0;   // entry+0x64, PLAYER_SESSION_FLAG; &0xF000 = required Delay digit
		int memberMax = -1;        // entry+0x6C, PLAYER_MEMBER_MAX (2..8)
		int members = -1;          // entry+0x6D, GetNumLobbyMembers at delivery
		std::string roomName;      // entry+0x10, wchar[20] PLAYER_ROOM_NAME
	};
	const bool playerRooms = m_listKind == RoomListKind::PlayerRooms;
	// Cursor follow, part 1: remember which PHYSICAL row (node-chain position)
	// the widget cursor currently sits on, before any payload moves. Without
	// this, the cursor keeps its raw slot INDEX across the partition/re-sort
	// below, so the highlighted player silently changes under the user right
	// as they navigate/confirm - the other half of the wrong-player-selected
	// bug (the user aims at one name, the click resolves to another).
	uint8_t* const resultWidget = ResolveCurrentResultWidget();
	int32_t cursorSlotBefore = -1;
	int32_t cursorPhysBefore = -1;
	if (resultWidget != nullptr &&
		!IsBadReadPtr(resultWidget + kWidgetCursorOffset, sizeof(int32_t)))
	{
		const int32_t cur = *reinterpret_cast<const int32_t*>(resultWidget + kWidgetCursorOffset);
		if (cur >= 0 && cur < orig && perm[cur] >= 0 && perm[cur] < orig)
		{
			cursorSlotBefore = cur;
			cursorPhysBefore = perm[cur];
			// Keep the click cache tracking the highlighted row every tick
			// while the list is browsable (the freeze-engage snapshot does
			// the final refresh at the click itself).
			m_pendingClickLogicalRow = cursorPhysBefore;
			m_pendingClickCursorSlot = cursorSlotBefore;
			m_pendingClickCacheTickMs = now;
		}
		// NOTE: an earlier build also deferred all mutations for 1.5s after
		// any cursor movement ("navigation grace") as a defensive band-aid
		// while the click path was still mis-resolving. Removed per user
		// request once the real fix landed (the RankedRowClickPush hook +
		// click cache resolve the click from the highlighted row directly),
		// because it made filtering/sorting feel laggy. Cursor-follow plus
		// the click cache make mutations safe during navigation.
	}

	std::vector<LiveRow> rows(static_cast<size_t>(orig));
	for (int32_t logical = 0; logical < orig; ++logical)
	{
		LiveRow& row = rows[static_cast<size_t>(logical)];
		void* const entry = walkRowList(listStruct, logical);
		if (entry == nullptr || IsBadReadPtr(entry, 0x118))
		{
			continue;
		}
		row.node = reinterpret_cast<uint8_t*>(entry);

		const void* const idSubObj = *reinterpret_cast<void* const*>(row.node + 0x114);
		if (idSubObj != nullptr &&
			!IsBadReadPtr(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc, sizeof(uint32_t) * 2))
		{
			const uint32_t idLow = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc);
			const uint32_t idHigh = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0x10);
			row.steamId = (static_cast<uint64_t>(idHigh) << 32) | idLow;
		}

		row.rttMs = *reinterpret_cast<const int32_t*>(row.node + 0x78);
		row.rttFilter = *reinterpret_cast<const int16_t*>(row.node + 0x10a);
		row.areaFilter = *reinterpret_cast<const int16_t*>(row.node + 0x5e);
		row.netColor = *reinterpret_cast<const uint8_t*>(row.node + 0x74);
		if (playerRooms)
		{
			row.sessionFlag = *reinterpret_cast<const int32_t*>(row.node + 0x64);
			row.memberMax = *reinterpret_cast<const uint8_t*>(row.node + 0x6C);
			row.members = *reinterpret_cast<const uint8_t*>(row.node + 0x6D);
			wchar_t wideName[21] = {};
			memcpy(wideName, row.node + 0x10, sizeof(wchar_t) * 20);
			char utf8Name[64] = {};
			if (WideCharToMultiByte(CP_UTF8, 0, wideName, -1, utf8Name, sizeof(utf8Name), nullptr, nullptr) > 0)
			{
				row.roomName = utf8Name;
			}
			// Keep the sort keys current: the comparator reads candidates.
			for (LobbyCandidate& candidate : m_candidates)
			{
				if (row.steamId != 0 && candidate.ownerSteamId == row.steamId)
				{
					candidate.members = row.members;
					candidate.memberMax = row.memberMax;
					candidate.roomName = row.roomName;
					break;
				}
			}
		}

		if (row.steamId != 0)
		{
			const int32_t rttMs = row.rttMs;
			if (rttMs >= 0)
			{
				PeerVerdict& verdict = m_verdicts[row.steamId];
				verdict.gameRttMs = rttMs;
				verdict.gameTier = GameDelayDigitFromRtt(rttMs);
				verdict.gameTierTickMs = now;
				// Cumulative average kept for diagnostics only (user chose
				// latest-reading sorting).
				if (verdict.gameTierSampleCount <= 0)
				{
					verdict.gameTierAverage = static_cast<double>(rttMs);
				}
				else
				{
					verdict.gameTierAverage =
						(verdict.gameTierAverage * verdict.gameTierSampleCount + rttMs) /
						(verdict.gameTierSampleCount + 1);
				}
				++verdict.gameTierSampleCount;
			}
		}
	}

	// Pass 2: capture the current visible sequence as a stability baseline
	// BEFORE any payload moves. Tracked as pre-move logical indices;
	// `newPosOf` translates them after the partition. Invalid/stale/duplicate
	// perm values fall back to appending the missed indices in ascending
	// order.
	std::vector<int32_t> baselineSeq;
	baselineSeq.reserve(static_cast<size_t>(orig));
	{
		std::vector<bool> used(static_cast<size_t>(orig), false);
		for (int32_t slot = 0; slot < orig; ++slot)
		{
			const int32_t logical = perm[slot];
			if (logical >= 0 && logical < orig && !used[static_cast<size_t>(logical)])
			{
				used[static_cast<size_t>(logical)] = true;
				baselineSeq.push_back(logical);
			}
		}
		for (int32_t logical = 0; logical < orig; ++logical)
		{
			if (!used[static_cast<size_t>(logical)])
			{
				baselineSeq.push_back(logical);
			}
		}
	}

	// Pass 3: LIVE HIDE/RESTORE. Rows whose peer should currently be hidden
	// get their node payloads swapped to the logical tail, and the game's row
	// count is shrunk so positions 0..shownCount-1 form a consistent, fully
	// game-shaped shorter list (identical to what the game's own populate
	// pass produces when a refresh returns fewer lobbies - a vanilla-
	// exercised shape). Payload swaps move bytes 0xC..0x117 of the 0x118-byte
	// GAMESTEAM_SearchResultNode and leave the vtable (+0) and the intrusive
	// list links (+4/+8) in place, so the node chain and the walker's cursor
	// cache stay untouched. Restores are the same mechanism in reverse: a
	// peer no longer hidden simply stops being partitioned out, the count
	// grows back, and their parked payload re-enters the visible region.
	// Reputation and room-liveness hides judge hosts and joins - ranked only.
	const bool filterEnabled = !playerRooms && Settings::settingsIni.enableRankedListConnectionFilter;
	// Network tier filter: 0 = All (off), 1-3 = "N and above", 4 = "4 only".
	// Hides rows whose CURRENT Delay digit is below the floor. Rows whose RTT
	// hasn't resolved yet (digit unknown) are shown - benefit of the doubt,
	// they get hidden within ~400ms of the digit resolving if it's too low.
	// With the lists showing ms the floor is off and a ping ceiling takes its place: rows whose
	// measured ping is above it are hidden, unresolved ones are shown the same way.
	const RoomListKind kind = playerRooms ? RoomListKind::PlayerRooms : RoomListKind::Ranked;
	const int networkFloor = ConnectionTierFloor(kind);
	const int pingLimitMs = ConnectionPingLimitMs(kind);
	// Requirement filter: replicate the game's own join gate
	// (FUN_004ae6d0 case 0x27) that produces "The room's connectivity
	// requirements are not met". The game applies BOTH of the host's
	// requirements, one after the other, and rejects on the first miss:
	//   1. RANK_RTT_FILTER (entry+0x10a, vtable+0x5c): required digit =
	//      1..4, anything else nonzero = 4;
	//   2. RANK_AREA_FILTER (entry+0x5e, vtable+0x58): 1 -> requires
	//      digit 2, 2 -> requires digit 3.
	// Each is compared against OUR measured Delay digit to that host
	// (FUN_004a6620(entry+0x78)). An earlier build treated the two as
	// either/or (area only consulted when the RTT filter was 0), which let
	// a host with a permissive RTT filter but a strict area filter through
	// to the in-game rejection popup. Rows we'd be rejected from are hidden
	// preemptively. Unresolved RTT (digit unknown) rows are shown - the
	// game itself waits in "RMSR_CheckingRTT" rather than rejecting in
	// that state.
	// Player rooms carry a single requirement, PLAYER_SESSION_FLAG & 0xF000
	// (0-4), and the room-list join gate (FUN_004AC6C0 case 0x4A) rejects with
	// SearchSelectError when our Delay digit is below it.
	const bool hideUnmet = playerRooms
		? Settings::settingsIni.playerRoomListHideUnmetRequirement : Settings::settingsIni.hideUnmetRequirementRooms;
	std::vector<bool> hiddenAt(static_cast<size_t>(orig), false);
	m_liveHiddenPeers.clear();
	for (int32_t logical = 0; logical < orig; ++logical)
	{
		const LiveRow& row = rows[static_cast<size_t>(logical)];
		bool hide = false;
		HiddenReason reason = HiddenReason::Unreachable;
		// A user-restored peer is exempt from the rule-based filters until
		// the next periodic recheck, so the restore actually sticks for a
		// visible while instead of being undone 400ms later.
		const bool restoreExempt =
			row.steamId != 0 && m_restoreExemptions.find(row.steamId) != m_restoreExemptions.end();
		if (filterEnabled && row.steamId != 0 && ShouldHidePeer(row.steamId, now))
		{
			hide = true;
			const auto verdictIt = m_verdicts.find(row.steamId);
			reason = (verdictIt != m_verdicts.end() && verdictIt->second.reactiveFailCount > 0)
				? HiddenReason::ConnectionFailed : HiddenReason::Unreachable;
		}
		// Matchmaking-layer checks: dead room (would fail response=2), full
		// room (would fail response=4), and zombie room (join succeeds but
		// the host's game never engages). All keyed via the row's candidate
		// lobby. Gated on the master connection-filter toggle like the
		// reputation hides.
		if (!hide && !restoreExempt && filterEnabled && row.steamId != 0)
		{
			const LobbyCandidate* rowCandidate = nullptr;
			for (const LobbyCandidate& candidate : m_candidates)
			{
				if (candidate.ownerSteamId == row.steamId)
				{
					rowCandidate = &candidate;
					break;
				}
			}
			if (rowCandidate != nullptr)
			{
				const auto brokenIt = m_brokenLobbies.find(rowCandidate->lobbyId);
				if (brokenIt != m_brokenLobbies.end())
				{
					hide = true;
					reason = brokenIt->second.stuck ? HiddenReason::RoomStuck : HiddenReason::RoomBroken;
				}
				else
				{
					const auto livenessIt = m_lobbyLiveness.find(rowCandidate->lobbyId);
					if (livenessIt != m_lobbyLiveness.end() && livenessIt->second.known)
					{
						const LobbyLiveness& liveness = livenessIt->second;
						const int fullAt = (liveness.memberMax > 0) ? liveness.memberMax : 2;
						if (!liveness.exists)
						{
							hide = true;
							reason = HiddenReason::RoomClosed;
						}
						else if (liveness.members >= fullAt)
						{
							hide = true;
							reason = HiddenReason::RoomFull;
						}
					}
				}
			}
		}
		const int delayDigit = GameDelayDigitFromRtt(row.rttMs);
		if (!hide && !restoreExempt && networkFloor > 0 && delayDigit >= 0 && delayDigit < networkFloor)
		{
			hide = true;
			reason = HiddenReason::NetworkFilter;
		}
		if (!hide && !restoreExempt && pingLimitMs > 0 && row.rttMs >= 0 && row.rttMs > pingLimitMs)
		{
			hide = true;
			reason = HiddenReason::NetworkFilter;
		}
		if (!hide && !restoreExempt && hideUnmet && delayDigit >= 0)
		{
			int requiredDigit = 0;
			if (playerRooms)
			{
				requiredDigit = (row.sessionFlag & 0xF000) >> 12;
			}
			else
			{
				if (row.rttFilter != 0)
				{
					requiredDigit = (row.rttFilter >= 1 && row.rttFilter <= 4)
						? row.rttFilter : 4;
				}
				if (row.areaFilter == 1)
				{
					requiredDigit = (std::max)(requiredDigit, 2);
				}
				else if (row.areaFilter == 2)
				{
					requiredDigit = (std::max)(requiredDigit, 3);
				}
			}
			if (delayDigit < requiredDigit)
			{
				hide = true;
				reason = HiddenReason::Requirement;
				// Once per room and verdict: this runs on every list poll (2.5 times a second), and
				// repeating the same rooms' line was a third of a busy online session's DEBUG.txt.
				static std::map<unsigned long long, unsigned> s_loggedHide;
				const unsigned verdict = static_cast<unsigned>(row.sessionFlag) ^ (static_cast<unsigned>(row.rttFilter & 0xFF) << 16) ^
					(static_cast<unsigned>(row.areaFilter & 0xF) << 24) ^ (static_cast<unsigned>(requiredDigit & 0xF) << 28) ^
					(static_cast<unsigned>(delayDigit & 0xF) << 20);
				if (s_loggedHide.size() > 1024)
					s_loggedHide.clear();
				auto logged = s_loggedHide.find(row.steamId);
				if (logged == s_loggedHide.end() || logged->second != verdict)
				{
					s_loggedHide[row.steamId] = verdict;
					LOG(1, "[RankedListFilter] requirement hide: %llu rttFilter=%d areaFilter=%d sessionFlag=0x%X needs digit %d, ours %d\n",
						static_cast<unsigned long long>(row.steamId), static_cast<int>(row.rttFilter),
						static_cast<int>(row.areaFilter), static_cast<unsigned>(row.sessionFlag), requiredDigit, delayDigit);
				}
			}
		}
		// NOTE: an earlier build refused to live-hide the row under the
		// cursor (deferred until the cursor moved off it). Removed per user
		// request - it made the filter look broken. Safe now: the click
		// resolves from whatever row is actually highlighted at click time
		// (RankedRowClickPush hook + click cache), so the highlight jumping
		// to a neighbor when its row hides is purely cosmetic.
		hiddenAt[static_cast<size_t>(logical)] = hide;
		if (hide && row.steamId != 0)
		{
			HiddenPeerInfo info;
			info.steamId = row.steamId;
			info.reason = reason;
			info.netColor = row.netColor;
			info.delayDigit = delayDigit;
			info.rttMs = delayDigit >= 0 ? row.rttMs : -1;
			if (playerRooms)
			{
				info.members = row.members;
				info.memberMax = row.memberMax;
				info.name = row.roomName;
			}
			const auto verdictIt = m_verdicts.find(row.steamId);
			if (info.name.empty() && verdictIt != m_verdicts.end() && !verdictIt->second.lastKnownName.empty())
			{
				info.name = verdictIt->second.lastKnownName;
			}
			for (const LobbyCandidate& candidate : m_candidates)
			{
				if (candidate.ownerSteamId == row.steamId)
				{
					if (info.name.empty() && !candidate.ownerName.empty())
					{
						info.name = candidate.ownerName;
					}
					info.rank = candidate.internalRankLevel;
					break;
				}
			}
			m_liveHiddenPeers[row.steamId] = info;
		}
	}
	// newPosOf[preMoveLogical] = position after the partition.
	std::vector<int32_t> newPosOf(static_cast<size_t>(orig));
	std::vector<int32_t> preAt(static_cast<size_t>(orig)); // position -> pre-move logical
	for (int32_t i = 0; i < orig; ++i)
	{
		newPosOf[static_cast<size_t>(i)] = i;
		preAt[static_cast<size_t>(i)] = i;
	}

	int32_t front = 0;
	int32_t back = orig - 1;
	int32_t swapsDone = 0;
	bool partitionAborted = false;
	while (front < back)
	{
		if (!hiddenAt[static_cast<size_t>(front)])
		{
			++front;
			continue;
		}
		if (hiddenAt[static_cast<size_t>(back)])
		{
			--back;
			continue;
		}
		uint8_t* const nodeA = rows[static_cast<size_t>(front)].node;
		uint8_t* const nodeB = rows[static_cast<size_t>(back)].node;
		if (nodeA == nullptr || nodeB == nullptr ||
			IsBadWritePtr(nodeA + kNodePayloadOffset, kNodePayloadSize) ||
			IsBadWritePtr(nodeB + kNodePayloadOffset, kNodePayloadSize))
		{
			partitionAborted = true;
			break; // something is off - leave the list alone this pass
		}
		uint8_t tmp[kNodePayloadSize];
		memcpy(tmp, nodeA + kNodePayloadOffset, kNodePayloadSize);
		memcpy(nodeA + kNodePayloadOffset, nodeB + kNodePayloadOffset, kNodePayloadSize);
		memcpy(nodeB + kNodePayloadOffset, tmp, kNodePayloadSize);
		++swapsDone;

		std::swap(rows[static_cast<size_t>(front)].steamId, rows[static_cast<size_t>(back)].steamId);
		const bool hf = hiddenAt[static_cast<size_t>(front)];
		hiddenAt[static_cast<size_t>(front)] = hiddenAt[static_cast<size_t>(back)];
		hiddenAt[static_cast<size_t>(back)] = hf;
		const int32_t preF = preAt[static_cast<size_t>(front)];
		const int32_t preB = preAt[static_cast<size_t>(back)];
		preAt[static_cast<size_t>(front)] = preB;
		preAt[static_cast<size_t>(back)] = preF;
		newPosOf[static_cast<size_t>(preF)] = back;
		newPosOf[static_cast<size_t>(preB)] = front;
	}

	if (partitionAborted)
	{
		// A half-partitioned region must not be clipped by a count write -
		// some hidden rows could stay visible and shown rows get cut off.
		// Leave everything as-is; the next pass retries from scratch.
		return;
	}

	int32_t hiddenCount = 0;
	for (int32_t i = 0; i < orig; ++i)
	{
		if (hiddenAt[static_cast<size_t>(i)])
		{
			++hiddenCount;
		}
	}
	const int32_t shownCount = orig - hiddenCount;

	if (*countField != shownCount)
	{
		LOG(1, "[RankedListFilter] live row count %d -> %d (%d hidden of %d, %d payload swaps)\n",
			*countField, shownCount, hiddenCount, orig, swapsDone);
		*countField = shownCount;
		m_lastMutationTickMs = now;
	}
	m_gameListLastCountWritten = shownCount;
	m_lastShownCount = static_cast<size_t>(shownCount);
	m_lastHiddenCount = static_cast<size_t>(hiddenCount);

	// Keep the scrollbar/cursor widget consistent with the shrunk/grown list
	// (write-on-change inside) - without this, the scroll range and cursor
	// kept the delivery-time size and could select into hidden territory.
	FixupRankedResultWidget(shownCount);

	if (shownCount <= 0)
	{
		// Everything hidden: nothing to order. Keep perm identity so the
		// game sees a fully consistent (empty) list.
		for (int32_t slot = 0; slot < kGamePermSlots; ++slot)
		{
			perm[slot] = slot;
		}
		return;
	}

	// Pass 4: desired visible order over the shown region (post-partition
	// positions 0..shownCount-1), stable against the pre-partition visible
	// sequence. Rows are matched to delivered candidates by owner steamId
	// (consuming each candidate once, keeping the mapping one-to-one) and
	// sorted with the exact comparator the delivery path uses; rows with no
	// matching candidate keep their relative order after the sorted block.
	std::vector<int32_t> sortableLogicals;
	std::vector<const LobbyCandidate*> sortableCandidates;
	std::vector<int32_t> unmatchedLogicals;
	std::vector<bool> candidateConsumed(m_candidates.size(), false);
	for (const int32_t preLogical : baselineSeq)
	{
		const int32_t logical = newPosOf[static_cast<size_t>(preLogical)];
		if (logical >= shownCount)
		{
			continue; // parked hidden row - not part of the visible region
		}
		const uint64_t steamId = rows[static_cast<size_t>(logical)].steamId;
		const LobbyCandidate* matched = nullptr;
		if (steamId != 0)
		{
			for (size_t i = 0; i < m_candidates.size(); ++i)
			{
				if (!candidateConsumed[i] && m_candidates[i].ownerSteamId == steamId)
				{
					candidateConsumed[i] = true;
					matched = &m_candidates[i];
					break;
				}
			}
		}
		if (matched != nullptr)
		{
			sortableLogicals.push_back(logical);
			sortableCandidates.push_back(matched);
		}
		else
		{
			unmatchedLogicals.push_back(logical);
		}
	}

	// Sort the matched rows with the shared comparator (quietly - this runs
	// ~2.5x/sec; we log only when the on-screen order actually changes).
	std::vector<const LobbyCandidate*> sortedCandidates = sortableCandidates;
	SortShownCandidates(&sortedCandidates, false);
	std::vector<int32_t> desired;
	desired.reserve(static_cast<size_t>(shownCount));
	{
		std::vector<bool> rowTaken(sortableLogicals.size(), false);
		for (const LobbyCandidate* const candidate : sortedCandidates)
		{
			for (size_t i = 0; i < sortableCandidates.size(); ++i)
			{
				if (!rowTaken[i] && sortableCandidates[i] == candidate)
				{
					rowTaken[i] = true;
					desired.push_back(sortableLogicals[i]);
					break;
				}
			}
		}
	}
	desired.insert(desired.end(), unmatchedLogicals.begin(), unmatchedLogicals.end());
	// Safety net: any shown position not covered above (shouldn't happen)
	// still needs to appear exactly once for perm to stay a permutation.
	{
		std::vector<bool> present(static_cast<size_t>(shownCount), false);
		for (const int32_t logical : desired)
		{
			if (logical >= 0 && logical < shownCount)
			{
				present[static_cast<size_t>(logical)] = true;
			}
		}
		for (int32_t logical = 0; logical < shownCount; ++logical)
		{
			if (!present[static_cast<size_t>(logical)])
			{
				desired.push_back(logical);
			}
		}
	}

	// Pass 5: write the permutation only if it actually changed. Same thread
	// as the renderer/selection logic (the Steam callback pump runs on the
	// game's main thread), so this is frame-atomic - no torn reads possible.
	bool changed = swapsDone > 0;
	for (int32_t slot = 0; slot < shownCount && !changed; ++slot)
	{
		if (perm[slot] != desired[static_cast<size_t>(slot)])
		{
			changed = true;
		}
	}
	if (!changed)
	{
		return;
	}
	for (int32_t slot = 0; slot < shownCount; ++slot)
	{
		perm[slot] = desired[static_cast<size_t>(slot)];
	}
	for (int32_t slot = shownCount; slot < kGamePermSlots; ++slot)
	{
		perm[slot] = slot;
	}
	m_gamePermCustomized = true;
	m_lastMutationTickMs = now;

	// Cursor follow, part 2: the on-screen order just changed - move the
	// widget cursor so it stays on the SAME PLAYER it was on before this
	// pass, and keep the scroll window over it. If that player's row got
	// hidden this pass, leave the cursor where FixupRankedResultWidget's
	// clamp put it (there is no right answer for a vanished row).
	if (resultWidget != nullptr && cursorSlotBefore >= 0 &&
		!IsBadWritePtr(resultWidget + kWidgetCursorOffset, sizeof(int32_t)))
	{
		const int32_t physAfter = newPosOf[static_cast<size_t>(cursorPhysBefore)];
		int32_t newSlot = -1;
		if (physAfter >= 0 && physAfter < shownCount)
		{
			for (int32_t slot = 0; slot < shownCount; ++slot)
			{
				if (perm[slot] == physAfter)
				{
					newSlot = slot;
					break;
				}
			}
		}
		int32_t* const cursor = reinterpret_cast<int32_t*>(resultWidget + kWidgetCursorOffset);
		if (newSlot >= 0 && *cursor != newSlot)
		{
			LOG(1, "[RankedListFilter] cursor follow: slot %d -> %d (tracking the same player through the reorder)\n",
				cursorSlotBefore, newSlot);
			*cursor = newSlot;
			// Keep the visible window over the cursor, same invariants the
			// widget fixup maintains: top in [0, count-1-pageM1], bottom =
			// top + pageM1, cursor within [top, bottom].
			int32_t* const scrollTop = reinterpret_cast<int32_t*>(resultWidget + kWidgetScrollTopOffset);
			int32_t* const bottom = reinterpret_cast<int32_t*>(resultWidget + kWidgetBottomRowOffset);
			const int32_t pageM1 = *reinterpret_cast<const int32_t*>(resultWidget + kWidgetPageM1Offset);
			if (pageM1 >= 0)
			{
				int32_t maxTop = (shownCount - 1) - pageM1;
				if (maxTop < 0)
				{
					maxTop = 0;
				}
				if (*scrollTop > maxTop)
				{
					*scrollTop = maxTop;
				}
				if (*scrollTop < 0)
				{
					*scrollTop = 0;
				}
				if (newSlot < *scrollTop)
				{
					*scrollTop = newSlot;
				}
				if (newSlot > *scrollTop + pageM1)
				{
					*scrollTop = newSlot - pageM1;
				}
				*bottom = *scrollTop + pageM1;
			}
		}
	}

	std::string orderDump;
	for (int32_t slot = 0; slot < shownCount; ++slot)
	{
		const LiveRow& shownRow = rows[static_cast<size_t>(desired[static_cast<size_t>(slot)])];
		const uint64_t steamId = shownRow.steamId;
		const char* name = "???";
		int delay = -1;
		for (const LobbyCandidate& candidate : m_candidates)
		{
			if (candidate.ownerSteamId == steamId && !candidate.ownerName.empty())
			{
				name = candidate.ownerName.c_str();
				break;
			}
		}
		const auto it = m_verdicts.find(steamId);
		if (it != m_verdicts.end())
		{
			delay = it->second.gameTier;
		}
		char part[128];
		if (playerRooms)
		{
			// Only steamId follows a row through the partition swaps, so the
			// room's own fields come from its candidate.
			const LobbyCandidate* room = nullptr;
			for (const LobbyCandidate& candidate : m_candidates)
			{
				if (candidate.ownerSteamId == steamId)
				{
					room = &candidate;
					break;
				}
			}
			snprintf(part, sizeof(part), " #%d \"%s\" host=%s(delay=%d players=%d/%d)", slot,
				room != nullptr ? room->roomName.c_str() : "", name, delay,
				room != nullptr ? room->members : -1, room != nullptr ? room->memberMax : -1);
		}
		else
		{
			// req=rtt/area: the host's RANK_RTT_FILTER / RANK_AREA_FILTER words,
			// so a "requirements are not met" popup on a shown row can be
			// diagnosed from the log.
			snprintf(part, sizeof(part), " #%d %s(delay=%d req=%d/%d)", slot, name, delay,
				static_cast<int>(shownRow.rttFilter), static_cast<int>(shownRow.areaFilter));
		}
		orderDump += part;
	}
	LOG(1, "[RankedListFilter] live order applied (%d shown, %d hidden live):%s\n",
		shownCount, hiddenCount, orderDump.c_str());
}

bool RankedListConnectionFilter::ShouldHidePeer(uint64_t steamId, unsigned long long nowMs) const
{
	if (steamId == 0)
	{
		return false; // can't judge - show
	}

	const auto it = m_verdicts.find(steamId);
	if (it == m_verdicts.end())
	{
		return false; // unknown - benefit of the doubt
	}

	const PeerVerdict& verdict = it->second;
	if (verdict.reactiveFailCount > 0 &&
		nowMs - verdict.lastReactiveFailTickMs < kReactiveFailHideMs)
	{
		return true;
	}
	if (verdict.kind == PeerVerdict::Kind::ProbeUnreachable &&
		nowMs - verdict.verdictTickMs < kProbeUnreachableTtlMs)
	{
		return true;
	}
	return false;
}

// NOTE: an earlier attempt read the game's own delay-column row array here
// (container/row/session offsets that RE identified from FUN_004AAAD0). Live
// testing disproved it: the container is confirmed constructed
// (kRowContainerInitGuardRva set) but every row reads as entirely zero bytes
// even with a full, visibly-populated 32-lobby list on screen - that function
// is not what drives this UI. Connection sort uses our own reachability probe
// timing instead (see SortShownCandidates); CountPopulatedGameRows below is
// kept only as a diagnostic cross-check, not a real signal.

void RankedListConnectionFilter::SortShownCandidates(std::vector<const LobbyCandidate*>* shown, bool logOrder) const
{
	if (m_listKind == RoomListKind::PlayerRooms)
	{
		SortPlayerRoomCandidates(shown);
		return;
	}
	const int mode = Settings::settingsIni.rankedListSortMode;
	if (shown == nullptr || shown->size() < 2 ||
		mode <= RankedListSortMode_Default || mode >= RankedListSortMode_COUNT)
	{
		return;
	}

	const unsigned long long now = GetTickCount64();

	// "My level" for the closest/furthest modes, from the ranked progress
	// machinery. If it can't be captured (e.g. unranked), those modes keep the
	// default order.
	uint32_t myVisibleRank = 0;
	bool haveMyRank = false;
	if (mode == RankedListSortMode_ClosestLevel || mode == RankedListSortMode_FurthestLevel)
	{
		RankedProgressOverlaySnapshot snapshot;
		if (CaptureRankedProgressOverlaySnapshot(&snapshot) && snapshot.active && !snapshot.isUnranked)
		{
			myVisibleRank = snapshot.currentRank;
			haveMyRank = true;
		}
		if (!haveMyRank)
		{
			LOG(1, "[RankedListFilter] sort: own rank unavailable, keeping default order\n");
			return;
		}
	}

	struct SortEntry
	{
		const LobbyCandidate* candidate = nullptr;
		bool keyKnown = false;
		long long numericKey = 0;
		std::string textKey;
		// Connection modes only: the peer's current on-screen Delay digit
		// (0-4) and raw RTT when the real reading was used; -1 otherwise.
		// Logged so a screenshot's visible Delay column can be compared
		// against the delivered order digit-for-digit.
		int delayDigit = -1;
		int rttMs = -1;
	};

	std::vector<SortEntry> entries;
	entries.reserve(shown->size());
	for (const LobbyCandidate* const candidate : *shown)
	{
		SortEntry entry;
		entry.candidate = candidate;

		switch (mode)
		{
		case RankedListSortMode_BestConnection:
		case RankedListSortMode_WorstConnection:
		{
			// Prefer the game's own measured per-viewer RTT (the exact value
			// behind the on-screen 0-4 Delay digit - lower = better; see
			// docs/Research/RankedListConnectionFilter_Progress.md 2026-07-12
			// "Delay column source" section) whenever it's been observed
			// recently for this peer, read live by PollGameListAndApplyOrder(). Sorting by
			// the raw RTT rather than the bucketed digit gives a finer order
			// that is still digit-monotonic, so the visible Delay column reads
			// sorted. Uses the LATEST single reading, not the cumulative
			// average - user explicitly chose "match the currently-displayed
			// number" over a smoother but sometimes-stale ranking.
			//
			// Real RTT and the probeElapsedMs fallback are fundamentally
			// different metrics and must never be compared directly. Live
			// testing found exactly this bug class before: values on
			// incompatible scales let a confirmed-worst peer beat every
			// not-yet-measured one. Real-RTT keys therefore live in their own
			// band (around kRealTierKeyBase, always far more negative than any
			// plausible probeElapsedMs value) so ANY resolved real reading
			// sorts as a block ahead of ANY fallback-only peer, in EITHER Best
			// or Worst mode - direction is baked in directly here (via the
			// `worst` bool) rather than via the shared `descending` flip
			// below, because that flip alone would invert the
			// real-vs-fallback bucket priority for Worst mode.
			constexpr long long kRealTierKeyBase = -1000000000LL;
			const bool worst = mode == RankedListSortMode_WorstConnection;
			const auto it = m_verdicts.find(candidate->ownerSteamId);
			if (it != m_verdicts.end() && it->second.gameRttMs >= 0 &&
				it->second.gameTierSampleCount > 0 &&
				now - it->second.gameTierTickMs < kGameTierTtlMs)
			{
				// rttMs is realistically < ~100000, so the key stays deep
				// inside the negative band in both directions.
				const long long rtt = static_cast<long long>(it->second.gameRttMs);
				entry.numericKey = kRealTierKeyBase + (worst ? -rtt : rtt);
				entry.keyKnown = true;
				entry.delayDigit = it->second.gameTier;
				entry.rttMs = it->second.gameRttMs;
			}
			// Fallback: the mod's own reachability-probe establishment time,
			// only used until the real tier above has been observed - it's a
			// real measurement, just not guaranteed to match the game's own
			// column, and unlike the tier it never updates after first probe.
			else if (it != m_verdicts.end() && it->second.probeElapsedMs != ~0ull)
			{
				const long long probeKey = static_cast<long long>(it->second.probeElapsedMs) +
					(it->second.usedRelay ? 2000 : 0);
				entry.numericKey = worst ? -probeKey : probeKey;
				entry.keyKnown = true;
			}
			break;
		}
		case RankedListSortMode_ClosestLevel:
		case RankedListSortMode_FurthestLevel:
			if (candidate->internalRankLevel >= 0)
			{
				const long long theirVisible = candidate->internalRankLevel + 1;
				const long long diff = theirVisible - static_cast<long long>(myVisibleRank);
				entry.numericKey = diff >= 0 ? diff : -diff;
				entry.keyKnown = true;
			}
			break;
		case RankedListSortMode_HighestLevel:
		case RankedListSortMode_LowestLevel:
			if (candidate->internalRankLevel >= 0)
			{
				entry.numericKey = candidate->internalRankLevel;
				entry.keyKnown = true;
			}
			break;
		case RankedListSortMode_NameAZ:
		case RankedListSortMode_NameZA:
			if (!candidate->ownerName.empty())
			{
				entry.textKey = candidate->ownerName;
				std::transform(entry.textKey.begin(), entry.textKey.end(), entry.textKey.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				entry.keyKnown = true;
			}
			break;
		default:
			break;
		}

		entries.push_back(entry);
	}

	// RankedListSortMode_WorstConnection deliberately excluded here - its
	// direction is baked directly into numericKey above (see the `worst`
	// bool in the connection-mode case), because a simple ascending/
	// descending flip alone would invert the real-tier-vs-fallback bucket
	// priority (see the comment there for why).
	const bool descending =
		mode == RankedListSortMode_FurthestLevel ||
		mode == RankedListSortMode_HighestLevel ||
		mode == RankedListSortMode_NameZA;
	const bool textual = mode == RankedListSortMode_NameAZ || mode == RankedListSortMode_NameZA;

	// Unknown-key entries always sink to the end in their original relative
	// order, regardless of direction - "worst connection first" should not
	// reward players we simply haven't measured yet.
	std::stable_sort(entries.begin(), entries.end(),
		[descending, textual](const SortEntry& a, const SortEntry& b)
		{
			if (a.keyKnown != b.keyKnown)
			{
				return a.keyKnown;
			}
			if (!a.keyKnown)
			{
				return false;
			}
			if (textual)
			{
				return descending ? (b.textKey < a.textKey) : (a.textKey < b.textKey);
			}
			return descending ? (b.numericKey < a.numericKey) : (a.numericKey < b.numericKey);
		});

	shown->clear();
	for (const SortEntry& entry : entries)
	{
		shown->push_back(entry.candidate);
	}

	// DIAGNOSTIC: log the final order with each entry's key, so a live test
	// can distinguish "the comparator did something wrong" from "the
	// underlying metric was noisy/unresolved for most entries" - user report
	// (2026-07-11): "still not properly sorted" even after extending the
	// initial hold. See docs/Research/RankedListConnectionFilter_Progress.md.
	// Suppressed for the high-frequency live-permutation path (logOrder=false),
	// which logs only when the on-screen order actually changes.
	if (!logOrder)
	{
		return;
	}
	std::string orderDump;
	for (size_t i = 0; i < entries.size(); ++i)
	{
		char part[160];
		// Includes ownerName (not just steamId) so a screenshot of the
		// on-screen list can be directly, visually cross-referenced against
		// this log line without needing a steamId lookup - added after the
		// user provided screenshots showing an apparently-unsorted delay
		// column and steamId-only correlation proved ambiguous.
		const char* const name = entries[i].candidate->ownerName.empty() ? "???" : entries[i].candidate->ownerName.c_str();
		if (textual)
		{
			snprintf(part, sizeof(part), " #%zu owner=%llu name=\"%s\" known=%d text=\"%s\"", i,
				static_cast<unsigned long long>(entries[i].candidate->ownerSteamId), name,
				entries[i].keyKnown ? 1 : 0, entries[i].textKey.c_str());
		}
		else if (entries[i].delayDigit >= 0)
		{
			// Connection mode with a real game reading: include the on-screen
			// Delay digit and raw RTT so screenshots can be cross-checked
			// digit-for-digit against this delivered order.
			snprintf(part, sizeof(part), " #%zu owner=%llu name=\"%s\" known=%d key=%lld delay=%d rtt=%d", i,
				static_cast<unsigned long long>(entries[i].candidate->ownerSteamId), name,
				entries[i].keyKnown ? 1 : 0, entries[i].numericKey,
				entries[i].delayDigit, entries[i].rttMs);
		}
		else
		{
			snprintf(part, sizeof(part), " #%zu owner=%llu name=\"%s\" known=%d key=%lld", i,
				static_cast<unsigned long long>(entries[i].candidate->ownerSteamId), name,
				entries[i].keyKnown ? 1 : 0, entries[i].numericKey);
		}
		orderDump += part;
	}
	LOG(1, "[RankedListFilter] sort order (mode=%d):%s\n", mode, orderDump.c_str());
}

void RankedListConnectionFilter::SortPlayerRoomCandidates(std::vector<const LobbyCandidate*>* shown) const
{
	// enum: PlayerRoomListSortMode_ (same order as the window's labels).
	const int mode = Settings::settingsIni.playerRoomListSortMode;
	if (shown == nullptr || shown->size() < 2 ||
		mode <= PlayerRoomListSortMode_Default || mode >= PlayerRoomListSortMode_COUNT)
	{
		return;
	}

	struct Key
	{
		bool known = false;
		long long number = 0;
		std::string text;
	};
	const auto keyOf = [this, mode](const LobbyCandidate* room) -> Key
	{
		Key key;
		switch (mode)
		{
		case PlayerRoomListSortMode_BestConnection:
		case PlayerRoomListSortMode_WorstConnection:
		{
			// The game's own measured RTT to the host (node+0x78), the value
			// behind the row's Delay glyph. The 600-frame re-ping keeps it fresh.
			const auto it = m_verdicts.find(room->ownerSteamId);
			if (it != m_verdicts.end() && it->second.gameRttMs >= 0)
			{
				key.known = true;
				key.number = it->second.gameRttMs;
			}
			break;
		}
		case PlayerRoomListSortMode_MostPlayers:
		case PlayerRoomListSortMode_FewestPlayers:
			key.known = room->members >= 0;
			key.number = room->members;
			break;
		case PlayerRoomListSortMode_LargestRoom:
		case PlayerRoomListSortMode_SmallestRoom:
			key.known = room->memberMax > 0;
			key.number = room->memberMax;
			break;
		default:
		{
			// The name the row shows: the room's own name, or the host's when
			// the room has none.
			const std::string& name = room->roomName.empty() ? room->ownerName : room->roomName;
			key.known = !name.empty();
			key.text = name;
			std::transform(key.text.begin(), key.text.end(), key.text.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			break;
		}
		}
		return key;
	};

	const bool descending =
		mode == PlayerRoomListSortMode_WorstConnection ||
		mode == PlayerRoomListSortMode_MostPlayers ||
		mode == PlayerRoomListSortMode_LargestRoom ||
		mode == PlayerRoomListSortMode_NameZA;
	const bool textual = mode == PlayerRoomListSortMode_NameAZ || mode == PlayerRoomListSortMode_NameZA;

	std::vector<std::pair<Key, const LobbyCandidate*>> entries;
	entries.reserve(shown->size());
	for (const LobbyCandidate* const room : *shown)
	{
		entries.emplace_back(keyOf(room), room);
	}
	// Unknown keys sink to the end in their original order, whatever the
	// direction - an unmeasured room is not the "worst connection".
	std::stable_sort(entries.begin(), entries.end(),
		[descending, textual](const std::pair<Key, const LobbyCandidate*>& a, const std::pair<Key, const LobbyCandidate*>& b)
		{
			if (a.first.known != b.first.known)
			{
				return a.first.known;
			}
			if (!a.first.known)
			{
				return false;
			}
			if (textual)
			{
				return descending ? (b.first.text < a.first.text) : (a.first.text < b.first.text);
			}
			return descending ? (b.first.number < a.first.number) : (a.first.number < b.first.number);
		});

	shown->clear();
	for (const auto& entry : entries)
	{
		shown->push_back(entry.second);
	}
}

void RankedListConnectionFilter::SortHiddenPeers(std::vector<HiddenPeerInfo>* peers) const
{
	if (m_listKind == RoomListKind::PlayerRooms)
	{
		// The hidden-rooms popup is short; name order is enough there.
		if (peers != nullptr)
		{
			std::stable_sort(peers->begin(), peers->end(),
				[](const HiddenPeerInfo& a, const HiddenPeerInfo& b) { return _stricmp(a.name.c_str(), b.name.c_str()) < 0; });
		}
		return;
	}
	const int mode = Settings::settingsIni.rankedListSortMode;
	if (peers == nullptr || peers->size() < 2 ||
		mode <= RankedListSortMode_Default || mode >= RankedListSortMode_COUNT)
	{
		return;
	}

	uint32_t myVisibleRank = 0;
	bool haveMyRank = false;
	if (mode == RankedListSortMode_ClosestLevel || mode == RankedListSortMode_FurthestLevel)
	{
		RankedProgressOverlaySnapshot snapshot;
		if (CaptureRankedProgressOverlaySnapshot(&snapshot) && snapshot.active && !snapshot.isUnranked)
		{
			myVisibleRank = snapshot.currentRank;
			haveMyRank = true;
		}
		if (!haveMyRank)
		{
			return;
		}
	}

	struct SortEntry
	{
		HiddenPeerInfo peer;
		bool keyKnown = false;
		long long numericKey = 0;
		std::string textKey;
	};

	std::vector<SortEntry> entries;
	entries.reserve(peers->size());
	for (const HiddenPeerInfo& peer : *peers)
	{
		SortEntry entry;
		entry.peer = peer;

		switch (mode)
		{
		case RankedListSortMode_BestConnection:
		case RankedListSortMode_WorstConnection:
			// By the raw ping, lower = better, so it reads in order whether the window shows
			// digits or ms. (It used to key on the digit ascending, which put the worst
			// connection first in Best mode: a higher digit is a better connection.)
			if (peer.rttMs >= 0)
			{
				const bool worst = mode == RankedListSortMode_WorstConnection;
				entry.numericKey = worst ? -peer.rttMs : peer.rttMs;
				entry.keyKnown = true;
			}
			break;
		case RankedListSortMode_ClosestLevel:
		case RankedListSortMode_FurthestLevel:
			if (peer.rank >= 0)
			{
				const long long theirVisible = peer.rank + 1;
				const long long diff = theirVisible - static_cast<long long>(myVisibleRank);
				entry.numericKey = diff >= 0 ? diff : -diff;
				entry.keyKnown = true;
			}
			break;
		case RankedListSortMode_HighestLevel:
		case RankedListSortMode_LowestLevel:
			if (peer.rank >= 0)
			{
				entry.numericKey = peer.rank;
				entry.keyKnown = true;
			}
			break;
		case RankedListSortMode_NameAZ:
		case RankedListSortMode_NameZA:
			if (!peer.name.empty())
			{
				entry.textKey = peer.name;
				std::transform(entry.textKey.begin(), entry.textKey.end(), entry.textKey.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				entry.keyKnown = true;
			}
			break;
		default:
			break;
		}

		entries.push_back(entry);
	}

	// WorstConnection excluded here for the same reason as SortShownCandidates:
	// its direction is baked directly into numericKey above.
	const bool descending =
		mode == RankedListSortMode_FurthestLevel ||
		mode == RankedListSortMode_HighestLevel ||
		mode == RankedListSortMode_NameZA;
	const bool textual = mode == RankedListSortMode_NameAZ || mode == RankedListSortMode_NameZA;

	std::stable_sort(entries.begin(), entries.end(),
		[descending, textual](const SortEntry& a, const SortEntry& b)
		{
			if (a.keyKnown != b.keyKnown)
			{
				return a.keyKnown;
			}
			if (!a.keyKnown)
			{
				return false;
			}
			if (textual)
			{
				return descending ? (b.textKey < a.textKey) : (a.textKey < b.textKey);
			}
			return descending ? (b.numericKey < a.numericKey) : (a.numericKey < b.numericKey);
		});

	peers->clear();
	for (const SortEntry& entry : entries)
	{
		peers->push_back(entry.peer);
	}
}

void RankedListConnectionFilter::BuildCompactedListAndDeliver(const char* reason)
{
	m_reachableLobbies.clear();
	std::vector<const LobbyCandidate*> shownCandidates;
	// REWORK (2026-07-12, per explicit user direction): delivery no longer
	// hides ANYONE. The full list is served instantly, and every hide/restore
	// decision (reputation, network tier filter, requirement filter) is
	// applied afterward by PollGameListAndApplyOrder()'s live row
	// manipulation - which can now both remove AND resurrect rows in place,
	// so there is nothing a pre-delivery compaction can do that the live
	// pass can't do better (and reversibly). This also removes the old
	// asymmetry where a peer hidden at delivery had no game row to restore
	// without a refresh.
	for (const LobbyCandidate& candidate : m_candidates)
	{
		// An orphaned ranked lobby can never be joined (its host is gone) and shows up as a
		// duplicate of that host's new lobby, so it is left out of the list the game gets. Not a
		// reversible live-pass hide like the rest: nothing about it can come back.
		if (candidate.orphaned && m_listKind == RoomListKind::Ranked)
		{
			continue;
		}
		shownCandidates.push_back(&candidate);
		if (candidate.ownerSteamId != 0 && !candidate.ownerName.empty())
		{
			m_verdicts[candidate.ownerSteamId].lastKnownName = candidate.ownerName;
		}
	}

	SortShownCandidates(&shownCandidates);
	for (const LobbyCandidate* const candidate : shownCandidates)
	{
		m_reachableLobbies.push_back(candidate->lobbyId);
	}

	m_lastShownCount = m_reachableLobbies.size();
	m_lastHiddenCount = 0; // live pass recomputes both within ~400ms
	LOG(1, "[RankedListFilter] delivering %s list (%s): %zu lobbies (full list, live pass filters), sortMode=%d\n",
		m_listKind == RoomListKind::PlayerRooms ? "player room" : "ranked",
		reason, m_reachableLobbies.size(),
		m_listKind == RoomListKind::PlayerRooms
			? Settings::settingsIni.playerRoomListSortMode : Settings::settingsIni.rankedListSortMode);

	m_hasRemapResult = true;
	m_pipelineState = PipelineState::Idle;
	m_pendingApiCall = 0;

	CCallbackBase* const handler = m_gameLobbyListHandler;
	m_gameLobbyListHandler = nullptr;
	if (handler == nullptr)
	{
		LOG(1, "[RankedListFilter] no game handler to deliver lobby list to\n");
		return;
	}

	LobbyMatchList_t patched = m_heldResult;
	patched.m_nLobbiesMatching = static_cast<uint32>(m_reachableLobbies.size());
	handler->Run(&patched, m_heldIOFailure, m_heldApiCall);

	// The game's own permutation array is reset only at SEARCH START (its
	// FUN_004a5430 identity reset), never per delivery - so a custom order we
	// wrote for the PREVIOUS list would still be in place when the game
	// rebuilds its rows from this delivery, scrambling it. Restore identity
	// right here, same call stack, before any render/selection code can run
	// (everything is on the game's main thread), then let the live pass
	// re-apply the proper order within ~400ms.
	WriteIdentityGamePermutation();
	m_lastLiveOrderTickMs = 0; // let the live pass run on the very next pump

	// The game's populate pass (which rewrites node payloads and the row
	// count from this delivery's records) runs on a subsequent tick, not
	// inside Run() - flag the live pass to re-learn the game-authored count
	// before it resumes any live hide/reorder work.
	m_gameListResyncPending = true;
	m_lastDeliveryTickMs = GetTickCount64();
}

void RankedListConnectionFilter::PollPendingConnectionConfirmation()
{
	if (m_pendingConnectionTarget == 0 || g_interfaces.pRoomManager == nullptr ||
		!g_interfaces.pRoomManager->IsRoomFunctional())
	{
		return;
	}
	// Before the confirmation below clears the pending state.
	InspectRoomAfterJoin();

	// Read the raw game room slots (same source the ranked prediction UI uses on
	// the confirmation screen) - NOT GetIMPlayersInCurrentRoom, which only lists
	// other Improvement-Mod users and misses vanilla-client opponents.
	const std::vector<const RoomMemberEntry*> roomMembers =
		g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch();
	for (const RoomMemberEntry* const member : roomMembers)
	{
		if (member == nullptr || member->steamId != m_pendingConnectionTarget)
		{
			continue;
		}

		// The target showed up in the game's own room struct - the connection
		// worked (this is what the confirmation screen renders from). Credit
		// them and stop tracking, so a voluntary back-out isn't punished.
		PeerVerdict& verdict = m_verdicts[m_pendingConnectionTarget];
		verdict.kind = PeerVerdict::Kind::Reachable;
		verdict.verdictTickMs = GetTickCount64();
		LOG(1, "[RankedListFilter] connection to steamId=%llu confirmed (room member) - back-out won't count as failure\n",
			static_cast<unsigned long long>(m_pendingConnectionTarget));
		m_pendingLobbyId = 0;
		m_pendingConnectionTarget = 0;
		return;
	}
}

void RankedListConnectionFilter::OnSteamCallbacksPump()
{
	// Background probe polling runs regardless of pipeline state, so verdicts
	// keep maturing after a list has been delivered (the game auto-refreshes
	// every few seconds and picks up the results).
	PollProbes();
	PollPendingConnectionConfirmation();
	PollInMatchRoomDump();
	PollLobbyLiveness();

	// Periodic whole-list reachability recheck - hidden entries included, so
	// recovered peers get restored live (see kListRecheckIntervalMs). Only on
	// the ranked menu (network task 4): the candidates are the last list seen,
	// and 2026-10-09 it kept opening P2P sessions to unreachable strangers
	// every 15-30 s through ten minutes of matches, including hosts whose
	// lobby had already closed.
	bool onRankedMenu = false;
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		const int32_t* const task = moduleBase != 0
			? reinterpret_cast<const int32_t*>(moduleBase + kRankedNetworkStructRva) : nullptr;
		onRankedMenu = task != nullptr && !IsBadReadPtr(task, sizeof(int32_t)) && *task == 4;
	}
	if (m_hasRemapResult && !m_candidates.empty() && IsPipelineActive() && onRankedMenu)
	{
		const unsigned long long now = GetTickCount64();
		if (m_lastListRecheckTickMs == 0)
		{
			// Delivery already probed everyone; start the cycle from there.
			m_lastListRecheckTickMs = now;
		}
		else if (now - m_lastListRecheckTickMs >= kListRecheckIntervalMs)
		{
			m_lastListRecheckTickMs = now;
			// Manual-restore exemptions last exactly one recheck cycle - from
			// here on, fresh data decides again.
			m_restoreExemptions.clear();
			int reprobed = 0;
			for (const LobbyCandidate& candidate : m_candidates)
			{
				const size_t inFlightBefore = m_probesInFlight.size();
				StartProbeIfNeeded(candidate.ownerSteamId, true);
				if (m_probesInFlight.size() != inFlightBefore)
				{
					++reprobed;
				}
			}
			LOG(1, "[RankedListFilter] periodic list recheck: re-probing %d of %zu candidates\n",
				reprobed, m_candidates.size());
		}
	}

	if (m_pipelineState == PipelineState::Idle)
	{
		// A list is already delivered and on screen (or nothing has ever been
		// requested yet, in which case this is a cheap no-op). Harvest each
		// row's Delay RTT and rewrite the game's own row permutation array in
		// place if the desired order changed - this is what makes the visible
		// list reorder itself live as measurements resolve, with no
		// re-delivery. (An earlier mechanism re-invoked the game's CCallResult
		// handler Run() here - proven to be a complete no-op, see progress doc
		// "MAJOR FINDING": the game reads the list exactly once per genuine
		// delivery. The permutation rewrite is the mechanism that actually
		// reaches the screen.)
		PollGameListAndApplyOrder();
	}
}

bool RankedListConnectionFilter::TryGetRemappedLobby(int index, uint64_t* outLobbyId)
{
	// Serve the remap whenever the pipeline produced one - this drives both
	// hiding (filter) and reordering (sort), which are independent features.
	if (!m_hasRemapResult || outLobbyId == nullptr)
	{
		return false;
	}

	if (index < 0 || static_cast<size_t>(index) >= m_reachableLobbies.size())
	{
		*outLobbyId = 0;
		return true; // past the end of the compacted list
	}

	*outLobbyId = m_reachableLobbies[static_cast<size_t>(index)];
	return true;
}

void RankedListConnectionFilter::OnJoinLobbyAttempt(uint64_t lobbyId, uint64_t lobbyOwnerSteamId)
{
	// Only ranked joins are judged. A player room (room list, invite link) has
	// spectators and a running match by design, so neither its slot layout nor
	// a back-out says anything about the host's reachability.
	if (!IsInRankedNetworkFlow())
	{
		LOG(1, "[RankedListFilter] join outside the ranked screens: lobby=%llu owner=%llu - not tracked\n",
			static_cast<unsigned long long>(lobbyId),
			static_cast<unsigned long long>(lobbyOwnerSteamId));
		m_pendingLobbyId = 0;
		m_pendingConnectionTarget = 0;
		m_pendingJoinTickMs = 0;
		return;
	}

	m_pendingLobbyId = lobbyId;
	m_pendingConnectionTarget = lobbyOwnerSteamId;
	m_pendingJoinTickMs = GetTickCount64();
	m_pendingRefusal = 0;
	m_pendingPreJoinMembers = -1;
	m_pendingPreJoinMax = 0;
	{
		const auto livenessIt = m_lobbyLiveness.find(lobbyId);
		if (livenessIt != m_lobbyLiveness.end() && livenessIt->second.known && livenessIt->second.exists)
		{
			m_pendingPreJoinMembers = livenessIt->second.members;
			m_pendingPreJoinMax = livenessIt->second.memberMax > 0 ? livenessIt->second.memberMax : 2;
		}
	}

	// Layer-3 instrumentation: the exact pre-join matchmaking state, so every
	// failure that follows can be discriminated post-mortem from the log.
	LOG(1, "[RankedListFilter] join attempt: lobby=%llu owner=%llu | pre-join %s\n",
		static_cast<unsigned long long>(lobbyId),
		static_cast<unsigned long long>(lobbyOwnerSteamId),
		DescribeLobbyLiveness(lobbyId).c_str());

	// Fire a fresh data request immediately - if the join fails, the answer
	// (often arriving within the failure window) captures the room's true
	// state at failure time.
	if (g_interfaces.pSteamMatchmakingWrapper != nullptr &&
		g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking != nullptr)
	{
		g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking->RequestLobbyData(CSteamID(lobbyId));
	}
}

void RankedListConnectionFilter::OnMatchStarted()
{
	// The pending attempt succeeded - clear it so a later ordinary LeaveLobby
	// (match/set ending normally) isn't mistaken for a failed connection.
	// Also credit the opponent as reachable: a real match is the strongest
	// possible reachability signal.
	if (m_pendingConnectionTarget != 0)
	{
		PeerVerdict& verdict = m_verdicts[m_pendingConnectionTarget];
		verdict.kind = PeerVerdict::Kind::Reachable;
		verdict.verdictTickMs = GetTickCount64();
		if (verdict.probeElapsedMs == ~0ull)
		{
			verdict.probeElapsedMs = 0; // proven by a real match - best possible standing
		}
	}
	m_pendingLobbyId = 0;
	m_pendingConnectionTarget = 0;
}

void RankedListConnectionFilter::OnLobbyEnter(LobbyEnter_t* pParam)
{
	if (!pParam || pParam->m_EChatRoomEnterResponse == k_EChatRoomEnterResponseSuccess)
	{
		return;
	}

	const unsigned int response = static_cast<unsigned int>(pParam->m_EChatRoomEnterResponse);
	const uint64_t lobbyId = pParam->m_ulSteamIDLobby;
	const unsigned long long now = GetTickCount64();
	LOG(1, "[RankedListFilter] join outcome: LobbyEnter FAILED response=%u(%s) lobby=%llu elapsedMs=%llu | %s\n",
		response, ChatRoomEnterResponseName(response),
		static_cast<unsigned long long>(lobbyId),
		m_pendingJoinTickMs != 0 ? now - m_pendingJoinTickMs : 0ull,
		DescribeLobbyLiveness(lobbyId).c_str());

	// Feed the outcome back into the liveness cache so the row hides
	// immediately (the poll would learn the same thing a few seconds later).
	const auto livenessIt = m_lobbyLiveness.find(lobbyId);
	if (livenessIt != m_lobbyLiveness.end())
	{
		livenessIt->second.known = true;
		livenessIt->second.lastUpdateTickMs = now;
		if (response == k_EChatRoomEnterResponseDoesntExist)
		{
			livenessIt->second.exists = false;
		}
		else if (response == k_EChatRoomEnterResponseFull)
		{
			livenessIt->second.members = (livenessIt->second.memberMax > 0)
				? livenessIt->second.memberMax : 2;
		}
	}

	char reason[48];
	sprintf_s(reason, "LobbyEnter failed response=%u", response);
	NotifyConnectionAttemptFailed(reason);
}

void RankedListConnectionFilter::OnHostRefusedJoin(uint64_t hostSteamId, int reason)
{
	if (hostSteamId != 0 && hostSteamId == m_pendingConnectionTarget && m_pendingLobbyId != 0)
	{
		m_pendingRefusal = reason;
	}
}

void RankedListConnectionFilter::OnLeaveLobby(uint64_t lobbyId)
{
	if (lobbyId != 0 && lobbyId == m_pendingLobbyId && m_pendingConnectionTarget != 0 && m_pendingRefusal != 0)
	{
		// The host answered, so the connection worked: this is never "unreachable". A full
		// room is only suspicious when Steam showed a free slot before we joined - that is the
		// stuck room (Lobby.md: a room snapshot from an old host replaced theirs, and their
		// game now counts a player who is gone). It stays hidden as long as that lobby is
		// listed; the hidden-players popup can restore it.
		const bool fullRefusal = m_pendingRefusal >= 2 && m_pendingRefusal <= 4;
		const bool hadFreeSlot = m_pendingPreJoinMembers >= 0 && m_pendingPreJoinMembers < m_pendingPreJoinMax;
		LOG(1, "[RankedListFilter] join outcome: host refused (0x34 reason %d), lobby had %d/%d before the join\n",
			m_pendingRefusal, m_pendingPreJoinMembers, m_pendingPreJoinMax);
		if (fullRefusal && hadFreeSlot)
		{
			MarkLobbyBroken(lobbyId, m_pendingConnectionTarget,
				"stuck room: its game refused the join as full while its lobby had a free slot");
			m_brokenLobbies[lobbyId].stuck = true;
		}
		m_pendingLobbyId = 0;
		m_pendingConnectionTarget = 0;
		m_pendingJoinTickMs = 0;
		m_pendingRefusal = 0;
		return;
	}
	if (lobbyId != 0 && lobbyId == m_pendingLobbyId && m_pendingConnectionTarget != 0)
	{
		const unsigned long long now = GetTickCount64();
		LOG(1, "[RankedListFilter] join outcome: LeaveLobby before match start lobby=%llu elapsedMs=%llu | %s\n",
			static_cast<unsigned long long>(lobbyId),
			m_pendingJoinTickMs != 0 ? now - m_pendingJoinTickMs : 0ull,
			DescribeLobbyLiveness(lobbyId).c_str());
		// The Steam layer accepted the join (no LobbyEnter failure preceded
		// this) but the game backed out before a match - the zombie-room
		// class. Mark THIS lobby broken persistently; the 2-minute reputation
		// hide below still applies as the immediate reaction.
		MarkLobbyBroken(lobbyId, m_pendingConnectionTarget, "join accepted, game backed out pre-match");
		MarkUnreachable(m_pendingConnectionTarget, "LeaveLobby before match start");
	}
	m_pendingLobbyId = 0;
	m_pendingConnectionTarget = 0;
	m_pendingJoinTickMs = 0;
}

void RankedListConnectionFilter::NotifyConnectionAttemptFailed(const char* reason)
{
	if (m_pendingConnectionTarget != 0)
	{
		// The RankMatchLeaveMyself timeout (~34s RTT-check stall) is also a
		// host-side wedge - the Steam join worked, the host never talked.
		// LobbyEnter failures come through here too, but those clear
		// m_pendingLobbyId semantics differently: only mark broken when the
		// failure is NOT a Steam-layer rejection (those are RoomClosed/
		// RoomFull, already fed into the liveness cache by OnLobbyEnter).
		if (m_pendingLobbyId != 0 && strncmp(reason, "LobbyEnter", 10) != 0)
		{
			MarkLobbyBroken(m_pendingLobbyId, m_pendingConnectionTarget, reason);
		}
		MarkUnreachable(m_pendingConnectionTarget, reason);
	}
	m_pendingLobbyId = 0;
	m_pendingConnectionTarget = 0;
	m_pendingJoinTickMs = 0;
}

void RankedListConnectionFilter::OnLobbyDataUpdate(LobbyDataUpdate_t* pParam)
{
	if (pParam == nullptr)
	{
		return;
	}
	// Member-scoped updates (lobby != member) carry per-member data we don't
	// use; the lobby-wide answer is what liveness needs.
	if (pParam->m_ulSteamIDLobby != pParam->m_ulSteamIDMember)
	{
		return;
	}
	const auto it = m_lobbyLiveness.find(pParam->m_ulSteamIDLobby);
	if (it == m_lobbyLiveness.end())
	{
		return; // not one of ours (the game requests lobby data too)
	}
	LobbyLiveness& liveness = it->second;
	const unsigned long long now = GetTickCount64();
	const bool firstUpdate = !liveness.known;
	const bool wasExisting = liveness.exists;
	const int prevMembers = liveness.members;
	liveness.known = true;
	liveness.lastUpdateTickMs = now;

	if (!pParam->m_bSuccess)
	{
		liveness.exists = false;
		if (wasExisting || firstUpdate)
		{
			LOG(1, "[RankedListFilter] lobby liveness: lobby=%llu owner=%llu ROOM CLOSED (Steam: lobby no longer exists)\n",
				static_cast<unsigned long long>(liveness.lobbyId),
				static_cast<unsigned long long>(liveness.ownerSteamId));
		}
		return;
	}

	liveness.exists = true;
	ISteamMatchmaking* const raw =
		(g_interfaces.pSteamMatchmakingWrapper != nullptr)
		? g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking : nullptr;
	if (raw != nullptr)
	{
		const CSteamID lobby(liveness.lobbyId);
		liveness.members = raw->GetNumLobbyMembers(lobby);
		liveness.memberMax = raw->GetLobbyMemberLimit(lobby);
		const char* const sessionFlag = raw->GetLobbyData(lobby, "PLAYER_SESSION_FLAG");
		const char* const sessionValue = raw->GetLobbyData(lobby, "PLAYER_SESSION_VALUE");
		const char* const networkVersion = raw->GetLobbyData(lobby, "NETWORK_VERSION");
		liveness.sessionFlag = (sessionFlag != nullptr) ? sessionFlag : "";
		liveness.sessionValue = (sessionValue != nullptr) ? sessionValue : "";
		liveness.networkVersion = (networkVersion != nullptr) ? networkVersion : "";
	}

	// Log on first observation and on any state change (existence flip back,
	// member count change) - quiet while nothing moves, so the round-robin
	// doesn't flood the log.
	if (firstUpdate || !wasExisting || liveness.members != prevMembers)
	{
		LOG(1, "[RankedListFilter] lobby liveness: lobby=%llu owner=%llu %s members=%d/%d sessionFlag='%s' sessionValue='%s' netVer='%s'\n",
			static_cast<unsigned long long>(liveness.lobbyId),
			static_cast<unsigned long long>(liveness.ownerSteamId),
			wasExisting ? "update" : "ROOM ALIVE AGAIN",
			liveness.members, liveness.memberMax,
			liveness.sessionFlag.c_str(), liveness.sessionValue.c_str(),
			liveness.networkVersion.c_str());
	}
}

void RankedListConnectionFilter::PollLobbyLiveness()
{
	if (!m_hasRemapResult || m_candidates.empty() || !IsPipelineActive() ||
		g_interfaces.pSteamMatchmakingWrapper == nullptr ||
		g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking == nullptr)
	{
		return;
	}
	const unsigned long long now = GetTickCount64();
	if (now - m_lastLivenessRequestTickMs < kLivenessRequestSpacingMs)
	{
		return;
	}

	// Pick the candidate whose liveness data is oldest (never-requested wins),
	// skipping any that were requested recently enough.
	LobbyLiveness* stalest = nullptr;
	for (const LobbyCandidate& candidate : m_candidates)
	{
		const auto it = m_lobbyLiveness.find(candidate.lobbyId);
		if (it == m_lobbyLiveness.end())
		{
			continue; // seeded at delivery; absent means pruned/stale row
		}
		LobbyLiveness& liveness = it->second;
		if (now - liveness.lastRequestTickMs < kLobbyLivenessIntervalMs)
		{
			continue;
		}
		if (stalest == nullptr || liveness.lastRequestTickMs < stalest->lastRequestTickMs)
		{
			stalest = &liveness;
		}
	}
	if (stalest == nullptr)
	{
		return;
	}
	stalest->lastRequestTickMs = now;
	m_lastLivenessRequestTickMs = now;
	g_interfaces.pSteamMatchmakingWrapper->m_SteamMatchmaking->RequestLobbyData(CSteamID(stalest->lobbyId));
	LOG(7, "[RankedListFilter] liveness poll: RequestLobbyData lobby=%llu\n",
		static_cast<unsigned long long>(stalest->lobbyId));
}

void RankedListConnectionFilter::MarkLobbyBroken(uint64_t lobbyId, uint64_t ownerSteamId, const char* reason)
{
	if (lobbyId == 0)
	{
		return;
	}
	BrokenLobbyInfo& info = m_brokenLobbies[lobbyId];
	info.ownerSteamId = ownerSteamId;
	info.markTickMs = GetTickCount64();
	++info.failCount;
	info.reason = (reason != nullptr) ? reason : "";
	LOG(1, "[RankedListFilter] room marked BROKEN: lobby=%llu owner=%llu failCount=%d reason='%s' - hidden until the owner advertises a new lobby\n",
		static_cast<unsigned long long>(lobbyId),
		static_cast<unsigned long long>(ownerSteamId),
		info.failCount, info.reason.c_str());
}

std::string RankedListConnectionFilter::DescribeLobbyLiveness(uint64_t lobbyId) const
{
	char buf[256];
	const auto it = m_lobbyLiveness.find(lobbyId);
	if (it == m_lobbyLiveness.end())
	{
		snprintf(buf, sizeof(buf), "liveness: untracked");
		return buf;
	}
	const LobbyLiveness& liveness = it->second;
	const unsigned long long now = GetTickCount64();
	const auto brokenIt = m_brokenLobbies.find(lobbyId);
	snprintf(buf, sizeof(buf),
		"liveness: known=%d exists=%d members=%d/%d sessionFlag='%s' sessionValue='%s' netVer='%s' dataAgeMs=%llu listedAgeMs=%llu%s",
		liveness.known ? 1 : 0, liveness.exists ? 1 : 0,
		liveness.members, liveness.memberMax,
		liveness.sessionFlag.c_str(), liveness.sessionValue.c_str(),
		liveness.networkVersion.c_str(),
		liveness.lastUpdateTickMs != 0 ? now - liveness.lastUpdateTickMs : 0ull,
		liveness.lastListedTickMs != 0 ? now - liveness.lastListedTickMs : 0ull,
		(brokenIt != m_brokenLobbies.end()) ? " [MARKED BROKEN]" : "");
	return buf;
}

bool RankedListConnectionFilter::IsSteamIdFiltered(uint64_t steamId) const
{
	if (!Settings::settingsIni.enableRankedListConnectionFilter)
	{
		return false;
	}
	return ShouldHidePeer(steamId, GetTickCount64());
}

void RankedListConnectionFilter::GetHiddenPeers(std::vector<HiddenPeerInfo>* outPeers) const
{
	if (outPeers == nullptr)
	{
		return;
	}
	outPeers->clear();

	// Serve the live snapshot built by PollGameListAndApplyOrder - every row
	// currently hidden from the on-screen list, whatever the reason
	// (reputation, network tier filter, requirement filter). Peers with no
	// displayable name are skipped per user direction - an anonymous
	// "??? - unreachable" row is just noise.
	for (const auto& entry : m_liveHiddenPeers)
	{
		if (entry.second.name.empty())
		{
			continue;
		}
		outPeers->push_back(entry.second);
	}

	SortHiddenPeers(outPeers);
}

void RankedListConnectionFilter::RestorePeer(uint64_t steamId)
{
	// Clears any reputation verdict AND exempts the peer from the rule-based
	// filters (network tier / requirement) until the next periodic recheck -
	// the row returns within ~400ms either way, and may legitimately re-hide
	// once fresh data says so again.
	m_verdicts.erase(steamId);
	m_restoreExemptions.insert(steamId);
	// A manual restore also forgives this owner's broken-room marks - the
	// user explicitly wants to try them again.
	for (auto it = m_brokenLobbies.begin(); it != m_brokenLobbies.end();)
	{
		if (it->second.ownerSteamId == steamId)
		{
			it = m_brokenLobbies.erase(it);
		}
		else
		{
			++it;
		}
	}
	LOG(1, "[RankedListFilter] user restored steamId=%llu - verdict cleared, broken marks cleared, filters exempted until next recheck\n",
		static_cast<unsigned long long>(steamId));
}

void RankedListConnectionFilter::RestoreAllPeers()
{
	size_t restored = 0;
	for (const auto& entry : m_liveHiddenPeers)
	{
		m_verdicts.erase(entry.first);
		m_restoreExemptions.insert(entry.first);
		for (auto brokenIt = m_brokenLobbies.begin(); brokenIt != m_brokenLobbies.end();)
		{
			if (brokenIt->second.ownerSteamId == entry.first)
			{
				brokenIt = m_brokenLobbies.erase(brokenIt);
			}
			else
			{
				++brokenIt;
			}
		}
		++restored;
	}
	LOG(1, "[RankedListFilter] user restored all hidden peers (%zu)\n", restored);
}

void RankedListConnectionFilter::GetLastListCounts(size_t* outShown, size_t* outHidden) const
{
	if (outShown != nullptr)
	{
		*outShown = m_lastShownCount;
	}
	if (outHidden != nullptr)
	{
		*outHidden = m_lastHiddenCount;
	}
}

bool RankedListConnectionFilter::IsPipelineActive() const
{
	return IsPipelineActiveFor(m_listKind);
}

int RankedListConnectionFilter::ConnectionTierFloor(RoomListKind kind)
{
	if (Settings::settingsIni.connectionBadgeShowsMs || kind == RoomListKind::None)
		return 0;
	const int floor = kind == RoomListKind::PlayerRooms
		? Settings::settingsIni.playerRoomListNetworkFilter : Settings::settingsIni.rankedListNetworkFilter;
	return (floor < 0 || floor > 4) ? 0 : floor;
}

int RankedListConnectionFilter::ConnectionPingLimitMs(RoomListKind kind)
{
	if (!Settings::settingsIni.connectionBadgeShowsMs || kind == RoomListKind::None)
		return 0;
	const int limit = kind == RoomListKind::PlayerRooms
		? Settings::settingsIni.playerRoomListMaxPingMs : Settings::settingsIni.rankedListMaxPingMs;
	return limit < 0 ? 0 : limit;
}

bool RankedListConnectionFilter::IsPipelineActiveFor(RoomListKind kind)
{
	switch (kind)
	{
	case RoomListKind::Ranked:
		return Settings::settingsIni.enableRankedListConnectionFilter ||
			Settings::settingsIni.rankedListSortMode != RankedListSortMode_Default ||
			ConnectionFilterOn(kind) ||
			Settings::settingsIni.hideUnmetRequirementRooms;
	case RoomListKind::PlayerRooms:
		return Settings::settingsIni.playerRoomListSortMode != PlayerRoomListSortMode_Default ||
			ConnectionFilterOn(kind) ||
			Settings::settingsIni.playerRoomListHideUnmetRequirement;
	default:
		return false;
	}
}

int RankedListConnectionFilter::CountPopulatedGameRows() const
{
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase == 0)
	{
		return 0;
	}

	// DIAGNOSTIC: confirms whether the row container has actually been
	// placement-constructed yet (bit 0 of this flag). If it's unset, the
	// container is all-zero regardless of address correctness.
	const int32_t* const initGuard =
		reinterpret_cast<const int32_t*>(moduleBase + kRowContainerInitGuardRva);
	const bool initGuardReadable = !IsBadReadPtr(initGuard, sizeof(int32_t));
	const bool initDone = initGuardReadable && (*initGuard & 1) != 0;

	const uintptr_t container = moduleBase + kRowContainerRva;

	int count = 0;
	int firstNonZeroRawByte = -1;
	for (int i = 0; i < kMaxRows; ++i)
	{
		const uint8_t* const row = reinterpret_cast<const uint8_t*>(container + kRowArrayOffset + i * kRowStride);
		if (IsBadReadPtr(row, kRowStride))
		{
			continue;
		}
		if (*reinterpret_cast<const int32_t*>(row + kRowOccupied) != 0)
		{
			++count;
		}
		if (firstNonZeroRawByte < 0)
		{
			for (uintptr_t b = 0; b < kRowStride; ++b)
			{
				if (row[b] != 0)
				{
					firstNonZeroRawByte = i;
					break;
				}
			}
		}
	}

	RowDiagnostic().Report(FormatDiagnostic(
		"initGuardReadable=%d initDone=%d populatedRows=%d firstNonZeroRow=%d",
		initGuardReadable ? 1 : 0, initDone ? 1 : 0, count, firstNonZeroRawByte));

	return count;
}

void RankedListConnectionFilter::DiagnosticLogRankedListMgrSlot() const
{
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase == 0)
	{
		return;
	}

	// Rate limiting and de-duplication both live in the diagnostic object now,
	// so the vtable walk below still runs at most once per second but a steady
	// manager state costs one log line instead of one per second. Tick() flushes
	// a value that was held back by the rate floor and then stopped changing.
	RankedListMgrDiagnostic().Tick();

	static unsigned long long s_lastSampleTickMs = 0;
	const unsigned long long now = GetTickCount64();
	if (now - s_lastSampleTickMs < 1000)
	{
		return;
	}
	s_lastSampleTickMs = now;

	const void* const* const slot =
		reinterpret_cast<const void* const*>(moduleBase + kRankedListMgrSlotRva);
	if (IsBadReadPtr(slot, sizeof(void*)))
	{
		RankedListMgrDiagnostic().Report("slot unreadable");
		return;
	}

	const void* const mgr = *slot;
	if (mgr == nullptr)
	{
		RankedListMgrDiagnostic().Report("mgr=null");
		return;
	}

	// Non-null alone is the key confirmation this pass needs - see progress
	// doc step 1. Also peek the vtable pointer (first field) so a future
	// pass can sanity-check it's a real object, not garbage.
	const void* vtable = nullptr;
	if (!IsBadReadPtr(mgr, sizeof(void*)))
	{
		vtable = *reinterpret_cast<const void* const*>(mgr);
	}

	// Step 2 (progress doc): call the mgr's own vtable slot 7 (+0x1c) the
	// same way the game's FUN_004a7b40 does - thiscall, this=mgr, no
	// explicit args, per the decompile (`(**(code**)(*mgr+0x1c))()`) - to
	// get the row-list struct, then read its +0xae8 count field. This is a
	// real virtual call into game code, but it's the exact same call the
	// game itself performs every frame while the list is drawn, so it's
	// safe to replicate. Deliberately NOT calling the per-row entry's own
	// slot 7 (the actual tier getter) yet - that call takes an unconfirmed
	// explicit argument in the game's code and guessing it risks a crash;
	// see the progress doc for why this step stops here.
	int rowCount = -1;
	std::string tierDump;
	if (vtable != nullptr && !IsBadReadPtr(reinterpret_cast<const uint8_t*>(vtable) + 0x1c, sizeof(void*)))
	{
		typedef void*(__thiscall * GetListStructFn)(void*);
		const GetListStructFn getListStruct =
			*reinterpret_cast<const GetListStructFn*>(reinterpret_cast<uintptr_t>(vtable) + 0x1c);
		if (getListStruct != nullptr)
		{
			void* const listStruct = getListStruct(const_cast<void*>(mgr));
			if (listStruct != nullptr &&
				!IsBadReadPtr(reinterpret_cast<const uint8_t*>(listStruct) + 0xae8, sizeof(int32_t)))
			{
				rowCount = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(listStruct) + 0xae8);

				// Per-row tier-vs-name correlation loop stays DISABLED (see
				// "MAJOR NEW FINDING" in the progress doc - that correlation
				// is proven unreliable). Re-enabled just enough rows here
				// (kIdentityProbeRowCount) for a NARROWER, SAFER purpose:
				// this exact walk (FUN_004a5450 + entry vtable slot 7) has
				// been called from the mod's own code across many prior
				// sessions with zero crashes - only a live CDB breakpoint on
				// the underlying game function ever crashed the game (see
				// progress doc "live CDB debugging attempts" - two crashes,
				// both from setting an actual breakpoint, never from the
				// mod's own calls). So it's safe to also peek the entry's own
				// vtable pointer here (already read as entryVtable below,
				// previously discarded after use) and log its RVA, to
				// identify the entry's concrete class statically via Ghidra
				// - entirely without a live debugger.
				const uint8_t* const permutationArray =
					reinterpret_cast<const uint8_t*>(listStruct) + 0xaf4;
				typedef void* (__thiscall * WalkRowListFn)(void*, int32_t);
				const WalkRowListFn walkRowList =
					reinterpret_cast<WalkRowListFn>(moduleBase + kWalkRowListRva);
				typedef uint8_t(__thiscall * GetTierFn)(void*);

				constexpr int kIdentityProbeRowCount = 10;
				const int rowsToRead = (rowCount <= 0) ? 0 : (rowCount < kIdentityProbeRowCount ? rowCount : kIdentityProbeRowCount);
				for (int row = 0; row < rowsToRead; ++row)
				{
					const int32_t* const permutationSlot =
						reinterpret_cast<const int32_t*>(permutationArray + row * 4);
					if (IsBadReadPtr(permutationSlot, sizeof(int32_t)))
					{
						break;
					}
					const int32_t underlyingIndex = *permutationSlot;

					void* const entry = walkRowList(listStruct, underlyingIndex);
					if (entry == nullptr || IsBadReadPtr(entry, sizeof(void*)))
					{
						continue;
					}
					const void* const entryVtable = *reinterpret_cast<void* const*>(entry);
					if (entryVtable == nullptr ||
						IsBadReadPtr(reinterpret_cast<const uint8_t*>(entryVtable) + 0x1c, sizeof(void*)))
					{
						continue;
					}
					const GetTierFn getTier =
						*reinterpret_cast<const GetTierFn*>(reinterpret_cast<uintptr_t>(entryVtable) + 0x1c);
					if (getTier == nullptr)
					{
						continue;
					}
					const uint8_t tier = getTier(entry);

					// Include the peer's name (not just row index) so a
					// screenshot of the actual on-screen list can be
					// directly, visually cross-referenced line-by-line
					// against this log - added after steamId-only
					// correlation of a user-provided screenshot proved
					// ambiguous. Row-to-name mapping only valid if
					// rowCount==m_reachableLobbies.size(), already required
					// above to even reach this loop.
					const char* name = "???";
					if (static_cast<size_t>(row) < m_reachableLobbies.size())
					{
						const uint64_t lobbyId = m_reachableLobbies[static_cast<size_t>(row)];
						for (const LobbyCandidate& candidate : m_candidates)
						{
							if (candidate.lobbyId == lobbyId)
							{
								if (!candidate.ownerName.empty())
								{
									name = candidate.ownerName.c_str();
								}
								break;
							}
						}
					}

					// Entry vtable RVA (address - moduleBase), computed and
					// logged entirely from within the mod's own already-safe
					// call chain - no live debugger needed. This is what
					// lets the entry's concrete class be identified
					// statically in Ghidra (0x00400000 + this RVA), to
					// check its fields/other vtable slots for an identity
					// value (steamId or similar) instead of relying on the
					// now-disproven positional row/name mapping.
					const uintptr_t entryVtableRva =
						reinterpret_cast<uintptr_t>(entryVtable) - moduleBase;

					// Candidate identity key (progress doc: "ENTRY vtable
					// resolved via static Ghidra analysis" section) - a
					// plain pointer chase, no virtual call, no calling-
					// convention risk. entry+0x114 is a sub-object pointer,
					// null until the game's own connection-quality resolver
					// (FUN_0046db40) runs for this row at least once; its
					// +0xc/+0x10 dwords are the same 2-dword key shape the
					// game itself uses elsewhere to correlate this row with
					// an established P2P connection (leading hypothesis:
					// the peer's Steam64 ID, not yet proven bit-for-bit).
					// Logged for correlation only - not used for any real
					// decision yet.
					uint32_t idLow = 0;
					uint32_t idHigh = 0;
					bool idKnown = false;
					const uint8_t* const idSubObjPtr = reinterpret_cast<const uint8_t*>(entry) + 0x114;
					if (!IsBadReadPtr(idSubObjPtr, sizeof(void*)))
					{
						const void* const idSubObj = *reinterpret_cast<void* const*>(idSubObjPtr);
						if (idSubObj != nullptr &&
							!IsBadReadPtr(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc, sizeof(uint32_t) * 2))
						{
							idLow = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0xc);
							idHigh = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(idSubObj) + 0x10);
							idKnown = true;
						}
					}

					// The +0x78 measured-RTT field that actually drives the
					// on-screen 0-4 Delay digit (see progress doc 2026-07-12
					// "Delay column source") - logged alongside the +0x74
					// icon tier so future sessions can cross-check both.
					int32_t rttMs = -1;
					const uint8_t* const rttPtr = reinterpret_cast<const uint8_t*>(entry) + 0x78;
					if (!IsBadReadPtr(rttPtr, sizeof(int32_t)))
					{
						rttMs = *reinterpret_cast<const int32_t*>(rttPtr);
					}
					const int delayDigit = GameDelayDigitFromRtt(rttMs);

					char part[200];
					if (idKnown)
					{
						snprintf(part, sizeof(part), " [%d]=icon:%u,delay:%d,rtt:%d(%s,vtableRva=0x%zx,id=%08x%08x)", row,
							static_cast<unsigned int>(tier), delayDigit, rttMs, name,
							static_cast<size_t>(entryVtableRva), idHigh, idLow);
					}
					else
					{
						snprintf(part, sizeof(part), " [%d]=icon:%u,delay:%d,rtt:%d(%s,vtableRva=0x%zx,id=unresolved)", row,
							static_cast<unsigned int>(tier), delayDigit, rttMs, name,
							static_cast<size_t>(entryVtableRva));
					}
					tierDump += part;
				}
			}
		}
	}

	RankedListMgrDiagnostic().Report(FormatDiagnostic(
		"mgr=0x%p vtable=0x%p rowCount=%d shownCount=%zu tiers:%s",
		mgr, vtable, rowCount, m_lastShownCount, tierDump.c_str()));
}

bool RankedListConnectionFilter::IsListOpen(RoomListKind kind)
{
	if (kind == RoomListKind::Ranked)
	{
		return IsLobbyListLikelyOpen();
	}
	if (kind != RoomListKind::PlayerRooms || g_gameVals.pGameState == nullptr ||
		*g_gameVals.pGameState != GameState_MainMenu)
	{
		return false;
	}
	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase == 0)
	{
		return false;
	}
	const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
	if (IsBadReadPtr(network, 0x08))
	{
		return false;
	}
	if (*reinterpret_cast<const int32_t*>(network) != kNetTaskPlayerMatch)
	{
		return false;
	}
	// The room list and the dialogs/join drawn over it. 0x49 (searching) is
	// left out: the list is empty then and the window would only flicker.
	const int32_t sub = *reinterpret_cast<const int32_t*>(network + 0x04);
	return sub == kPlayerMatchRoomList || sub == kPlayerMatchRequirementDialog ||
		sub == kPlayerMatchJoining || sub == kPlayerMatchJoinErrorDialog;
}

bool RankedListConnectionFilter::IsLobbyListLikelyOpen()
{
	const unsigned long long now = GetTickCount64();

	bool onList = false;
	int gstate = -1;
	int state = -1;
	int state1 = -1;

	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (moduleBase != 0 && g_gameVals.pGameState != nullptr)
	{
		gstate = *g_gameVals.pGameState;

		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (!IsBadReadPtr(network, 0x08))
		{
			state = *reinterpret_cast<const int32_t*>(network + 0x00);
			state1 = *reinterpret_cast<const int32_t*>(network + 0x04);

			// DIAGNOSTIC ONLY (neither affects onList below). Both used to run
			// unconditionally at the top of this function, which meant they
			// reached into the game's ranked-list manager and called through its
			// vtable every frame of every screen - including a training match,
			// where there is no ranked list and never will be. gstate/state are
			// plain reads, so gating on them is free and confines the vtable work
			// to the screens the diagnostics were written to describe.
			//
			// - CountPopulatedGameRows cross-checks the row-array signal against
			//   the gstate/state1 signal that IS driving visibility right now.
			// - DiagnosticLogRankedListMgrSlot confirms the manager singleton
			//   chain is live: non-null while a populated list is on screen
			//   confirms it, a persistent null kills the candidate.
			if (RankedDiagnosticsAreRelevant(gstate, state))
			{
				CountPopulatedGameRows();
				DiagnosticLogRankedListMgrSlot();
			}
			else
			{
				// Off the ranked screens entirely: close out whatever the last
				// observed values were, so the log states when and why sampling
				// stopped rather than the lines simply ceasing.
				RowDiagnostic().Close("stopped sampling (left the ranked screens)");
				RankedListMgrDiagnostic().Close("stopped sampling (left the ranked screens)");
			}

			// state==4's full non-confirmation range also covers screens that
			// are NOT the results list - state1==30 is the pre-search "press
			// search" entry screen (no results on screen at all), reached
			// every time the user backs out of results. Treating all of
			// state==4 as "on list" (the original approach) meant the config
			// window stayed open through that screen too - live testing
			// showed onList=1 continuously for 46s while the user backed out
			// and re-searched repeatedly, only closing once state left 4
			// entirely. RankedAutomationHarness.cpp already reverse-engineered
			// and validated the precise classification for these values
			// (IsRankedSearchEntryMenuState/IsRankedSearchResultsState/
			// IsRankedPostSearchBackState) - state1 in {36,38,39} is
			// specifically "results are rendered on screen", which is the
			// actual signal we want here.
			const bool isSearchResultsState = state1 == 36 || state1 == 38 || state1 == 39;

			// The game's own row list currently holds rows. This replaces an
			// earlier "RequestLobbyList issued within the last 50s" recency
			// window, which live testing (2026-07-12 DEBUG.txt) proved wrong:
			// the game's auto-refresh cadence is NOT bounded - observed gaps
			// of 95s and 144s between requests while idling on a perfectly
			// stable list - so the window expired and the config window
			// vanished mid-list (onList=0 with state1=39 for 45-90s stretches,
			// starting exactly 50s after the last request every time). The
			// row list itself is authoritative: populated per delivery,
			// cleared at search start/back-out (its count is zeroed by the
			// same functions that reset the permutation array).
			// m_gameListOrigCount covers the corner where the live hide pass
			// has temporarily shrunk the game's count to zero (all rows
			// hidden) - the list screen is still very much on screen then.
			bool gameListHasRows = m_gameListOrigCount > 0;
			if (!gameListHasRows)
			{
				const uint8_t* const listStruct = ResolveGameRowListStruct();
				if (listStruct != nullptr)
				{
					gameListHasRows = *reinterpret_cast<const int32_t*>(listStruct + 0xae8) > 0;
				}
			}

			// Additional exclusion: once a real room is joined with an actual
			// opponent (character select onward), IsRoomFunctional() goes true
			// and stays true - live testing showed state1 can stay at 39 (a
			// "results" value) the whole time even after joining, since the
			// automation harness's own state1 classification was designed for
			// progressing FROM results INTO character select, not for telling
			// them apart. IsRoomFunctional() alone isn't enough though: the
			// game also spins up a "functional" room in the background just
			// from sitting on the list (RoomOne/RoomTwo housekeeping, no
			// opponent yet) - confirmed live when the config window closed
			// itself ~8s into a fresh list with zero user input. Requiring an
			// actual other-member entry (the same source the confirmation
			// screen reads) filters that phantom room out.
			const bool inFunctionalRoomWithOpponent =
				g_interfaces.pRoomManager != nullptr && g_interfaces.pRoomManager->IsRoomFunctional() &&
				!g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch().empty();

			onList = gstate == GameState_MainMenu && state == 4 && isSearchResultsState &&
				gameListHasRows && !inFunctionalRoomWithOpponent;
		}
	}

	// DIAGNOSTIC (on change only): confirms the state values seen while testing
	// visibility - this let us pin down the confirmation-vs-list discriminator
	// in the first place. Previously it also re-logged once a second regardless,
	// which on a menu the user was not touching produced an identical line per
	// second indefinitely. onList joins the tracked tuple now, so a decision
	// flip is logged even when the raw states behind it did not move.
	VisibilityDiagnostic().Report(FormatDiagnostic(
		"gstate=%d state=%d state1=%d onList=%d",
		gstate, state, state1, onList ? 1 : 0));

	if (onList)
	{
		m_lastRowsPopulatedTickMs = now;
		return true;
	}
	// Short grace period to bridge single-frame reads mid-transition.
	constexpr unsigned long long kGraceMs = 750;
	return m_lastRowsPopulatedTickMs != 0 && now - m_lastRowsPopulatedTickMs < kGraceMs;
}

// ---- Stale-room detection ----
// 2026-09-26, three captures in one day: the click lands in the right Steam
// lobby (owner == the row clicked, 1/2 -> 2/2, host confirmed as a room member),
// yet "match found" shows two strangers already marked OK and nothing starts
// until RankMatchLeaveMyself ~2 minutes later. The room struct explains it:
// across 24 joins, every one that loaded a match had our entry at
// matchPlayerIndex 0/1 with a non-zero matchId, and every one that got kicked
// with a readable room had us at matchPlayerIndex 4 or 6 with matchId 0. The
// host's game-side room still holds its previous match's pair in slots 0/1 --
// their OK flags included -- and we get appended after them. No room existed
// on our side before the click, so the stale entries are the host's.
//
// Detection is possible ~300ms after LobbyEnter, the moment the room becomes
// functional. The mod already treats "join accepted, game backed out
// pre-match" as the zombie-room class in OnLeaveLobby; this just reaches the
// same verdict two minutes earlier, with a reason, and tells the player.
void RankedListConnectionFilter::InspectRoomAfterJoin()
{
	if (!Settings::settingsIni.rankedStaleRoomDetect)
	{
		return;
	}
	if (m_pendingLobbyId == 0 || m_pendingLobbyId == m_roomInspectedLobbyId)
	{
		return;
	}
	const RoomMemberEntry* const me = g_interfaces.pRoomManager->GetThisPlayerRoomMemberEntry();
	if (me == nullptr)
	{
		return; // our slot has not arrived yet; try again next poll
	}
	m_roomInspectedLobbyId = m_pendingLobbyId;

	// The decision lives in StuckRoom::ClassifyJoinedRoom (tested against logged rooms by
	// tools/stuckroom). It only judges joins on the ranked menu task: in a player room a joiner
	// landing past the match pair is just a spectator (2026-09-30, Karren). On the ranked menu a
	// room of another type is the same stale room as a slot past the pair: the host's table still
	// holds a room they were in (2026-12-28, Torterror: an FFA room, us at slot 5).
	StuckRoom::RoomView view{};
	{
		RoomType roomType = RoomType_Ranked;
		view.readable = g_interfaces.pRoomManager->TryGetRoomType(&roomType);
		view.type = static_cast<uint8_t>(roomType);
		view.status = StuckRoom::kRoomStatusFunctional;   // PollPendingConnectionConfirmation checked IsRoomFunctional
		for (uint16_t i = 0; i < MAX_PLAYERS_IN_ROOM && i < 8; ++i)
		{
			const RoomMemberEntry* const e = g_interfaces.pRoomManager->GetRoomMemberEntryByIndex(i);
			if (e != nullptr)
			{
				view.members[i] = StuckRoom::Member{ e->steamId, e->seatFlags, e->matchPlayerIndex };
			}
		}
		// Our own entry is matched by pointer below; make sure the view finds it by id too.
		bool found = false;
		for (const StuckRoom::Member& m : view.members)
		{
			found = found || (m.steamId == me->steamId);
		}
		if (!found)
		{
			view.members[7] = StuckRoom::Member{ me->steamId, me->seatFlags, me->matchPlayerIndex };
		}
	}
	int32_t task = -1;
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		const int32_t* const taskPtr = moduleBase != 0
			? reinterpret_cast<const int32_t*>(moduleBase + kRankedNetworkStructRva) : nullptr;
		if (taskPtr != nullptr && !IsBadReadPtr(taskPtr, sizeof(int32_t)))
		{
			task = *taskPtr;
		}
	}
	const StuckRoom::JoinVerdict verdict = StuckRoom::ClassifyJoinedRoom(view, me->steamId, static_cast<uint32_t>(task));
	if (verdict == StuckRoom::JoinVerdict::NotJudged)
	{
		LOG(1, "[RankedListFilter] room after join is not on the ranked menu (task %d, type 0x%02X) - stale-room check skipped\n",
			task, static_cast<unsigned int>(view.type));
		return;
	}

	const unsigned long long now = GetTickCount64();
	const unsigned long long sinceJoinMs = m_pendingJoinTickMs != 0 ? now - m_pendingJoinTickMs : 0ull;

	int occupied = 0;
	int othersInPair = 0;
	DumpRoomSlots("room after join", me, sinceJoinMs, &occupied, &othersInPair);

	if (verdict != StuckRoom::JoinVerdict::StaleNotInPair && verdict != StuckRoom::JoinVerdict::StaleWrongType)
	{
		return;
	}

	char reason[160];
	if (verdict == StuckRoom::JoinVerdict::StaleWrongType)
	{
		sprintf_s(reason, "stale room: a room of type 0x%02X instead of ranked, our slot matchPlayer=%u, %d occupied",
			static_cast<unsigned int>(view.type), me->matchPlayerIndex, occupied);
	}
	else
	{
		sprintf_s(reason, "stale room: our slot matchPlayer=%u matchId=%u, %d occupied, %d other(s) already in the pair",
			me->matchPlayerIndex, me->matchId, occupied, othersInPair);
	}
	LOG(1, "[RankedListFilter] !!! %s (lobby=%llu owner=%llu, +%llums after join)\n",
		reason, static_cast<unsigned long long>(m_pendingLobbyId),
		static_cast<unsigned long long>(m_pendingConnectionTarget), sinceJoinMs);

	const uint64_t lobbyId = m_pendingLobbyId;
	const uint64_t owner = m_pendingConnectionTarget;
	const bool autoLeave = Settings::settingsIni.rankedStaleRoomAutoLeave;
	MarkLobbyBroken(lobbyId, owner, reason);
	// We are still in the host's room until the game's cancel runs; closing the P2P session
	// here would cut the room's traffic out from under the game while it is still on screen.
	MarkUnreachable(owner, reason, false);
	if (g_notificationBar != nullptr)
	{
		g_notificationBar->AddNotification(autoLeave
			? L("Stale ranked room: the host still shows a previous match. Left it automatically.").c_str()
			: L("Stale ranked room: the host still shows a previous match. Cancel and pick someone else.").c_str());
	}
	if (autoLeave)
	{
		// Clear the pending state first so OnLeaveLobby does not mark the same failure a second
		// time with a generic reason. The leave itself is the game's own cancel from the popup
		// (LobbyFixes::LeaveRankedRoom), so the host gets our leave message like after a manual
		// cancel, and it only runs before any match.
		m_pendingLobbyId = 0;
		m_pendingConnectionTarget = 0;
		m_pendingJoinTickMs = 0;
		LOG(1, "[RankedListFilter] auto-leaving stale lobby %llu\n", static_cast<unsigned long long>(lobbyId));
		LobbyFixes::LeaveRankedRoom(lobbyId, reason);
	}
}

// One line per occupied slot. The six unnamed RoomMemberEntry bytes are logged
// raw on purpose: one of them is the "OK" state the popup renders. Right after
// a join every healthy dump shows +0x35..0x37 = 00 FF FF (nobody has pressed
// OK yet), so the flag is only identifiable from a dump taken once both
// players have confirmed -- that is what PollInMatchRoomDump is for.
void RankedListConnectionFilter::DumpRoomSlots(const char* tag, const RoomMemberEntry* me,
	unsigned long long sinceJoinMs, int* outOccupied, int* outOthersInPair)
{
	int occupied = 0;
	int othersInPair = 0;
	LOG(1, "[RankedListFilter] %s (lobby=%llu, +%llums): our slot member=%u matchPlayer=%u matchId=%u\n",
		tag, static_cast<unsigned long long>(m_pendingLobbyId != 0 ? m_pendingLobbyId : m_roomInspectedLobbyId),
		sinceJoinMs, me ? me->memberIndex : 255u, me ? me->matchPlayerIndex : 255u, me ? me->matchId : 0u);
	for (uint16_t i = 0; i < MAX_PLAYERS_IN_ROOM; ++i)
	{
		const RoomMemberEntry* const e = g_interfaces.pRoomManager->GetRoomMemberEntryByIndex(i);
		if (e == nullptr)
		{
			continue;
		}
		++occupied;
		if (e != me && e->matchPlayerIndex < 2)
		{
			++othersInPair;
		}
		const char* name = "<unknown>";
		if (g_interfaces.pSteamFriendsWrapper != nullptr)
		{
			const char* const resolved = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(e->steamId));
			if (resolved != nullptr && resolved[0] != '\0')
			{
				name = resolved;
			}
		}
		LOG(1, "[RankedListFilter]   slot[%u] member=%u steamId=%llu (%s)%s matchId=%u matchPlayer=%u netcolor=%u raw+1..3=%02X %02X %02X raw+35..37=%02X %02X %02X\n",
			i, e->memberIndex, static_cast<unsigned long long>(e->steamId), name,
			e == me ? " <me>" : (e->steamId == m_pendingConnectionTarget ? " <host>" : ""),
			e->matchId, e->matchPlayerIndex, e->netcolor,
			e->N00009344, e->N00009342, e->N00009340, e->N00009349, e->N0000934C, e->N0000934A);
	}
	if (outOccupied) *outOccupied = occupied;
	if (outOthersInPair) *outOthersInPair = othersInPair;
}

// Once per lobby, the first tick we are actually in a match: both players have
// pressed OK by now, so whichever byte changed since the post-join dump is the
// confirmation flag.
void RankedListConnectionFilter::PollInMatchRoomDump()
{
	if (!Settings::settingsIni.rankedStaleRoomDetect || g_interfaces.pRoomManager == nullptr)
	{
		return;
	}
	if (m_roomInspectedLobbyId == 0 || m_roomInspectedLobbyId == m_inMatchDumpedLobbyId)
	{
		return;
	}
	if (!g_interfaces.pRoomManager->IsRoomFunctional() || !g_interfaces.pRoomManager->IsThisPlayerInMatch())
	{
		return;
	}
	const RoomMemberEntry* const me = g_interfaces.pRoomManager->GetThisPlayerRoomMemberEntry();
	if (me == nullptr)
	{
		return;
	}
	m_inMatchDumpedLobbyId = m_roomInspectedLobbyId;
	DumpRoomSlots("room in match", me, 0ull, nullptr, nullptr);
}
