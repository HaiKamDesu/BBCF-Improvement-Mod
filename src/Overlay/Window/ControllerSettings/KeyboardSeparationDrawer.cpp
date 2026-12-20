#include "KeyboardSeparationDrawer.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Overlay/imgui_utils.h"

#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

namespace ControllerSettings
{
        void DrawKeyboardSeparation(ControllerOverrideManager& controllerManager)
        {
                bool controllerPositionSwapped = controllerManager.IsKeyboardControllerSeparated();
                if (LabUi::OptionSwitch("##swap_p1_controller", &controllerPositionSwapped, Messages.Swap_P1_Controller_to_P2(),
                        "", Messages.Controller_swap_hint()))
                {
                        controllerManager.SetControllerPosSwap(controllerPositionSwapped);
                        Settings::settingsIni.swapControllerPos = controllerPositionSwapped;
                }
        }
}
