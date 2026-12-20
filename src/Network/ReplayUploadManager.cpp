#include "ReplayUploadManager.h"

#include "Core/logger.h"
#include "Core/interfaces.h"




ReplayUploadManager::ReplayUploadManager(RoomManager* pRoomManager) : m_pRoomManager(pRoomManager){}

void ReplayUploadManager::OnMatchInit() {
	uint16_t thisPlayerMatchPlayerIndex = g_interfaces.pRoomManager->GetThisPlayerMatchPlayerIndex();
	// Only should be done if you are playing the match and not spectating
	if (thisPlayerMatchPlayerIndex < 2)
	{
		SendReplayUploadEnabledBroadcastPacket();
	}
	
}
void ReplayUploadManager::OnMatchEnd() {
	// Resets the value to default "false" to wait for broadcast
	g_modVals.uploadReplayDataVeto = false;
}
void ReplayUploadManager::SendReplayUploadEnabledBroadcastPacket()
{
	//this should be run on match init
	LOG(2, "ReplayUploadManager::SendReplayUploadEnabledCheckPacket\n");

	uint16_t thisPlayerMatchPlayerIndex = m_pRoomManager->GetThisPlayerMatchPlayerIndex();
	void* data_src = &g_modVals.uploadReplayData;
	Packet packet = Packet(
		data_src,
		(uint16_t)sizeof(g_modVals.uploadReplayData),
		PacketType_UploadReplayEnabled_Broadcast,
		thisPlayerMatchPlayerIndex
	);
	m_pRoomManager->SendPacketToSameMatchIMPlayersNonSpectator(&packet);

}

void ReplayUploadManager::RecvReplayUploadEnabledBroadcastPacket(Packet* packet)
{
	/*if either p1 or p2 don't want uploaded, disable it */
	// Only an explicit yes (1) allows it: -1 (not chosen yet) and anything malformed veto. The
	// size is checked before copying: it comes from the other player, and copying more than an
	// int's worth would write past allowUpload.
	int allowUpload = 0;
	if (packet->dataSize == sizeof(allowUpload))
		memcpy(&allowUpload, packet->data, sizeof(allowUpload));
	if (allowUpload <= 0) {
		g_modVals.uploadReplayDataVeto = true;
	}
}
