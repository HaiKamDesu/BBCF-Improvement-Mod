#include "Game/gamestates.h"
#include "FrameAdvantage.h"
#include "FrameAdvantageWindow.h"
#include "Overlay/imgui_utils.h"
#include "Core/Localization.h"
#include "Core/Settings.h"

#include <algorithm>
#include <string>

// The F1 "Frame data" section's advantage and gaps when the frame bar is off: the small
// two-column Frame advantage window from before 9.0 (Karren 12-23 asked for it back). With
// the bar on, the same numbers are a column at the bar's right end instead (FrameHistoryWindow).
bool FrameAdvantageWindow::Wanted()
{
    return !Settings::settingsIni.frameHistoryEnabled
        && (Settings::settingsIni.frameDataShowAdvantage || Settings::settingsIni.frameDataShowGaps);
}

bool FrameAdvantageWindow::HasMatchToReportOn()
{
    return isFrameAdvantageEnabledInCurrentState()
        && !g_interfaces.player1.IsCharDataNullPtr()
        && !g_interfaces.player2.IsCharDataNullPtr();
}

bool FrameAdvantageWindow::WantsMouseCursor() const
{
    return m_windowOpen && HasMatchToReportOn();
}

void FrameAdvantageWindow::Update()
{
    // Follows the settings every frame: the F1 page, the Settings window and the frame bar's
    // close button all write them, and none of them has to reach this window.
    m_windowOpen = Wanted();
    if (!m_windowOpen || !HasMatchToReportOn())
        return;

    // Where it opens the first time (menus.ini keeps wherever it is moved to after that):
    // Kam's own placement at 1920x1080, as a fraction of the game window so it lands in the
    // same spot at any resolution. It sizes itself to what it shows.
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(display.x * (886.0f / 1920.0f), display.y * (444.0f / 1080.0f)), ImGuiCond_FirstUseEver);

    IWindow::Update();
}

void FrameAdvantageWindow::Draw()
{
    computeFramedataInteractions();

    const bool showAdv = Settings::settingsIni.frameDataShowAdvantage;
    const bool showGap = Settings::settingsIni.frameDataShowGaps;
    const ImVec4 white(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 red(1.0f, 0.0f, 0.0f, 1.0f);
    const ImVec4 green(0.0f, 1.0f, 0.0f, 1.0f);
    const int adv = playersInteraction.frameAdvantageToDisplay;

    // Two fixed-width columns, so the window keeps its size as the numbers change (it resizes
    // itself to the content, and "-12" is wider than "3").
    const float colW = (std::max)(ImGui::CalcTextSize(Messages.Player_1()).x,
        ImGui::CalcTextSize((std::string(Messages.Advantage()) + " -88").c_str()).x) + 12.0f;
    if (!ImGui::BeginTable("##frame_adv", 2, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit))
        return;
    ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, colW);
    ImGui::TableSetupColumn("##p2", ImGuiTableColumnFlags_WidthFixed, colW);
    for (int pl = 0; pl < 2; ++pl)
    {
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(pl == 0 ? Messages.Player_1() : Messages.Player_2());
        if (showGap)
        {
            const int gap = pl == 0 ? playersInteraction.p1GapDisplay : playersInteraction.p2GapDisplay;
            ImGui::TextUnformatted(Messages.Gap());
            ImGui::SameLine();
            ImGui::TextUnformatted(gap != -1 ? std::to_string(gap).c_str() : "");
        }
        if (showAdv)
        {
            const int a = pl == 0 ? adv : -adv;
            std::string str = std::to_string(a);
            if (a > 0)
                str = "+" + str;
            ImGui::TextUnformatted(Messages.Advantage());
            ImGui::SameLine();
            ImGui::TextColored(a > 0 ? green : a < 0 ? red : white, "%s", str.c_str());
        }
    }
    ImGui::EndTable();
}
