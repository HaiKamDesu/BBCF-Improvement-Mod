#include "MainMenuPages.h"

#include "Core/HotkeyManager.h"
#include "Core/NativeFileDialog.h"
#include "Core/logger.h"
#include "Game/Playbacks/DummyActionManager.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/TrainingSide.h"
#include "Game/characters.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Game/TrainingTools.h"
#include "Game/TrainingDummyGuard.h"
#include <shellapi.h>
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Window/DummyActionsPanel.h"
#include "Overlay/Window/ScrWindow.h"
#include "Hooks/hooks_battle_input.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace
{
	const char* kTrainingFileToken = "TrainingFile";
	// Whether the open picker is saving or loading, since one token serves both.
	bool g_trainingFileSaving = false;
	// What the last export / import did, shown under the buttons until the next one.
	std::string g_trainingFileStatus;
	bool g_trainingFileStatusIsError = false;

	std::string TrainingFileFolder()
	{
		const std::string folder = GamePath("BBCF_IM/training_files");
		CreateDirectoryA(folder.c_str(), nullptr);
		return folder;
	}

	// The part of a training file that is not the dummy: the Positions & timings section
	// and the input delay. Written as extras of the dummy-action file, which already knows
	// how to carry the triggers, their actions and the loop settings.
	DummyActionManager::Extras CollectTrainingExtras(ScrWindow* scr)
	{
		DummyActionManager::Extras extras;
		ScrWindow::TrainingSetup setup;
		scr->GetTrainingSetup(&setup);
		extras.push_back({ "swapsides", setup.swapSidesOnReset ? "1" : "0" });
		extras.push_back({ "wakeupoverride", setup.wakeupOverride ? "1" : "0" });
		extras.push_back({ "wakeupdelay", std::to_string(setup.wakeupDelay) });
		extras.push_back({ "wakeupskew", std::to_string(setup.wakeupSkew) });
		std::string types;
		for (int i = 0; i < ScrWindow::kWakeupTypeCount; ++i) { types += setup.wakeupTypes[i] ? '1' : '0'; }
		extras.push_back({ "wakeuptypes", types });
		extras.push_back({ "inputdelay", std::to_string(Settings::settingsIni.trainingInputDelay) });
		extras.push_back({ "inputdelayignorefrozen", Settings::settingsIni.trainingInputDelayIgnoreWhenFrozen ? "1" : "0" });
		extras.push_back({ "dummyproximityblock", Settings::settingsIni.trainingDummyProximityBlock ? "1" : "0" });
		char snapshot[32];
		snprintf(snapshot, sizeof(snapshot), "%.2f", scr->SnapshotSetupSeconds());
		extras.push_back({ "snapshotsetup", snapshot });
		return extras;
	}

	void ApplyTrainingExtras(ScrWindow* scr, const DummyActionManager::Extras& extras)
	{
		ScrWindow::TrainingSetup setup;
		scr->GetTrainingSetup(&setup);
		for (const auto& kv : extras)
		{
			const std::string& key = kv.first;
			const std::string& value = kv.second;
			if (key == "swapsides")            { setup.swapSidesOnReset = atoi(value.c_str()) != 0; }
			else if (key == "wakeupoverride")  { setup.wakeupOverride = atoi(value.c_str()) != 0; }
			else if (key == "wakeupdelay")     { setup.wakeupDelay = atoi(value.c_str()); }
			else if (key == "wakeupskew")      { setup.wakeupSkew = atoi(value.c_str()); }
			else if (key == "wakeuptypes")
			{
				for (int i = 0; i < ScrWindow::kWakeupTypeCount; ++i) { setup.wakeupTypes[i] = i < (int)value.size() && value[i] == '1'; }
			}
			else if (key == "inputdelay")
			{
				const int delay = (std::max)(0, (std::min)(10, atoi(value.c_str())));
				Settings::settingsIni.trainingInputDelay = delay;
				Settings::changeSetting("TrainingInputDelay", std::to_string(delay));
			}
			else if (key == "snapshotsetup")
			{
				const float seconds = static_cast<float>(atof(value.c_str()));
				scr->SnapshotSetupSeconds() = seconds < 0.0f ? 0.0f : (seconds > 30.0f ? 30.0f : seconds);
			}
			else if (key == "dummyproximityblock")
			{
				const bool on = atoi(value.c_str()) != 0;
				Settings::settingsIni.trainingDummyProximityBlock = on;
				Settings::changeSetting("TrainingDummyProximityBlock", on ? "1" : "0");
			}
			else if (key == "inputdelayignorefrozen")
			{
				const bool ignore = atoi(value.c_str()) != 0;
				Settings::settingsIni.trainingInputDelayIgnoreWhenFrozen = ignore;
				Settings::changeSetting("TrainingInputDelayIgnoreWhenFrozen", ignore ? "1" : "0");
			}
		}
		scr->ApplyTrainingSetup(setup);
	}

	void ResetTrainingToDefaults(ScrWindow* scr)
	{
		DummyActionManager::Instance().ResetToDefaults();
		scr->ApplyTrainingSetup(ScrWindow::TrainingSetup{});
		Settings::settingsIni.trainingInputDelay = 0;
		Settings::changeSetting("TrainingInputDelay", "0");
		Settings::settingsIni.trainingInputDelayIgnoreWhenFrozen = true;
		Settings::changeSetting("TrainingInputDelayIgnoreWhenFrozen", "1");
		Settings::settingsIni.trainingDummyProximityBlock = false;
		Settings::changeSetting("TrainingDummyProximityBlock", "0");
		scr->SnapshotSetupSeconds() = 0.0f;
	}

	// Which characters the file's animation actions were picked on, and whether the dummy is
	// one of them. A heads-up only: a lab can hold moves for several characters on purpose,
	// and a move a dummy does not have is simply skipped. The one that matters is a shared
	// name like 5B, which plays on anyone - the row says whose it was too.
	std::string AnimationCharacterNote(const std::vector<std::string>& characters)
	{
		if (characters.empty()) { return std::string(); }
		std::string list;
		for (size_t i = 0; i < characters.size(); ++i)
		{
			if (i) { list += ", "; }
			list += characters[i];
		}
		std::string note = "\n" + FormatText(L("Animations in this file were picked on: %s.").c_str(), list.c_str());
		if (!TrainingSide::Dummy().IsCharDataNullPtr())
		{
			const std::string& dummy = getCharacterNameByIndexA(TrainingSide::Dummy().GetData()->charIndex);
			if (std::find(characters.begin(), characters.end(), dummy) == characters.end())
			{
				note += " " + FormatText(L("Your dummy is %s, so those moves may be missing or be %s's version.").c_str(),
					dummy.c_str(), dummy.c_str());
			}
		}
		return note;
	}

	void BeginTrainingFilePick(bool saving)
	{
		if (NativeFileDialog::IsOpen()) { return; }
		NativeFileDialog::Request request;
		request.save = saving;
		request.title = saving ? L("Save the training file") : L("Open a training file");
		request.filters.push_back({ L("BBCF training file"), "*.bbcflab" });
		request.defaultExtension = "bbcflab";
		request.initialPath = saving ? TrainingFileFolder() + "\\training.bbcflab" : TrainingFileFolder();
		if (NativeFileDialog::Open(kTrainingFileToken, request))
		{
			g_trainingFileSaving = saving;
		}
	}

	// The picker answers on a later frame, on a worker thread. Claimed here every frame the
	// page is drawn.
	void PumpTrainingFilePick(ScrWindow* scr)
	{
		NativeFileDialog::Result result;
		if (!NativeFileDialog::Consume(kTrainingFileToken, &result) || !result.accepted || result.path.empty())
		{
			return;
		}
		DummyActionManager& actions = DummyActionManager::Instance();
		if (g_trainingFileSaving)
		{
			const DummyActionManager::Extras extras = CollectTrainingExtras(scr);
			DummyActionManager::ExportReport report;
			const bool ok = actions.ExportTo(result.path, &extras, &report);
			g_trainingFileStatusIsError = !ok || !report.skipped.empty();
			if (!ok)
			{
				g_trainingFileStatus = FormatText(L("Could not write %s").c_str(), result.path.c_str());
			}
			else
			{
				g_trainingFileStatus = FormatText(L("Saved to %s").c_str(), result.path.c_str());
				if (report.embeddedFiles + report.frozenSlots > 0)
				{
					g_trainingFileStatus += "\n" + FormatText(
						L("Packed in: %d playback file(s) and %d CF slot(s), so the file works on its own.").c_str(),
						report.embeddedFiles, report.frozenSlots);
				}
				if (!report.skipped.empty())
				{
					g_trainingFileStatus += "\n" + L("Left out, nothing to pack in:");
					for (const std::string& line : report.skipped)
					{
						g_trainingFileStatus += "\n  " + line;
					}
				}
			}
			LOG(1, "[TrainingFile] export %s -> '%s' files=%d slots=%d skipped=%u\n", ok ? "ok" : "FAILED",
				result.path.c_str(), report.embeddedFiles, report.frozenSlots,
				static_cast<unsigned int>(report.skipped.size()));
		}
		else
		{
			DummyActionManager::Extras extras;
			const bool ok = actions.ImportFrom(result.path, &extras);
			if (ok)
			{
				ApplyTrainingExtras(scr, extras);
			}
			g_trainingFileStatusIsError = !ok;
			g_trainingFileStatus = ok
				? FormatText(L("Loaded %s: %d trigger(s)").c_str(), result.path.c_str(), actions.AssignedCount())
				: FormatText(L("Could not read %s").c_str(), result.path.c_str());
			if (ok)
			{
				g_trainingFileStatus += AnimationCharacterNote(actions.AnimationCharacters());
			}
			LOG(1, "[TrainingFile] import %s <- '%s'\n", ok ? "ok" : "FAILED", result.path.c_str());
		}
	}

	// ---- the page (2026-12-13 redesign: the "dashboard") ----
	//
	// One switch for the whole lab, the training file as two icons beside it, the four quick
	// settings as tiles, the dummy actions as the main area, and the recording tools in a strip.
	// Every control of the old sectioned page is still here; only the look changed.

	const char* kWakeupTypeNames[ScrWindow::kWakeupTypeCount] = {
		"Disabled", "Neutral", "Forward", "Backward", "Quick", "Random", "Emergency" };

	void DrawResetModal(ScrWindow* scr)
	{
		// Centred on the frame it appears; see docs/ImGuiModalCentering.md.
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		if (ImGui::BeginPopupModal(L("Reset the whole training page?").c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			ImGui::TextUnformatted(L("This removes every dummy action and resets positions, wake-up timing and input delay. Export first if you want to keep this setup.").c_str());
			ImGui::VerticalSpacing(6);
			if (LabUi::Button(L("Reset all to defaults").c_str(), true))
			{
				ResetTrainingToDefaults(scr);
				g_trainingFileStatus = L("Everything is back to defaults.");
				g_trainingFileStatusIsError = false;
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (LabUi::Button(L("Cancel").c_str()))
			{
				ImGui::CloseCurrentPopup();
			}
			ImGui::EndPopup();
		}
	}

	// The switch, the training file and its menu.
	void DrawMasterBar(ScrWindow* scr)
	{
		const float em = LabUi::Em();
		MainMenu::Anchor(MainMenu::Training_File);
		LabUi::BeginCard("##master", 0.0f, 0.0f, 10.0f * em, false);
		// Laid out by hand, in three columns: the switch, the name with the status under it (the
		// status wraps, and the card grows with it), and the three icons. Everything is centred
		// on the card's height.
		const float x0 = ImGui::GetCursorPosX();
		const float innerRight = x0 + ImGui::GetContentRegionAvail().x;
		const float lineH = ImGui::GetTextLineHeight();
		const float side = 26.0f * em;
		const float gap = 6.0f * em;
		const float switchW = 34.0f * em, switchH = 18.0f * em;
		const float textX = x0 + switchW + 10.0f * em;
		const float iconsX = innerRight - side * 3.0f - gap * 2.0f;
		const float wrapRight = iconsX - 10.0f * em;
		const std::string status = TrainingTools::SwitchOn()
			? L("On: the dummy and the lab settings below are active.")
			: L("Off: everything below is paused. Nothing is cleared.");
		const float statusH = ImGui::CalcTextSize(status.c_str(), nullptr, false, (std::max)(20.0f, wrapRight - textX)).y;
		const float textH = lineH + 4.0f * em + statusH;
		const float barH = (std::max)(textH, side);
		const float startY = ImGui::GetCursorPosY();

		bool on = TrainingTools::SwitchOn();
		const bool inTraining = g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
		ImGui::SetCursorPos(ImVec2(x0, startY + (barH - switchH) * 0.5f));
		// Only in training: it turns itself off whenever you leave (TrainingTools::TrackGameMode).
		ImGui::BeginDisabled(!inTraining);
		if (LabUi::Switch("##training_tools", &on))
		{
			TrainingTools::SetEnabled(on);
		}
		ImGui::EndDisabled();
		const bool remembered = TrainingTools::RememberSwitch();
		LabUi::ItemTip(inTraining
			? (remembered
				? L("Turns the dummy actions, the wake-up override, swap sides on reset and the input delay on or off together. It starts the way you last left it (Remember the switch, in the ... menu); your setup is kept either way.").c_str()
				: L("Turns the dummy actions, the wake-up override, swap sides on reset and the input delay on or off together. It starts off every time you enter training mode; your setup is kept either way.").c_str())
			: (remembered
				? L("Turn it on in training mode. It comes back the way you last left it each time you enter training (Remember the switch, in the ... menu).").c_str()
				: L("Turn it on in training mode. It switches itself off whenever you leave training, so your setup only acts when you ask for it.").c_str()));

		const float textY = startY + (barH - textH) * 0.5f;
		ImGui::SetCursorPos(ImVec2(textX, textY));
		ImGui::TextUnformatted(L("Training tools").c_str());
		ImGui::SetCursorPos(ImVec2(textX, textY + lineH + 4.0f * em));
		ImGui::PushTextWrapPos(wrapRight);
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", status.c_str());
		ImGui::PopStyleColor();
		ImGui::PopTextWrapPos();

		const float iconY = startY + (barH - side) * 0.5f;
		ImGui::SetCursorPos(ImVec2(iconsX, iconY));
		if (LabUi::IconButton("##import", LabUi::Icon_Import, side, LabUi::Soft(), L("Import a training file").c_str(), true, NativeFileDialog::IsOpen()))
		{
			BeginTrainingFilePick(false);
		}
		ImGui::SetCursorPos(ImVec2(iconsX + side + gap, iconY));
		if (LabUi::IconButton("##export", LabUi::Icon_Export, side, LabUi::Soft(), L("Export this setup to a file").c_str(), true, NativeFileDialog::IsOpen()))
		{
			BeginTrainingFilePick(true);
		}
		ImGui::SetCursorPos(ImVec2(iconsX + (side + gap) * 2.0f, iconY));
		if (LabUi::IconButton("##more", LabUi::Icon_More, side, LabUi::Soft(), nullptr))
		{
			ImGui::OpenPopup("##training_more");
		}
		// The card ends at the bar's bottom, whatever was drawn last.
		ImGui::SetCursorPos(ImVec2(x0, startY + barH));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		bool resetPressed = false;
		if (ImGui::BeginPopup("##training_more"))
		{
			if (ImGui::MenuItem(L("Open the training files folder").c_str()))
			{
				ShellExecuteA(nullptr, "open", TrainingFileFolder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
			}
			if (ImGui::MenuItem(L("Remember the switch").c_str(), nullptr, TrainingTools::RememberSwitch()))
			{
				TrainingTools::SetRememberSwitch(!TrainingTools::RememberSwitch());
			}
			if (ImGui::IsItemHovered())
			{
				ImGui::SetTooltip("%s", L("Off: the Training tools switch starts off every time you enter training mode. On: it starts the way you last left it, also after restarting the game.").c_str());
			}
			ImGui::Separator();
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
			resetPressed = ImGui::MenuItem(L("Reset all to defaults").c_str());
			ImGui::PopStyleColor();
			ImGui::EndPopup();
		}
		if (resetPressed)
		{
			ImGui::OpenPopup(L("Reset the whole training page?").c_str());
		}
		DrawResetModal(scr);
		LabUi::EndCard();

		if (!g_trainingFileStatus.empty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, g_trainingFileStatusIsError
				? ImGui::ColorConvertU32ToFloat4(LabUi::Bad()) : ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
			ImGui::TextWrapped("%s", g_trainingFileStatus.c_str());
			ImGui::PopStyleColor();
		}
	}

	// A tile's caption, value and note lines.
	void TileCaption(const std::string& text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextUnformatted(text.c_str());
		ImGui::PopStyleColor();
	}

	// One line of text clipped to the tile, with "..." when it does not fit.
	void TileLine(const std::string& text, bool faint)
	{
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const float width = ImGui::GetContentRegionAvail().x;
		const float h = ImGui::GetTextLineHeight();
		ImGui::Dummy(ImVec2(width, h));
		if (faint) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); }
		LabUi::TextEllipsis(ImGui::GetWindowDrawList(), pos, pos.x + width, text.c_str());
		if (faint) { ImGui::PopStyleColor(); }
	}

	void TileValue(const std::string& text) { TileLine(text, false); }
	void TileNote(const std::string& text) { TileLine(text, true); }

	std::string WakeupSummary(const ScrWindow::TrainingSetup& setup, std::string* note)
	{
		if (!setup.wakeupOverride)
		{
			*note = L("no override");
			return L("Game's own");
		}
		std::string types;
		for (int i = 0; i < ScrWindow::kWakeupTypeCount; ++i)
		{
			if (!setup.wakeupTypes[i]) { continue; }
			if (!types.empty()) { types += ", "; }
			types += L(kWakeupTypeNames[i]);
		}
		*note = setup.wakeupSkew != 0
			? FormatText("%df +/-%d", setup.wakeupDelay, setup.wakeupSkew < 0 ? -setup.wakeupSkew : setup.wakeupSkew)
			: FormatText("%df", setup.wakeupDelay);
		return types.empty() ? L("Any wake-up") : types;
	}

	void DrawWakeupPopupBody(ScrWindow* scr, bool inTraining)
	{
		if (!inTraining || g_interfaces.player2.IsCharDataNullPtr())
		{
			LabUi::Hint(L("Load into training mode to use this.").c_str());
			return;
		}
		ScrWindow::TrainingSetup setup;
		scr->GetTrainingSetup(&setup);
		bool changed = false;
		const float em = LabUi::Em();
		changed |= LabUi::Switch("##wakeup_override", &setup.wakeupOverride, 0.85f);
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::TextUnformatted(L("Override the dummy's wake-up timing").c_str());
		ImGui::ShowHelpMarkerSameLine(L("Lets you override P2's wakeup timing/type below.").c_str());
		if (setup.wakeupOverride)
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(L("Delay").c_str());
			ImGui::SameLine();
			changed |= LabUi::Stepper("##wakeup_delay", &setup.wakeupDelay, 0, 39, "%df");
			ImGui::ShowHelpMarkerSameLine(L("How many frames later than normal the dummy gets up.").c_str());
			ImGui::SameLine(0.0f, 14.0f * em);
			ImGui::TextUnformatted(L("Random +/-").c_str());
			ImGui::SameLine();
			changed |= LabUi::Stepper("##wakeup_skew", &setup.wakeupSkew, -39, 39, "%df");
			ImGui::ShowHelpMarkerSameLine(L("Adds a random amount of frames, up to this many either way, to every wake-up.").c_str());
			ImGui::TextUnformatted(L("Wake-up").c_str());
			ImGui::ShowHelpMarkerSameLine(L("Tick every wake-up you want; one of them is picked at random for each knockdown. Emergency is the game's Emergency Technical.").c_str());
			const float wrapAt = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
			for (int i = 0; i < ScrWindow::kWakeupTypeCount; ++i)
			{
				const std::string label = L(kWakeupTypeNames[i]);
				const float w = ImGui::CalcTextSize(label.c_str()).x + 16.0f * em;
				if (i > 0)
				{
					ImGui::SameLine(0.0f, 4.0f * em);
					if (ImGui::GetCursorScreenPos().x + w > wrapAt) { ImGui::NewLine(); }
				}
				ImGui::PushID(i);
				const ImVec2 pos = ImGui::GetCursorScreenPos();
				const float h = 20.0f * em;
				if (ImGui::InvisibleButton("##type", ImVec2(w, h)))
				{
					setup.wakeupTypes[i] = !setup.wakeupTypes[i];
					changed = true;
				}
				const bool hovered = ImGui::IsItemHovered();
				const bool sel = setup.wakeupTypes[i];
				ImDrawList* draw = ImGui::GetWindowDrawList();
				draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
					sel ? LabUi::Accent(hovered ? 0.5f : 0.35f) : (hovered ? LabUi::FieldHover() : LabUi::Field()), h * 0.5f);
				draw->AddText(ImVec2(pos.x + 8.0f * em, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
					sel ? LabUi::Text() : LabUi::Soft(), label.c_str());
				ImGui::PopID();
			}
		}
		if (changed)
		{
			scr->ApplyTrainingSetup(setup);
		}
	}

	void DrawTiles(ScrWindow* scr, bool inTraining)
	{
		const float em = LabUi::Em();
		const float gap = 6.0f * em;
		const float width = (ImGui::GetContentRegionAvail().x - gap * 3.0f) / 4.0f;
		const float height = 74.0f * em;
		const float pad = 8.0f * em;
		ScrWindow::TrainingSetup setup;
		scr->GetTrainingSetup(&setup);

		// Wake-up: the summary; click for the whole control.
		MainMenu::Anchor(MainMenu::Training_Positions);
		LabUi::BeginCard("##tile_wakeup", width, height, pad);
		TileCaption(L("Wake-up"));
		std::string note;
		const std::string value = WakeupSummary(setup, &note);
		TileValue(value);
		TileNote(note);
		LabUi::EndCard();
		if (LabUi::LastCardHovered()) { ImGui::SetTooltip("%s", L("Click to change how the dummy gets up").c_str()); }
		if (LabUi::LastCardClicked()) { ImGui::OpenPopup("##wakeup_popup"); }
		ImGui::SetNextWindowSize(ImVec2(380.0f * em, 0.0f));
		if (ImGui::BeginPopup("##wakeup_popup"))
		{
			DrawWakeupPopupBody(scr, inTraining);
			ImGui::EndPopup();
		}

		// Swap sides: the switch for every reset, and the button for now.
		ImGui::SameLine(0.0f, gap);
		LabUi::BeginCard("##tile_swap", width, height, pad);
		TileCaption(L("Swap sides"));
		bool swap = ScrWindow::SwapSidesOnReset();
		if (LabUi::Switch("##swap_on_reset", &swap, 0.85f))
		{
			ScrWindow::SetSwapSidesOnReset(swap);
		}
		if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", L("Always swap coordinates help").c_str()); }
		ImGui::SameLine(0.0f, 6.0f * em);
		ImGui::TextUnformatted(L("On reset").c_str());
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * em, 2.0f * em));
		if (LabUi::Button(L("Swap now").c_str(), false, !inTraining))
		{
			scr->SwapSidesNow();
		}
		ImGui::PopStyleVar();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", inTraining ? L("Immediately swaps P1 and P2 positions and facing").c_str()
				: L("Load into training mode to use this.").c_str());
		}
		LabUi::EndCard();

		// Input delay.
		ImGui::SameLine(0.0f, gap);
		MainMenu::Anchor(MainMenu::Training_InputDelay);
		LabUi::BeginCard("##tile_delay", width, height, pad);
		TileCaption(L("Input delay"));
		int delay = Settings::settingsIni.trainingInputDelay;
		if (LabUi::Stepper("##input_delay", &delay, 0, 10, "%df"))
		{
			Settings::settingsIni.trainingInputDelay = delay;
			Settings::changeSetting("TrainingInputDelay", std::to_string(delay));
		}
		if (ImGui::IsItemHovered())
		{
			// InputDelayAllOfflineModes lives in Settings > Training; say so here, since it makes
			// this value reach Versus, Arcade and the rest too.
			if (Settings::settingsIni.inputDelayAllOfflineModes)
				ImGui::SetTooltip("%s\n\n%s",
					L("Hold your own inputs back by a few frames so the lab answers as late as a net match does. BBCF online adds 2 frames of input delay whatever your ping, so 2 is the setting that matches it. The dummy is never delayed.").c_str(),
					L("Also applies in every offline mode (Versus, Arcade and the rest), even with the Training tools switch off. Never online. Turn that off in Settings > Training > Input delay in every offline mode.").c_str());
			else
				ImGui::SetTooltip("%s", L("Hold your own inputs back by a few frames so the lab answers as late as a net match does. BBCF online adds 2 frames of input delay whatever your ping, so 2 is the setting that matches it. The dummy is never delayed.").c_str());
		}
		TileNote(IsBattleInputHookInstalled() ? L("2 = online") : L("pad hooks off"));
		LabUi::EndCard();

		// Save state.
		ImGui::SameLine(0.0f, gap);
		MainMenu::Anchor(MainMenu::Training_SaveStates);
		LabUi::BeginCard("##tile_state", width, height, pad);
		TileCaption(L("Save state"));
		const std::string unavailable = scr->SnapshotUnavailableReason();
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7.0f * em, 3.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * em, 6.0f * em));
		if (LabUi::Button(L("Save").c_str(), true, !unavailable.empty()))
		{
			scr->SaveSnapshot();
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", unavailable.empty() ? L("Saves a full game-state snapshot (positions, health, meter, etc).").c_str() : unavailable.c_str());
		}
		ImGui::SameLine();
		if (LabUi::Button(L("Load").c_str(), false, !unavailable.empty() || !scr->HasSnapshot()))
		{
			scr->LoadSnapshot();
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", !unavailable.empty() ? unavailable.c_str()
				: scr->HasSnapshot() ? L("Restores the previously saved snapshot.").c_str() : L("Nothing saved yet.").c_str());
		}
		ImGui::PopStyleVar(2);
		TileNote(FormatText("%s / %s",
			HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_SaveState)).c_str(),
			HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_LoadState)).c_str()));
		LabUi::EndCard();
		if (LabUi::LastCardHovered() && !ImGui::IsAnyItemHovered())
		{
			ImGui::SetTooltip("%s", L("Click for the pause after loading. The keys are set under Hotkeys in the mod's Settings.").c_str());
		}
		if (LabUi::LastCardClicked()) { ImGui::OpenPopup("##state_popup"); }
		if (ImGui::BeginPopup("##state_popup"))
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextUnformatted(L("Pause after loading").c_str());
			ImGui::SameLine();
			LabUi::StepperF("##setup_time", &scr->SnapshotSetupSeconds(), 0.0f, 30.0f, 0.3f, "%.1fs");
			ImGui::ShowHelpMarkerSameLine(L("This pauses the game once you load a state for the amount set in order to adjust hand position. Set to 0 if no delay is desired.").c_str());
			ImGui::EndPopup();
		}
	}

	// The vanilla dummy's proximity-block quirk, fixed on request (Game/TrainingDummyGuard.h).
	void DrawDummyGuardSwitches()
	{
		const float em = LabUi::Em();
		struct Row { const char* id; bool* value; const char* ini; const char* label; const char* tip; bool installed; };
		const Row rows[] = {
			{ "##dummy_proximity_block", &Settings::settingsIni.trainingDummyProximityBlock, "TrainingDummyProximityBlock",
				"Proximity block",
				"When the dummy is set to block, it guards as soon as an attack is near, the way a player holding back does, instead of only on impact. Moves that act differently against a guarding opponent then behave as they would in a match. Uses the game's own Guard setting: a dummy that does not block is unchanged.",
				TrainingDummyGuard::ProximityBlockInstalled() },
		};
		// The card's own rows (DummyActionsPanel) are LabUi::OptionSwitch rows: switch and name
		// centred on one row height. A bare Switch + AlignTextToFramePadding put the text lower
		// than the switch, so these use the same row. More rows stay on one line: each
		// starts where the previous one's name ends.
		const ImVec2 lineStart = ImGui::GetCursorScreenPos();
		float x = lineStart.x;
		for (const Row& row : rows)
		{
			ImGui::SetCursorScreenPos(ImVec2(x, lineStart.y));
			x += 28.0f * em + 8.0f * em + ImGui::CalcTextSize(L(row.label).c_str()).x + 18.0f * em;
			bool on = *row.value;
			ImGui::BeginDisabled(!row.installed);
			if (LabUi::OptionSwitch(row.id, &on, L(row.label).c_str(), "",
					row.installed ? L(row.tip).c_str() : L("This game version's code did not match, so this is unavailable.").c_str()))
			{
				*row.value = on;
				Settings::changeSetting(row.ini, on ? "1" : "0");
			}
			ImGui::EndDisabled();
		}
	}

	void DrawDummyCard()
	{
		const float em = LabUi::Em();
		MainMenu::Anchor(MainMenu::Training_Dummy);
		LabUi::BeginCard("##dummy", 0.0f, 0.0f, 8.0f * em);
		const DummyActionManager& actions = DummyActionManager::Instance();
		int triggers = 0, count = 0;
		for (auto trigger : DummyActionManager::TriggerOrder())
		{
			const size_t n = actions.Get(trigger).actions.size();
			if (n > 0) { ++triggers; count += static_cast<int>(n); }
		}
		ImGui::TextUnformatted(L("Dummy actions").c_str());
		ImGui::SameLine();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextUnformatted(FormatText(L("%d triggers, %d actions").c_str(), triggers, count).c_str());
		ImGui::PopStyleColor();
		DrawDummyGuardSwitches();
		// The rows sit closer than the page's other controls.
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * em, 4.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * em, 3.0f * em));
		DummyActionsPanel::Draw();
		ImGui::PopStyleVar(2);
		LabUi::EndCard();
	}

	void DrawToolsStrip(ScrWindow* scr, bool inTraining)
	{
		const float em = LabUi::Em();
		MainMenu::Anchor(MainMenu::Training_Tas);
		LabUi::BeginCard("##tools", 0.0f, 0.0f, 6.0f * em, false);
		const float innerRight = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
		const bool tasActive = ScrWindow::TasToolActive();
		if (LabUi::IconTextButton("##tas", LabUi::Icon_List,
				tasActive ? L("Exit TAS Combo tool").c_str() : L("TAS Combo tool").c_str(), tasActive, !inTraining && !tasActive))
		{
			scr->ToggleTasTool();
		}
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", L("Frame-by-frame combo editor: build a combo one input at a time, rewind and re-record any part of it, then play the whole thing back. Training mode only.").c_str());
		}

		const float side = ImGui::GetFrameHeight();
		const float gap = 6.0f * em;
		const std::string slots = L("Recording slots");
		const float slotsW = ImGui::CalcTextSize(slots.c_str()).x;
		ImGui::SameLine(innerRight - side * 3.0f - gap * 3.0f - slotsW);
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextUnformatted(slots.c_str());
		ImGui::PopStyleColor();
		const bool busy = !inTraining || NativeFileDialog::IsOpen();
		ImGui::SameLine(0.0f, gap);
		if (LabUi::IconButton("##slot_import", LabUi::Icon_Import, side, LabUi::Soft(),
				L("Load a playback file into one of the game's four recording slots, so you can play it back from the training menu like anything you recorded yourself.").c_str(), true, busy))
		{
			ScrWindow::RequestPlaybackTransfer(0);
		}
		ImGui::SameLine(0.0f, gap);
		if (LabUi::IconButton("##slot_export", LabUi::Icon_Export, side, LabUi::Soft(),
				L("Write one of the four recording slots out to a playback file, which can then be imported anywhere else - a dummy action, a library, or another slot.").c_str(), true, busy))
		{
			ScrWindow::RequestPlaybackTransfer(1);
		}
		ImGui::SameLine(0.0f, gap);
		if (LabUi::IconButton("##slot_edit", LabUi::Icon_Edit, side, LabUi::Soft(),
				L("Open one of the four recording slots in the frame editor, where you can retype, insert, delete and reorder single frames. Saving there writes straight back into the slot.").c_str(), true, busy))
		{
			ScrWindow::RequestPlaybackTransfer(2);
		}
		scr->DrawPlaybackTransferPopups();
		LabUi::EndCard();

		const std::string tasError = ScrWindow::TasToolError();
		const std::string& status = ScrWindow::PlaybackTransferStatus();
		if (!tasError.empty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
			ImGui::TextWrapped("%s", tasError.c_str());
			ImGui::PopStyleColor();
		}
		if (inTraining && !status.empty())
		{
			LabUi::Hint(status.c_str());
		}
	}
}

namespace MainMenu
{
bool ImportTrainingFileWithBackup(ScrWindow* scr, const std::string& path, const std::string& backupPath, std::string& message)
{
	if (!scr)
	{
		message = L("The training page is not ready yet.");
		return false;
	}
	DummyActionManager& actions = DummyActionManager::Instance();
	const DummyActionManager::Extras current = CollectTrainingExtras(scr);
	if (!actions.ExportTo(backupPath, &current, nullptr))
	{
		LOG(1, "[TrainingFile] import refused: no backup could be written to '%s'\n", backupPath.c_str());
		message = FormatText(L("Could not write %s").c_str(), backupPath.c_str());
		return false;
	}
	DummyActionManager::Extras extras;
	const bool ok = actions.ImportFrom(path, &extras);
	if (ok)
		ApplyTrainingExtras(scr, extras);
	LOG(1, "[TrainingFile] import %s <- '%s' (backup '%s')\n", ok ? "ok" : "FAILED", path.c_str(), backupPath.c_str());
	message = ok ? FormatText(L("Loaded %s: %d trigger(s)").c_str(), path.c_str(), actions.AssignedCount())
		: FormatText(L("Could not read %s").c_str(), path.c_str());
	return ok;
}
}

namespace MainMenu
{
	void DrawTrainingPage(const PageContext& ctx)
	{
		ScrWindow* scr = ctx.container->GetWindow<ScrWindow>(WindowType_Scr);
		if (!scr)
			return;

		PumpTrainingFilePick(scr);
		LabUi::Scope look;

		const bool inTraining = g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
		if (!inTraining)
		{
			LabUi::Hint(L("Everything on this page needs training mode. It is all listed anyway so you know what is waiting for you there.").c_str());
		}

		DrawMasterBar(scr);

		// While the switch is off the page shows the setup faded but still editable: it is kept,
		// and can be prepared before turning it on.
		LabUi::SetVeil(TrainingTools::SwitchOn() ? 0.0f : 0.5f);
		DrawTiles(scr, inTraining);
		DrawDummyCard();
		DrawToolsStrip(scr, inTraining);
		LabUi::SetVeil(0.0f);
	}
}
