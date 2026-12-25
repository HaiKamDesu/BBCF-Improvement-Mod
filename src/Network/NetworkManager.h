#pragma once
#include "Packet.h"

#include "SteamApiWrapper/SteamNetworkingWrapper.h"

#include <steam_api.h>

class NetworkManager
{
public:
	NetworkManager(SteamNetworkingWrapper* SteamNetworking, CSteamID steamID);
	~NetworkManager();
	bool SendPacket(CSteamID* steamID, Packet* packet);
	// Same as SendPacket without its per-packet debug log lines, for the one periodic packet
	// (the 1 Hz performance report) - SendPacket writes nine lines per call. Unreliable when
	// asked: a status that is superseded a second later should not be retransmitted.
	bool SendPacketQuiet(CSteamID* steamID, Packet* packet, bool reliable);
	void RecvPacket(Packet* packet);
	bool IsIMPacket(Packet* packet);
	// Steam's view of the P2P session to that player (false: there is none).
	bool GetSessionState(uint64_t steamId, P2PSessionState_t* state);
	// TestLink's test room: the copies share one Steam account, so each sends as its fake ID.
	void SetLocalSteamIdForTest(uint64_t steamId) { m_steamID.SetFromUint64(steamId); }

private:
	void RecvTaggedPacket(Packet* packet);
	// The sender (by room slot and Steam ID) is a known mod user whose acknowledge had `cap`.
	bool SenderHasCap(const Packet* packet, uint16_t cap) const;

	SteamNetworkingWrapper* m_pSteamNetworking;
	CSteamID m_steamID;
};