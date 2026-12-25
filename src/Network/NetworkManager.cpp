#include "Audio/RebellionIII.h"
#include "NetworkManager.h"

#include "RoomManager.h"

#include "CustomGameMode/customGameMode.h"
#include "Palette/impl_format.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/PerformanceMonitor.h"
#include "Overlay/Logger/ImGuiLogger.h"

#include <algorithm>
#include <vector>

NetworkManager::NetworkManager(SteamNetworkingWrapper* SteamNetworking, CSteamID steamID)
{
	m_pSteamNetworking = SteamNetworking;
	m_steamID = steamID;
}

NetworkManager::~NetworkManager()
{
}

bool NetworkManager::SendPacket(CSteamID* steamID, Packet* packet)
{
	LOG(2, "NetworkManager::SendPacket\n");

	packet->steamID = m_steamID.ConvertToUint64();

	LOG(2, "\tSending packet:\n");
	LOG(2, "\tversion: %s\n", RawMemoryArrayToString((unsigned char*)&packet->version, sizeof(packet->version)));
	LOG(2, "\tpacketType: %s\n", RawMemoryArrayToString((unsigned char*)&packet->packetType, sizeof(packet->packetType)));
	LOG(2, "\tpart: %s\n", RawMemoryArrayToString((unsigned char*)&packet->part, sizeof(packet->part)));
	LOG(2, "\tpacketSize: %s\n", RawMemoryArrayToString((unsigned char*)&packet->packetSize, sizeof(packet->packetSize)));
	LOG(2, "\troomPlayerIndex: %s\n", RawMemoryArrayToString((unsigned char*)&packet->roomMemberIndex, sizeof(packet->roomMemberIndex)));
	LOG(2, "\tsteamID: %s\n", RawMemoryArrayToString((unsigned char*)&packet->steamID, sizeof(packet->steamID)));
	LOG(2, "\tdataSize: %s\n", RawMemoryArrayToString((unsigned char*)&packet->dataSize, sizeof(packet->dataSize)));
	//LOG(2, "\tdata: %s\n", RawMemoryArrayToString((unsigned char*)&packet->data, sizeof(packet->data)));

	// Reliable, not unreliable.
	//
	// Every packet the mod sends is a one-shot piece of state - your palette, whether you
	// allow palette downloads, the Platinum voice pick, the agreed game mode, the replay
	// upload veto. None of it is re-sent on a timer and none of it is re-requested, so a
	// single dropped datagram means the other side simply never learns it, for the whole
	// match. k_EP2PSendUnreliable also DISCARDS the message outright when the P2P session
	// to that player is not open yet, and the palette burst goes out at match init, which
	// is exactly when it may not be. That is the "sometimes the opponent's custom palette
	// just doesn't show up" report: 11 packets fired into a session that may not exist,
	// with no retry behind them.
	//
	// These are a handful of sub-1200-byte control packets per match, not a per-frame
	// stream, so the cost of reliability here is nothing.
	EP2PSend sendType = k_EP2PSendReliable;

	return m_pSteamNetworking->SendP2PPacket(*steamID, packet, packet->packetSize, sendType, 0);
}

bool NetworkManager::SendPacketQuiet(CSteamID* steamID, Packet* packet, bool reliable)
{
	packet->steamID = m_steamID.ConvertToUint64();
	return m_pSteamNetworking->SendP2PPacket(*steamID, packet, packet->packetSize,
		reliable ? k_EP2PSendReliable : k_EP2PSendUnreliable, 0);
}

void NetworkManager::RecvPacket(Packet* packet)
{
	LOG(7, "NetworkManager::RecvPacket\n");

	// Every build of this mod sends a header whose sizes agree; anything else is not ours.
	if (!IsPacketHeaderConsistent(packet))
	{
		LOG(2, "[error] Dropped a mod packet with an inconsistent header (type %u, size %u, data %u)\n",
			(unsigned)packet->packetType, (unsigned)packet->packetSize, (unsigned)packet->dataSize);
		return;
	}

	// Only PaletteData numbers its parts; every other message is sent with part 0.
	if (packet->part != 0 && packet->packetType != PacketType_PaletteData)
	{
		LOG(2, "[error] Dropped a mod packet of type %u with part %u\n", (unsigned)packet->packetType, (unsigned)packet->part);
		return;
	}

	if (!g_interfaces.pRoomManager->IsPacketFromSameRoom(packet))
	{
		LOG(2, "[error] Packet received from not a room member. RoomPlayerIndex: %d, SteamID: %llu\n",
			packet->roomMemberIndex, packet->steamID);

		return;
	}

	if (packet->packetType != PacketType_IMID_Announce && packet->packetType != PacketType_IMID_Acknowledge)
		g_interfaces.pRoomManager->OnModPacketFromUnknown(packet);

	switch (packet->packetType)
	{
	case PacketType_IMID_Announce:
	{
		// Test switch (BBCF_IM\\drop_first_announce.txt): the first announce from each player is dropped,
		// as when it arrives before our room table lists them; the re-announces must recover from it.
		static const bool dropFirst = GetFileAttributesW(L"BBCF_IM\\drop_first_announce.txt") != INVALID_FILE_ATTRIBUTES;
		static std::vector<uint64_t> dropped;
		if (dropFirst && std::find(dropped.begin(), dropped.end(), packet->steamID) == dropped.end())
		{
			dropped.push_back(packet->steamID);
			LOG(1, "[RoomDiscovery] TEST: dropped the first announce from %llu (drop_first_announce.txt)\n", (unsigned long long)packet->steamID);
			break;
		}
		g_interfaces.pRoomManager->SendAcknowledge(packet);
		break;
	}

	case PacketType_IMID_Acknowledge:
		g_interfaces.pRoomManager->AcceptAcknowledge(packet);
		break;

	// The 8.9.x types below keep the numbers 8.9.x gave them, so a fork based on 8.9.x shares them
	// with us: each is read only at the exact size and in the value range every build of ours sends.
	case PacketType_PaletteInfo:
		if (packet->dataSize == sizeof(IMPL_info_t) && g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet))
		{
			g_interfaces.pOnlinePaletteManager->RecvPaletteInfoPacket(packet);
		}
		break;

	case PacketType_PaletteData:
		if (packet->dataSize == IMPL_PALETTE_DATALEN && packet->part < IMPL_PALETTE_FILES_COUNT &&
			g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet))
		{
			g_interfaces.pOnlinePaletteManager->RecvPaletteDataPacket(packet);
		}
		break;

	case PacketType_PaletteDownloadPermission:
		// A bool: 0 or 1.
		if (packet->dataSize == 1 && packet->data[0] <= 1 && g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet))
		{
			g_interfaces.pOnlinePaletteManager->RecvPaletteDownloadPermissionPacket(packet);
		}
		break;

	case PacketType_PlatinumVoiceChoice:
		// One byte (its range is clamped by the receiver, as it always was).
		if (packet->dataSize == 1 && g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet))
		{
			g_interfaces.pOnlinePaletteManager->RecvPlatinumVoiceChoicePacket(packet);
		}
		break;

	case PacketType_Tagged:
		RecvTaggedPacket(packet);
		break;

	case PacketType_GameMode:
	{
		// A CustomGameMode (4 bytes), one of the modes this build has.
		int32_t mode = -1;
		if (packet->dataSize == sizeof(CustomGameMode))
			memcpy(&mode, packet->data, sizeof(mode));
		if (mode >= CustomGameMode_None && mode <= CustomGameMode_InfiniteHeat &&
			g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet) &&
			*g_gameVals.pGameState == GameState_CharacterSelectionScreen)
		{
			g_interfaces.pOnlineGameModeManager->RecvGameModePacket(packet);
		}
		break;
	}

	case PacketType_UploadReplayEnabled_Broadcast:
		//this packet will signal if either p1 or p2 in the match does not want to have the replay uploaded. Spectators won't send these broadcasts.
		LOG(2, "RECEIVED PACKET PacketType_UploadReplayEnabled_Broadcast\n");
		// An int. (This used to copy dataSize bytes into that int before any check: a longer
		// packet wrote past it on the stack.)
		if (packet->dataSize != sizeof(int))
			break;
		int allowUpload;
		memcpy(&allowUpload, packet->data, sizeof(allowUpload));
		g_imGuiLogger->Log("Received PacketType_UploadReplayEnabled_Broadcast. \n\tdata: '%d'\n\t steamid: '%llu'\n",
			allowUpload,
			(unsigned long long)packet->steamID
			);
		if (g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet)) 
		{
			g_interfaces.pReplayUploadManager->RecvReplayUploadEnabledBroadcastPacket(packet);
		}
		break;

	case PacketType_PerformanceReport:
		// Checks the sender is a player of this match itself, and needs a room entry for
		// this client before it asks (IsPacketFromSameMatch dereferences it). Only ever sent by
		// a build that advertised kModCap_PerformanceReport.
		if (SenderHasCap(packet, kModCap_PerformanceReport))
			PerformanceMonitor::OnReportPacket(packet);
		break;

	case PacketType_PingLocation:
		// Accepted only from the opponent player of this match; parsed and dropped, never
		// logged or stored as text.
		if (SenderHasCap(packet, kModCap_PerformanceReport))
			PerformanceMonitor::OnPingLocationPacket(packet);
		break;

	default:
		LOG(2, "Unknown packet type received: %d\n", packet->packetType);
		g_imGuiLogger->Log("[error] Unknown packet type received (%d)\n", packet->packetType);
	}
}

bool NetworkManager::SenderHasCap(const Packet* packet, uint16_t cap) const
{
	IMPlayer sender;
	return g_interfaces.pRoomManager->FindIMPlayer(packet->steamID, &sender) &&
		sender.roomMemberIndex == (int)packet->roomMemberIndex && sender.versionKnown && (sender.modCaps & cap) != 0;
}

// PacketType_Tagged (9.0+, see Packet.h "WHY TAGS"): the magic, a tag this build knows at its
// exact size, and a sender whose acknowledge listed the feature that tag belongs to.
void NetworkManager::RecvTaggedPacket(Packet* packet)
{
	const uint32_t tag = ReadTaggedTag(packet);
	if (tag == 0)
	{
		LOG(2, "[error] Dropped a tagged packet this build does not know (size %u)\n", (unsigned)packet->dataSize);
		return;
	}
	IMPlayer sender;
	if (!g_interfaces.pRoomManager->FindIMPlayer(packet->steamID, &sender) ||
		sender.roomMemberIndex != (int)packet->roomMemberIndex || !sender.versionKnown ||
		(sender.features & TaggedRequiredFeature(tag)) == 0)
	{
		LOG(2, "[error] Dropped tagged packet %.4s from %llu: it never listed that feature\n",
			(const char*)&tag, (unsigned long long)packet->steamID);
		return;
	}
	const unsigned char* const payload = packet->data + sizeof(TaggedHead);

	switch (tag)
	{
	case TaggedTag_SongVariant:
		// The song choice's mod-only variant, from a player of this match: 0 or 1.
		if (payload[0] <= 1 && g_interfaces.pRoomManager->IsPacketFromSameMatchNonSpectator(packet))
			RebellionIII::SetChosenByOpponent(payload[0] != 0);
		break;
	}
}

bool NetworkManager::GetSessionState(uint64_t steamId, P2PSessionState_t* state)
{
	return m_pSteamNetworking && m_pSteamNetworking->GetP2PSessionState(CSteamID(steamId), state);
}

bool NetworkManager::IsIMPacket(Packet* packet)
{
	return packet->version == IM_PACKET_VERSION;
}
