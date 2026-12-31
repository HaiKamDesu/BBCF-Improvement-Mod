#include "ControllerSettingsSection.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/RuntimePlatform.h"
#include "Core/Settings.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Window/ControllerSettings/ControllerRefreshDrawer.h"
#include "Overlay/Window/ControllerSettings/KeyboardSeparationDrawer.h"
#include "Overlay/Window/ControllerSettings/LocalControllerOverrideDrawer.h"
#include "Overlay/Window/ControllerSettings/MultipleKeyboardOverrideDrawer.h"
#include "Overlay/Window/ControllerSettings/SteamInputWarningDrawer.h"
#include "Overlay/Window/ControllerSettings/LocalInputPanel.h"
#include "Input/LocalInputManager.h"
#include "Network/TestLink.h"

#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

namespace ControllerSettings
{
        void DrawSection()
        {
                const bool inDevelopmentFeaturesEnabled = Settings::settingsIni.enableInDevelopmentFeatures;
                bool controllerHooksEnabled = IsControllerHooksRuntimeAllowed();
#ifdef BBCF_DEV_TOOLS
                // "ctlsection.ui hooksoff 1|0": the page as it shows with the hooks disabled,
                // for screenshots of it (TestLink copies).
                static bool s_registered = false;
                static bool s_devHooksOff = false;
                if (!s_registered && TestLink::TestCopy())
                {
                        s_registered = true;
                        TestLink::RegisterCommand("ctlsection.ui", [](const std::string& args) { s_devHooksOff = args == "hooksoff 1"; });
                }
                if (s_devHooksOff)
                        controllerHooksEnabled = false;
#endif

                if (!controllerHooksEnabled)
                {
                        // A gold banner (2026-12-16 restyle): a mark, why the page is empty, and
                        // what can be done about it, faint under it.
                        const float em = LabUi::Em();
                        LabUi::BeginBanner("##hooks_disabled", LabUi::Gold(0.13f));
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        const float side = 30.0f * em;
                        ImDrawList* draw = ImGui::GetWindowDrawList();
                        draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Gold(0.22f), 32);
                        LabUi::DrawIcon(draw, LabUi::Icon_Block, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 15.0f * em, LabUi::Gold());
                        ImGui::Dummy(ImVec2(side, side));
                        ImGui::SameLine(0.0f, 10.0f * em);
                        ImGui::BeginGroup();
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
                        ImGui::TextWrapped("%s", Messages.Controller_hooks_are_disabled_because_EnableControllerHooks_is_set_to_0());
                        ImGui::PopStyleColor();
                        LabUi::Hint(Messages.This_might_have_been_set_manually_or_after_detecting_Wine_Proton());
                        LabUi::Hint(Messages.To_force_enable_these_hooks_set_ForceEnableControllerSettingHooks_to_1_at_your_own_risk());
                        ImGui::EndGroup();
                        LabUi::EndBanner();
                        return;
                }

                if (LocalInput::Manager::Get().IsActive())
                {
                        LocalInputPanel::Draw();
                        return;
                }

                auto& controllerManager = ControllerOverrideManager::GetInstance();
                controllerManager.TickAutoRefresh();
                const bool steamInputLikely = inDevelopmentFeaturesEnabled ? controllerManager.IsSteamInputLikelyActive() : false;

                // The older controller system (NewControllerSystem=0), in the page's cards:
                // keyboards, the developer device override, then refreshing.
                LabUi::Hint(L("The older controller system is on (NewControllerSystem=0 in Settings). Turn it back on there for the player cards, testing and per-device buttons.").c_str());
                DrawSteamInputWarning(steamInputLikely, inDevelopmentFeaturesEnabled);
                LabUi::BeginCard("##legacy_keyboards");
                LabUi::CardTitle(L("Keyboards").c_str());
                DrawKeyboardSeparation(controllerManager);
                DrawMultipleKeyboardOverride(controllerManager);
                LabUi::EndCard();
                if (inDevelopmentFeaturesEnabled)
                {
                        LabUi::BeginCard("##legacy_override");
                        LabUi::CardTitle(L("Controllers").c_str(), L("in development").c_str());
                        DrawLocalControllerOverride(controllerManager, inDevelopmentFeaturesEnabled, steamInputLikely);
                        LabUi::EndCard();
                }
                else
                {
                        DrawLocalControllerOverride(controllerManager, inDevelopmentFeaturesEnabled, steamInputLikely);
                }
                LabUi::BeginCard("##legacy_refresh");
                DrawControllerRefresh(controllerManager, inDevelopmentFeaturesEnabled, steamInputLikely);
                LabUi::EndCard();
        }
}
