#include "LocalControllerOverrideDrawer.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/imgui_utils.h"

#include "Overlay/Widget/LabUi.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

namespace ControllerSettings
{
        void DrawLocalControllerOverride(ControllerOverrideManager& controllerManager, bool inDevelopmentFeaturesEnabled, bool steamInputLikely)
        {
                if (!inDevelopmentFeaturesEnabled && controllerManager.IsOverrideEnabled())
                {
                        controllerManager.SetOverrideEnabled(false);
                }

                if (!inDevelopmentFeaturesEnabled)
                {
                        return;
                }

                bool overrideEnabled = controllerManager.IsOverrideEnabled();
                if (steamInputLikely && overrideEnabled)
                {
                        controllerManager.SetOverrideEnabled(false);
                        overrideEnabled = false;
                }
                if (steamInputLikely)
                {
                        ImGui::BeginDisabled();
                }
                if (LabUi::OptionSwitch("##local_override", &overrideEnabled, Messages.Local_Controller_Override(), "", Messages.Controller_override_help()))
                {
                        controllerManager.SetOverrideEnabled(overrideEnabled);
                }

                bool showOverrideControls = overrideEnabled && !steamInputLikely;

                if (steamInputLikely)
                {
                        ImGui::EndDisabled();
                }

                if (!showOverrideControls)
                {
                        return;
                }

                const auto& devices = controllerManager.GetDevices();
                if (devices.empty())
                {
                        ImGui::TextDisabled(Messages.No_input_devices_detected());
                        return;
                }

                auto renderPlayerSelector = [&](const char* label, int playerIndex) {
                        GUID selection = controllerManager.GetPlayerSelection(playerIndex);
                        const ControllerDeviceInfo* selectedInfo = nullptr;
                        std::string preview = devices.front().name;
                        for (const auto& device : devices)
                        {
                                if (IsEqualGUID(device.guid, selection))
                                {
                                        preview = device.name;
                                        selectedInfo = &device;
                                        break;
                                }
                        }

                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(label);
                        ImGui::SameLine(130.0f * LabUi::Em());
                        ImGui::SetNextItemWidth(260.0f * LabUi::Em());
                        if (ImGui::BeginCombo((std::string("##") + label).c_str(), preview.c_str()))
                        {
                                for (const auto& device : devices)
                                {
                                        bool selected = IsEqualGUID(device.guid, selection);
                                        if (ImGui::Selectable(device.name.c_str(), selected))
                                        {
                                                controllerManager.SetPlayerSelection(playerIndex, device.guid);
                                                selection = device.guid;
                                                selectedInfo = &device;
                                        }

                                        if (selected)
                                        {
                                                ImGui::SetItemDefaultFocus();
                                        }
                                }

                                ImGui::EndCombo();
                        }

                        bool disableTest = (selectedInfo && selectedInfo->isKeyboard);
                        if (disableTest)
                        {
                                ImGui::BeginDisabled();
                        }

                        ImGui::SameLine(0.0f, 6.0f * LabUi::Em());
                        std::string testLabel = FormatText("%s##player%d", Messages.Test(), playerIndex + 1);
                        if (LabUi::Button(testLabel.c_str()))
                        {
                                controllerManager.OpenDeviceProperties(selection);
                        }

                        if (disableTest)
                        {
                                ImGui::EndDisabled();
                        }
                        };

                renderPlayerSelector(Messages.Player_1_Controller(), 0);
                renderPlayerSelector(Messages.Player_2_Controller(), 1);
        }
}
