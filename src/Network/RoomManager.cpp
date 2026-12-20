#include "RoomManager.h"

#include "Core/Settings.h"
#include "Core/info.h"
#include "Core/interfaces.h"
#include "Network/OnlinePaletteManager.h"
#include "Core/logger.h"
#include "Game/gamestates.h"

#include <cstddef>



RoomManager::RoomManager(NetworkManager* pNetworkManager, ISteamFriends* pSteamFriends, CSteamID steamID)
	: m_pNetworkManager(pNetworkManager), m_pSteamFriends(pSteamFriends),
	m_thisPlayerSteamID(steamID), m_pFFAThisPlayerIndex(nullptr), m_pRoom(nullptr), m_pRoomSettings(GetRoomSettingsStaticBaseAdress())
{
	m_imPlayers.resize(8);
}

RoomManager::~RoomManager() {}

void RoomManager::SendAnnounce()
{
	LOG(2, "RoomManager::SendAnnounce\n");

	Packet packet = Packet(NULL, NULL, PacketType_IMID_Announce, GetThisPlayerRoomMemberIndex());

	// Send to every other player in the room
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(i);

		if (pRoomMemberEntry && !IsThisPlayer(pRoomMemberEntry->steamId))
		{
			m_pNetworkManager->SendPacket(&CSteamID(pRoomMemberEntry->steamId), &packet);
		}
	}
}

// Extra announces per member per room, on top of the one every join sends. Vanilla clients get
// these too (the announce is the only mod packet they ever see, see SendAnnounce), so it stays small.
static constexpr int kMaxExtraAnnounces = 3;
static constexpr unsigned long long kFirstAnnounceDelayMs = 1500;   // their own announce / ack goes first

void RoomManager::SendAnnounceTo(uint64_t steamId, int memberIndex, const char* why)
{
	Discovery& d = m_discovery[memberIndex];
	++d.sent;
	d.nextMs = GetTickCount64() + (2000ull << d.sent);   // 4 s, 8 s, 16 s after this one
	LOG(1, "[RoomDiscovery] announce to %s (%llu, member %d): %s (extra announce %d of %d)\n",
		GetPlayerSteamName(steamId), (unsigned long long)steamId, memberIndex, why, d.sent, kMaxExtraAnnounces);
	Packet packet = Packet(NULL, NULL, PacketType_IMID_Announce, GetThisPlayerRoomMemberIndex());
	CSteamID dest(steamId);
	m_pNetworkManager->SendPacket(&dest, &packet);
}

namespace
{
	// The checksum the burst fix changes is taken every frame of the match, and the versus
	// screen is where both sides get ready to start it. Features never change in either.
	bool InVersusOrMatch()
	{
		const int state = g_gameVals.pGameState ? *g_gameVals.pGameState : -1;
		return state == GameState_VersusScreen || state == GameState_InMatch;
	}

	bool InMatchState()
	{
		return g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch;
	}
}

// FixBurstDesync changed: advertise it again, between matches only.
//
// Both sides decide from the same two inputs (DesyncChecksumFix::BothSidesHaveFix): this side's
// own entry and the peer's last acknowledge. So the change goes into both at once here and out to
// every mod user in a re-acknowledge, and the peer updates our entry when it arrives.
// Timing, so both read the same value for a whole match:
// - Never in the versus screen or the match (deferred until it ends). A re-ack sent before the
//   versus screen reaches the peer long before its match starts: the versus screen alone takes
//   seconds, a packet tens of milliseconds.
// - The peer holds a change that arrives while it is still in a match (we left the previous one
//   a little earlier) until its match ends (AcceptAcknowledge / ApplyPendingFeatures).
// - No ReplyWanted: the peer's features did not change, so no answer is needed and nothing loops.
void RoomManager::SyncOwnFeatures()
{
	const uint32_t now = ThisBuildFeatures();
	if (now == m_joinFeatures || InVersusOrMatch())
		return;
	LOG(1, "[ModVersion] features 0x%X -> 0x%X (setting changed); re-sending the acknowledge\n",
		(unsigned)m_joinFeatures, (unsigned)now);
	m_joinFeatures = now;
	for (IMPlayer& p : m_imPlayers)
	{
		if (p.roomMemberIndex == -1)
			continue;
		if (IsThisPlayer(p.steamID.ConvertToUint64()))
		{
			p.features = m_joinFeatures;
			continue;
		}
		if (p.versionKnown && IsPlayerInRoom(p))
		{
			LOG(1, "[ModVersion] re-acknowledge to %s\n", p.steamName.c_str());
			SendAcknowledgeTo(p.steamID, false);
		}
	}
}

void RoomManager::ApplyPendingFeatures()
{
	if (InMatchState())
		return;
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM && i < (int)m_imPlayers.size(); i++)
	{
		PendingFeature& pending = m_pendingFeature[i];
		if (pending.burstDesyncFix < 0)
			continue;
		IMPlayer& p = m_imPlayers[i];
		if (p.roomMemberIndex != -1 && p.steamID.ConvertToUint64() == pending.steamId)
		{
			p.features = pending.burstDesyncFix ? (p.features | ModFeature_BurstDesyncFix)
				: (p.features & ~ModFeature_BurstDesyncFix);
			LOG(1, "[ModVersion] %s: burst desync fix now %s (held until the match ended)\n",
				p.steamName.c_str(), pending.burstDesyncFix ? "on" : "off");
		}
		pending = PendingFeature();
	}
}

void RoomManager::OnUpdate()
{
	if (!IsRoomFunctional())
		return;
	ApplyPendingFeatures();
	SyncOwnFeatures();
	const unsigned long long now = GetTickCount64();
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		Discovery& d = m_discovery[i];
		const RoomMemberEntry* entry = GetRoomMemberEntryByIndex(i);
		if (!entry || entry->steamId == 0 || IsThisPlayer(entry->steamId))
		{
			d = Discovery();
			continue;
		}
		if (d.steamId != entry->steamId)
		{
			// someone new in this slot of our table: give the normal handshake a moment first
			d = Discovery();
			d.steamId = entry->steamId;
			d.nextMs = now + kFirstAnnounceDelayMs;
			continue;
		}
		if (d.sent >= kMaxExtraAnnounces || now < d.nextMs || FindIMPlayer(entry->steamId, nullptr))
			continue;
		SendAnnounceTo(entry->steamId, i, d.sent == 0
			? "in our room table with no mod reply yet (their announce may have come before we listed them)"
			: "still no mod reply");
	}
}

void RoomManager::ReannounceToUnknownOpponents()
{
	if (!IsRoomFunctional() || IsThisPlayerSpectator())
		return;
	for (const RoomMemberEntry* entry : GetOtherRoomMemberEntriesInCurrentMatch())
	{
		if (!entry || FindIMPlayer(entry->steamId, nullptr))
			continue;
		for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
		{
			if (GetRoomMemberEntryByIndex(i) != entry)
				continue;
			Discovery& d = m_discovery[i];
			if (d.steamId != entry->steamId)
			{
				d = Discovery();
				d.steamId = entry->steamId;
			}
			if (d.sent < kMaxExtraAnnounces)
				SendAnnounceTo(entry->steamId, i, "match starting and this opponent is not known as a mod user yet");
		}
	}
}

void RoomManager::OnIMPlayerAdded(uint64_t steamId, bool wasKnown)
{
	if (wasKnown || IsThisPlayer(steamId))
		return;
	// Our palettes went out at match init only to the mod users known then; one who answered only
	// now would never get them for this match.
	if (g_interfaces.pOnlinePaletteManager)
		g_interfaces.pOnlinePaletteManager->OnLateIMPlayer(steamId);
}

uint16_t RoomManager::ThisBuildModCaps()
{
	return kModCap_PerformanceReport | kModCap_RouteRequestFlag;
}

uint32_t RoomManager::ThisBuildFeatures()
{
	return ModFeature_SongVariant | (Settings::settingsIni.fixBurstDesync ? ModFeature_BurstDesyncFix : 0);
}

void RoomManager::SendAcknowledgeTo(const CSteamID& to, bool replyWanted)
{
	// The ModVersionInfo, then (9.0+) the feature list; see Packet.h "WHY TAGS".
	unsigned char data[sizeof(ModVersionInfo) + sizeof(ModFeatureListHead) + kMaxFeatureTags * sizeof(uint32_t)] = {};
	ModVersionInfo info = {};
	info.magic = kModInfoMagic;
	info.infoVersion = 1;
	info.flags = replyWanted ? kModInfo_ReplyWanted : 0;
	info.caps = ThisBuildModCaps();
	strncpy_s(info.version, sizeof(info.version), MOD_VERSION, _TRUNCATE);
	memcpy(data, &info, sizeof(info));
	const uint32_t size = sizeof(info) + WriteModFeatureList(m_joinFeatures, data + sizeof(info));

	Packet ackPacket = Packet(data, (uint16_t)size, PacketType_IMID_Acknowledge, GetThisPlayerRoomMemberIndex());
	CSteamID dest = to;
	m_pNetworkManager->SendPacket(&dest, &ackPacket);
}

void RoomManager::ApplyModVersionInfo(const Packet* packet, IMPlayer* player)
{
	if (packet->dataSize < sizeof(ModVersionInfo) || packet->dataSize > MAX_DATA_SIZE)
		return;
	ModVersionInfo info;
	memcpy(&info, packet->data, sizeof(info));
	if (info.magic != kModInfoMagic || info.infoVersion < 1)
		return;
	info.version[sizeof(info.version) - 1] = '\0';
	player->modVersion = info.version;
	// Only the bits whose meaning 8.9.2 fixed: any other bit is a fork's or a 9.0 test build's.
	player->modCaps = info.caps & kModCap_LegacyMask;
	player->features = ParseModFeatureList(packet->data + sizeof(info), packet->dataSize - (uint32_t)sizeof(info));
	player->versionKnown = true;
}

void RoomManager::SendAcknowledge(Packet* packet)
{
	LOG(2, "RoomManager::SendAcknowledge\n");

	IMPlayer otherPlayer = IMPlayer(packet->roomMemberIndex, packet->steamID, GetPlayerSteamName(packet->steamID));
	const bool wasKnown = FindIMPlayer(packet->steamID, nullptr);
	AddIMPlayerToRoom(otherPlayer);
	OnIMPlayerAdded(packet->steamID, wasKnown);

	// The announce carries no version (it also goes to vanilla clients), so ask for one back.
	SendAcknowledgeTo(otherPlayer.steamID, true);
}

void RoomManager::AcceptAcknowledge(Packet* packet)
{
	LOG(2, "RoomManager::AcceptAcknowledge\n");

	IMPlayer otherPlayer = IMPlayer(packet->roomMemberIndex, packet->steamID, GetPlayerSteamName(packet->steamID));
	ApplyModVersionInfo(packet, &otherPlayer);
	IMPlayer known;
	const bool wasKnown = FindIMPlayer(packet->steamID, &known);
	// A re-acknowledge (their FixBurstDesync changed, SyncOwnFeatures) that lands while this side
	// is still in a match: keep the value this match started with, apply it when the match ends.
	if (wasKnown && known.versionKnown && otherPlayer.versionKnown && InMatchState() &&
		otherPlayer.roomMemberIndex >= 0 && otherPlayer.roomMemberIndex < MAX_PLAYERS_IN_ROOM)
	{
		const uint32_t held = known.features & ModFeature_BurstDesyncFix;
		const uint32_t sent = otherPlayer.features & ModFeature_BurstDesyncFix;
		PendingFeature& pending = m_pendingFeature[otherPlayer.roomMemberIndex];
		if (sent != held)
		{
			pending.steamId = packet->steamID;
			pending.burstDesyncFix = sent ? 1 : 0;
			otherPlayer.features = (otherPlayer.features & ~ModFeature_BurstDesyncFix) | held;
			LOG(1, "[ModVersion] %s changed the burst desync fix mid-match; applying it after the match\n",
				otherPlayer.steamName.c_str());
		}
		else
		{
			pending = PendingFeature();
		}
	}
	AddIMPlayerToRoom(otherPlayer);
	OnIMPlayerAdded(packet->steamID, wasKnown);

	if (otherPlayer.versionKnown)
	{
		LOG(1, "[ModVersion] %s runs %s (caps 0x%04X, features 0x%X)\n", otherPlayer.steamName.c_str(),
			otherPlayer.modVersion.c_str(), (unsigned)otherPlayer.modCaps, (unsigned)otherPlayer.features);

		// Only a current build sets ReplyWanted, and the reply does not, so this is one
		// extra packet per pair of mod users per room join and cannot loop.
		ModVersionInfo info;
		memcpy(&info, packet->data, sizeof(info));
		if (info.flags & kModInfo_ReplyWanted)
		{
			SendAcknowledgeTo(otherPlayer.steamID, false);
		}
	}
}

void RoomManager::JoinRoom(Room* pRoom)
{
	LOG(2, "RoomManager::JoinRoom\n");

	m_pRoom = pRoom;

	m_imPlayers.clear();
	m_imPlayers.resize(8);
	for (Discovery& d : m_discovery)
		d = Discovery();
	for (PendingFeature& f : m_pendingFeature)
		f = PendingFeature();

	IMPlayer thisPlayer = IMPlayer(GetThisPlayerRoomMemberIndex(), m_thisPlayerSteamID.ConvertToUint64(), GetPlayerSteamName(m_thisPlayerSteamID.ConvertToUint64()));
	thisPlayer.modVersion = MOD_VERSION;
	thisPlayer.modCaps = ThisBuildModCaps();
	m_joinFeatures = ThisBuildFeatures();
	thisPlayer.features = m_joinFeatures;
	thisPlayer.versionKnown = true;
	AddIMPlayerToRoom(thisPlayer);

	SendAnnounce();
}

bool RoomManager::IsRoomFunctional() const
{
	LOG(7, "RoomManager::IsRoomFunctional\n");

	if (!m_pRoom || IsBadReadPtr(m_pRoom, offsetof(Room, roomStatus) + sizeof(m_pRoom->roomStatus)))
		return false;

	return m_pRoom != nullptr && m_pRoom->roomStatus == RoomStatus_Functional;
}

void RoomManager::SendPacketToSameMatchIMPlayers(Packet* packet)
{
	LOG(2, "RoomManager::SendPacketToSameMatchIMPlayers\n");

	packet->roomMemberIndex = GetThisPlayerRoomMemberIndex();

	for (IMPlayer& imPlayer : GetIMPlayersInCurrentMatch())
	{
		// Remove from IM users list if player has left the room
		if (!IsPlayerInRoom(imPlayer))
		{
			RemoveIMPlayerFromRoom(imPlayer.roomMemberIndex);
			continue;
		}

		// Send to all other IM players
		if (!IsThisPlayer(imPlayer.steamID.ConvertToUint64()))
		{
			m_pNetworkManager->SendPacket(&imPlayer.steamID, packet);
		}
	}
}
void RoomManager::SendPacketToSameMatchIMPlayersNonSpectator(Packet* packet)
{
	LOG(2, "RoomManager::SendPacketToSameMatchIMPlayers\n");

	packet->roomMemberIndex = GetThisPlayerRoomMemberIndex();

	for (IMPlayer& imPlayer : GetIMPlayersInCurrentMatchNonSpec())
	{
		// Remove from IM users list if player has left the room
		if (!IsPlayerInRoom(imPlayer))
		{
			RemoveIMPlayerFromRoom(imPlayer.roomMemberIndex);
			continue;
		}

		// Send to all other non spectating IM players
		if (!IsThisPlayer(imPlayer.steamID.ConvertToUint64()))
		{
				m_pNetworkManager->SendPacket(&imPlayer.steamID, packet);
		}
	}
}
// To the other mod users in this match (spectators included) whose acknowledge listed `feature`;
// a build that does not know the packet would only log it as unknown.
void RoomManager::SendPacketToSameMatchIMPlayersWithFeature(Packet* packet, uint32_t feature)
{
	packet->roomMemberIndex = GetThisPlayerRoomMemberIndex();
	for (IMPlayer& imPlayer : GetIMPlayersInCurrentMatch())
	{
		if (!IsPlayerInRoom(imPlayer) || IsThisPlayer(imPlayer.steamID.ConvertToUint64()))
			continue;
		if (imPlayer.versionKnown && (imPlayer.features & feature) != 0)
			m_pNetworkManager->SendPacket(&imPlayer.steamID, packet);
	}
}

bool RoomManager::IsPacketFromSameRoom(Packet* packet) const
{
	LOG(7, "RoomManager::IsPacketFromSameRoom\n");

	if (!IsRoomFunctional())
		return false;

	return IsPlayerInRoom(IMPlayer(packet->roomMemberIndex, packet->steamID, GetPlayerSteamName(packet->steamID)));
}

bool RoomManager::IsPacketFromSameMatchNonSpectator(Packet* packet) const
{
	LOG(7, "RoomManager::IsPacketFromSameMatchNonSpectator\n");

	return IsPacketFromSameMatch(packet) && !IsPacketFromSpectator(packet);
}

bool RoomManager::IsThisPlayerSpectator() const
{
	LOG(7, "RoomManager::IsThisPlayerSpectator\n");

	// Not matchPlayerIndex > 1: in a lobby (FFA) room that is the lobby seat (0-7), so a player
	// at any cabinet but the first read as a spectator and skipped their palettes.
	const RoomMemberEntry* entry = GetThisPlayerRoomMemberEntry();
	return entry == nullptr || !IsSeatedEntry(entry);
}

bool RoomManager::IsSeatedEntry(const RoomMemberEntry* entry)
{
	return (entry->seatFlags & 2) != 0;
}

uint16_t RoomManager::GetEntryMatchPlayerIndex(const RoomMemberEntry* entry) const
{
	if (IsSeatedEntry(entry))
		return (uint16_t)(entry->seatFlags & 1);

	// Spectator: anything above 1. In a lobby room the seat is no answer, so use 2.
	return (m_pRoom->roomType == RoomType_FFA) ? 2 : entry->matchPlayerIndex;
}

bool RoomManager::IsThisPlayerInMatch() const
{
	LOG(7, "RoomManager::IsThisPlayerInMatch\n");

	const RoomMemberEntry* thisPlayerMemberEntry = GetThisPlayerRoomMemberEntry();
	int matchId = thisPlayerMemberEntry ? thisPlayerMemberEntry->matchId : 0;

	return matchId != 0;
}

void RoomManager::SetFFAThisPlayerIndex(int* pFFAThisPlayerIndex)
{
	LOG(7, "RoomManager::SetFFAThisPlayerIndex\n");

	m_pFFAThisPlayerIndex = pFFAThisPlayerIndex;
}

uint16_t RoomManager::GetThisPlayerMatchPlayerIndex() const
{
	LOG(7, "RoomManager::GetThisPlayerMatchPlayerIndex\n");

	const RoomMemberEntry* entry = GetThisPlayerRoomMemberEntry();
	if (entry && IsSeatedEntry(entry))
		return GetEntryMatchPlayerIndex(entry);

	if (m_pRoom->roomType == RoomType_FFA && m_pFFAThisPlayerIndex)
		return *m_pFFAThisPlayerIndex;

	return entry ? entry->matchPlayerIndex : 2;
}

uint16_t RoomManager::GetPlayerMatchPlayerIndexByRoomMemberIndex(uint16_t index) const
{
	LOG(7, "RoomManager::GetPlayerMatchPlayerIndexByRoomMemberIndex\n");

	const RoomMemberEntry* entry = GetRoomMemberEntryByIndex(index);
	return entry ? GetEntryMatchPlayerIndex(entry) : 2;
}

const char* RoomManager::GetPlayerSteamName(uint64_t steamID) const
{
	LOG(7, "RoomManager::GetPlayerSteamName\n");

	return m_pSteamFriends->GetFriendPersonaName(steamID);
}

bool RoomManager::TryGetRoomType(RoomType* outType) const
{
	if (!outType || !m_pRoom || IsBadReadPtr(m_pRoom, offsetof(Room, roomType) + sizeof(m_pRoom->roomType)))
		return false;

	*outType = m_pRoom->roomType;
	return true;
}

const std::string RoomManager::GetRoomTypeName() const
{
	switch (m_pRoom->roomType)
	{
	case RoomType_Ranked:
		return "Ranked";
	case RoomType_MatchSpectate:
		return "Match / Spectate Room";
	case RoomType_Lobby:
		return "Lobby";
	case RoomType_FFA:
		return "Free-for-All Room";
	case RoomType_Training:
		return "Training Room";
	case RoomType_Replay: 
		return "Replay Theater";
	default:
		return "Unknown type";
	}
}

std::vector<IMPlayer> RoomManager::GetIMPlayersInCurrentMatch() const
{
	LOG(7, "RoomManager::GetIMPlayersInCurrentMatch\n");

	std::vector<IMPlayer> currentMatchIMPlayers;
	uint32_t matchId = GetThisPlayerRoomMemberEntry()->matchId;

	for (const IMPlayer& imPlayer : m_imPlayers)
	{
		if (imPlayer.roomMemberIndex == -1)
			continue;

		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(imPlayer.roomMemberIndex);

		if (!pRoomMemberEntry)
			continue;

		bool isInSameMatch = matchId == pRoomMemberEntry->matchId;

		if (isInSameMatch)
		{
			currentMatchIMPlayers.push_back(
				IMPlayer(imPlayer, GetPlayerMatchPlayerIndexByRoomMemberIndex(pRoomMemberEntry->memberIndex))
			);
		}
	}

	return currentMatchIMPlayers;
}

std::vector<IMPlayer> RoomManager::GetIMPlayersInCurrentRoom() const
{
	LOG(7, "RoomManager::GetIMPlayersInCurrentRoom\n");

	std::vector<IMPlayer> currentRoomIMPlayers;

	for (const IMPlayer& imPlayer : m_imPlayers)
	{
		if (imPlayer.roomMemberIndex == -1)
			continue;
		
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(imPlayer.roomMemberIndex);

		if (!pRoomMemberEntry)
			continue;

		currentRoomIMPlayers.push_back(imPlayer);
	}

	return currentRoomIMPlayers;
}

std::vector<const RoomMemberEntry*> RoomManager::GetOtherRoomMemberEntriesInCurrentMatch() const
{
	std::vector<const RoomMemberEntry*> currentMatchRoomMembers;

	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(i);

		if (pRoomMemberEntry && !IsThisPlayer(pRoomMemberEntry->steamId))
		{
			currentMatchRoomMembers.push_back(pRoomMemberEntry);
		}
	}

	return currentMatchRoomMembers;
}
std::vector<IMPlayer> RoomManager::GetIMPlayersInCurrentMatchNonSpec() const
{
	std::vector<IMPlayer> currentMatchIMPlayers = GetIMPlayersInCurrentMatch();
	std::vector<IMPlayer> non_spec_im_players;
	for (auto& player : currentMatchIMPlayers) {
		if (player.matchPlayerIndex < 2) {
			non_spec_im_players.push_back(player);
		}
	}
	return non_spec_im_players;
}

void RoomManager::AddIMPlayerToRoom(const IMPlayer& imPlayer)
{
	if (imPlayer.roomMemberIndex < 0 || imPlayer.roomMemberIndex >= (int)m_imPlayers.size())
		return;

	IMPlayer& slot = m_imPlayers[imPlayer.roomMemberIndex];
	// An announce re-adds a player with no version; keep what their acknowledge told us.
	const bool keepVersion = !imPlayer.versionKnown && slot.versionKnown &&
		slot.steamID == imPlayer.steamID;
	IMPlayer merged = imPlayer;
	if (keepVersion)
	{
		merged.modVersion = slot.modVersion;
		merged.modCaps = slot.modCaps;
		merged.features = slot.features;
		merged.versionKnown = true;
	}
	slot = merged;
}

bool RoomManager::FindIMPlayer(uint64_t steamId, IMPlayer* out) const
{
	for (const IMPlayer& imPlayer : m_imPlayers)
	{
		if (imPlayer.roomMemberIndex == -1 || imPlayer.steamID.ConvertToUint64() != steamId)
			continue;
		if (!GetRoomMemberEntryByIndex((uint16_t)imPlayer.roomMemberIndex))
			continue;
		if (out)
			*out = imPlayer;
		return true;
	}
	return false;
}

void RoomManager::RemoveIMPlayerFromRoom(uint16_t index)
{
	m_imPlayers[index] = IMPlayer();
}

bool RoomManager::IsPacketFromSameMatch(Packet* packet) const
{
	const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(packet->roomMemberIndex);

	if (!pRoomMemberEntry)
		return false;

	return pRoomMemberEntry->matchId == GetThisPlayerRoomMemberEntry()->matchId;
}

// IsPacketFromSameMatch should be called beforehand
bool RoomManager::IsPacketFromSpectator(Packet* packet) const
{
	const RoomMemberEntry* entry = GetRoomMemberEntryByIndex(packet->roomMemberIndex);
	return entry == nullptr || !IsSeatedEntry(entry);
}

uint16_t RoomManager::GetThisPlayerRoomMemberIndex() const
{
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(i);

		if (pRoomMemberEntry && IsThisPlayer(pRoomMemberEntry->steamId))
		{
			return i;
		}
	}

	return -1;
}

const RoomMemberEntry* RoomManager::GetThisPlayerRoomMemberEntry() const
{
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(i);

		if (pRoomMemberEntry && IsThisPlayer(pRoomMemberEntry->steamId))
		{
			return pRoomMemberEntry;
		}
	}

	return nullptr;
}

const RoomMemberEntry* RoomManager::GetRoomMemberEntryByIndex(uint16_t index) const
{
	if (index >= MAX_PLAYERS_IN_ROOM || !m_pRoom || IsBadReadPtr(m_pRoom, sizeof(Room)))
		return nullptr;

	char* deref = (char*)(&m_pRoom->member1) + (index * sizeof(RoomMemberEntry));
	RoomMemberEntry* roomMemberEntry = (RoomMemberEntry*)deref;

	if (IsBadReadPtr(roomMemberEntry, sizeof(RoomMemberEntry)))
		return nullptr;

	if (roomMemberEntry->steamId == 0)
		return nullptr;

	return roomMemberEntry;
}

bool RoomManager::IsPlayerInRoom(const IMPlayer& player) const
{
	for (int i = 0; i < MAX_PLAYERS_IN_ROOM; i++)
	{
		const RoomMemberEntry* pRoomMemberEntry = GetRoomMemberEntryByIndex(i);

		if (!pRoomMemberEntry)
			continue;

		if (pRoomMemberEntry->memberIndex == player.roomMemberIndex &&
			pRoomMemberEntry->steamId == player.steamID.ConvertToUint64())
		{
			return true;
		}
	}

	return false;
}

bool RoomManager::IsThisPlayer(const uint64_t otherSteamID) const
{
	return otherSteamID == m_thisPlayerSteamID.ConvertToUint64();
}

RoomSettingsStatic* RoomManager::GetRoomSettingsStaticBaseAdress() {

	return (RoomSettingsStatic*)(GetBbcfBaseAdress() + 0x8F7A64);
}
bool RoomManager::ChangeRematchAmnt(signed int new_amnt) {
	//rematch_count: -1 for unlimited, 0 for no rematch, 2 for ft2, 3 for ft3, 5 for ft5, 10 for ft10
	if (!IsRoomFunctional()) {
		return false;
	}
	switch (new_amnt) {
	case (-1):
		m_pRoom->rematch = RoomRematch::RematchType_Unlimited;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Unlimited;
		return true;
	case (0):
		m_pRoom->rematch = RoomRematch::RematchType_Disabled;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Disabled;
		return true;
	case (2):
		m_pRoom->rematch = RoomRematch::RematchType_Ft2;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Ft2;
		return true;
	case (3):
		m_pRoom->rematch = RoomRematch::RematchType_Ft3;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Ft3;
		return true;
	case (5):
		m_pRoom->rematch = RoomRematch::RematchType_Ft5;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Ft5;
		return true;
	case (10):
		m_pRoom->rematch = RoomRematch::RematchType_Ft10;
		m_pRoomSettings->rematch = RoomSettingsRematchStatic::FixedRematchType_Ft10;
		return true;
	default:
		return false;

	}
	return false;
}
