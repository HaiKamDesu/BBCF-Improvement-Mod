#pragma once
#include "NetworkManager.h"

#include "Game/Room/Room.h"
#include "Core/utils.h"
#include <isteamfriends.h>
#include <string>
#include <vector>

#define MAX_PLAYERS_IN_ROOM 8

struct IMPlayer
{
	int roomMemberIndex;
	CSteamID steamID;
	std::string steamName;
	int matchPlayerIndex;
	// From the ModVersionInfo in their acknowledge (8.9.2+). Empty/0 for an older build,
	// which sends an empty acknowledge.
	std::string modVersion;
	uint16_t modCaps = 0;     // kModCap_* (8.9.2+ meanings only, kModCap_LegacyMask)
	uint32_t features = 0;    // ModFeature_*: the feature tags their acknowledge listed (9.0+)
	bool versionKnown = false;

	IMPlayer() : roomMemberIndex(-1), matchPlayerIndex(-1)
	{
	}

	IMPlayer(int roomMemberIndex, uint64_t steamID, const char* steamName)
		: roomMemberIndex(roomMemberIndex), steamID(steamID),
		steamName(steamName), matchPlayerIndex(-1)
	{
	}

	IMPlayer(IMPlayer other, int matchPlayerIndex)
		: roomMemberIndex(other.roomMemberIndex), steamID(other.steamID),
		steamName(other.steamName), matchPlayerIndex(matchPlayerIndex),
		modVersion(other.modVersion), modCaps(other.modCaps), features(other.features), versionKnown(other.versionKnown)
	{
	}
};

class RoomManager
{
public:
	RoomManager(NetworkManager* pNetworkManager, ISteamFriends* pSteamFriends, CSteamID steamID);
	~RoomManager();

	void SendAcknowledge(Packet* packet);
	void AcceptAcknowledge(Packet* packet);
	// Any other mod message from a room member we have no handshake with proves they run the mod:
	// take them as one and ask for their acknowledge (their handshake reply was lost on the way).
	void OnModPacketFromUnknown(Packet* packet);
	void JoinRoom(Room* pRoom);
	// Every frame: members in our room table who have not answered as mod users get an announce of
	// their own, so discovery no longer rests on one message per join (dedlad, 2026-11-21).
	void OnUpdate();
	// Match init: an opponent we still know nothing about is announced to right away.
	void ReannounceToUnknownOpponents();
	bool IsRoomFunctional() const;
	void SendPacketToSameMatchIMPlayers(Packet* packet);
	void SendPacketToSameMatchIMPlayersNonSpectator(Packet* packet);
	// To the other mod users in this match (spectators too) whose acknowledge listed `feature`.
	void SendPacketToSameMatchIMPlayersWithFeature(Packet* packet, uint32_t feature);
	// This build's acknowledge: the 8.9.2+ caps and the 9.0+ feature tags it advertises.
	static uint16_t ThisBuildModCaps();
	static uint32_t ThisBuildFeatures();
	bool IsPacketFromSameRoom(Packet* packet) const;
	bool IsPacketFromSameMatchNonSpectator(Packet* packet) const;
	bool IsThisPlayerSpectator() const;
	bool IsThisPlayerInMatch() const;
	void SetFFAThisPlayerIndex(int* pFFAThisPlayerIndex);
	uint16_t GetThisPlayerMatchPlayerIndex() const;
	uint16_t GetPlayerMatchPlayerIndexByRoomMemberIndex(uint16_t index) const;
	const std::string GetRoomTypeName() const;
	// Reads the current room's type. Returns false (leaving *outType untouched) when
	// there is no readable room struct, so callers can't mistake "no room" for a type.
	bool TryGetRoomType(RoomType* outType) const;
	std::vector<IMPlayer> GetIMPlayersInCurrentMatch() const;
	std::vector<IMPlayer> GetIMPlayersInCurrentRoom() const;
	// The mod-user record for this Steam ID in the current room, or false (no mod, or not
	// acknowledged yet). Copies into *out so callers never hold a pointer into m_imPlayers.
	bool FindIMPlayer(uint64_t steamId, IMPlayer* out) const;
	std::vector<const RoomMemberEntry*> GetOtherRoomMemberEntriesInCurrentMatch() const;
	// Public since 2026-09-26: the ranked stale-room check reads slots directly.
	const RoomMemberEntry* GetThisPlayerRoomMemberEntry() const;
	const RoomMemberEntry* GetRoomMemberEntryByIndex(uint16_t index) const;
	// Seated = playing (seatFlags bit1); side = bit0. The game's own rule, see RoomMemberEntry.
	static bool IsSeatedEntry(const RoomMemberEntry* entry);
	// 0 = P1, 1 = P2, above 1 = spectator.
	uint16_t GetEntryMatchPlayerIndex(const RoomMemberEntry* entry) const;

	std::vector<IMPlayer> GetIMPlayersInCurrentMatchNonSpec() const;
	static RoomSettingsStatic* GetRoomSettingsStaticBaseAdress();
	bool ChangeRematchAmnt(signed int new_amnt);

private:
	// The features this side last advertised: every acknowledge sends these and this side's own
	// entry holds them. Set at JoinRoom; a setting change is picked up by SyncOwnFeatures, only
	// outside the versus screen and the match, and re-sent to every mod user in the room.
	uint32_t m_joinFeatures = 0;
	// A peer's ModFeature_BurstDesyncFix that changed by a re-acknowledge while this side was in
	// a match: held here per room slot until the match ends, so both sides hash one way for the
	// whole match. -1 = nothing pending.
	struct PendingFeature
	{
		uint64_t steamId = 0;
		int burstDesyncFix = -1;
	};
	PendingFeature m_pendingFeature[MAX_PLAYERS_IN_ROOM];
	void SyncOwnFeatures();
	void ApplyPendingFeatures();
	// Developer builds: TestLink's test room ("room.*" commands, docs/TestLink.md). A room table
	// made from the copies in testlink.ini, so the handshake runs between them for real.
	void TestRoomTick();
	void SendAnnounce();
	void SendAnnounceTo(uint64_t steamId, int memberIndex, const char* why, bool matchStart = false);
	// Per room-table slot: whom it holds, how many extra announces they got, when the next may go.
	struct Discovery
	{
		uint64_t steamId = 0;
		int sent = 0;
		unsigned long long nextMs = 0;
		int matchSent = 0;            // announces at match start once the quick ones were used up
		bool waitLogged = false;      // "session still connecting" said once
		// We answered their announce asking for their acknowledge back; until it comes the
		// question is asked again (they are a mod user, so this never reaches a vanilla game).
		bool ackWanted = false;
		int ackSent = 0;
		unsigned long long ackNextMs = 0;
	};
	Discovery m_discovery[MAX_PLAYERS_IN_ROOM];
	Discovery* DiscoveryFor(int memberIndex, uint64_t steamId);
	void WantAcknowledgeFrom(uint64_t steamId);
	void OnIMPlayerAdded(uint64_t steamId, bool wasKnown);
	void SendAcknowledgeTo(const CSteamID& to, bool replyWanted);
	static void ApplyModVersionInfo(const Packet* packet, IMPlayer* player);
	void AddIMPlayerToRoom(const IMPlayer& player);
	void RemoveIMPlayerFromRoom(uint16_t index);
	bool IsPacketFromSameMatch(Packet* packet) const;
	bool IsPacketFromSpectator(Packet* packet) const;;
	uint16_t GetThisPlayerRoomMemberIndex() const;
	bool IsPlayerInRoom(const IMPlayer& player) const;
	bool IsThisPlayer(const uint64_t otherSteamID) const;

	const char* GetPlayerSteamName(uint64_t steamID) const;

	std::vector<IMPlayer> m_imPlayers;
	CSteamID m_thisPlayerSteamID;

	// Free-for-All fix
	int* m_pFFAThisPlayerIndex;

	// Interfaces
	NetworkManager* m_pNetworkManager;
	ISteamFriends* m_pSteamFriends;
	Room* m_pRoom;
	RoomSettingsStatic* m_pRoomSettings;

	// For debug purposes
	friend class DebugWindow;
};
