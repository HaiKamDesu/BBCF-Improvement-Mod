#include "NetworkSquareColorWindow.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/Room/RoomMemberEntry.h"
#include "Network/TestLink.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Widget/LabUi.h"

#include <imgui_internal.h> // ShadeVertsLinearColorGradientKeepAlpha

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

namespace
{
	// Tadatys BBCF-Ghidra lists static_NetUserData at 0x008AD0C0, and existing
	// ranked probes in this repo read it as moduleBase + 0x008AD0C0.
	constexpr uintptr_t kNetworkUserDataRva = 0x008AD0C0;
	constexpr uintptr_t kOldNetworkUserDataRva = 0x004AD0C0;
	constexpr uintptr_t kRankedNetworkStructRva = 0x008F7958;
	constexpr uintptr_t kMainMenuRva = 0x00E8C044;
	constexpr uintptr_t kNetUserDataNetColorOffset = 0x0194;
	constexpr uintptr_t kNetUserDataNetColorCounterOffset = 0x0195;
	constexpr uint8_t kRankUpThreshold = 60;
	constexpr uint8_t kRankDownThreshold = 40;
	constexpr uint8_t kRankChangeResetCounter = 50;
	constexpr int kMaxRoomMembers = 8;
	constexpr int kMaxSubMenus = 0x10;
	constexpr int kMaxMenuItems = 0x18;

	struct NetColorDefinition
	{
		uint8_t value;
		const char* displayName;
		ImVec4 color;
	};

	// Central edit point for network square rank names and colors.
	// Values come from BBCF netcolor bytes; names/colors are UI labels here.
	const NetColorDefinition kNetColors[] = {
		{ 0, "White",  ImVec4(231.0f / 255.0f, 231.0f / 255.0f, 227.0f / 255.0f, 1.0f) },
		{ 1, "Pink",   ImVec4(250.0f / 255.0f,  72.0f / 255.0f, 155.0f / 255.0f, 1.0f) },
		{ 2, "Orange", ImVec4(241.0f / 255.0f,  86.0f / 255.0f,   2.0f / 255.0f, 1.0f) },
		{ 3, "Yellow", ImVec4(245.0f / 255.0f, 213.0f / 255.0f,   0.0f / 255.0f, 1.0f) },
		{ 4, "Lime",   ImVec4(68.0f / 255.0f, 247.0f / 255.0f,  12.0f / 255.0f, 1.0f) },
		{ 5, "Green",  ImVec4(41.0f / 255.0f, 156.0f / 255.0f,  12.0f / 255.0f, 1.0f) },
		{ 6, "Blue",   ImVec4(14.0f / 255.0f,  85.0f / 255.0f, 214.0f / 255.0f, 1.0f) },
		{ 7, "Teal",   ImVec4(12.0f / 255.0f, 188.0f / 255.0f, 205.0f / 255.0f, 1.0f) },
		{ 8, "Black",  ImVec4(0.03f, 0.03f, 0.03f, 1.0f) },
	};

	struct NetworkSquareColorState
	{
		bool localColorAvailable = false;
		bool localCounterAvailable = false;
		uint8_t localColor = 0;
		uint8_t localCounter = 0;
		bool opponentAvailable = false;
		uint8_t opponentColor = 0;
		const char* localUnavailableReason = "not_read";
	};

	struct NetworkStateLite
	{
		int state = -1;
		int state1 = -1;
	};

	struct MenuItemLite
	{
		int action;
		char id[0x20];
		char title[0x20];
	};
	static_assert(sizeof(MenuItemLite) == 68, "MenuItemLite size mismatch");

	struct SubMenuLite
	{
		int pad00;
		int pad04;
		char id[0x20];
		char title[0x20];
		int itemCount;
		int itemIndex;
		MenuItemLite items[kMaxMenuItems];
	};
	static_assert(sizeof(SubMenuLite) == 1712, "SubMenuLite size mismatch");

	struct MainMenuLite
	{
		char pad0000[0x54];
		int menuLevel;
		char pad0058[0x0C];
		int state;
		char pad0068[8];
		SubMenuLite subMenus[kMaxSubMenus];
		int pad6B70;
		int subMenuIndex;
	};

	struct MainMenuSnapshot
	{
		bool valid = false;
		int state = 0;
		int subMenuIndex = -1;
		std::string subMenuTitle;
		std::string itemTitle;
	};

	const NetColorDefinition* FindNetColor(uint8_t value)
	{
		for (const auto& color : kNetColors)
		{
			if (color.value == value)
			{
				return &color;
			}
		}
		return nullptr;
	}

	std::string NetColorName(uint8_t value)
	{
		const NetColorDefinition* const color = FindNetColor(value);
		if (color)
		{
			return color->displayName;
		}
		return FormatText(L("Unknown (%u)").c_str(), static_cast<unsigned int>(value));
	}

	bool IsRankedColor(uint8_t value)
	{
		return value >= 1 && value <= 7;
	}

	void FormatBytes(const uint8_t* ptr, size_t count, char* out, size_t outSize)
	{
		if (!out || outSize == 0)
		{
			return;
		}

		out[0] = '\0';
		if (!ptr || IsBadReadPtr(ptr, count))
		{
			std::snprintf(out, outSize, "unreadable");
			return;
		}

		size_t used = 0;
		for (size_t i = 0; i < count && used + 4 < outSize; ++i)
		{
			const int written = std::snprintf(out + used, outSize - used, "%02X%s",
				static_cast<unsigned int>(ptr[i]),
				(i + 1 < count) ? " " : "");
			if (written <= 0)
			{
				break;
			}
			used += static_cast<size_t>(written);
		}
	}

	std::string ReadFixedString(const char* text, size_t capacity)
	{
		if (!text || capacity == 0)
		{
			return {};
		}

		size_t len = 0;
		while (len < capacity && text[len] != '\0')
		{
			++len;
		}

		return std::string(text, len);
	}

	std::string ToUpperCopy(const std::string& value)
	{
		std::string upper = value;
		std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) {
			return static_cast<char>(std::toupper(c));
		});
		return upper;
	}

	bool ContainsToken(const std::string& value, const char* token)
	{
		if (!token)
		{
			return false;
		}

		return ToUpperCopy(value).find(token) != std::string::npos;
	}

	bool CaptureMainMenuSnapshot(MainMenuSnapshot* outSnapshot)
	{
		if (!outSnapshot)
		{
			return false;
		}

		*outSnapshot = {};
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		MainMenuLite* const mainMenu = reinterpret_cast<MainMenuLite*>(moduleBase + kMainMenuRva);
		if (IsBadReadPtr(mainMenu, sizeof(MainMenuLite)))
		{
			return false;
		}

		if (mainMenu->subMenuIndex < 0 || mainMenu->subMenuIndex >= kMaxSubMenus)
		{
			return false;
		}

		const SubMenuLite& subMenu = mainMenu->subMenus[mainMenu->subMenuIndex];
		if (subMenu.itemCount < 0 || subMenu.itemCount > kMaxMenuItems)
		{
			return false;
		}

		outSnapshot->valid = true;
		outSnapshot->state = mainMenu->state;
		outSnapshot->subMenuIndex = mainMenu->subMenuIndex;
		outSnapshot->subMenuTitle = ReadFixedString(subMenu.title, sizeof(subMenu.title));
		if (subMenu.itemIndex >= 0 && subMenu.itemIndex < subMenu.itemCount)
		{
			outSnapshot->itemTitle = ReadFixedString(subMenu.items[subMenu.itemIndex].title, sizeof(subMenu.items[subMenu.itemIndex].title));
		}

		return true;
	}

	bool ReadNetworkStateLite(NetworkStateLite* outState)
	{
		if (!outState)
		{
			return false;
		}

		*outState = {};
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (IsBadReadPtr(network, 8))
		{
			return false;
		}

		outState->state = *reinterpret_cast<const int*>(network + 0x00);
		outState->state1 = *reinterpret_cast<const int*>(network + 0x04);
		return true;
	}

	bool TryReadStaticNetColor(uintptr_t rva, uint8_t* outColor, uint8_t* outCounter)
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		const uint8_t* const netUserData = reinterpret_cast<const uint8_t*>(moduleBase + rva);
		if (IsBadReadPtr(netUserData + kNetUserDataNetColorOffset, 2))
		{
			return false;
		}

		if (outColor)
		{
			*outColor = netUserData[kNetUserDataNetColorOffset];
		}
		if (outCounter)
		{
			*outCounter = netUserData[kNetUserDataNetColorCounterOffset];
		}
		return true;
	}

	uint64_t ReadStaticNetUserSteamId()
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return 0;
		}

		const uint64_t* const steamId = reinterpret_cast<const uint64_t*>(moduleBase + kNetworkUserDataRva);
		if (IsBadReadPtr(steamId, sizeof(uint64_t)))
		{
			return 0;
		}

		return *steamId;
	}

	uint64_t GetLocalSteamId()
	{
		return ReadStaticNetUserSteamId();
	}

	bool IsRoomReadable()
	{
		if (!g_gameVals.pRoom || IsBadReadPtr(g_gameVals.pRoom, offsetof(Room, member1)))
		{
			return false;
		}

		if (g_gameVals.pRoom->roomStatus != RoomStatus_Functional)
		{
			return false;
		}

		return !IsBadReadPtr(g_gameVals.pRoom, sizeof(Room));
	}

	const RoomMemberEntry* FindLocalRoomMemberEntry()
	{
		const uint64_t localSteamId = GetLocalSteamId();
		if (localSteamId == 0 || !IsRoomReadable())
		{
			return nullptr;
		}

		for (int i = 0; i < kMaxRoomMembers; ++i)
		{
			const RoomMemberEntry* const member =
				reinterpret_cast<const RoomMemberEntry*>(reinterpret_cast<const uint8_t*>(&g_gameVals.pRoom->member1) + (i * sizeof(RoomMemberEntry)));
			if (!member || IsBadReadPtr(member, sizeof(RoomMemberEntry)) || member->steamId == 0)
			{
				continue;
			}

			if (member->steamId == localSteamId)
			{
				return member;
			}
		}

		return nullptr;
	}

	bool TryReadLocalRoomNetColor(NetworkSquareColorState* outState)
	{
		if (!outState || !IsRoomReadable())
		{
			return false;
		}

		const RoomMemberEntry* const local = FindLocalRoomMemberEntry();
		if (!local || IsBadReadPtr(local, sizeof(RoomMemberEntry)) || local->steamId == 0)
		{
			return false;
		}

		outState->localColor = local->netcolor;
		outState->localColorAvailable = true;
		outState->localUnavailableReason = "counter_unavailable_room_fallback";
		return true;
	}

	bool TryReadLocalNetColor(NetworkSquareColorState* outState)
	{
		if (!outState)
		{
			return false;
		}

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		uint8_t color = 0;
		uint8_t counter = 0;
		if (!TryReadStaticNetColor(kNetworkUserDataRva, &color, &counter))
		{
			outState->localUnavailableReason = "static_netuserdata_unreadable";
			if (TryReadLocalRoomNetColor(outState))
			{
				return true;
			}
			return false;
		}

		outState->localColor = color;
		outState->localCounter = counter;
		outState->localColorAvailable = true;
		outState->localCounterAvailable = true;
		outState->localUnavailableReason = "available_static_netuserdata";
		return true;
	}

	void TryReadOpponentNetColor(NetworkSquareColorState* state)
	{
		if (!state || !g_interfaces.pRoomManager || !g_interfaces.pRoomManager->IsRoomFunctional())
		{
			return;
		}

		const std::vector<const RoomMemberEntry*> opponents =
			g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch();
		for (const RoomMemberEntry* opponent : opponents)
		{
			if (!opponent || IsBadReadPtr(opponent, sizeof(RoomMemberEntry)) || opponent->steamId == 0)
			{
				continue;
			}

			state->opponentColor = opponent->netcolor;
			state->opponentAvailable = true;
			return;
		}
	}

	NetworkSquareColorState CaptureNetworkSquareColorState()
	{
		NetworkSquareColorState state{};
		TryReadLocalNetColor(&state);
		TryReadOpponentNetColor(&state);
		return state;
	}

	void LogNetworkSquareColorDiagnostics(const NetworkSquareColorState& state)
	{
		if (!Settings::settingsIni.enableInDevelopmentFeatures || !IsLoggingEnabled())
		{
			return;
		}

		NetworkStateLite networkState{};
		const bool networkStateAvailable = ReadNetworkStateLite(&networkState);
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		const uintptr_t staticNetUserData = moduleBase ? moduleBase + kNetworkUserDataRva : 0;
		const uintptr_t oldStaticNetUserData = moduleBase ? moduleBase + kOldNetworkUserDataRva : 0;

		uint8_t staticColor = 0;
		uint8_t staticCounter = 0;
		const bool staticReadable = TryReadStaticNetColor(kNetworkUserDataRva, &staticColor, &staticCounter);
		uint8_t oldColor = 0;
		uint8_t oldCounter = 0;
		const bool oldReadable = TryReadStaticNetColor(kOldNetworkUserDataRva, &oldColor, &oldCounter);

		const bool roomManagerAvailable = g_interfaces.pRoomManager != nullptr;
		const bool roomFunctional = IsRoomReadable();
		const RoomMemberEntry* const localRoom = roomFunctional ? FindLocalRoomMemberEntry() : nullptr;
		const bool localRoomReadable = localRoom && !IsBadReadPtr(localRoom, sizeof(RoomMemberEntry));

		char staticBytes[128] = {};
		char oldBytes[128] = {};
		char localRoomBytes[128] = {};
		FormatBytes(moduleBase ? reinterpret_cast<const uint8_t*>(staticNetUserData + kNetUserDataNetColorOffset - 8) : nullptr, 24, staticBytes, sizeof(staticBytes));
		FormatBytes(moduleBase ? reinterpret_cast<const uint8_t*>(oldStaticNetUserData + kNetUserDataNetColorOffset - 8) : nullptr, 24, oldBytes, sizeof(oldBytes));
		FormatBytes(localRoomReadable ? reinterpret_cast<const uint8_t*>(localRoom) + 0x50 : nullptr, 24, localRoomBytes, sizeof(localRoomBytes));

		const uint64_t localSteamId = localRoomReadable ? localRoom->steamId : 0;
		const uint8_t localRoomColor = localRoomReadable ? localRoom->netcolor : 0;
		const uint8_t localMemberIndex = localRoomReadable ? localRoom->memberIndex : 0xFF;
		const uint8_t localMatchPlayer = localRoomReadable ? localRoom->matchPlayerIndex : 0xFF;
		const uint32_t localMatchId = localRoomReadable ? localRoom->matchId : 0;

		char signature[256] = {};
		std::snprintf(signature, sizeof(signature), "%d/%d/%u/%u/%d/%d/%u/%u/%d/%d/%d/%s",
			state.localColorAvailable ? 1 : 0,
			state.localCounterAvailable ? 1 : 0,
			static_cast<unsigned int>(state.localColor),
			static_cast<unsigned int>(state.localCounter),
			state.opponentAvailable ? 1 : 0,
			staticReadable ? 1 : 0,
			static_cast<unsigned int>(staticColor),
			static_cast<unsigned int>(staticCounter),
			networkStateAvailable ? networkState.state : -1,
			networkStateAvailable ? networkState.state1 : -1,
			roomFunctional ? 1 : 0,
			state.localUnavailableReason ? state.localUnavailableReason : "(null)");

		static DWORD s_lastLogTick = 0;
		static char s_lastSignature[256] = {};
		const DWORD now = GetTickCount();
		const bool changed = std::strcmp(signature, s_lastSignature) != 0;
		// Changes at once, the unchanged state every 30 s (it was every 2 s: 1200 entries an hour of
		// DEBUG.txt, which every player writes since 9.1).
		if (!changed && now - s_lastLogTick < 30000)
		{
			return;
		}

		s_lastLogTick = now;
		std::snprintf(s_lastSignature, sizeof(s_lastSignature), "%s", signature);

		LOG(1, "[NETCOLOR][Diag] base=0x%p staticNetUserData=0x%p oldCandidate=0x%p gameScene=%d network=%s/%d/%d roomMgr=%d roomFunctional=%d rankedOpponentAvailable=%d localShownColor=%d localShownCounter=%d reason=%s\n",
			reinterpret_cast<void*>(moduleBase),
			reinterpret_cast<void*>(staticNetUserData),
			reinterpret_cast<void*>(oldStaticNetUserData),
			GetGameSceneStatus(),
			networkStateAvailable ? "ok" : "unreadable",
			networkStateAvailable ? networkState.state : -1,
			networkStateAvailable ? networkState.state1 : -1,
			roomManagerAvailable ? 1 : 0,
			roomFunctional ? 1 : 0,
			state.opponentAvailable ? 1 : 0,
			state.localColorAvailable ? 1 : 0,
			state.localCounterAvailable ? 1 : 0,
			state.localUnavailableReason ? state.localUnavailableReason : "(null)");
		LOG(1, "[NETCOLOR][Diag] static readable=%d color=%u counter=%u bytes(+0x18C..)= %s | old readable=%d color=%u counter=%u bytes(+0x18C..)= %s\n",
			staticReadable ? 1 : 0,
			static_cast<unsigned int>(staticColor),
			static_cast<unsigned int>(staticCounter),
			staticBytes,
			oldReadable ? 1 : 0,
			static_cast<unsigned int>(oldColor),
			static_cast<unsigned int>(oldCounter),
			oldBytes);
		LOG(1, "[NETCOLOR][Diag] localRoom readable=%d addr=0x%p steam=%llu member=%u matchPlayer=%u matchId=%u netcolor=%u bytes(+0x50..)= %s opponentAvailable=%d opponentColor=%u\n",
			localRoomReadable ? 1 : 0,
			localRoom,
			static_cast<unsigned long long>(localSteamId),
			static_cast<unsigned int>(localMemberIndex),
			static_cast<unsigned int>(localMatchPlayer),
			static_cast<unsigned int>(localMatchId),
			static_cast<unsigned int>(localRoomColor),
			localRoomBytes,
			state.opponentAvailable ? 1 : 0,
			static_cast<unsigned int>(state.opponentColor));
	}

	void DrawColorSwatch(uint8_t value)
	{
		const NetColorDefinition* const color = FindNetColor(value);
		const ImVec4 fill = color ? color->color : ImVec4(0.48f, 0.48f, 0.50f, 1.0f);
		const ImVec2 p0 = ImGui::GetCursorScreenPos();
		const ImVec2 p1 = ImVec2(p0.x + 18.0f, p0.y + 18.0f);
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled(p0, p1, ImGui::GetColorU32(fill), 3.0f);
		drawList->AddRect(p0, p1, ImGui::GetColorU32(ImVec4(0.12f, 0.12f, 0.12f, 1.0f)), 3.0f);
		ImGui::Dummy(ImVec2(18.0f, 18.0f));
	}

	void DrawColorLine(const char* labelKey, uint8_t value)
	{
		ImGui::Text("%s:", L(labelKey).c_str());
		ImGui::SameLine(150.0f);
		DrawColorSwatch(value);
		ImGui::SameLine();
		ImGui::Text("%s", NetColorName(value).c_str());
	}

	void DrawUnavailableColorLine(const char* labelKey)
	{
		ImGui::Text("%s:", L(labelKey).c_str());
		ImGui::SameLine(150.0f);
		ImGui::TextDisabled("%s", L("Unavailable").c_str());
	}

	uint8_t GetPreviousNetColor(uint8_t value)
	{
		return value < 7 ? static_cast<uint8_t>(value + 1) : value;
	}

	uint8_t GetNextNetColor(uint8_t value)
	{
		return value > 1 ? static_cast<uint8_t>(value - 1) : value;
	}

	int CounterToScore(uint8_t counter)
	{
		return static_cast<int>(counter) - static_cast<int>(kRankChangeResetCounter);
	}

	bool IsLoadedNetColorCounter(uint8_t counter)
	{
		return counter >= kRankDownThreshold && counter <= kRankUpThreshold;
	}

	float ScoreToProgress(int score)
	{
		const float raw = (static_cast<float>(score) + 10.0f) / 20.0f;
		return (std::max)(0.0f, (std::min)(1.0f, raw));
	}

	float SmoothStep(float t)
	{
		t = (std::max)(0.0f, (std::min)(1.0f, t));
		return t * t * (3.0f - 2.0f * t);
	}

	float LerpFloat(float a, float b, float t)
	{
		return a + ((b - a) * t);
	}

	ImVec4 LerpColor(const ImVec4& a, const ImVec4& b, float t)
	{
		t = (std::max)(0.0f, (std::min)(1.0f, t));
		return ImVec4(
			LerpFloat(a.x, b.x, t),
			LerpFloat(a.y, b.y, t),
			LerpFloat(a.z, b.z, t),
			LerpFloat(a.w, b.w, t));
	}

	ImVec4 WithAlpha(ImVec4 color, float alpha)
	{
		color.w *= alpha;
		return color;
	}

	ImVec4 ScoreToGradientColor(uint8_t previousColor, uint8_t currentColor, uint8_t nextColor, int score)
	{
		score = (std::max)(-10, (std::min)(10, score));
		if (score <= 0)
		{
			return LerpColor(GetNetColorVec4(previousColor), GetNetColorVec4(currentColor), (static_cast<float>(score) + 10.0f) / 10.0f);
		}
		return LerpColor(GetNetColorVec4(currentColor), GetNetColorVec4(nextColor), static_cast<float>(score) / 10.0f);
	}

	struct NetworkSquareAnimation
	{
		bool hasValue = false;
		int sourceScore = 0;
		int targetScore = 0;
		int delta = 0;
		double startTime = 0.0;
	};

	NetworkSquareAnimation g_networkSquareAnimation{};
	constexpr double kNetworkSquareScoreAnimDuration = 0.85;
	constexpr double kNetworkSquarePopupFadeDuration = 0.35;
	constexpr double kNetworkSquarePopupHoldDuration = 5.0;
	constexpr double kNetworkSquareDeltaFadeInDuration = 0.15;
	constexpr double kNetworkSquareDeltaFadeOutStart = 4.0;
	constexpr double kNetworkSquareDeltaFadeOutDuration = 0.15;

	float ComputeNetworkSquareDeltaAlpha()
	{
		if (!g_networkSquareAnimation.hasValue || g_networkSquareAnimation.delta == 0)
		{
			return 0.0f;
		}

		const double elapsed = ImGui::GetTime() - g_networkSquareAnimation.startTime;
		if (elapsed < kNetworkSquareDeltaFadeInDuration)
		{
			return static_cast<float>(elapsed / kNetworkSquareDeltaFadeInDuration);
		}

		if (elapsed >= kNetworkSquareDeltaFadeOutStart)
		{
			const double fadeOutElapsed = elapsed - kNetworkSquareDeltaFadeOutStart;
			if (fadeOutElapsed >= kNetworkSquareDeltaFadeOutDuration)
			{
				return 0.0f;
			}
			return 1.0f - static_cast<float>(fadeOutElapsed / kNetworkSquareDeltaFadeOutDuration);
		}

		return 1.0f;
	}

	bool IsNetworkSquarePopupActive()
	{
		if (!g_networkSquareAnimation.hasValue || g_networkSquareAnimation.delta == 0)
		{
			return false;
		}

		const double elapsed = ImGui::GetTime() - g_networkSquareAnimation.startTime;
		return elapsed < (kNetworkSquareScoreAnimDuration + kNetworkSquarePopupHoldDuration + kNetworkSquarePopupFadeDuration);
	}

	float ComputeNetworkSquarePopupAlpha()
	{
		if (!g_networkSquareAnimation.hasValue || g_networkSquareAnimation.delta == 0)
		{
			return 1.0f;
		}

		const double elapsed = ImGui::GetTime() - g_networkSquareAnimation.startTime;
		const double fadeOutStart = kNetworkSquareScoreAnimDuration + kNetworkSquarePopupHoldDuration;
		if (elapsed <= fadeOutStart)
		{
			return 1.0f;
		}

		const double fadeOutElapsed = elapsed - fadeOutStart;
		if (fadeOutElapsed >= kNetworkSquarePopupFadeDuration)
		{
			return 0.0f;
		}

		return 1.0f - static_cast<float>(fadeOutElapsed / kNetworkSquarePopupFadeDuration);
	}

	int GetAnimatedScore(int targetScore, float* outDeltaAlpha)
	{
		const double now = ImGui::GetTime();
		if (!g_networkSquareAnimation.hasValue)
		{
			g_networkSquareAnimation.hasValue = true;
			g_networkSquareAnimation.sourceScore = targetScore;
			g_networkSquareAnimation.targetScore = targetScore;
			g_networkSquareAnimation.delta = 0;
			g_networkSquareAnimation.startTime = now;
		}
		else if (targetScore != g_networkSquareAnimation.targetScore)
		{
			const float currentT = SmoothStep(static_cast<float>((now - g_networkSquareAnimation.startTime) / kNetworkSquareScoreAnimDuration));
			const int currentScore = static_cast<int>(std::round(LerpFloat(
				static_cast<float>(g_networkSquareAnimation.sourceScore),
				static_cast<float>(g_networkSquareAnimation.targetScore),
				currentT)));
			g_networkSquareAnimation.sourceScore = currentScore;
			g_networkSquareAnimation.delta = targetScore - g_networkSquareAnimation.targetScore;
			g_networkSquareAnimation.targetScore = targetScore;
			g_networkSquareAnimation.startTime = now;
		}

		const float t = SmoothStep(static_cast<float>((now - g_networkSquareAnimation.startTime) / kNetworkSquareScoreAnimDuration));
		if (outDeltaAlpha)
		{
			*outDeltaAlpha = ComputeNetworkSquareDeltaAlpha();
		}
		return static_cast<int>(std::round(LerpFloat(
			static_cast<float>(g_networkSquareAnimation.sourceScore),
			static_cast<float>(g_networkSquareAnimation.targetScore),
			t)));
	}

	std::string GetLocalPersonaName()
	{
		if (g_interfaces.pSteamFriendsWrapper)
		{
			const char* const name = g_interfaces.pSteamFriendsWrapper->GetPersonaName();
			if (name && name[0] != '\0')
			{
				return name;
			}
		}
		return L("Player");
	}

	void DrawColorSwatchAt(ImDrawList* drawList, const ImVec2& p0, float size, uint8_t value)
	{
		const ImVec4 fill = GetNetColorVec4(value);
		const ImVec2 p1 = ImVec2(p0.x + size, p0.y + size);
		const float rounding = 4.0f * LabUi::Em();
		drawList->AddRectFilled(p0, p1, ImGui::GetColorU32(fill), rounding);
		drawList->AddRect(p0, p1, LabUi::Line(), rounding);
	}

	// Who and what colour: the square and the player's name, centred (the sizes of v8.9.3).
	// The colour's name shows on hover.
	void DrawCurrentPlayerRow(uint8_t color, float alpha)
	{
		const float em = LabUi::Em();
		const float swatchSize = 20.0f * em;
		const float gap = 8.0f * em;
		const float lineH = ImGui::GetTextLineHeight();
		const float rowHeight = (std::max)(swatchSize, lineH);
		const std::string name = GetLocalPersonaName();
		const ImVec2 rowStart = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		const float nameW = (std::min)(ImGui::CalcTextSize(name.c_str()).x, (std::max)(0.0f, width - swatchSize - gap));
		const float startX = rowStart.x + (std::max)(0.0f, (width - (swatchSize + gap + nameW)) * 0.5f);
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		DrawColorSwatchAt(drawList, ImVec2(startX, rowStart.y + (rowHeight - swatchSize) * 0.5f), swatchSize, color);
		const float textY = rowStart.y + (rowHeight - lineH) * 0.5f;
		LabUi::TextEllipsis(drawList, ImVec2(startX + swatchSize + gap, textY), rowStart.x + width, name.c_str(), LabUi::Text(alpha));
		ImGui::Dummy(ImVec2(width, rowHeight));
		LabUi::ItemTip(L(NetColorName(color).c_str()).c_str());
	}

	// Fills [x0, x1] of the bar rect with a horizontal two-stop gradient.
	//
	// AddRectFilledMultiColor cannot do this: it always emits one sharp quad, ignoring rounding.
	// That went unnoticed for years because the bar's border was sharp too - ImDrawFlags 0 meant
	// "round no corners" before ImGui 1.82, and now means "round all corners", so the border
	// became rounded and left the square gradient corners poking out from under it.
	//
	// The replacement drew the WHOLE rect and clipped it down to the span, which is what turned the
	// bar into two flat halves. ShadeVerts colours by vertex position, and a rounded rect only has
	// vertices at its corners, so the gradient stretched across the full bar instead of the span:
	// the left half ran previous -> current over the whole width and showed only the first half of
	// that ramp, the right half did the mirror image, and they met at the midpoint at two unrelated
	// colours. The current colour - the one the middle of the scale is supposed to be - never
	// appeared on the bar at all.
	//
	// So the geometry has to end where the span ends. It overshoots the inner edge by a pixel and a
	// half and lets the clip rect cut that back, which keeps the antialiased edge outside the
	// visible area: two abutting AA edges would blend into a seam straight down the middle of the
	// bar. ShadeVerts clamps the overshot vertex to the end colour, so the span reaches ~98% of the
	// way to it rather than exactly 100% - invisible on a colour ramp, and worth it for the seam.
	void DrawShadedBarSpan(ImDrawList* drawList, const ImVec2& p0, const ImVec2& p1, float rounding,
		float x0, float x1, ImU32 colLeft, ImU32 colRight, ImDrawFlags cornerFlags)
	{
		if (x1 <= x0)
		{
			return;
		}

		// Enough to put the AA fringe (half a pixel of inset plus half a pixel of feather) past the
		// clip edge. Only the inner edge needs it; the bar's own ends are already the clip bounds.
		constexpr float kSeamOvershoot = 1.5f;
		const float geomX0 = (x0 <= p0.x) ? p0.x : (x0 - kSeamOvershoot);
		const float geomX1 = (x1 >= p1.x) ? p1.x : (x1 + kSeamOvershoot);

		drawList->PushClipRect(ImVec2(x0, p0.y), ImVec2(x1, p1.y), true);
		const int vtxStart = drawList->VtxBuffer.Size;
		drawList->AddRectFilled(ImVec2(geomX0, p0.y), ImVec2(geomX1, p1.y),
			ImGui::GetColorU32(IM_COL32_WHITE), rounding, cornerFlags);
		ImGui::ShadeVertsLinearColorGradientKeepAlpha(drawList, vtxStart, drawList->VtxBuffer.Size,
			ImVec2(x0, p0.y), ImVec2(x1, p0.y), colLeft, colRight);
		drawList->PopClipRect();
	}

	void DrawGradientProgressBarAt(uint8_t previousColor, uint8_t currentColor, uint8_t nextColor, float progress, const ImVec2& p0, const ImVec2& size)
	{
		const ImVec2 p1 = ImVec2(p0.x + size.x, p0.y + size.y);
		const float midX = p0.x + (size.x * 0.5f);
		const float rounding = size.y * 0.5f;
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		const ImU32 bgColor = LabUi::Field();
		const ImU32 midColor = LabUi::Faint(0.8f);

		drawList->AddRectFilled(p0, p1, bgColor, rounding);
		const float fillWidth = size.x * (std::max)(0.0f, (std::min)(1.0f, progress));
		if (fillWidth > 0.0f)
		{
			const ImU32 colPrevious = ImGui::GetColorU32(GetNetColorVec4(previousColor));
			const ImU32 colCurrent = ImGui::GetColorU32(GetNetColorVec4(currentColor));
			const ImU32 colNext = ImGui::GetColorU32(GetNetColorVec4(nextColor));

			drawList->PushClipRect(p0, ImVec2(p0.x + fillWidth, p1.y), true);
			DrawShadedBarSpan(drawList, p0, p1, rounding, p0.x, midX, colPrevious, colCurrent, ImDrawFlags_RoundCornersLeft);
			DrawShadedBarSpan(drawList, p0, p1, rounding, midX, p1.x, colCurrent, colNext, ImDrawFlags_RoundCornersRight);
			drawList->PopClipRect();
		}
		// The middle of the bar: score 0, where the square has just changed colour.
		drawList->AddLine(ImVec2(midX, p0.y - 2.0f * LabUi::Em()), ImVec2(midX, p1.y + 2.0f * LabUi::Em()), midColor, 1.0f);
	}

	void DrawGradientProgressBar(uint8_t previousColor, uint8_t currentColor, uint8_t nextColor, float progress, const ImVec2& size)
	{
		DrawGradientProgressBarAt(previousColor, currentColor, nextColor, progress, ImGui::GetCursorScreenPos(), size);
		ImGui::Dummy(size);
	}

	bool TryCaptureLocalSquareScore(NetworkSquareColorState* outState, int* outScore);

	bool IsNetworkSquareContextActive()
	{
		if (GetGameSceneStatus() < GameSceneStatus_Running || !g_gameVals.pGameState)
		{
			return false;
		}

		const int gameState = *g_gameVals.pGameState;
		if (gameState != GameState_MainMenu)
		{
			return false;
		}

		MainMenuSnapshot menu{};
		if (!CaptureMainMenuSnapshot(&menu) || !ContainsToken(menu.subMenuTitle, "NETWORK"))
		{
			return false;
		}

		NetworkSquareColorState state{};
		int score = 0;
		return TryCaptureLocalSquareScore(&state, &score);
	}

	bool TryCaptureLocalSquareScore(NetworkSquareColorState* outState, int* outScore)
	{
		if (!outState || !outScore)
		{
			return false;
		}

		*outState = CaptureNetworkSquareColorState();
		if (!outState->localColorAvailable || !outState->localCounterAvailable || !IsLoadedNetColorCounter(outState->localCounter))
		{
			return false;
		}

		*outScore = CounterToScore(outState->localCounter);
		return true;
	}

	void DrawNetworkSquareColorContentForState(const NetworkSquareColorState& state, float alpha)
	{
		const float em = LabUi::Em();
		if (!state.localColorAvailable)
		{
			ImGui::TextDisabled("%s", L("Offline or unavailable").c_str());
			return;
		}

		const uint8_t currentColor = state.localColor;
		const uint8_t previousColor = IsRankedColor(currentColor) ? GetPreviousNetColor(currentColor) : currentColor;
		const uint8_t nextColor = IsRankedColor(currentColor) ? GetNextNetColor(currentColor) : currentColor;
		const bool counterValid = state.localCounterAvailable && IsLoadedNetColorCounter(state.localCounter);
		const int targetScore = counterValid ? CounterToScore(state.localCounter) : 0;
		float deltaAlpha = 0.0f;
		const int displayedScore = counterValid ? GetAnimatedScore(targetScore, &deltaAlpha) : 0;
		const float progress = counterValid ? ScoreToProgress(displayedScore) : 0.0f;

		DrawCurrentPlayerRow(currentColor, alpha);
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		// [previous colour] ==== bar ==== [next colour]
		const float fullWidth = ImGui::GetContentRegionAvail().x;
		// The sizes of v8.9.3: 22 px squares and an 18 px bar.
		const float swatchSize = 22.0f * em;
		const float barHeight = 18.0f * em;
		const float gap = 8.0f * em;
		const float barWidth = (std::max)(180.0f * em, fullWidth - swatchSize * 2.0f - gap * 2.0f);
		const ImVec2 rowStart = ImGui::GetCursorScreenPos();
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		const float barX = rowStart.x + swatchSize + gap;
		DrawColorSwatchAt(drawList, rowStart, swatchSize, previousColor);
		DrawGradientProgressBarAt(previousColor, currentColor, nextColor, progress,
			ImVec2(barX, rowStart.y + (swatchSize - barHeight) * 0.5f), ImVec2(barWidth, barHeight));
		DrawColorSwatchAt(drawList, ImVec2(barX + barWidth + gap, rowStart.y), swatchSize, nextColor);
		ImGui::Dummy(ImVec2(fullWidth, swatchSize));
		if (IsRankedColor(currentColor))
		{
			LabUi::ItemTip(FormatText(L("At +10 your square turns %s; at -10 it goes back to %s. It moves after each online match.").c_str(),
				L(NetColorName(nextColor).c_str()).c_str(), L(NetColorName(previousColor).c_str()).c_str()).c_str());
		}

		// -10 under the left square, the score in the middle, +10 under the right square.
		const float labelY = ImGui::GetCursorScreenPos().y - 2.0f * em;
		const float labelHeight = ImGui::GetTextLineHeight();
		drawList->AddText(ImVec2(rowStart.x, labelY), LabUi::Faint(alpha), "-10");
		const std::string currentText = FormatText(L("Current: %d").c_str(), displayedScore);
		const float currentWidth = ImGui::CalcTextSize(currentText.c_str()).x;
		const ImVec2 currentTextPos(barX + (barWidth - currentWidth) * 0.5f, labelY);
		drawList->AddText(currentTextPos, LabUi::Faint(alpha), currentText.c_str());   // as -10 and +10

		if (counterValid && g_networkSquareAnimation.delta != 0 && deltaAlpha > 0.0f)
		{
			char deltaBuffer[32] = {};
			std::snprintf(deltaBuffer, sizeof(deltaBuffer), "%+d", g_networkSquareAnimation.delta);
			const ImU32 deltaColor = g_networkSquareAnimation.delta > 0 ? LabUi::Good(alpha * deltaAlpha) : LabUi::Bad(alpha * deltaAlpha);
			drawList->AddText(ImVec2(currentTextPos.x + currentWidth + 6.0f * em, labelY), deltaColor, deltaBuffer);
		}

		const char* rightLabel = "+10";
		const float rightWidth = ImGui::CalcTextSize(rightLabel).x;
		drawList->AddText(ImVec2(rowStart.x + fullWidth - rightWidth, labelY), LabUi::Faint(alpha), rightLabel);
		ImGui::Dummy(ImVec2(fullWidth, labelHeight - 2.0f * em));
	}

	// Developer preview (TestLink "dev.netsquare <colour> <counter>", dev builds only): shows
	// these values instead of the profile's, and the standalone window off the Network menu.
	// colour -1 turns it off.
	int g_devNetColor = -1;
	int g_devNetCounter = 50;

	void DrawNetworkSquareColorContent(float alpha)
	{
		NetworkSquareColorState state = CaptureNetworkSquareColorState();
		if (g_devNetColor >= 0)
		{
			state.localColorAvailable = state.localCounterAvailable = true;
			state.localColor = static_cast<uint8_t>(g_devNetColor);
			state.localCounter = static_cast<uint8_t>(g_devNetCounter);
		}
		LogNetworkSquareColorDiagnostics(state);
		DrawNetworkSquareColorContentForState(state, alpha);
	}
}

ImVec4 GetNetColorVec4(uint8_t value)
{
	const NetColorDefinition* const color = FindNetColor(value);
	return color ? color->color : ImVec4(0.48f, 0.48f, 0.50f, 1.0f);
}

void NetworkSquareColorWindow::BeforeDraw()
{
	// A fixed width (v8.9.3's) and the height of its three lines.
	ImGui::SetNextWindowSize(ImVec2(430.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(0.97f);
}

namespace
{
	// Shared by the F1-menu window and the standalone overlay window.
	void DrawNetworkSquareColorContextMenu()
	{
		if (ImGui::BeginPopupContextWindow("network_square_color_context", ImGuiPopupFlags_MouseButtonRight))
		{
			if (ImGui::MenuItem(L("Steam uploads").c_str()))
			{
				RequestSteamUploadsDialog();
			}
			LabUi::ItemTip(L("What the server last saved of your rank and net colour, against what you have now.").c_str());
			ImGui::EndPopup();
		}
	}
}

void NetworkSquareColorWindow::Draw()
{
	LabUi::Scope look;
	DrawNetworkSquareColorContextMenu();
	DrawNetworkSquareColorContent(1.0f);
	DrawSteamUploadsDialog();
}

bool CaptureLocalNetworkSquareValues(uint8_t* outColor, uint8_t* outCounter)
{
	NetworkSquareColorState state{};
	int score = 0;
	if (!TryCaptureLocalSquareScore(&state, &score) || !state.localColorAvailable)
	{
		return false;
	}
	if (outColor != nullptr) *outColor = state.localColor;
	if (outCounter != nullptr) *outCounter = state.localCounter;
	return true;
}

void DrawNetworkSquareColorForValues(uint8_t color, uint8_t counter, float alpha)
{
	NetworkSquareColorState state{};
	state.localColorAvailable = true;
	state.localCounterAvailable = true;
	state.localColor = color;
	state.localCounter = counter;
	state.localUnavailableReason = "snapshot";
	DrawNetworkSquareColorContentForState(state, alpha);
}

void DrawNetworkSquareColorProgressStandalone()
{
	static bool s_wasVisible = false;
	static double s_visibleStartTime = 0.0;

	if (!Settings::settingsIni.showSquareColorProgress)
	{
		s_wasVisible = false;
		g_networkSquareAnimation = {};
		return;
	}

	static bool s_devCommands = false;
	if (!s_devCommands && TestLink::TestCopy())
	{
		s_devCommands = true;
		TestLink::RegisterCommand("dev.netsquare", [](const std::string& a) {
			int color = -1, counter = 50;
			sscanf_s(a.c_str(), "%d %d", &color, &counter);
			g_devNetColor = color;
			g_devNetCounter = counter;
		});
	}

	NetworkSquareColorState state{};
	int targetScore = 0;
	bool hasLocalScore = TryCaptureLocalSquareScore(&state, &targetScore);
	if (g_devNetColor >= 0)
	{
		state.localColorAvailable = state.localCounterAvailable = true;
		state.localColor = static_cast<uint8_t>(g_devNetColor);
		state.localCounter = static_cast<uint8_t>(g_devNetCounter);
		targetScore = CounterToScore(state.localCounter);
		hasLocalScore = true;
	}
	if (hasLocalScore)
	{
		GetAnimatedScore(targetScore, nullptr);
	}

	const bool networkContextVisible = IsNetworkSquareContextActive() || g_devNetColor >= 0;
	const bool scoreChangeVisible = hasLocalScore && IsNetworkSquarePopupActive();
	const bool visible = networkContextVisible || scoreChangeVisible;
	if (!visible)
	{
		s_wasVisible = false;
		return;
	}

	const double now = ImGui::GetTime();
	if (!s_wasVisible)
	{
		s_wasVisible = true;
		s_visibleStartTime = now;
	}

	float alpha = SmoothStep(static_cast<float>((now - s_visibleStartTime) / kNetworkSquarePopupFadeDuration));
	if (!networkContextVisible && scoreChangeVisible)
	{
		alpha *= ComputeNetworkSquarePopupAlpha();
	}
	ImGui::SetNextWindowPos(ImVec2(360.0f, 152.0f), ImGuiCond_FirstUseEver);
	// Over the menu: a fixed width (v8.9.3's), the height of its three lines.
	ImGui::SetNextWindowSize(ImVec2(430.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowBgAlpha(0.95f);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);

	bool open = true;
	if (ImGui::Begin((L("Network Square Color") + "###NetworkSquareColorProgress").c_str(), &open, ImGuiWindowFlags_NoCollapse))
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		{
			LabUi::Scope look;
			DrawNetworkSquareColorContextMenu();
			if (hasLocalScore)
			{
				LogNetworkSquareColorDiagnostics(state);
				DrawNetworkSquareColorContentForState(state, alpha);
			}
			else
			{
				DrawNetworkSquareColorContent(alpha);
			}
		}
		Seasonal::WindowFront();
	}
	ImGui::End();
	ImGui::PopStyleVar();
	DrawSteamUploadsDialog();

	if (!open)
	{
		Settings::settingsIni.showSquareColorProgress = false;
		Settings::changeSetting("ShowSquareColorProgress", "0");
		s_wasVisible = false;
		g_networkSquareAnimation = {};
	}
}
