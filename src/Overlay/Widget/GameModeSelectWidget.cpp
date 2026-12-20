#include "GameModeSelectWidget.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Network/RoomManager.h"
#include "Overlay/Widget/LabUi.h"

#include <imgui.h>

void GameModeSelectWidget()
{
	ImGui::BeginGroup();

ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 5.0f);
ImGui::BeginChild("GameModeSelection", ImVec2(200, 210), true);

ImGui::TextUnformatted(Messages.Select_game_mode());
	for (int i = 0; i < g_interfaces.pGameModeManager->GetGameModesCount(); i++)
	{
		std::string gameModeName = g_interfaces.pGameModeManager->GetGameModeName((CustomGameMode)i);
		std::string gameModeDesc = g_interfaces.pGameModeManager->GetGameModeDesc((CustomGameMode)i);

		if (ImGui::RadioButton(gameModeName.c_str(), (int*)&g_interfaces.pGameModeManager->GetActiveGameModeRef(), i))
		{
			if (g_interfaces.pRoomManager->IsRoomFunctional())
			{
				g_interfaces.pOnlineGameModeManager->SetThisPlayerGameMode(g_interfaces.pGameModeManager->GetActiveGameMode());
				g_interfaces.pOnlineGameModeManager->SendGameModePacket();
			}
		}

		if (ImGui::IsItemHovered() && !gameModeDesc.empty())
		{
			ImGui::BeginTooltip();
			ImGui::TextUnformatted(gameModeDesc.c_str());
			ImGui::EndTooltip();
		}
	}

	ImGui::EndChild();
	ImGui::PopStyleVar();

	ImGui::EndGroup();
}

std::string ActiveGameModeName()
{
	const bool online = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
	return online
		? g_interfaces.pGameModeManager->GetGameModeName(g_interfaces.pOnlineGameModeManager->GetSettledGameModeChoice())
		: g_interfaces.pGameModeManager->GetCurrentGameModeName();
}

void GameModeChipsWidget()
{
	const bool inMatchFlow = isInMatch() || isOnVersusScreen() || isOnCharacterSelectionScreen();
	const bool online = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
	const bool spectator = online && g_interfaces.pRoomManager->IsThisPlayerSpectator();
	const bool selectable = inMatchFlow && isGameModeSelectorEnabledInCurrentState() && !spectator;

	if (selectable)
	{
		LabUi::BeginChips();
		int& current = (int&)g_interfaces.pGameModeManager->GetActiveGameModeRef();
		for (int i = 0; i < g_interfaces.pGameModeManager->GetGameModesCount(); ++i)
		{
			const std::string name = g_interfaces.pGameModeManager->GetGameModeName((CustomGameMode)i);
			const std::string desc = g_interfaces.pGameModeManager->GetGameModeDesc((CustomGameMode)i);
			ImGui::PushID(i);
			if (LabUi::Chip(name.c_str(), current == i, desc.empty() ? L("The game as it ships.").c_str() : desc.c_str()))
			{
				current = i;
				if (online)
				{
					g_interfaces.pOnlineGameModeManager->SetThisPlayerGameMode(g_interfaces.pGameModeManager->GetActiveGameMode());
					g_interfaces.pOnlineGameModeManager->SendGameModePacket();
				}
			}
			ImGui::PopID();
		}
	}
	else
	{
		ImGui::BeginDisabled(!inMatchFlow);
		LabUi::Hint(spectator ? L("Spectators cannot change the game mode.").c_str()
			: L("Change it at character select. Hover a mode there to see its rules.").c_str());
		ImGui::EndDisabled();
	}

	// Online at character select: what the other side picked (both sides, for a spectator).
	if (online && isOnCharacterSelectionScreen())
	{
		const std::string p1 = g_interfaces.pGameModeManager->GetGameModeName(g_interfaces.pOnlineGameModeManager->GetPlayer1GameModeChoice());
		const std::string p2 = g_interfaces.pGameModeManager->GetGameModeName(g_interfaces.pOnlineGameModeManager->GetPlayer2GameModeChoice());
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		if (spectator)
		{
			ImGui::TextUnformatted(FormatText(L("Player 1 picked %s, Player 2 picked %s.").c_str(), p1.c_str(), p2.c_str()).c_str());
		}
		else
		{
			const std::string& theirs = g_interfaces.pRoomManager->GetThisPlayerMatchPlayerIndex() ? p1 : p2;
			ImGui::TextUnformatted(FormatText(L("Opponent picked %s. Your pick is sent to them.").c_str(), theirs.c_str()).c_str());
		}
		ImGui::PopStyleColor();
	}
}
