// Steam-free test copies: see SteamFree.h. Developer builds only; a Release build compiles none of it.
#ifdef BBCF_DEV_TOOLS
#include <winsock2.h>   // before anything that pulls in windows.h
#include <ws2tcpip.h>
#include "SteamFree.h"
#include "SteamFreeFakes.autogen.h"

#include "Core/logger.h"
#include "Core/utils.h"

#include <detours.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <vector>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <set>
#include <string>

namespace
{
	constexpr uint64 kIdBase = 0x0110000100000000ull;   // TestLink's fake Steam IDs (TestLink.cpp)
	constexpr uint32 kAppId = 586140;

	struct Config
	{
		bool active = false;
		uint64 id = 0;
		std::string name = "Test";
		std::string language = "english";
	};

	std::string Trim(std::string s)
	{
		while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
		size_t i = 0;
		while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
		return s.substr(i);
	}

	// BBCF_IM\testlink.ini of this copy: SteamFree=1 opts in; Id / Name give the fake account
	// (the same ones TestLink uses for its fake P2P); SteamLanguage= the game language (english).
	const Config& Cfg()
	{
		static Config cfg = [] {
			Config c;
			std::ifstream f(GamePathW(L"BBCF_IM\\testlink.ini"), std::ios::binary);
			if (!f)
				return c;
			std::string line;
			bool steamFree = false;
			int id = 0;
			while (std::getline(f, line))
			{
				line = Trim(line);
				const size_t semi = line.find(';');
				if (semi != std::string::npos)
					line = Trim(line.substr(0, semi));
				if (line.empty() || line[0] == '[')
					continue;
				const size_t eq = line.find('=');
				if (eq == std::string::npos)
					continue;
				const std::string k = Trim(line.substr(0, eq)), v = Trim(line.substr(eq + 1));
				if (k == "SteamFree") steamFree = v == "1";
				else if (k == "Id") id = atoi(v.c_str());
				else if (k == "Name" && !v.empty()) c.name = v;
				else if (k == "SteamLanguage" && !v.empty()) c.language = v;
			}
			c.active = steamFree;
			c.id = kIdBase + (uint64)(id > 0 ? id : 99);
			return c;
		}();
		return cfg;
	}

	std::atomic<bool> g_initialized{ false };
	uintptr_t g_contextCounter = 0;      // SteamInternal_ContextInit's "global counter" (0 = never initialised)
	ULONGLONG g_startTick = GetTickCount64();
	std::string g_installSummary;

	std::mutex g_seenMutex;
	bool FirstTime(const std::string& key)
	{
		static std::set<std::string> seen;
		std::lock_guard<std::mutex> lock(g_seenMutex);
		return seen.insert(key).second;
	}

	// ---- callbacks: the few a game waits for are posted, run by SteamAPI_RunCallbacks --------
	std::mutex g_cbMutex;
	std::map<int, std::vector<CCallbackBase*>> g_callbacks;
	std::vector<std::pair<int, std::vector<uint8>>> g_pending;

	bool Pending(int id)
	{
		std::lock_guard<std::mutex> lock(g_cbMutex);
		for (const auto& p : g_pending)
			if (p.first == id) return true;
		return false;
	}
	template <typename T>
	void Post(const T& data)
	{
		std::lock_guard<std::mutex> lock(g_cbMutex);
		const uint8* b = reinterpret_cast<const uint8*>(&data);
		g_pending.emplace_back(T::k_iCallback, std::vector<uint8>(b, b + sizeof(T)));
	}

	// ---- the fake interfaces -------------------------------------------------------------

	class FakeUser : public FakeSteamUserBase
	{
	public:
		HSteamUser GetHSteamUser() override { return 1; }
		bool BLoggedOn() override { return false; }
		CSteamID GetSteamID() override { return CSteamID(Cfg().id); }
		// Never Steam's userdata folder: nothing of this copy may land in the account's files.
		bool GetUserDataFolder(char* pchBuffer, int cubBuffer) override { if (pchBuffer && cubBuffer > 0) pchBuffer[0] = 0; return false; }
		HAuthTicket GetAuthSessionTicket(void*, int, uint32* pcbTicket) override { if (pcbTicket) *pcbTicket = 0; return k_HAuthTicketInvalid; }
		void CancelAuthTicket(HAuthTicket) override {}
		EBeginAuthSessionResult BeginAuthSession(const void*, int, CSteamID) override { return k_EBeginAuthSessionResultInvalidTicket; }
		void EndAuthSession(CSteamID) override {}
		SteamAPICall_t RequestEncryptedAppTicket(void*, int) override { return k_uAPICallInvalid; }
		bool GetEncryptedAppTicket(void*, int, uint32* pcbTicket) override { if (pcbTicket) *pcbTicket = 0; return false; }
		bool BIsBehindNAT() override { return false; }
		int GetPlayerSteamLevel() override { return 0; }
	};

	class FakeFriends : public FakeSteamFriendsBase
	{
	public:
		const char* GetPersonaName() override { return Cfg().name.c_str(); }
		EPersonaState GetPersonaState() override { return k_EPersonaStateOffline; }
		int GetFriendCount(int) override { return 0; }
		CSteamID GetFriendByIndex(int, int) override { return k_steamIDNil; }
		EFriendRelationship GetFriendRelationship(CSteamID) override { return k_EFriendRelationshipNone; }
		EPersonaState GetFriendPersonaState(CSteamID) override { return k_EPersonaStateOffline; }
		const char* GetFriendPersonaName(CSteamID id) override { return id.ConvertToUint64() == Cfg().id ? Cfg().name.c_str() : ""; }
		bool GetFriendGamePlayed(CSteamID, FriendGameInfo_t*) override { return false; }
		const char* GetPlayerNickname(CSteamID) override { return nullptr; }   // as Steam: null = no nickname
		bool HasFriend(CSteamID, int) override { return false; }
		int GetClanCount() override { return 0; }
		int GetSmallFriendAvatar(CSteamID) override { return 0; }
		int GetMediumFriendAvatar(CSteamID) override { return 0; }
		int GetLargeFriendAvatar(CSteamID) override { return 0; }
		bool RequestUserInformation(CSteamID, bool) override { return false; }   // false = nothing to wait for
		void ActivateGameOverlay(const char*) override {}
		void ActivateGameOverlayToUser(const char*, CSteamID) override {}
		void ActivateGameOverlayToWebPage(const char*) override {}
		void ActivateGameOverlayToStore(AppId_t, EOverlayToStoreFlag) override {}
		void ActivateGameOverlayInviteDialog(CSteamID) override {}
		void SetPlayedWith(CSteamID) override {}
		bool SetRichPresence(const char*, const char*) override { return true; }
		void ClearRichPresence() override {}
		const char* GetFriendRichPresence(CSteamID, const char*) override { return ""; }
		void RequestFriendRichPresence(CSteamID) override {}
		int GetFriendSteamLevel(CSteamID) override { return 0; }
		int GetCoplayFriendCount() override { return 0; }
		int GetFriendCountFromSource(CSteamID) override { return 0; }
	};

	class FakeUtils : public FakeSteamUtilsBase
	{
	public:
		uint32 GetSecondsSinceAppActive() override { return (uint32)((GetTickCount64() - g_startTick) / 1000); }
		uint32 GetSecondsSinceComputerActive() override { return 0; }
		EUniverse GetConnectedUniverse() override { return k_EUniversePublic; }
		uint32 GetServerRealTime() override { return (uint32)time(nullptr); }
		const char* GetIPCountry() override { return ""; }
		bool GetImageSize(int, uint32* w, uint32* h) override { if (w) *w = 0; if (h) *h = 0; return false; }
		bool GetImageRGBA(int, uint8*, int) override { return false; }
		uint8 GetCurrentBatteryPower() override { return 255; }
		uint32 GetAppID() override { return kAppId; }
		void SetOverlayNotificationPosition(ENotificationPosition) override {}
		bool IsAPICallCompleted(SteamAPICall_t, bool* pbFailed) override { if (pbFailed) *pbFailed = true; return false; }
		ESteamAPICallFailure GetAPICallFailureReason(SteamAPICall_t) override { return k_ESteamAPICallFailureInvalidHandle; }
		bool GetAPICallResult(SteamAPICall_t, void*, int, int, bool* pbFailed) override { if (pbFailed) *pbFailed = true; return false; }
		void RunFrame() override {}
		uint32 GetIPCCallCount() override { return 0; }
		void SetWarningMessageHook(SteamAPIWarningMessageHook_t) override {}
		bool IsOverlayEnabled() override { return false; }
		bool BOverlayNeedsPresent() override { return false; }
		const char* GetSteamUILanguage() override { return Cfg().language.c_str(); }
		bool IsSteamRunningInVR() override { return false; }
		void SetOverlayNotificationInset(int, int) override {}
		bool IsSteamInBigPictureMode() override { return false; }
	};

	class FakeApps : public FakeSteamAppsBase
	{
	public:
		bool BIsSubscribed() override { return true; }
		bool BIsLowViolence() override { return false; }
		bool BIsCybercafe() override { return false; }
		bool BIsVACBanned() override { return false; }
		const char* GetCurrentGameLanguage() override { return Cfg().language.c_str(); }
		const char* GetAvailableGameLanguages() override { return Cfg().language.c_str(); }
		bool BIsSubscribedApp(AppId_t) override { return true; }
		// BBCF's DLC is unlock-only (its files are all in the base depot), so "installed" is safe.
		bool BIsDlcInstalled(AppId_t app) override
		{
			if (FirstTime("dlc" + std::to_string(app)))
				ForceLog("[SteamFree] DLC %u asked: answered installed\n", app);
			return true;
		}
		uint32 GetEarliestPurchaseUnixTime(AppId_t) override { return 0; }
		bool BIsSubscribedFromFreeWeekend() override { return false; }
		int GetDLCCount() override { return 0; }
		int GetAppBuildId() override { return 0; }
		const char* GetLaunchQueryParam(const char*) override { return ""; }   // the mod polls it (replay launch links)
	};

	class FakeRemoteStorage : public FakeSteamRemoteStorageBase
	{
	public:
		// No Steam Cloud: the copy's saves stay in its own Save folder.
		bool IsCloudEnabledForAccount() override { return false; }
		bool IsCloudEnabledForApp() override { return false; }
		int32 GetFileCount() override { return 0; }
		bool FileExists(const char*) override { return false; }
	};

	class FakeUserStats : public FakeSteamUserStatsBase
	{
	public:
		// BBCF asks every frame at boot until UserStatsReceived_t arrives, and does not go on
		// without it (2026-12-28: a boot stuck before the D3D device). Answered as a fresh
		// account: received OK, every stat 0, no achievement; writes are accepted and forgotten.
		bool RequestCurrentStats() override
		{
			if (!Pending(UserStatsReceived_t::k_iCallback))
			{
				UserStatsReceived_t r = {};
				r.m_nGameID = kAppId;
				r.m_eResult = k_EResultOK;
				r.m_steamIDUser = CSteamID(Cfg().id);
				Post(r);
				if (FirstTime("stats"))
					ForceLog("[SteamFree] RequestCurrentStats: answered as a fresh account (UserStatsReceived_t OK)\n");
			}
			return true;
		}
		bool GetStat(const char*, int32* p) override { if (p) *p = 0; return true; }
		bool GetStat(const char*, float* p) override { if (p) *p = 0; return true; }
		bool SetStat(const char*, int32) override { return true; }
		bool SetStat(const char*, float) override { return true; }
		bool GetAchievement(const char*, bool* p) override { if (p) *p = false; return true; }
		bool SetAchievement(const char*) override { return true; }
		bool ClearAchievement(const char*) override { return true; }
		bool StoreStats() override
		{
			if (!Pending(UserStatsStored_t::k_iCallback))
			{
				UserStatsStored_t r = {};
				r.m_nGameID = kAppId;
				r.m_eResult = k_EResultOK;
				Post(r);
			}
			return true;
		}
		SteamAPICall_t FindOrCreateLeaderboard(const char*, ELeaderboardSortMethod, ELeaderboardDisplayType) override { return k_uAPICallInvalid; }
		SteamAPICall_t FindLeaderboard(const char*) override { return k_uAPICallInvalid; }
		SteamAPICall_t DownloadLeaderboardEntries(SteamLeaderboard_t, ELeaderboardDataRequest, int, int) override { return k_uAPICallInvalid; }
		SteamAPICall_t UploadLeaderboardScore(SteamLeaderboard_t, ELeaderboardUploadScoreMethod, int32, const int32*, int) override { return k_uAPICallInvalid; }
		SteamAPICall_t GetNumberOfCurrentPlayers() override { return k_uAPICallInvalid; }
	};

	class FakeMatchmaking : public FakeSteamMatchmakingBase
	{
	public:
		int GetFavoriteGameCount() override { return 0; }
		SteamAPICall_t RequestLobbyList() override { return k_uAPICallInvalid; }
		void AddRequestLobbyListStringFilter(const char*, const char*, ELobbyComparison) override {}
		void AddRequestLobbyListNumericalFilter(const char*, int, ELobbyComparison) override {}
		void AddRequestLobbyListNearValueFilter(const char*, int) override {}
		void AddRequestLobbyListFilterSlotsAvailable(int) override {}
		void AddRequestLobbyListDistanceFilter(ELobbyDistanceFilter) override {}
		void AddRequestLobbyListResultCountFilter(int) override {}
		CSteamID GetLobbyByIndex(int) override { return k_steamIDNil; }
		SteamAPICall_t CreateLobby(ELobbyType, int) override { return k_uAPICallInvalid; }
		SteamAPICall_t JoinLobby(CSteamID) override { return k_uAPICallInvalid; }
		void LeaveLobby(CSteamID) override {}
		int GetNumLobbyMembers(CSteamID) override { return 0; }
		CSteamID GetLobbyMemberByIndex(CSteamID, int) override { return k_steamIDNil; }
		const char* GetLobbyData(CSteamID, const char*) override { return ""; }
		bool SetLobbyData(CSteamID, const char*, const char*) override { return false; }
		const char* GetLobbyMemberData(CSteamID, CSteamID, const char*) override { return ""; }
		void SetLobbyMemberData(CSteamID, const char*, const char*) override {}
		CSteamID GetLobbyOwner(CSteamID) override { return k_steamIDNil; }
		int GetLobbyMemberLimit(CSteamID) override { return 0; }
	};

	class FakeNetworking : public FakeSteamNetworkingBase
	{
	public:
		// Nothing goes out: TestLink (SteamNetworkingWrapper) serves the test peers itself.
		bool SendP2PPacket(CSteamID, const void*, uint32, EP2PSend, int) override { return false; }
		bool IsP2PPacketAvailable(uint32* size, int) override { if (size) *size = 0; return false; }
		bool ReadP2PPacket(void*, uint32, uint32* size, CSteamID*, int) override { if (size) *size = 0; return false; }
		bool AcceptP2PSessionWithUser(CSteamID) override { return false; }
		bool CloseP2PSessionWithUser(CSteamID) override { return false; }
		bool CloseP2PChannelWithUser(CSteamID, int) override { return false; }
		bool GetP2PSessionState(CSteamID, P2PSessionState_t* s) override { if (s) memset(s, 0, sizeof(*s)); return false; }
		bool AllowP2PPacketRelay(bool) override { return true; }
	};

	class FakeController : public FakeSteamControllerBase {};
	class FakeMatchmakingServers : public FakeSteamMatchmakingServersBase {};
	class FakeScreenshots : public FakeSteamScreenshotsBase {};
	class FakeHTTP : public FakeSteamHTTPBase {};
	class FakeUnifiedMessages : public FakeSteamUnifiedMessagesBase {};
	class FakeUGC : public FakeSteamUGCBase {};
	class FakeAppList : public FakeSteamAppListBase {};
	class FakeMusic : public FakeSteamMusicBase {};
	class FakeMusicRemote : public FakeSteamMusicRemoteBase {};
	class FakeHTMLSurface : public FakeSteamHTMLSurfaceBase {};
	class FakeInventory : public FakeSteamInventoryBase {};
	class FakeVideo : public FakeSteamVideoBase {};

	FakeUser g_user;
	FakeFriends g_friends;
	FakeUtils g_utils;
	FakeApps g_apps;
	FakeRemoteStorage g_remoteStorage;
	FakeUserStats g_userStats;
	FakeMatchmaking g_matchmaking;
	FakeMatchmakingServers g_matchmakingServers;
	FakeNetworking g_networking;
	FakeController g_controller;
	FakeScreenshots g_screenshots;
	FakeHTTP g_http;
	FakeUnifiedMessages g_unifiedMessages;
	FakeUGC g_ugc;
	FakeAppList g_appList;
	FakeMusic g_music;
	FakeMusicRemote g_musicRemote;
	FakeHTMLSurface g_htmlSurface;
	FakeInventory g_inventory;
	FakeVideo g_video;

	// The interface the game asks for by version (CSteamAPIContext::Init at 0x407A70 asks for 20,
	// and gives up on the whole context if any is null). Unknown versions: null, logged once.
	void* ByVersion(const char* version, const char* via)
	{
		struct Known { const char* prefix; void* iface; };
		static const Known known[] = {
			{ "SteamUser0", &g_user }, { "SteamFriends0", &g_friends }, { "SteamUtils0", &g_utils },
			{ "SteamMatchMakingServers0", &g_matchmakingServers }, { "SteamMatchMaking0", &g_matchmaking },
			{ "STEAMUSERSTATS_INTERFACE_VERSION", &g_userStats }, { "STEAMAPPS_INTERFACE_VERSION", &g_apps },
			{ "SteamNetworking0", &g_networking }, { "STEAMREMOTESTORAGE_INTERFACE_VERSION", &g_remoteStorage },
			{ "STEAMSCREENSHOTS_INTERFACE_VERSION", &g_screenshots }, { "STEAMHTTP_INTERFACE_VERSION", &g_http },
			{ "STEAMUNIFIEDMESSAGES_INTERFACE_VERSION", &g_unifiedMessages }, { "SteamController0", &g_controller },
			{ "STEAMUGC_INTERFACE_VERSION", &g_ugc }, { "STEAMAPPLIST_INTERFACE_VERSION", &g_appList },
			{ "STEAMMUSICREMOTE_INTERFACE_VERSION", &g_musicRemote }, { "STEAMMUSIC_INTERFACE_VERSION", &g_music },
			{ "STEAMHTMLSURFACE_INTERFACE_VERSION", &g_htmlSurface }, { "STEAMINVENTORY_INTERFACE", &g_inventory },
			{ "STEAMVIDEO_INTERFACE", &g_video },
		};
		const std::string v = version ? version : "";
		for (const Known& k : known)
			if (v.compare(0, strlen(k.prefix), k.prefix) == 0)
			{
				if (FirstTime("iface " + v))
					ForceLog("[SteamFree] %s %s: offline fake\n", via, v.c_str());
				return k.iface;
			}
		if (FirstTime("iface " + v))
			ForceLog("[SteamFree] %s %s: not offered (null)\n", via, v.c_str());
		return nullptr;
	}

	class FakeClient : public FakeSteamClientBase
	{
	public:
		HSteamPipe CreateSteamPipe() override { return 1; }
		bool BReleaseSteamPipe(HSteamPipe) override { return true; }
		HSteamUser ConnectToGlobalUser(HSteamPipe) override { return 1; }
		void ReleaseUser(HSteamPipe, HSteamUser) override {}
		ISteamUser* GetISteamUser(HSteamUser, HSteamPipe, const char* v) override { return (ISteamUser*)ByVersion(v, "GetISteamUser"); }
		ISteamFriends* GetISteamFriends(HSteamUser, HSteamPipe, const char* v) override { return (ISteamFriends*)ByVersion(v, "GetISteamFriends"); }
		ISteamUtils* GetISteamUtils(HSteamPipe, const char* v) override { return (ISteamUtils*)ByVersion(v, "GetISteamUtils"); }
		ISteamMatchmaking* GetISteamMatchmaking(HSteamUser, HSteamPipe, const char* v) override { return (ISteamMatchmaking*)ByVersion(v, "GetISteamMatchmaking"); }
		ISteamMatchmakingServers* GetISteamMatchmakingServers(HSteamUser, HSteamPipe, const char* v) override { return (ISteamMatchmakingServers*)ByVersion(v, "GetISteamMatchmakingServers"); }
		void* GetISteamGenericInterface(HSteamUser, HSteamPipe, const char* v) override { return ByVersion(v, "GetISteamGenericInterface"); }
		ISteamUserStats* GetISteamUserStats(HSteamUser, HSteamPipe, const char* v) override { return (ISteamUserStats*)ByVersion(v, "GetISteamUserStats"); }
		ISteamApps* GetISteamApps(HSteamUser, HSteamPipe, const char* v) override { return (ISteamApps*)ByVersion(v, "GetISteamApps"); }
		ISteamNetworking* GetISteamNetworking(HSteamUser, HSteamPipe, const char* v) override { return (ISteamNetworking*)ByVersion(v, "GetISteamNetworking"); }
		ISteamRemoteStorage* GetISteamRemoteStorage(HSteamUser, HSteamPipe, const char* v) override { return (ISteamRemoteStorage*)ByVersion(v, "GetISteamRemoteStorage"); }
		ISteamScreenshots* GetISteamScreenshots(HSteamUser, HSteamPipe, const char* v) override { return (ISteamScreenshots*)ByVersion(v, "GetISteamScreenshots"); }
		void RunFrame() override {}
		uint32 GetIPCCallCount() override { return 0; }
		void SetWarningMessageHook(SteamAPIWarningMessageHook_t) override {}
		bool BShutdownIfAllPipesClosed() override { return false; }
		ISteamHTTP* GetISteamHTTP(HSteamUser, HSteamPipe, const char* v) override { return (ISteamHTTP*)ByVersion(v, "GetISteamHTTP"); }
		ISteamUnifiedMessages* GetISteamUnifiedMessages(HSteamUser, HSteamPipe, const char* v) override { return (ISteamUnifiedMessages*)ByVersion(v, "GetISteamUnifiedMessages"); }
		ISteamController* GetISteamController(HSteamUser, HSteamPipe, const char* v) override { return (ISteamController*)ByVersion(v, "GetISteamController"); }
		ISteamUGC* GetISteamUGC(HSteamUser, HSteamPipe, const char* v) override { return (ISteamUGC*)ByVersion(v, "GetISteamUGC"); }
		ISteamAppList* GetISteamAppList(HSteamUser, HSteamPipe, const char* v) override { return (ISteamAppList*)ByVersion(v, "GetISteamAppList"); }
		ISteamMusic* GetISteamMusic(HSteamUser, HSteamPipe, const char* v) override { return (ISteamMusic*)ByVersion(v, "GetISteamMusic"); }
		ISteamMusicRemote* GetISteamMusicRemote(HSteamUser, HSteamPipe, const char* v) override { return (ISteamMusicRemote*)ByVersion(v, "GetISteamMusicRemote"); }
		ISteamHTMLSurface* GetISteamHTMLSurface(HSteamUser, HSteamPipe, const char* v) override { return (ISteamHTMLSurface*)ByVersion(v, "GetISteamHTMLSurface"); }
		ISteamInventory* GetISteamInventory(HSteamUser, HSteamPipe, const char* v) override { return (ISteamInventory*)ByVersion(v, "GetISteamInventory"); }
		ISteamVideo* GetISteamVideo(HSteamUser, HSteamPipe, const char* v) override { return (ISteamVideo*)ByVersion(v, "GetISteamVideo"); }
	};
	FakeClient g_client;

	// ---- steam_api.dll's entry points ----------------------------------------------------
	// All __cdecl (S_CALLTYPE), like the real ones.

	void Once(const char* what, const char* how)
	{
		if (FirstTime(std::string("api ") + what))
			ForceLog("[SteamFree] %s: %s\n", what, how);
	}

	// CCallbackBase: vtable, uint8 m_nCallbackFlags (+4), int m_iCallback (+8). Kept as the real
	// steam_api keeps them, so the objects' own Register/Unregister logic stays consistent.
	void SetCallbackFlags(CCallbackBase* cb, bool registered, int id)
	{
		if (!cb) return;
		uint8* flags = reinterpret_cast<uint8*>(cb) + 4;
		*flags = registered ? (uint8)(*flags | 1) : (uint8)(*flags & ~1);
		if (registered)
			*reinterpret_cast<int*>(reinterpret_cast<uint8*>(cb) + 8) = id;
	}

	bool __cdecl Fake_InitSafe() { return SteamFree::Init(); }
	void __cdecl Fake_Shutdown() { Once("SteamAPI_Shutdown", "nothing to shut down"); g_initialized = false; }
	void __cdecl Fake_RegisterCallback(CCallbackBase* cb, int id)
	{
		SetCallbackFlags(cb, true, id);
		{
			std::lock_guard<std::mutex> lock(g_cbMutex);
			auto& list = g_callbacks[id];
			if (std::find(list.begin(), list.end(), cb) == list.end())
				list.push_back(cb);
		}
		if (FirstTime("cb " + std::to_string(id)))
			LOG(2, "[SteamFree] callback %d registered (never fires)\n", id);
	}
	void __cdecl Fake_UnregisterCallback(CCallbackBase* cb)
	{
		SetCallbackFlags(cb, false, 0);
		std::lock_guard<std::mutex> lock(g_cbMutex);
		for (auto& kv : g_callbacks)
			kv.second.erase(std::remove(kv.second.begin(), kv.second.end(), cb), kv.second.end());
	}
	HSteamUser __cdecl Fake_GetHSteamUser() { return g_initialized ? 1 : 0; }
	HSteamPipe __cdecl Fake_GetHSteamPipe() { return g_initialized ? 1 : 0; }
	void __cdecl Fake_SetMiniDumpComment(const char*) { Once("SteamAPI_SetMiniDumpComment", "ignored"); }
	void __cdecl Fake_WriteMiniDump(uint32 code, void*, uint32)
	{
		ForceLog("[SteamFree] SteamAPI_WriteMiniDump(0x%08X): not written (the mod's own crash capture runs)\n", code);
	}
	void* __cdecl Fake_CreateInterface(const char* version)
	{
		if (version && strncmp(version, "SteamClient", 11) == 0)
		{
			if (FirstTime(std::string("ci ") + version))
				ForceLog("[SteamFree] SteamInternal_CreateInterface %s: offline fake client\n", version);
			return &g_client;
		}
		if (FirstTime(std::string("ci ") + (version ? version : "")))
			ForceLog("[SteamFree] SteamInternal_CreateInterface %s: not offered (null)\n", version ? version : "<null>");
		return nullptr;
	}
	// { init callback, counter, CSteamAPIContext }: as steam_api's, but with our own counter, so the
	// game's context (re)initialises from the fake client once SteamAPI_Init "succeeded".
	void* __cdecl Fake_ContextInit(void* data)
	{
		struct Data { void(__cdecl* init)(void*); uintptr_t counter; };
		Data* d = static_cast<Data*>(data);
		if (d && d->counter != g_contextCounter)
		{
			d->init(reinterpret_cast<uintptr_t*>(d) + 2);
			d->counter = g_contextCounter;
		}
		return reinterpret_cast<uintptr_t*>(d) + 2;
	}
	ISteamClient* __cdecl Fake_SteamClient() { Once("SteamClient", "offline fake client"); return &g_client; }
	bool __cdecl Fake_IsSteamRunning() { Once("SteamAPI_IsSteamRunning", "false"); return false; }
	bool __cdecl Fake_RestartAppIfNecessary(uint32) { Once("SteamAPI_RestartAppIfNecessary", "false"); return false; }
	const char* __cdecl Fake_GetSteamInstallPath() { Once("SteamAPI_GetSteamInstallPath", "\"\""); return ""; }
	void __cdecl Fake_ReleaseCurrentThreadMemory() {}
	// cdecl: the caller pops the arguments, so one no-op serves any signature.
	void __cdecl Fake_SetBreakpadAppID() { Once("SteamAPI_SetBreakpadAppID", "ignored"); }
	void __cdecl Fake_SetTryCatchCallbacks() { Once("SteamAPI_SetTryCatchCallbacks", "ignored"); }
	void __cdecl Fake_UseBreakpadCrashHandler() { Once("SteamAPI_UseBreakpadCrashHandler", "ignored"); }
	int __cdecl Fake_GameServer() { SteamFree::Unexpected("SteamGameServer_* / SteamInternal_GameServer_Init"); return 0; }

	struct ApiFake { const char* name; void* fake; };
	const ApiFake kApiFakes[] = {
		{ "SteamAPI_Init", (void*)&SteamFree::Init },
		{ "SteamAPI_InitSafe", (void*)&Fake_InitSafe },
		{ "SteamAPI_Shutdown", (void*)&Fake_Shutdown },
		{ "SteamAPI_RunCallbacks", (void*)&SteamFree::RunCallbacks },
		{ "SteamAPI_RegisterCallback", (void*)&Fake_RegisterCallback },
		{ "SteamAPI_UnregisterCallback", (void*)&Fake_UnregisterCallback },
		{ "SteamAPI_RegisterCallResult", (void*)&SteamFree::RegisterCallResult },
		{ "SteamAPI_UnregisterCallResult", (void*)&SteamFree::UnregisterCallResult },
		{ "SteamAPI_GetHSteamUser", (void*)&Fake_GetHSteamUser },
		{ "SteamAPI_GetHSteamPipe", (void*)&Fake_GetHSteamPipe },
		{ "SteamAPI_SetMiniDumpComment", (void*)&Fake_SetMiniDumpComment },
		{ "SteamAPI_WriteMiniDump", (void*)&Fake_WriteMiniDump },
		{ "SteamInternal_CreateInterface", (void*)&Fake_CreateInterface },
		{ "SteamInternal_ContextInit", (void*)&Fake_ContextInit },
		{ "SteamClient", (void*)&Fake_SteamClient },
		{ "SteamAPI_IsSteamRunning", (void*)&Fake_IsSteamRunning },
		{ "SteamAPI_RestartAppIfNecessary", (void*)&Fake_RestartAppIfNecessary },
		{ "SteamAPI_GetSteamInstallPath", (void*)&Fake_GetSteamInstallPath },
		{ "SteamAPI_ReleaseCurrentThreadMemory", (void*)&Fake_ReleaseCurrentThreadMemory },
		{ "SteamAPI_SetBreakpadAppID", (void*)&Fake_SetBreakpadAppID },
		{ "SteamAPI_SetTryCatchCallbacks", (void*)&Fake_SetTryCatchCallbacks },
		{ "SteamAPI_UseBreakpadCrashHandler", (void*)&Fake_UseBreakpadCrashHandler },
		{ "SteamInternal_GameServer_Init", (void*)&Fake_GameServer },
		{ "SteamGameServer_InitSafe", (void*)&Fake_GameServer },
		{ "SteamGameServer_Shutdown", (void*)&Fake_GameServer },
		{ "SteamGameServer_RunCallbacks", (void*)&Fake_GameServer },
		{ "SteamGameServer_GetHSteamPipe", (void*)&Fake_GameServer },
		{ "SteamGameServer_GetHSteamUser", (void*)&Fake_GameServer },
		{ "SteamGameServer_BSecure", (void*)&Fake_GameServer },
		{ "SteamGameServer_GetIPCCallCount", (void*)&Fake_GameServer },
	};

	// ---- the Steam client's DLLs stay out -------------------------------------------------
	// steam_api.dll reaches the Steam client only through steamclient.dll (loaded by the real
	// SteamAPI_Init). Refusing it, and the overlay, means nothing in this process can talk to Steam.
	typedef HMODULE(WINAPI* LoadLibraryExW_t)(LPCWSTR, HANDLE, DWORD);
	LoadLibraryExW_t orig_LoadLibraryExW = nullptr;
	HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
	{
		if (name)
		{
			const wchar_t* base = name;
			for (const wchar_t* p = name; *p; ++p)
				if (*p == L'\\' || *p == L'/') base = p + 1;
			static const wchar_t* const blocked[] = { L"steamclient.dll", L"steamclient64.dll", L"gameoverlayrenderer.dll",
				L"tier0_s.dll", L"vstdlib_s.dll", L"steam.dll", L"crashhandler.dll" };
			for (const wchar_t* b : blocked)
				if (_wcsicmp(base, b) == 0)
				{
					ForceLog("[SteamFree] kept a Steam client DLL out of the process: %S\n", name);
					SetLastError(ERROR_MOD_NOT_FOUND);
					return nullptr;
				}
		}
		return orig_LoadLibraryExW(name, file, flags);
	}

	// ---- nothing leaves this PC ------------------------------------------------------------
	// The game's own server (Arc System Works' profile/tus login) and every web request of the mod
	// fail as "no such host"; 127.0.0.1 (TestLink, a local replay server) still works.
	void Blocked(const std::string& what)
	{
		if (FirstTime("net " + what))
			ForceLog("[SteamFree] refused a connection off this PC: %s\n", what.c_str());
	}

	bool LoopbackName(const std::string& host)
	{
		std::string h;
		for (char c : host) h += (char)tolower((unsigned char)c);
		if (!h.empty() && h.front() == '[') h = h.substr(1, h.find(']') - 1);
		return h == "localhost" || h == "::1" || h.compare(0, 4, "127.") == 0;
	}
	std::string Narrow(const wchar_t* w)
	{
		std::string s;
		if (w) for (; *w; ++w) s += (*w < 128) ? (char)*w : '?';
		return s;
	}
	bool LoopbackAddr(const sockaddr* a)
	{
		if (!a) return true;
		if (a->sa_family == AF_INET)
			return (ntohl(((const sockaddr_in*)a)->sin_addr.s_addr) >> 24) == 127;
		if (a->sa_family == AF_INET6)
		{
			const in6_addr& x = ((const sockaddr_in6*)a)->sin6_addr;
			static const in6_addr loop = IN6ADDR_LOOPBACK_INIT;
			if (memcmp(&x, &loop, sizeof(x)) == 0) return true;
			// v4-mapped 127.x
			static const uint8 mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
			return memcmp(x.s6_addr, mapped, 12) == 0 && x.s6_addr[12] == 127;
		}
		return true;   // not IP (no internet)
	}
	std::string AddrText(const sockaddr* a)
	{
		char text[64] = "?";
		if (a && a->sa_family == AF_INET) inet_ntop(AF_INET, &((const sockaddr_in*)a)->sin_addr, text, sizeof(text));
		if (a && a->sa_family == AF_INET6) inet_ntop(AF_INET6, &((const sockaddr_in6*)a)->sin6_addr, text, sizeof(text));
		return text;
	}
	std::string UrlHost(const std::string& url)
	{
		size_t at = url.find("://");
		at = at == std::string::npos ? 0 : at + 3;
		size_t end = url.find_first_of("/?#", at);
		std::string host = url.substr(at, end == std::string::npos ? std::string::npos : end - at);
		const size_t cred = host.rfind('@');
		if (cred != std::string::npos) host = host.substr(cred + 1);
		if (!host.empty() && host[0] != '[')
		{
			const size_t colon = host.find(':');
			if (colon != std::string::npos) host = host.substr(0, colon);
		}
		return host;
	}

	typedef INT(WSAAPI* getaddrinfo_t)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
	typedef INT(WSAAPI* GetAddrInfoW_t)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
	typedef INT(WSAAPI* GetAddrInfoExW_t)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*, timeval*, LPOVERLAPPED, LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
	typedef hostent* (WSAAPI* gethostbyname_t)(const char*);
	typedef int (WSAAPI* connect_t)(SOCKET, const sockaddr*, int);
	typedef int (WSAAPI* WSAConnect_t)(SOCKET, const sockaddr*, int, LPWSABUF, LPWSABUF, LPQOS, LPQOS);
	typedef int (WSAAPI* sendto_t)(SOCKET, const char*, int, int, const sockaddr*, int);
	typedef int (WSAAPI* WSASendTo_t)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
	typedef void* (WINAPI* WinHttpConnect_t)(void*, LPCWSTR, WORD, DWORD);
	typedef void* (WINAPI* InternetConnectW_t)(void*, LPCWSTR, WORD, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD_PTR);
	typedef void* (WINAPI* InternetConnectA_t)(void*, LPCSTR, WORD, LPCSTR, LPCSTR, DWORD, DWORD, DWORD_PTR);
	typedef void* (WINAPI* InternetOpenUrlW_t)(void*, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD_PTR);
	typedef void* (WINAPI* InternetOpenUrlA_t)(void*, LPCSTR, LPCSTR, DWORD, DWORD, DWORD_PTR);

	getaddrinfo_t orig_getaddrinfo; GetAddrInfoW_t orig_GetAddrInfoW; GetAddrInfoExW_t orig_GetAddrInfoExW;
	gethostbyname_t orig_gethostbyname; connect_t orig_connect; WSAConnect_t orig_WSAConnect;
	sendto_t orig_sendto; WSASendTo_t orig_WSASendTo; WinHttpConnect_t orig_WinHttpConnect;
	InternetConnectW_t orig_InternetConnectW; InternetConnectA_t orig_InternetConnectA;
	InternetOpenUrlW_t orig_InternetOpenUrlW; InternetOpenUrlA_t orig_InternetOpenUrlA;

	constexpr DWORD kNameNotResolved = 12007;   // ERROR_INTERNET_NAME_NOT_RESOLVED = ERROR_WINHTTP_NAME_NOT_RESOLVED

	INT WSAAPI Hook_getaddrinfo(PCSTR node, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* res)
	{
		if (node && !LoopbackName(node)) { Blocked(std::string("resolve ") + node); if (res) *res = nullptr; return WSAHOST_NOT_FOUND; }
		return orig_getaddrinfo(node, service, hints, res);
	}
	INT WSAAPI Hook_GetAddrInfoW(PCWSTR node, PCWSTR service, const ADDRINFOW* hints, PADDRINFOW* res)
	{
		if (node && !LoopbackName(Narrow(node))) { Blocked("resolve " + Narrow(node)); if (res) *res = nullptr; return WSAHOST_NOT_FOUND; }
		return orig_GetAddrInfoW(node, service, hints, res);
	}
	INT WSAAPI Hook_GetAddrInfoExW(PCWSTR node, PCWSTR service, DWORD ns, LPGUID id, const ADDRINFOEXW* hints, PADDRINFOEXW* res,
		timeval* timeout, LPOVERLAPPED ov, LPLOOKUPSERVICE_COMPLETION_ROUTINE done, LPHANDLE handle)
	{
		if (node && !LoopbackName(Narrow(node))) { Blocked("resolve " + Narrow(node)); if (res) *res = nullptr; return WSAHOST_NOT_FOUND; }
		return orig_GetAddrInfoExW(node, service, ns, id, hints, res, timeout, ov, done, handle);
	}
	hostent* WSAAPI Hook_gethostbyname(const char* name)
	{
		if (name && !LoopbackName(name)) { Blocked(std::string("resolve ") + name); WSASetLastError(WSAHOST_NOT_FOUND); return nullptr; }
		return orig_gethostbyname(name);
	}
	int WSAAPI Hook_connect(SOCKET s, const sockaddr* a, int len)
	{
		if (!LoopbackAddr(a)) { Blocked("connect " + AddrText(a)); WSASetLastError(WSAENETUNREACH); return SOCKET_ERROR; }
		return orig_connect(s, a, len);
	}
	int WSAAPI Hook_WSAConnect(SOCKET s, const sockaddr* a, int len, LPWSABUF c, LPWSABUF cl, LPQOS q, LPQOS g)
	{
		if (!LoopbackAddr(a)) { Blocked("connect " + AddrText(a)); WSASetLastError(WSAENETUNREACH); return SOCKET_ERROR; }
		return orig_WSAConnect(s, a, len, c, cl, q, g);
	}
	int WSAAPI Hook_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen)
	{
		if (to && !LoopbackAddr(to)) { Blocked("send to " + AddrText(to)); WSASetLastError(WSAENETUNREACH); return SOCKET_ERROR; }
		return orig_sendto(s, buf, len, flags, to, tolen);
	}
	int WSAAPI Hook_WSASendTo(SOCKET s, LPWSABUF b, DWORD n, LPDWORD sent, DWORD flags, const sockaddr* to, int tolen,
		LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE done)
	{
		if (to && !LoopbackAddr(to)) { Blocked("send to " + AddrText(to)); WSASetLastError(WSAENETUNREACH); return SOCKET_ERROR; }
		return orig_WSASendTo(s, b, n, sent, flags, to, tolen, ov, done);
	}
	void* WINAPI Hook_WinHttpConnect(void* session, LPCWSTR server, WORD port, DWORD reserved)
	{
		if (server && !LoopbackName(Narrow(server))) { Blocked("http " + Narrow(server)); SetLastError(kNameNotResolved); return nullptr; }
		return orig_WinHttpConnect(session, server, port, reserved);
	}
	void* WINAPI Hook_InternetConnectW(void* h, LPCWSTR server, WORD port, LPCWSTR user, LPCWSTR pass, DWORD service, DWORD flags, DWORD_PTR ctx)
	{
		if (server && !LoopbackName(Narrow(server))) { Blocked("http " + Narrow(server)); SetLastError(kNameNotResolved); return nullptr; }
		return orig_InternetConnectW(h, server, port, user, pass, service, flags, ctx);
	}
	void* WINAPI Hook_InternetConnectA(void* h, LPCSTR server, WORD port, LPCSTR user, LPCSTR pass, DWORD service, DWORD flags, DWORD_PTR ctx)
	{
		if (server && !LoopbackName(server)) { Blocked(std::string("http ") + server); SetLastError(kNameNotResolved); return nullptr; }
		return orig_InternetConnectA(h, server, port, user, pass, service, flags, ctx);
	}
	void* WINAPI Hook_InternetOpenUrlW(void* h, LPCWSTR url, LPCWSTR headers, DWORD len, DWORD flags, DWORD_PTR ctx)
	{
		const std::string host = UrlHost(Narrow(url));
		if (url && !LoopbackName(host)) { Blocked("http " + host); SetLastError(kNameNotResolved); return nullptr; }
		return orig_InternetOpenUrlW(h, url, headers, len, flags, ctx);
	}
	void* WINAPI Hook_InternetOpenUrlA(void* h, LPCSTR url, LPCSTR headers, DWORD len, DWORD flags, DWORD_PTR ctx)
	{
		const std::string host = UrlHost(url ? url : "");
		if (url && !LoopbackName(host)) { Blocked("http " + host); SetLastError(kNameNotResolved); return nullptr; }
		return orig_InternetOpenUrlA(h, url, headers, len, flags, ctx);
	}

	int g_detoursOk = 0, g_detoursFailed = 0;
	std::string g_failures;

	template <typename T>
	void Detour(const char* module, const char* name, void* hook, T* orig)
	{
		HMODULE m = GetModuleHandleA(module);
		PBYTE target = m ? (PBYTE)GetProcAddress(m, name) : nullptr;
		if (!target)
		{
			// winhttp / wininet are static imports of the mod, so they are loaded; a missing one is a failure
			++g_detoursFailed;
			g_failures += std::string(" ") + module + "!" + name;
			return;
		}
		PBYTE trampoline = (PBYTE)DetourFunction(target, (PBYTE)hook);
		if (!trampoline) { ++g_detoursFailed; g_failures += std::string(" ") + module + "!" + name; return; }
		++g_detoursOk;
		if (orig) *orig = (T)trampoline;
	}
}

namespace SteamFree
{
	bool Active() { return Cfg().active; }

	void Unexpected(const char* what)
	{
		ForceLog("[SteamFree] unexpected call %s (answered offline: 0 / false / empty)\n", what);
	}

	bool __cdecl Init()
	{
		if (!g_initialized.exchange(true))
		{
			++g_contextCounter;
			ForceLog("[SteamFree] SteamAPI_Init: offline fake (the real one is never called); account %llu \"%s\", "
				"not logged on, language %s\n", (unsigned long long)Cfg().id, Cfg().name.c_str(), Cfg().language.c_str());
		}
		return true;
	}

	// Runs the posted callbacks (stats received / stored). API calls never complete: every one
	// was answered k_uAPICallInvalid.
	void __cdecl RunCallbacks()
	{
		std::vector<std::pair<int, std::vector<uint8>>> due;
		{
			std::lock_guard<std::mutex> lock(g_cbMutex);
			due.swap(g_pending);
		}
		for (auto& d : due)
		{
			std::vector<CCallbackBase*> targets;
			{
				std::lock_guard<std::mutex> lock(g_cbMutex);
				auto it = g_callbacks.find(d.first);
				if (it != g_callbacks.end()) targets = it->second;
			}
			for (CCallbackBase* cb : targets)
			{
				// still registered (a callback may unregister another)
				bool live = false;
				{
					std::lock_guard<std::mutex> lock(g_cbMutex);
					auto& list = g_callbacks[d.first];
					live = std::find(list.begin(), list.end(), cb) != list.end();
				}
				if (live)
					cb->Run(d.second.data());
			}
		}
	}

	void __cdecl RegisterCallResult(CCallbackBase*, unsigned long long apiCall)
	{
		if (apiCall != k_uAPICallInvalid && FirstTime("cr " + std::to_string(apiCall)))
			ForceLog("[SteamFree] call result registered for call %llu (never completes)\n", apiCall);
	}
	void __cdecl UnregisterCallResult(CCallbackBase*, unsigned long long) {}

	bool Install(const Route* routes, int count)
	{
		if (!Active())
			return false;
		static bool s_done = false;
		if (s_done)
			return true;
		s_done = true;

		HMODULE api = GetModuleHandleA("steam_api.dll");
		int routed = 0, faked = 0, missing = 0;
		std::string missingNames;
		if (api)
		{
			for (const ApiFake& f : kApiFakes)
			{
				void* target = f.fake;
				for (int i = 0; i < count; ++i)
					if (strcmp(routes[i].exportName, f.name) == 0)
						target = routes[i].target;
				PBYTE address = (PBYTE)GetProcAddress(api, f.name);
				if (!address) { ++missing; missingNames += std::string(" ") + f.name; continue; }
				if (!DetourFunction(address, (PBYTE)target)) { ++g_detoursFailed; g_failures += std::string(" ") + f.name; continue; }
				(target == f.fake ? faked : routed)++;
			}
		}

		Detour("KernelBase.dll", "LoadLibraryExW", (void*)&Hook_LoadLibraryExW, &orig_LoadLibraryExW);
		Detour("ws2_32.dll", "getaddrinfo", (void*)&Hook_getaddrinfo, &orig_getaddrinfo);
		Detour("ws2_32.dll", "GetAddrInfoW", (void*)&Hook_GetAddrInfoW, &orig_GetAddrInfoW);
		Detour("ws2_32.dll", "GetAddrInfoExW", (void*)&Hook_GetAddrInfoExW, &orig_GetAddrInfoExW);
		Detour("ws2_32.dll", "gethostbyname", (void*)&Hook_gethostbyname, &orig_gethostbyname);
		Detour("ws2_32.dll", "connect", (void*)&Hook_connect, &orig_connect);
		Detour("ws2_32.dll", "WSAConnect", (void*)&Hook_WSAConnect, &orig_WSAConnect);
		Detour("ws2_32.dll", "sendto", (void*)&Hook_sendto, &orig_sendto);
		Detour("ws2_32.dll", "WSASendTo", (void*)&Hook_WSASendTo, &orig_WSASendTo);
		Detour("winhttp.dll", "WinHttpConnect", (void*)&Hook_WinHttpConnect, &orig_WinHttpConnect);
		Detour("wininet.dll", "InternetConnectW", (void*)&Hook_InternetConnectW, &orig_InternetConnectW);
		Detour("wininet.dll", "InternetConnectA", (void*)&Hook_InternetConnectA, &orig_InternetConnectA);
		Detour("wininet.dll", "InternetOpenUrlW", (void*)&Hook_InternetOpenUrlW, &orig_InternetOpenUrlW);
		Detour("wininet.dll", "InternetOpenUrlA", (void*)&Hook_InternetOpenUrlA, &orig_InternetOpenUrlA);

		char text[1024];
		snprintf(text, sizeof(text),
			"[SteamFree] STEAM-FREE copy: account %llu \"%s\"; steam_api.dll %s: %d entry points faked, %d routed to the mod's hooks%s%s; "
			"Steam client DLLs blocked, connections off this PC refused (%d detours OK, %d FAILED%s)",
			(unsigned long long)Cfg().id, Cfg().name.c_str(), api ? "loaded" : "NOT LOADED", faked, routed,
			missing ? ", not exported:" : "", missingNames.c_str(), g_detoursOk, g_detoursFailed, g_failures.c_str());
		g_installSummary = text;
		ForceLog("%s\n", text);
		return api != nullptr && g_detoursFailed == 0;
	}

	void LogStatus()
	{
		if (Active())
			ForceLog("%s\n", g_installSummary.empty() ? "[SteamFree] opted in but NOT installed" : g_installSummary.c_str());
	}
}
#endif
