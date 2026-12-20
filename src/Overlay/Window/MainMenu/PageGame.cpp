#include "MainMenuPages.h"

#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/GameModeSelectWidget.h"
#include "Overlay/Widget/StageSelectWidget.h"
#include "Overlay/Widget/MusicSelectWidget.h"
#include "Audio/MusicCatalog.h"

#include "imgui.h"


// The Game page in the redesigned look (2026-12-13, after the Training dashboard): a card per
// thing, each saying in its header where it works instead of being replaced by a grey sentence.
namespace MainMenu
{
	namespace
	{
		// The two half-width cards fit their content like every other card on the page (a fixed
		// height left the hint touching the bottom edge, 2026-12-18). Each measures its own
		// content; both are then held to the taller of the two from last frame, so the pair keeps
		// one height whatever the font or a wrapped hint does.
		float g_pairContent[2] = { 0.0f, 0.0f };

		void BeginPairCard(const char* id, float width)
		{
			const float tallest = (std::max)(g_pairContent[0], g_pairContent[1]);
			if (tallest > 0.0f)
				ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, tallest), ImVec2(FLT_MAX, FLT_MAX));
			LabUi::BeginCard(id, width);
		}

		void EndPairCard(int index)
		{
			// The content's own height: where the next line would start, less the gap before it,
			// plus the padding below.
			g_pairContent[index] = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y;
			LabUi::EndCard();
		}

		void DrawMoneyCard(float width)
		{
			const float em = LabUi::Em();
			Anchor(Game_Money);
			const bool ready = g_gameVals.pGameMoney != nullptr;
			BeginPairCard("##money", width);
			LabUi::CardTitle(L("Player money").c_str(), ready ? nullptr : L("once the save loads").c_str());
			ImGui::BeginDisabled(!ready);
			int placeholder = 0;
			ImGui::SetNextItemWidth(120.0f * em);
			ImGui::InputInt("##money", ready ? g_gameVals.pGameMoney : &placeholder, 0, 0);
			LabUi::ItemTip(Messages.Player_money_tooltip());
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("P$");
			ImGui::EndDisabled();
			LabUi::Hint(L("Type a new amount.").c_str());
			EndPairCard(0);
		}

		void DrawHudCard(float width)
		{
			const float em = LabUi::Em();
			Anchor(Game_Hud);
			const bool ready = isInMatch() && g_gameVals.pIsHUDHidden;
			BeginPairCard("##hud", width);
			// The hotkey sits at the right end of the title row, as on the Freeze & frame step card.
			LabUi::CardTitle(L("Game HUD").c_str(), ready ? nullptr : L("in a match").c_str());
			ImGui::BeginDisabled(!ready);
			const std::string key = HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_ToggleHud));
			LabUi::SameLineRight((std::max)(20.0f * em, ImGui::CalcTextSize(key.c_str()).x + 8.0f * em));
			LabUi::KeyTag(key.c_str());
			// One frame-high row like the money box beside it: the switch centred in it, the label
			// on the text baseline.
			bool placeholder = false;
			bool* hidden = ready ? (bool*)g_gameVals.pIsHUDHidden : &placeholder;
			const float rowY = ImGui::GetCursorPosY();
			const float switchH = 18.0f * em * (28.0f / 34.0f);
			ImGui::SetCursorPosY(rowY + (ImGui::GetFrameHeight() - switchH) * 0.5f);
			LabUi::Switch("##hide_hud", hidden, 28.0f / 34.0f);
			LabUi::ItemTip(Messages.Hide_HUD_tooltip());
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::SetCursorPosY(rowY);
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(L("Hide it").c_str());
			// The row is one frame high, as the money box is: ImGui counted it from the
			// lowered switch, which pushed the hint below lower than the money card's.
			ImGui::SetCursorPosY(rowY + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y);
			ImGui::EndDisabled();
			LabUi::Hint(L("For clean clips.").c_str());
			EndPairCard(1);
		}

		void DrawModeCard()
		{
			Anchor(Game_Mode);
			const bool inMatchFlow = isInMatch() || isOnVersusScreen() || isOnCharacterSelectionScreen();
			LabUi::BeginCard("##mode");
			LabUi::CardTitle(L("Game mode").c_str(), inMatchFlow ? nullptr : L("from character select on").c_str());
			if (inMatchFlow)
			{
				const std::string playing = FormatText(L("Playing: %s").c_str(), ActiveGameModeName().c_str());
				LabUi::SameLineRight(ImGui::CalcTextSize(playing.c_str()).x);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", playing.c_str());
			}
			GameModeChipsWidget();
			LabUi::EndCard();
		}

		void DrawStageCard()
		{
			Anchor(Game_Stage);
			const bool ready = isStageSelectorEnabledInCurrentState()
				&& g_gameVals.stageSelect_X != nullptr && g_gameVals.stageSelect_Y != nullptr;
			LabUi::BeginCard("##stage");
			LabUi::CardTitle(L("Stage").c_str(), ready ? nullptr : L("picked at character select").c_str());
			if (ready)
				StageSelectWidget();   // picture, name, the searchable picker, Random
			else
				StageBrowseWidget();   // the default stage, and the stages to look through
			LabUi::EndCard();
		}
	}

	namespace
	{
		void DrawMusicCard()
		{
			const bool ready = MusicPickReady();
			LabUi::BeginCard("##music");
			LabUi::CardTitle(L("Music").c_str(), ready ? nullptr : L("at character select").c_str());
			if (ready)
				MusicSelectWidget();   // its CD and title, "Change music..." (the Jukebox's pick mode), the default star
			else
				LabUi::Hint(L("Pick the song here by name and picture, listen to it first, and star one to always start on it.").c_str());
			LabUi::EndCard();
		}
	}

	void DrawGamePage(const PageContext& ctx)
	{
		(void)ctx;
		LabUi::Scope look;
		const float em = LabUi::Em();
		const float gap = 6.0f * em;
		const float half = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;

		DrawMoneyCard(half);
		ImGui::SameLine(0.0f, gap);
		DrawHudCard(half);

		// The "Current match" heading is gone; the search still lands here.
		Anchor(Game_CurrentMatch);
		DrawModeCard();
		DrawStageCard();
		DrawMusicCard();
	}
}
