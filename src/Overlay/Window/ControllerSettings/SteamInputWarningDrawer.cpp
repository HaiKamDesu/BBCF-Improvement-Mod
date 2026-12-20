#include "SteamInputWarningDrawer.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Overlay/imgui_utils.h"

#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

namespace ControllerSettings
{
        void DrawSteamInputWarning(bool steamInputLikely, bool inDevelopmentFeaturesEnabled)
        {
                if (!inDevelopmentFeaturesEnabled)
                {
                        return;
                }

                static bool loggedSteamInputState = false;
                static bool lastSteamInputState = false;
                if (!loggedSteamInputState || lastSteamInputState != steamInputLikely)
                {
                        LOG(1, "MainWindow::DrawControllerSettingSection - steamInputLikely=%d\n", steamInputLikely ? 1 : 0);
                        loggedSteamInputState = true;
                        lastSteamInputState = steamInputLikely;
                }

                if (!steamInputLikely)
                {
                        return;
                }

                // A gold strip, as on the new controller page; the limits are its hover.
                LabUi::BeginBanner("##steam_input_legacy", LabUi::Gold(0.13f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
                ImGui::TextWrapped("%s", Messages.Steam_input_active_notice());
                ImGui::PopStyleColor();
                LabUi::EndBanner();
                LabUi::ItemTip(Messages.Steam_input_limitations());
        }
}
