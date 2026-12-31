// Replays the lobby states logged by [LobbyTrace] through src/Network/StuckRoomRules.h and
// reports every decision the stuck-room fixes would have made: host repairs, joined-room
// verdicts, auto-leaves, popup timeouts and accepted join refusals.
//
//   python3 -I tools/stuckroom/extract_events.py <DEBUG logs...> > events.txt
//   g++ -std=c++17 -O1 -I src tools/stuckroom/replay_test.cpp -o replay_test && ./replay_test events.txt
//
// The logs only show state changes; a state holds until the next logged one, which is how the
// settle timers are evaluated between events.
#include "Network/StuckRoomRules.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace StuckRoom;

namespace
{
	struct Sim
	{
		std::string file;
		uint64_t self = 0;
		uint32_t task = 0, state = 0;
		uint8_t hostState = 0, joinState = 0;
		bool createBusy = false;
		uint64_t ownLobby = 0, currentLobby = 0, joinOwner = 0;
		int lastGameState = -1;
		uint32_t dialog = 0;
		RoomView room{};

		HostRepairTimer repairTimer;
		uint64_t repairedLobby = 0;
		HostFault repairedFault = HostFault::None;
		HostFault lastFault = HostFault::None;
		long faultLine = 0;

		bool pendingJoin = false;
		uint64_t pendingLobby = 0;
		long pendingLine = 0;
		JoinVerdict pendingStale = JoinVerdict::NotJudged;
		uint64_t staleAtMs = 0;

		PopupWatchdog popup;
		bool popupReported = false;
		long popupLine = 0;
		uint64_t popupStartMs = 0;
		bool popupTracked = false;
	};

	struct Totals
	{
		int files = 0, roomDumps = 0, hostingDumps = 0, joins = 0;
		int healthy = 0, staleNotInPair = 0, staleWrongType = 0, joinsNotJudged = 0;
		int repairs = 0, autoLeaves = 0, popupTimeouts = 0, rejectsAccepted = 0, rejectsAsBefore = 0;
		int popupsTracked = 0, popupsToMatch = 0;
		uint64_t longestHealthyPopupMs = 0;
		std::map<std::string, int> repairsByFault;
	} g_totals;

	bool OnMenus(const Sim& s)
	{
		if (s.task == kTaskRankedMenu)
			return true;   // the ranked screens are all in the main menu scene
		return s.lastGameState == 27;
	}

	HostView View(const Sim& s)
	{
		HostView h{};
		h.hostState = s.hostState;
		h.joinState = s.joinState;
		h.createBusy = s.createBusy;
		h.ownLobby = s.ownLobby;
		h.currentLobby = s.currentLobby;
		h.task = s.task;
		h.taskState = s.state;
		h.onMenus = OnMenus(s);
		return h;
	}

	const char* VerdictName(JoinVerdict v)
	{
		switch (v)
		{
		case JoinVerdict::NotJudged: return "not judged";
		case JoinVerdict::Wait: return "wait";
		case JoinVerdict::Healthy: return "healthy";
		case JoinVerdict::StaleNotInPair: return "STALE (not in pair)";
		case JoinVerdict::StaleWrongType: return "STALE (wrong room type)";
		}
		return "?";
	}

	std::string Clock(uint64_t ms)
	{
		const uint64_t s = (ms / 1000) % 86400;
		char b[32];
		snprintf(b, sizeof(b), "%02llu:%02llu:%02llu.%03llu", (unsigned long long)(s / 3600) % 24,
			(unsigned long long)(s / 60) % 60, (unsigned long long)s % 60, (unsigned long long)ms % 1000);
		return b;
	}

	// Everything that only depends on time passing: settle timers and the popup limit.
	void Advance(Sim& s, uint64_t now, long line)
	{
		// Host repair (the caller also requires OnMenus for the orphan rule at fire time).
		const HostFault fault = ClassifyHostRoom(View(s), s.room, s.self);
		// The logs come from builds without the repair, so the state after a repair is what the
		// game did instead; each new fault on the same lobby is still reported once.
		const bool alreadyRepaired = s.repairedLobby && s.repairedLobby == s.ownLobby && s.repairedFault == fault;
		if (!alreadyRepaired && s.repairTimer.Update(fault, s.ownLobby, now, 500))
		{
			if (fault != HostFault::OrphanWhileJoined || OnMenus(s))
			{
				printf("  REPAIR %s line %ld (fault since line %ld, %.1f s): %s | task %u state 0x%X host %u join %u own %llu current %llu room type 0x%02X status %u count %u cap %u\n",
					Clock(s.repairTimer.sinceMs + 500).c_str(), line, s.faultLine, (now - s.repairTimer.sinceMs) / 1000.0,
					HostFaultName(fault), s.task, s.state, s.hostState, s.joinState,
					(unsigned long long)s.ownLobby, (unsigned long long)s.currentLobby, s.room.type, s.room.status, s.room.count, s.room.capacity);
				++g_totals.repairs;
				++g_totals.repairsByFault[HostFaultName(fault)];
				s.repairedLobby = s.ownLobby;
				s.repairedFault = fault;
			}
		}
		if (fault != s.lastFault)
		{
			s.lastFault = fault;
			s.faultLine = line;
		}

		// Popup limit after our own join.
		if (s.popup.Update(s.task, s.state, now, 30000) && !s.popupReported)
		{
			const Member* me = FindMember(s.room, s.self);
			TaskDialogView d{ s.dialog, 0, 0 };
			printf("  POPUP-TIMEOUT %s line %ld (popup since line %ld): %s\n", Clock(s.popup.sinceMs + 30000).c_str(), line, s.popupLine,
				CanAutoLeave(s.task, s.state, me, d) ? "leaves through the game's cancel" : "waits (dialog up or no entry)");
			s.popupReported = true;
			++g_totals.popupTimeouts;
		}
	}

	void ApplyStale(Sim& s, uint64_t now, long line)
	{
		if (s.pendingStale == JoinVerdict::NotJudged)
			return;
		const Member* me = FindMember(s.room, s.self);
		TaskDialogView d{ s.dialog, 0, 0 };
		if (CanAutoLeave(s.task, s.state, me, d))
		{
			printf("  AUTO-LEAVE %s line %ld (%.1f s after the verdict)\n", Clock(now).c_str(), line, (now - s.staleAtMs) / 1000.0);
			++g_totals.autoLeaves;
			s.pendingStale = JoinVerdict::NotJudged;
		}
		else if (now - s.staleAtMs > 10000 || s.task != kTaskRankedMenu || (me && (me->flags & kFlagInMatch)))
		{
			printf("  auto-leave given up line %ld (task %u state 0x%X)\n", line, s.task, s.state);
			s.pendingStale = JoinVerdict::NotJudged;
		}
	}

	void ReadRoom(Sim& s, std::istringstream& in)
	{
		int type = 0, n = 0;
		unsigned status = 0, count = 0, cap = 0;
		in >> type >> status >> count >> cap >> n;
		RoomView r{};
		r.readable = type >= 0;
		r.type = static_cast<uint8_t>(type < 0 ? 0 : type);
		r.status = status;
		r.count = static_cast<uint8_t>(count);
		r.capacity = static_cast<uint8_t>(cap);
		for (int i = 0; i < n; ++i)
		{
			int slot = 0;
			unsigned long long id = 0;
			unsigned flags = 0, match = 0;
			in >> slot >> id >> flags >> match;
			if (slot >= 0 && slot < 8)
				r.members[slot] = Member{ id, flags, static_cast<uint8_t>(match) };
		}
		s.room = r;
	}

	// Hand-written cases for states the log corpus does not hold (each from a documented report).
	int SelfTest()
	{
		int failed = 0;
		auto check = [&](const char* name, bool ok) {
			printf("  %-72s %s\n", name, ok ? "ok" : "FAILED");
			failed += ok ? 0 : 1;
		};
		const uint64_t me = 76561198103782817ull, host = 76561198291614307ull, other = 76561199084442269ull, spec = 76561198042020675ull;
		auto room = [](uint8_t type, uint8_t cap, std::initializer_list<Member> ms) {
			RoomView r{};
			r.readable = true;
			r.type = type;
			r.status = kRoomStatusFunctional;
			r.capacity = cap;
			int i = 0;
			for (const Member& m : ms)
				r.members[i++] = m;
			r.count = static_cast<uint8_t>(i);
			return r;
		};
		printf("== self test\n");
		// Joiner verdicts.
		check("healthy ranked join: we are matchPlayer 1", ClassifyJoinedRoom(room(0x10, 2, { { host, 0x10000, 0 }, { me, 0x20000, 1 } }), me, 4) == JoinVerdict::Healthy);
		check("2026-09-26 stale: we are appended at matchPlayer 4", ClassifyJoinedRoom(room(0x10, 8, { { other, 0x10002, 0 }, { spec, 0x20003, 1 }, { host, 0x20000, 2 }, { me, 0x20000, 4 } }), me, 4) == JoinVerdict::StaleNotInPair);
		check("2026-12-28 Torterror: FFA room 0x21 after a ranked join", ClassifyJoinedRoom(room(0x21, 8, { { spec, 0x1190F, 0 }, { host, 0x20B02, 4 }, { me, 0x20000, 5 } }), me, 4) == JoinVerdict::StaleWrongType);
		check("stale player room 0x11 where we land in the pair", ClassifyJoinedRoom(room(0x11, 2, { { host, 0x10000, 0 }, { me, 0x20000, 1 } }), me, 4) == JoinVerdict::StaleWrongType);
		check("2026-09-30 Karren: player room spectator at matchPlayer 3 (task 7)", ClassifyJoinedRoom(room(0x11, 8, { { host, 0x10002, 0 }, { other, 0x20003, 1 }, { spec, 0x20000, 2 }, { me, 0x60000, 3 } }), me, 7) == JoinVerdict::NotJudged);
		check("player room joined from the room list (task 6)", ClassifyJoinedRoom(room(0x11, 8, { { host, 0x10000, 0 }, { me, 0x20000, 1 } }), me, 6) == JoinVerdict::NotJudged);
		check("room not functional yet (status 1)", [&] { RoomView r = room(0x10, 2, { { host, 0x10000, 0 }, { me, 0x20000, 1 } }); r.status = 1; return ClassifyJoinedRoom(r, me, 4) == JoinVerdict::Wait; }());
		check("our entry not in the table yet", ClassifyJoinedRoom(room(0x10, 2, { { host, 0x10000, 0 } }), me, 4) == JoinVerdict::Wait);

		// Host faults.
		HostView h{};
		h.hostState = 3; h.joinState = 0; h.createBusy = false; h.ownLobby = 111; h.currentLobby = 111; h.task = 4; h.taskState = 0x27; h.onMenus = true;
		const RoomView alone = room(0x10, 2, { { me, 0x10000, 0 } });
		const RoomView withGuest = room(0x10, 2, { { me, 0x10002, 0 }, { other, 0x20003, 1 } });
		check("healthy: hosting alone on the list", ClassifyHostRoom(h, alone, me) == HostFault::None);
		check("healthy: a guest joined us (popup 0x2E)", [&] { HostView x = h; x.taskState = 0x2E; return ClassifyHostRoom(x, withGuest, me) == HostFault::None; }());
		check("healthy: hosting, in the ranked match (task 5, in match)", [&] { HostView x = h; x.task = 5; x.taskState = 0x39; x.onMenus = false; return ClassifyHostRoom(x, room(0x10, 2, { { me, 0x1100E, 0 }, { other, 0x2100B, 1 } }), me) == HostFault::None; }());
		check("healthy: creating (CreateObj busy, table empty)", [&] { HostView x = h; x.createBusy = true; return ClassifyHostRoom(x, RoomView{ true, 0, 1, 0, 0, {} }, me) == HostFault::None; }());
		check("healthy: closing our lobby to join (host state 4)", [&] { HostView x = h; x.hostState = 4; x.taskState = 0x2B; return ClassifyHostRoom(x, RoomView{ true, 0, 0, 0, 0, {} }, me) == HostFault::None; }());
		check("healthy: hosting a player room (task 7)", [&] { HostView x = h; x.task = 7; return ClassifyHostRoom(x, room(0x11, 8, { { me, 0x10000, 0 } }), me) == HostFault::None; }());
		check("not judged: ranked menu but a join is running (join state 2)", [&] { HostView x = h; x.joinState = 2; return ClassifyHostRoom(x, RoomView{ true, 0, 1, 0, 0, {} }, me) == HostFault::None; }());
		check("not judged: not on the menus", [&] { HostView x = h; x.onMenus = false; return ClassifyHostRoom(x, RoomView{ true, 0, 0, 0, 0, {} }, me) == HostFault::None; }());
		check("not judged: own steam id unknown", ClassifyHostRoom(h, RoomView{ true, 0, 0, 0, 0, {} }, 0) == HostFault::None);
		check("stuck: 2026-12-25 orphan, joined another lobby", [&] { HostView x = h; x.joinState = 7; x.currentLobby = 222; x.taskState = 0x2E; return ClassifyHostRoom(x, room(0x10, 2, { { host, 0x10002, 0 }, { me, 0x20003, 1 } }), me) == HostFault::OrphanWhileJoined; }());
		check("stuck: 2026-12-25 after the guest role, table reset (cap 0)", [&] { HostView x = h; x.currentLobby = 0; x.taskState = 0x1E; return ClassifyHostRoom(x, RoomView{ true, 0, 0, 0, 0, {} }, me) == HostFault::RoomReset; }());
		check("stuck: 2026-10-09 msg-2 snapshot, we are a plain member", ClassifyHostRoom(h, room(0x10, 2, { { host, 0x10000, 0 }, { me, 0x20000, 1 } }), me) == HostFault::HostBitLost);
		check("stuck: table holds a room without us", ClassifyHostRoom(h, room(0x10, 2, { { host, 0x10000, 0 }, { other, 0x20000, 1 } }), me) == HostFault::OwnEntryMissing);
		check("stuck: our own entry but a player-room type on the ranked menu", ClassifyHostRoom(h, room(0x11, 2, { { me, 0x10000, 0 } }), me) == HostFault::NotRanked);

		// Settle timer.
		HostRepairTimer t;
		check("timer: first sighting does not fire", !t.Update(HostFault::RoomReset, 111, 1000, 500));
		check("timer: 499 ms later does not fire", !t.Update(HostFault::RoomReset, 111, 1499, 500));
		check("timer: 500 ms later fires", t.Update(HostFault::RoomReset, 111, 1500, 500));
		check("timer: a healthy frame in between restarts it", [&] { HostRepairTimer x; x.Update(HostFault::RoomReset, 111, 0, 500); x.Update(HostFault::None, 111, 300, 500); return !x.Update(HostFault::RoomReset, 111, 600, 500) && x.Update(HostFault::RoomReset, 111, 1100, 500); }());
		check("timer: another lobby restarts it", [&] { HostRepairTimer x; x.Update(HostFault::RoomReset, 111, 0, 500); return !x.Update(HostFault::RoomReset, 333, 600, 500); }());

		// Auto-leave guard.
		const Member inRoom{ me, 0x2000B, 1 }, inMatch{ me, 0x2100B, 1 };
		check("auto-leave: popup, no dialog, before the match", CanAutoLeave(4, 0x2E, &inRoom, TaskDialogView{ 0, 0, 0 }));
		check("auto-leave: not once the match started (0x1000)", !CanAutoLeave(4, 0x2E, &inMatch, TaskDialogView{ 0, 0, 0 }));
		check("auto-leave: not while joining (0x2C)", !CanAutoLeave(4, 0x2C, &inRoom, TaskDialogView{ 0, 0, 0 }));
		check("auto-leave: not with the cancel dialog up", !CanAutoLeave(4, 0x2E, &inRoom, TaskDialogView{ 0x3A, 0, 1 }));
		check("auto-leave: not in the ranked match task", !CanAutoLeave(5, 0x2E, &inRoom, TaskDialogView{ 0, 0, 0 }));
		check("auto-leave: not without our entry", !CanAutoLeave(4, 0x2E, nullptr, TaskDialogView{ 0, 0, 0 }));

		// Popup watchdog.
		{
			PopupWatchdog w;
			w.Update(4, 0x27, 0, 30000);
			w.Update(4, 0x2C, 100, 30000);
			bool early = w.Update(4, 0x2E, 400, 30000) || w.Update(4, 0x2E, 30399, 30000);
			check("popup: our join, 29.9 s in the popup: not yet", !early);
			check("popup: our join, 30 s in the popup: leave", w.Update(4, 0x2E, 30400, 30000));
			check("popup: match started (task 5): stops", !w.Update(5, 0, 30500, 30000));
			PopupWatchdog hostSide;
			hostSide.Update(4, 0x27, 0, 30000);
			check("popup: someone joined OUR room (0x27 -> 0x2E): never", !hostSide.Update(4, 0x2E, 100, 30000) && !hostSide.Update(4, 0x2E, 60000, 30000));
			PopupWatchdog again;
			again.Update(4, 0x2C, 0, 30000);
			again.Update(4, 0x2E, 10, 30000);
			again.Update(4, 0x30, 20000, 30000);
			again.Update(4, 0x1E, 20100, 30000);
			check("popup: a cancel resets it", !again.Update(4, 0x2E, 60000, 30000));
		}

		// Join refusals.
		check("0x34 from the owner of the lobby we are in: as before", AcceptJoinReject(true, host, 0, 7));
		check("0x34 from the player we are joining, join state 2: accepted", AcceptJoinReject(false, host, host, 2));
		check("0x34 from the player we are joining, joined (state 7): dropped", !AcceptJoinReject(false, host, host, 7));
		check("0x34 from the player we are joining, idle (state 0): dropped", !AcceptJoinReject(false, host, host, 0));
		check("0x34 from a stranger while joining: dropped", !AcceptJoinReject(false, other, host, 2));
		check("0x34 with no join owner known: dropped", !AcceptJoinReject(false, host, 0, 2));
		printf("self test: %d failed\n\n", failed);
		return failed;
	}
}

int main(int argc, char** argv)
{
	const int selfTestFailures = SelfTest();
	if (argc < 2)
		return selfTestFailures ? 1 : 0;
	std::ifstream f(argv[1]);
	std::string raw;
	Sim s;
	bool haveFile = false;
	while (std::getline(f, raw))
	{
		if (raw.rfind("FILE ", 0) == 0)
		{
			if (haveFile)
				printf("\n");
			s = Sim();
			s.file = raw.substr(5);
			haveFile = true;
			++g_totals.files;
			printf("== %s\n", s.file.c_str());
			continue;
		}
		std::istringstream in(raw);
		unsigned long long t = 0;
		long line = 0;
		std::string kind;
		in >> t >> line >> kind;
		Advance(s, t, line);
		ApplyStale(s, t, line);

		if (kind == "ME")
		{
			unsigned long long id;
			in >> id;
			s.self = id;
		}
		else if (kind == "T")
		{
			in >> s.task >> s.state;
			if (s.task == kTaskRankedMenu && s.state == kStateRankedMatched && s.popup.lastState == kStateRankedJoin)
			{
				s.popupLine = line;
				s.popupStartMs = t;
				s.popupTracked = true;
				s.popupReported = false;
				++g_totals.popupsTracked;
			}
			else if (s.popupTracked && !(s.task == kTaskRankedMenu && s.state == kStateRankedMatched))
			{
				const uint64_t lasted = t - s.popupStartMs;
				if (s.task == kTaskRankedMatch)
				{
					++g_totals.popupsToMatch;
					if (lasted > g_totals.longestHealthyPopupMs)
						g_totals.longestHealthyPopupMs = lasted;
					if (lasted >= 30000)
						printf("  !!! popup lasted %.1f s and the match STARTED (line %ld)\n", lasted / 1000.0, line);
				}
				s.popupTracked = false;
			}
		}
		else if (kind == "S")
		{
			unsigned host, join, inSession;
			in >> host >> join >> inSession;
			s.hostState = static_cast<uint8_t>(host);
			s.joinState = static_cast<uint8_t>(join);
		}
		else if (kind == "R")
		{
			ReadRoom(s, in);
			++g_totals.roomDumps;
			if (s.hostState == kHostStateHosting)
				++g_totals.hostingDumps;
			if (s.pendingJoin)
			{
				const JoinVerdict v = ClassifyJoinedRoom(s.room, s.self, s.task);
				if (v != JoinVerdict::Wait)
				{
					const Member* me = FindMember(s.room, s.self);
					printf("  join line %ld lobby %llu -> %s (room type 0x%02X count %u, our matchPlayer %d) line %ld\n", s.pendingLine,
						(unsigned long long)s.pendingLobby, VerdictName(v), s.room.type, s.room.count, me ? me->matchPlayer : -1, line);
					s.pendingJoin = false;
					switch (v)
					{
					case JoinVerdict::Healthy: ++g_totals.healthy; break;
					case JoinVerdict::StaleNotInPair: ++g_totals.staleNotInPair; break;
					case JoinVerdict::StaleWrongType: ++g_totals.staleWrongType; break;
					default: ++g_totals.joinsNotJudged; break;
					}
					if (v == JoinVerdict::StaleNotInPair || v == JoinVerdict::StaleWrongType)
					{
						s.pendingStale = v;
						s.staleAtMs = t;
					}
				}
			}
		}
		else if (kind == "CC")
		{
			s.createBusy = true;
		}
		else if (kind == "CR")
		{
			unsigned long long id;
			in >> id;
			s.createBusy = false;
			if (id)
			{
				s.ownLobby = id;
				s.currentLobby = id;
			}
		}
		else if (kind == "JC")
		{
			unsigned long long lobby, owner;
			in >> lobby >> owner;
			s.joinOwner = owner;
		}
		else if (kind == "JR")
		{
			unsigned long long id;
			in >> id;
			if (id)
				s.currentLobby = id;
		}
		else if (kind == "L")
		{
			unsigned long long id;
			in >> id;
			if (s.currentLobby == id)
				s.currentLobby = 0;
			if (s.ownLobby == id)
				s.ownLobby = 0;
		}
		else if (kind == "JA")
		{
			unsigned long long lobby, owner;
			in >> lobby >> owner;
			s.pendingJoin = true;
			s.pendingLobby = lobby;
			s.pendingLine = line;
			++g_totals.joins;
		}
		else if (kind == "M34")
		{
			unsigned long long from;
			int inLobby, reason;
			in >> from >> inLobby >> reason;
			const bool accept = AcceptJoinReject(inLobby != 0, from, s.joinOwner, s.joinState);
			if (inLobby)
				++g_totals.rejectsAsBefore;
			else if (accept)
			{
				printf("  0x34 reason %d from the joined owner %llu ACCEPTED at line %ld (join state %u) - was dropped before\n", reason, from, line, s.joinState);
				++g_totals.rejectsAccepted;
			}
			else
				printf("  0x34 reason %d from %llu still dropped at line %ld (join state %u, join owner %llu)\n", reason, from, line, s.joinState, (unsigned long long)s.joinOwner);
		}
		else if (kind == "D")
		{
			in >> s.dialog;
		}
		else if (kind == "G")
		{
			in >> s.lastGameState;
		}
		else if (kind == "INFO")
		{
			std::string rest;
			std::getline(in, rest);
			printf("  (log%s, line %ld)\n", rest.c_str(), line);
		}
	}

	printf("\n== totals over %d logs\n", g_totals.files);
	printf("room dumps %d (while hosting %d)\n", g_totals.roomDumps, g_totals.hostingDumps);
	printf("ranked-list joins %d: healthy %d, stale not-in-pair %d, stale wrong-type %d, other %d\n", g_totals.joins, g_totals.healthy,
		g_totals.staleNotInPair, g_totals.staleWrongType, g_totals.joinsNotJudged);
	printf("auto-leaves %d\n", g_totals.autoLeaves);
	printf("host repairs %d\n", g_totals.repairs);
	for (const auto& kv : g_totals.repairsByFault)
		printf("  %s: %d\n", kv.first.c_str(), kv.second);
	printf("popups after our join %d, %d reached the match (longest %.1f s), popup timeouts %d\n", g_totals.popupsTracked,
		g_totals.popupsToMatch, g_totals.longestHealthyPopupMs / 1000.0, g_totals.popupTimeouts);
	printf("0x34 from the lobby owner %d (as before), newly accepted from the joined owner %d\n", g_totals.rejectsAsBefore, g_totals.rejectsAccepted);
	return selfTestFailures ? 1 : 0;
}
