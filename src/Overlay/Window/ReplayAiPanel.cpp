#include "ReplayAiPanel.h"

#include "Core/Localization.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/characters.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/WindowManager.h"
#include "Overlay/Window/ReplayAiWindow.h"

#include "imgui.h"

#include <cstdio>
#include <string>

namespace ReplayAiPanel
{
void DrawBody()
{
	auto* window = WindowManager::GetInstance().GetWindowContainer()->GetWindow<ReplayAiWindow>(WindowType_ReplayAi);
	if (window)
		window->DrawPanel();
}
}
