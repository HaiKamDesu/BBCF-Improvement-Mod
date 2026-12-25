#include "SteamNetworkingWrapper.h"
#include "Network/LobbyFixes.h"
#include "Network/LobbyTrace.h"
#include "Network/TestLink.h"

#include <intrin.h>

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/Logger/ImGuiLogger.h"

SteamNetworkingWrapper::SteamNetworkingWrapper(ISteamNetworking** pSteamNetworking)
{
	LOG(2, "SteamNetworkingWrapper\n");
	LOG(2, "\t- before: *pSteamNetworking: 0x%p, thispointer: 0x%p\n", *pSteamNetworking, this);

	m_SteamNetworking = *pSteamNetworking;
	void* thisAddress = this;
	WriteToProtectedMemory((uintptr_t)pSteamNetworking, (char*)&thisAddress, 4); //basically *pSteamNetworking = this;

	LOG(2, "\t- after: *pSteamNetworking: 0x%p, m_SteamNetworking: 0x%p\n", *pSteamNetworking, m_SteamNetworking);
}

SteamNetworkingWrapper::~SteamNetworkingWrapper()
{
}

bool SteamNetworkingWrapper::SendP2PPacket(CSteamID steamIDRemote, const void *pubData, uint32 cubData, EP2PSend eP2PSendType, int nChannel)
{ 
	LOG(7, "SteamNetworkingWrapper SendP2PPacket\n");

	// Log outgoing data:
	// LOG(2, "\t- %s\n", RawMemoryArrayToString((unsigned char*)pubData, cubData));

	// A test peer (TestLink, developer builds): another copy of the game on this PC.
	if (TestLink::IsPeer(steamIDRemote.ConvertToUint64()))
		return TestLink::Send(steamIDRemote.ConvertToUint64(), pubData, cubData, nChannel);
	const bool ok = m_SteamNetworking->SendP2PPacket(steamIDRemote, pubData, cubData, eP2PSendType, nChannel);
	LobbyTrace::OnSendP2P(steamIDRemote.ConvertToUint64(), pubData, cubData, static_cast<int>(eP2PSendType), nChannel, ok);
	return ok;
}

bool SteamNetworkingWrapper::IsP2PPacketAvailable(uint32 *pcubMsgSize, int nChannel)
{ 
	LOG(7, "SteamNetworkingWrapper IsP2PPacketAvailable\n"); 
	if (LobbyFixes::PeekInjected(pcubMsgSize, nChannel))
		return true;
	if (TestLink::Available(pcubMsgSize, nChannel))
		return true;
	return m_SteamNetworking->IsP2PPacketAvailable(pcubMsgSize, nChannel);
}

bool SteamNetworkingWrapper::ReadP2PPacket(void *pubDest, uint32 cubDest, uint32 *pcubMsgSize, CSteamID *psteamIDRemote, int nChannel)
{ 
	LOG(7, "SteamNetworkingWrapper ReadP2PPacket\n");

	uint64 injectedFrom = 0;
	if (LobbyFixes::TakeInjected(pubDest, cubDest, pcubMsgSize, &injectedFrom, nChannel))
	{
		if (psteamIDRemote)
			psteamIDRemote->SetFromUint64(injectedFrom);
		return true;
	}

	uint64_t testFrom = 0;
	if (TestLink::Read(pubDest, cubDest, pcubMsgSize, &testFrom, nChannel))
	{
		if (psteamIDRemote)
			psteamIDRemote->SetFromUint64(testFrom);
		return true;
	}

	bool ret = m_SteamNetworking->ReadP2PPacket(pubDest, cubDest, pcubMsgSize, psteamIDRemote, nChannel);
	while (ret && psteamIDRemote && pcubMsgSize)
	{
		LobbyTrace::OnReadP2P(psteamIDRemote->ConvertToUint64(), pubDest, *pcubMsgSize, nChannel);
		if (!LobbyFixes::DropIncoming(psteamIDRemote->ConvertToUint64(), pubDest, *pcubMsgSize, nChannel))
			break;
		// Dropped: hand the game the next packet instead, or nothing if there is none that fits.
		uint32 next = 0;
		ret = m_SteamNetworking->IsP2PPacketAvailable(&next, nChannel) && next <= cubDest &&
			m_SteamNetworking->ReadP2PPacket(pubDest, cubDest, pcubMsgSize, psteamIDRemote, nChannel);
		if (!ret)
			*pcubMsgSize = 0;
	}

	// Log incoming data:
	// LOG(2, "\t- %s\n", RawMemoryArrayToString((unsigned char*)pubDest, *pcubMsgSize));

	return ret;
}

bool SteamNetworkingWrapper::AcceptP2PSessionWithUser(CSteamID steamIDRemote)
{
	LOG(7, "SteamNetworkingWrapper AcceptP2PSessionWithUser\n"); 
	const bool ok = m_SteamNetworking->AcceptP2PSessionWithUser(steamIDRemote);
	LobbyTrace::OnAcceptP2P(steamIDRemote.ConvertToUint64(), ok, _ReturnAddress());
	return ok;
}

bool SteamNetworkingWrapper::CloseP2PSessionWithUser(CSteamID steamIDRemote)
{
	LobbyTrace::OnCloseP2P(steamIDRemote.ConvertToUint64(), -1, _ReturnAddress());
	LOG(7, "SteamNetworkingWrapper CloseP2PSessionWithUser\n");
	return m_SteamNetworking->CloseP2PSessionWithUser(steamIDRemote);
}

bool SteamNetworkingWrapper::CloseP2PChannelWithUser(CSteamID steamIDRemote, int nChannel)
{
	LobbyTrace::OnCloseP2P(steamIDRemote.ConvertToUint64(), nChannel, _ReturnAddress());
	LOG(7, "SteamNetworkingWrapper CloseP2PChannelWithUser\n");
	return m_SteamNetworking->CloseP2PChannelWithUser(steamIDRemote, nChannel);
}

bool SteamNetworkingWrapper::GetP2PSessionState(CSteamID steamIDRemote, P2PSessionState_t *pConnectionState)
{
	LOG(7, "SteamNetworkingWrapper GetP2PSessionState\n");
	if (TestLink::IsPeer(steamIDRemote.ConvertToUint64()))
	{
		if (pConnectionState)
		{
			memset(pConnectionState, 0, sizeof(*pConnectionState));
			const bool up = TestLink::SessionUp(steamIDRemote.ConvertToUint64());
			pConnectionState->m_bConnectionActive = up ? 1 : 0;
			pConnectionState->m_bConnecting = up ? 0 : 1;
			pConnectionState->m_nBytesQueuedForSend = TestLink::QueuedBytes(steamIDRemote.ConvertToUint64());
		}
		return true;
	}
	return m_SteamNetworking->GetP2PSessionState(steamIDRemote, pConnectionState);
}

bool SteamNetworkingWrapper::AllowP2PPacketRelay(bool bAllow)
{
	LobbyTrace::OnAllowRelay(bAllow);
	LOG(7, "SteamNetworkingWrapper AllowP2PPacketRelay\n");
	return m_SteamNetworking->AllowP2PPacketRelay(bAllow);
}

SNetListenSocket_t SteamNetworkingWrapper::CreateListenSocket(int nVirtualP2PPort, uint32 nIP, uint16 nPort, bool bAllowUseOfPacketRelay)
{
	LOG(7, "SteamNetworkingWrapper CreateListenSocket\n");
	return m_SteamNetworking->CreateListenSocket(nVirtualP2PPort, nIP, nPort, bAllowUseOfPacketRelay);
}

SNetSocket_t SteamNetworkingWrapper::CreateP2PConnectionSocket(CSteamID steamIDTarget, int nVirtualPort, int nTimeoutSec, bool bAllowUseOfPacketRelay)
{
	LOG(2, "SteamNetworkingWrapper CreateP2PConnectionSocket\n");
	return m_SteamNetworking->CreateP2PConnectionSocket(steamIDTarget, nVirtualPort, nTimeoutSec, bAllowUseOfPacketRelay);
}

SNetSocket_t SteamNetworkingWrapper::CreateConnectionSocket(uint32 nIP, uint16 nPort, int nTimeoutSec)
{
	LOG(7, "SteamNetworkingWrapper CreateConnectionSocket\n");
	return m_SteamNetworking->CreateConnectionSocket(nIP, nPort, nTimeoutSec);
}

bool SteamNetworkingWrapper::DestroySocket(SNetSocket_t hSocket, bool bNotifyRemoteEnd)
{
	LOG(7, "SteamNetworkingWrapper DestroySocket\n");
	return m_SteamNetworking->DestroySocket(hSocket, bNotifyRemoteEnd);
}

bool SteamNetworkingWrapper::DestroyListenSocket(SNetListenSocket_t hSocket, bool bNotifyRemoteEnd)
{
	LOG(7, "SteamNetworkingWrapper DestroyListenSocket\n");
	return m_SteamNetworking->DestroyListenSocket(hSocket, bNotifyRemoteEnd);
}

bool SteamNetworkingWrapper::SendDataOnSocket(SNetSocket_t hSocket, void *pubData, uint32 cubData, bool bReliable)
{
	LOG(7, "SteamNetworkingWrapper SendDataOnSocket\n");
	return m_SteamNetworking->SendDataOnSocket(hSocket, pubData, cubData, bReliable);
}

bool SteamNetworkingWrapper::IsDataAvailableOnSocket(SNetSocket_t hSocket, uint32 *pcubMsgSize)
{
	LOG(7, "SteamNetworkingWrapper IsDataAvailableOnSocket\n");
	return m_SteamNetworking->IsDataAvailableOnSocket(hSocket, pcubMsgSize);
}

bool SteamNetworkingWrapper::RetrieveDataFromSocket(SNetSocket_t hSocket, void *pubDest, uint32 cubDest, uint32 *pcubMsgSize)
{
	LOG(7, "SteamNetworkingWrapper RetrieveDataFromSocket\n");
	return m_SteamNetworking->RetrieveDataFromSocket(hSocket, pubDest, cubDest, pcubMsgSize);
}

bool SteamNetworkingWrapper::IsDataAvailable(SNetListenSocket_t hListenSocket, uint32 *pcubMsgSize, SNetSocket_t *phSocket)
{
	LOG(7, "SteamNetworkingWrapper IsDataAvailable\n");
	return m_SteamNetworking->IsDataAvailable(hListenSocket, pcubMsgSize, phSocket);
}

bool SteamNetworkingWrapper::RetrieveData(SNetListenSocket_t hListenSocket, void *pubDest, uint32 cubDest, uint32 *pcubMsgSize, SNetSocket_t *phSocket)
{
	LOG(7, "SteamNetworkingWrapper RetrieveData\n");
	return m_SteamNetworking->RetrieveData(hListenSocket, pubDest, cubDest, pcubMsgSize, phSocket);
}

bool SteamNetworkingWrapper::GetSocketInfo(SNetSocket_t hSocket, CSteamID *pSteamIDRemote, int *peSocketStatus, uint32 *punIPRemote, uint16 *punPortRemote)
{
	LOG(7, "SteamNetworkingWrapper GetSocketInfo\n");
	return m_SteamNetworking->GetSocketInfo(hSocket, pSteamIDRemote, peSocketStatus, punIPRemote, punPortRemote);
}

bool SteamNetworkingWrapper::GetListenSocketInfo(SNetListenSocket_t hListenSocket, uint32 *pnIP, uint16 *pnPort)
{
	LOG(7, "SteamNetworkingWrapper GetListenSocketInfo\n");
	return m_SteamNetworking->GetListenSocketInfo(hListenSocket, pnIP, pnPort);
}

ESNetSocketConnectionType SteamNetworkingWrapper::GetSocketConnectionType(SNetSocket_t hSocket)
{
	LOG(7, "SteamNetworkingWrapper GetSocketConnectionType\n");
	return m_SteamNetworking->GetSocketConnectionType(hSocket);
}

int SteamNetworkingWrapper::GetMaxPacketSize(SNetSocket_t hSocket)
{
	LOG(7, "SteamNetworkingWrapper GetMaxPacketSize\n");
	return m_SteamNetworking->GetMaxPacketSize(hSocket);
}
