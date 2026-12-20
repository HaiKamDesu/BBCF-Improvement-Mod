#include "ControllerRefreshDrawer.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Overlay/imgui_utils.h"

#include "Overlay/Widget/LabUi.h"

#include "imgui.h"
#include "imgui_internal.h"

namespace ControllerSettings
{
        void DrawControllerRefresh(ControllerOverrideManager& controllerManager, bool inDevelopmentFeaturesEnabled, bool steamInputLikely)
        {
                // One row, as on the new page's tools card: the automatic switch, then the buttons.
                const float em = LabUi::Em();
                bool autoRefreshEnabled = controllerManager.IsAutoRefreshEnabled();
                if (LabUi::OptionSwitch("##auto_refresh", &autoRefreshEnabled, Messages.Auto_refresh(), "", Messages.Auto_refresh_warning()))
                {
                        controllerManager.SetAutoRefreshEnabled(autoRefreshEnabled);
                        Settings::settingsIni.autoUpdateControllers = autoRefreshEnabled;
                        Settings::changeSetting("AutomaticallyUpdateControllers", autoRefreshEnabled ? "1" : "0");
                }
                if (LabUi::IconTextButton("##refresh_controllers", LabUi::Icon_Refresh, Messages.Refresh_controllers()))
                {
                        LOG(1, "MainWindow::DrawControllers - Refresh controllers clicked\n");
                        controllerManager.RefreshDevicesAndReinitializeGame();
                }
                LabUi::ItemTip(Messages.Controller_refresh_help());

                // Every step wraps: this row can hold three controls, and "Auto-refresh" is the
                // last of them, so on a narrow menu it was simply pushed off the right edge.
                if (inDevelopmentFeaturesEnabled)
                {
                        ImGui::SameLine(0.0f, 6.0f * em);
                        if (steamInputLikely)
                        {
                                ImGui::BeginDisabled();
                        }

                        if (LabUi::Button(Messages.Open_Joy_cpl()))
                        {
                                LOG(1, "MainWindow::DrawControllers - Joy.cpl clicked\n");
                                controllerManager.OpenControllerControlPanel();
                        }

                        if (steamInputLikely)
                        {
                                ImGui::EndDisabled();
                        }
                }

                if (inDevelopmentFeaturesEnabled)
                {
                        ImGui::SameLine(0.0f, 10.0f * em);
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextDisabled(Messages.STEAM_INPUT_s(), steamInputLikely ? Messages.ON() : Messages.OFF());
                }
        }
}
