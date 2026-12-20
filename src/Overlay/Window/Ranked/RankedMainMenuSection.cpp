#include "RankedMainMenuSection.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

namespace RankedUi
{
	namespace
	{
		void Toggle(const char* id, bool& setting, const char* iniKey, const std::string& name, const std::string& desc, const std::string& tip)
		{
			bool value = setting;
			if (LabUi::OptionSwitch(id, &value, name.c_str(), desc.c_str(), tip.c_str(), 100.0f * LabUi::Em()))
			{
				setting = value;
				Settings::changeSetting(iniKey, value ? "1" : "0");
			}
		}
	}

	// The four ranked switches, as rows of the Online page's Ranked card. The windows they used
	// to sit with are tiles at the top of that page now (OpenRankedFromMainMenu).
	void DrawMainMenuToggles()
	{
		Toggle("##ranked_progress", Settings::settingsIni.showRankedProgress, "ShowRankedProgress",
			L("Progress"), L("a window during ranked"),
			L("Shows a movable ranked progress window during ranked character select, ranked menu flow, and after a successful ranked LP upload."));
		Toggle("##square_progress", Settings::settingsIni.showSquareColorProgress, "ShowSquareColorProgress",
			L("Square colour"), L("progress in network mode"),
			L("Shows a movable network square color progress window while inside network mode."));
		Toggle("##ranked_prediction", Settings::settingsIni.showRankedPrediction, "ShowRankedPrediction",
			L("Prediction"), L("win/loss LP before a match"),
			L("Shows win/loss ranked outcome predictions during ranked match confirmation and ranked rematch screens when opponent rank data is available."));
		Toggle("##ranked_list_tools", Settings::settingsIni.showRankedListFilterWindow, "ShowRankedListFilterWindow",
			L("List tools"), L("sort, filter and hide players"),
			L("Automatically opens a window while the ranked search list is on screen, holding the connection filter toggle, list sorting, and the list of hidden players. Closing that window is the same as unchecking this."));
	}
}
