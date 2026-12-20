#include "RankedProgressWindow.h"
#include "Game/NetworkStallDiagnostics.h"
#include "Network/TestLink.h"
#include "Overlay/Window/NetworkSquareColorWindow.h"

#include "RankedMainMenuSection.h"
#include "RankedModalWindow.h"
#include "RankHistory.h"
#include "RankLeaderboardCodes.h"

#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/interfaces.h"
#include "Core/utils.h"
#include "Core/Localization.h"
#include "Game/CharData.h"
#include "Game/gamestates.h"
#include "Game/characters.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/WindowManager.h"

#include <Windows.h>

#include "imgui_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cfloat>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
	constexpr uintptr_t kRankedNetworkStructRva = 0x008F7958;
	constexpr uintptr_t kRankedEntryFlagRva = 0x008F7758;
	constexpr uintptr_t kRankedStepStructRva = kRankedEntryFlagRva; // 004A40A0 returns VA 00CF7758.
	// Network user data singleton returned by 004A0FE0. Disasm: 004A1038 mov eax,0CAD0C0h (Ghidra VA).
	// RVA = 0x00CAD0C0 - 0x00400000 = 0x008AD0C0.
	constexpr uintptr_t kNetworkUserDataRva = 0x008AD0C0;
	// Disproven as opponent character: 004A1430 reads netUserData+0xD0+0x6800+index,
	// but live Susanoo test returned Bullet (21) from +0x68D1.
	constexpr uintptr_t kNetUserDataConfirmCharacterBaseOffset = 0x68D0;
	constexpr uintptr_t kRankedCharSeleStaticRva = 0x00DAC9D8;
	constexpr size_t kRankedCharSeleStaticSize = 0x1BC0;
	constexpr uintptr_t kRankedTableBaseFnRva = 0x0009D5C0;
	constexpr uint32_t kInvalidRankedCharacterId = 0xFFFFFFFFu;
	// Special character ID for RANK_ALL. Prediction lookup deliberately rejects this value
	// so unknown confirmation-screen characters fail visibly instead of overestimating strength.
	constexpr uint32_t kRankAllCharacterId = RankLeaderboard::kAllCharacterId;
	constexpr int32_t kRankedLpBase = 0x7FFF;
	constexpr float kRankedPromotionCounterLowerMultiplier = 0.67f;
	constexpr float kRankedPromotionCounterMidHigherMultiplier = 2.0f;
	constexpr float kRankedPromotionCounterHighHigherMultiplier = 1.0f;

	struct RankedLpBoundsTableEntry
	{
		int16_t upperOffset;
		int16_t lowerOffset;
		int16_t unknown4;
		int16_t counterLimit;
	};

	// Transcribed from BBCF.exe DAT_009DFFD0. The game indexes this as rank_id * 8.
	constexpr RankedLpBoundsTableEntry kRankedLpBoundsTable[] = {
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 100, 0, 0, 0 },
		{ 2048, -5120, 3072, 0 },
		{ 2048, -5120, 3072, 0 },
		{ 2048, -5120, 3072, 0 },
		{ 2048, -5120, 3072, 0 },
		{ 3072, -5120, 4096, 0 },
		{ 3072, -5120, 4096, 0 },
		{ 3072, -5120, 4096, 0 },
		{ 3072, -5120, 4096, 0 },
		{ 4096, -5120, 5120, 5 },
		{ 4096, -5120, 5120, 5 },
		{ 4096, -5120, 5120, 5 },
		{ 4096, -5120, 5120, 5 },
		{ 4096, -5120, 5120, 5 },
		{ 5120, -5120, 5120, 5 },
		{ 5120, -5120, 5120, 5 },
		{ 5120, -5120, 5120, 5 },
		{ 5120, -5120, 5120, 5 },
		{ 5120, -5120, 5120, 5 },
		{ 6144, -5120, 6144, 5 },
		{ 6144, -5120, 6144, 5 },
		{ 6144, -5120, 6144, 5 },
		{ 6144, -5120, 6144, 5 },
		{ 6144, -5120, 6144, 5 },
		{ 7168, -5120, 7168, 5 },
		{ 8192, -5120, 8192, 5 },
		{ 8192, -5120, 20480, 5 },
		{ 9216, -5120, 20480, 5 },
		{ 10240, -5120, 20480, 5 },
		{ 15360, -5120, 20480, 5 },
		{ 5120, -5120, 20480, 5 },
	};

	struct RankedOverlayTuning
	{
		// Overall ranked progress window width in pixels.
		float overlayWidth = 680.0f;
		// Height of the horizontal LP progress bar in pixels.
		float barHeight = 20.0f;

		// Duration for same-rank LP animations where the bar only moves within one rank.
		float gainDuration = 0.85f;
		// First half of a rank-up / rank-down animation: fill to full or drain to zero.
		float rankPhaseDuration = 0.45f;
		// Second half of a rank-up / rank-down animation: move inside the new rank.
		float rankSettleDuration = 0.55f;

		// Fade-in / fade-out duration for the post-match ranked progress popup.
		float uploadFadeDuration = 0.35f;
		// How long the popup stays fully visible after the animation is done.
		float uploadHoldDuration = 5.0f;

		// How long the center `+LP` / `-LP` label takes to fade in.
		float deltaFadeInDuration = 0.15f;
		// Absolute time from animation start when the center `+LP` / `-LP` label starts fading out.
		// Raise this if you want the label to stay on screen longer overall.
		float deltaFadeOutStart = 4.0f;
		// How long the center `+LP` / `-LP` label takes to fade out once fade-out begins.
		float deltaFadeOutDuration = 0.15f;

		// Rank text color for AUTH / unranked.
		ImVec4 authColor = ImVec4(0.96f, 0.96f, 0.96f, 1.0f);
		// Rank text color for LV1-LV16.
		ImVec4 lowRankColor = ImVec4(0.514f, 0.839f, 0.012f, 1.0f);
		// Rank text color for LV17-LV29.
		ImVec4 midRankColor = ImVec4(0.0f, 1.0f, 0.992f, 1.0f);
		// Rank text color for LV30-LV35.
		ImVec4 highRankColor = ImVec4(0.973f, 0.271f, 0.0f, 1.0f);
			// Rank text color for Leader and higher named ranks.
			ImVec4 leaderRankColor = ImVec4(0.996f, 0.933f, 0.0f, 1.0f);

		// Color used for positive LP change text such as `+20`.
		ImVec4 lpGainColor = ImVec4(0.31f, 0.92f, 0.41f, 1.0f);
		// Color used for negative LP change text such as `-20`.
		ImVec4 lpLossColor = ImVec4(0.97f, 0.32f, 0.32f, 1.0f);
		// Ranked prediction column title color for wins.
		ImVec4 predictionWinColor = ImVec4(0.31f, 0.92f, 0.41f, 1.0f);
		// Ranked prediction column title color for losses.
		ImVec4 predictionLossColor = ImVec4(0.97f, 0.32f, 0.32f, 1.0f);
		// Ranked prediction `RANK UP` tag color.
		ImVec4 predictionRankUpColor = ImVec4(1.0f, 0.35f, 0.78f, 1.0f);
		// Ranked prediction `RANK DOWN` tag color.
		ImVec4 predictionRankDownColor = ImVec4(0.30f, 0.62f, 1.0f, 1.0f);
		// Ranked prediction `Nothing.` tag color.
		ImVec4 predictionNothingColor = ImVec4(0.58f, 0.60f, 0.64f, 1.0f);
		// Ranked prediction explanation text color.
		ImVec4 predictionReasonColor = ImVec4(0.72f, 0.74f, 0.78f, 1.0f);
	};

	ImVec4 GetRankedThresholdColor()
	{
		return ImVec4(0.62f, 0.64f, 0.69f, 1.0f);
	}

	// Ranked progress visual tuning lives here.
	// Edit these values directly when you want to tweak colors or popup timing.
	RankedOverlayTuning g_rankedOverlayTuning{};

	RankedProgressOverlaySnapshot g_rankedProgressOverlaySnapshot{};
	RankedUploadOverlayState g_rankedUploadOverlayState{};
	RankedProgressAnimationSnapshot g_rankedProgressAnimationSnapshot{};
	std::array<int32_t, 64> g_lastSuccessfulRankScoreByCharacter{};
	std::array<uint8_t, 64> g_hasLastSuccessfulRankScoreByCharacter{};
	uint64_t g_rankedUploadCompletionSerial = 0;
	ULONGLONG g_rankedUploadCompletionTickMs = 0;
	// Capture of g_rankedUploadCompletionSerial taken when we enter GameState_InMatch.
	// Any upload with serial > this value happened during or after the current match.
	uint64_t g_uploadSerialAtMatchEntry = 0;

	bool IsRankedOverlayDiagnosticsEnabled()
	{
		return Settings::settingsIni.enableInDevelopmentFeatures;
	}

		struct RankedProgressDisplayState
		{
			bool valid = false;
			bool isUnranked = true;
			bool thresholdKnown = false;
			bool lpFromUpload = false;
			uint32_t characterId = kInvalidRankedCharacterId;
			uint32_t visibleRank = 0;
			uint32_t currentLp = 0;
			uint32_t lowerThreshold = 0;
			uint32_t nextThreshold = 0;
			uint32_t promotionCounter = 0;
			uint32_t promotionCounterLimit = 0;
			uint32_t demotionCounter = 0;
			uint32_t demotionCounterLimit = 0;
			uint32_t rawPackedField00 = 0;
			uint32_t packedSubscore = 0;
			uint32_t rawLowerThreshold = 0;
			uint32_t rawUpperThreshold = 0;
			uint32_t cumulativeBase = 0;
			uint32_t rankSpan = 0;
			uint32_t rawField04 = 0;
			uint32_t rawField0C = 0;
			uint32_t rawField10 = 0;
			uint32_t rawField20 = 0;
			uint32_t metadataNextRank = 0;
			float progress = 0.0f;
		};

	bool IsRankedDisplayReadyForOverlay(const RankedProgressDisplayState& state)
	{
		return state.valid &&
			!state.isUnranked &&
			state.thresholdKnown &&
			state.characterId != kInvalidRankedCharacterId &&
			state.characterId < kRankAllCharacterId &&
			state.visibleRank > 0u;
	}

	// Looser than IsRankedDisplayReadyForOverlay: accepts unranked/no-threshold
	// characters so the main progress card still shows (as "Unranked") instead
	// of not appearing at all. Used for the main card, not the win/loss prediction
	// card, which genuinely needs known rank bounds to compute a prediction.
	bool IsRankedDisplayValidForOverlay(const RankedProgressDisplayState& state)
	{
		return state.valid &&
			state.characterId != kInvalidRankedCharacterId &&
			state.characterId < kRankAllCharacterId;
	}

	enum class RankedPredictionResultKind
	{
		Unknown,
		LpDelta,
		RankUp,
		RankDown,
		Nothing,
	};

	struct RankedPredictionOutcome
	{
		RankedPredictionResultKind kind = RankedPredictionResultKind::Unknown;
		int32_t lpDelta = 0;
		int32_t promotionCounterDelta = 0;
		int32_t demotionCounterDelta = 0;
		uint32_t resultingVisibleRank = 0;
		const char* reason = "";
	};

	struct RankedOpponentInfo
	{
		bool valid = false;
		bool pending = false;
		uint64_t steamId = 0;
		uint32_t characterId = kInvalidRankedCharacterId;
		std::string displayName;
		uint32_t visibleRank = 0;
		uint32_t internalRank = 0;
		uint32_t subscore = 0;
		int32_t globalRank = 0;
	};

	struct RankedProgressAnimationState
	{
		bool active = false;
		uint64_t uploadSerial = 0;
		int32_t delta = 0;
		RankedProgressDisplayState source{};
		RankedProgressDisplayState target{};
		double startTime = 0.0;
	};

	struct RankedDeltaToastState
	{
		bool active = false;
		uint64_t uploadSerial = 0;
		uint32_t characterId = kInvalidRankedCharacterId;
		int32_t delta = 0;
		double startTime = 0.0;
	};

	RankedProgressAnimationState g_rankedProgressAnimation{};
	RankedDeltaToastState g_rankedDeltaToast{};
	RankedDeltaToastState g_rankedPromotionToast{};
	RankedDeltaToastState g_rankedDemotionToast{};
	std::array<RankedProgressDisplayState, 64> g_lastKnownRankDisplayByCharacter{};
	std::array<uint8_t, 64> g_hasLastKnownRankDisplayByCharacter{};
	uint32_t g_lastRankedOverlayCharacterId = kInvalidRankedCharacterId;

	struct RankedOverlayVisibilityState
	{
		bool stickyRankedSessionVisible = false;
		bool uploadCardVisible = false;
		uint64_t uploadSerial = 0;
		double uploadFadeInStart = 0.0;
		double uploadFadeOutStart = 0.0;
	};

	RankedOverlayVisibilityState g_rankedOverlayVisibility{};
	bool g_showRankedLadderWindow = false;

	struct RankedRulesDialogState
	{
		bool requestOpenForCurrentRank = false;
		bool openRequested = false;
		bool selectorOpenRequested = false;
		bool selectorOpenedFromMainMenu = false;
		bool compareSelectorOpenRequested = false;
		bool compareDialogOpenRequested = false;
		uint32_t selectedInternalRank = 0;
		uint32_t compareInternalRank = 0;
	};

	RankedRulesDialogState g_rankedRulesDialog{};
	bool g_rankedProgressCharacterSelectorOpenRequested = false;
	bool g_manualRankedProgressOpen = false;
	uint32_t g_manualRankedProgressCharacterId = kInvalidRankedCharacterId;

	// Developer previews (TestLink commands, dev builds only): put the ranked overlays on screen
	// without a ranked match, to check how they look. 0 = off.
	//   dev.rankprog <character id>   the Ranked Progress overlay for that character (-1 closes)
	//   dev.rankpredict <rank 1-35>   the Ranked Prediction window against an opponent of that rank
	//   dev.steamuploads <1-3>        the "Last saved to the server" dialog: 1 nothing yet,
	//                                 2 Steam has it all, 3 progress not saved yet
	//   dev.rankprog <id> <rank 1-35> <percent> also pretends that character is at that rank and
	//                                 that far into it (test profiles are often all unranked)
	//   dev.rankprog <id> <rank> <percent> <promotion> <demotion>  also sets the two counters
	uint32_t g_devPredictionRank = 0;
	int g_devUploadsMode = 0;
	uint32_t g_devFakeRank = 0;
	int g_devFakePercent = 0;
	int g_devFakePromotion = -1;
	int g_devFakeDemotion = -1;

	struct RankedProgressTopRowOptions
	{
		bool showMatches = true;
		bool showWins = true;
		bool showLosses = false;
		bool showWinrate = true;
		bool showCharacterLeaderboardPlacement = false;
		bool showGlobalLeaderboardPlacement = false;
	};

	RankedProgressTopRowOptions g_rankedProgressTopRowOptions{};
	bool g_rankedProgressTopRowOptionsLoaded = false;

	void LoadRankedProgressTopRowOptions()
	{
		if (g_rankedProgressTopRowOptionsLoaded)
		{
			return;
		}

		g_rankedProgressTopRowOptions.showMatches = Settings::settingsIni.rankedProgressShowMatches;
		g_rankedProgressTopRowOptions.showWins = Settings::settingsIni.rankedProgressShowWins;
		g_rankedProgressTopRowOptions.showLosses = Settings::settingsIni.rankedProgressShowLosses;
		g_rankedProgressTopRowOptions.showWinrate = Settings::settingsIni.rankedProgressShowWinrate;
		g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement = Settings::settingsIni.rankedProgressShowCharacterLeaderboardPlacement;
		g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement = Settings::settingsIni.rankedProgressShowGlobalLeaderboardPlacement;
		g_rankedProgressTopRowOptionsLoaded = true;
	}

	void SaveRankedProgressTopRowOption(const char* settingName, bool value, bool* backingField)
	{
		if (!settingName || !backingField || *backingField == value)
		{
			return;
		}

		*backingField = value;
		Settings::changeSetting(settingName, value ? "1" : "0");
	}

	struct RankedUploadObservationState
	{
		bool pending = false;
		uint64_t serial = 0;
		ULONGLONG startedAtMs = 0;
		ULONGLONG lastScanAtMs = 0;
		ULONGLONG firstBackingChangeAtMs = 0;
		uint32_t attemptedCharacterId = kInvalidRankedCharacterId;
		int32_t uploadedScore = 0;
		std::array<RankedProgressDisplayState, 64> baselineStates{};
		std::array<uint8_t, 64> hasBaseline{};
	};

	RankedUploadObservationState g_rankedUploadObservation{};

	void PublishRankedProgressOverlaySnapshot(const RankedProgressOverlaySnapshot& snapshot);
	bool TryBuildDisplayStateForCharacter(uint32_t characterId, const RankedUploadOverlayState* uploadState, RankedProgressDisplayState* outState);

	bool TryCaptureAllRankedDisplayStates(std::array<RankedProgressDisplayState, 64>* outStates, std::array<uint8_t, 64>* outHasState)
	{
		if (!outStates || !outHasState)
		{
			return false;
		}

		bool capturedAny = false;
		for (uint32_t characterId = 0; characterId < 64u; ++characterId)
		{
			(*outHasState)[characterId] = 0;
			RankedProgressDisplayState state{};
			if (TryBuildDisplayStateForCharacter(characterId, nullptr, &state) && state.valid)
			{
				(*outStates)[characterId] = state;
				(*outHasState)[characterId] = 1;
				capturedAny = true;
			}
		}

		return capturedAny;
	}

		bool DidRankedDisplayStateChange(const RankedProgressDisplayState& before, const RankedProgressDisplayState& after)
		{
			return before.visibleRank != after.visibleRank ||
				before.currentLp != after.currentLp ||
				before.nextThreshold != after.nextThreshold ||
				before.promotionCounter != after.promotionCounter ||
				before.promotionCounterLimit != after.promotionCounterLimit ||
				before.demotionCounter != after.demotionCounter ||
				before.demotionCounterLimit != after.demotionCounterLimit ||
				before.thresholdKnown != after.thresholdKnown;
		}

		bool DidRankedBackingStateChange(const RankedProgressDisplayState& before, const RankedProgressDisplayState& after)
		{
			return before.rawPackedField00 != after.rawPackedField00 ||
				before.packedSubscore != after.packedSubscore ||
				before.rawLowerThreshold != after.rawLowerThreshold ||
				before.rawUpperThreshold != after.rawUpperThreshold ||
				before.cumulativeBase != after.cumulativeBase ||
				before.rankSpan != after.rankSpan ||
				before.rawField04 != after.rawField04 ||
				before.rawField0C != after.rawField0C ||
				before.rawField10 != after.rawField10 ||
				before.rawField20 != after.rawField20 ||
				before.metadataNextRank != after.metadataNextRank;
		}

	bool TryGetRankedLpBounds(uint32_t internalRank, uint32_t* outLowerBound, uint32_t* outUpperBound, int16_t* outPromotionCounterLimit, int16_t* outDemotionCounterLimit)
	{
		if (internalRank >= (sizeof(kRankedLpBoundsTable) / sizeof(kRankedLpBoundsTable[0])))
		{
			return false;
		}

		const RankedLpBoundsTableEntry& entry = kRankedLpBoundsTable[internalRank];
		const int32_t lowerBound = kRankedLpBase + entry.lowerOffset;
		const int32_t upperBound = kRankedLpBase + entry.upperOffset;
		if (lowerBound < 0 || upperBound <= lowerBound)
		{
			return false;
		}

		if (outLowerBound)
		{
			*outLowerBound = static_cast<uint32_t>(lowerBound);
		}
		if (outUpperBound)
		{
			*outUpperBound = static_cast<uint32_t>(upperBound);
		}
		if (outPromotionCounterLimit)
		{
			*outPromotionCounterLimit = internalRank < 35u ? entry.unknown4 : 0;
		}
		if (outDemotionCounterLimit)
		{
			*outDemotionCounterLimit = internalRank > 23u ? entry.counterLimit : 0;
		}
		return true;
	}

	float ComputeRankedLpProgress(uint32_t currentLp, uint32_t lowerBound, uint32_t upperBound)
	{
		if (upperBound <= lowerBound)
		{
			return 0.0f;
		}

		const float progress = (static_cast<float>(currentLp) - static_cast<float>(lowerBound)) /
			static_cast<float>(upperBound - lowerBound);
		if (progress < 0.0f)
		{
			return 0.0f;
		}
		if (progress > 1.0f)
		{
			return 1.0f;
		}
		return progress;
	}

	uint32_t GetRankedLpSpan(uint32_t internalRank)
	{
		uint32_t lowerBound = 0;
		uint32_t upperBound = 0;
		if (!TryGetRankedLpBounds(internalRank, &lowerBound, &upperBound, nullptr, nullptr) || upperBound <= lowerBound)
		{
			return 0u;
		}

		return upperBound - lowerBound;
	}

	uint32_t GetCumulativeRankedLpBase(uint32_t internalRank)
	{
		uint32_t total = 0u;
		for (uint32_t rank = 0; rank < internalRank; ++rank)
		{
			total += GetRankedLpSpan(rank);
		}
		return total;
	}

	void ApplyRankedLpBoundsToDisplayState(uint32_t internalRank, RankedProgressDisplayState* state)
	{
		if (!state)
		{
			return;
		}

		uint32_t lowerBound = 0;
		uint32_t upperBound = 0;
		int16_t promotionCounterLimit = 0;
		int16_t demotionCounterLimit = 0;
		if (!state->isUnranked && TryGetRankedLpBounds(internalRank, &lowerBound, &upperBound, &promotionCounterLimit, &demotionCounterLimit))
		{
			const uint32_t cumulativeBase = GetCumulativeRankedLpBase(internalRank);
			const uint32_t rankSpan = upperBound - lowerBound;
			state->rawLowerThreshold = lowerBound;
			state->rawUpperThreshold = upperBound;
			state->cumulativeBase = cumulativeBase;
			state->rankSpan = rankSpan;
			uint32_t rankProgressLp = 0u;
			if (state->packedSubscore > lowerBound)
			{
				rankProgressLp = state->packedSubscore - lowerBound;
				if (rankProgressLp > rankSpan)
				{
					rankProgressLp = rankSpan;
				}
			}

			state->currentLp = cumulativeBase + rankProgressLp;
			state->lowerThreshold = cumulativeBase;
			state->nextThreshold = cumulativeBase + rankSpan;
			state->promotionCounterLimit = promotionCounterLimit > 0 ? static_cast<uint32_t>(promotionCounterLimit) : 0u;
			if (state->promotionCounterLimit == 0u)
			{
				state->promotionCounter = 0u;
			}
			else if (state->promotionCounter > state->promotionCounterLimit)
			{
				state->promotionCounter = state->promotionCounterLimit;
			}
			state->demotionCounterLimit = demotionCounterLimit > 0 ? static_cast<uint32_t>(demotionCounterLimit) : 0u;
			if (state->demotionCounterLimit == 0u)
			{
				state->demotionCounter = 0u;
			}
			else if (state->demotionCounter > state->demotionCounterLimit)
			{
				state->demotionCounter = state->demotionCounterLimit;
			}
			state->thresholdKnown = true;
			state->progress = ComputeRankedLpProgress(state->currentLp, state->lowerThreshold, state->nextThreshold);
			return;
		}

		state->currentLp = 0u;
		state->lowerThreshold = 0u;
		state->nextThreshold = 0u;
		state->rawLowerThreshold = 0u;
		state->rawUpperThreshold = 0u;
		state->cumulativeBase = 0u;
		state->rankSpan = 0u;
		state->promotionCounter = 0u;
		state->promotionCounterLimit = 0u;
		state->demotionCounter = 0u;
		state->demotionCounterLimit = 0u;
		state->thresholdKnown = false;
		state->progress = 0.0f;
	}

	void ApplyUploadedLpToDisplayState(const RankedUploadOverlayState& uploadState, RankedProgressDisplayState* state)
	{
		if (!state)
		{
			return;
		}

		state->visibleRank = uploadState.visibleRank;
		state->isUnranked = uploadState.visibleRank == 0u;
		state->rawPackedField00 = (uploadState.internalRank & 0xFFFFu) | ((uploadState.subscore & 0xFFFFu) << 16);
		state->packedSubscore = uploadState.subscore;
		ApplyRankedLpBoundsToDisplayState(uploadState.internalRank, state);
		state->lpFromUpload = true;
		state->valid = true;
	}

	uint32_t VisibleRankToInternalRank(uint32_t visibleRank)
	{
		return visibleRank > 0 ? (visibleRank - 1u) : 0u;
	}

	const char* GetRankDisplayName(uint32_t visibleRank, bool isUnranked)
	{
		if (isUnranked || visibleRank == 0u)
		{
			return "AUTH";
		}

		switch (visibleRank)
		{
		case 36u: return "Leader";
		case 37u: return "Hero";
		case 38u: return "Kisshin";
		case 39u: return "Hades";
		case 40u: return "Ruler";
		case 41u: return "SkillRank_997";
		case 42u: return "SkillRank_12290";
		default:
			break;
		}

		return nullptr;
	}

	int32_t HalvedRankedLpDelta(uint32_t rankGap)
	{
		const uint32_t shift = (std::min)(rankGap, 10u);
		const int32_t delta = 1024 >> shift;
		return delta > 0 ? delta : 1;
	}

	int32_t PredictWinRawLpDelta(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank < 10u)
		{
			return 100;
		}

		if (opponentInternalRank >= selfInternalRank)
		{
			if (selfInternalRank < 24u)
			{
				const uint32_t gap = opponentInternalRank - selfInternalRank;
				return 1024 + static_cast<int32_t>(gap * 256u);
			}
			return 1024;
		}

		return HalvedRankedLpDelta(selfInternalRank - opponentInternalRank);
	}

	int32_t PredictLossRawLpDelta(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank <= 9u)
		{
			return 0;
		}

		const uint32_t gap = selfInternalRank > opponentInternalRank
			? selfInternalRank - opponentInternalRank
			: opponentInternalRank - selfInternalRank;
		return -HalvedRankedLpDelta(gap);
	}

	bool RankedWinCanTriggerPromotionCounter(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank < 10u || selfInternalRank >= 35u)
		{
			return false;
		}

		const uint32_t gap = selfInternalRank > opponentInternalRank
			? selfInternalRank - opponentInternalRank
			: opponentInternalRank - selfInternalRank;
		return gap <= 2u;
	}

	int32_t PredictPromotionCounterGain(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (!RankedWinCanTriggerPromotionCounter(selfInternalRank, opponentInternalRank))
		{
			return 0;
		}

		int32_t gain = 1024;
		if (opponentInternalRank < selfInternalRank)
		{
			for (uint32_t rank = selfInternalRank; rank != opponentInternalRank; --rank)
			{
				gain = static_cast<int32_t>(static_cast<float>(gain) * kRankedPromotionCounterLowerMultiplier);
				if (gain < 1)
				{
					return 1;
				}
			}
			return gain;
		}

		const float higherMultiplier = selfInternalRank < 24u
			? kRankedPromotionCounterMidHigherMultiplier
			: kRankedPromotionCounterHighHigherMultiplier;
		for (uint32_t rank = opponentInternalRank; rank != selfInternalRank; --rank)
		{
			gain = static_cast<int32_t>(static_cast<float>(gain) * higherMultiplier);
			if (gain < 1)
			{
				return 1;
			}
		}
		return gain;
	}

	bool RankedLossAddsDemotionCounter(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank >= 24u && selfInternalRank < 29u)
		{
			return opponentInternalRank == selfInternalRank;
		}
		if (selfInternalRank >= 29u && selfInternalRank < 35u)
		{
			const uint32_t gap = selfInternalRank > opponentInternalRank
				? selfInternalRank - opponentInternalRank
				: opponentInternalRank - selfInternalRank;
			return gap <= 2u;
		}
		if (selfInternalRank >= 35u && selfInternalRank < 37u)
		{
			return opponentInternalRank >= 29u;
		}
		if (selfInternalRank >= 37u)
		{
			return opponentInternalRank >= 24u;
		}
		return false;
	}

	bool RankedWinResetsDemotionCounter(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank >= 24u && selfInternalRank < 29u)
		{
			return opponentInternalRank >= 22u;
		}
		if (selfInternalRank >= 29u && selfInternalRank < 38u)
		{
			return opponentInternalRank >= 24u;
		}
		if (selfInternalRank == 38u || selfInternalRank == 39u)
		{
			return opponentInternalRank >= 29u;
		}
		return false;
	}

	bool RankedLossResetsPromotionCounter(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		const uint32_t gap = selfInternalRank > opponentInternalRank
			? selfInternalRank - opponentInternalRank
			: opponentInternalRank - selfInternalRank;
		return gap <= 2u;
	}

	RankedPredictionOutcome PredictRankedWin(const RankedProgressDisplayState& self, uint32_t opponentInternalRank)
	{
		RankedPredictionOutcome outcome{};
		if (!self.valid || self.isUnranked || !self.thresholdKnown)
		{
			outcome.reason = "Current rank data unavailable";
			return outcome;
		}

		const uint32_t selfInternalRank = VisibleRankToInternalRank(self.visibleRank);
		const uint32_t rawSubscore = self.packedSubscore;
		const int32_t rawDelta = PredictWinRawLpDelta(selfInternalRank, opponentInternalRank);
		const bool highRankGateBlocksRankUp = selfInternalRank >= 35u && opponentInternalRank < selfInternalRank;
		if (highRankGateBlocksRankUp && self.rawUpperThreshold != 0u && rawSubscore >= self.rawUpperThreshold)
		{
			outcome.kind = RankedPredictionResultKind::Nothing;
			outcome.reason = "Can only rank up against your rank or higher.";
			return outcome;
		}

		const uint32_t rawUpper = self.rawUpperThreshold;
		const uint32_t afterRaw = rawUpper != 0u
			? (std::min)(rawUpper, rawSubscore + static_cast<uint32_t>((std::max)(rawDelta, 0)))
			: rawSubscore;
		const uint32_t beforeProgress = rawSubscore > self.rawLowerThreshold ? rawSubscore - self.rawLowerThreshold : 0u;
		const uint32_t afterProgress = afterRaw > self.rawLowerThreshold ? afterRaw - self.rawLowerThreshold : 0u;
		outcome.lpDelta = static_cast<int32_t>(afterProgress) - static_cast<int32_t>(beforeProgress);
		outcome.promotionCounterDelta = PredictPromotionCounterGain(selfInternalRank, opponentInternalRank);

		if (!highRankGateBlocksRankUp && rawUpper != 0u && afterRaw >= rawUpper && selfInternalRank < 39u)
		{
			outcome.kind = RankedPredictionResultKind::RankUp;
			outcome.resultingVisibleRank = self.visibleRank + 1u;
			outcome.reason = "LP Threshold Reached";
			return outcome;
		}

		if (self.promotionCounterLimit > 0u &&
			outcome.promotionCounterDelta > 0 &&
			self.promotionCounter + static_cast<uint32_t>(outcome.promotionCounterDelta) >= self.promotionCounterLimit)
		{
			outcome.kind = RankedPredictionResultKind::RankUp;
			outcome.resultingVisibleRank = self.visibleRank + 1u;
			outcome.reason = "Automatic Promotion Reached";
			return outcome;
		}

		outcome.kind = outcome.lpDelta != 0 ? RankedPredictionResultKind::LpDelta : RankedPredictionResultKind::Nothing;
		outcome.reason = outcome.kind == RankedPredictionResultKind::Nothing ? "LP already capped for this opponent." : "";
		return outcome;
	}

	RankedPredictionOutcome PredictRankedLoss(const RankedProgressDisplayState& self, uint32_t opponentInternalRank)
	{
		RankedPredictionOutcome outcome{};
		if (!self.valid || self.isUnranked || !self.thresholdKnown)
		{
			outcome.reason = "Current rank data unavailable";
			return outcome;
		}

		const uint32_t selfInternalRank = VisibleRankToInternalRank(self.visibleRank);
		const int32_t rawDelta = PredictLossRawLpDelta(selfInternalRank, opponentInternalRank);
		if (rawDelta == 0)
		{
			outcome.kind = RankedPredictionResultKind::Nothing;
			outcome.reason = "LV1-LV10 losses do not change LP.";
			return outcome;
		}

		const uint32_t rawLower = self.rawLowerThreshold;
		const uint32_t rawSubscore = self.packedSubscore;
		const uint32_t lossAmount = static_cast<uint32_t>(-rawDelta);
		const uint32_t afterRaw = rawSubscore > rawLower + lossAmount ? rawSubscore - lossAmount : rawLower;
		const uint32_t beforeProgress = rawSubscore > rawLower ? rawSubscore - rawLower : 0u;
		const uint32_t afterProgress = afterRaw > rawLower ? afterRaw - rawLower : 0u;
		outcome.lpDelta = static_cast<int32_t>(afterProgress) - static_cast<int32_t>(beforeProgress);

		const bool canRankDown = selfInternalRank > 19u && opponentInternalRank != 40u;
		if (canRankDown &&
			self.demotionCounterLimit > 0u &&
			RankedLossAddsDemotionCounter(selfInternalRank, opponentInternalRank))
		{
			outcome.demotionCounterDelta = 1;
		}

		if (canRankDown && afterRaw <= rawLower)
		{
			outcome.kind = RankedPredictionResultKind::RankDown;
			outcome.resultingVisibleRank = self.visibleRank > 1u ? self.visibleRank - 1u : 0u;
			outcome.reason = "LP Threshold Reached";
			return outcome;
		}

		if (canRankDown &&
			self.demotionCounterLimit > 0u &&
			outcome.demotionCounterDelta > 0 &&
			self.demotionCounter + static_cast<uint32_t>(outcome.demotionCounterDelta) >= self.demotionCounterLimit)
		{
			outcome.kind = RankedPredictionResultKind::RankDown;
			outcome.resultingVisibleRank = self.visibleRank > 1u ? self.visibleRank - 1u : 0u;
			outcome.reason = "Automatic Demotion Reached";
			return outcome;
		}

		outcome.kind = RankedPredictionResultKind::LpDelta;
		return outcome;
	}

	void DrawBoldText(ImDrawList* drawList, const ImVec2& pos, ImU32 color, const char* text);
	float CenteredTextOffsetX(float width, const char* text);
	void DrawCenteredBoldText(ImDrawList* drawList, const char* text, ImU32 color, float width);

	uint32_t GetKnownRankCount()
	{
		return static_cast<uint32_t>(sizeof(kRankedLpBoundsTable) / sizeof(kRankedLpBoundsTable[0]));
	}

	uint32_t ClampKnownInternalRank(uint32_t internalRank)
	{
		const uint32_t knownRankCount = GetKnownRankCount();
		if (knownRankCount == 0u)
		{
			return 0u;
		}
		return (std::min)(internalRank, knownRankCount - 1u);
	}

	const char* GetRankRulesBucketLabel(uint32_t internalRank)
	{
		if (internalRank < 10u)
		{
			return L("LV1-LV10 rules").c_str();
		}
		if (internalRank < 14u)
		{
			return L("LV11-LV14 rules").c_str();
		}
		if (internalRank < 18u)
		{
			return L("LV15-LV18 rules").c_str();
		}
		if (internalRank < 23u)
		{
			return L("LV19-LV23 rules").c_str();
		}
		if (internalRank < 28u)
		{
			return L("LV24-LV28 rules").c_str();
		}
		if (internalRank < 33u)
		{
			return L("LV29-LV33 rules").c_str();
		}
		if (internalRank == 33u)
		{
			return L("LV34 rules").c_str();
		}
		if (internalRank == 34u)
		{
			return L("LV35 rules").c_str();
		}
		if (internalRank == 35u)
		{
			return L("Leader rules").c_str();
		}
		if (internalRank == 36u)
		{
			return L("Hero rules").c_str();
		}
		if (internalRank == 37u)
		{
			return L("Kisshin rules").c_str();
		}
		if (internalRank == 38u)
		{
			return L("Hades rules").c_str();
		}
		return L("Ruler rules").c_str();
	}

	bool TryGetRankRulesBucketRange(uint32_t internalRank, uint32_t* outMinInternalRank, uint32_t* outMaxInternalRank)
	{
		uint32_t minRank = internalRank;
		uint32_t maxRank = internalRank;
		if (internalRank < 10u)
		{
			minRank = 0u;
			maxRank = 9u;
		}
		else if (internalRank < 14u)
		{
			minRank = 10u;
			maxRank = 13u;
		}
		else if (internalRank < 18u)
		{
			minRank = 14u;
			maxRank = 17u;
		}
		else if (internalRank < 23u)
		{
			minRank = 18u;
			maxRank = 22u;
		}
		else if (internalRank < 28u)
		{
			minRank = 23u;
			maxRank = 27u;
		}
		else if (internalRank < 33u)
		{
			minRank = 28u;
			maxRank = 32u;
		}

		if (outMinInternalRank)
		{
			*outMinInternalRank = minRank;
		}
		if (outMaxInternalRank)
		{
			*outMaxInternalRank = maxRank;
		}
		return minRank != maxRank;
	}

	std::string FormatRankRulesRankName(uint32_t internalRank)
	{
		return FormatVisibleRankLabel(InternalRankToVisibleRank(ClampKnownInternalRank(internalRank), false), false);
	}

	std::string FormatRankRulesRange(uint32_t minInternalRank, uint32_t maxInternalRank)
	{
		if (minInternalRank == maxInternalRank)
		{
			return FormatRankRulesRankName(minInternalRank);
		}
		return FormatText(
			L("%s - %s").c_str(),
			FormatRankRulesRankName(minInternalRank).c_str(),
			FormatRankRulesRankName(maxInternalRank).c_str());
	}

	std::string FormatRankRulesBucketSubtitle(uint32_t internalRank)
	{
		uint32_t minRank = 0u;
		uint32_t maxRank = 0u;
		if (!TryGetRankRulesBucketRange(internalRank, &minRank, &maxRank))
		{
			return std::string();
		}

		return FormatText(
			L("The same type of rules as this rank apply from %s to %s.").c_str(),
			FormatRankRulesRankName(minRank).c_str(),
			FormatRankRulesRankName(maxRank).c_str());
	}

	void CenterNextRankedRulesPopup()
	{
		RankedUi::CenterNextModalOnOpen();
	}

	struct RankedRulesTextSpan
	{
		std::string text;
		ImVec4 color;
	};

	void AppendTextSpan(std::vector<RankedRulesTextSpan>& spans, const std::string& text, const ImVec4& color)
	{
		if (!text.empty())
		{
			spans.push_back({ text, color });
		}
	}

	void AppendRankNameSpan(std::vector<RankedRulesTextSpan>& spans, uint32_t internalRank)
	{
		const uint32_t visibleRank = InternalRankToVisibleRank(ClampKnownInternalRank(internalRank), false);
		AppendTextSpan(spans, FormatVisibleRankLabel(visibleRank, false), GetVisibleRankColor(visibleRank, false));
	}

	void AppendRankRangeSpans(
		std::vector<RankedRulesTextSpan>& spans,
		uint32_t minInternalRank,
		uint32_t maxInternalRank,
		const ImVec4& normalText)
	{
		AppendTextSpan(spans, std::string(L("rank")) + " ", normalText);
		AppendRankNameSpan(spans, minInternalRank);
		if (minInternalRank != maxInternalRank)
		{
			AppendTextSpan(spans, std::string(" ") + L("to") + " ", normalText);
			AppendRankNameSpan(spans, maxInternalRank);
		}
	}

	std::vector<std::string> SplitRankedRulesTextTokens(const std::string& text)
	{
		std::vector<std::string> tokens;
		size_t pos = 0u;
		while (pos < text.size())
		{
			size_t next = pos;
			while (next < text.size() && text[next] != ' ')
			{
				++next;
			}
			while (next < text.size() && text[next] == ' ')
			{
				++next;
			}
			tokens.push_back(text.substr(pos, next - pos));
			pos = next;
		}
		return tokens;
	}

	struct RankedRulesWrappedLinePart
	{
		std::string text;
		ImVec4 color;
	};

	struct RankedRulesWrappedLine
	{
		std::vector<RankedRulesWrappedLinePart> parts;
		float width = 0.0f;
	};

	std::vector<RankedRulesWrappedLine> BuildRankedRulesWrappedLines(const std::vector<RankedRulesTextSpan>& spans, float wrapWidth)
	{
		std::vector<RankedRulesWrappedLine> lines;
		RankedRulesWrappedLine currentLine{};
		const float maxWidth = (std::max)(wrapWidth, 1.0f);
		for (const RankedRulesTextSpan& span : spans)
		{
			const std::vector<std::string> tokens = SplitRankedRulesTextTokens(span.text);
			for (const std::string& token : tokens)
			{
				if (token.empty())
				{
					continue;
				}
				const float tokenWidth = ImGui::CalcTextSize(token.c_str()).x;
				// Punctuation stays with the word before it ("LV27." never leaves a lone "." below).
				const bool punctuation = token[0] == '.' || token[0] == ',' || token[0] == ')' || token[0] == ':';
				if (!currentLine.parts.empty() && currentLine.width + tokenWidth > maxWidth && !punctuation)
				{
					lines.push_back(currentLine);
					currentLine = {};
				}
				currentLine.parts.push_back({ token, span.color });
				currentLine.width += tokenWidth;
			}
		}
		if (!currentLine.parts.empty() || lines.empty())
		{
			lines.push_back(currentLine);
		}
		return lines;
	}

	float CalcRankedRulesWrappedSpansHeight(const std::vector<RankedRulesTextSpan>& spans, float wrapWidth)
	{
		const std::vector<RankedRulesWrappedLine> lines = BuildRankedRulesWrappedLines(spans, wrapWidth);
		return static_cast<float>(lines.size()) * ImGui::GetTextLineHeight();
	}

	void DrawRankedRulesWrappedSpansEx(const std::vector<RankedRulesTextSpan>& spans, float wrapWidth, bool centerLines)
	{
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		const ImVec2 start = ImGui::GetCursorScreenPos();
		const float lineHeight = ImGui::GetTextLineHeight();
		const std::vector<RankedRulesWrappedLine> lines = BuildRankedRulesWrappedLines(spans, wrapWidth);
		float y = start.y;
		for (const RankedRulesWrappedLine& line : lines)
		{
			float x = start.x;
			if (centerLines && line.width < wrapWidth)
			{
				x += (wrapWidth - line.width) * 0.5f;
			}
			for (const RankedRulesWrappedLinePart& part : line.parts)
			{
				drawList->AddText(ImVec2(x, y), ImGui::GetColorU32(part.color), part.text.c_str());
				x += ImGui::CalcTextSize(part.text.c_str()).x;
			}
			y += lineHeight;
		}

		ImGui::Dummy(ImVec2(wrapWidth, static_cast<float>(lines.size()) * lineHeight));
	}

	void DrawRankedRulesWrappedSpans(const std::vector<RankedRulesTextSpan>& spans, float wrapWidth)
	{
		DrawRankedRulesWrappedSpansEx(spans, wrapWidth, false);
	}

	bool TryGetQualifiedRankRange(
		uint32_t selfInternalRank,
		bool(*predicate)(uint32_t, uint32_t),
		uint32_t* outMinInternalRank,
		uint32_t* outMaxInternalRank)
	{
		bool found = false;
		uint32_t minRank = 0u;
		uint32_t maxRank = 0u;
		const uint32_t knownRankCount = GetKnownRankCount();
		for (uint32_t opponentRank = 0; opponentRank < knownRankCount; ++opponentRank)
		{
			if (!predicate(selfInternalRank, opponentRank))
			{
				continue;
			}

			if (!found)
			{
				minRank = opponentRank;
				maxRank = opponentRank;
				found = true;
			}
			else
			{
				minRank = (std::min)(minRank, opponentRank);
				maxRank = (std::max)(maxRank, opponentRank);
			}
		}

		if (!found)
		{
			return false;
		}
		if (outMinInternalRank)
		{
			*outMinInternalRank = minRank;
		}
		if (outMaxInternalRank)
		{
			*outMaxInternalRank = maxRank;
		}
		return true;
	}

	uint32_t GetCumulativeRankedLpForRaw(uint32_t internalRank, uint32_t rawLp)
	{
		uint32_t lowerBound = 0u;
		uint32_t upperBound = 0u;
		if (!TryGetRankedLpBounds(internalRank, &lowerBound, &upperBound, nullptr, nullptr))
		{
			return 0u;
		}

		const uint32_t base = GetCumulativeRankedLpBase(internalRank);
		const uint32_t span = upperBound > lowerBound ? upperBound - lowerBound : 0u;
		uint32_t progress = rawLp > lowerBound ? rawLp - lowerBound : 0u;
		if (progress > span)
		{
			progress = span;
		}
		return base + progress;
	}

	std::vector<RankedRulesTextSpan> FormatRankRulesWinCellSpans(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		const int32_t lpDelta = PredictWinRawLpDelta(selfInternalRank, opponentInternalRank);
		const int32_t promotionDelta = PredictPromotionCounterGain(selfInternalRank, opponentInternalRank);
		int16_t demotionLimit = 0;
		TryGetRankedLpBounds(selfInternalRank, nullptr, nullptr, nullptr, &demotionLimit);
		std::vector<RankedRulesTextSpan> spans;
		AppendTextSpan(spans, FormatText(L("%+d LP").c_str(), lpDelta), g_rankedOverlayTuning.predictionWinColor);
		if (promotionDelta > 0)
		{
			AppendTextSpan(spans, " (", g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, FormatText(L("%+d Promotion Counter").c_str(), promotionDelta), g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, ")", g_rankedOverlayTuning.predictionReasonColor);
		}
		if (demotionLimit > 0 && RankedWinResetsDemotionCounter(selfInternalRank, opponentInternalRank))
		{
			AppendTextSpan(spans, " ", g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, L("(resets Demotion Counter)").c_str(), g_rankedOverlayTuning.predictionReasonColor);
		}
		return spans;
	}

	std::vector<RankedRulesTextSpan> FormatRankRulesLossCellSpans(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		const int32_t lpDelta = PredictLossRawLpDelta(selfInternalRank, opponentInternalRank);
		int16_t promotionLimit = 0;
		TryGetRankedLpBounds(selfInternalRank, nullptr, nullptr, &promotionLimit, nullptr);
		std::vector<RankedRulesTextSpan> spans;
		AppendTextSpan(spans, FormatText(L("%+d LP").c_str(), lpDelta), g_rankedOverlayTuning.predictionLossColor);
		if (RankedLossAddsDemotionCounter(selfInternalRank, opponentInternalRank))
		{
			AppendTextSpan(spans, " (", g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, L("+1 Demotion Counter").c_str(), g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, ")", g_rankedOverlayTuning.predictionReasonColor);
		}
		if (promotionLimit > 0 && RankedLossResetsPromotionCounter(selfInternalRank, opponentInternalRank))
		{
			AppendTextSpan(spans, " ", g_rankedOverlayTuning.predictionReasonColor);
			AppendTextSpan(spans, L("(resets Promotion Counter)").c_str(), g_rankedOverlayTuning.predictionReasonColor);
		}
		return spans;
	}

	bool RankRulesOpponentRankMatters(uint32_t selfInternalRank, uint32_t opponentInternalRank)
	{
		if (selfInternalRank < 10u)
		{
			return false;
		}

		int16_t promotionLimit = 0;
		int16_t demotionLimit = 0;
		TryGetRankedLpBounds(selfInternalRank, nullptr, nullptr, &promotionLimit, &demotionLimit);
		const int32_t winDelta = PredictWinRawLpDelta(selfInternalRank, opponentInternalRank);
		const int32_t lossDelta = PredictLossRawLpDelta(selfInternalRank, opponentInternalRank);
		const int32_t lossMagnitude = lossDelta < 0 ? -lossDelta : lossDelta;

		return winDelta >= 1 ||
			lossMagnitude >= 1 ||
			PredictPromotionCounterGain(selfInternalRank, opponentInternalRank) > 0 ||
			(demotionLimit > 0 && RankedLossAddsDemotionCounter(selfInternalRank, opponentInternalRank)) ||
			(demotionLimit > 0 && RankedWinResetsDemotionCounter(selfInternalRank, opponentInternalRank)) ||
			(promotionLimit > 0 && RankedLossResetsPromotionCounter(selfInternalRank, opponentInternalRank));
	}

	struct RankedRulesLpTableRow
	{
		bool anyRank = false;
		uint32_t opponentInternalRank = 0u;
	};

	std::vector<RankedRulesLpTableRow> BuildRankedRulesLpTableRows(uint32_t selfInternalRank)
	{
		std::vector<RankedRulesLpTableRow> rows;
		if (selfInternalRank < 10u)
		{
			rows.push_back({ true, selfInternalRank });
			return rows;
		}

		bool found = false;
		uint32_t minRank = selfInternalRank;
		uint32_t maxRank = selfInternalRank;
		const uint32_t knownRankCount = GetKnownRankCount();
		for (uint32_t opponentRank = 0u; opponentRank < knownRankCount; ++opponentRank)
		{
			if (!RankRulesOpponentRankMatters(selfInternalRank, opponentRank))
			{
				continue;
			}

			if (!found)
			{
				minRank = opponentRank;
				maxRank = opponentRank;
				found = true;
			}
			else
			{
				minRank = (std::min)(minRank, opponentRank);
				maxRank = (std::max)(maxRank, opponentRank);
			}
		}

		if (!found)
		{
			minRank = selfInternalRank;
			maxRank = selfInternalRank;
		}
		for (int opponentRank = static_cast<int>(maxRank); opponentRank >= static_cast<int>(minRank); --opponentRank)
		{
			rows.push_back({ false, static_cast<uint32_t>(opponentRank) });
		}
		return rows;
	}

	std::string FormatRankRulesQualifiedRange(
		uint32_t selfInternalRank,
		bool(*predicate)(uint32_t, uint32_t))
	{
		uint32_t minRank = 0u;
		uint32_t maxRank = 0u;
		if (!TryGetQualifiedRankRange(selfInternalRank, predicate, &minRank, &maxRank))
		{
			return L("none").c_str();
		}
		return FormatRankRulesRange(minRank, maxRank);
	}

	bool RankHasHighRankGate(uint32_t internalRank)
	{
		return internalRank >= 35u;
	}

	bool TryGetRankedRuleFacts(
		uint32_t internalRank,
		uint32_t* lowerLp,
		uint32_t* upperLp,
		uint32_t* lpSpan,
		int16_t* promotionLimit,
		int16_t* demotionLimit)
	{
		uint32_t rawLower = 0u;
		uint32_t rawUpper = 0u;
		int16_t promotion = 0;
		int16_t demotion = 0;
		if (!TryGetRankedLpBounds(internalRank, &rawLower, &rawUpper, &promotion, &demotion))
		{
			return false;
		}
		const uint32_t lower = GetCumulativeRankedLpForRaw(internalRank, rawLower);
		const uint32_t upper = GetCumulativeRankedLpForRaw(internalRank, rawUpper);
		if (lowerLp)
		{
			*lowerLp = lower;
		}
		if (upperLp)
		{
			*upperLp = upper;
		}
		if (lpSpan)
		{
			*lpSpan = upper > lower ? upper - lower : 0u;
		}
		if (promotionLimit)
		{
			*promotionLimit = promotion;
		}
		if (demotionLimit)
		{
			*demotionLimit = demotion;
		}
		return true;
	}

	std::vector<std::vector<RankedRulesTextSpan>> BuildRankedRuleComparisonBullets(
		uint32_t leftRank,
		uint32_t rightRank,
		const ImVec4& normalText,
		const ImVec4& mutedText,
		const ImVec4& thresholdText)
	{
		std::vector<std::vector<RankedRulesTextSpan>> bullets;
		uint32_t leftLower = 0u;
		uint32_t leftUpper = 0u;
		uint32_t leftSpan = 0u;
		uint32_t rightLower = 0u;
		uint32_t rightUpper = 0u;
		uint32_t rightSpan = 0u;
		int16_t leftPromotion = 0;
		int16_t leftDemotion = 0;
		int16_t rightPromotion = 0;
		int16_t rightDemotion = 0;
		TryGetRankedRuleFacts(leftRank, &leftLower, &leftUpper, &leftSpan, &leftPromotion, &leftDemotion);
		TryGetRankedRuleFacts(rightRank, &rightLower, &rightUpper, &rightSpan, &rightPromotion, &rightDemotion);

		const auto appendRangeSpans = [&](std::vector<RankedRulesTextSpan>& spans, uint32_t rank, bool(*predicate)(uint32_t, uint32_t))
		{
			uint32_t minRank = 0u;
			uint32_t maxRank = 0u;
			if (!TryGetQualifiedRankRange(rank, predicate, &minRank, &maxRank))
			{
				AppendTextSpan(spans, L("none").c_str(), mutedText);
				return;
			}
			AppendRankNameSpan(spans, minRank);
			if (minRank != maxRank)
			{
				AppendTextSpan(spans, std::string(" ") + L("to") + " ", normalText);
				AppendRankNameSpan(spans, maxRank);
			}
		};

		if (leftLower != rightLower || leftUpper != rightUpper || leftSpan != rightSpan)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendRankNameSpan(spans, leftRank);
			AppendTextSpan(spans, std::string(" ") + L("LP range is").c_str() + " ", normalText);
			AppendTextSpan(spans, FormatText("%u-%u LP", leftLower, leftUpper), thresholdText);
			AppendTextSpan(spans, FormatText(" (%u LP). ", leftSpan), mutedText);
			AppendRankNameSpan(spans, rightRank);
			AppendTextSpan(spans, std::string(" ") + L("LP range is").c_str() + " ", normalText);
			AppendTextSpan(spans, FormatText("%u-%u LP", rightLower, rightUpper), thresholdText);
			AppendTextSpan(spans, FormatText(" (%u LP). ", rightSpan), mutedText);
			if (leftSpan != rightSpan)
			{
				const uint32_t bigger = leftSpan > rightSpan ? leftSpan - rightSpan : rightSpan - leftSpan;
				const uint32_t biggerRank = leftSpan > rightSpan ? leftRank : rightRank;
				AppendRankNameSpan(spans, biggerRank);
				AppendTextSpan(spans, " " + FormatText(L("has a bigger LP range by %u LP.").c_str(), bigger), normalText);
			}
			bullets.push_back(spans);
		}

		const bool leftGate = RankHasHighRankGate(leftRank);
		const bool rightGate = RankHasHighRankGate(rightRank);
		if (leftGate != rightGate)
		{
			std::vector<RankedRulesTextSpan> spans;
			const uint32_t gateRank = leftGate ? leftRank : rightRank;
			const uint32_t nonGateRank = leftGate ? rightRank : leftRank;
			AppendRankNameSpan(spans, gateRank);
			AppendTextSpan(spans, std::string(" ") + L("can fill its LP bar against lower ranks, but can only rank up by beating its own rank or higher.") + " ", normalText);
			AppendRankNameSpan(spans, nonGateRank);
			AppendTextSpan(spans, std::string(" ") + L("does not have this rule."), normalText);
			bullets.push_back(spans);
		}

		if ((leftPromotion > 0) != (rightPromotion > 0) || leftPromotion != rightPromotion)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendRankNameSpan(spans, leftRank);
			AppendTextSpan(spans, std::string(" ") + L("promotion counter").c_str() + " ", normalText);
			AppendTextSpan(spans, leftPromotion > 0 ? FormatText(L("is enabled at %d points").c_str(), static_cast<int>(leftPromotion)) : L("is disabled").c_str(), mutedText);
			AppendTextSpan(spans, ". ", normalText);
			AppendRankNameSpan(spans, rightRank);
			AppendTextSpan(spans, std::string(" ") + L("promotion counter").c_str() + " ", normalText);
			AppendTextSpan(spans, rightPromotion > 0 ? FormatText(L("is enabled at %d points").c_str(), static_cast<int>(rightPromotion)) : L("is disabled").c_str(), mutedText);
			AppendTextSpan(spans, ".", normalText);
			bullets.push_back(spans);
		}

		if (leftPromotion > 0 && rightPromotion > 0)
		{
			const std::string leftPromotionRange = FormatRankRulesQualifiedRange(leftRank, RankedWinCanTriggerPromotionCounter);
			const std::string rightPromotionRange = FormatRankRulesQualifiedRange(rightRank, RankedWinCanTriggerPromotionCounter);
			if (leftPromotionRange != rightPromotionRange)
			{
				std::vector<RankedRulesTextSpan> spans;
				AppendRankNameSpan(spans, leftRank);
				AppendTextSpan(spans, std::string(" ") + L("promotion counter gain applies against").c_str() + " ", normalText);
				appendRangeSpans(spans, leftRank, RankedWinCanTriggerPromotionCounter);
				AppendTextSpan(spans, ". ", normalText);
				AppendRankNameSpan(spans, rightRank);
				AppendTextSpan(spans, std::string(" ") + L("promotion counter gain applies against").c_str() + " ", normalText);
				appendRangeSpans(spans, rightRank, RankedWinCanTriggerPromotionCounter);
				AppendTextSpan(spans, ".", normalText);
				bullets.push_back(spans);
			}

			const std::string leftPromotionResetRange = FormatRankRulesQualifiedRange(leftRank, RankedLossResetsPromotionCounter);
			const std::string rightPromotionResetRange = FormatRankRulesQualifiedRange(rightRank, RankedLossResetsPromotionCounter);
			if (leftPromotionResetRange != rightPromotionResetRange)
			{
				std::vector<RankedRulesTextSpan> spans;
				AppendRankNameSpan(spans, leftRank);
				AppendTextSpan(spans, std::string(" ") + L("resets promotion points by losing to").c_str() + " ", normalText);
				appendRangeSpans(spans, leftRank, RankedLossResetsPromotionCounter);
				AppendTextSpan(spans, ". ", normalText);
				AppendRankNameSpan(spans, rightRank);
				AppendTextSpan(spans, std::string(" ") + L("resets promotion points by losing to").c_str() + " ", normalText);
				appendRangeSpans(spans, rightRank, RankedLossResetsPromotionCounter);
				AppendTextSpan(spans, ".", normalText);
				bullets.push_back(spans);
			}
		}

		if ((leftDemotion > 0) != (rightDemotion > 0) || leftDemotion != rightDemotion)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendRankNameSpan(spans, leftRank);
			AppendTextSpan(spans, std::string(" ") + L("demotion counter").c_str() + " ", normalText);
			AppendTextSpan(spans, leftDemotion > 0 ? FormatText(L("is enabled at %d strikes").c_str(), static_cast<int>(leftDemotion)) : L("is disabled").c_str(), mutedText);
			AppendTextSpan(spans, ". ", normalText);
			AppendRankNameSpan(spans, rightRank);
			AppendTextSpan(spans, std::string(" ") + L("demotion counter").c_str() + " ", normalText);
			AppendTextSpan(spans, rightDemotion > 0 ? FormatText(L("is enabled at %d strikes").c_str(), static_cast<int>(rightDemotion)) : L("is disabled").c_str(), mutedText);
			AppendTextSpan(spans, ".", normalText);
			bullets.push_back(spans);
		}

		if (leftDemotion > 0 && rightDemotion > 0)
		{
			const std::string leftDemotionRange = FormatRankRulesQualifiedRange(leftRank, RankedLossAddsDemotionCounter);
			const std::string rightDemotionRange = FormatRankRulesQualifiedRange(rightRank, RankedLossAddsDemotionCounter);
			if (leftDemotionRange != rightDemotionRange)
			{
				std::vector<RankedRulesTextSpan> spans;
				AppendRankNameSpan(spans, leftRank);
				AppendTextSpan(spans, std::string(" ") + L("adds demotion strikes when losing to").c_str() + " ", normalText);
				appendRangeSpans(spans, leftRank, RankedLossAddsDemotionCounter);
				AppendTextSpan(spans, ". ", normalText);
				AppendRankNameSpan(spans, rightRank);
				AppendTextSpan(spans, std::string(" ") + L("adds demotion strikes when losing to").c_str() + " ", normalText);
				appendRangeSpans(spans, rightRank, RankedLossAddsDemotionCounter);
				AppendTextSpan(spans, ".", normalText);
				bullets.push_back(spans);
			}

			const std::string leftDemotionResetRange = FormatRankRulesQualifiedRange(leftRank, RankedWinResetsDemotionCounter);
			const std::string rightDemotionResetRange = FormatRankRulesQualifiedRange(rightRank, RankedWinResetsDemotionCounter);
			if (leftDemotionResetRange != rightDemotionResetRange)
			{
				std::vector<RankedRulesTextSpan> spans;
				AppendRankNameSpan(spans, leftRank);
				AppendTextSpan(spans, std::string(" ") + L("resets demotion strikes by winning against").c_str() + " ", normalText);
				appendRangeSpans(spans, leftRank, RankedWinResetsDemotionCounter);
				AppendTextSpan(spans, ". ", normalText);
				AppendRankNameSpan(spans, rightRank);
				AppendTextSpan(spans, std::string(" ") + L("resets demotion strikes by winning against").c_str() + " ", normalText);
				appendRangeSpans(spans, rightRank, RankedWinResetsDemotionCounter);
				AppendTextSpan(spans, ".", normalText);
				bullets.push_back(spans);
			}
		}

		if (bullets.empty())
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendTextSpan(spans, L("No rule differences were detected for these ranks.").c_str(), mutedText);
			bullets.push_back(spans);
		}
		return bullets;
	}

	// ---- The rules windows and the ladder in the mod's look (LabUi, the F1 menu's widgets) ----

	// 87087 -> "87,087".
	std::string FormatRankedCount(uint32_t value)
	{
		std::string digits = std::to_string(value);
		for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3)
		{
			digits.insert(static_cast<size_t>(at), ",");
		}
		return digits;
	}

	ImU32 RankedColorU32(const ImVec4& color, float alpha)
	{
		return ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, color.w * alpha));
	}

	ImVec4 RankedInternalRankColor(uint32_t internalRank)
	{
		return GetVisibleRankColor(InternalRankToVisibleRank(ClampKnownInternalRank(internalRank), false), false);
	}

	// A rank's name in a rounded tag of its colour (the rank history's chip, sized with the font).
	// fill: how strongly it is filled (picked / hovered tags fill more).
	ImVec2 CalcRankTagSize(const char* label, float minWidth = 0.0f)
	{
		const float em = LabUi::Em();
		return ImVec2((std::max)(minWidth, ImGui::CalcTextSize(label).x + 14.0f * em), ImGui::GetTextLineHeight() + 6.0f * em);
	}

	void DrawRankTagAt(ImDrawList* draw, const ImVec2& pos, const ImVec2& size, const char* label, const ImVec4& color, float fill)
	{
		const float em = LabUi::Em();
		const ImVec2 tagMax(pos.x + size.x, pos.y + size.y);
		draw->AddRectFilled(pos, tagMax, RankedColorU32(color, fill), 5.0f * em);
		draw->AddRect(pos, tagMax, RankedColorU32(color, 0.70f), 5.0f * em, 0, 1.0f * em);
		const ImVec2 textSize = ImGui::CalcTextSize(label);
		draw->AddText(ImVec2(pos.x + (size.x - textSize.x) * 0.5f, pos.y + (size.y - textSize.y) * 0.5f),
			RankedColorU32(color, 1.0f), label);
	}

	// Coloured spans drawn straight onto the draw list, wrapped at `width` and centred in a cell
	// (no ImGui items, so a table row stays one item).
	void DrawRankedSpansInCell(ImDrawList* draw, const std::vector<RankedRulesTextSpan>& spans,
		const ImVec2& cellMin, float width, float height)
	{
		const std::vector<RankedRulesWrappedLine> lines = BuildRankedRulesWrappedLines(spans, width);
		const float lineHeight = ImGui::GetTextLineHeight();
		float y = cellMin.y + (height - lineHeight * static_cast<float>(lines.size())) * 0.5f;
		for (const RankedRulesWrappedLine& line : lines)
		{
			float x = cellMin.x + (line.width < width ? (width - line.width) * 0.5f : 0.0f);
			for (const RankedRulesWrappedLinePart& part : line.parts)
			{
				draw->AddText(ImVec2(x, y), ImGui::GetColorU32(part.color), part.text.c_str());
				x += ImGui::CalcTextSize(part.text.c_str()).x;
			}
			y += lineHeight;
		}
	}

	enum RankedRuleMark { RankedRuleMark_Up, RankedRuleMark_Down, RankedRuleMark_Info, RankedRuleMark_Top };

	// One rule: a small mark (up = green, down = red, a dot for a note), then its sentence.
	void DrawRankRuleItem(const std::vector<RankedRulesTextSpan>& spans, RankedRuleMark mark)
	{
		const float em = LabUi::Em();
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float markW = 16.0f * em;
		const ImVec2 c(pos.x + 6.0f * em, pos.y + ImGui::GetTextLineHeight() * 0.5f);
		const float s = 4.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		switch (mark)
		{
		case RankedRuleMark_Up:
			draw->AddTriangleFilled(ImVec2(c.x, c.y - s), ImVec2(c.x + s, c.y + s * 0.7f), ImVec2(c.x - s, c.y + s * 0.7f), LabUi::Good());
			break;
		case RankedRuleMark_Down:
			draw->AddTriangleFilled(ImVec2(c.x - s, c.y - s * 0.7f), ImVec2(c.x + s, c.y - s * 0.7f), ImVec2(c.x, c.y + s), LabUi::Bad());
			break;
		case RankedRuleMark_Top:
			LabUi::DrawIcon(draw, LabUi::Icon_StarFilled, c, 11.0f * em, LabUi::Gold());
			break;
		default:
			draw->AddCircleFilled(c, 2.5f * em, LabUi::Faint());
			break;
		}
		ImGui::SetCursorScreenPos(ImVec2(pos.x + markW, pos.y));
		DrawRankedRulesWrappedSpans(spans, ImGui::GetContentRegionAvail().x);
	}

	void DrawRankRuleItemText(const std::string& text, const ImVec4& color, RankedRuleMark mark)
	{
		std::vector<RankedRulesTextSpan> spans;
		AppendTextSpan(spans, text, color);
		DrawRankRuleItem(spans, mark);
	}

	// A small stat: a faint label over a value, the explanation on hover (the combo window's look).
	void DrawRankRulesStat(const char* id, const char* label, const std::string& value, ImU32 colour, float width, const char* tip)
	{
		const float em = LabUi::Em();
		ImGui::PushID(id);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetTextLineHeight() * 2.0f + 14.0f * em;
		ImGui::InvisibleButton("##stat", ImVec2(width, h));
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), ImGui::IsItemHovered() ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
		LabUi::TextEllipsis(draw, ImVec2(p.x + 8.0f * em, p.y + 5.0f * em), p.x + width - 6.0f * em, label, LabUi::Faint());
		LabUi::TextEllipsis(draw, ImVec2(p.x + 8.0f * em, p.y + 7.0f * em + ImGui::GetTextLineHeight()), p.x + width - 6.0f * em, value.c_str(), colour);
		LabUi::ItemTip(tip);
		ImGui::PopID();
	}

	// Picks a rank: one line per set of ranks that share the same rules, one tag per rank.
	// highlighted = the tag drawn as picked (UINT32_MAX for none). Returns true on a click.
	bool DrawRankPicker(const char* id, uint32_t highlighted, uint32_t* outPicked)
	{
		struct PickerRow { std::string label; uint32_t first; uint32_t last; };
		std::vector<PickerRow> rows;
		const uint32_t knownRankCount = GetKnownRankCount();
		for (uint32_t rank = 0u; rank < knownRankCount;)
		{
			uint32_t minRank = rank;
			uint32_t maxRank = rank;
			if (TryGetRankRulesBucketRange(rank, &minRank, &maxRank))
			{
				rows.push_back({ GetRankRulesBucketLabel(rank), minRank, maxRank });
				rank = maxRank + 1u;
				continue;
			}
			// From here on every rank has rules of its own: one line for all of them.
			rows.push_back({ L("Rules of their own"), rank, knownRankCount - 1u });
			break;
		}

		const float em = LabUi::Em();
		float labelWidth = 0.0f;
		for (const PickerRow& row : rows)
		{
			labelWidth = (std::max)(labelWidth, ImGui::CalcTextSize(row.label.c_str()).x);
		}
		labelWidth += 14.0f * em;
		const float tagMinWidth = ImGui::CalcTextSize("LV35").x + 16.0f * em;
		const float gap = 4.0f * em;

		bool picked = false;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		ImGui::PushID(id);
		for (const PickerRow& row : rows)
		{
			const ImVec2 rowPos = ImGui::GetCursorScreenPos();
			const float tagHeight = CalcRankTagSize("LV1").y;
			draw->AddText(ImVec2(rowPos.x, rowPos.y + (tagHeight - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Faint(), row.label.c_str());
			float x = rowPos.x + labelWidth;
			for (uint32_t rank = row.first; rank <= row.last; ++rank)
			{
				const std::string name = FormatRankRulesRankName(rank);
				const ImVec2 size = CalcRankTagSize(name.c_str(), tagMinWidth);
				ImGui::SetCursorScreenPos(ImVec2(x, rowPos.y));
				ImGui::PushID(static_cast<int>(rank));
				if (ImGui::InvisibleButton("##rank", size))
				{
					*outPicked = rank;
					picked = true;
				}
				const bool hovered = ImGui::IsItemHovered();
				ImGui::PopID();
				const bool on = rank == highlighted;
				DrawRankTagAt(draw, ImVec2(x, rowPos.y), size, name.c_str(), RankedInternalRankColor(rank),
					on ? 0.50f : hovered ? 0.30f : 0.10f);
				if (on)
				{
					draw->AddRect(ImVec2(x - 2.0f * em, rowPos.y - 2.0f * em), ImVec2(x + size.x + 2.0f * em, rowPos.y + size.y + 2.0f * em),
						LabUi::Text(0.85f), 7.0f * em, 0, 1.5f * em);
				}
				if (hovered)
				{
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					uint32_t lowerLp = 0u;
					uint32_t upperLp = 0u;
					if (TryGetRankedRuleFacts(rank, &lowerLp, &upperLp, nullptr, nullptr, nullptr))
					{
						ImGui::SetTooltip("%s: %u - %u LP", name.c_str(), lowerLp, upperLp);
					}
				}
				x += size.x + gap;
			}
			ImGui::SetCursorScreenPos(rowPos);
			ImGui::Dummy(ImVec2(x - gap - rowPos.x, tagHeight));
			ImGui::Dummy(ImVec2(1.0f, 1.0f * em));
		}
		ImGui::PopID();
		return picked;
	}

	// A modal for picking a rank, sized to the picker. False when it is not open.
	bool BeginRankPickerModal(const char* title, bool* openRequested)
	{
		if (*openRequested)
		{
			ImGui::OpenPopup(title);
			*openRequested = false;
		}
		CenterNextRankedRulesPopup();
		ImGui::SetNextWindowBgAlpha(0.97f);
		bool open = true;
		if (!ImGui::BeginPopupModal(title, &open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings))
		{
			return false;
		}
		if (!open)
		{
			ImGui::EndPopup();
			return false;
		}
		return true;
	}

	void EndRankPickerModal()
	{
		ImGui::Spacing();
		ImGui::TextDisabled("%s", L("Ranks on the same line follow the same rules.").c_str());
		ImGui::EndPopup();
	}

	void OpenRankedRulesDialogForRank(uint32_t internalRank)
	{
		g_rankedRulesDialog.selectedInternalRank = ClampKnownInternalRank(internalRank);
		g_rankedRulesDialog.openRequested = true;
	}

	void DrawRankedRuleComparisonDialog()
	{
		LabUi::Scope look;
		if (g_rankedRulesDialog.compareDialogOpenRequested)
		{
			ImGui::OpenPopup(L("Rank comparison###RankedRulesComparison").c_str());
			g_rankedRulesDialog.compareDialogOpenRequested = false;
		}

		const float em = LabUi::Em();
		CenterNextRankedRulesPopup();
		RankedUi::SetNextModalDefaultSize(560.0f * em, 460.0f * em);
		ImGui::SetNextWindowBgAlpha(0.97f);
		bool comparisonOpen = true;
		if (!ImGui::BeginPopupModal(L("Rank comparison###RankedRulesComparison").c_str(), &comparisonOpen, ImGuiWindowFlags_NoCollapse))
		{
			return;
		}
		if (!comparisonOpen)
		{
			ImGui::EndPopup();
			return;
		}

		const uint32_t leftRank = ClampKnownInternalRank(g_rankedRulesDialog.selectedInternalRank);
		const uint32_t rightRank = ClampKnownInternalRank(g_rankedRulesDialog.compareInternalRank);
		const std::string leftName = FormatRankRulesRankName(leftRank);
		const std::string rightName = FormatRankRulesRankName(rightRank);
		ImDrawList* const drawList = ImGui::GetWindowDrawList();

		// The two ranks as tags: "LV12  vs  LV20".
		{
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			const ImVec2 leftSize = CalcRankTagSize(leftName.c_str());
			const ImVec2 rightSize = CalcRankTagSize(rightName.c_str());
			const char* vs = L("vs").c_str();
			const float vsWidth = ImGui::CalcTextSize(vs).x;
			DrawRankTagAt(drawList, pos, leftSize, leftName.c_str(), RankedInternalRankColor(leftRank), 0.30f);
			const float vsX = pos.x + leftSize.x + 8.0f * em;
			drawList->AddText(ImVec2(vsX, pos.y + (leftSize.y - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Faint(), vs);
			DrawRankTagAt(drawList, ImVec2(vsX + vsWidth + 8.0f * em, pos.y), rightSize, rightName.c_str(), RankedInternalRankColor(rightRank), 0.30f);
			ImGui::Dummy(ImVec2(leftSize.x + rightSize.x + vsWidth + 16.0f * em, leftSize.y));
		}
		ImGui::Spacing();

		ImGui::BeginChild("ranked_rules_comparison_scroll", ImVec2(0.0f, 0.0f), false);
		const ImVec4 normalText = ImGui::ColorConvertU32ToFloat4(LabUi::Text());
		const ImVec4 mutedText = ImGui::ColorConvertU32ToFloat4(LabUi::Soft());
		const ImVec4 thresholdText = GetRankedThresholdColor();
		const std::vector<std::vector<RankedRulesTextSpan>> bullets =
			BuildRankedRuleComparisonBullets(leftRank, rightRank, normalText, mutedText, thresholdText);
		LabUi::BeginCard("##rank_differences", 0.0f, 0.0f, -1.0f, false);
		LabUi::CardTitle(L("Detected differences").c_str());
		for (const std::vector<RankedRulesTextSpan>& bullet : bullets)
		{
			DrawRankRuleItem(bullet, RankedRuleMark_Info);
		}
		LabUi::EndCard();
		ImGui::EndChild();
		ImGui::EndPopup();
	}

	void DrawRankedRulesCompareSelectorDialog()
	{
		LabUi::Scope look;
		if (!BeginRankPickerModal(L("Compare this with another rank###RankedRulesCompareSelector").c_str(),
			&g_rankedRulesDialog.compareSelectorOpenRequested))
		{
			return;
		}

		uint32_t picked = 0u;
		if (DrawRankPicker("##compare_picker", g_rankedRulesDialog.compareInternalRank, &picked))
		{
			g_rankedRulesDialog.compareInternalRank = picked;
			g_rankedRulesDialog.compareDialogOpenRequested = true;
			ImGui::CloseCurrentPopup();
		}
		EndRankPickerModal();
	}

	void DrawRankedRulesSelectorDialog()
	{
		LabUi::Scope look;
		const char* selectorTitle = g_rankedRulesDialog.selectorOpenedFromMainMenu
			? L("Check a rank's rules###RankedRulesSelector").c_str()
			: L("Check another rank's rules###RankedRulesSelector").c_str();
		if (!BeginRankPickerModal(selectorTitle, &g_rankedRulesDialog.selectorOpenRequested))
		{
			return;
		}

		// From the main menu nothing is picked yet; from a rank's rules, that rank is.
		const uint32_t highlighted = g_rankedRulesDialog.selectorOpenedFromMainMenu ? UINT32_MAX : g_rankedRulesDialog.selectedInternalRank;
		uint32_t picked = 0u;
		if (DrawRankPicker("##rules_picker", highlighted, &picked))
		{
			g_rankedRulesDialog.selectedInternalRank = picked;
			if (g_rankedRulesDialog.selectorOpenedFromMainMenu)
			{
				g_rankedRulesDialog.openRequested = true;
			}
			ImGui::CloseCurrentPopup();
		}
		EndRankPickerModal();
	}

	void DrawRankedRulesDialog()
	{
		LabUi::Scope look;
		if (g_rankedRulesDialog.openRequested)
		{
			ImGui::OpenPopup(L("How does my rank work?###RankedRulesDialog").c_str());
			g_rankedRulesDialog.openRequested = false;
			g_rankedRulesDialog.selectorOpenedFromMainMenu = false;
		}

		const float em = LabUi::Em();
		CenterNextRankedRulesPopup();
		RankedUi::SetNextModalDefaultSize(620.0f * em, 640.0f * em);
		ImGui::SetNextWindowSizeConstraints(ImVec2(480.0f * em, 300.0f * em), ImVec2(100000.0f, 100000.0f));
		ImGui::SetNextWindowBgAlpha(0.97f);
		bool dialogOpen = true;
		if (!ImGui::BeginPopupModal(L("How does my rank work?###RankedRulesDialog").c_str(), &dialogOpen, ImGuiWindowFlags_NoCollapse))
		{
			DrawRankedRulesSelectorDialog();
			DrawRankedRulesCompareSelectorDialog();
			DrawRankedRuleComparisonDialog();
			return;
		}
		if (!dialogOpen)
		{
			ImGui::EndPopup();
			DrawRankedRulesSelectorDialog();
			DrawRankedRulesCompareSelectorDialog();
			DrawRankedRuleComparisonDialog();
			return;
		}

		const uint32_t selfInternalRank = ClampKnownInternalRank(g_rankedRulesDialog.selectedInternalRank);
		const uint32_t visibleRank = InternalRankToVisibleRank(selfInternalRank, false);
		const std::string rankName = FormatVisibleRankLabel(visibleRank, false);
		const std::string bucketSubtitle = FormatRankRulesBucketSubtitle(selfInternalRank);
		uint32_t rawLower = 0u;
		uint32_t rawUpper = 0u;
		int16_t promotionLimit = 0;
		int16_t demotionLimit = 0;
		TryGetRankedLpBounds(selfInternalRank, &rawLower, &rawUpper, &promotionLimit, &demotionLimit);

		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		const ImVec4 rankColor = GetVisibleRankColor(visibleRank, false);
		const ImVec4 normalText = ImGui::ColorConvertU32ToFloat4(LabUi::Text());
		const ImVec4 mutedText = ImGui::ColorConvertU32ToFloat4(LabUi::Soft());
		const ImVec4 thresholdText = GetRankedThresholdColor();
		const std::string nextRankName = selfInternalRank + 1u < GetKnownRankCount()
			? FormatRankRulesRankName(selfInternalRank + 1u)
			: std::string();
		const std::string previousRankName = selfInternalRank > 0u
			? FormatRankRulesRankName(selfInternalRank - 1u)
			: std::string();
		const uint32_t rankUpLp = GetCumulativeRankedLpForRaw(selfInternalRank, rawUpper);
		const uint32_t rankDownLp = GetCumulativeRankedLpForRaw(selfInternalRank, rawLower);
		const bool lpRanksDown = selfInternalRank > 19u && !previousRankName.empty();
		uint32_t demotionMin = 0u;
		uint32_t demotionMax = 0u;
		const bool usesDemotion = demotionLimit > 0 &&
			TryGetQualifiedRankRange(selfInternalRank, RankedLossAddsDemotionCounter, &demotionMin, &demotionMax) &&
			!previousRankName.empty();
		uint32_t promotionMin = 0u;
		uint32_t promotionMax = 0u;
		const bool usesPromotion = promotionLimit > 0 &&
			TryGetQualifiedRankRange(selfInternalRank, RankedWinCanTriggerPromotionCounter, &promotionMin, &promotionMax) &&
			!nextRankName.empty();

		// Header: the rank, big and in its colour, which ranks share its rules, and the two ways
		// on to another rank.
		{
			const ImVec2 start = ImGui::GetCursorScreenPos();
			const char* otherLabel = L("Other rank").c_str();
			const char* compareLabel = L("Compare").c_str();
			const float buttonPad = 42.0f * em;
			const float otherWidth = ImGui::CalcTextSize(otherLabel).x + buttonPad;
			const float compareWidth = ImGui::CalcTextSize(compareLabel).x + buttonPad;
			const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;

			ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.6f);
			const ImVec2 nameSize = ImGui::CalcTextSize(rankName.c_str());
			DrawBoldText(drawList, start, ImGui::GetColorU32(rankColor), rankName.c_str());
			ImGui::Dummy(nameSize);
			ImGui::PopFont();
			// The subtitle wraps before the buttons.
			ImGui::PushTextWrapPos(right - otherWidth - compareWidth - 18.0f * em - ImGui::GetWindowPos().x);
			ImGui::PushStyleColor(ImGuiCol_Text, LabUi::Faint());
			ImGui::TextWrapped("%s", bucketSubtitle.empty() ? L("This rank has rules of its own.").c_str() : bucketSubtitle.c_str());
			ImGui::PopStyleColor();
			ImGui::PopTextWrapPos();
			const ImVec2 after = ImGui::GetCursorScreenPos();
			ImGui::SetCursorScreenPos(ImVec2(right - otherWidth - compareWidth - 6.0f * em, start.y + 4.0f * em));
			if (LabUi::IconTextButton("##rules_other", LabUi::Icon_Grid, otherLabel))
			{
				g_rankedRulesDialog.selectorOpenRequested = true;
				g_rankedRulesDialog.selectorOpenedFromMainMenu = false;
			}
			LabUi::ItemTip(L("Check another rank's rules").c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::IconTextButton("##rules_compare", LabUi::Icon_Swap, compareLabel))
			{
				g_rankedRulesDialog.compareInternalRank = selfInternalRank + 1u < GetKnownRankCount()
					? selfInternalRank + 1u
					: (selfInternalRank > 0u ? selfInternalRank - 1u : selfInternalRank);
				g_rankedRulesDialog.compareSelectorOpenRequested = true;
			}
			LabUi::ItemTip(L("Compare this with another rank").c_str());
			ImGui::SetCursorScreenPos(after);
			ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
		}

		ImGui::BeginChild("ranked_rules_scroll", ImVec2(0.0f, 0.0f), false);

		// The numbers at a glance; the sentences below say exactly when each one applies.
		{
			const float gap = 6.0f * em;
			const float width = (ImGui::GetContentRegionAvail().x - gap * 3.0f) / 4.0f;
			DrawRankRulesStat("up", L("Rank up").c_str(),
				nextRankName.empty() ? L("top rank") : FormatText(L("above %u LP").c_str(), rankUpLp),
				nextRankName.empty() ? LabUi::Gold() : LabUi::Good(), width,
				nextRankName.empty()
					? L("This is the highest rank covered by the current known rules.").c_str()
					: FormatText(L("Get above this much LP and you rank up to %s.").c_str(), nextRankName.c_str()).c_str());
			ImGui::SameLine(0.0f, gap);
			DrawRankRulesStat("down", L("Rank down").c_str(),
				lpRanksDown ? FormatText(L("below %u LP").c_str(), rankDownLp) : L("never by LP"),
				lpRanksDown ? LabUi::Bad() : LabUi::Soft(), width,
				lpRanksDown
					? FormatText(L("Fall below this much LP and you rank down to %s.").c_str(), previousRankName.c_str()).c_str()
					: L("LP losses do not directly rank you down in this rank.").c_str());
			ImGui::SameLine(0.0f, gap);
			DrawRankRulesStat("promo", L("Promotion Counter").c_str(),
				usesPromotion ? FormatText(L("%d points").c_str(), static_cast<int>(promotionLimit)) : L("not used"),
				usesPromotion ? LabUi::Good() : LabUi::Faint(), width,
				usesPromotion
					? L("Wins against some ranks add points; when it fills you rank up, whatever your LP. \"Moving up\" lists which ranks.").c_str()
					: L("This rank does not use a promotion counter.").c_str());
			ImGui::SameLine(0.0f, gap);
			DrawRankRulesStat("demo", L("Demotion Counter").c_str(),
				usesDemotion ? FormatText(L("%d losses").c_str(), static_cast<int>(demotionLimit)) : L("not used"),
				usesDemotion ? LabUi::Bad() : LabUi::Faint(), width,
				usesDemotion
					? L("Losses against some ranks add 1; when it fills you rank down, whatever your LP. \"Moving down\" lists which ranks.").c_str()
					: L("This rank does not use a demotion counter.").c_str());
		}
		ImGui::Spacing();

		// Moving up: LP, the high-rank gate, the promotion counter.
		LabUi::BeginCard("##rules_up", 0.0f, 0.0f, -1.0f, false);
		LabUi::CardTitle(L("Moving up").c_str());
		if (!nextRankName.empty())
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendTextSpan(spans, std::string(L("If you get above")) + " ", normalText);
			AppendTextSpan(spans, FormatText("%u LP", rankUpLp), thresholdText);
			AppendTextSpan(spans, std::string(L(", you'll rank up to")) + " ", normalText);
			AppendRankNameSpan(spans, selfInternalRank + 1u);
			AppendTextSpan(spans, ".", normalText);
			DrawRankRuleItem(spans, RankedRuleMark_Up);
			if (selfInternalRank >= 35u)
			{
				std::vector<RankedRulesTextSpan> gateSpans;
				AppendTextSpan(gateSpans, std::string(L("At this rank, a win against a lower rank can fill the LP bar, but the rank-up only happens when you beat")) + " ", mutedText);
				AppendRankNameSpan(gateSpans, selfInternalRank);
				AppendTextSpan(gateSpans, std::string(" ") + L("or higher."), mutedText);
				DrawRankRuleItem(gateSpans, RankedRuleMark_Info);
			}
		}
		else
		{
			DrawRankRuleItemText(L("This is the highest rank covered by the current known rules."), normalText, RankedRuleMark_Top);
		}
		if (usesPromotion)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendTextSpan(spans, std::string(L("If you win against anyone that is from")) + " ", normalText);
			AppendRankRangeSpans(spans, promotionMin, promotionMax, normalText);
			AppendTextSpan(spans, std::string(L(", you'll add points to your")) + " ", normalText);
			AppendTextSpan(spans, L("Promotion Counter").c_str(), mutedText);
			AppendTextSpan(spans, std::string(L(". At")) + " ", normalText);
			AppendTextSpan(spans, FormatText("%d Promotion Points", static_cast<int>(promotionLimit)), mutedText);
			AppendTextSpan(spans, std::string(L(", you'll rank up to")) + " ", normalText);
			AppendRankNameSpan(spans, selfInternalRank + 1u);
			AppendTextSpan(spans, ".", normalText);
			DrawRankRuleItem(spans, RankedRuleMark_Up);

			uint32_t promotionResetMin = 0u;
			uint32_t promotionResetMax = 0u;
			if (TryGetQualifiedRankRange(selfInternalRank, RankedLossResetsPromotionCounter, &promotionResetMin, &promotionResetMax))
			{
				std::vector<RankedRulesTextSpan> resetSpans;
				AppendTextSpan(resetSpans, std::string(L("Your")) + " ", normalText);
				AppendTextSpan(resetSpans, L("Promotion Counter").c_str(), mutedText);
				AppendTextSpan(resetSpans, std::string(" ") + L("resets by losing against anyone that is from") + " ", normalText);
				AppendRankRangeSpans(resetSpans, promotionResetMin, promotionResetMax, normalText);
				AppendTextSpan(resetSpans, ".", normalText);
				DrawRankRuleItem(resetSpans, RankedRuleMark_Info);
			}
		}
		else
		{
			DrawRankRuleItemText(L("This rank does not use a promotion counter."), mutedText, RankedRuleMark_Info);
		}
		LabUi::EndCard();
		ImGui::Spacing();

		// Moving down: LP and the demotion counter.
		LabUi::BeginCard("##rules_down", 0.0f, 0.0f, -1.0f, false);
		LabUi::CardTitle(L("Moving down").c_str());
		if (lpRanksDown)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendTextSpan(spans, std::string(L("If you get below")) + " ", normalText);
			AppendTextSpan(spans, FormatText("%u LP", rankDownLp), thresholdText);
			AppendTextSpan(spans, std::string(L(", you'll rank down to")) + " ", normalText);
			AppendRankNameSpan(spans, selfInternalRank - 1u);
			AppendTextSpan(spans, ".", normalText);
			DrawRankRuleItem(spans, RankedRuleMark_Down);
		}
		else
		{
			DrawRankRuleItemText(L("LP losses do not directly rank you down in this rank."), mutedText, RankedRuleMark_Info);
		}
		if (usesDemotion)
		{
			std::vector<RankedRulesTextSpan> spans;
			AppendTextSpan(spans, std::string(L("If you lose against anyone that is from")) + " ", normalText);
			AppendRankRangeSpans(spans, demotionMin, demotionMax, normalText);
			AppendTextSpan(spans, std::string(L(", you'll get")) + " ", normalText);
			AppendTextSpan(spans, L("+1 Demotion Counter").c_str(), mutedText);
			AppendTextSpan(spans, std::string(L(". At")) + " ", normalText);
			AppendTextSpan(spans, FormatText("%d", static_cast<int>(demotionLimit)), mutedText);
			AppendTextSpan(spans, std::string(L(", you'll rank down to")) + " ", normalText);
			AppendRankNameSpan(spans, selfInternalRank - 1u);
			AppendTextSpan(spans, ".", normalText);
			DrawRankRuleItem(spans, RankedRuleMark_Down);

			uint32_t demotionResetMin = 0u;
			uint32_t demotionResetMax = 0u;
			if (TryGetQualifiedRankRange(selfInternalRank, RankedWinResetsDemotionCounter, &demotionResetMin, &demotionResetMax))
			{
				std::vector<RankedRulesTextSpan> resetSpans;
				AppendTextSpan(resetSpans, std::string(L("Your")) + " ", normalText);
				AppendTextSpan(resetSpans, L("Demotion Counter").c_str(), mutedText);
				AppendTextSpan(resetSpans, std::string(" ") + L("resets by winning a ranked match against anyone that is from") + " ", normalText);
				AppendRankRangeSpans(resetSpans, demotionResetMin, demotionResetMax, normalText);
				AppendTextSpan(resetSpans, ".", normalText);
				DrawRankRuleItem(resetSpans, RankedRuleMark_Info);
			}
		}
		else
		{
			DrawRankRuleItemText(L("This rank does not use a demotion counter."), mutedText, RankedRuleMark_Info);
		}
		LabUi::EndCard();
		ImGui::Spacing();

		// The LP table: what one match against each rank does, the row of your own rank outlined.
		LabUi::BeginCard("##rules_lp", 0.0f, 0.0f, -1.0f, false);
		LabUi::CardTitle(L("LP table").c_str());
		LabUi::Hint(L("This table shows what the game predicts from one match at this rank. Counter notes only appear when that counter can move.").c_str());
		ImGui::Spacing();
		{
			const std::vector<RankedRulesLpTableRow> lpTableRows = BuildRankedRulesLpTableRows(selfInternalRank);
			const float tableWidth = ImGui::GetContentRegionAvail().x;
			const float cellPad = 8.0f * em;
			const float opponentWidth = (std::min)((std::max)(tableWidth * 0.26f, 100.0f * em), tableWidth * 0.40f);
			const float outcomeWidth = (std::max)((tableWidth - opponentWidth) * 0.5f, 1.0f);
			const float textWidth = (std::max)(outcomeWidth - cellPad * 2.0f, 1.0f);
			ImDrawList* draw = ImGui::GetWindowDrawList();

			// Header: faint, the outcomes in their colours.
			{
				const ImVec2 p = ImGui::GetCursorScreenPos();
				const char* opponentLabel = L("Opponent Rank").c_str();
				const char* winLabel = L("Win").c_str();
				const char* lossLabel = L("Loss").c_str();
				draw->AddText(ImVec2(p.x + (opponentWidth - ImGui::CalcTextSize(opponentLabel).x) * 0.5f, p.y), LabUi::Faint(), opponentLabel);
				draw->AddText(ImVec2(p.x + opponentWidth + (outcomeWidth - ImGui::CalcTextSize(winLabel).x) * 0.5f, p.y),
					ImGui::GetColorU32(g_rankedOverlayTuning.predictionWinColor), winLabel);
				draw->AddText(ImVec2(p.x + opponentWidth + outcomeWidth + (outcomeWidth - ImGui::CalcTextSize(lossLabel).x) * 0.5f, p.y),
					ImGui::GetColorU32(g_rankedOverlayTuning.predictionLossColor), lossLabel);
				ImGui::Dummy(ImVec2(tableWidth, ImGui::GetTextLineHeight()));
			}

			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * em));
			int rowIndex = 0;
			for (const RankedRulesLpTableRow& row : lpTableRows)
			{
				const uint32_t opponentRank = row.opponentInternalRank;
				const bool currentRankRow = !row.anyRank && opponentRank == selfInternalRank;
				const std::vector<RankedRulesTextSpan> winSpans = FormatRankRulesWinCellSpans(selfInternalRank, opponentRank);
				const std::vector<RankedRulesTextSpan> lossSpans = FormatRankRulesLossCellSpans(selfInternalRank, opponentRank);
				const float tagHeight = CalcRankTagSize("LV1").y;
				const float rowHeight = (std::max)(tagHeight,
					(std::max)(CalcRankedRulesWrappedSpansHeight(winSpans, textWidth), CalcRankedRulesWrappedSpansHeight(lossSpans, textWidth)))
					+ 8.0f * em;

				const ImVec2 p = ImGui::GetCursorScreenPos();
				ImGui::PushID(rowIndex);
				ImGui::Dummy(ImVec2(tableWidth, rowHeight));
				ImGui::PopID();
				const ImVec2 rowMax(p.x + tableWidth, p.y + rowHeight);
				if (currentRankRow)
				{
					draw->AddRectFilled(p, rowMax, RankedColorU32(rankColor, 0.10f), 5.0f * em);
					draw->AddRect(p, rowMax, RankedColorU32(rankColor, 0.85f), 5.0f * em, 0, 1.5f * em);
				}
				else
				{
					draw->AddRectFilled(p, rowMax, (rowIndex % 2) == 0 ? LabUi::Field(0.55f) : LabUi::Field(0.30f), 5.0f * em);
				}

				if (row.anyRank)
				{
					const char* anyRank = L("ANY RANK").c_str();
					const ImVec2 textSize = ImGui::CalcTextSize(anyRank);
					draw->AddText(ImVec2(p.x + (opponentWidth - textSize.x) * 0.5f, p.y + (rowHeight - textSize.y) * 0.5f), LabUi::Soft(), anyRank);
				}
				else
				{
					const std::string opponentName = FormatRankRulesRankName(opponentRank);
					const ImVec2 tagSize = CalcRankTagSize(opponentName.c_str(), ImGui::CalcTextSize("LV35").x + 16.0f * em);
					DrawRankTagAt(draw, ImVec2(p.x + (opponentWidth - tagSize.x) * 0.5f, p.y + (rowHeight - tagSize.y) * 0.5f),
						tagSize, opponentName.c_str(), RankedInternalRankColor(opponentRank), currentRankRow ? 0.35f : 0.12f);
				}
				DrawRankedSpansInCell(draw, winSpans, ImVec2(p.x + opponentWidth + cellPad, p.y), textWidth, rowHeight);
				DrawRankedSpansInCell(draw, lossSpans, ImVec2(p.x + opponentWidth + outcomeWidth + cellPad, p.y), textWidth, rowHeight);
				if (currentRankRow && ImGui::IsMouseHoveringRect(p, rowMax))
				{
					ImGui::SetTooltip("%s", L("A match against your own rank.").c_str());
				}
				++rowIndex;
			}
			ImGui::PopStyleVar();
		}
		LabUi::EndCard();
		ImGui::Spacing();

		{
			std::vector<RankedRulesTextSpan> reminderSpans;
			AppendTextSpan(reminderSpans, std::string(L("Remember that not every rank works exactly like this. These are only the rules for")) + " ", mutedText);
			AppendRankNameSpan(reminderSpans, selfInternalRank);
			AppendTextSpan(reminderSpans, ".", mutedText);
			DrawRankedRulesWrappedSpans(reminderSpans, ImGui::GetContentRegionAvail().x);
		}

		ImGui::EndChild();

		DrawRankedRulesSelectorDialog();
		DrawRankedRulesCompareSelectorDialog();
		DrawRankedRuleComparisonDialog();
		ImGui::EndPopup();
	}

	// See RankLeaderboardCodes.h - the table is BBCF's own, and the codes are not all
	// guessable from the character's name.
	const char* GetRankLeaderboardCode(uint32_t characterId)
	{
		return RankLeaderboard::Code(characterId);
	}

	// All data extractable from a single RANK_ALL leaderboard entry.
	// score = (internalRank << 16) | lp  (BBCF packing)
	// details[0] = character ID used in the last ranked match
	struct PlayerLeaderboardEntry
	{
		uint64_t steamId = 0;
		int32_t globalRank = 0;   // 1-indexed position on RANK_ALL
		int32_t score = 0;        // raw packed score
		int32_t details[4] = {};  // [0] = character ID in BBCF

		// From Steam persona cache (populated at probe time; may be empty if not yet resolved)
		std::string displayName;
		int steamLevel = -1;     // -1 if not yet known

		uint16_t InternalRank() const { return static_cast<uint16_t>((static_cast<uint32_t>(score) >> 16) & 0xFFFFu); }
		uint16_t LP() const { return static_cast<uint16_t>(static_cast<uint32_t>(score) & 0xFFFFu); }
		uint32_t VisibleRank() const { return static_cast<uint32_t>(InternalRank()) + 1u; }
		// Character ID from details[0]; 0xFF = not valid
		uint8_t CharacterId() const
		{
			return (details[0] >= 0 && details[0] < 64) ? static_cast<uint8_t>(details[0]) : 0xFFu;
		}
	};

	// Finds the exact player count per rank tier using binary search on the RANK_ALL leaderboard.
	// Makes one download per probe (kMaxParallelSlots parallel), each returning exactly one entry.
	// Total probes ≈ maxTierCount * log2(totalPlayers), fully sequential within each tier.
	// Probe entries are stored in m_probeEntries for future playerbase reports.
	class RankedDistributionSearch
	{
	public:
		static constexpr int kMaxParallelSlots = 4;
		static constexpr int kMaxTierCount = 64;
		static constexpr int kMaxLegitTier = static_cast<int>(sizeof(kRankedLpBoundsTable) / sizeof(kRankedLpBoundsTable[0])) - 1;

		enum class Status { Idle, Searching, Complete, Failed };

		void Tick(SteamLeaderboard_t handle, int totalCount)
		{
			if (m_status == Status::Complete || m_status == Status::Failed)
				return;
			if (!handle || totalCount <= 0 || !g_interfaces.pSteamUserStatsWrapper)
				return;

			if (m_status == Status::Idle)
			{
				m_handle = handle;
				m_totalCount = totalCount;
				m_boundary.fill(0);
				m_boundaryKnown.fill(false);
				m_tierCount.fill(0u);
				m_totalPopulation = 0u;
				m_nextTierToSearch = kMaxLegitTier;
				m_probeEntries.clear();
				m_probesFired = 0;
				m_probesCompleted = 0;
				for (auto& s : m_slots) { s.tier = -1; s.pending = false; }
				m_boundary[0] = totalCount;
				m_boundaryKnown[0] = true;
				m_status = Status::Searching;
				LOG(1, "[RANK][Distribution] Binary search started totalCount=%d\n", totalCount);
			}

			FillFreeSlots();
		}

		Status GetStatus() const { return m_status; }
		int GetProbesFired() const { return m_probesFired; }
		int GetProbesCompleted() const { return m_probesCompleted; }
		int GetMaxTier() const { return kMaxLegitTier; }
		uint32_t GetTotalPopulation() const { return m_totalPopulation; }
		// How far the search is: the share of rank boundaries found so far (0..1).
		float GetProgress() const
		{
			if (m_status == Status::Complete) return 1.0f;
			if (m_status != Status::Searching) return 0.0f;
			int known = 0;
			for (int T = 1; T <= kMaxLegitTier; ++T)
				if (m_boundaryKnown[T]) ++known;
			return kMaxLegitTier > 0 ? static_cast<float>(known) / static_cast<float>(kMaxLegitTier) : 0.0f;
		}
		const std::vector<PlayerLeaderboardEntry>& GetProbeEntries() const { return m_probeEntries; }

		bool GetRankPopulationStats(uint32_t visibleRank, uint32_t* outCount, float* outPercent, bool* outLoading) const
		{
			if (outLoading)
				*outLoading = (m_status == Status::Searching);
			if (!outCount || !outPercent)
				return false;
			const uint32_t internalRank = visibleRank > 0u ? (visibleRank - 1u) : 0u;
			if (internalRank >= static_cast<uint32_t>(kMaxTierCount) || m_totalPopulation == 0u || m_status != Status::Complete)
				return false;
			*outCount = m_tierCount[internalRank];
			*outPercent = static_cast<float>(m_tierCount[internalRank]) * 100.0f / static_cast<float>(m_totalPopulation);
			return true;
		}

	private:
		struct Slot
		{
			int tier = -1;   // -1=idle, >=0=binary search for boundary[tier]
			int bsLo = 0;
			int bsHi = 0;
			bool pending = false;
			int probePos = 0;
		};

		void FillFreeSlots()
		{
			for (int i = 0; i < kMaxParallelSlots; ++i)
			{
				if (!m_slots[i].pending && m_slots[i].tier == -1)
					TryKickSlot(i);
			}
		}

		bool TryKickSlot(int slot)
		{
			// Binary search one tier boundary per slot
			while (m_nextTierToSearch >= 1)
			{
				const int T = m_nextTierToSearch;
				m_nextTierToSearch--;

				if (m_boundaryKnown[T])
					continue;

				// lo = boundary[T+1] (all positions 1..lo confirmed to have internalRank >= T)
				const int lo = (T + 1 <= kMaxTierCount && m_boundaryKnown[T + 1]) ? m_boundary[T + 1] : 0;
				const int hi = m_totalCount;

				if (lo >= hi)
				{
					// All players are in tier > T already accounted for; boundary[T] = hi = totalCount
					m_boundary[T] = hi;
					m_boundaryKnown[T] = true;
					continue;
				}

				m_slots[slot].tier = T;
				m_slots[slot].bsLo = lo;
				m_slots[slot].bsHi = hi;
				const int mid = lo + (hi - lo + 1) / 2;
				m_slots[slot].probePos = mid;
				KickDownload(slot, mid);
				return true;
			}

			return false; // no more tiers to assign
		}

		void KickDownload(int slot, int position)
		{
			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->DownloadLeaderboardEntries(
				m_handle,
				k_ELeaderboardDataRequestGlobal,
				position,
				position);

			if (!call)
			{
				LOG(1, "[RANK][Distribution] Slot %d download failed pos=%d\n", slot, position);
				m_slots[slot].tier = -1;
				m_slots[slot].pending = false;
				return;
			}

			m_slots[slot].pending = true;
			m_slots[slot].probePos = position;
			++m_probesFired;

			switch (slot)
			{
			case 0: m_probeResults[0].Set(call, this, &RankedDistributionSearch::OnProbe0); break;
			case 1: m_probeResults[1].Set(call, this, &RankedDistributionSearch::OnProbe1); break;
			case 2: m_probeResults[2].Set(call, this, &RankedDistributionSearch::OnProbe2); break;
			case 3: m_probeResults[3].Set(call, this, &RankedDistributionSearch::OnProbe3); break;
			default: break;
			}
		}

		void OnProbe0(LeaderboardScoresDownloaded_t* cb, bool fail) { OnProbeCommon(0, cb, fail); }
		void OnProbe1(LeaderboardScoresDownloaded_t* cb, bool fail) { OnProbeCommon(1, cb, fail); }
		void OnProbe2(LeaderboardScoresDownloaded_t* cb, bool fail) { OnProbeCommon(2, cb, fail); }
		void OnProbe3(LeaderboardScoresDownloaded_t* cb, bool fail) { OnProbeCommon(3, cb, fail); }

		void OnProbeCommon(int slot, LeaderboardScoresDownloaded_t* cb, bool fail)
		{
			++m_probesCompleted;
			m_slots[slot].pending = false;

			if (fail || !cb || cb->m_cEntryCount <= 0)
			{
				LOG(1, "[RANK][Distribution] Slot %d probe fail tier=%d pos=%d\n",
					slot, m_slots[slot].tier, m_slots[slot].probePos);
				// Conservative: treat bsLo as the boundary
				const int T = m_slots[slot].tier;
				m_boundary[T] = m_slots[slot].bsLo;
				m_boundaryKnown[T] = true;
				m_slots[slot].tier = -1;
				FillFreeSlots();
				CheckCompletion();
				return;
			}

			// Read the entry (request 4 details to capture BBCF's character ID in details[0])
			LeaderboardEntry_t entry{};
			int32_t details[4] = {};
			SteamUserStatsWrapper* const stats = g_interfaces.pSteamUserStatsWrapper;
			if (!stats || !stats->GetDownloadedLeaderboardEntryQuiet(cb->m_hSteamLeaderboardEntries, 0, &entry, details, 4))
			{
				LOG(1, "[RANK][Distribution] Slot %d GetDownloadedEntry failed\n", slot);
				const int T = m_slots[slot].tier;
				m_boundary[T] = m_slots[slot].bsLo;
				m_boundaryKnown[T] = true;
				m_slots[slot].tier = -1;
				FillFreeSlots();
				CheckCompletion();
				return;
			}

			// Store entry with all available data for future playerbase reports
			PlayerLeaderboardEntry pe{};
			pe.steamId = entry.m_steamIDUser.ConvertToUint64();
			pe.globalRank = entry.m_nGlobalRank;
			pe.score = entry.m_nScore;
			for (int i = 0; i < 4; ++i) pe.details[i] = details[i];
			if (g_interfaces.pSteamFriendsWrapper)
			{
				const char* name = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(entry.m_steamIDUser);
				if (name && name[0] != '\0')
					pe.displayName = name;
				const int lvl = g_interfaces.pSteamFriendsWrapper->GetFriendSteamLevel(entry.m_steamIDUser);
				if (lvl > 0)
					pe.steamLevel = lvl;
			}
			m_probeEntries.push_back(std::move(pe));

			const uint16_t internalRank = (static_cast<uint32_t>(entry.m_nScore) >> 16) & 0xFFFFu;
			const int probePos = m_slots[slot].probePos;

			LOG(2, "[RANK][Distribution] Slot %d probe result tier=%d pos=%d actualPos=%d internalRank=%u\n",
				slot, m_slots[slot].tier, probePos, entry.m_nGlobalRank, static_cast<unsigned int>(internalRank));

			// Binary search probe: update lo/hi for boundary[T]
			const int T = m_slots[slot].tier;
			if (static_cast<int>(internalRank) >= T)
				m_slots[slot].bsLo = probePos;  // boundary[T] >= probePos
			else
				m_slots[slot].bsHi = probePos - 1; // boundary[T] < probePos

			if (m_slots[slot].bsLo >= m_slots[slot].bsHi)
			{
				m_boundary[T] = m_slots[slot].bsLo;
				m_boundaryKnown[T] = true;
				m_slots[slot].tier = -1;
				LOG(1, "[RANK][Distribution] Tier %d boundary=%d (probesFired=%d)\n",
					T, m_boundary[T], m_probesFired);
				FillFreeSlots();
				CheckCompletion();
			}
			else
			{
				const int lo = m_slots[slot].bsLo;
				const int hi = m_slots[slot].bsHi;
				const int mid = lo + (hi - lo + 1) / 2;
				m_slots[slot].probePos = mid;
				KickDownload(slot, mid);
			}
		}

		void CheckCompletion()
		{
			if (m_status != Status::Searching) return;
			if (m_nextTierToSearch >= 1) return;

			for (int i = 0; i < kMaxParallelSlots; ++i)
				if (m_slots[i].pending) return;

			// All tier boundaries known — compute distribution
			m_totalPopulation = 0u;
			for (int T = 0; T <= kMaxLegitTier; ++T)
			{
				const int higher = (T + 1 <= kMaxLegitTier) ? m_boundary[T + 1] : 0;
				m_tierCount[T] = static_cast<uint32_t>((std::max)(0, m_boundary[T] - higher));
				m_totalPopulation += m_tierCount[T];
			}

			m_status = Status::Complete;
			LOG(1, "[RANK][Distribution] Complete tiers=%d probesFired=%d probesCompleted=%d totalPop=%u samples=%u\n",
				kMaxLegitTier + 1, m_probesFired, m_probesCompleted, m_totalPopulation,
				static_cast<unsigned int>(m_probeEntries.size()));
		}

		Status m_status = Status::Idle;
		SteamLeaderboard_t m_handle = 0;
		int m_totalCount = 0;
		int m_nextTierToSearch = 0;

		// boundary[T] = # players with internalRank >= T (= last global position in tier T or above)
		// boundary[0] = totalCount (all players), boundary[maxTier+1..] = 0
		std::array<int, kMaxTierCount + 1> m_boundary{};
		std::array<bool, kMaxTierCount + 1> m_boundaryKnown{};
		std::array<uint32_t, kMaxTierCount> m_tierCount{};
		uint32_t m_totalPopulation = 0u;

		Slot m_slots[kMaxParallelSlots]{};
		CCallResult<RankedDistributionSearch, LeaderboardScoresDownloaded_t> m_probeResults[kMaxParallelSlots];

		// Sampled entries from all probes — available for playerbase report generation
		std::vector<PlayerLeaderboardEntry> m_probeEntries;
		int m_probesFired = 0;
		int m_probesCompleted = 0;
	};

	class RankedLeaderboardTracker
	{
	public:
		void Tick(uint32_t characterId)
		{
			if (!g_interfaces.pSteamUserStatsWrapper || !g_interfaces.pSteamUserWrapper)
			{
				return;
			}

			const double now = ImGui::GetTime();
			EnsureGlobalLeaderboard(now);
			UpdateGlobalPlacement(now);
			EnsureCharacterLeaderboard(characterId, now);
			UpdateCharacterPlacement(now);
		}

		SteamLeaderboard_t GetGlobalLeaderboard() const { return m_globalLeaderboard; }

		bool GetGlobalPlacement(int* outRank) const
		{
			if (!outRank || !m_hasGlobalPlacement)
			{
				return false;
			}

			*outRank = m_globalPlacement;
			return true;
		}

		bool GetCharacterPlacement(uint32_t characterId, int* outRank) const
		{
			if (!outRank || !m_hasCharacterPlacement || m_characterId != characterId)
			{
				return false;
			}

			*outRank = m_characterPlacement;
			return true;
		}

	private:
		static constexpr double kPlacementRefreshSeconds = 60.0;

		void EnsureGlobalLeaderboard(double now)
		{
			if (m_globalLeaderboard || m_globalFindPending || now < m_lastGlobalFindAttempt + 15.0)
			{
				return;
			}

			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->FindLeaderboard("RANK_ALL");
			if (call)
			{
				m_globalFindPending = true;
				m_lastGlobalFindAttempt = now;
				m_globalFindResult.Set(call, this, &RankedLeaderboardTracker::OnGlobalLeaderboardFound);
			}
		}

		void EnsureCharacterLeaderboard(uint32_t characterId, double now)
		{
			if (characterId >= 64u)
			{
				return;
			}
			if (m_characterId != characterId)
			{
				m_characterId = characterId;
				m_characterLeaderboard = 0;
				m_characterFindPending = false;
				m_characterPlacementPending = false;
				m_hasCharacterPlacement = false;
				m_lastCharacterFindAttempt = -15.0;
				m_lastCharacterPlacementRequest = -kPlacementRefreshSeconds;
			}
			if (m_characterLeaderboard || m_characterFindPending || now < m_lastCharacterFindAttempt + 15.0)
			{
				return;
			}

			const char* code = GetRankLeaderboardCode(characterId);
			if (!code)
			{
				return;
			}

			std::string leaderboardName = "RANK_";
			leaderboardName += code;
			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->FindLeaderboard(leaderboardName.c_str());
			if (call)
			{
				m_characterFindPending = true;
				m_lastCharacterFindAttempt = now;
				m_characterFindResult.Set(call, this, &RankedLeaderboardTracker::OnCharacterLeaderboardFound);
			}
		}

		void UpdateGlobalPlacement(double now)
		{
			if (!m_globalLeaderboard || m_globalPlacementPending || now < m_lastGlobalPlacementRequest + kPlacementRefreshSeconds)
			{
				return;
			}

			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->DownloadLeaderboardEntries(
				m_globalLeaderboard,
				k_ELeaderboardDataRequestGlobalAroundUser,
				0,
				0);
			if (call)
			{
				m_globalPlacementPending = true;
				m_lastGlobalPlacementRequest = now;
				m_globalPlacementResult.Set(call, this, &RankedLeaderboardTracker::OnGlobalPlacementDownloaded);
			}
		}

		void UpdateCharacterPlacement(double now)
		{
			if (!m_characterLeaderboard || m_characterPlacementPending || now < m_lastCharacterPlacementRequest + kPlacementRefreshSeconds)
			{
				return;
			}

			SteamAPICall_t call = 0;
			CSteamID localSteamId{};
			if (g_interfaces.pSteamUserWrapper)
			{
				localSteamId = g_interfaces.pSteamUserWrapper->GetSteamID();
				call = g_interfaces.pSteamUserStatsWrapper->DownloadLeaderboardEntriesForUsers(
					m_characterLeaderboard,
					&localSteamId,
					1);
			}
			else
			{
				call = g_interfaces.pSteamUserStatsWrapper->DownloadLeaderboardEntries(
					m_characterLeaderboard,
					k_ELeaderboardDataRequestGlobalAroundUser,
					0,
					0);
			}
			if (call)
			{
				m_characterPlacementPending = true;
				m_lastCharacterPlacementRequest = now;
				m_characterPlacementResult.Set(call, this, &RankedLeaderboardTracker::OnCharacterPlacementDownloaded);
			}
		}

		bool TryExtractLocalRank(SteamLeaderboardEntries_t entries, int entryCount, int* outRank) const
		{
			if (!g_interfaces.pSteamUserStatsWrapper || !g_interfaces.pSteamUserWrapper || !outRank)
			{
				return false;
			}

			const uint64 localSteamId = g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64();
			for (int i = 0; i < entryCount; ++i)
			{
				LeaderboardEntry_t entry{};
				int32 details[8] = {};
				if (!g_interfaces.pSteamUserStatsWrapper->GetDownloadedLeaderboardEntry(entries, i, &entry, details, 8))
				{
					continue;
				}
				if (entry.m_steamIDUser.ConvertToUint64() == localSteamId)
				{
					*outRank = entry.m_nGlobalRank;
					return true;
				}
			}

			return false;
		}

		void OnGlobalLeaderboardFound(LeaderboardFindResult_t* callback, bool ioFailure)
		{
			m_globalFindPending = false;
			if (ioFailure || !callback || !callback->m_bLeaderboardFound)
			{
				LOG(1, "[RANK][LeaderboardUI] failed to find RANK_ALL ioFailure=%d\n", ioFailure ? 1 : 0);
				return;
			}

			m_globalLeaderboard = callback->m_hSteamLeaderboard;
			LOG(1, "[RANK][LeaderboardUI] found RANK_ALL handle=%llu\n",
				static_cast<unsigned long long>(m_globalLeaderboard));
		}

		void OnCharacterLeaderboardFound(LeaderboardFindResult_t* callback, bool ioFailure)
		{
			m_characterFindPending = false;
			if (ioFailure || !callback || !callback->m_bLeaderboardFound)
			{
				LOG(1, "[RANK][LeaderboardUI] failed to find character leaderboard char=%u ioFailure=%d\n",
					static_cast<unsigned int>(m_characterId),
					ioFailure ? 1 : 0);
				return;
			}

			m_characterLeaderboard = callback->m_hSteamLeaderboard;
			LOG(1, "[RANK][LeaderboardUI] found character leaderboard char=%u handle=%llu\n",
				static_cast<unsigned int>(m_characterId),
				static_cast<unsigned long long>(m_characterLeaderboard));
		}

		void OnGlobalPlacementDownloaded(LeaderboardScoresDownloaded_t* callback, bool ioFailure)
		{
			m_globalPlacementPending = false;
			if (ioFailure || !callback)
			{
				return;
			}

			int rank = 0;
			if (TryExtractLocalRank(callback->m_hSteamLeaderboardEntries, callback->m_cEntryCount, &rank))
			{
				m_globalPlacement = rank;
				m_hasGlobalPlacement = true;
			}
		}

		void OnCharacterPlacementDownloaded(LeaderboardScoresDownloaded_t* callback, bool ioFailure)
		{
			m_characterPlacementPending = false;
			if (ioFailure || !callback)
			{
				return;
			}

			int rank = 0;
			if (TryExtractLocalRank(callback->m_hSteamLeaderboardEntries, callback->m_cEntryCount, &rank))
			{
				m_characterPlacement = rank;
				m_hasCharacterPlacement = true;
			}
		}

		SteamLeaderboard_t m_globalLeaderboard = 0;
		SteamLeaderboard_t m_characterLeaderboard = 0;
		uint32_t m_characterId = kInvalidRankedCharacterId;

		bool m_globalFindPending = false;
		bool m_characterFindPending = false;
		bool m_globalPlacementPending = false;
		bool m_characterPlacementPending = false;
		bool m_hasGlobalPlacement = false;
		bool m_hasCharacterPlacement = false;

		int m_globalPlacement = 0;
		int m_characterPlacement = 0;

		double m_lastGlobalFindAttempt = -15.0;
		double m_lastCharacterFindAttempt = -15.0;
		double m_lastGlobalPlacementRequest = -kPlacementRefreshSeconds;
		double m_lastCharacterPlacementRequest = -kPlacementRefreshSeconds;

		CCallResult<RankedLeaderboardTracker, LeaderboardFindResult_t> m_globalFindResult;
		CCallResult<RankedLeaderboardTracker, LeaderboardFindResult_t> m_characterFindResult;
		CCallResult<RankedLeaderboardTracker, LeaderboardScoresDownloaded_t> m_globalPlacementResult;
		CCallResult<RankedLeaderboardTracker, LeaderboardScoresDownloaded_t> m_characterPlacementResult;
	};

	class RankedOpponentLookup
	{
	public:
		void Tick(uint64_t opponentSteamId, uint32_t characterId, bool forceEntryRefresh = false)
		{
			if (opponentSteamId == 0u || characterId >= kRankAllCharacterId || !g_interfaces.pSteamUserStatsWrapper)
			{
				return;
			}

			const double now = ImGui::GetTime();
			if (m_steamId != opponentSteamId || m_characterId != characterId)
			{
				// If only the steamId changed but character matches a prefetch, keep the leaderboard.
				const bool keepLeaderboard = (m_characterId == characterId) && (m_characterLeaderboard != 0);
				m_steamId = opponentSteamId;
				m_characterId = characterId;
				if (!keepLeaderboard)
				{
					m_characterLeaderboard = 0;
					m_findPending = false;
					m_lastFindAttempt = -15.0;
				}
				m_hasEntry = false;
				m_entryPending = false;
				m_lastEntryRequest = -30.0;
				m_info = {};
				m_info.steamId = opponentSteamId;
				m_info.characterId = characterId;
			}

			RefreshPersonaName();
			EnsureLeaderboard(now);
			RequestOpponentEntry(now, forceEntryRefresh);
		}

		// Starts the leaderboard find before the opponent SteamID is available.
		// When Tick() is later called with the matching characterId, the handle will already be ready.
		void TickLeaderboardPrefetch(uint32_t characterId)
		{
			if (characterId >= kRankAllCharacterId || !g_interfaces.pSteamUserStatsWrapper)
			{
				return;
			}
			if (m_characterId != characterId)
			{
				m_characterId = characterId;
				m_characterLeaderboard = 0;
				m_hasEntry = false;
				m_entryPending = false;
				m_findPending = false;
				m_lastFindAttempt = -15.0;
				m_lastEntryRequest = -30.0;
				m_info = {};
				m_info.characterId = characterId;
			}
			EnsureLeaderboard(ImGui::GetTime());
		}

		bool GetInfo(RankedOpponentInfo* outInfo) const
		{
			if (!outInfo || m_steamId == 0u)
			{
				return false;
			}

			*outInfo = m_info;
			outInfo->valid = m_hasEntry;
			outInfo->pending = m_findPending || m_entryPending || (!m_hasEntry && m_characterLeaderboard != 0);
			return true;
		}

	private:
		void RefreshPersonaName()
		{
			if (!g_interfaces.pSteamFriendsWrapper || m_steamId == 0u)
			{
				return;
			}

			const CSteamID steamId(m_steamId);
			const char* const name = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(steamId);
			if (name && name[0] != '\0')
			{
				m_info.displayName = name;
			}
			else
			{
				g_interfaces.pSteamFriendsWrapper->RequestUserInformation(steamId, true);
			}
		}

		void EnsureLeaderboard(double now)
		{
			if (m_characterLeaderboard || m_findPending || m_characterId >= kRankAllCharacterId || now < m_lastFindAttempt + 15.0)
			{
				return;
			}

			const char* const characterCode = GetRankLeaderboardCode(m_characterId);
			if (!characterCode)
			{
				return;
			}

			m_leaderboardName = std::string("RANK_") + characterCode;
			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->FindLeaderboard(m_leaderboardName.c_str());
			if (call)
			{
				m_findPending = true;
				m_lastFindAttempt = now;
				m_findResult.Set(call, this, &RankedOpponentLookup::OnLeaderboardFound);
			}
		}

		void RequestOpponentEntry(double now, bool forceRefresh = false)
		{
			const double refreshCooldown = forceRefresh ? 5.0 : 30.0;
			if (!m_characterLeaderboard || m_entryPending || (!forceRefresh && m_hasEntry) || now < m_lastEntryRequest + refreshCooldown)
			{
				return;
			}

			CSteamID steamId(m_steamId);
			SteamAPICall_t call = g_interfaces.pSteamUserStatsWrapper->DownloadLeaderboardEntriesForUsers(
				m_characterLeaderboard,
				&steamId,
				1);
			if (call)
			{
				m_entryPending = true;
				m_lastEntryRequest = now;
				m_entryResult.Set(call, this, &RankedOpponentLookup::OnEntryDownloaded);
			}
		}

		void OnLeaderboardFound(LeaderboardFindResult_t* callback, bool ioFailure)
		{
			m_findPending = false;
			if (ioFailure || !callback || !callback->m_bLeaderboardFound)
			{
				LOG(1, "[RANK][Prediction] failed to find %s char=%u ioFailure=%d\n",
					m_leaderboardName.empty() ? "<unknown>" : m_leaderboardName.c_str(),
					static_cast<unsigned int>(m_characterId),
					ioFailure ? 1 : 0);
				return;
			}

			m_characterLeaderboard = callback->m_hSteamLeaderboard;
			LOG(1, "[RANK][Prediction] found %s char=%u handle=%llu\n",
				m_leaderboardName.empty() ? "<unknown>" : m_leaderboardName.c_str(),
				static_cast<unsigned int>(m_characterId),
				static_cast<unsigned long long>(m_characterLeaderboard));
		}

		void OnEntryDownloaded(LeaderboardScoresDownloaded_t* callback, bool ioFailure)
		{
			m_entryPending = false;
			if (ioFailure || !callback || callback->m_cEntryCount <= 0 || !g_interfaces.pSteamUserStatsWrapper)
			{
				LOG(1, "[RANK][Prediction] opponent entry unavailable steamId=%llu ioFailure=%d count=%d\n",
					static_cast<unsigned long long>(m_steamId),
					ioFailure ? 1 : 0,
					callback ? callback->m_cEntryCount : -1);
				return;
			}

			LeaderboardEntry_t entry{};
			int32_t details[4] = {};
			if (!g_interfaces.pSteamUserStatsWrapper->GetDownloadedLeaderboardEntryQuiet(
				callback->m_hSteamLeaderboardEntries,
				0,
				&entry,
				details,
				4))
			{
				return;
			}

			m_info.steamId = entry.m_steamIDUser.ConvertToUint64();
			m_info.characterId = m_characterId;
			m_info.globalRank = entry.m_nGlobalRank;
			m_info.internalRank = (static_cast<uint32_t>(entry.m_nScore) >> 16) & 0xFFFFu;
			m_info.visibleRank = InternalRankToVisibleRank(m_info.internalRank, false);
			m_info.subscore = static_cast<uint32_t>(entry.m_nScore) & 0xFFFFu;
			m_hasEntry = true;
			RefreshPersonaName();
			LOG(1, "[RANK][Prediction] opponent steamId=%llu board=%s char=%u global=%d visible=%u internal=%u sub=%u\n",
				static_cast<unsigned long long>(m_info.steamId),
				m_leaderboardName.empty() ? "<unknown>" : m_leaderboardName.c_str(),
				static_cast<unsigned int>(m_info.characterId),
				m_info.globalRank,
				static_cast<unsigned int>(m_info.visibleRank),
				static_cast<unsigned int>(m_info.internalRank),
				static_cast<unsigned int>(m_info.subscore));
		}

		uint64_t m_steamId = 0;
		uint32_t m_characterId = kInvalidRankedCharacterId;
		SteamLeaderboard_t m_characterLeaderboard = 0;
		bool m_findPending = false;
		bool m_entryPending = false;
		bool m_hasEntry = false;
		double m_lastFindAttempt = -15.0;
		double m_lastEntryRequest = -30.0;
		std::string m_leaderboardName;
		RankedOpponentInfo m_info{};
		CCallResult<RankedOpponentLookup, LeaderboardFindResult_t> m_findResult;
		CCallResult<RankedOpponentLookup, LeaderboardScoresDownloaded_t> m_entryResult;
	};

	RankedLeaderboardTracker g_rankedLeaderboardTracker{};
	RankedDistributionSearch g_rankedDistributionSearch{};
	RankedOpponentLookup g_rankedOpponentLookup{};

	bool TryGetCachedLobbyOpponentInfo(uint64_t opponentSteamId, RankedOpponentInfo* outInfo)
	{
		if (!outInfo || opponentSteamId == 0u || !g_interfaces.pSteamMatchmakingWrapper)
		{
			return false;
		}

		uint32_t internalRank = 0;
		if (!g_interfaces.pSteamMatchmakingWrapper->GetCachedRankedHostLevel(opponentSteamId, &internalRank))
		{
			return false;
		}

		outInfo->valid = true;
		outInfo->pending = false;
		outInfo->steamId = opponentSteamId;
		outInfo->characterId = kInvalidRankedCharacterId;
		outInfo->internalRank = internalRank;
		outInfo->visibleRank = InternalRankToVisibleRank(internalRank, false);

		if (g_interfaces.pSteamFriendsWrapper)
		{
			const CSteamID steamId(opponentSteamId);
			const char* const name = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(steamId);
			if (name && name[0] != '\0')
			{
				outInfo->displayName = name;
			}
			else
			{
				g_interfaces.pSteamFriendsWrapper->RequestUserInformation(steamId, true);
			}
		}

		static uint64_t s_lastLoggedSteamId = 0;
		static uint32_t s_lastLoggedInternalRank = kInvalidRankedCharacterId;
		if (s_lastLoggedSteamId != opponentSteamId || s_lastLoggedInternalRank != internalRank)
		{
			s_lastLoggedSteamId = opponentSteamId;
			s_lastLoggedInternalRank = internalRank;
			LOG(1, "[RANK][Prediction] opponent steamId=%llu source=RANK_HOST_LEVEL visible=%u internal=%u\n",
				static_cast<unsigned long long>(opponentSteamId),
				static_cast<unsigned int>(outInfo->visibleRank),
				static_cast<unsigned int>(outInfo->internalRank));
		}
		return true;
	}

	void DrawRankedRulesDialog();

	void DrawRankedLadderWindow()
	{
		if (!g_showRankedLadderWindow)
		{
			return;
		}

		// Ensure global leaderboard is resolved, then tick the distribution search
		g_rankedLeaderboardTracker.Tick(kInvalidRankedCharacterId);
		const SteamLeaderboard_t globalHandle = g_rankedLeaderboardTracker.GetGlobalLeaderboard();
		if (globalHandle && g_interfaces.pSteamUserStatsWrapper)
		{
			const int entryCount = g_interfaces.pSteamUserStatsWrapper->GetLeaderboardEntryCount(globalHandle);
			g_rankedDistributionSearch.Tick(globalHandle, entryCount);
		}

		LabUi::Scope look;
		const float em = LabUi::Em();
		ImGui::SetNextWindowSize(ImVec2(500.0f * em, 640.0f * em), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSizeConstraints(ImVec2(420.0f * em, 260.0f * em), ImVec2(100000.0f, 100000.0f));
		ImGui::SetNextWindowBgAlpha(0.97f);
		if (!ImGui::Begin(L("Ranked ladder###RankedLadder").c_str(), &g_showRankedLadderWindow, ImGuiWindowFlags_NoCollapse))
		{
			ImGui::End();
			return;
		}

		const auto distStatus = g_rankedDistributionSearch.GetStatus();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const double time = ImGui::GetTime();

		// Who is on the ladder: the player count once it is known, the scan while it runs.
		LabUi::BeginCard("##ladder_status");
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float iconSide = 30.0f * em;
			draw->AddRectFilled(p, ImVec2(p.x + iconSide, p.y + iconSide), LabUi::Field(), 6.0f * em);
			LabUi::DrawIcon(draw, LabUi::Icon_People, ImVec2(p.x + iconSide * 0.5f, p.y + iconSide * 0.5f), 18.0f * em,
				distStatus == RankedDistributionSearch::Status::Complete ? LabUi::Accent() : LabUi::Soft());
			ImGui::SetCursorScreenPos(ImVec2(p.x + iconSide + 10.0f * em, p.y - 1.0f * em));
			ImGui::BeginGroup();
			if (distStatus == RankedDistributionSearch::Status::Complete)
			{
				ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.35f);
				ImGui::TextUnformatted(FormatRankedCount(g_rankedDistributionSearch.GetTotalPopulation()).c_str());
				ImGui::PopFont();
				ImGui::SameLine(0.0f, 6.0f * em);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", L("ranked players").c_str());
			}
			else if (distStatus == RankedDistributionSearch::Status::Searching)
			{
				ImGui::TextUnformatted(L("Counting the players on each rank...").c_str());
				ImGui::TextDisabled(L("Scanning... %d probes fired").c_str(), g_rankedDistributionSearch.GetProbesFired());
			}
			else if (distStatus == RankedDistributionSearch::Status::Failed)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, LabUi::Bad());
				ImGui::TextUnformatted(L("Distribution search failed.").c_str());
				ImGui::PopStyleColor();
				ImGui::TextDisabled("%s", L("The LP of each rank below is still right; only the player counts are missing.").c_str());
			}
			else
			{
				ImGui::TextUnformatted(!globalHandle ? L("Waiting for leaderboard handle...").c_str() : L("Opening ladder begins scan.").c_str());
				ImGui::TextDisabled("%s", L("Player counts come from Steam's ranked leaderboard.").c_str());
			}
			ImGui::EndGroup();
			LabUi::ItemTip(L("Players are counted from the global ranked leaderboard (RANK_ALL), one rank at a time. It takes a few seconds the first time the ladder is opened.").c_str());

			if (distStatus == RankedDistributionSearch::Status::Complete)
			{
				const std::string samples = FormatText(L("%u samples").c_str(),
					static_cast<unsigned int>(g_rankedDistributionSearch.GetProbeEntries().size()));
				LabUi::SameLineRight(ImGui::CalcTextSize(samples.c_str()).x);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", samples.c_str());
				LabUi::ItemTip(L("Leaderboard entries read to find where each rank starts and ends.").c_str());
			}

			// While scanning: a bar that fills as the ranks get counted.
			if (distStatus == RankedDistributionSearch::Status::Searching)
			{
				ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
				const ImVec2 b = ImGui::GetCursorScreenPos();
				const float w = ImGui::GetContentRegionAvail().x;
				const float h = 5.0f * em;
				draw->AddRectFilled(b, ImVec2(b.x + w, b.y + h), LabUi::Field(), h * 0.5f);
				const float done = g_rankedDistributionSearch.GetProgress();
				if (done > 0.0f)
				{
					draw->AddRectFilled(b, ImVec2(b.x + w * done, b.y + h), LabUi::Accent(), h * 0.5f);
				}
				// A soft glint running along the bar so it reads as working even between steps.
				const float glint = static_cast<float>(std::fmod(time * 0.6, 1.0));
				const float gx = b.x + w * glint;
				draw->AddRectFilled(ImVec2((std::max)(b.x, gx - 30.0f * em), b.y), ImVec2((std::min)(b.x + w, gx), b.y + h), LabUi::Text(0.18f), h * 0.5f);
				ImGui::Dummy(ImVec2(w, h));
			}
		}
		LabUi::EndCard();
		ImGui::Spacing();

		// Column layout, shared by the header and the rows.
		const float stripe = 4.0f * em;
		const float rankX = stripe + 8.0f * em;
		const float tagWidth = ImGui::CalcTextSize("Kisshin").x + 16.0f * em;
		const float lpX = rankX + tagWidth + 14.0f * em;
		const float lpWidth = (std::max)(ImGui::CalcTextSize("000000 LP").x,
			(std::max)(ImGui::CalcTextSize(L("Starts at").c_str()).x, ImGui::CalcTextSize(L("Next rank at").c_str()).x)) + 14.0f * em;
		const float nextX = lpX + lpWidth;
		const float popX = nextX + lpWidth;

		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float lineHeight = ImGui::GetTextLineHeight();
			struct Header { float x; const char* label; const char* tip; };
			const Header headers[] = {
				{ rankX, L("Rank").c_str(), L("Click a rank to see its rules.").c_str() },
				{ lpX, L("Starts at").c_str(), L("Total LP at which this rank starts.").c_str() },
				{ nextX, L("Next rank at").c_str(), L("Total LP at which the next rank starts.").c_str() },
				{ popX, L("Players").c_str(), L("Players at this rank on the ranked leaderboard, and their share of everyone ranked.").c_str() },
			};
			for (const Header& header : headers)
			{
				ImGui::SetCursorScreenPos(ImVec2(p.x + header.x, p.y));
				ImGui::TextDisabled("%s", header.label);
				LabUi::ItemTip(header.tip);
			}
			ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + lineHeight + 4.0f * em));
		}

		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		ImGui::BeginChild("ranked_ladder_rows", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
		ImGui::PopStyleColor();
		ImDrawList* rowDraw = ImGui::GetWindowDrawList();

		constexpr uint32_t rankCount = static_cast<uint32_t>(sizeof(kRankedLpBoundsTable) / sizeof(kRankedLpBoundsTable[0]));
		// Bars are scaled to the second biggest rank: LV1 holds about half of everyone (every new
		// player), and scaled to it every other bar would be a sliver. The one above is drawn full,
		// with a break in it.
		float maxPercent = 0.0f;
		float secondPercent = 0.0f;
		for (uint32_t internalRank = 0; internalRank < rankCount; ++internalRank)
		{
			uint32_t count = 0u;
			float percent = 0.0f;
			bool loading = false;
			if (g_rankedDistributionSearch.GetRankPopulationStats(internalRank + 1u, &count, &percent, &loading))
			{
				if (percent > maxPercent)
				{
					secondPercent = maxPercent;
					maxPercent = percent;
				}
				else
				{
					secondPercent = (std::max)(secondPercent, percent);
				}
			}
		}
		const float barScale = secondPercent > 0.0f ? secondPercent : maxPercent;

		const float rowHeight = ImGui::GetTextLineHeight() + 12.0f * em;
		const float tagHeight = CalcRankTagSize("LV1").y;
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 2.0f * em));
		// Row -1 is AUTH (no rank yet), then every rank from LV1 up.
		for (int row = -1; row < static_cast<int>(rankCount); ++row)
		{
			const bool auth = row < 0;
			const uint32_t internalRank = auth ? 0u : static_cast<uint32_t>(row);
			const uint32_t visibleRank = auth ? 0u : internalRank + 1u;
			const std::string rankLabel = FormatVisibleRankLabel(visibleRank, auth);
			const ImVec4 rankColor = GetVisibleRankColor(visibleRank, auth);
			const uint32_t requiredLp = auth ? 0u : GetCumulativeRankedLpBase(internalRank);
			const uint32_t nextLp = auth ? 0u : requiredLp + GetRankedLpSpan(internalRank);

			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float width = ImGui::GetContentRegionAvail().x;
			ImGui::PushID(row);
			const bool clicked = ImGui::InvisibleButton("##ladder_row", ImVec2(width, rowHeight)) && !auth;
			const bool hovered = ImGui::IsItemHovered();
			ImGui::PopID();
			const ImVec2 rowEnd(p.x + width, p.y + rowHeight);
			rowDraw->AddRectFilled(p, rowEnd, hovered && !auth ? LabUi::RowHover() : LabUi::Row(row % 2 == 0 ? 0.80f : 0.55f), 5.0f * em);
			rowDraw->AddRectFilled(p, ImVec2(p.x + stripe, rowEnd.y), RankedColorU32(rankColor, 0.85f), 5.0f * em, ImDrawFlags_RoundCornersLeft);

			const ImVec2 tagSize = CalcRankTagSize(rankLabel.c_str(), tagWidth);
			DrawRankTagAt(rowDraw, ImVec2(p.x + rankX, p.y + (rowHeight - tagHeight) * 0.5f), tagSize, rankLabel.c_str(), rankColor,
				hovered && !auth ? 0.30f : 0.12f);

			const float textY = p.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
			const ImU32 lpColour = ImGui::GetColorU32(GetRankedThresholdColor());
			rowDraw->AddText(ImVec2(p.x + lpX, textY), lpColour, FormatText("%u LP", requiredLp).c_str());
			if (auth)
			{
				rowDraw->AddText(ImVec2(p.x + nextX, textY), lpColour, "LV1");
			}
			else
			{
				rowDraw->AddText(ImVec2(p.x + nextX, textY), lpColour, FormatText("%u LP", nextLp).c_str());
			}

			// Players: a bar of the rank's share (against the biggest rank), the count and the share.
			const float barX = p.x + popX;
			const float barWidth = (std::max)(30.0f * em, (std::min)(90.0f * em, rowEnd.x - barX - 120.0f * em));
			const float barHeight = 6.0f * em;
			const float barY = p.y + (rowHeight - barHeight) * 0.5f;
			uint32_t populationCount = 0u;
			float populationPercent = 0.0f;
			bool populationLoading = false;
			const bool haveCount = !auth && g_rankedDistributionSearch.GetRankPopulationStats(visibleRank, &populationCount, &populationPercent, &populationLoading);
			if (auth)
			{
				rowDraw->AddText(ImVec2(barX, textY), LabUi::Faint(), L("Ignored").c_str());
			}
			else
			{
				rowDraw->AddRectFilled(ImVec2(barX, barY), ImVec2(barX + barWidth, barY + barHeight), LabUi::Field(), barHeight * 0.5f);
				if (haveCount)
				{
					const bool capped = barScale > 0.0f && populationPercent > barScale;
					const float fill = barScale > 0.0f ? (std::min)(1.0f, populationPercent / barScale) : 0.0f;
					if (populationCount > 0u)
					{
						rowDraw->AddRectFilled(ImVec2(barX, barY), ImVec2(barX + (std::max)(barHeight, barWidth * fill), barY + barHeight),
							RankedColorU32(rankColor, 0.80f), barHeight * 0.5f);
					}
					if (capped)
					{
						// The break: a gap of the row's colour across the bar.
						const float bx = barX + barWidth * 0.72f;
						const ImU32 gapColour = LabUi::Panel();
						rowDraw->AddQuadFilled(ImVec2(bx, barY + barHeight + 1.0f * em), ImVec2(bx + 2.0f * em, barY - 1.0f * em),
							ImVec2(bx + 5.0f * em, barY - 1.0f * em), ImVec2(bx + 3.0f * em, barY + barHeight + 1.0f * em), gapColour);
					}
					const std::string countText = FormatRankedCount(populationCount);
					const float countX = barX + barWidth + 10.0f * em;
					rowDraw->AddText(ImVec2(countX, textY), populationCount > 0u ? LabUi::Text() : LabUi::Faint(), countText.c_str());
					rowDraw->AddText(ImVec2(countX + ImGui::CalcTextSize(countText.c_str()).x + 6.0f * em, textY), LabUi::Faint(),
						FormatText("%.2f%%", populationPercent).c_str());
				}
				else if (populationLoading)
				{
					// A pulse through the empty bar, row after row, while the counts come in.
					const float phase = static_cast<float>(std::fmod(time * 1.2 - row * 0.05, 1.0));
					const float pulse = 0.5f + 0.5f * std::sin(phase * 6.2831853f);
					rowDraw->AddRectFilled(ImVec2(barX, barY), ImVec2(barX + barWidth, barY + barHeight), LabUi::Soft(0.10f + 0.15f * pulse), barHeight * 0.5f);
					rowDraw->AddText(ImVec2(barX + barWidth + 10.0f * em, textY), LabUi::Faint(), L("Loading").c_str());
				}
				else
				{
					rowDraw->AddText(ImVec2(barX + barWidth + 10.0f * em, textY), LabUi::Faint(), "--");
				}
			}

			if (hovered)
			{
				if (auth)
				{
					ImGui::SetTooltip("%s", L("Not ranked yet. AUTH players are not counted in the ladder.").c_str());
				}
				else
				{
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					ImGui::BeginTooltip();
					ImGui::TextColored(rankColor, "%s", rankLabel.c_str());
					ImGui::TextUnformatted(FormatText(L("From %u LP to %u LP").c_str(), requiredLp, nextLp).c_str());
					if (haveCount)
					{
						ImGui::TextUnformatted(FormatText(L("%s players (%.2f%%)").c_str(), FormatRankedCount(populationCount).c_str(), populationPercent).c_str());
					}
					ImGui::TextDisabled("%s", L("Click to see this rank's rules.").c_str());
					ImGui::EndTooltip();
				}
			}
			if (clicked)
			{
				OpenRankedRulesDialogForRank(internalRank);
			}
		}
		ImGui::PopStyleVar();
		ImGui::EndChild();
		ImGui::End();
	}

	void DrawRankedProgressCharacterSelectorDialog()
	{
		if (g_rankedProgressCharacterSelectorOpenRequested)
		{
			ImGui::OpenPopup(L("Select ranked character###RankedProgressCharacterSelector").c_str());
			g_rankedProgressCharacterSelectorOpenRequested = false;
		}

		CenterNextRankedRulesPopup();
		RankedUi::SetNextModalDefaultSize(420.0f, 360.0f);
		bool selectorOpen = true;
		if (!ImGui::BeginPopupModal(L("Select ranked character###RankedProgressCharacterSelector").c_str(), &selectorOpen, ImGuiWindowFlags_NoCollapse))
		{
			return;
		}
		if (!selectorOpen)
		{
			ImGui::EndPopup();
			return;
		}

		ImGui::BeginChild("ranked_progress_character_selector_scroll", ImVec2(0.0f, 300.0f), false);
		const int characterCount = getCharactersCount();
		for (int characterIndex = 0; characterIndex < characterCount; ++characterIndex)
		{
			const bool selected = static_cast<uint32_t>(characterIndex) == g_manualRankedProgressCharacterId;
			if (ImGui::Selectable(getCharacterNameByIndexA(characterIndex).c_str(), selected))
			{
				g_manualRankedProgressCharacterId = static_cast<uint32_t>(characterIndex);
				g_manualRankedProgressOpen = true;
				g_lastRankedOverlayCharacterId = g_manualRankedProgressCharacterId;
				ImGui::CloseCurrentPopup();
			}
			if (selected)
			{
				ImGui::SetItemDefaultFocus();
			}
		}
		ImGui::EndChild();
		ImGui::EndPopup();
	}

	void DrawRankedGlobalDialogs()
	{
		DrawRankedProgressCharacterSelectorDialog();
		DrawRankedRulesDialog();
		DrawRankedLadderWindow();
		DrawSteamUploadsDialog();
	}

	bool IsRankAllOrigin(const char* origin)
	{
		if (!origin)
		{
			return false;
		}

		return std::string(origin).find("RANK_ALL") != std::string::npos;
	}

	bool IsRankedProgressMenuState(int state, int state1)
	{
		return state == 4 && (state1 == 30 || state1 == 31 || state1 == 34);
	}

	struct RankedNetworkLite
	{
		int state = -1;
		int state1 = -1;
		// Extra fields captured for victory-screen research; offsets from kRankedNetworkStructRva.
		int x08 = -1;
		int x0c = -1;
		int x10 = -1;
		int x14 = -1;
		int xe0 = -1;   // read in RankedStep fn at 004a47c0 — may indicate lobby-closed
		int xf4 = -1;   // read in RankedStep case 9 — checked == 3 (set format?)
	};

	struct RankedVictoryStepLite
	{
		int step = -1;             // 004A47C0 logs this as "RankedStep %d" from +0x08.
		int rematchPending = -1;   // +0x20; set to 1 after local confirm.
		int initialSelection = -1; // +0x24.
		int rematchMode = -1;      // +0x28; 1=selectable, 2=confirmed, 3=waiting.
		int inputDelay = -1;       // +0x34; confirm is polled only after this reaches 0.
		int opponentDelay = -1;    // +0x38.
	};

	bool CaptureRankedNetworkLite(RankedNetworkLite* outState)
	{
		if (!outState)
		{
			return false;
		}

		*outState = {};
		outState->state = -1;
		outState->state1 = -1;

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		const uint8_t* const network = reinterpret_cast<const uint8_t*>(moduleBase + kRankedNetworkStructRva);
		if (IsBadReadPtr(network, 0xf8))
		{
			return false;
		}

		outState->state  = *reinterpret_cast<const int*>(network + 0x00);
		outState->state1 = *reinterpret_cast<const int*>(network + 0x04);
		outState->x08    = *reinterpret_cast<const int*>(network + 0x08);
		outState->x0c    = *reinterpret_cast<const int*>(network + 0x0c);
		outState->x10    = *reinterpret_cast<const int*>(network + 0x10);
		outState->x14    = *reinterpret_cast<const int*>(network + 0x14);
		outState->xe0    = *reinterpret_cast<const int*>(network + 0xe0);
		outState->xf4    = *reinterpret_cast<const int*>(network + 0xf4);
		return true;
	}

	bool CaptureRankedVictoryStepLite(RankedVictoryStepLite* outState)
	{
		if (!outState)
		{
			return false;
		}

		*outState = {};
		outState->step = -1;
		outState->rematchPending = -1;
		outState->initialSelection = -1;
		outState->rematchMode = -1;
		outState->inputDelay = -1;
		outState->opponentDelay = -1;

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		const uint8_t* const rankedStep = reinterpret_cast<const uint8_t*>(moduleBase + kRankedStepStructRva);
		if (IsBadReadPtr(rankedStep, 0x3c))
		{
			return false;
		}

		outState->step = *reinterpret_cast<const int*>(rankedStep + 0x08);
		outState->rematchPending = *reinterpret_cast<const int*>(rankedStep + 0x20);
		outState->initialSelection = *reinterpret_cast<const int*>(rankedStep + 0x24);
		outState->rematchMode = *reinterpret_cast<const int*>(rankedStep + 0x28);
		outState->inputDelay = *reinterpret_cast<const int*>(rankedStep + 0x34);
		outState->opponentDelay = *reinterpret_cast<const int*>(rankedStep + 0x38);
		return true;
	}

	uint32_t ReadRankedEntryFlag()
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return 0u;
		}

		const uint32_t* const flag = reinterpret_cast<const uint32_t*>(moduleBase + kRankedEntryFlagRva);
		if (IsBadReadPtr(flag, sizeof(uint32_t)))
		{
			return 0u;
		}

		return *flag;
	}

	uint32_t SumRankedWordPairs(const uint8_t* rowObject, size_t startOffset)
	{
		if (!rowObject)
		{
			return 0;
		}

		uint32_t total = 0;
		for (size_t pairIndex = 0; pairIndex < 0x20; ++pairIndex)
		{
			const size_t pairOffset = startOffset + pairIndex * 4;
			total += *reinterpret_cast<const uint16_t*>(rowObject + pairOffset - 2);
			total += *reinterpret_cast<const uint16_t*>(rowObject + pairOffset);
		}
		return total;
	}

	uint32_t HashRankedRowObject(const uint8_t* rowObject, size_t size)
	{
		if (!rowObject || size == 0)
		{
			return 0u;
		}

		uint32_t hash = 2166136261u;
		for (size_t i = 0; i < size; ++i)
		{
			hash ^= rowObject[i];
			hash *= 16777619u;
		}
		return hash;
	}

	void LogRankedSnapshotCore(const char* tag, const RankedProgressOverlaySnapshot& snapshot)
	{
		if (!IsRankedOverlayDiagnosticsEnabled())
		{
			return;
		}

		const uint32_t internalRank = snapshot.rawPackedField00 & 0xFFFFu;
		const uint32_t uploadedPacked = (internalRank << 16) | (snapshot.packedSubscore & 0xFFFFu);
		const uint32_t rankProgress = snapshot.currentLp >= snapshot.cumulativeBase
			? (snapshot.currentLp - snapshot.cumulativeBase)
			: 0u;
		const bool rawAtUpper = snapshot.rawUpperThreshold != 0u && snapshot.packedSubscore >= snapshot.rawUpperThreshold;
		const bool rawOutOfBounds =
			snapshot.rawLowerThreshold != 0u &&
			(snapshot.packedSubscore < snapshot.rawLowerThreshold || snapshot.packedSubscore > snapshot.rawUpperThreshold);
		LOG(1, "[RANK][OverlayCore] tag=%s row=%u visible=%u internal=%u rawSub=%u rawLower=%u rawUpper=%u rawAtUpper=%d rawOutOfBounds=%d cumulativeBase=%u rankProgress=%u rankSpan=%u cumulativeLp=%u cumulativeNext=%u remaining=%u progress=%.6f promo=%u/%u demo=%u/%u packed00=0x%08X uploadPacked=0x%08X raw04=0x%08X raw0C=0x%08X raw10=0x%08X raw14=0x%08X raw18=0x%08X raw20=0x%08X rawE0=0x%08X rawE4=0x%08X rawE8=0x%08X rawEC=0x%08X metaNext=%u f4=0x%08X matches=%u wins=%u net=%d/%d selector=%u cursor=%u\n",
			tag ? tag : "<null>",
			static_cast<unsigned int>(snapshot.rowIndex),
			static_cast<unsigned int>(snapshot.currentRank),
			static_cast<unsigned int>(internalRank),
			static_cast<unsigned int>(snapshot.packedSubscore),
			static_cast<unsigned int>(snapshot.rawLowerThreshold),
			static_cast<unsigned int>(snapshot.rawUpperThreshold),
			rawAtUpper ? 1 : 0,
			rawOutOfBounds ? 1 : 0,
			static_cast<unsigned int>(snapshot.cumulativeBase),
			static_cast<unsigned int>(rankProgress),
			static_cast<unsigned int>(snapshot.rankSpan),
			static_cast<unsigned int>(snapshot.currentLp),
			static_cast<unsigned int>(snapshot.nextThreshold),
			static_cast<unsigned int>(snapshot.remainingLp),
			snapshot.progress,
			static_cast<unsigned int>(snapshot.promotionCounter),
			static_cast<unsigned int>(snapshot.promotionCounterLimit),
			static_cast<unsigned int>(snapshot.demotionCounter),
			static_cast<unsigned int>(snapshot.demotionCounterLimit),
			static_cast<unsigned int>(snapshot.rawPackedField00),
			static_cast<unsigned int>(uploadedPacked),
			static_cast<unsigned int>(snapshot.rawField04),
			static_cast<unsigned int>(snapshot.rawField0C),
			static_cast<unsigned int>(snapshot.rawField10),
			static_cast<unsigned int>(snapshot.rawField14),
			static_cast<unsigned int>(snapshot.rawField18),
			static_cast<unsigned int>(snapshot.rawField20),
			static_cast<unsigned int>(snapshot.rawFieldE0),
			static_cast<unsigned int>(snapshot.rawFieldE4),
			static_cast<unsigned int>(snapshot.rawFieldE8),
			static_cast<unsigned int>(snapshot.rawFieldEC),
			static_cast<unsigned int>(snapshot.metadataNextRank),
			static_cast<unsigned int>(snapshot.debugFieldF4),
			static_cast<unsigned int>(snapshot.totalPoints),
			static_cast<unsigned int>(snapshot.earnedPoints),
			snapshot.networkState,
			snapshot.networkState1,
			static_cast<unsigned int>(snapshot.selectorValue),
			static_cast<unsigned int>(snapshot.cursorValue));
	}

	void LogRankedDisplayStateCore(const char* tag, const RankedProgressDisplayState& state)
	{
		if (!IsRankedOverlayDiagnosticsEnabled())
		{
			return;
		}

		const uint32_t internalRank = VisibleRankToInternalRank(state.visibleRank);
		const uint32_t uploadedPacked = (internalRank << 16) | (state.packedSubscore & 0xFFFFu);
		const uint32_t rankProgress = state.currentLp >= state.cumulativeBase
			? (state.currentLp - state.cumulativeBase)
			: 0u;
		const bool rawAtUpper = state.rawUpperThreshold != 0u && state.packedSubscore >= state.rawUpperThreshold;
		const bool rawOutOfBounds =
			state.rawLowerThreshold != 0u &&
			(state.packedSubscore < state.rawLowerThreshold || state.packedSubscore > state.rawUpperThreshold);
		LOG(1, "[RANK][OverlayDisplay] tag=%s valid=%d char=%u visible=%u internal=%u rawSub=%u rawLower=%u rawUpper=%u rawAtUpper=%d rawOutOfBounds=%d cumulativeBase=%u rankProgress=%u rankSpan=%u cumulativeLp=%u cumulativeNext=%u progress=%.6f promo=%u/%u demo=%u/%u packed00=0x%08X uploadPacked=0x%08X raw04=0x%08X raw0C=0x%08X raw10=0x%08X raw20=0x%08X metaNext=%u lpFromUpload=%d thresholdKnown=%d\n",
			tag ? tag : "<null>",
			state.valid ? 1 : 0,
			static_cast<unsigned int>(state.characterId),
			static_cast<unsigned int>(state.visibleRank),
			static_cast<unsigned int>(internalRank),
			static_cast<unsigned int>(state.packedSubscore),
			static_cast<unsigned int>(state.rawLowerThreshold),
			static_cast<unsigned int>(state.rawUpperThreshold),
			rawAtUpper ? 1 : 0,
			rawOutOfBounds ? 1 : 0,
			static_cast<unsigned int>(state.cumulativeBase),
			static_cast<unsigned int>(rankProgress),
			static_cast<unsigned int>(state.rankSpan),
			static_cast<unsigned int>(state.currentLp),
			static_cast<unsigned int>(state.nextThreshold),
			state.progress,
			static_cast<unsigned int>(state.promotionCounter),
			static_cast<unsigned int>(state.promotionCounterLimit),
			static_cast<unsigned int>(state.demotionCounter),
			static_cast<unsigned int>(state.demotionCounterLimit),
			static_cast<unsigned int>(state.rawPackedField00),
			static_cast<unsigned int>(uploadedPacked),
			static_cast<unsigned int>(state.rawField04),
			static_cast<unsigned int>(state.rawField0C),
			static_cast<unsigned int>(state.rawField10),
			static_cast<unsigned int>(state.rawField20),
			static_cast<unsigned int>(state.metadataNextRank),
			state.lpFromUpload ? 1 : 0,
			state.thresholdKnown ? 1 : 0);
	}

	void MaybeLogRankedRowDump(uint32_t rowIndex, const uint8_t* rowObject, const RankedProgressOverlaySnapshot& snapshot)
	{
		if (!IsRankedOverlayDiagnosticsEnabled() || !rowObject || rowIndex >= 0x40)
		{
			return;
		}

		const bool hasMeaningfulData =
			snapshot.currentRank != 0u ||
			snapshot.rawField0C != 0u ||
			snapshot.rawField10 != 0u ||
			snapshot.totalPoints != 0u ||
			snapshot.earnedPoints != 0u ||
			snapshot.metadataNextRank != 0u;
		if (!hasMeaningfulData)
		{
			return;
		}

		static std::array<uint32_t, 64> s_lastRowHashes{};
		static std::array<std::array<uint8_t, 0x180>, 64> s_lastRowBytes{};
		static std::array<uint8_t, 64> s_hasLastRowBytes{};
		constexpr size_t kRowObjectSize = 0x180;
		constexpr size_t kDumpStride = 0x20;

		const uint32_t rowHash = HashRankedRowObject(rowObject, kRowObjectSize);
		if (s_lastRowHashes[rowIndex] == rowHash)
		{
			return;
		}

		if (s_hasLastRowBytes[rowIndex] != 0)
		{
			unsigned int changedWords = 0;
			for (size_t offset = 0; offset < kRowObjectSize; offset += sizeof(uint32_t))
			{
				const uint32_t before = *reinterpret_cast<const uint32_t*>(s_lastRowBytes[rowIndex].data() + offset);
				const uint32_t after = *reinterpret_cast<const uint32_t*>(rowObject + offset);
				if (before == after)
				{
					continue;
				}

				++changedWords;
				const uint16_t beforeLo = static_cast<uint16_t>(before & 0xFFFFu);
				const uint16_t beforeHi = static_cast<uint16_t>((before >> 16) & 0xFFFFu);
				const uint16_t afterLo = static_cast<uint16_t>(after & 0xFFFFu);
				const uint16_t afterHi = static_cast<uint16_t>((after >> 16) & 0xFFFFu);
				const char* region = "other";
				if (offset >= 0x24 && offset < 0xA4)
				{
					region = "total_region";
				}
				else if (offset >= 0xA4 && offset < 0x124)
				{
					region = "earned_region";
				}

				LOG(1, "[RANK][OverlayRowDiff] row=%u off=0x%03X region=%s before=0x%08X after=0x%08X before16=[0x%04X,0x%04X] after16=[0x%04X,0x%04X]\n",
					static_cast<unsigned int>(rowIndex),
					static_cast<unsigned int>(offset),
					region,
					static_cast<unsigned int>(before),
					static_cast<unsigned int>(after),
					static_cast<unsigned int>(beforeLo),
					static_cast<unsigned int>(beforeHi),
					static_cast<unsigned int>(afterLo),
					static_cast<unsigned int>(afterHi));
			}

			if (changedWords > 0u)
			{
				LOG(1, "[RANK][OverlayRowDiff] row=%u changedWords=%u newHash=0x%08X\n",
					static_cast<unsigned int>(rowIndex),
					changedWords,
					static_cast<unsigned int>(rowHash));
			}
		}

		s_lastRowHashes[rowIndex] = rowHash;
		std::memcpy(s_lastRowBytes[rowIndex].data(), rowObject, kRowObjectSize);
		s_hasLastRowBytes[rowIndex] = 1;

		LOG(1, "[RANK][OverlayRowDump] row=%u rank=%u lp=%u nextLp=%u wins=%u matches=%u metadataNext=%u hash=0x%08X\n",
			static_cast<unsigned int>(rowIndex),
			static_cast<unsigned int>(snapshot.currentRank),
			static_cast<unsigned int>(snapshot.currentLp),
			static_cast<unsigned int>(snapshot.nextThreshold),
			static_cast<unsigned int>(snapshot.earnedPoints),
			static_cast<unsigned int>(snapshot.totalPoints),
			static_cast<unsigned int>(snapshot.metadataNextRank),
			static_cast<unsigned int>(rowHash));

		for (size_t offset = 0; offset < kRowObjectSize; offset += kDumpStride)
		{
			const uint32_t d0 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x00);
			const uint32_t d4 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x04);
			const uint32_t d8 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x08);
			const uint32_t dC = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x0C);
			const uint32_t d10 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x10);
			const uint32_t d14 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x14);
			const uint32_t d18 = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x18);
			const uint32_t d1C = *reinterpret_cast<const uint32_t*>(rowObject + offset + 0x1C);
			LOG(1, "[RANK][OverlayRowDump] row=%u off=0x%03X data=%08X %08X %08X %08X %08X %08X %08X %08X\n",
				static_cast<unsigned int>(rowIndex),
				static_cast<unsigned int>(offset),
				static_cast<unsigned int>(d0),
				static_cast<unsigned int>(d4),
				static_cast<unsigned int>(d8),
				static_cast<unsigned int>(dC),
				static_cast<unsigned int>(d10),
				static_cast<unsigned int>(d14),
				static_cast<unsigned int>(d18),
				static_cast<unsigned int>(d1C));
		}
	}

	bool TryGetRankedTableBase(uintptr_t* outBase)
	{
		if (!outBase)
		{
			return false;
		}

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase == 0)
		{
			return false;
		}

		typedef uintptr_t(__cdecl* RankedTableBaseFn)();
		const RankedTableBaseFn rankedTableBaseFn = reinterpret_cast<RankedTableBaseFn>(moduleBase + kRankedTableBaseFnRva);
		const uintptr_t rankedTableBase = rankedTableBaseFn ? rankedTableBaseFn() : 0;
		if (rankedTableBase == 0 || IsBadReadPtr(reinterpret_cast<const void*>(rankedTableBase + 0xD4), 4))
		{
			return false;
		}

		*outBase = rankedTableBase;
		return true;
	}

	bool TryResolveCharacterIdFromPackedUploadScoreInternal(int32_t score, uint32_t* outCharacterId)
	{
		if (!outCharacterId)
		{
			return false;
		}

		uintptr_t rankedTableBase = 0;
		if (!TryGetRankedTableBase(&rankedTableBase))
		{
			return false;
		}

		const uint32_t rawScore = static_cast<uint32_t>(score);
		const uint32_t internalRank = (rawScore >> 16) & 0xFFFFu;
		const uint32_t subscore = rawScore & 0xFFFFu;
		const uint32_t expectedPackedField00 = (subscore << 16) | internalRank;
		for (uint32_t rowIndex = 0; rowIndex < 0x40u; ++rowIndex)
		{
			const uint8_t* const rowObject = reinterpret_cast<const uint8_t*>(rankedTableBase + 0xD4 + rowIndex * 0x180);
			if (IsBadReadPtr(rowObject, 4))
			{
				continue;
			}

			if (*reinterpret_cast<const uint32_t*>(rowObject + 0x00) == expectedPackedField00)
			{
				*outCharacterId = rowIndex;
				return true;
			}
		}

		return false;
	}

	bool FillRankedProgressSnapshotForRow(uint32_t rowIndex, uint32_t selectorValue, uint32_t cursorValue, int networkState, int networkState1, RankedProgressOverlaySnapshot* outSnapshot)
	{
		if (!outSnapshot || rowIndex >= 0x40)
		{
			return false;
		}

		uintptr_t rankedTableBase = 0;
		if (!TryGetRankedTableBase(&rankedTableBase))
		{
			return false;
		}

		const uint8_t* const rowObject = reinterpret_cast<const uint8_t*>(rankedTableBase + 0xD4 + rowIndex * 0x180);
		if (IsBadReadPtr(rowObject, 0x126))
		{
			return false;
		}

		*outSnapshot = {};
		outSnapshot->active = true;
		outSnapshot->rowIndex = rowIndex;
		outSnapshot->selectorValue = selectorValue;
		outSnapshot->cursorValue = cursorValue;
		outSnapshot->networkState = networkState;
		outSnapshot->networkState1 = networkState1;
		const uint32_t packedField00 = *reinterpret_cast<const uint32_t*>(rowObject + 0x00);
		outSnapshot->rawPackedField00 = packedField00;
		outSnapshot->currentRank = packedField00 & 0xFFFFu;
		outSnapshot->packedSubscore = (packedField00 >> 16) & 0xFFFFu;
		const uint32_t rawField04 = *reinterpret_cast<const uint32_t*>(rowObject + 0x04);
		outSnapshot->rawField04 = rawField04;
		outSnapshot->promotionCounter = rawField04 & 0xFFFFu;
		outSnapshot->demotionCounter = (rawField04 >> 16) & 0xFFFFu;
		outSnapshot->rawField0C = *reinterpret_cast<const uint32_t*>(rowObject + 0x0C);
		outSnapshot->rawField10 = *reinterpret_cast<const uint32_t*>(rowObject + 0x10);
		outSnapshot->rawField14 = *reinterpret_cast<const uint32_t*>(rowObject + 0x14);
		outSnapshot->rawField18 = *reinterpret_cast<const uint32_t*>(rowObject + 0x18);
		outSnapshot->rawField20 = *reinterpret_cast<const uint32_t*>(rowObject + 0x20);
		outSnapshot->rawFieldE0 = *reinterpret_cast<const uint32_t*>(rowObject + 0xE0);
		outSnapshot->rawFieldE4 = *reinterpret_cast<const uint32_t*>(rowObject + 0xE4);
		outSnapshot->rawFieldE8 = *reinterpret_cast<const uint32_t*>(rowObject + 0xE8);
		outSnapshot->rawFieldEC = *reinterpret_cast<const uint32_t*>(rowObject + 0xEC);
		outSnapshot->totalPoints = SumRankedWordPairs(rowObject, 0x26);
		outSnapshot->earnedPoints = SumRankedWordPairs(rowObject, 0xA6);
		outSnapshot->remainingPoints = outSnapshot->totalPoints > outSnapshot->earnedPoints
			? (outSnapshot->totalPoints - outSnapshot->earnedPoints)
			: 0u;
		outSnapshot->metadataNextRank = (*reinterpret_cast<const uint32_t*>(rowObject + 0xD4) >> 16) & 0xFFFFu;
		outSnapshot->debugFieldF4 = *reinterpret_cast<const uint32_t*>(rowObject + 0xF4);
		outSnapshot->isUnranked = outSnapshot->currentRank == 0;
		int16_t promotionCounterLimit = 0;
		int16_t demotionCounterLimit = 0;
		if (!outSnapshot->isUnranked &&
			TryGetRankedLpBounds(outSnapshot->currentRank, &outSnapshot->lowerThreshold, &outSnapshot->nextThreshold, &promotionCounterLimit, &demotionCounterLimit))
		{
			outSnapshot->promotionCounterLimit = promotionCounterLimit > 0 ? static_cast<uint32_t>(promotionCounterLimit) : 0u;
			if (outSnapshot->promotionCounterLimit == 0u)
			{
				outSnapshot->promotionCounter = 0u;
			}
			else if (outSnapshot->promotionCounter > outSnapshot->promotionCounterLimit)
			{
				outSnapshot->promotionCounter = outSnapshot->promotionCounterLimit;
			}
			outSnapshot->demotionCounterLimit = demotionCounterLimit > 0 ? static_cast<uint32_t>(demotionCounterLimit) : 0u;
			if (outSnapshot->demotionCounterLimit == 0u)
			{
				outSnapshot->demotionCounter = 0u;
			}
			else if (outSnapshot->demotionCounter > outSnapshot->demotionCounterLimit)
			{
				outSnapshot->demotionCounter = outSnapshot->demotionCounterLimit;
			}
			const uint32_t rawLowerThreshold = outSnapshot->lowerThreshold;
			const uint32_t rawUpperThreshold = outSnapshot->nextThreshold;
			const uint32_t cumulativeBase = GetCumulativeRankedLpBase(outSnapshot->currentRank);
			const uint32_t rankSpan = rawUpperThreshold - rawLowerThreshold;
			outSnapshot->rawLowerThreshold = rawLowerThreshold;
			outSnapshot->rawUpperThreshold = rawUpperThreshold;
			outSnapshot->cumulativeBase = cumulativeBase;
			outSnapshot->rankSpan = rankSpan;
			uint32_t rankProgressLp = 0u;
			if (outSnapshot->packedSubscore > rawLowerThreshold)
			{
				rankProgressLp = outSnapshot->packedSubscore - rawLowerThreshold;
				if (rankProgressLp > rankSpan)
				{
					rankProgressLp = rankSpan;
				}
			}

			outSnapshot->currentLp = cumulativeBase + rankProgressLp;
			outSnapshot->lowerThreshold = cumulativeBase;
			outSnapshot->nextThreshold = cumulativeBase + rankSpan;
			outSnapshot->remainingLp = outSnapshot->nextThreshold > outSnapshot->currentLp
				? (outSnapshot->nextThreshold - outSnapshot->currentLp)
				: 0u;
			outSnapshot->progress = ComputeRankedLpProgress(
				outSnapshot->currentLp,
				outSnapshot->lowerThreshold,
				outSnapshot->nextThreshold);
		}
		else
		{
			outSnapshot->lowerThreshold = 0u;
			outSnapshot->nextThreshold = 0u;
			outSnapshot->rawLowerThreshold = 0u;
			outSnapshot->rawUpperThreshold = 0u;
			outSnapshot->cumulativeBase = 0u;
			outSnapshot->rankSpan = 0u;
			outSnapshot->remainingLp = 0u;
			outSnapshot->promotionCounter = 0u;
			outSnapshot->promotionCounterLimit = 0u;
			outSnapshot->demotionCounter = 0u;
			outSnapshot->demotionCounterLimit = 0u;
			outSnapshot->progress = 0.0f;
		}
		MaybeLogRankedRowDump(rowIndex, rowObject, *outSnapshot);
		const uint32_t visibleRank = InternalRankToVisibleRank(outSnapshot->currentRank, outSnapshot->isUnranked);
		outSnapshot->currentRank = visibleRank;
		outSnapshot->previousRank = visibleRank > 1u ? (visibleRank - 1u) : 0u;
		outSnapshot->nextRank = visibleRank > 0u ? (visibleRank + 1u) : 1u;
		if (IsRankedOverlayDiagnosticsEnabled() && (visibleRank >= 38u || rowIndex == 7u))
		{
			static std::array<uint64_t, 64> s_lastCoreLogSignature{};
			static std::array<uint8_t, 64> s_hasCoreLogSignature{};
			uint64_t signature = static_cast<uint64_t>(outSnapshot->rawPackedField00);
			signature ^= static_cast<uint64_t>(outSnapshot->rawField04) << 32;
			signature ^= static_cast<uint64_t>(outSnapshot->currentLp) << 1;
			signature ^= static_cast<uint64_t>(outSnapshot->nextThreshold) << 17;
			signature ^= static_cast<uint64_t>(outSnapshot->rawField0C) << 3;
			signature ^= static_cast<uint64_t>(outSnapshot->rawField10) << 19;
			signature ^= static_cast<uint64_t>(outSnapshot->metadataNextRank) << 35;
			if (!s_hasCoreLogSignature[rowIndex] || s_lastCoreLogSignature[rowIndex] != signature)
			{
				s_hasCoreLogSignature[rowIndex] = 1;
				s_lastCoreLogSignature[rowIndex] = signature;
				LogRankedSnapshotCore("FillRowHighOrArakune", *outSnapshot);
			}
		}
		return true;
	}

		RankedProgressDisplayState MakeDisplayStateFromSnapshot(const RankedProgressOverlaySnapshot& snapshot)
		{
			RankedProgressDisplayState state{};
			state.valid = snapshot.active;
			state.isUnranked = snapshot.isUnranked;
			state.thresholdKnown = false;
			state.characterId = snapshot.rowIndex;
			state.visibleRank = snapshot.currentRank;
			state.currentLp = snapshot.currentLp;
			state.lowerThreshold = snapshot.lowerThreshold;
			state.nextThreshold = 0u;
			state.promotionCounter = snapshot.promotionCounter;
			state.promotionCounterLimit = snapshot.promotionCounterLimit;
			state.demotionCounter = snapshot.demotionCounter;
			state.demotionCounterLimit = snapshot.demotionCounterLimit;
			state.rawPackedField00 = snapshot.rawPackedField00;
			state.packedSubscore = snapshot.packedSubscore;
			state.rawLowerThreshold = snapshot.rawLowerThreshold;
			state.rawUpperThreshold = snapshot.rawUpperThreshold;
			state.cumulativeBase = snapshot.cumulativeBase;
			state.rankSpan = snapshot.rankSpan;
			state.rawField04 = snapshot.rawField04;
			state.rawField0C = snapshot.rawField0C;
			state.rawField10 = snapshot.rawField10;
			state.rawField20 = snapshot.rawField20;
			state.metadataNextRank = snapshot.metadataNextRank;
			state.progress = snapshot.progress;
			const uint32_t internalRank = VisibleRankToInternalRank(snapshot.currentRank);
			ApplyRankedLpBoundsToDisplayState(internalRank, &state);
			state.lpFromUpload = true;
			return state;
		}

	void RememberRankedDisplayState(const RankedProgressDisplayState& state)
	{
		if (!state.valid || state.characterId == kInvalidRankedCharacterId || state.characterId >= g_lastKnownRankDisplayByCharacter.size())
		{
			return;
		}

		g_lastKnownRankDisplayByCharacter[state.characterId] = state;
		g_hasLastKnownRankDisplayByCharacter[state.characterId] = 1;
	}

	bool TryGetCachedRankedDisplayState(uint32_t characterId, RankedProgressDisplayState* outState)
	{
		if (!outState || characterId >= g_lastKnownRankDisplayByCharacter.size() || !g_hasLastKnownRankDisplayByCharacter[characterId])
		{
			return false;
		}

		*outState = g_lastKnownRankDisplayByCharacter[characterId];
		return true;
	}

	bool TryBuildDisplayStateForCharacter(uint32_t characterId, const RankedUploadOverlayState* uploadState, RankedProgressDisplayState* outState)
	{
		if (!outState || characterId >= 0x40)
		{
			return false;
		}

		RankedProgressOverlaySnapshot snapshot;
		if (FillRankedProgressSnapshotForRow(characterId, characterId, characterId, -1, -1, &snapshot))
		{
			*outState = MakeDisplayStateFromSnapshot(snapshot);
			if (uploadState)
			{
				ApplyUploadedLpToDisplayState(*uploadState, outState);
			}
			return true;
		}

		if (TryGetCachedRankedDisplayState(characterId, outState))
		{
			if (uploadState)
			{
				ApplyUploadedLpToDisplayState(*uploadState, outState);
			}
			return true;
		}

		if (uploadState)
		{
			outState->valid = true;
			outState->isUnranked = uploadState->visibleRank == 0u;
			outState->thresholdKnown = false;
			outState->lpFromUpload = true;
			outState->characterId = characterId;
			outState->visibleRank = uploadState->visibleRank;
			outState->rawPackedField00 = (uploadState->internalRank & 0xFFFFu) | ((uploadState->subscore & 0xFFFFu) << 16);
			outState->packedSubscore = uploadState->subscore;
			ApplyRankedLpBoundsToDisplayState(uploadState->internalRank, outState);
			return true;
		}

		return false;
	}

	bool TryPublishRankedProgressSnapshotForCharacter(uint32_t characterId, int networkState, int networkState1)
	{
		RankedProgressOverlaySnapshot snapshot;
		if (!FillRankedProgressSnapshotForRow(characterId, characterId, characterId, networkState, networkState1, &snapshot))
		{
			return false;
		}

		PublishRankedProgressOverlaySnapshot(snapshot);
		return true;
	}

	void StartRankedProgressAnimation(const RankedProgressDisplayState& source, const RankedProgressDisplayState& target, int32_t delta, uint64_t uploadSerial)
	{
		if (!source.valid || !target.valid || source.characterId == kInvalidRankedCharacterId || source.characterId != target.characterId)
		{
			return;
		}

		g_rankedProgressAnimation.active = true;
		g_rankedProgressAnimation.uploadSerial = uploadSerial;
		g_rankedProgressAnimation.delta = delta;
		g_rankedProgressAnimation.source = source;
		g_rankedProgressAnimation.target = target;
		g_rankedProgressAnimation.startTime = ImGui::GetTime();
		g_rankedDeltaToast.active = delta != 0;
		g_rankedDeltaToast.uploadSerial = uploadSerial;
		g_rankedDeltaToast.characterId = target.characterId;
		g_rankedDeltaToast.delta = delta;
		g_rankedDeltaToast.startTime = g_rankedProgressAnimation.startTime;
		const int32_t promotionDelta = static_cast<int32_t>(target.promotionCounter) - static_cast<int32_t>(source.promotionCounter);
		const int32_t demotionDelta = static_cast<int32_t>(target.demotionCounter) - static_cast<int32_t>(source.demotionCounter);
		g_rankedPromotionToast.active = promotionDelta != 0;
		g_rankedPromotionToast.uploadSerial = uploadSerial;
		g_rankedPromotionToast.characterId = target.characterId;
		g_rankedPromotionToast.delta = promotionDelta;
		g_rankedPromotionToast.startTime = g_rankedProgressAnimation.startTime;
		g_rankedDemotionToast.active = demotionDelta != 0;
		g_rankedDemotionToast.uploadSerial = uploadSerial;
		g_rankedDemotionToast.characterId = target.characterId;
		g_rankedDemotionToast.delta = demotionDelta;
		g_rankedDemotionToast.startTime = g_rankedProgressAnimation.startTime;
		if (IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayAnim] start char=%u fromRank=%u fromLp=%u fromNext=%u fromPromo=%u/%u fromDemo=%u/%u toRank=%u toLp=%u toNext=%u toPromo=%u/%u toDemo=%u/%u delta=%+d promoDelta=%+d demoDelta=%+d uploadSerial=%llu\n",
				static_cast<unsigned int>(target.characterId),
				static_cast<unsigned int>(source.visibleRank),
				static_cast<unsigned int>(source.currentLp),
				static_cast<unsigned int>(source.nextThreshold),
				static_cast<unsigned int>(source.promotionCounter),
				static_cast<unsigned int>(source.promotionCounterLimit),
				static_cast<unsigned int>(source.demotionCounter),
				static_cast<unsigned int>(source.demotionCounterLimit),
				static_cast<unsigned int>(target.visibleRank),
				static_cast<unsigned int>(target.currentLp),
				static_cast<unsigned int>(target.nextThreshold),
				static_cast<unsigned int>(target.promotionCounter),
				static_cast<unsigned int>(target.promotionCounterLimit),
				static_cast<unsigned int>(target.demotionCounter),
				static_cast<unsigned int>(target.demotionCounterLimit),
				delta,
				promotionDelta,
				demotionDelta,
				static_cast<unsigned long long>(uploadSerial));
		}
	}

	float ComputeToastAlpha(RankedDeltaToastState* toast, const RankedProgressDisplayState& displayState, int32_t* outDelta)
	{
		if (outDelta)
		{
			*outDelta = 0;
		}

		if (!toast || !toast->active || toast->characterId == kInvalidRankedCharacterId)
		{
			return 0.0f;
		}

		if (displayState.characterId != toast->characterId)
		{
			return 0.0f;
		}

		const double elapsed = ImGui::GetTime() - toast->startTime;
		if (elapsed < 0.0)
		{
			return 0.0f;
		}

		const double fadeInDuration = std::max<double>(g_rankedOverlayTuning.deltaFadeInDuration, 0.0001);
		const double fadeOutStart = std::max<double>(g_rankedOverlayTuning.deltaFadeOutStart, 0.0);
		const double fadeOutDuration = std::max<double>(g_rankedOverlayTuning.deltaFadeOutDuration, 0.0001);

		float alpha = 1.0f;
		if (elapsed < fadeInDuration)
		{
			alpha = static_cast<float>(elapsed / fadeInDuration);
		}
		else if (elapsed >= fadeOutStart)
		{
			const double fadeOutElapsed = elapsed - fadeOutStart;
			if (fadeOutElapsed >= fadeOutDuration)
			{
				toast->active = false;
				return 0.0f;
			}
			alpha = 1.0f - static_cast<float>(fadeOutElapsed / fadeOutDuration);
		}

		if (alpha < 0.0f)
		{
			alpha = 0.0f;
		}
		else if (alpha > 1.0f)
		{
			alpha = 1.0f;
		}

		if (outDelta)
		{
			*outDelta = toast->delta;
		}
		return alpha;
	}

	float ComputeDeltaToastAlpha(const RankedProgressDisplayState& displayState, int32_t* outDelta)
	{
		return ComputeToastAlpha(&g_rankedDeltaToast, displayState, outDelta);
	}

	void BeginObservedRankedUploadWindow(uint32_t attemptedCharacterId, int32_t uploadedScore)
	{
		g_rankedUploadObservation = {};
		g_rankedUploadObservation.pending = true;
		g_rankedUploadObservation.serial = ++g_rankedUploadCompletionSerial;
		g_rankedUploadObservation.startedAtMs = GetTickCount64();
		g_rankedUploadObservation.attemptedCharacterId = attemptedCharacterId;
		g_rankedUploadObservation.uploadedScore = uploadedScore;
		bool capturedAny = TryCaptureAllRankedDisplayStates(
			&g_rankedUploadObservation.baselineStates,
			&g_rankedUploadObservation.hasBaseline);
		uint32_t cachedBaselineCount = 0;
		for (uint32_t characterId = 0; characterId < g_lastKnownRankDisplayByCharacter.size(); ++characterId)
		{
			RankedProgressDisplayState cachedState{};
			if (TryGetCachedRankedDisplayState(characterId, &cachedState) && cachedState.valid)
			{
				g_rankedUploadObservation.baselineStates[characterId] = cachedState;
				g_rankedUploadObservation.hasBaseline[characterId] = 1;
				++cachedBaselineCount;
			}
		}
		if (IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayObserve] begin serial=%llu attemptedChar=%u uploadedScore=%d capturedAny=%d\n",
				static_cast<unsigned long long>(g_rankedUploadObservation.serial),
				static_cast<unsigned int>(attemptedCharacterId),
				uploadedScore,
				capturedAny ? 1 : 0);
		}
		if (IsRankedOverlayDiagnosticsEnabled())
		{
			const uint32_t uploadedInternalRank = (static_cast<uint32_t>(uploadedScore) >> 16) & 0xFFFFu;
			const uint32_t uploadedSubscore = static_cast<uint32_t>(uploadedScore) & 0xFFFFu;
			LOG(1, "[RANK][OverlayObserve] upload-split serial=%llu attemptedChar=%u uploadedScore=0x%08X uploadedInternal=%u uploadedVisible=%u uploadedSub=%u\n",
				static_cast<unsigned long long>(g_rankedUploadObservation.serial),
				static_cast<unsigned int>(attemptedCharacterId),
				static_cast<unsigned int>(static_cast<uint32_t>(uploadedScore)),
				static_cast<unsigned int>(uploadedInternalRank),
				static_cast<unsigned int>(InternalRankToVisibleRank(uploadedInternalRank, false)),
				static_cast<unsigned int>(uploadedSubscore));
		}
		if (attemptedCharacterId < g_rankedUploadObservation.baselineStates.size() &&
			g_rankedUploadObservation.hasBaseline[attemptedCharacterId])
		{
			LogRankedDisplayStateCore("UploadBeginAttemptedBaseline", g_rankedUploadObservation.baselineStates[attemptedCharacterId]);
		}
		for (uint32_t characterId = 0; characterId < g_rankedUploadObservation.baselineStates.size(); ++characterId)
		{
			if (!g_rankedUploadObservation.hasBaseline[characterId])
			{
				continue;
			}

			const RankedProgressDisplayState& state = g_rankedUploadObservation.baselineStates[characterId];
			if (state.visibleRank >= 38u)
			{
				LogRankedDisplayStateCore("UploadBeginHighRankBaseline", state);
			}
		}
		if (cachedBaselineCount > 0 && IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayObserve] cached-baseline serial=%llu count=%u attemptedChar=%u\n",
				static_cast<unsigned long long>(g_rankedUploadObservation.serial),
				static_cast<unsigned int>(cachedBaselineCount),
				static_cast<unsigned int>(attemptedCharacterId));
		}
	}

	void TryStartObservedRankedUploadAnimation()
	{
		if (!g_rankedUploadObservation.pending)
		{
			return;
		}

		const ULONGLONG nowMs = GetTickCount64();
		if (g_rankedUploadObservation.lastScanAtMs != 0 &&
			nowMs < g_rankedUploadObservation.lastScanAtMs + 100ull)
		{
			return;
		}
		g_rankedUploadObservation.lastScanAtMs = nowMs;
		if (nowMs > g_rankedUploadObservation.startedAtMs + 15000ull)
		{
			if (IsRankedOverlayDiagnosticsEnabled())
			{
				LOG(1, "[RANK][OverlayObserve] timeout serial=%llu attemptedChar=%u uploadedScore=%d\n",
					static_cast<unsigned long long>(g_rankedUploadObservation.serial),
					static_cast<unsigned int>(g_rankedUploadObservation.attemptedCharacterId),
					g_rankedUploadObservation.uploadedScore);
			}
			g_rankedUploadObservation.pending = false;
			return;
		}

		std::array<RankedProgressDisplayState, 64> currentStates{};
		std::array<uint8_t, 64> hasCurrentState{};
		if (!TryCaptureAllRankedDisplayStates(&currentStates, &hasCurrentState))
		{
			return;
		}

		uint32_t backingChangeCount = 0;
		for (uint32_t characterId = 0; characterId < 64u; ++characterId)
		{
			if (!g_rankedUploadObservation.hasBaseline[characterId] || !hasCurrentState[characterId])
			{
				continue;
			}

			const RankedProgressDisplayState& before = g_rankedUploadObservation.baselineStates[characterId];
			const RankedProgressDisplayState& after = currentStates[characterId];
			if (!before.valid || !after.valid)
			{
				continue;
			}

			const bool displayChanged = DidRankedDisplayStateChange(before, after);
			const bool backingChanged = DidRankedBackingStateChange(before, after);
			if (!backingChanged)
			{
				continue;
			}

			++backingChangeCount;
			if (IsRankedOverlayDiagnosticsEnabled())
			{
				LOG(1, "[RANK][OverlayObserve] backing-change serial=%llu char=%u displayChanged=%d rank=%u->%u lp=%u->%u next=%u->%u rawSub=%u->%u rawBounds=%u..%u->%u..%u cumBase=%u->%u rankSpan=%u->%u promotion=%u/%u->%u/%u demotion=%u/%u->%u/%u packed00=0x%08X->0x%08X raw04=0x%08X->0x%08X raw0C=0x%08X->0x%08X raw10=0x%08X->0x%08X raw20=0x%08X->0x%08X nextMeta=%u->%u\n",
					static_cast<unsigned long long>(g_rankedUploadObservation.serial),
					static_cast<unsigned int>(characterId),
					displayChanged ? 1 : 0,
					static_cast<unsigned int>(before.visibleRank),
					static_cast<unsigned int>(after.visibleRank),
					static_cast<unsigned int>(before.currentLp),
					static_cast<unsigned int>(after.currentLp),
					static_cast<unsigned int>(before.nextThreshold),
					static_cast<unsigned int>(after.nextThreshold),
					static_cast<unsigned int>(before.packedSubscore),
					static_cast<unsigned int>(after.packedSubscore),
					static_cast<unsigned int>(before.rawLowerThreshold),
					static_cast<unsigned int>(before.rawUpperThreshold),
					static_cast<unsigned int>(after.rawLowerThreshold),
					static_cast<unsigned int>(after.rawUpperThreshold),
					static_cast<unsigned int>(before.cumulativeBase),
					static_cast<unsigned int>(after.cumulativeBase),
					static_cast<unsigned int>(before.rankSpan),
					static_cast<unsigned int>(after.rankSpan),
					static_cast<unsigned int>(before.promotionCounter),
					static_cast<unsigned int>(before.promotionCounterLimit),
					static_cast<unsigned int>(after.promotionCounter),
					static_cast<unsigned int>(after.promotionCounterLimit),
					static_cast<unsigned int>(before.demotionCounter),
					static_cast<unsigned int>(before.demotionCounterLimit),
					static_cast<unsigned int>(after.demotionCounter),
					static_cast<unsigned int>(after.demotionCounterLimit),
					static_cast<unsigned int>(before.rawPackedField00),
					static_cast<unsigned int>(after.rawPackedField00),
					static_cast<unsigned int>(before.rawField04),
					static_cast<unsigned int>(after.rawField04),
					static_cast<unsigned int>(before.rawField0C),
					static_cast<unsigned int>(after.rawField0C),
					static_cast<unsigned int>(before.rawField10),
					static_cast<unsigned int>(after.rawField10),
					static_cast<unsigned int>(before.rawField20),
					static_cast<unsigned int>(after.rawField20),
					static_cast<unsigned int>(before.metadataNextRank),
					static_cast<unsigned int>(after.metadataNextRank));
			}
			LogRankedDisplayStateCore("BackingChangeBefore", before);
			LogRankedDisplayStateCore("BackingChangeAfter", after);
		}
		if (backingChangeCount > 0)
		{
			if (g_rankedUploadObservation.firstBackingChangeAtMs == 0)
			{
				g_rankedUploadObservation.firstBackingChangeAtMs = nowMs;
			}
			if (IsRankedOverlayDiagnosticsEnabled())
			{
				LOG(1, "[RANK][OverlayObserve] backing-change-summary serial=%llu count=%u attemptedChar=%u uploadedScore=%d\n",
					static_cast<unsigned long long>(g_rankedUploadObservation.serial),
					static_cast<unsigned int>(backingChangeCount),
					static_cast<unsigned int>(g_rankedUploadObservation.attemptedCharacterId),
					g_rankedUploadObservation.uploadedScore);
			}
			if (nowMs < g_rankedUploadObservation.firstBackingChangeAtMs + 250ull)
			{
				return;
			}
		}

		uint32_t selectedCharacterId = kInvalidRankedCharacterId;
		int32_t selectedDelta = 0;
		uint32_t selectedPriority = 0;
		for (uint32_t characterId = 0; characterId < 64u; ++characterId)
		{
			if (!g_rankedUploadObservation.hasBaseline[characterId] || !hasCurrentState[characterId])
			{
				continue;
			}

			const RankedProgressDisplayState& before = g_rankedUploadObservation.baselineStates[characterId];
			const RankedProgressDisplayState& after = currentStates[characterId];
			if (!before.valid || !after.valid || !DidRankedDisplayStateChange(before, after))
			{
				continue;
			}

			const int32_t delta = static_cast<int32_t>(after.currentLp) - static_cast<int32_t>(before.currentLp);
			uint32_t priority = 1u;
			if (characterId == g_rankedUploadObservation.attemptedCharacterId)
			{
				priority += 8u;
			}
			if (after.visibleRank == static_cast<uint32_t>((static_cast<uint32_t>(g_rankedUploadObservation.uploadedScore) >> 16) & 0xFFFFu) + 1u)
			{
				priority += 4u;
			}
			priority += static_cast<uint32_t>(std::min<int32_t>(std::abs(delta), 1000));

			if (selectedCharacterId == kInvalidRankedCharacterId || priority > selectedPriority)
			{
				selectedCharacterId = characterId;
				selectedDelta = delta;
				selectedPriority = priority;
			}
		}

		if (selectedCharacterId == kInvalidRankedCharacterId)
		{
			return;
		}

		const RankedProgressDisplayState& sourceState = g_rankedUploadObservation.baselineStates[selectedCharacterId];
		const RankedProgressDisplayState& targetState = currentStates[selectedCharacterId];
		LogRankedDisplayStateCore("AnimateSource", sourceState);
		LogRankedDisplayStateCore("AnimateTarget", targetState);
		StartRankedProgressAnimation(sourceState, targetState, selectedDelta, g_rankedUploadObservation.serial);
		RememberRankedDisplayState(targetState);
		g_rankedOverlayVisibility.uploadCardVisible = true;
		g_rankedOverlayVisibility.uploadSerial = g_rankedUploadObservation.serial;
		g_rankedOverlayVisibility.uploadFadeInStart = ImGui::GetTime();
		g_rankedOverlayVisibility.uploadFadeOutStart = 0.0;
		g_lastRankedOverlayCharacterId = targetState.characterId;
		if (IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayObserve] animate serial=%llu char=%u fromLp=%u toLp=%u fromRank=%u toRank=%u delta=%+d\n",
				static_cast<unsigned long long>(g_rankedUploadObservation.serial),
				static_cast<unsigned int>(targetState.characterId),
				static_cast<unsigned int>(sourceState.currentLp),
				static_cast<unsigned int>(targetState.currentLp),
				static_cast<unsigned int>(sourceState.visibleRank),
				static_cast<unsigned int>(targetState.visibleRank),
				selectedDelta);
		}
		g_rankedUploadObservation.pending = false;
	}

	float LerpFloat(float a, float b, float t)
	{
		return a + (b - a) * t;
	}

	uint32_t LerpUint(uint32_t a, uint32_t b, float t)
	{
		if (t <= 0.0f)
		{
			return a;
		}
		if (t >= 1.0f)
		{
			return b;
		}

		const float value = LerpFloat(static_cast<float>(a), static_cast<float>(b), t);
		return static_cast<uint32_t>(std::floor(value + 0.5f));
	}

	void BuildAnimatedDisplayState(const RankedProgressDisplayState& fallbackState, RankedProgressDisplayState* outState, int32_t* outDelta, float* outDeltaAlpha, uint32_t* outPhase)
	{
		if (!outState)
		{
			return;
		}

		*outState = fallbackState;
		if (outDelta)
		{
			*outDelta = 0;
		}
		if (outDeltaAlpha)
		{
			*outDeltaAlpha = 0.0f;
		}
		if (outPhase)
		{
			*outPhase = 0u;
		}

		g_rankedProgressAnimationSnapshot = {};
		g_rankedProgressAnimationSnapshot.characterId = fallbackState.characterId;
		g_rankedProgressAnimationSnapshot.displayedRank = fallbackState.visibleRank;
		g_rankedProgressAnimationSnapshot.displayedLp = fallbackState.currentLp;
		g_rankedProgressAnimationSnapshot.displayedThreshold = fallbackState.nextThreshold;
		g_rankedProgressAnimationSnapshot.displayedProgress = fallbackState.progress;

		if (!g_rankedProgressAnimation.active || !g_rankedProgressAnimation.target.valid || fallbackState.characterId != g_rankedProgressAnimation.target.characterId)
		{
			const float deltaAlpha = ComputeDeltaToastAlpha(fallbackState, outDelta);
			if (outDeltaAlpha)
			{
				*outDeltaAlpha = deltaAlpha;
			}
			g_rankedProgressAnimationSnapshot.displayedDelta = outDelta ? *outDelta : 0;
			g_rankedProgressAnimationSnapshot.deltaAlpha = deltaAlpha;
			return;
		}

		const double elapsed = ImGui::GetTime() - g_rankedProgressAnimation.startTime;
		const bool rankChanged = g_rankedProgressAnimation.source.visibleRank != g_rankedProgressAnimation.target.visibleRank;
		const double totalDuration = rankChanged
			? static_cast<double>(g_rankedOverlayTuning.rankPhaseDuration + g_rankedOverlayTuning.rankSettleDuration)
			: static_cast<double>(g_rankedOverlayTuning.gainDuration);
		if (elapsed >= totalDuration)
		{
			*outState = g_rankedProgressAnimation.target;
			g_rankedProgressAnimation.active = false;
			if (IsRankedOverlayDiagnosticsEnabled())
			{
				LOG(1, "[RANK][OverlayAnim] complete char=%u rank=%u lp=%u next=%u uploadSerial=%llu\n",
					static_cast<unsigned int>(outState->characterId),
					static_cast<unsigned int>(outState->visibleRank),
					static_cast<unsigned int>(outState->currentLp),
					static_cast<unsigned int>(outState->nextThreshold),
					static_cast<unsigned long long>(g_rankedProgressAnimation.uploadSerial));
			}
		}
		else if (!rankChanged)
		{
			const float t = static_cast<float>(elapsed / totalDuration);
			outState->valid = true;
			outState->isUnranked = g_rankedProgressAnimation.target.isUnranked;
			outState->thresholdKnown = g_rankedProgressAnimation.target.thresholdKnown;
			outState->characterId = g_rankedProgressAnimation.target.characterId;
			outState->visibleRank = g_rankedProgressAnimation.target.visibleRank;
			outState->currentLp = LerpUint(g_rankedProgressAnimation.source.currentLp, g_rankedProgressAnimation.target.currentLp, t);
			outState->lowerThreshold = g_rankedProgressAnimation.target.lowerThreshold;
			outState->nextThreshold = std::max<uint32_t>(g_rankedProgressAnimation.target.nextThreshold, 1u);
			outState->promotionCounter = g_rankedProgressAnimation.target.promotionCounter;
			outState->promotionCounterLimit = g_rankedProgressAnimation.target.promotionCounterLimit;
			outState->demotionCounter = g_rankedProgressAnimation.target.demotionCounter;
			outState->demotionCounterLimit = g_rankedProgressAnimation.target.demotionCounterLimit;
			outState->progress = LerpFloat(g_rankedProgressAnimation.source.progress, g_rankedProgressAnimation.target.progress, t);
		}
		else
		{
			const bool rankUp = g_rankedProgressAnimation.target.visibleRank > g_rankedProgressAnimation.source.visibleRank;
			if (elapsed < g_rankedOverlayTuning.rankPhaseDuration)
			{
				const float t = static_cast<float>(elapsed / static_cast<double>(g_rankedOverlayTuning.rankPhaseDuration));
				outState->valid = true;
				outState->isUnranked = g_rankedProgressAnimation.source.isUnranked;
				outState->thresholdKnown = g_rankedProgressAnimation.source.thresholdKnown;
				outState->characterId = g_rankedProgressAnimation.source.characterId;
				outState->visibleRank = g_rankedProgressAnimation.source.visibleRank;
				outState->currentLp = LerpUint(g_rankedProgressAnimation.source.currentLp,
					rankUp ? g_rankedProgressAnimation.source.nextThreshold : g_rankedProgressAnimation.source.lowerThreshold, t);
				outState->lowerThreshold = g_rankedProgressAnimation.source.lowerThreshold;
				outState->nextThreshold = std::max<uint32_t>(g_rankedProgressAnimation.source.nextThreshold, 1u);
				outState->promotionCounter = g_rankedProgressAnimation.source.promotionCounter;
				outState->promotionCounterLimit = g_rankedProgressAnimation.source.promotionCounterLimit;
				outState->demotionCounter = g_rankedProgressAnimation.source.demotionCounter;
				outState->demotionCounterLimit = g_rankedProgressAnimation.source.demotionCounterLimit;
				outState->progress = LerpFloat(g_rankedProgressAnimation.source.progress, rankUp ? 1.0f : 0.0f, t);
				if (outPhase)
				{
					*outPhase = 1u;
				}
			}
			else
			{
				const double phaseElapsed = elapsed - static_cast<double>(g_rankedOverlayTuning.rankPhaseDuration);
				const float t = static_cast<float>(phaseElapsed / static_cast<double>(g_rankedOverlayTuning.rankSettleDuration));
				outState->valid = true;
				outState->isUnranked = g_rankedProgressAnimation.target.isUnranked;
				outState->thresholdKnown = g_rankedProgressAnimation.target.thresholdKnown;
				outState->characterId = g_rankedProgressAnimation.target.characterId;
				outState->visibleRank = g_rankedProgressAnimation.target.visibleRank;
				outState->currentLp = LerpUint(rankUp ? g_rankedProgressAnimation.target.lowerThreshold : g_rankedProgressAnimation.target.nextThreshold,
					g_rankedProgressAnimation.target.currentLp, t);
				outState->lowerThreshold = g_rankedProgressAnimation.target.lowerThreshold;
				outState->nextThreshold = std::max<uint32_t>(g_rankedProgressAnimation.target.nextThreshold, 1u);
				outState->promotionCounter = g_rankedProgressAnimation.target.promotionCounter;
				outState->promotionCounterLimit = g_rankedProgressAnimation.target.promotionCounterLimit;
				outState->demotionCounter = g_rankedProgressAnimation.target.demotionCounter;
				outState->demotionCounterLimit = g_rankedProgressAnimation.target.demotionCounterLimit;
				outState->progress = LerpFloat(rankUp ? 0.0f : 1.0f, g_rankedProgressAnimation.target.progress, t);
				if (outPhase)
				{
					*outPhase = 2u;
				}
			}
		}

		if (outState->progress < 0.0f)
		{
			outState->progress = 0.0f;
		}
		else if (outState->progress > 1.0f)
		{
			outState->progress = 1.0f;
		}

		g_rankedProgressAnimationSnapshot.active = g_rankedProgressAnimation.active;
		g_rankedProgressAnimationSnapshot.characterId = outState->characterId;
		g_rankedProgressAnimationSnapshot.displayedRank = outState->visibleRank;
		g_rankedProgressAnimationSnapshot.displayedLp = outState->currentLp;
		g_rankedProgressAnimationSnapshot.displayedThreshold = outState->nextThreshold;
		g_rankedProgressAnimationSnapshot.displayedProgress = outState->progress;
		g_rankedProgressAnimationSnapshot.displayedDelta = 0;
		g_rankedProgressAnimationSnapshot.deltaAlpha = 0.0f;
		g_rankedProgressAnimationSnapshot.phase = outPhase ? *outPhase : 0u;

		const float deltaAlpha = ComputeDeltaToastAlpha(*outState, outDelta);
		if (outDeltaAlpha)
		{
			*outDeltaAlpha = deltaAlpha;
		}
		g_rankedProgressAnimationSnapshot.displayedDelta = outDelta ? *outDelta : 0;
		g_rankedProgressAnimationSnapshot.deltaAlpha = deltaAlpha;
	}

	void HandleRankedUploadAnimationEvent(const RankedUploadOverlayState& uploadState)
	{
		static uint64_t s_lastUploadSerial = 0;
		if (!uploadState.hasLastUploadResult || uploadState.completionSerial == 0 || uploadState.completionSerial == s_lastUploadSerial)
		{
			return;
		}

		s_lastUploadSerial = uploadState.completionSerial;
		if (!uploadState.lastUploadSucceeded || !uploadState.lastUploadScoreChanged || uploadState.characterId == kInvalidRankedCharacterId)
		{
			return;
		}

		RankedProgressDisplayState sourceState;
		if (!TryGetCachedRankedDisplayState(uploadState.characterId, &sourceState))
		{
			return;
		}

		RankedProgressDisplayState targetState;
		if (!TryBuildDisplayStateForCharacter(uploadState.characterId, &uploadState, &targetState))
		{
			return;
		}

		if (!targetState.valid)
		{
			return;
		}

		if (targetState.nextThreshold == 0u)
		{
			return;
		}

		const int32_t lpDelta = static_cast<int32_t>(targetState.currentLp) - static_cast<int32_t>(sourceState.currentLp);
		LogRankedDisplayStateCore("UploadCallbackSource", sourceState);
		LogRankedDisplayStateCore("UploadCallbackTarget", targetState);
		StartRankedProgressAnimation(sourceState, targetState, lpDelta, uploadState.completionSerial);
		RememberRankedDisplayState(targetState);
		g_rankedOverlayVisibility.uploadCardVisible = true;
		g_rankedOverlayVisibility.uploadSerial = uploadState.completionSerial;
		g_rankedOverlayVisibility.uploadFadeInStart = ImGui::GetTime();
		g_rankedOverlayVisibility.uploadFadeOutStart = 0.0;
		g_lastRankedOverlayCharacterId = targetState.characterId;
	}

	float GetUploadOverlayAlpha()
	{
		if (!g_rankedOverlayVisibility.uploadCardVisible)
		{
			return 0.0f;
		}

		const double now = ImGui::GetTime();
		if (g_rankedProgressAnimation.active)
		{
			const float fadeInT = static_cast<float>((now - g_rankedOverlayVisibility.uploadFadeInStart) / g_rankedOverlayTuning.uploadFadeDuration);
			if (fadeInT <= 0.0f)
			{
				return 0.0f;
			}
			return fadeInT < 1.0f ? fadeInT : 1.0f;
		}

		if (g_rankedOverlayVisibility.uploadFadeOutStart <= 0.0)
		{
			g_rankedOverlayVisibility.uploadFadeOutStart = now + g_rankedOverlayTuning.uploadHoldDuration;
			return 1.0f;
		}

		if (now <= g_rankedOverlayVisibility.uploadFadeOutStart)
		{
			return 1.0f;
		}

		const float fadeOutT = static_cast<float>((now - g_rankedOverlayVisibility.uploadFadeOutStart) / g_rankedOverlayTuning.uploadFadeDuration);
		if (fadeOutT >= 1.0f)
		{
			g_rankedOverlayVisibility.uploadCardVisible = false;
			g_rankedOverlayVisibility.uploadFadeOutStart = 0.0;
			return 0.0f;
		}

		return 1.0f - (fadeOutT > 0.0f ? fadeOutT : 0.0f);
	}

	void DrawBoldText(ImDrawList* drawList, const ImVec2& pos, ImU32 color, const char* text)
	{
		if (!drawList || !text)
		{
			return;
		}

		drawList->AddText(pos, color, text);
		drawList->AddText(ImVec2(pos.x + 0.85f, pos.y), color, text);
	}

	float CenteredTextOffsetX(float width, const char* text)
	{
		const float textWidth = ImGui::CalcTextSize(text ? text : "").x;
		return textWidth < width ? (width - textWidth) * 0.5f : 0.0f;
	}

	void DrawCenteredBoldText(ImDrawList* drawList, const char* text, ImU32 color, float width)
	{
		const float offsetX = CenteredTextOffsetX(width, text);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		DrawBoldText(drawList, ImVec2(pos.x + offsetX, pos.y), color, text);
		ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
	}

	std::vector<std::string> WrapTextToWidth(const char* text, float wrapWidth)
	{
		std::vector<std::string> lines;
		if (!text || text[0] == '\0')
		{
			return lines;
		}

		const char* const textEnd = text + std::strlen(text);
		const char* wordStart = text;
		std::string line;
		while (wordStart < textEnd)
		{
			while (wordStart < textEnd && (*wordStart == ' ' || *wordStart == '\n' || *wordStart == '\r' || *wordStart == '\t'))
			{
				++wordStart;
			}
			if (wordStart >= textEnd)
			{
				break;
			}

			const char* wordEnd = wordStart;
			while (wordEnd < textEnd && *wordEnd != ' ' && *wordEnd != '\n' && *wordEnd != '\r' && *wordEnd != '\t')
			{
				++wordEnd;
			}

			const std::string word(wordStart, wordEnd);
			const std::string candidate = line.empty() ? word : line + " " + word;
			if (!line.empty() && ImGui::CalcTextSize(candidate.c_str()).x > wrapWidth)
			{
				lines.push_back(line);
				line = word;
			}
			else
			{
				line = candidate;
			}
			wordStart = wordEnd;
		}

		if (!line.empty())
		{
			lines.push_back(line);
		}

		return lines;
	}

	float CalcCenteredWrappedTextHeight(const char* text, float wrapWidth)
	{
		const std::vector<std::string> lines = WrapTextToWidth(text, wrapWidth);
		if (lines.empty())
		{
			return 0.0f;
		}
		const float lineHeight = ImGui::GetTextLineHeight();
		return lineHeight * static_cast<float>(lines.size()) +
			ImGui::GetStyle().ItemSpacing.y * static_cast<float>(lines.size() - 1u);
	}

	void DrawCenteredWrappedText(const char* text, float wrapWidth)
	{
		const std::vector<std::string> lines = WrapTextToWidth(text, wrapWidth);
		for (const std::string& line : lines)
		{
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + CenteredTextOffsetX(wrapWidth, line.c_str()));
			ImGui::TextUnformatted(line.c_str());
		}
	}

	bool CaptureRankedProgressSnapshotInternal(RankedProgressOverlaySnapshot* outSnapshot)
	{
		if (!outSnapshot)
		{
			return false;
		}

		*outSnapshot = {};
		outSnapshot->rowIndex = 0xFFFFFFFFu;
		outSnapshot->selectorValue = 0xFFFFFFFFu;
		outSnapshot->cursorValue = 0xFFFFFFFFu;
		outSnapshot->networkState = -1;
		outSnapshot->networkState1 = -1;
		outSnapshot->isUnranked = true;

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

		const int networkState = *reinterpret_cast<const int*>(network + 0x0);
		const int networkState1 = *reinterpret_cast<const int*>(network + 0x4);
		outSnapshot->networkState = networkState;
		outSnapshot->networkState1 = networkState1;
		if (!IsRankedProgressMenuState(networkState, networkState1))
		{
			return false;
		}

		const uint8_t* const charSele = reinterpret_cast<const uint8_t*>(moduleBase + kRankedCharSeleStaticRva);
		if (IsBadReadPtr(charSele, kRankedCharSeleStaticSize))
		{
			return false;
		}

		const uint32_t cursorValue = *reinterpret_cast<const uint32_t*>(charSele + 0x1960);
		if (cursorValue >= 0x40 || IsBadReadPtr(charSele + 0x1760 + cursorValue * 8, sizeof(uint32_t)))
		{
			return false;
		}

		const uint32_t selectorValue = *reinterpret_cast<const uint32_t*>(charSele + 0x1760 + cursorValue * 8);
		return FillRankedProgressSnapshotForRow(selectorValue, selectorValue, cursorValue, networkState, networkState1, outSnapshot);
	}

	void PublishRankedProgressOverlaySnapshot(const RankedProgressOverlaySnapshot& snapshot)
	{
		static bool s_hasLast = false;
		static RankedProgressOverlaySnapshot s_last = {};
		const bool changed = !s_hasLast ||
			s_last.active != snapshot.active ||
			s_last.rowIndex != snapshot.rowIndex ||
			s_last.currentRank != snapshot.currentRank ||
			s_last.currentLp != snapshot.currentLp ||
			s_last.nextThreshold != snapshot.nextThreshold ||
			s_last.promotionCounter != snapshot.promotionCounter ||
			s_last.promotionCounterLimit != snapshot.promotionCounterLimit ||
			s_last.demotionCounter != snapshot.demotionCounter ||
			s_last.demotionCounterLimit != snapshot.demotionCounterLimit ||
			s_last.earnedPoints != snapshot.earnedPoints ||
			s_last.totalPoints != snapshot.totalPoints ||
			s_last.networkState != snapshot.networkState ||
			s_last.networkState1 != snapshot.networkState1;
		g_rankedProgressOverlaySnapshot = snapshot;
		if (changed && IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayProgress] active=%d row=%u selector=%u cursor=%u rank=%u prev=%u next=%u lp=%u nextLp=%u remainingLp=%u promotion=%u/%u demotion=%u/%u wins=%u matches=%u remainingMatches=%u percent=%.4f state=%d/%d unranked=%d metadataNext=%u packed00=0x%08X packedSub=%u f4=0x%08X raw04=0x%08X raw0C=0x%08X raw10=0x%08X raw14=0x%08X raw18=0x%08X raw20=0x%08X rawE0=0x%08X rawE4=0x%08X rawE8=0x%08X rawEC=0x%08X\n",
				snapshot.active ? 1 : 0,
				static_cast<unsigned int>(snapshot.rowIndex),
				static_cast<unsigned int>(snapshot.selectorValue),
				static_cast<unsigned int>(snapshot.cursorValue),
				static_cast<unsigned int>(snapshot.currentRank),
				static_cast<unsigned int>(snapshot.previousRank),
				static_cast<unsigned int>(snapshot.nextRank),
				static_cast<unsigned int>(snapshot.currentLp),
				static_cast<unsigned int>(snapshot.nextThreshold),
				static_cast<unsigned int>(snapshot.remainingLp),
				static_cast<unsigned int>(snapshot.promotionCounter),
				static_cast<unsigned int>(snapshot.promotionCounterLimit),
				static_cast<unsigned int>(snapshot.demotionCounter),
				static_cast<unsigned int>(snapshot.demotionCounterLimit),
				static_cast<unsigned int>(snapshot.earnedPoints),
				static_cast<unsigned int>(snapshot.totalPoints),
				static_cast<unsigned int>(snapshot.remainingPoints),
				snapshot.progress,
				snapshot.networkState,
				snapshot.networkState1,
				snapshot.isUnranked ? 1 : 0,
				static_cast<unsigned int>(snapshot.metadataNextRank),
				static_cast<unsigned int>(snapshot.rawPackedField00),
				static_cast<unsigned int>(snapshot.packedSubscore),
				static_cast<unsigned int>(snapshot.debugFieldF4),
				static_cast<unsigned int>(snapshot.rawField04),
				static_cast<unsigned int>(snapshot.rawField0C),
				static_cast<unsigned int>(snapshot.rawField10),
				static_cast<unsigned int>(snapshot.rawField14),
				static_cast<unsigned int>(snapshot.rawField18),
				static_cast<unsigned int>(snapshot.rawField20),
				static_cast<unsigned int>(snapshot.rawFieldE0),
				static_cast<unsigned int>(snapshot.rawFieldE4),
				static_cast<unsigned int>(snapshot.rawFieldE8),
				static_cast<unsigned int>(snapshot.rawFieldEC));
		}
		s_last = snapshot;
		s_hasLast = true;
	}

	void ClearRankedProgressOverlaySnapshot(const char* reason)
	{
		if (g_rankedProgressOverlaySnapshot.active && IsRankedOverlayDiagnosticsEnabled())
		{
			LOG(1, "[RANK][OverlayProgress] active=0 reason=%s\n", reason ? reason : "(none)");
		}
		g_rankedProgressOverlaySnapshot = {};
		g_rankedProgressOverlaySnapshot.rowIndex = 0xFFFFFFFFu;
		g_rankedProgressOverlaySnapshot.selectorValue = 0xFFFFFFFFu;
		g_rankedProgressOverlaySnapshot.cursorValue = 0xFFFFFFFFu;
		g_rankedProgressOverlaySnapshot.networkState = -1;
		g_rankedProgressOverlaySnapshot.networkState1 = -1;
		g_rankedProgressOverlaySnapshot.isUnranked = true;
	}
}

uint32_t InternalRankToVisibleRank(uint32_t internalRank, bool isUnranked)
{
	if (isUnranked)
	{
		return 0;
	}

	return internalRank + 1u;
}

std::string FormatVisibleRankLabel(uint32_t visibleRank, bool isUnranked)
{
	const char* const specialName = GetRankDisplayName(visibleRank, isUnranked);
	if (specialName)
	{
		return specialName;
	}

	if (visibleRank >= 1u && visibleRank <= 35u)
	{
		char buffer[32] = {};
		std::snprintf(buffer, sizeof(buffer), "LV%u", static_cast<unsigned int>(visibleRank));
		return std::string(buffer);
	}

	char buffer[32] = {};
	std::snprintf(buffer, sizeof(buffer), "SkillRank_%u", static_cast<unsigned int>(visibleRank));
	return std::string(buffer);
}

ImVec4 GetVisibleRankColor(uint32_t visibleRank, bool isUnranked)
{
	if (isUnranked || visibleRank == 0u)
	{
		return g_rankedOverlayTuning.authColor;
	}

	if (visibleRank <= 19u)
	{
		return g_rankedOverlayTuning.lowRankColor;
	}

	if (visibleRank <= 29u)
	{
		return g_rankedOverlayTuning.midRankColor;
	}

	if (visibleRank <= 35u)
	{
		return g_rankedOverlayTuning.highRankColor;
	}

	return g_rankedOverlayTuning.leaderRankColor;
}

bool ComputeTotalLpFromPackedScore(uint32_t internalRank, uint32_t packedSubscore, uint32_t* outTotalLp)
{
	if (!outTotalLp)
	{
		return false;
	}

	uint32_t lowerBound = 0;
	uint32_t upperBound = 0;
	if (!TryGetRankedLpBounds(internalRank, &lowerBound, &upperBound, nullptr, nullptr) || upperBound <= lowerBound)
	{
		return false;
	}

	const uint32_t cumulativeBase = GetCumulativeRankedLpBase(internalRank);
	const uint32_t rankSpan = upperBound - lowerBound;
	uint32_t rankProgressLp = 0u;
	if (packedSubscore > lowerBound)
	{
		rankProgressLp = packedSubscore - lowerBound;
		if (rankProgressLp > rankSpan)
		{
			rankProgressLp = rankSpan;
		}
	}

	*outTotalLp = cumulativeBase + rankProgressLp;
	return true;
}

bool ReadRankedCharacterRecord(uint32_t characterId, RankedCharacterRecord* outRecord)
{
	if (!outRecord || characterId >= 0x40u)
	{
		return false;
	}

	RankedProgressOverlaySnapshot snapshot;
	if (!FillRankedProgressSnapshotForRow(characterId, characterId, characterId, -1, -1, &snapshot))
	{
		return false;
	}

	*outRecord = {};
	outRecord->valid = true;
	outRecord->isUnranked = snapshot.isUnranked;
	outRecord->visibleRank = snapshot.currentRank;
	outRecord->totalLp = snapshot.currentLp;
	outRecord->rankStartLp = snapshot.lowerThreshold;
	outRecord->nextRankLp = snapshot.nextThreshold;
	outRecord->wins = snapshot.earnedPoints;
	outRecord->matches = snapshot.totalPoints;
	return true;
}

void NoteRankedUploadAttempt(int32_t characterId, int32_t score, const char* leaderboardName)
{
	uint32_t resolvedCharacterId = (characterId >= 0 && characterId < 64)
		? static_cast<uint32_t>(characterId)
		: kInvalidRankedCharacterId;
	bool resolvedByPackedRow = false;
	if (resolvedCharacterId == kInvalidRankedCharacterId)
	{
		uint32_t packedRowCharacterId = kInvalidRankedCharacterId;
		if (TryResolveCharacterIdFromPackedUploadScoreInternal(score, &packedRowCharacterId))
		{
			resolvedCharacterId = packedRowCharacterId;
			resolvedByPackedRow = true;
		}
	}

	g_rankedUploadOverlayState.hasPendingUpload = true;
	g_rankedUploadOverlayState.characterId = resolvedCharacterId;
	g_rankedUploadOverlayState.score = score;
	g_rankedUploadOverlayState.internalRank = (static_cast<uint32_t>(score) >> 16) & 0xFFFFu;
	g_rankedUploadOverlayState.visibleRank = InternalRankToVisibleRank(g_rankedUploadOverlayState.internalRank, false);
	g_rankedUploadOverlayState.subscore = static_cast<uint32_t>(score) & 0xFFFFu;
	if (IsRankedOverlayDiagnosticsEnabled())
	{
		LOG(1, "[RANK][OverlayObserve] trigger leaderboard='%s' char=%u visibleRank=%u subscore=%u packedScore=%d resolvedByPackedRow=%d\n",
			leaderboardName ? leaderboardName : "<unknown>",
			static_cast<unsigned int>(g_rankedUploadOverlayState.characterId),
			static_cast<unsigned int>(g_rankedUploadOverlayState.visibleRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.subscore),
			score,
			resolvedByPackedRow ? 1 : 0);
		LOG(1, "[RANK][OverlayObserve] trigger-split leaderboard='%s' char=%u internal=%u visible=%u rawSub=%u packedScore=0x%08X expectedPacked00=0x%08X resolvedByPackedRow=%d\n",
			leaderboardName ? leaderboardName : "<unknown>",
			static_cast<unsigned int>(g_rankedUploadOverlayState.characterId),
			static_cast<unsigned int>(g_rankedUploadOverlayState.internalRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.visibleRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.subscore),
			static_cast<unsigned int>(static_cast<uint32_t>(score)),
			static_cast<unsigned int>((g_rankedUploadOverlayState.subscore << 16) | (g_rankedUploadOverlayState.internalRank & 0xFFFFu)),
			resolvedByPackedRow ? 1 : 0);
	}
	BeginObservedRankedUploadWindow(g_rankedUploadOverlayState.characterId, score);

	// The completion callback does not always arrive (2026-10-19), the attempt always does.
	if (g_rankedUploadOverlayState.characterId != kInvalidRankedCharacterId)
	{
		RankHistory::OnRankedUploadCompleted(g_rankedUploadOverlayState.characterId);
	}
}

bool TryResolveCharacterIdFromPackedUploadScore(int32_t score, uint32_t* outCharacterId)
{
	return TryResolveCharacterIdFromPackedUploadScoreInternal(score, outCharacterId);
}

void NoteRankedUploadCompletion(const char* origin, bool success, bool scoreChanged, int32_t score, int newGlobalRank, int previousGlobalRank)
{
	if (!IsRankAllOrigin(origin))
	{
		return;
	}

	g_rankedUploadOverlayState.hasLastUploadResult = true;
	g_rankedUploadOverlayState.lastUploadSucceeded = success;
	g_rankedUploadOverlayState.lastUploadScoreChanged = scoreChanged;
	g_rankedUploadOverlayState.completionSerial = ++g_rankedUploadCompletionSerial;
	g_rankedUploadCompletionTickMs = GetTickCount64();
	g_rankedUploadOverlayState.score = score;
	g_rankedUploadOverlayState.internalRank = (static_cast<uint32_t>(score) >> 16) & 0xFFFFu;
	g_rankedUploadOverlayState.visibleRank = InternalRankToVisibleRank(g_rankedUploadOverlayState.internalRank, false);
	g_rankedUploadOverlayState.subscore = static_cast<uint32_t>(score) & 0xFFFFu;
	g_rankedUploadOverlayState.newGlobalRank = newGlobalRank;
	g_rankedUploadOverlayState.previousGlobalRank = previousGlobalRank;
	g_rankedUploadOverlayState.scoreDelta = 0;
	g_rankedUploadOverlayState.visibleRankDelta = 0;
	g_rankedUploadOverlayState.subscoreDelta = 0;

	const uint32_t characterId = g_rankedUploadOverlayState.characterId;
	if (success &&
		characterId != kInvalidRankedCharacterId &&
		characterId < g_lastSuccessfulRankScoreByCharacter.size())
	{
		if (g_hasLastSuccessfulRankScoreByCharacter[characterId])
		{
			const int32_t previousScore = g_lastSuccessfulRankScoreByCharacter[characterId];
			const uint32_t previousInternalRank = (static_cast<uint32_t>(previousScore) >> 16) & 0xFFFFu;
			const uint32_t previousVisibleRank = InternalRankToVisibleRank(previousInternalRank, false);
			const uint32_t previousSubscore = static_cast<uint32_t>(previousScore) & 0xFFFFu;
			g_rankedUploadOverlayState.scoreDelta = score - previousScore;
			g_rankedUploadOverlayState.visibleRankDelta = static_cast<int32_t>(g_rankedUploadOverlayState.visibleRank) - static_cast<int32_t>(previousVisibleRank);
			g_rankedUploadOverlayState.subscoreDelta = static_cast<int32_t>(g_rankedUploadOverlayState.subscore) - static_cast<int32_t>(previousSubscore);
		}

		g_lastSuccessfulRankScoreByCharacter[characterId] = score;
		g_hasLastSuccessfulRankScoreByCharacter[characterId] = 1;
	}

	// The match this upload belongs to is over: let the rank history diff the ranked row.
	if (characterId != kInvalidRankedCharacterId)
	{
		RankHistory::OnRankedUploadCompleted(characterId);
	}

	if (IsRankedOverlayDiagnosticsEnabled())
	{
		LOG(1, "[RANK][OverlayUpload] origin='%s' success=%d changed=%d char=%u visibleRank=%u subscore=%u score=%d delta=%d rankDelta=%d subDelta=%d newGlobalRank=%d prevGlobalRank=%d\n",
			origin ? origin : "<null>",
			success ? 1 : 0,
			scoreChanged ? 1 : 0,
			static_cast<unsigned int>(g_rankedUploadOverlayState.characterId),
			static_cast<unsigned int>(g_rankedUploadOverlayState.visibleRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.subscore),
			score,
			g_rankedUploadOverlayState.scoreDelta,
			g_rankedUploadOverlayState.visibleRankDelta,
			g_rankedUploadOverlayState.subscoreDelta,
			newGlobalRank,
			previousGlobalRank);
		LOG(1, "[RANK][OverlayUpload] split origin='%s' success=%d changed=%d char=%u internal=%u visible=%u rawSub=%u packedScore=0x%08X scoreDelta=%d rankDelta=%d subDelta=%d\n",
			origin ? origin : "<null>",
			success ? 1 : 0,
			scoreChanged ? 1 : 0,
			static_cast<unsigned int>(g_rankedUploadOverlayState.characterId),
			static_cast<unsigned int>(g_rankedUploadOverlayState.internalRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.visibleRank),
			static_cast<unsigned int>(g_rankedUploadOverlayState.subscore),
			static_cast<unsigned int>(static_cast<uint32_t>(score)),
			g_rankedUploadOverlayState.scoreDelta,
			g_rankedUploadOverlayState.visibleRankDelta,
			g_rankedUploadOverlayState.subscoreDelta);
	}
}

bool GetRankedUploadOverlayState(RankedUploadOverlayState* outState)
{
	if (!outState)
	{
		return false;
	}

	*outState = g_rankedUploadOverlayState;
	return g_rankedUploadOverlayState.hasLastUploadResult;
}

bool CaptureRankedProgressAnimationSnapshot(RankedProgressAnimationSnapshot* outSnapshot)
{
	if (!outSnapshot)
	{
		return false;
	}

	*outSnapshot = g_rankedProgressAnimationSnapshot;
	return outSnapshot->active;
}

bool TriggerRankedProgressAutomationAnimation(uint32_t characterId, int32_t lpDelta)
{
	if (characterId >= 64u || lpDelta == 0)
	{
		return false;
	}

	RankedProgressDisplayState sourceState{};
	if (!TryBuildDisplayStateForCharacter(characterId, nullptr, &sourceState) || !sourceState.valid)
	{
		return false;
	}

	RankedProgressDisplayState targetState = sourceState;
	const int32_t rawTargetLp = static_cast<int32_t>(sourceState.currentLp) + lpDelta;
	targetState.currentLp = rawTargetLp > 0 ? static_cast<uint32_t>(rawTargetLp) : 0u;
	if (targetState.currentLp > targetState.nextThreshold)
	{
		targetState.nextThreshold = targetState.currentLp + 100u;
	}
	targetState.progress = ComputeRankedLpProgress(
		targetState.currentLp,
		targetState.lowerThreshold,
		targetState.nextThreshold);

	const uint64_t serial = ++g_rankedUploadCompletionSerial;
	StartRankedProgressAnimation(sourceState, targetState, lpDelta, serial);
	g_rankedOverlayVisibility.uploadCardVisible = true;
	g_rankedOverlayVisibility.uploadSerial = serial;
	g_rankedOverlayVisibility.uploadFadeInStart = ImGui::GetTime();
	g_rankedOverlayVisibility.uploadFadeOutStart = 0.0;
	g_lastRankedOverlayCharacterId = characterId;
	if (IsRankedOverlayDiagnosticsEnabled())
	{
		LOG(1, "[RANK][OverlayProbe] trigger char=%u delta=%+d fromLp=%u toLp=%u serial=%llu\n",
			static_cast<unsigned int>(characterId),
			lpDelta,
			static_cast<unsigned int>(sourceState.currentLp),
			static_cast<unsigned int>(targetState.currentLp),
			static_cast<unsigned long long>(serial));
	}
	return true;
}

bool CaptureRankedProgressOverlaySnapshot(RankedProgressOverlaySnapshot* outSnapshot)
{
	if (!outSnapshot)
	{
		return false;
	}

	*outSnapshot = g_rankedProgressOverlaySnapshot;
	return outSnapshot->active;
}

namespace
{
	bool TryGetRankedPredictionOpponent(uint64_t* outSteamId, uint32_t* outCharacterId)
	{
		if (!outSteamId || !outCharacterId || !g_interfaces.pRoomManager || !g_interfaces.pRoomManager->IsRoomFunctional())
		{
			return false;
		}

		*outSteamId = 0u;
		*outCharacterId = kInvalidRankedCharacterId;

		const std::vector<const RoomMemberEntry*> opponents =
			g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch();
		if (opponents.empty() || !opponents[0] || opponents[0]->steamId == 0u)
		{
			return false;
		}

		*outSteamId = opponents[0]->steamId;
		const uint8_t matchPlayerIndex = opponents[0]->matchPlayerIndex;

		// Try CharData: available in-match. Not populated during the confirmation screen.
		const CharData* opponentCharData = nullptr;
		if (matchPlayerIndex == 0)
			opponentCharData = g_interfaces.player1.IsCharDataNullPtr() ? nullptr : g_interfaces.player1.GetData();
		else if (matchPlayerIndex == 1)
			opponentCharData = g_interfaces.player2.IsCharDataNullPtr() ? nullptr : g_interfaces.player2.GetData();
		if (opponentCharData && !IsBadReadPtr(opponentCharData, sizeof(CharData)) &&
			opponentCharData->charIndex >= 0 && opponentCharData->charIndex < 64)
		{
			*outCharacterId = static_cast<uint32_t>(opponentCharData->charIndex);
			LOG(2, "[RANK][PredictionOpp] char from CharData matchPlayer=%u charIndex=%d\n",
				static_cast<unsigned int>(matchPlayerIndex), opponentCharData->charIndex);
		}
		return true;
	}

	bool IsRankedPredictionMenuState(const RankedNetworkLite& networkState)
	{
		if (networkState.state != 4)
		{
			return false;
		}

		return networkState.state1 >= 43 && networkState.state1 <= 48;
	}

	// Returns true whenever the victory screen (gstate 16/17/18) is showing AND ranked
	// network state indicates a live ranked session: either still transitioning mid-set
	// (state==5, state1=57-60) or in the post-set lobby waiting for rematch decision
	// (state==4, state1>=1). Does NOT fire during the pre-match lobby (gstate==27).
	bool IsRankedVictoryWindowState(int gameState, const RankedNetworkLite& networkState)
	{
		if (gameState < GameState_VictoryScreen || gameState > GameState_VictoryScreen2)
			return false;
		if (networkState.state == 5)
			return true;  // mid-set (57-60) or post-set transition (63-64)
		return networkState.state == 4 && networkState.state1 >= 1;  // post-set rematch lobby
	}

	bool IsRankedRoomActive()
	{
		return g_interfaces.pRoomManager &&
			g_interfaces.pRoomManager->IsRoomFunctional() &&
			g_interfaces.pRoomManager->GetRoomTypeName() == "Ranked";
	}

	bool HasCurrentRankedMatchOpponent()
	{
		return g_interfaces.pRoomManager &&
			g_interfaces.pRoomManager->IsRoomFunctional() &&
			!g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch().empty();
	}

	bool IsRankedPredictionRematchScreen(
		const RankedNetworkLite& networkState,
		const RankedVictoryStepLite& victoryStep)
	{
		// The ranked step machine (FUN_004A47C0 on struct at RVA 0x8F7758) only activates
		// in the post-set lobby rematch flow, not mid-set (mid-set is fully automatic with
		// no user decision). Step 9 / mode 1 is the window where both sides have confirmed
		// and inputDelay has expired. The gstate can be 16, 31, or any transitional state
		// depending on where in the post-set flow the network subsystem is called.
		if (networkState.state != 5 ||
			victoryStep.step != 9 ||
			victoryStep.rematchMode != 1 ||
			victoryStep.rematchPending != 0 ||
			victoryStep.inputDelay > 0)
		{
			return false;
		}

		// g_rankedUploadCompletionSerial is only incremented by a ranked leaderboard upload,
		// so serial>entry means the just-finished ranked match has completed upload.
		return g_rankedUploadCompletionSerial > g_uploadSerialAtMatchEntry;
	}

	void LogRankedPredictionVisibility(
		const char* reason,
		int gameState,
		const RankedNetworkLite& networkState,
		const RankedVictoryStepLite& victoryStep,
		bool rankedEntryActive,
		bool inMatch,
		bool rankedRematchScreen,
		bool sawState58ThisVictoryCycle,
		uint64_t opponentSteamId,
		uint32_t opponentCharacterId)
	{
		if (!IsRankedOverlayDiagnosticsEnabled())
		{
			return;
		}

		static uint64_t s_lastSignature = 0;
		uint64_t signature = 1469598103934665603ull;
		const auto mixSignature = [&signature](uint64_t value) {
			signature ^= value;
			signature *= 1099511628211ull;
		};
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(gameState)));
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(networkState.state)));
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(networkState.state1)));
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(victoryStep.step)));
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(victoryStep.rematchMode)));
		mixSignature(static_cast<uint64_t>(static_cast<uint32_t>(victoryStep.rematchPending)));
		mixSignature(rankedEntryActive ? 1u : 0u);
		mixSignature(inMatch ? 1u : 0u);
		mixSignature(rankedRematchScreen ? 1u : 0u);
		mixSignature(sawState58ThisVictoryCycle ? 1u : 0u);
		mixSignature(opponentSteamId);
		mixSignature(static_cast<uint64_t>(opponentCharacterId));
		if (s_lastSignature == signature)
		{
			return;
		}
		s_lastSignature = signature;

		LOG(1, "[RANK][PredictionUI] reason=%s gstate=%d state=%d/%d x08=%d x0c=%d x10=%d x14=%d xe0=%d xf4=%d rstep=%d rpend=%d rsel=%d rmode=%d rdelay=%d roppDelay=%d entry=%d inMatch=%d rematch=%d seen58=%d opponentSteam=%llu opponentChar=%u\n",
			reason ? reason : "<null>",
			gameState,
			networkState.state,
			networkState.state1,
			networkState.x08,
			networkState.x0c,
			networkState.x10,
			networkState.x14,
			networkState.xe0,
			networkState.xf4,
			victoryStep.step,
			victoryStep.rematchPending,
			victoryStep.initialSelection,
			victoryStep.rematchMode,
			victoryStep.inputDelay,
			victoryStep.opponentDelay,
			rankedEntryActive ? 1 : 0,
			inMatch ? 1 : 0,
			rankedRematchScreen ? 1 : 0,
			sawState58ThisVictoryCycle ? 1 : 0,
			static_cast<unsigned long long>(opponentSteamId),
			static_cast<unsigned int>(opponentCharacterId));
	}



	void AppendByteMatches(
		char* out,
		size_t outSize,
		const uint8_t* base,
		uintptr_t start,
		uintptr_t len,
		uint8_t value)
	{
		if (!out || outSize == 0 || !base)
		{
			return;
		}
		size_t used = std::strlen(out);
		for (uintptr_t i = 0; i < len && used + 9 < outSize; ++i)
		{
			if (base[start + i] == value)
			{
				const int written = std::snprintf(out + used, outSize - used, " +0x%04X", static_cast<unsigned int>(start + i));
				if (written <= 0)
				{
					return;
				}
				used += static_cast<size_t>(written);
			}
		}
	}

	// Logs confirmation-screen candidate bytes once per new opponent.
	// Used to RE the actual played-character byte location. No candidate here is trusted for lookup.
	void LogConfirmationScreenCharProbe(
		const RoomMemberEntry* opponent,
		uint64_t steamId,
		uint32_t localCharacterId)
	{
		if (!IsRankedOverlayDiagnosticsEnabled())
		{
			return;
		}

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (!moduleBase) return;
		const uint8_t* const netUserData = reinterpret_cast<const uint8_t*>(moduleBase + kNetworkUserDataRva);
		constexpr uintptr_t kProbeStart = 0x6800u;
		constexpr uintptr_t kProbeLen = 0x400u;
		constexpr uintptr_t kChunkLen = 0x100u;
		if (IsBadReadPtr(netUserData + kProbeStart, kProbeLen)) return;

		char matches[512] = {};
		if (localCharacterId < 64u)
		{
			AppendByteMatches(matches, sizeof(matches), netUserData, kProbeStart, kProbeLen, static_cast<uint8_t>(localCharacterId));
		}

		const uint8_t confirmStat0 = netUserData[kNetUserDataConfirmCharacterBaseOffset];
		const uint8_t confirmStat1 = netUserData[kNetUserDataConfirmCharacterBaseOffset + 1];
		LOG(1, "[RANK][ConfirmProbe] steamId=%llu localChar=%u netUD+0x68D0=%u netUD+0x68D1=%u localCharMatches=%s\n",
			static_cast<unsigned long long>(steamId),
			static_cast<unsigned int>(localCharacterId),
			static_cast<unsigned int>(confirmStat0),
			static_cast<unsigned int>(confirmStat1),
			matches[0] ? matches : " none");

		char buf[kChunkLen * 3 + 32];
		for (uintptr_t chunk = 0; chunk < kProbeLen; chunk += kChunkLen)
		{
			char* p = buf;
			for (uintptr_t i = 0; i < kChunkLen; ++i)
				p += snprintf(p, 4, "%02X ", static_cast<unsigned int>(netUserData[kProbeStart + chunk + i]));
			LOG(1, "[RANK][ConfirmProbe] steamId=%llu netUD+0x%04X..0x%04X = %s\n",
				static_cast<unsigned long long>(steamId),
				static_cast<unsigned int>(kProbeStart + chunk),
				static_cast<unsigned int>(kProbeStart + chunk + kChunkLen),
				buf);
		}

		if (!opponent || IsBadReadPtr(opponent, sizeof(RoomMemberEntry)))
		{
			return;
		}

		char memberMatches[256] = {};
		const uint8_t* const memberBytes = reinterpret_cast<const uint8_t*>(opponent);
		if (localCharacterId < 64u)
		{
			AppendByteMatches(memberMatches, sizeof(memberMatches), memberBytes, 0u, sizeof(RoomMemberEntry), static_cast<uint8_t>(localCharacterId));
		}
		LOG(1, "[RANK][ConfirmProbe] roomMember=%p memberIndex=%u matchId=%u matchPlayer=%u localCharMemberMatches=%s\n",
			opponent,
			static_cast<unsigned int>(opponent->memberIndex),
			static_cast<unsigned int>(opponent->matchId),
			static_cast<unsigned int>(opponent->matchPlayerIndex),
			memberMatches[0] ? memberMatches : " none");

		char memberBuf[sizeof(RoomMemberEntry) * 3 + 32] = {};
		char* memberOut = memberBuf;
		for (size_t i = 0; i < sizeof(RoomMemberEntry); ++i)
		{
			memberOut += std::snprintf(memberOut, 4, "%02X ", static_cast<unsigned int>(memberBytes[i]));
		}
		LOG(1, "[RANK][ConfirmProbe] roomMember+0x00..0x%02X = %s\n",
			static_cast<unsigned int>(sizeof(RoomMemberEntry)),
			memberBuf);
	}

	bool DrawRankedPredictionWindowFor(const RankedProgressDisplayState& self, const RankedOpponentInfo& opponent);

	void DrawRankedPredictionWindow(
		const RankedProgressDisplayState& self,
		int gameState,
		const RankedNetworkLite& networkState,
		const RankedVictoryStepLite& victoryStep,
		bool rankedEntryActive,
		bool inMatch,
		bool rankedRematchScreen,
		bool sawState58ThisVictoryCycle,
		bool forceOpponentRankRefresh)
	{
		if (g_devPredictionRank != 0u)
		{
			// Developer preview: a made-up opponent of the rank asked for.
			RankedOpponentInfo fake{};
			fake.valid = true;
			fake.displayName = "Opponent";
			fake.visibleRank = g_devPredictionRank;
			fake.internalRank = VisibleRankToInternalRank(g_devPredictionRank);
			if (IsRankedDisplayReadyForOverlay(self))
			{
				DrawRankedPredictionWindowFor(self, fake);
			}
			return;
		}
		static uint64_t s_lastPredictionOpponentSteamId = 0;
		static uint32_t s_lastPredictionOpponentCharacterId = kInvalidRankedCharacterId;
		static double s_lastPredictionOpponentSeenAt = -30.0;
		static double s_lastPredictionOpponentPollAt = -30.0;
		static double s_lastInMatchOpponentPollAt = -30.0;

		if (!Settings::settingsIni.showRankedProgress || !Settings::settingsIni.showRankedPrediction)
		{
			LogRankedPredictionVisibility("setting_disabled", gameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, sawState58ThisVictoryCycle, 0u, kInvalidRankedCharacterId);
			return;
		}
		const bool inPostMatchRematch = IsRankedVictoryWindowState(gameState, networkState);
		const bool predictionContext = IsRankedPredictionMenuState(networkState) || rankedRematchScreen || inPostMatchRematch;
		const double now = ImGui::GetTime();
		if (inMatch)
		{
			// Keep the cache warm with in-match opponent data so it's immediately valid
			// when the match ends and the post-match rematch lobby appears.
			if (now >= s_lastInMatchOpponentPollAt + 0.25)
			{
				s_lastInMatchOpponentPollAt = now;
				uint64_t inMatchSteamId = 0;
				uint32_t inMatchCharId = kInvalidRankedCharacterId;
				if (TryGetRankedPredictionOpponent(&inMatchSteamId, &inMatchCharId) && inMatchSteamId != 0u)
				{
					s_lastPredictionOpponentSteamId = inMatchSteamId;
					s_lastPredictionOpponentCharacterId = inMatchCharId;
					s_lastPredictionOpponentSeenAt = now;
				}
			}
			return;
		}
		if (!predictionContext)
		{
			s_lastPredictionOpponentSteamId = 0;
			s_lastPredictionOpponentCharacterId = kInvalidRankedCharacterId;
			s_lastPredictionOpponentSeenAt = -30.0;
			LogRankedPredictionVisibility("inactive_context", gameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, sawState58ThisVictoryCycle, 0u, kInvalidRankedCharacterId);
			return;
		}

		uint64_t opponentSteamId = 0;
		uint32_t opponentCharacterId = kInvalidRankedCharacterId;
		bool hasOpponentSteamId = false;
		if (now >= s_lastPredictionOpponentPollAt + 0.25)
		{
			s_lastPredictionOpponentPollAt = now;
			hasOpponentSteamId = TryGetRankedPredictionOpponent(&opponentSteamId, &opponentCharacterId);
			if (hasOpponentSteamId)
			{
				s_lastPredictionOpponentSteamId = opponentSteamId;
				s_lastPredictionOpponentCharacterId = opponentCharacterId;
				s_lastPredictionOpponentSeenAt = now;
			}
		}
		if (!hasOpponentSteamId &&
			(IsRankedPredictionMenuState(networkState) || rankedRematchScreen || inPostMatchRematch) &&
			s_lastPredictionOpponentSteamId != 0u &&
			now < s_lastPredictionOpponentSeenAt + 15.0)
		{
			opponentSteamId = s_lastPredictionOpponentSteamId;
			opponentCharacterId = s_lastPredictionOpponentCharacterId;
			hasOpponentSteamId = true;
		}

		if (hasOpponentSteamId && opponentCharacterId == kInvalidRankedCharacterId)
		{
			// One-shot probe per new opponent to help RE the actual character byte location.
			static uint64_t s_lastProbedSteamId = 0;
			if (opponentSteamId != s_lastProbedSteamId && IsRankedPredictionMenuState(networkState))
			{
				s_lastProbedSteamId = opponentSteamId;
				const std::vector<const RoomMemberEntry*> opponents =
					g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional()
					? g_interfaces.pRoomManager->GetOtherRoomMemberEntriesInCurrentMatch()
					: std::vector<const RoomMemberEntry*>{};
				LogConfirmationScreenCharProbe(opponents.empty() ? nullptr : opponents[0], opponentSteamId, self.characterId);
			}
		}

		const bool hasOpponentCharacter = opponentCharacterId < kRankAllCharacterId;
		if (hasOpponentSteamId && hasOpponentCharacter)
		{
			g_rankedOpponentLookup.Tick(opponentSteamId, opponentCharacterId, rankedRematchScreen || forceOpponentRankRefresh);
		}
		LogRankedPredictionVisibility("draw", gameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, sawState58ThisVictoryCycle, opponentSteamId, opponentCharacterId);
		RankedOpponentInfo opponent{};
		bool hasOpponentInfo = false;
		if (hasOpponentSteamId && hasOpponentCharacter)
		{
			hasOpponentInfo = g_rankedOpponentLookup.GetInfo(&opponent);
		}
		else if (hasOpponentSteamId)
		{
			hasOpponentInfo = TryGetCachedLobbyOpponentInfo(opponentSteamId, &opponent);
		}
		const bool opponentRankKnown = hasOpponentInfo &&
			opponent.valid &&
			opponent.visibleRank > 0u &&
			TryGetRankedLpBounds(opponent.internalRank, nullptr, nullptr, nullptr, nullptr);
		if (!IsRankedDisplayReadyForOverlay(self) || !opponentRankKnown)
		{
			LogRankedPredictionVisibility("data_unavailable", gameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, sawState58ThisVictoryCycle, opponentSteamId, opponentCharacterId);
			return;
		}
		if (!DrawRankedPredictionWindowFor(self, opponent))
		{
			LogRankedPredictionVisibility("prediction_unknown", gameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, sawState58ThisVictoryCycle, opponentSteamId, opponentCharacterId);
		}
	}

	// The window itself: what a win and a loss against this opponent would do. False (and
	// nothing drawn) when either outcome cannot be worked out.
	// One outcome's card: "If you win" / "If you lose" in its colour, the result big, the
	// counters it moves, and why (faint). Measure first, draw with the taller card's height.
	struct PredictionCardText
	{
		std::string main;
		ImVec4 mainColor;
		std::vector<std::string> counters;
		std::string reason;
	};

	PredictionCardText DescribeRankedPrediction(const RankedPredictionOutcome& outcome)
	{
		PredictionCardText text;
		switch (outcome.kind)
		{
		case RankedPredictionResultKind::LpDelta:
			text.main = FormatText(L("%+d LP").c_str(), outcome.lpDelta);
			text.mainColor = outcome.lpDelta >= 0 ? g_rankedOverlayTuning.lpGainColor : g_rankedOverlayTuning.lpLossColor;
			break;
		case RankedPredictionResultKind::RankUp:
			text.main = L("RANK UP");
			text.mainColor = g_rankedOverlayTuning.predictionRankUpColor;
			break;
		case RankedPredictionResultKind::RankDown:
			text.main = L("RANK DOWN");
			text.mainColor = g_rankedOverlayTuning.predictionRankDownColor;
			break;
		case RankedPredictionResultKind::Nothing:
			text.main = L("Nothing.");
			text.mainColor = g_rankedOverlayTuning.predictionNothingColor;
			break;
		default:
			text.main = L("Unknown");
			text.mainColor = g_rankedOverlayTuning.predictionNothingColor;
			break;
		}
		if (outcome.promotionCounterDelta != 0)
			text.counters.push_back(FormatText(L("%+d Promotion Counter").c_str(), outcome.promotionCounterDelta));
		if (outcome.demotionCounterDelta != 0)
			text.counters.push_back(FormatText(L("%+d Demotion Counter").c_str(), outcome.demotionCounterDelta));
		if (outcome.reason && outcome.reason[0] != '\0')
			text.reason = L(outcome.reason);
		return text;
	}

	constexpr float kPredictionBigFont = 2.1f;

	float MeasureRankedPredictionCard(const PredictionCardText& text, float innerWidth)
	{
		const float em = LabUi::Em();
		float h = ImGui::GetTextLineHeight() + 2.0f * em;
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * kPredictionBigFont);
		h += ImGui::GetTextLineHeight();
		ImGui::PopFont();
		h += static_cast<float>(text.counters.size()) * (ImGui::GetTextLineHeight() + 2.0f * em);
		if (!text.reason.empty())
			h += 4.0f * em + ImGui::CalcTextSize(text.reason.c_str(), nullptr, false, innerWidth).y;
		return h + 2.0f * em;   // a little air under the last line
	}

	void DrawRankedPredictionCard(const char* id, const char* title, ImU32 titleColor, const PredictionCardText& text, float width, float height)
	{
		const float em = LabUi::Em();
		LabUi::BeginCard(id, width, height);
		ImDrawList* const draw = ImGui::GetWindowDrawList();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(titleColor));
		ImGui::TextUnformatted(title);
		ImGui::PopStyleColor();
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em - ImGui::GetStyle().ItemSpacing.y));
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * kPredictionBigFont);
		DrawBoldText(draw, ImGui::GetCursorScreenPos(), ImGui::ColorConvertFloat4ToU32(text.mainColor), text.main.c_str());
		ImGui::Dummy(ImVec2(1.0f, ImGui::GetTextLineHeight() - ImGui::GetStyle().ItemSpacing.y));
		ImGui::PopFont();
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * em, 2.0f * em));
		for (const std::string& counter : text.counters)
		{
			ImGui::TextColored(g_rankedOverlayTuning.predictionReasonColor, "%s", counter.c_str());
		}
		ImGui::PopStyleVar();
		if (!text.reason.empty())
		{
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em - ImGui::GetStyle().ItemSpacing.y));
			LabUi::Hint(text.reason.c_str());
		}
		LabUi::EndCard();
	}

	bool DrawRankedPredictionWindowFor(const RankedProgressDisplayState& self, const RankedOpponentInfo& opponent)
	{
		const RankedPredictionOutcome win = PredictRankedWin(self, opponent.internalRank);
		const RankedPredictionOutcome loss = PredictRankedLoss(self, opponent.internalRank);
		if (win.kind == RankedPredictionResultKind::Unknown || loss.kind == RankedPredictionResultKind::Unknown)
		{
			return false;
		}

		static bool s_rankedPredictionWindowOpen = true;
		s_rankedPredictionWindowOpen = true;
		const float em = LabUi::Em();
		// Compact, over the ranked screens: a fixed width, the height of its two cards.
		ImGui::SetNextWindowPos(ImVec2(360.0f, 150.0f), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSize(ImVec2(380.0f * em, 0.0f), ImGuiCond_Always);
		ImGui::SetNextWindowBgAlpha(0.95f);
		if (ImGui::Begin(L("Ranked Prediction###RankedPredictionOverlay").c_str(), &s_rankedPredictionWindowOpen, ImGuiWindowFlags_NoCollapse))
		{
			LabUi::Scope look;
			ImDrawList* const drawList = ImGui::GetWindowDrawList();

			// Against whom: their name, then their rank in its colour.
			const std::string opponentName = opponent.displayName.empty() ? L("Opponent") : opponent.displayName;
			const std::string opponentRank = FormatVisibleRankLabel(opponent.visibleRank, false);
			const std::string against = L("Against");
			ImGui::TextDisabled("%s", against.c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
			const ImVec2 namePos = ImGui::GetCursorScreenPos();
			const float rankW = ImGui::CalcTextSize(opponentRank.c_str()).x;
			const float nameRight = namePos.x + ImGui::GetContentRegionAvail().x - rankW - 10.0f * em;
			LabUi::TextEllipsis(drawList, namePos, nameRight, opponentName.c_str(), LabUi::Text());
			const float nameW = (std::min)(ImGui::CalcTextSize(opponentName.c_str()).x, nameRight - namePos.x);
			DrawBoldText(drawList, ImVec2(namePos.x + nameW + 8.0f * em, namePos.y),
				ImGui::ColorConvertFloat4ToU32(GetVisibleRankColor(opponent.visibleRank, false)), opponentRank.c_str());
			ImGui::Dummy(ImVec2(nameW + 8.0f * em + rankW + 2.0f, ImGui::GetTextLineHeight()));
			ImGui::Dummy(ImVec2(1.0f, 1.0f * em));

			// If you win | If you lose, side by side, the same height.
			const float gap = 8.0f * em;
			const float cardW = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
			const float pad = 10.0f * em;
			const PredictionCardText winText = DescribeRankedPrediction(win);
			const PredictionCardText lossText = DescribeRankedPrediction(loss);
			const float cardH = (std::max)(MeasureRankedPredictionCard(winText, cardW - pad * 2.0f),
				MeasureRankedPredictionCard(lossText, cardW - pad * 2.0f)) + pad * 2.0f;
			DrawRankedPredictionCard("##pred_win", L("If you win").c_str(), LabUi::Good(), winText, cardW, cardH);
			ImGui::SameLine(0.0f, gap);
			DrawRankedPredictionCard("##pred_loss", L("If you lose").c_str(), LabUi::Bad(), lossText, cardW, cardH);
		}
		ImGui::End();
		if (!s_rankedPredictionWindowOpen)
		{
			Settings::settingsIni.showRankedPrediction = false;
			Settings::changeSetting("ShowRankedPrediction", "0");
		}
		return true;
	}
}

void OpenRankedFromMainMenu(uint32_t actions)
{
	if ((actions & RankedUi::RankedMainMenuAction_OpenLadder) != 0u)
	{
		g_showRankedLadderWindow = true;
	}
	if ((actions & RankedUi::RankedMainMenuAction_OpenRulesSelector) != 0u)
	{
		g_rankedRulesDialog.selectedInternalRank = 0u;
		g_rankedRulesDialog.selectorOpenedFromMainMenu = true;
		g_rankedRulesDialog.selectorOpenRequested = true;
	}
	if ((actions & RankedUi::RankedMainMenuAction_OpenOnline) != 0u)
	{
		WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Room)->ToggleOpen();
	}
	if ((actions & RankedUi::RankedMainMenuAction_OpenLeaderboard) != 0u)
	{
		WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_RankedLeaderboard)->Open();
	}
	if ((actions & RankedUi::RankedMainMenuAction_OpenRankHistory) != 0u)
	{
		WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_RankHistory)->Open();
	}
}

bool IsRankedLadderWindowOpen()
{
	return g_showRankedLadderWindow;
}

void CloseRankedLadderWindow()
{
	g_showRankedLadderWindow = false;
}

bool IsRankedRulesPickerOpen()
{
	return g_rankedRulesDialog.selectorOpenRequested;
}

bool IsRankedOverlayRuntimeReady()
{
	if (GetGameSceneStatus() < GameSceneStatus_Running || !g_gameVals.pGameState)
	{
		return false;
	}

	switch (*g_gameVals.pGameState)
	{
	case GameState_ArcsysLogo:
	case GameState_IntroVideoPlaying:
	case GameState_TitleScreen:
		return false;
	default:
		return true;
	}
}

bool IsRankedOverlaySuppressedByTrainingMode()
{
	return g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
}

void ResetRankedProgressRuntimeState()
{
	g_rankedProgressAnimation.active = false;
	g_rankedProgressAnimationSnapshot = {};
	g_rankedOverlayVisibility = {};
	g_lastRankedOverlayCharacterId = kInvalidRankedCharacterId;
}

namespace
{
	std::string FormatLpThousands(uint32_t value)
	{
		std::string digits = std::to_string(value);
		std::string out;
		int count = 0;
		for (auto it = digits.rbegin(); it != digits.rend(); ++it)
		{
			if (count != 0 && count % 3 == 0)
			{
				out.insert(out.begin(), ',');
			}
			out.insert(out.begin(), *it);
			++count;
		}
		return out;
	}

	// The last level of each colour range (LV19, LV29, LV35) fades its fill into the next range's
	// colour across the bar, so the bar visibly "becomes" the next colour as you approach it.
	bool TryGetRankColorRangeEdgeTarget(uint32_t visibleRank, bool isUnranked, ImVec4* outNextColor)
	{
		if (isUnranked || outNextColor == nullptr)
		{
			return false;
		}
		if (visibleRank == 19u || visibleRank == 29u || visibleRank == 35u)
		{
			*outNextColor = GetVisibleRankColor(visibleRank + 1u, false);
			return true;
		}
		return false;
	}

	ImVec4 LerpColor(const ImVec4& a, const ImVec4& b, float t)
	{
		return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
	}

	// Rewrites the alpha of the vertices just added, top to bottom: a soft highlight that fades out.
	void ShadeVertsAlphaVertical(ImDrawList* drawList, int vtxStart, int vtxEnd, float y0, float y1, float alphaTop, float alphaBottom, ImU32 rgb)
	{
		const float height = (y1 - y0) > 1.0f ? (y1 - y0) : 1.0f;
		for (int i = vtxStart; i < vtxEnd; ++i)
		{
			ImDrawVert& vert = drawList->VtxBuffer[i];
			float t = (vert.pos.y - y0) / height;
			t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
			const float alpha = alphaTop + (alphaBottom - alphaTop) * t;
			vert.col = (rgb & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha * 255.0f + 0.5f) << IM_COL32_A_SHIFT);
		}
	}

	void DrawRankedProgressBar(ImDrawList* drawList, const ImVec2& barPos, const ImVec2& barSize,
		const RankedProgressDisplayState& display, const ImVec4& rankColor, float windowAlpha)
	{
		const float rounding = 6.0f * LabUi::Em();
		const ImVec2 barEnd(barPos.x + barSize.x, barPos.y + barSize.y);

		// Track: a slightly darker inset so the fill reads as sitting inside it.
		drawList->AddRectFilled(barPos, barEnd, LabUi::Field(windowAlpha), rounding);
		{
			const int vtxStart = drawList->VtxBuffer.Size;
			drawList->AddRectFilled(barPos, ImVec2(barEnd.x, barPos.y + barSize.y * 0.45f), IM_COL32_BLACK, rounding, ImDrawFlags_RoundCornersTop);
			ShadeVertsAlphaVertical(drawList, vtxStart, drawList->VtxBuffer.Size, barPos.y, barPos.y + barSize.y * 0.45f, 0.30f * windowAlpha, 0.0f, IM_COL32_BLACK);
		}

		float progress = display.progress;
		progress = progress < 0.0f ? 0.0f : (progress > 1.0f ? 1.0f : progress);
		const float fillWidth = barSize.x * progress;
		if (fillWidth > 1.0f)
		{
			const ImVec2 fillEnd(barPos.x + fillWidth, barEnd.y);
			const ImDrawFlags corners = progress >= 0.999f ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersLeft;
			const float fillRounding = fillWidth < rounding * 2.0f ? fillWidth * 0.5f : rounding;
			const ImVec4 baseColor(rankColor.x, rankColor.y, rankColor.z, rankColor.w * windowAlpha);

			// Fill, with the colour-range gradient on edge levels. The gradient spans the whole bar,
			// so how far the fill has reached is how far into the next colour it has turned.
			const int fillVtxStart = drawList->VtxBuffer.Size;
			drawList->AddRectFilled(barPos, fillEnd, ImGui::ColorConvertFloat4ToU32(baseColor), fillRounding, corners);
			ImVec4 nextColor;
			if (TryGetRankColorRangeEdgeTarget(display.visibleRank, display.isUnranked, &nextColor))
			{
				const ImVec4 endColor(nextColor.x, nextColor.y, nextColor.z, baseColor.w);
				ImGui::ShadeVertsLinearColorGradientKeepAlpha(drawList, fillVtxStart, drawList->VtxBuffer.Size,
					barPos, ImVec2(barEnd.x, barPos.y),
					ImGui::ColorConvertFloat4ToU32(baseColor), ImGui::ColorConvertFloat4ToU32(endColor));
			}

			// A bright leading edge where the fill ends.
			if (progress < 0.999f && fillWidth > 3.0f)
			{
				drawList->AddLine(ImVec2(fillEnd.x - 1.0f, barPos.y + 2.0f), ImVec2(fillEnd.x - 1.0f, barEnd.y - 2.0f),
					IM_COL32(255, 255, 255, static_cast<int>(150.0f * windowAlpha)), 1.5f);
			}
		}

		drawList->AddRect(barPos, barEnd, LabUi::Line(windowAlpha), rounding, ImDrawFlags_RoundCornersAll, 1.0f);

		// LP into the rank on the filled side, LP still to go on the empty side.
		if (display.isUnranked || display.nextThreshold <= display.lowerThreshold)
		{
			return;
		}
		const uint32_t into = display.currentLp > display.lowerThreshold ? display.currentLp - display.lowerThreshold : 0u;
		const uint32_t remaining = display.nextThreshold > display.currentLp ? display.nextThreshold - display.currentLp : 0u;
		const std::string intoText = FormatLpThousands(into) + " LP";
		const std::string nextLabel = FormatVisibleRankLabel(display.visibleRank + 1u, false);
		char remainingText[96];
		std::snprintf(remainingText, sizeof(remainingText), L("%s to %s").c_str(), FormatLpThousands(remaining).c_str(), nextLabel.c_str());

		const float padding = 7.0f;
		const float textY = barPos.y + (barSize.y - ImGui::GetTextLineHeight()) * 0.5f;
		const float intoWidth = ImGui::CalcTextSize(intoText.c_str()).x;
		const float remainingWidth = ImGui::CalcTextSize(remainingText).x;
		float fillProgress = display.progress;
		fillProgress = fillProgress < 0.0f ? 0.0f : (fillProgress > 1.0f ? 1.0f : fillProgress);
		const float fillEndX = barPos.x + barSize.x * fillProgress;

		// Each number lives in its own part of the bar and only shows when it fits there: LP into
		// the rank inside the fill, LP left in the empty part. As the fill grows or shrinks past the
		// point where one fits, it fades over kFadeMargin instead of popping, and it is clipped to
		// its part so it never spills onto the other colour. The tooltip has both regardless.
		const float kFadeMargin = 24.0f;
		auto fitAlpha = [&](float space, float textWidth)
		{
			const float spare = space - (padding + textWidth + padding);
			return spare <= 0.0f ? 0.0f : (spare >= kFadeMargin ? 1.0f : spare / kFadeMargin);
		};

		const float intoAlpha = fitAlpha(fillEndX - barPos.x, intoWidth) * windowAlpha;
		if (intoAlpha > 0.0f)
		{
			drawList->PushClipRect(barPos, ImVec2(fillEndX, barEnd.y), true);
			drawList->AddText(ImVec2(barPos.x + padding, textY), IM_COL32(14, 15, 18, static_cast<int>(255.0f * intoAlpha)), intoText.c_str());
			drawList->PopClipRect();
		}

		const float remainingAlpha = fitAlpha(barEnd.x - fillEndX, remainingWidth) * windowAlpha;
		if (remainingAlpha > 0.0f)
		{
			drawList->PushClipRect(ImVec2(fillEndX, barPos.y), barEnd, true);
			drawList->AddText(ImVec2(barEnd.x - padding - remainingWidth, textY), IM_COL32(222, 225, 230, static_cast<int>(255.0f * remainingAlpha)), remainingText);
			drawList->PopClipRect();
		}
	}

	void DrawRankedProgressBarTooltip(const RankedProgressDisplayState& display)
	{
		ImGui::BeginTooltip();
		const std::string rankLabel = FormatVisibleRankLabel(display.visibleRank, display.isUnranked);
		const ImVec4 rankColor = GetVisibleRankColor(display.visibleRank, display.isUnranked);
		if (display.isUnranked || display.nextThreshold <= display.lowerThreshold)
		{
			ImGui::TextColored(rankColor, "%s", rankLabel.c_str());
			ImGui::TextUnformatted((L("Total LP") + ": " + FormatLpThousands(display.currentLp)).c_str());
			ImGui::EndTooltip();
			return;
		}

		const std::string nextLabel = FormatVisibleRankLabel(display.visibleRank + 1u, false);
		const ImVec4 nextColor = GetVisibleRankColor(display.visibleRank + 1u, false);
		const uint32_t span = display.nextThreshold - display.lowerThreshold;
		const uint32_t into = display.currentLp > display.lowerThreshold ? display.currentLp - display.lowerThreshold : 0u;
		const uint32_t remaining = display.nextThreshold > display.currentLp ? display.nextThreshold - display.currentLp : 0u;

		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.15f);
		ImGui::TextColored(rankColor, "%s", rankLabel.c_str());
		ImGui::SameLine();
		ImGui::TextDisabled("\xE2\x86\x92");
		ImGui::SameLine();
		ImGui::TextColored(nextColor, "%s", nextLabel.c_str());
		ImGui::PopFont();
		ImGui::Separator();

		if (ImGui::BeginTable("##ranked_bar_tooltip", 2, ImGuiTableFlags_SizingFixedFit))
		{
			auto row = [](const std::string& label, const std::string& value, const ImVec4* color)
			{
				ImGui::TableNextRow();
				ImGui::TableSetColumnIndex(0);
				ImGui::TextDisabled("%s", label.c_str());
				ImGui::TableSetColumnIndex(1);
				if (color)
					ImGui::TextColored(*color, "%s", value.c_str());
				else
					ImGui::TextUnformatted(value.c_str());
			};

			char intoValue[96];
			std::snprintf(intoValue, sizeof(intoValue), "%s / %s LP  (%d%%)", FormatLpThousands(into).c_str(),
				FormatLpThousands(span).c_str(), static_cast<int>(into * 100.0 / (span > 0 ? span : 1) + 0.0001));
			row(L("Into this rank"), intoValue, nullptr);
			char leftLabel[96];
			std::snprintf(leftLabel, sizeof(leftLabel), L("Left to %s").c_str(), nextLabel.c_str());
			row(leftLabel, FormatLpThousands(remaining) + " LP", &nextColor);
			row(L("Total LP"), FormatLpThousands(display.currentLp), nullptr);
			// The game puts a placeholder of 8192 here for ranks that do not promote by counter.
			if (display.promotionCounterLimit > 0u && display.promotionCounterLimit < 1000u)
			{
				char value[32];
				std::snprintf(value, sizeof(value), "%u / %u", display.promotionCounter, display.promotionCounterLimit);
				row(L("Promotion"), value, nullptr);
			}
			if (display.demotionCounterLimit > 0u)
			{
				char value[32];
				std::snprintf(value, sizeof(value), "%u / %u", display.demotionCounter, display.demotionCounterLimit);
				row(L("Demotion"), value, nullptr);
			}
			ImGui::EndTable();
		}
		ImGui::EndTooltip();
	}
}

void DrawRankedProgressOverlayStandalone()
{
	static bool s_devCommands = false;
	if (!s_devCommands && TestLink::Active())
	{
		s_devCommands = true;
		TestLink::RegisterCommand("dev.rankprog", [](const std::string& a) {
			int id = -1, rank = 0, percent = 50, promotion = -1, demotion = -1;
			sscanf_s(a.c_str(), "%d %d %d %d %d", &id, &rank, &percent, &promotion, &demotion);
			g_devFakeRank = rank > 0 ? static_cast<uint32_t>(rank) : 0u;
			g_devFakePercent = percent;
			g_devFakePromotion = promotion;
			g_devFakeDemotion = demotion;
			g_manualRankedProgressOpen = id >= 0;
			g_manualRankedProgressCharacterId = id >= 0 ? static_cast<uint32_t>(id) : kInvalidRankedCharacterId;
			if (id >= 0) g_lastRankedOverlayCharacterId = static_cast<uint32_t>(id);
		});
		TestLink::RegisterCommand("dev.rankpredict", [](const std::string& a) { g_devPredictionRank = static_cast<uint32_t>(atoi(a.c_str())); });
		TestLink::RegisterCommand("dev.steamuploads", [](const std::string& a) {
			g_devUploadsMode = atoi(a.c_str());
			if (g_devUploadsMode > 0) RequestSteamUploadsDialog();
		});
	}

	LoadRankedProgressTopRowOptions();

	if (!Settings::settingsIni.showRankedProgress && !g_manualRankedProgressOpen)
	{
		ClearRankedProgressOverlaySnapshot("setting_disabled");
		ResetRankedProgressRuntimeState();
		DrawRankedGlobalDialogs();
		return;
	}

	if (!IsRankedOverlayRuntimeReady())
	{
		ClearRankedProgressOverlaySnapshot("runtime_not_ready");
		ResetRankedProgressRuntimeState();
		DrawRankedGlobalDialogs();
		return;
	}

	if (IsRankedOverlaySuppressedByTrainingMode())
	{
		ClearRankedProgressOverlaySnapshot("training_mode");
		ResetRankedProgressRuntimeState();
		DrawRankedGlobalDialogs();
		return;
	}

	RankedProgressOverlaySnapshot snapshot;
	const bool hasLiveSnapshot = Settings::settingsIni.showRankedProgress && CaptureRankedProgressSnapshotInternal(&snapshot);
	if (hasLiveSnapshot)
	{
		g_manualRankedProgressOpen = false;
		PublishRankedProgressOverlaySnapshot(snapshot);
		g_lastRankedOverlayCharacterId = snapshot.rowIndex;
	}

	RankedUploadOverlayState uploadState;
	const bool hasUploadState = GetRankedUploadOverlayState(&uploadState);
	if (hasUploadState)
	{
		HandleRankedUploadAnimationEvent(uploadState);
	}
	TryStartObservedRankedUploadAnimation();
	RankedNetworkLite networkState;
	const bool hasNetworkState = CaptureRankedNetworkLite(&networkState);
	RankedVictoryStepLite victoryStep;
	const bool hasVictoryStep = CaptureRankedVictoryStepLite(&victoryStep);
	const int currentGameState = g_gameVals.pGameState ? *g_gameVals.pGameState : -1;
	const int currentMatchState = g_gameVals.pMatchState ? *g_gameVals.pMatchState : -1;
	static int s_lastPredictionGameState = -1;
	static ULONGLONG s_victoryScreenEnteredAtMs = 0;
	static bool s_sawState58ThisVictoryCycle = false;
	if (currentGameState != s_lastPredictionGameState)
	{
		s_lastPredictionGameState = currentGameState;
		if (currentGameState == GameState_InMatch)
		{
			// Snapshot upload serial so post-match checks can confirm the upload belongs to this match.
			g_uploadSerialAtMatchEntry = g_rankedUploadCompletionSerial;
		}
		if (currentGameState == GameState_VictoryScreen)
		{
			s_victoryScreenEnteredAtMs = GetTickCount64();
			s_sawState58ThisVictoryCycle = false;
		}
		else if (currentGameState != GameState_VictoryScreen1 &&
		         currentGameState != GameState_VictoryScreen2)
		{
			// Leaving the victory cluster — clear the timestamp.
			s_victoryScreenEnteredAtMs = 0;
			s_sawState58ThisVictoryCycle = false;
		}
		// Transitioning within the cluster (16→17, 17→18): keep s_victoryScreenEnteredAtMs.
	}
	if (currentGameState == GameState_VictoryScreen &&
		hasNetworkState &&
		networkState.state1 == 58)
	{
		s_sawState58ThisVictoryCycle = true;
	}
	const bool inMatch = currentGameState == GameState_InMatch;
	const bool rankedEntryActive = ReadRankedEntryFlag() != 0u;
	const bool rankedRematchScreen = hasNetworkState &&
		hasVictoryStep &&
		IsRankedPredictionRematchScreen(networkState, victoryStep);
	const bool inPostMatchRematch = hasNetworkState &&
		IsRankedVictoryWindowState(currentGameState, networkState);
	if (hasLiveSnapshot || rankedRematchScreen || inPostMatchRematch)
	{
		g_rankedOverlayVisibility.stickyRankedSessionVisible = true;
	}
	else if (g_rankedOverlayVisibility.stickyRankedSessionVisible)
	{
		// Keep the progress window visible while transitioning from match (state==5)
		// to the post-match lobby (state==4), as long as the victory screen is up.
		const bool inPostMatchTransition =
			hasNetworkState &&
			networkState.state == 5 &&
			currentGameState >= GameState_VictoryScreen &&
			currentGameState <= GameState_VictoryScreen2;
		const bool rankedSessionStillActive =
			!inMatch &&
			(rankedEntryActive || rankedRematchScreen || inPostMatchRematch || inPostMatchTransition ||
			 (hasNetworkState && networkState.state == 4));
		if (!rankedSessionStillActive)
		{
			g_rankedOverlayVisibility.stickyRankedSessionVisible = false;
		}
	}

	const float uploadOverlayAlpha = GetUploadOverlayAlpha();
	const bool showUploadCard = uploadOverlayAlpha > 0.0f;
	if (!hasLiveSnapshot)
	{
		bool publishedCachedSnapshot = false;
		if (g_rankedOverlayVisibility.stickyRankedSessionVisible &&
			g_lastRankedOverlayCharacterId != kInvalidRankedCharacterId)
		{
			publishedCachedSnapshot = TryPublishRankedProgressSnapshotForCharacter(
				g_lastRankedOverlayCharacterId,
				hasNetworkState ? networkState.state : -1,
				hasNetworkState ? networkState.state1 : -1);
		}
		else if (g_manualRankedProgressOpen && g_manualRankedProgressCharacterId != kInvalidRankedCharacterId)
		{
			publishedCachedSnapshot = TryPublishRankedProgressSnapshotForCharacter(
				g_manualRankedProgressCharacterId,
				hasNetworkState ? networkState.state : -1,
				hasNetworkState ? networkState.state1 : -1);
		}
		else if (showUploadCard && hasUploadState && uploadState.characterId != kInvalidRankedCharacterId)
		{
			publishedCachedSnapshot = TryPublishRankedProgressSnapshotForCharacter(uploadState.characterId, -1, -1);
		}

		if (!publishedCachedSnapshot &&
			!g_rankedOverlayVisibility.stickyRankedSessionVisible &&
			!showUploadCard)
		{
			ClearRankedProgressOverlaySnapshot("inactive_context");
		}
	}

	if (!hasLiveSnapshot && !g_rankedOverlayVisibility.stickyRankedSessionVisible && !showUploadCard && !g_manualRankedProgressOpen)
	{
		g_rankedProgressAnimationSnapshot = {};
		DrawRankedGlobalDialogs();
		return;
	}

	const bool manualRankedProgressWindow =
		g_manualRankedProgressOpen &&
		!hasLiveSnapshot &&
		!g_rankedOverlayVisibility.stickyRankedSessionVisible &&
		!showUploadCard;
	RankedProgressDisplayState baseDisplay{};
	RankedProgressOverlaySnapshot statsSnapshot{};
	bool hasStatsSnapshot = false;
	if (hasLiveSnapshot)
	{
		baseDisplay = MakeDisplayStateFromSnapshot(snapshot);
		statsSnapshot = snapshot;
		hasStatsSnapshot = true;
		RememberRankedDisplayState(baseDisplay);
	}
	else if (g_lastRankedOverlayCharacterId != kInvalidRankedCharacterId &&
		TryGetCachedRankedDisplayState(g_lastRankedOverlayCharacterId, &baseDisplay))
	{
		baseDisplay.valid = true;
		if (g_rankedProgressOverlaySnapshot.active &&
			g_rankedProgressOverlaySnapshot.rowIndex == g_lastRankedOverlayCharacterId)
		{
			statsSnapshot = g_rankedProgressOverlaySnapshot;
			hasStatsSnapshot = true;
		}
	}
	else if (hasUploadState && uploadState.characterId != kInvalidRankedCharacterId)
	{
		TryBuildDisplayStateForCharacter(uploadState.characterId, &uploadState, &baseDisplay);
		if (g_rankedProgressOverlaySnapshot.active &&
			g_rankedProgressOverlaySnapshot.rowIndex == uploadState.characterId)
		{
			statsSnapshot = g_rankedProgressOverlaySnapshot;
			hasStatsSnapshot = true;
		}
	}
	else if (manualRankedProgressWindow && g_manualRankedProgressCharacterId != kInvalidRankedCharacterId)
	{
		TryBuildDisplayStateForCharacter(g_manualRankedProgressCharacterId, nullptr, &baseDisplay);
		if (g_rankedProgressOverlaySnapshot.active &&
			g_rankedProgressOverlaySnapshot.rowIndex == g_manualRankedProgressCharacterId)
		{
			statsSnapshot = g_rankedProgressOverlaySnapshot;
			hasStatsSnapshot = true;
		}
	}

	if (g_devFakeRank != 0u && baseDisplay.valid)
	{
		// Developer preview (dev.rankprog <id> <rank> <percent>): pretend to be at that rank.
		uint32_t lower = 0, upper = 0;
		int16_t promotionLimit = 0, demotionLimit = 0;
		if (TryGetRankedLpBounds(VisibleRankToInternalRank(g_devFakeRank), &lower, &upper, &promotionLimit, &demotionLimit))
		{
			baseDisplay.isUnranked = false;
			baseDisplay.thresholdKnown = true;
			baseDisplay.visibleRank = g_devFakeRank;
			baseDisplay.lowerThreshold = lower;
			baseDisplay.nextThreshold = upper;
			baseDisplay.currentLp = lower + static_cast<uint32_t>((upper - lower) * (g_devFakePercent / 100.0));
			baseDisplay.progress = ComputeRankedLpProgress(baseDisplay.currentLp, lower, upper);
			// The rank's real counter limits; the counters as given, or a fifth of the way.
			baseDisplay.promotionCounterLimit = promotionLimit > 0 ? static_cast<uint32_t>(promotionLimit) : 0u;
			baseDisplay.promotionCounter = (std::min)(baseDisplay.promotionCounterLimit,
				g_devFakePromotion >= 0 ? static_cast<uint32_t>(g_devFakePromotion) : baseDisplay.promotionCounterLimit / 5u);
			baseDisplay.demotionCounterLimit = demotionLimit > 0 ? static_cast<uint32_t>(demotionLimit) : 0u;
			baseDisplay.demotionCounter = (std::min)(baseDisplay.demotionCounterLimit,
				g_devFakeDemotion >= 0 ? static_cast<uint32_t>(g_devFakeDemotion) : 2u);
		}
	}
	if (!IsRankedDisplayValidForOverlay(baseDisplay))
	{
		DrawRankedGlobalDialogs();
		return;
	}

	// Over the match: the theme's own window colour (not a hard-coded near-black), a width the
	// player can drag, and exactly the height of its rows (measured on the last frame).
	static float s_rankedProgressContentHeight = 0.0f;
	const float em = LabUi::Em();
	ImGui::SetNextWindowPos(ImVec2(360.0f, 20.0f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(520.0f * em, 0.0f), ImGuiCond_FirstUseEver);
	if (s_rankedProgressContentHeight > 0.0f)
	{
		ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f * em, s_rankedProgressContentHeight), ImVec2(10000.0f, s_rankedProgressContentHeight));
	}
	else
	{
		ImGui::SetNextWindowSizeConstraints(ImVec2(380.0f * em, 0.0f), ImVec2(10000.0f, FLT_MAX));
	}
	const float windowAlpha = showUploadCard ? uploadOverlayAlpha : 1.0f;
	ImGui::SetNextWindowBgAlpha(0.95f);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, windowAlpha);
	static bool s_rankedProgressWindowOpen = true;
	s_rankedProgressWindowOpen = true;
	if (!ImGui::Begin(L("Ranked Progress###RankedProgressOverlay").c_str(), &s_rankedProgressWindowOpen,
		ImGuiWindowFlags_NoCollapse))
	{
		ImGui::End();
		ImGui::PopStyleVar();
		if (!s_rankedProgressWindowOpen)
		{
			Settings::settingsIni.showRankedProgress = false;
			Settings::changeSetting("ShowRankedProgress", "0");
			g_manualRankedProgressOpen = false;
		}
		DrawRankedGlobalDialogs();
		return;
	}
	Seasonal::WindowBack();   // no-ops unless a seasonal look is on
	// The look's style stack has to be back where it was before ImGui::End.
	std::unique_ptr<LabUi::Scope> look;
	look.reset(new LabUi::Scope());

	// Right-click anywhere on the overlay (or its "..." button): open the other ranked windows,
	// and pick what the top line shows.
	auto drawProgressMenu = [&]()
	{
		ImGui::TextDisabled("%s", L("Open").c_str());
		if (ImGui::MenuItem(L("Ranked leaderboard").c_str()))
		{
			WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_RankedLeaderboard)->Open();
		}
		if (ImGui::MenuItem(L("Rank history").c_str()))
		{
			WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_RankHistory)->Open();
		}
		if (ImGui::MenuItem(L("Ranked ladder").c_str()))
		{
			g_showRankedLadderWindow = true;
		}
		if (ImGui::MenuItem(L("How does my rank work?").c_str()))
		{
			g_rankedRulesDialog.requestOpenForCurrentRank = true;
		}
		if (ImGui::MenuItem(L("Steam uploads").c_str()))
		{
			RequestSteamUploadsDialog();
		}
		ImGui::Separator();
		ImGui::TextDisabled("%s", L("Show on the top line").c_str());
		if (ImGui::MenuItem(L("Show matches").c_str(), nullptr, g_rankedProgressTopRowOptions.showMatches))
		{
			const bool value = !g_rankedProgressTopRowOptions.showMatches;
			g_rankedProgressTopRowOptions.showMatches = value;
			SaveRankedProgressTopRowOption("RankedProgressShowMatches", value, &Settings::settingsIni.rankedProgressShowMatches);
		}
		if (ImGui::MenuItem(L("Show wins").c_str(), nullptr, g_rankedProgressTopRowOptions.showWins))
		{
			const bool value = !g_rankedProgressTopRowOptions.showWins;
			g_rankedProgressTopRowOptions.showWins = value;
			SaveRankedProgressTopRowOption("RankedProgressShowWins", value, &Settings::settingsIni.rankedProgressShowWins);
		}
		if (ImGui::MenuItem(L("Show losses").c_str(), nullptr, g_rankedProgressTopRowOptions.showLosses))
		{
			const bool value = !g_rankedProgressTopRowOptions.showLosses;
			g_rankedProgressTopRowOptions.showLosses = value;
			SaveRankedProgressTopRowOption("RankedProgressShowLosses", value, &Settings::settingsIni.rankedProgressShowLosses);
		}
		if (ImGui::MenuItem(L("Show winrate %").c_str(), nullptr, g_rankedProgressTopRowOptions.showWinrate))
		{
			const bool value = !g_rankedProgressTopRowOptions.showWinrate;
			g_rankedProgressTopRowOptions.showWinrate = value;
			SaveRankedProgressTopRowOption("RankedProgressShowWinrate", value, &Settings::settingsIni.rankedProgressShowWinrate);
		}
		if (ImGui::MenuItem(L("Show character leaderboard placement").c_str(), nullptr, g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement))
		{
			const bool value = !g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement;
			g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement = value;
			SaveRankedProgressTopRowOption("RankedProgressShowCharacterLeaderboardPlacement", value, &Settings::settingsIni.rankedProgressShowCharacterLeaderboardPlacement);
		}
		if (ImGui::MenuItem(L("Show global leaderboard placement").c_str(), nullptr, g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement))
		{
			const bool value = !g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement;
			g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement = value;
			SaveRankedProgressTopRowOption("RankedProgressShowGlobalLeaderboardPlacement", value, &Settings::settingsIni.rankedProgressShowGlobalLeaderboardPlacement);
		}
	};
	if (ImGui::BeginPopupContextWindow("ranked_progress_context", ImGuiPopupFlags_MouseButtonRight))
	{
		drawProgressMenu();
		ImGui::EndPopup();
	}

	RankedProgressDisplayState renderedDisplay{};
	int32_t renderedDelta = 0;
	float deltaAlpha = 0.0f;
	int32_t promotionDelta = 0;
	float promotionDeltaAlpha = 0.0f;
	int32_t demotionDelta = 0;
	float demotionDeltaAlpha = 0.0f;
	uint32_t animationPhase = 0;
	BuildAnimatedDisplayState(baseDisplay, &renderedDisplay, &renderedDelta, &deltaAlpha, &animationPhase);
	if (!IsRankedDisplayValidForOverlay(renderedDisplay))
	{
		look.reset();
		Seasonal::WindowFront();
		ImGui::End();
		ImGui::PopStyleVar();
		if (!s_rankedProgressWindowOpen)
		{
			Settings::settingsIni.showRankedProgress = false;
			Settings::changeSetting("ShowRankedProgress", "0");
			g_manualRankedProgressOpen = false;
		}
		DrawRankedGlobalDialogs();
		return;
	}
	promotionDeltaAlpha = ComputeToastAlpha(&g_rankedPromotionToast, renderedDisplay, &promotionDelta);
	demotionDeltaAlpha = ComputeToastAlpha(&g_rankedDemotionToast, renderedDisplay, &demotionDelta);
	RememberRankedDisplayState(renderedDisplay);
	const bool wantsLeaderboardPlacements =
		g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement ||
		g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement;
	if (wantsLeaderboardPlacements)
	{
		g_rankedLeaderboardTracker.Tick(renderedDisplay.characterId);
	}
	if (g_rankedRulesDialog.requestOpenForCurrentRank)
	{
		OpenRankedRulesDialogForRank(VisibleRankToInternalRank(renderedDisplay.visibleRank));
		g_rankedRulesDialog.requestOpenForCurrentRank = false;
	}

	const std::string characterName = getCharacterNameByIndexA(static_cast<int>(renderedDisplay.characterId));
	const std::string rankLabel = FormatVisibleRankLabel(renderedDisplay.visibleRank, renderedDisplay.isUnranked);
	const ImVec4 rankColor = GetVisibleRankColor(renderedDisplay.visibleRank, renderedDisplay.isUnranked);
	const ImU32 rankColorU32 = ImGui::ColorConvertFloat4ToU32(ImVec4(rankColor.x, rankColor.y, rankColor.z, rankColor.w * windowAlpha));
	ImDrawList* const drawList = ImGui::GetWindowDrawList();
	const uint32_t matches = hasStatsSnapshot ? statsSnapshot.totalPoints : 0u;
	const uint32_t wins = hasStatsSnapshot ? statsSnapshot.earnedPoints : 0u;
	const double winRatePercent = matches > 0
		? (static_cast<double>(wins) * 100.0 / static_cast<double>(matches))
		: 0.0;
	const uint32_t losses = matches > wins ? (matches - wins) : 0u;

	// ---- Top line: character, the rank as a badge in its colour, the chosen stats (faint),
	// and the menu button on the right.
	std::vector<std::string> statParts;
	if (g_rankedProgressTopRowOptions.showMatches)
	{
		statParts.push_back(std::to_string(matches) + " " + L("Matches"));
	}
	if (g_rankedProgressTopRowOptions.showWins)
	{
		statParts.push_back(std::to_string(wins) + " " + L("Wins"));
	}
	if (g_rankedProgressTopRowOptions.showLosses)
	{
		statParts.push_back(std::to_string(losses) + " " + L("Losses"));
	}
	if (g_rankedProgressTopRowOptions.showWinrate)
	{
		char rate[32];
		std::snprintf(rate, sizeof(rate), "%.2f%%", winRatePercent);
		statParts.push_back(rate);
	}
	if (g_rankedProgressTopRowOptions.showCharacterLeaderboardPlacement)
	{
		int characterPlacement = 0;
		if (g_rankedLeaderboardTracker.GetCharacterPlacement(renderedDisplay.characterId, &characterPlacement))
		{
			statParts.push_back("#" + FormatLpThousands(static_cast<uint32_t>(characterPlacement)) + " " + L("in") + " " + characterName);
		}
	}
	if (g_rankedProgressTopRowOptions.showGlobalLeaderboardPlacement)
	{
		int globalPlacement = 0;
		if (g_rankedLeaderboardTracker.GetGlobalPlacement(&globalPlacement))
		{
			statParts.push_back("#" + FormatLpThousands(static_cast<uint32_t>(globalPlacement)) + " " + L("global"));
		}
	}
	std::string statsString;
	for (size_t i = 0; i < statParts.size(); ++i)
	{
		statsString += (i ? "  \xC2\xB7  " : "") + statParts[i];
	}

	const float lineH = ImGui::GetTextLineHeight();
	const float rowH = ImGui::GetFrameHeight();
	const float contentW = ImGui::GetContentRegionAvail().x;
	const ImVec2 topLeft = ImGui::GetCursorScreenPos();
	const float textY = topLeft.y + (rowH - lineH) * 0.5f;
	float x = topLeft.x;
	drawList->AddText(ImVec2(x, textY), LabUi::Text(windowAlpha), characterName.c_str());
	x += ImGui::CalcTextSize(characterName.c_str()).x + 8.0f * em;
	{
		// The rank as a pill outlined in its colour.
		const ImVec2 size = ImGui::CalcTextSize(rankLabel.c_str());
		const ImVec2 a(x, textY - 2.0f * em);
		const ImVec2 b(x + size.x + 14.0f * em, textY + lineH + 2.0f * em);
		drawList->AddRectFilled(a, b, LabUi::Field(windowAlpha), (b.y - a.y) * 0.5f);
		drawList->AddRect(a, b, ImGui::ColorConvertFloat4ToU32(ImVec4(rankColor.x, rankColor.y, rankColor.z, 0.85f * windowAlpha)), (b.y - a.y) * 0.5f, 0, 1.2f);
		DrawBoldText(drawList, ImVec2(x + 7.0f * em, textY), rankColorU32, rankLabel.c_str());
		x = b.x + 10.0f * em;
	}
	const float moreSide = rowH;
	const float statsRight = topLeft.x + contentW - moreSide - 8.0f * em;
	if (!statsString.empty() && x < statsRight)
	{
		LabUi::TextEllipsis(drawList, ImVec2(x, textY), statsRight, statsString.c_str(), LabUi::Soft(windowAlpha));
	}
	ImGui::Dummy(ImVec2(contentW - moreSide - 4.0f * em, rowH));
	if (!statsString.empty() && ImGui::IsItemHovered())
	{
		LabUi::ItemTip(statsString.c_str());
	}
	ImGui::SameLine(0.0f, 0.0f);
	ImGui::SetCursorScreenPos(ImVec2(topLeft.x + contentW - moreSide, topLeft.y));
	if (LabUi::IconButton("##rp_more", LabUi::Icon_More, moreSide, LabUi::Soft(windowAlpha), L("Ranked windows and what the top line shows (or right-click the overlay)").c_str(), false))
	{
		ImGui::OpenPopup("##rp_more_menu");
	}
	if (ImGui::BeginPopup("##rp_more_menu"))
	{
		drawProgressMenu();
		ImGui::EndPopup();
	}
	ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

	// ---- The bar: LP into the rank on the fill, LP still to go on the rest.
	const float barWidth = (std::max)(ImGui::GetContentRegionAvail().x, 200.0f * em);
	const ImVec2 barPos = ImGui::GetCursorScreenPos();
	// Tall enough for the LP text that sits inside it.
	const float barHeight = (std::max)(g_rankedOverlayTuning.barHeight * em, lineH + 6.0f * em);
	const ImVec2 barSize(barWidth, barHeight);
	DrawRankedProgressBar(drawList, barPos, barSize, renderedDisplay, rankColor, windowAlpha);
	ImGui::InvisibleButton("##ranked_progress_bar", barSize);
	if (ImGui::IsItemHovered())
	{
		DrawRankedProgressBarTooltip(renderedDisplay);
	}
	// The game hides the cursor and no mod window may be asking for one on the ranked screens, so
	// show it while the mouse is over this window: the tooltip and the right-click menu need it.
	if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
	{
		ImGui::GetIO().MouseDrawCursor = true;
	}

	// ---- Under the bar: total LP left, the last change in the middle, the next rank's
	// threshold right; then the demotion / promotion counters as pips.
	const float fullWidth = (std::max)(ImGui::GetContentRegionAvail().x, 1.0f);
	const ImVec2 underPos = ImGui::GetCursorScreenPos();
	const std::string leftText = FormatLpThousands(renderedDisplay.currentLp) + " LP";
	const std::string rightText = FormatLpThousands(renderedDisplay.nextThreshold) + " LP";
	drawList->AddText(underPos, LabUi::Soft(windowAlpha), leftText.c_str());
	if (std::abs(renderedDelta) > 0 && deltaAlpha > 0.0f)
	{
		char deltaBuffer[32] = {};
		std::snprintf(deltaBuffer, sizeof(deltaBuffer), "%+d", renderedDelta);
		const ImVec4& base = renderedDelta >= 0 ? g_rankedOverlayTuning.lpGainColor : g_rankedOverlayTuning.lpLossColor;
		const ImU32 deltaColor = ImGui::ColorConvertFloat4ToU32(ImVec4(base.x, base.y, base.z, deltaAlpha * windowAlpha));
		const float deltaWidth = ImGui::CalcTextSize(deltaBuffer).x;
		DrawBoldText(drawList, ImVec2(underPos.x + (fullWidth - deltaWidth) * 0.5f, underPos.y), deltaColor, deltaBuffer);
	}
	const float rightWidth = ImGui::CalcTextSize(rightText.c_str()).x;
	drawList->AddText(ImVec2(underPos.x + fullWidth - rightWidth, underPos.y), ImGui::GetColorU32(GetRankedThresholdColor()), rightText.c_str());
	ImGui::Dummy(ImVec2(fullWidth, lineH));
	LabUi::ItemTip(L("Your total LP, and the LP the next rank starts at.").c_str());

	const bool showPromotionCounter = renderedDisplay.promotionCounterLimit > 0u;
	const bool showDemotionCounter = renderedDisplay.demotionCounterLimit > 0u;
	if (showPromotionCounter || showDemotionCounter)
	{
		// "Demotion" and its pips on the left, "Promotion", a bar and "1,372 / 7,168" on the
		// right; a fading change beside each when a match just moved it. Hover for the numbers.
		// Pips only for a counter of a few discrete steps (demotion: one per loss, 5 at most); a
		// counter that counts up to thousands (promotion: 3,072-20,480) is a continuous bar with
		// its numbers - as pips, any value past 10 drew every pip filled (Kam 2026-12-17).
		const ImVec2 counterPos = ImGui::GetCursorScreenPos();
		constexpr uint32_t kMaxPips = 10u;
		const float pip = 3.5f * em;
		const float pipGap = 10.0f * em;
		auto pipsWidth = [&](uint32_t limit)
		{
			const uint32_t shown = (std::min)(limit, kMaxPips);
			return shown == 0 ? 0.0f : (shown - 1) * pipGap + pip * 2.0f;
		};
		auto drawPips = [&](float startX, uint32_t value, uint32_t limit, ImU32 on)
		{
			const uint32_t shown = (std::min)(limit, kMaxPips);
			for (uint32_t i = 0; i < shown; ++i)
			{
				const ImVec2 c(startX + pip + i * pipGap, counterPos.y + lineH * 0.5f);
				if (i < value)
					drawList->AddCircleFilled(c, pip, on, 12);
				else
					drawList->AddCircle(c, pip, LabUi::Faint(windowAlpha), 12, 1.2f);
			}
			return pipsWidth(limit);
		};
		// A slim rounded bar, filled value/limit of the way.
		auto drawCounterBar = [&](float startX, float width, uint32_t value, uint32_t limit, ImU32 on)
		{
			const float h = 6.0f * em;
			const ImVec2 a(startX, counterPos.y + (lineH - h) * 0.5f);
			const ImVec2 b(startX + width, a.y + h);
			drawList->AddRectFilled(a, b, LabUi::Field(windowAlpha), h * 0.5f);
			const float fraction = limit > 0u ? (std::min)(1.0f, static_cast<float>(value) / static_cast<float>(limit)) : 0.0f;
			if (fraction > 0.0f)
			{
				// At least a round dot, so a small value still shows.
				const float fillW = (std::max)(h, width * fraction);
				drawList->AddRectFilled(a, ImVec2(a.x + fillW, b.y), on, h * 0.5f);
			}
		};
		float leftEnd = counterPos.x;
		if (showDemotionCounter)
		{
			const bool nextLossMayDemote = renderedDisplay.demotionCounter + 1u >= renderedDisplay.demotionCounterLimit;
			const std::string label = L("Demotion");
			drawList->AddText(counterPos, nextLossMayDemote ? ImGui::GetColorU32(g_rankedOverlayTuning.lpLossColor) : LabUi::Faint(windowAlpha), label.c_str());
			const float pipsX = counterPos.x + ImGui::CalcTextSize(label.c_str()).x + 6.0f * em;
			const ImU32 lossColour = ImGui::GetColorU32(g_rankedOverlayTuning.lpLossColor);
			float pipsW = 0.0f;
			if (renderedDisplay.demotionCounterLimit <= kMaxPips)
			{
				pipsW = drawPips(pipsX, renderedDisplay.demotionCounter, renderedDisplay.demotionCounterLimit, lossColour);
			}
			else
			{
				const std::string numbers = FormatLpThousands(renderedDisplay.demotionCounter) + " / " + FormatLpThousands(renderedDisplay.demotionCounterLimit);
				const float barW = 60.0f * em;
				drawCounterBar(pipsX, barW, renderedDisplay.demotionCounter, renderedDisplay.demotionCounterLimit, lossColour);
				drawList->AddText(ImVec2(pipsX + barW + 6.0f * em, counterPos.y), LabUi::Soft(windowAlpha), numbers.c_str());
				pipsW = barW + 6.0f * em + ImGui::CalcTextSize(numbers.c_str()).x;
			}
			if (demotionDelta != 0 && demotionDeltaAlpha > 0.0f)
			{
				char buffer[32] = {};
				std::snprintf(buffer, sizeof(buffer), "%+d", demotionDelta);
				const ImVec4& base = demotionDelta > 0 ? g_rankedOverlayTuning.lpLossColor : g_rankedOverlayTuning.lpGainColor;
				DrawBoldText(drawList, ImVec2(pipsX + pipsW + 6.0f * em, counterPos.y),
					ImGui::ColorConvertFloat4ToU32(ImVec4(base.x, base.y, base.z, demotionDeltaAlpha * windowAlpha)), buffer);
			}
			ImGui::SetCursorScreenPos(counterPos);
			ImGui::InvisibleButton("##rp_demotion", ImVec2(pipsX + pipsW - counterPos.x, lineH));
			LabUi::ItemTip(FormatText(L("Demotion %u/%u").c_str(), renderedDisplay.demotionCounter, renderedDisplay.demotionCounterLimit).c_str());
			leftEnd = pipsX + pipsW + 40.0f * em;   // room for the fading change
		}
		if (showPromotionCounter)
		{
			const std::string label = L("Promotion");
			const float labelW = ImGui::CalcTextSize(label.c_str()).x;
			const ImU32 gainColour = ImGui::GetColorU32(g_rankedOverlayTuning.lpGainColor);
			const float right = counterPos.x + fullWidth;
			float labelX = 0.0f;
			if (renderedDisplay.promotionCounterLimit <= kMaxPips)
			{
				const float pipsX = right - pipsWidth(renderedDisplay.promotionCounterLimit);
				labelX = pipsX - 6.0f * em - labelW;
				drawPips(pipsX, renderedDisplay.promotionCounter, renderedDisplay.promotionCounterLimit, gainColour);
			}
			else
			{
				// The bar takes what the line has left between the demotion counter and the
				// numbers, within sensible bounds.
				const std::string numbers = FormatLpThousands(renderedDisplay.promotionCounter) + " / " + FormatLpThousands(renderedDisplay.promotionCounterLimit);
				const float numbersW = ImGui::CalcTextSize(numbers.c_str()).x;
				const float spare = right - leftEnd - numbersW - labelW - 12.0f * em;
				const float barW = (std::max)(40.0f * em, (std::min)(140.0f * em, spare));
				const float numbersX = right - numbersW;
				const float barX = numbersX - 6.0f * em - barW;
				labelX = barX - 6.0f * em - labelW;
				drawCounterBar(barX, barW, renderedDisplay.promotionCounter, renderedDisplay.promotionCounterLimit, gainColour);
				drawList->AddText(ImVec2(numbersX, counterPos.y), LabUi::Soft(windowAlpha), numbers.c_str());
			}
			drawList->AddText(ImVec2(labelX, counterPos.y), LabUi::Faint(windowAlpha), label.c_str());
			if (promotionDelta != 0 && promotionDeltaAlpha > 0.0f)
			{
				char buffer[32] = {};
				std::snprintf(buffer, sizeof(buffer), "%+d", promotionDelta);
				const ImVec4& base = promotionDelta > 0 ? g_rankedOverlayTuning.lpGainColor : g_rankedOverlayTuning.lpLossColor;
				DrawBoldText(drawList, ImVec2(labelX - 6.0f * em - ImGui::CalcTextSize(buffer).x, counterPos.y),
					ImGui::ColorConvertFloat4ToU32(ImVec4(base.x, base.y, base.z, promotionDeltaAlpha * windowAlpha)), buffer);
			}
			ImGui::SetCursorScreenPos(ImVec2(labelX, counterPos.y));
			ImGui::InvisibleButton("##rp_promotion", ImVec2(right - labelX, lineH));
			LabUi::ItemTip(FormatText(L("Promotion %u/%u").c_str(), renderedDisplay.promotionCounter, renderedDisplay.promotionCounterLimit).c_str());
		}
		ImGui::SetCursorScreenPos(ImVec2(counterPos.x, counterPos.y + lineH));
		ImGui::Dummy(ImVec2(fullWidth, 0.0f));
	}
	// The height the window needs for all of this (next frame's size constraint).
	s_rankedProgressContentHeight = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ImGui::GetCurrentWindow()->WindowPadding.y;

	g_rankedProgressAnimationSnapshot.characterId = renderedDisplay.characterId;
	g_rankedProgressAnimationSnapshot.displayedRank = renderedDisplay.visibleRank;
	g_rankedProgressAnimationSnapshot.displayedLp = renderedDisplay.currentLp;
	g_rankedProgressAnimationSnapshot.displayedThreshold = renderedDisplay.nextThreshold;
	g_rankedProgressAnimationSnapshot.displayedProgress = renderedDisplay.progress;
	g_rankedProgressAnimationSnapshot.displayedDelta = renderedDelta;
	g_rankedProgressAnimationSnapshot.deltaAlpha = deltaAlpha;
	g_rankedProgressAnimationSnapshot.phase = animationPhase;
	look.reset();
	Seasonal::WindowFront();
	ImGui::End();
	ImGui::PopStyleVar();
	if (!s_rankedProgressWindowOpen)
	{
		Settings::settingsIni.showRankedProgress = false;
		Settings::changeSetting("ShowRankedProgress", "0");
		g_manualRankedProgressOpen = false;
	}
	// Force a fresh opponent leaderboard lookup once per finished match (not just at
	// end-of-set), so a mid-set rank-up is reflected instead of showing the stale
	// pre-set rank for the rest of the set. RequestOpponentEntry() still throttles
	// this to one Steam call every 5s, so this can't reintroduce per-frame lag.
	const bool matchUploadCompletedThisCycle = inPostMatchRematch &&
		g_rankedUploadCompletionSerial > g_uploadSerialAtMatchEntry;
	DrawRankedPredictionWindow(renderedDisplay, currentGameState, networkState, victoryStep, rankedEntryActive, inMatch, rankedRematchScreen, s_sawState58ThisVictoryCycle, matchUploadCompletedThisCycle);
	DrawRankedGlobalDialogs();
}

// ---- "Steam uploads" dialog ----
namespace
{
	struct PersistedProfileView
	{
		bool valid = false;
		uint64_t serial = 0;
		SYSTEMTIME when = {};
		ULONGLONG whenTickMs = 0;
		RankedProgressOverlaySnapshot ranked;
		bool haveRanked = false;
		bool haveNetColor = false;
		uint8_t netColor = 0;
		uint8_t netCounter = 0;
	};

	PersistedProfileView g_persistedView;
	RankedProgressOverlaySnapshot g_lastLiveRanked;
	bool g_haveLastLiveRanked = false;
	bool g_steamUploadsOpenRequested = false;

	// The ranked overlay is only "active" on the ranked screens, but the write
	// that persists a match lands while the player is on exactly those screens,
	// so remembering the last active snapshot every frame and copying it at
	// write time gives the values the server received.
	void TrackLiveRankedForPersistView()
	{
		RankedProgressOverlaySnapshot live{};
		if (CaptureRankedProgressOverlaySnapshot(&live) && live.active)
		{
			g_lastLiveRanked = live;
			g_haveLastLiveRanked = true;
		}
	}

	void RefreshPersistedProfileView()
	{
		ProfilePersistState persist{};
		NetworkStallDiagnostics::GetProfilePersistState(&persist);
		if (persist.serial == 0 || persist.serial == g_persistedView.serial)
		{
			return;
		}
		g_persistedView.valid = true;
		g_persistedView.serial = persist.serial;
		g_persistedView.when = persist.whenLocal;
		g_persistedView.whenTickMs = persist.whenTickMs;
		g_persistedView.haveRanked = g_haveLastLiveRanked;
		if (g_haveLastLiveRanked)
		{
			g_persistedView.ranked = g_lastLiveRanked;
		}
		g_persistedView.haveNetColor =
			CaptureLocalNetworkSquareValues(&g_persistedView.netColor, &g_persistedView.netCounter);
	}

	void DrawPersistRow(const char* label, const std::string& saved, const std::string& now, bool differs)
	{
		ImGui::TableNextRow();
		ImGui::TableSetColumnIndex(0);
		ImGui::TextUnformatted(label);
		ImGui::TableSetColumnIndex(1);
		ImGui::TextUnformatted(saved.c_str());
		ImGui::TableSetColumnIndex(2);
		if (differs)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.2f, 1.0f), "%s", now.c_str());
		}
		else
		{
			ImGui::TextUnformatted(now.c_str());
		}
	}

	// 2026-09-26 crash fix. GetRankDisplayName only names AUTH and the special
	// ranks 36-42; for every ordinary rank 1-35 it returns nullptr, and
	// std::string(nullptr) reads address 0 -- exactly the access violation in
	// Crash_20260926_162733 (ecx=0, eax=0, read at 0x00000000, first frame in
	// the dialog). FormatVisibleRankLabel is the file's own null-safe wrapper
	// and falls back to "LV%u"; use it, and never hand a raw pointer to
	// std::string here again.
	//
	// 2026-09-26 off-by-one: CaptureRankedProgressOverlaySnapshot already
	// stores the VISIBLE rank in currentRank (it converts at the end of the
	// capture), so converting again here showed LV35 as 36 = "Leader".
	std::string FormatRankForPersistView(const RankedProgressOverlaySnapshot& s)
	{
		std::string label = FormatVisibleRankLabel(s.currentRank, s.isUnranked);
		if (label.empty())
		{
			label = "?";
		}
		return label;
	}
}

void RequestSteamUploadsDialog()
{
	g_steamUploadsOpenRequested = true;
}

void DrawSteamUploadsDialog()
{
	// Several windows host this; draw at most once per frame.
	static int s_lastFrame = -1;
	const int frame = ImGui::GetFrameCount();
	if (frame == s_lastFrame)
	{
		return;
	}
	s_lastFrame = frame;

	TrackLiveRankedForPersistView();
	RefreshPersistedProfileView();
	if (g_devUploadsMode > 0)
	{
		// Developer preview (dev.steamuploads): 1 nothing yet, 2 in sync, 3 unsaved progress.
		g_persistedView = PersistedProfileView{};
		if (g_devUploadsMode >= 2)
		{
			g_persistedView.valid = true;
			g_persistedView.serial = ~0ull;
			GetLocalTime(&g_persistedView.when);
			g_persistedView.whenTickMs = GetTickCount64() - 154000ULL;
			g_persistedView.haveRanked = true;
			g_persistedView.ranked.active = true;
			g_persistedView.ranked.isUnranked = false;
			g_persistedView.ranked.currentRank = 24;
			g_persistedView.ranked.currentLp = 41250;
			g_persistedView.ranked.earnedPoints = 212;
			g_persistedView.ranked.totalPoints = 377;
			g_persistedView.haveNetColor = true;
			g_persistedView.netColor = 3;
			g_persistedView.netCounter = 54;
			g_lastLiveRanked = g_persistedView.ranked;
			if (g_devUploadsMode == 3)
			{
				g_lastLiveRanked.currentRank = 25;
				g_lastLiveRanked.currentLp = 42630;
				g_lastLiveRanked.earnedPoints = 214;
				g_lastLiveRanked.totalPoints = 380;
			}
			g_haveLastLiveRanked = true;
		}
	}

	const std::string title = L("Last saved to the server###SteamUploadsDialog");
	if (g_steamUploadsOpenRequested)
	{
		ImGui::OpenPopup(title.c_str());
		g_steamUploadsOpenRequested = false;
	}

	// Centred and sized to its content every frame, like the Jukebox's dialogs (it used to open
	// off-centre: a pivot-centred window whose size was not known yet on its first frame).
	const float em = LabUi::Em();
	const ImVec2 displaySize = ImGui::GetIO().DisplaySize;
	if (displaySize.x > 0.0f && displaySize.y > 0.0f)
	{
		ImGui::SetNextWindowPos(ImVec2(displaySize.x * 0.5f, displaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	}
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 0.0f), ImGuiCond_Always);
	// Solid, whatever the overlay's see-through setting (the Jukebox's dialogs do the same).
	ImVec4 solid = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	solid.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_PopupBg, solid);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	if (!ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse))
	{
		ImGui::PopStyleVar();
		ImGui::PopStyleColor();
		return;
	}
	bool close = false;
	{
		LabUi::Scope look;
		ImDrawList* const draw = ImGui::GetWindowDrawList();

		// ---- Head: what this is, when it last happened, and a close button.
		const bool haveSync = g_persistedView.valid;
		const ULONGLONG agoMs = haveSync ? GetTickCount64() - g_persistedView.whenTickMs : 0;
		const unsigned agoMin = static_cast<unsigned>(agoMs / 60000ULL);
		const unsigned agoSec = static_cast<unsigned>((agoMs / 1000ULL) % 60ULL);
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float s = 32.0f * em;
			draw->AddCircleFilled(ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.5f, LabUi::Field(), 32);
			LabUi::DrawIcon(draw, LabUi::Icon_Upload, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), 15.0f * em, LabUi::Soft());
			ImGui::Dummy(ImVec2(s, s));
			ImGui::SameLine(0.0f, 10.0f * em);
			ImGui::BeginGroup();
			ImGui::TextUnformatted(L("Last saved to the server").c_str());
			if (haveSync)
			{
				ImGui::TextDisabled("%02u:%02u:%02u  \xC2\xB7  %u min %02u s %s",
					g_persistedView.when.wHour, g_persistedView.when.wMinute, g_persistedView.when.wSecond,
					agoMin, agoSec, L("ago").c_str());
			}
			else
			{
				ImGui::TextDisabled("%s", L("Nothing has been uploaded yet this session.").c_str());
			}
			ImGui::EndGroup();
			const float side = ImGui::GetFrameHeight();
			LabUi::SameLineRight(side);
			if (LabUi::IconButton("##su_close", LabUi::Icon_Close, side, LabUi::Soft(), L("Close").c_str(), false))
			{
				close = true;
			}
		}
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

		if (haveSync)
		{
			RankedProgressOverlaySnapshot live{};
			const bool haveLive = g_devUploadsMode == 0 && CaptureRankedProgressOverlaySnapshot(&live) && live.active;
			const RankedProgressOverlaySnapshot& saved = g_persistedView.ranked;
			const RankedProgressOverlaySnapshot& now = haveLive ? live : (g_haveLastLiveRanked ? g_lastLiveRanked : saved);

			uint8_t liveColor = 0, liveCounter = 0;
			const bool haveLiveNet = CaptureLocalNetworkSquareValues(&liveColor, &liveCounter);

			const bool rankedInSync = !g_persistedView.haveRanked ||
				(saved.currentRank == now.currentRank && saved.isUnranked == now.isUnranked &&
				 saved.currentLp == now.currentLp && saved.earnedPoints == now.earnedPoints &&
				 saved.totalPoints == now.totalPoints);
			const bool netInSync = !g_persistedView.haveNetColor || !haveLiveNet ||
				(g_persistedView.netColor == liveColor && g_persistedView.netCounter == liveCounter);

			// ---- The verdict, as a strip in its colour.
			const bool inSync = rankedInSync && netInSync;
			LabUi::BeginBanner("##su_verdict", inSync ? LabUi::Good(0.14f) : LabUi::Gold(0.14f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(inSync ? LabUi::Good() : LabUi::Gold()));
			ImGui::TextUnformatted(inSync ? L("Steam has your current state.").c_str() : L("Some progress is not saved yet").c_str());
			ImGui::PopStyleColor();
			if (!inSync)
			{
				if (g_persistedView.haveRanked)
				{
					const long long dLp = static_cast<long long>(now.currentLp) - static_cast<long long>(saved.currentLp);
					const long long dWins = static_cast<long long>(now.earnedPoints) - static_cast<long long>(saved.earnedPoints);
					const long long dMatches = static_cast<long long>(now.totalPoints) - static_cast<long long>(saved.totalPoints);
					if (dLp != 0 || dWins != 0 || dMatches != 0)
					{
						ImGui::Text("%+lld LP, %+lld %s, %+lld %s", dLp, dWins, L("Wins").c_str(), dMatches, L("Matches").c_str());
					}
				}
				LabUi::Hint(L("This is what the server currently has. Anything beyond it is lost if the game closes now.").c_str());
			}
			LabUi::EndBanner();
			ImGui::Dummy(ImVec2(1.0f, 2.0f * em));

			// ---- Rank: what the server has, and (when different) what you have now.
			if (g_persistedView.haveRanked)
			{
				LabUi::BeginCard("##su_rank");
				const float col1 = 80.0f * em;
				const float col2 = (ImGui::GetContentRegionAvail().x - col1) * 0.5f;
				const float lineH = ImGui::GetTextLineHeight();
				auto row = [&](const char* label, const std::string& savedText, const std::string& nowText, bool differs, bool header)
				{
					const ImVec2 p = ImGui::GetCursorScreenPos();
					ImDrawList* const cardDraw = ImGui::GetWindowDrawList();
					cardDraw->AddText(p, header ? LabUi::Faint() : LabUi::Faint(), label);
					cardDraw->AddText(ImVec2(p.x + col1, p.y), header ? LabUi::Faint() : LabUi::Text(), savedText.c_str());
					if (!rankedInSync)
					{
						cardDraw->AddText(ImVec2(p.x + col1 + col2, p.y), header ? LabUi::Faint() : (differs ? LabUi::Gold() : LabUi::Text()), nowText.c_str());
					}
					ImGui::Dummy(ImVec2(1.0f, lineH));
				};
				if (!rankedInSync)
				{
					row("", L("On the server"), L("Right now"), false, true);
				}
				row(L("Rank").c_str(), FormatRankForPersistView(saved), FormatRankForPersistView(now),
					saved.currentRank != now.currentRank || saved.isUnranked != now.isUnranked, false);
				row(L("LP").c_str(), FormatLpThousands(saved.currentLp), FormatLpThousands(now.currentLp), saved.currentLp != now.currentLp, false);
				row(L("Wins").c_str(), std::to_string(saved.earnedPoints), std::to_string(now.earnedPoints), saved.earnedPoints != now.earnedPoints, false);
				row(L("Matches").c_str(), std::to_string(saved.totalPoints), std::to_string(now.totalPoints), saved.totalPoints != now.totalPoints, false);
				LabUi::EndCard();
			}

			// ---- Net colour: the square the server has (and the live one when it moved).
			if (g_persistedView.haveNetColor)
			{
				LabUi::BeginCard("##su_net");
				LabUi::CardTitle(L("Net colour").c_str(), netInSync ? nullptr : L("Saved on the server").c_str());
				DrawNetworkSquareColorForValues(g_persistedView.netColor, g_persistedView.netCounter, 1.0f);
				if (!netInSync)
				{
					ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
					ImGui::TextDisabled("%s", L("As of right now").c_str());
					DrawNetworkSquareColorForValues(liveColor, liveCounter, 1.0f);
				}
				LabUi::EndCard();
			}
		}

		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
		const std::string closeLabel = L("Close");
		LabUi::SameLineRight(ImGui::CalcTextSize(closeLabel.c_str()).x + 16.0f * em);
		if (LabUi::Button(closeLabel.c_str(), true) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		{
			close = true;
		}
	}
	if (close)
	{
		if (g_devUploadsMode > 0)
		{
			g_devUploadsMode = 0;
			g_persistedView = PersistedProfileView{};
			g_haveLastLiveRanked = false;
		}
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
}
