#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// TestLink (2026-12-14): two or more copies of the game on ONE PC talking to each other as if
// they were online, for testing the mod's online features without a second player
// (docs/TestLink.md). Developer builds only (BBCF_DEV_TOOLS); a Release build never turns it on.
//
// Each copy runs from its own test instance folder (tools/testlink/make_instance.ps1) and is
// configured by its BBCF_IM\testlink.ini: who it is (a fake Steam ID and name), its seat (player
// 1/2 or spectator), whether it decides the stage and music, and the peers it talks to (their
// UDP ports on 127.0.0.1). A connection can be made worse on purpose: one-way latency, jitter,
// loss (a lost packet arrives a round trip late, as Steam's reliable channel would resend it)
// and a bandwidth cap.
//
// What it replaces:
//   - Steam P2P: SteamNetworkingWrapper sends packets for a test peer through TestLink, and
//     serves TestLink's packets from IsP2PPacketAvailable / ReadP2PPacket (any channel), with
//     the peer's fake Steam ID as the sender; GetP2PSessionState reports TestLink's queue.
//     So any feature using Steam P2P works between test instances unchanged.
//   - The room: a feature that asks "who is online with me, who is a player, who decides" asks
//     TestLink first when it is active (Players(), ThisSeat(), Decides()). Music sharing does.
// It does not make the game itself go online (no lobby, no real match between the copies).
namespace TestLink
{
	bool Active();
	// A test copy: BBCF_IM\testlink.ini exists (developer builds), whether or not its link is on.
	// With Enabled=0 the copy plays real online through Steam but still takes testlink_cmd.txt
	// commands (dev.menupress, ui.*), so it can be driven without focus, and still keeps away
	// from the PC-wide things a test copy must not take (bbcfim:// links, file types).
	bool TestCopy();

	struct Player
	{
		uint64_t id = 0;         // fake Steam ID
		std::string name;
		int seat = -1;           // 0 / 1 match player, -1 spectator
		int match = 1;           // which match it is in (copies in the same one play/watch it together); 0 = none, in the room
		bool host = false;       // the room's host (owns the listening party in the room)
	};
	const Player& Self();
	const std::vector<Player>& Peers();
	bool IsPeer(uint64_t id);
	int ThisSeat();
	bool Decides();
	bool AnyHost();          // some copy is marked Host (else the room's party is the decider's, as before)

	// Transport (what SteamNetworkingWrapper calls for test peers).
	bool Send(uint64_t to, const void* data, uint32_t size, int channel);
	bool Available(uint32_t* size, int channel);
	bool Read(void* dest, uint32_t capacity, uint32_t* size, uint64_t* from, int channel);
	int QueuedBytes(uint64_t to);

	// The test room (2026-12-24, RoomManager's "room.*" commands): the mod's room handshake runs
	// between the copies over channel 0, which the game itself would read. While RoomChannel is
	// on, channel 0 from test peers is kept from the game and read with ReadRoom instead.
	void SetRoomChannel(bool on);
	bool ReadRoom(void* dest, uint32_t capacity, uint32_t* size, uint64_t* from);
	// False while a "room.blackout" holds this copy's link down: what GetP2PSessionState reports
	// as m_bConnectionActive (and m_bConnecting set), as for a Steam session that is still connecting.
	bool SessionUp(uint64_t to);

	// Every frame (sends what is due, receives what arrived). Safe to call more than once a frame.
	void Pump();

	// Test commands: a script drives an instance by writing lines "<command> <arguments>" to its
	// BBCF_IM\testlink_cmd.txt; each frame the file is read, deleted and each line handed to the
	// feature that registered that command (game thread). Logged as "[TestLink] command: ...".
	void RegisterCommand(const std::string& name, std::function<void(const std::string& args)> handler);

	// The instance's name ("" outside a test), for naming per-instance things (the automation
	// shared memory: a tool driving two copies must tell them apart).
	std::string InstanceName();
}
