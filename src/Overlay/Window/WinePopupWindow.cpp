#include "WinePopupWindow.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/StartupQuestionUi.h"
#include "Overlay/imgui_utils.h"

#include <imgui.h>

// The Wine/Proton controller tools question. Same rule as every start-up question: "Keep
// disabled" is selected when it opens and OK saves the selection. The body is shared with the
// setup wizard (SetupWizardWindow).

void WinePopupWindow::Save(int value)
{
    if (value == 0)
    {
        Settings::changeSetting("EnableControllerHooks", "0");
        Settings::settingsIni.EnableControllerHooks = 0;
        Settings::changeSetting("ForceEnableControllerSettingHooks", "0");
        Settings::settingsIni.ForceEnableControllerSettingHooks = 0;
    }
    else
    {
        // The force flag, not EnableControllerHooks. Turning the plain setting back on
        // achieved nothing: the startup gate rewrites it to 0 on the next Wine launch
        // before anything reads it, so "Enable anyway" quietly undid itself. The force
        // flag is the one that survives that gate and overrides the platform check on
        // its own - it is also, deliberately, the unsupported option.
        Settings::changeSetting("ForceEnableControllerSettingHooks", "1");
        Settings::settingsIni.ForceEnableControllerSettingHooks = 1;
    }

    // Both answers are final. Whichever the user picks, the prompt is done asking: it is the
    // same question with the same answer on every launch, and it was being asked on every
    // launch because nothing recorded that it had been answered.
    Settings::changeSetting("WineControllerPromptAnswered", "1");
    Settings::settingsIni.wineControllerPromptAnswered = 1;
}

const char* WinePopupWindow::AnswerName(int value)
{
    return value == 0 ? Messages.Keep_disabled() : Messages.Enable_anyway();
}

void WinePopupWindow::Update()
{
    if (!m_windowOpen)
    {
        m_selection = 0;
        return;
    }

    // The scalable way this asked for: one rule, in WindowContainer, that every exclusive
    // popup consults - including the update notifier, which this ad-hoc check never knew
    // about and which is the pairing that actually bit users.
    if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_WinePopup))
        return;

    BeforeDraw();
    Draw();
    AfterDraw();
}

void WinePopupWindow::DrawBody(int* selection)
{
    StartupUi::Heading(LabUi::Icon_Block, LabUi::Gold(), Messages.Wine_or_Proton_detected(),
        L("The mod's controller tools are off").c_str(), LabUi::Gold());
    StartupUi::Lead(Messages.Wine_Proton_detected_The_mod_turned_its_controller_tools_off_so_the_game_does_not_crash_at_startup_This_choice_is_remembered_you_can_change_it_later_under_Controller_in_the_mod_settings_Forcing_them_on_is_unsupported_and_applies_the_next_time_you_start_the_game());

    // Keeping them off is the safe answer, so it is the one selected.
    const StartupUi::Choice choices[] = {
        { LabUi::Icon_Block, LabUi::Good(), Messages.Keep_disabled(),
            L("Recommended. The game starts as it does without the mod's controller tools.").c_str(),
            L("Keep them off").c_str() },
        { LabUi::Icon_Keyboard, LabUi::Bad(), Messages.Enable_anyway(),
            L("Unsupported: the game may crash at startup. Applies the next time you start the game.").c_str(),
            L("Turn them on").c_str() },
    };
    StartupUi::Choices("##wine", choices, 2, selection);
}

void WinePopupWindow::Draw()
{
    LabUi::Scope look;
    if (!StartupUi::BeginDialog("##wine_popup", 580.0f))
        return;

    DrawBody(&m_selection);

    bool done = false;
    if (StartupUi::OkButton())
    {
        Save(m_selection);
        done = true;
    }
    StartupUi::EndDialog(done);
    if (done)
        Close();
}
