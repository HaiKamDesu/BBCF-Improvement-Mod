#pragma once
#include <cstdint>

// The decisions behind the stuck ranked room fixes, kept free of game memory and Windows so
// tools/stuckroom/replay_test.cpp can run them against every lobby state in a set of logs.
// The callers (LobbyFixes, RankedListConnectionFilter) only read the game's fields into these
// views and act on the answer.
//
// One root cause (docs/Decompilation/Lobby_C_NetworkServer.md, bug 1): the game hosts its own
// ranked lobby (net server +0x25DD == 3, the Steam lobby listed) while its single room table
// (roomMgr+0x22D10) holds another room, so every joiner is refused as "room full" or seated
// behind strangers. Room_Leave (0x0049DF90) takes the guest branch once our entry has lost the
// host bit, so the hosted lobby is never closed.
namespace StuckRoom
{
	constexpr uint32_t kFlagReady = 0x8;         // member +0x2C bit3: OK pressed
	constexpr uint32_t kFlagInMatch = 0x1000;    // member +0x2C: in a match
	constexpr uint32_t kFlagHost = 0x10000;      // member +0x2E bit0: owner of the room
	constexpr uint8_t kRoomTypeRanked = 0x10;
	constexpr uint32_t kRoomStatusFunctional = 2;
	constexpr uint8_t kHostStateHosting = 3;
	constexpr uint8_t kJoinStateWaitingAnswer = 2;   // 0x33 sent, waiting for 0x35 / 0x34
	constexpr uint32_t kTaskRankedMenu = 4;
	constexpr uint32_t kTaskRankedMatch = 5;
	constexpr uint32_t kStateRankedJoin = 0x2C;      // Ranked_JoinRow, toast "Connecting"
	constexpr uint32_t kStateRankedMatched = 0x2E;   // "match found" popup, waiting for both OK

	struct Member
	{
		uint64_t steamId;
		uint32_t flags;        // +0x2C
		uint8_t matchPlayer;   // +0x34
	};

	struct RoomView
	{
		bool readable;
		uint8_t type;          // +0x30
		uint32_t status;       // +0x00
		uint8_t count;         // +0x38
		uint8_t capacity;      // +0x04
		Member members[8];     // steamId 0 = empty
	};

	inline const Member* FindMember(const RoomView& room, uint64_t id)
	{
		if (!room.readable || !id)
			return nullptr;
		for (const Member& m : room.members)
		{
			if (m.steamId == id)
				return &m;
		}
		return nullptr;
	}

	// ------------------------------------------------------------------ host side

	struct HostView
	{
		uint8_t hostState;      // net server +0x25DD
		uint8_t joinState;      // +0x25E0
		bool createBusy;        // CreateObj +4
		uint64_t ownLobby;      // CreateObj +0x3C, the lobby we created
		uint64_t currentLobby;  // +0x25D0, set by the create and join objects, cleared by a leave
		uint32_t task;          // network task +0
		uint32_t taskState;     // network task +4
		bool onMenus;           // game state = main menu (the ranked screens live there)
	};

	enum class HostFault
	{
		None,
		OrphanWhileJoined,   // hosting our lobby while the game joined another one
		RoomReset,           // the room table was reset (capacity 0): the guest role ended
		OwnEntryMissing,     // the table holds a room we are not in
		HostBitLost,         // we are in it, but as a guest
		NotRanked,           // a room of another type, on the ranked menu
	};

	inline const char* HostFaultName(HostFault f)
	{
		switch (f)
		{
		case HostFault::OrphanWhileJoined: return "joined another lobby";
		case HostFault::RoomReset: return "room table reset";
		case HostFault::OwnEntryMissing: return "we are not in our room table";
		case HostFault::HostBitLost: return "we lost the host bit";
		case HostFault::NotRanked: return "room is not a ranked room";
		default: return "none";
		}
	}

	// What is wrong with our hosted ranked lobby, if anything. Guards, all required:
	//  - host state 3 (hosting), the create call idle and our created lobby known;
	//  - OrphanWhileJoined (the rule from before): the current lobby is another one, on the
	//    ranked menu or ranked match task (the caller still waits for the menus to act);
	//  - every other fault: ranked menu task (4) on the menus, no join in progress (join state 0)
	//    and the current lobby is ours or none, so a join, a match, character select, player
	//    rooms and the 2D lobby are never judged. A healthy ranked host always has its own entry
	//    with the host bit in a ranked room of capacity 2 (Room_OnCreated 0x0049EE00), also while
	//    a guest sits in it and through the match.
	inline HostFault ClassifyHostRoom(const HostView& h, const RoomView& room, uint64_t self)
	{
		if (h.hostState != kHostStateHosting || h.createBusy || !h.ownLobby)
			return HostFault::None;
		if (h.currentLobby && h.currentLobby != h.ownLobby)
			return (h.task == kTaskRankedMenu || h.task == kTaskRankedMatch) ? HostFault::OrphanWhileJoined : HostFault::None;
		if (h.task != kTaskRankedMenu || !h.onMenus || h.joinState != 0 || !self || !room.readable)
			return HostFault::None;
		if (room.capacity == 0)
			return HostFault::RoomReset;
		const Member* me = FindMember(room, self);
		if (!me)
			return HostFault::OwnEntryMissing;
		if (!(me->flags & kFlagHost))
			return HostFault::HostBitLost;
		if (room.type != kRoomTypeRanked)
			return HostFault::NotRanked;
		return HostFault::None;
	}

	// A fault must hold without a break for settleMs (and for the same lobby) before the repair
	// runs: creating a room and the game's own close pass through short in-between states.
	struct HostRepairTimer
	{
		uint64_t lobby = 0;
		uint64_t sinceMs = 0;
		bool armed = false;

		// true when the repair should run now.
		bool Update(HostFault fault, uint64_t ownLobby, uint64_t nowMs, uint64_t settleMs)
		{
			if (fault == HostFault::None)
			{
				armed = false;
				return false;
			}
			if (!armed || lobby != ownLobby)
			{
				armed = true;
				lobby = ownLobby;
				sinceMs = nowMs;
				return false;
			}
			return nowMs - sinceMs >= settleMs;
		}
	};

	// ------------------------------------------------------------------ joiner side

	enum class JoinVerdict
	{
		NotJudged,        // not a ranked-menu join
		Wait,             // no functional room with our entry yet
		Healthy,
		StaleNotInPair,   // seated past the match pair (the host still holds its previous match)
		StaleWrongType,   // the host's table holds a room of another type (2026-12-28 Torterror: FFA)
	};

	// The room we got after a ranked-menu join. Only ever judged on the ranked menu task (4):
	// a player room (task 6/7) seats a joiner past the pair as a spectator by design
	// (2026-09-30 Karren).
	inline JoinVerdict ClassifyJoinedRoom(const RoomView& room, uint64_t self, uint32_t task)
	{
		if (task != kTaskRankedMenu)
			return JoinVerdict::NotJudged;
		if (!room.readable || room.status != kRoomStatusFunctional)
			return JoinVerdict::Wait;
		const Member* me = FindMember(room, self);
		if (!me)
			return JoinVerdict::Wait;
		if (room.type != kRoomTypeRanked)
			return JoinVerdict::StaleWrongType;
		if (me->matchPlayer >= 2)
			return JoinVerdict::StaleNotInPair;
		return JoinVerdict::Healthy;
	}

	struct TaskDialogView
	{
		uint32_t activeDialog;    // task +0xAC
		uint32_t dialogRequest;   // task +0xB8
		uint32_t cancelAsked;     // task +0x36C: the RankAskMatchingCancel dialog is up
	};

	// Leaving a stale room through the game's own cancel (task 4 state 0x2E -> 0x30) is only
	// done from the popup, before any match (our entry has no 0x1000), with no dialog up.
	inline bool CanAutoLeave(uint32_t task, uint32_t taskState, const Member* me, const TaskDialogView& d)
	{
		return task == kTaskRankedMenu && taskState == kStateRankedMatched && me && !(me->flags & kFlagInMatch) &&
			!d.activeDialog && !d.dialogRequest && !d.cancelAsked;
	}

	// The "match found" popup after a ranked-list join has no time limit (task 4 state 0x2E): a
	// host who never presses OK, or a room that never starts, keeps the joiner there until they
	// cancel (2026-12-26: 123 s). The automatch popup leaves by itself after RankAutoCancel
	// (1800 frames, 30 s); this gives the list the same limit. It runs only for a popup reached
	// from our own join (0x2C -> 0x2E), never when someone joined our room, and stops the moment
	// the popup is left (match start = task 5, a leave, a cancel).
	struct PopupWatchdog
	{
		uint32_t lastState = 0;
		bool running = false;
		uint64_t sinceMs = 0;

		// true while the limit is passed (the caller leaves as soon as CanAutoLeave allows).
		bool Update(uint32_t task, uint32_t taskState, uint64_t nowMs, uint64_t limitMs)
		{
			const bool inPopup = task == kTaskRankedMenu && taskState == kStateRankedMatched;
			if (!inPopup)
			{
				running = false;
				lastState = task == kTaskRankedMenu ? taskState : 0;
				return false;
			}
			if (!running)
			{
				const bool fromOurJoin = lastState == kStateRankedJoin;
				lastState = taskState;
				if (!fromOurJoin)
					return false;
				running = true;
				sinceMs = nowMs;
			}
			return nowMs - sinceMs >= limitMs;
		}
	};

	// A 0x34 (join refused) is honoured from the owner of a lobby we are in, as before, and also
	// from the player we are joining while we wait for their answer: a host who has just left
	// their own Steam lobby is no longer its owner, and dropping their "not hosting" (reason 1)
	// left the join hanging for the full 30 s (2026-12-27 19:15).
	inline bool AcceptJoinReject(bool fromOwnerOfJoinedLobby, uint64_t sender, uint64_t joinTargetOwner, uint8_t joinState)
	{
		if (fromOwnerOfJoinedLobby)
			return true;
		return sender && sender == joinTargetOwner && joinState == kJoinStateWaitingAnswer;
	}
}
