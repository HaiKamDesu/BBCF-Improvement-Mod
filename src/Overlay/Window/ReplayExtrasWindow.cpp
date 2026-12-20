#include "ReplayExtrasWindow.h"
#include "Overlay/Widget/LabUi.h"

#include "Core/HotkeyManager.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/utils.h"
#include "Game/SnapshotApparatus/SnapshotApparatus.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/gamestates.h"
#include "Overlay/Window/ScrWindow.h"
#include "Overlay/imgui_utils.h"

#include "imgui_internal.h"

#include <algorithm>
#include <cstdio>

namespace
{
	bool g_windowVisible = true;

	bool InReplayMatch()
	{
		return g_gameVals.pGameMode && g_gameVals.pGameState &&
			*g_gameVals.pGameMode == GameMode_ReplayTheater &&
			*g_gameVals.pGameState == GameState_InMatch;
	}

	bool IsSearchingForRanked()
	{
		return *(GetBbcfBaseAdress() + 0x8F7758) != 0;
	}

	// The width LabUi::KeyTag gives a key name.
	float KeyTagWidth(const char* key)
	{
		const float em = LabUi::Em();
		return (std::max)(20.0f * em, ImGui::CalcTextSize(key).x + 8.0f * em);
	}

	void* ReplayExtras_ReadOpen(ImGuiContext*, ImGuiSettingsHandler*, const char* name)
	{
		return strcmp(name, "Layout") == 0 ? (void*)1 : nullptr;
	}

	void ReplayExtras_ReadLine(ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line)
	{
		int value = 0;
		if (sscanf_s(line, "Window=%d", &value) == 1) { g_windowVisible = value != 0; return; }
	}

	void ReplayExtras_WriteAll(ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf)
	{
		buf->appendf("[%s][Layout]\n", handler->TypeName);
		buf->appendf("Window=%d\n\n", g_windowVisible ? 1 : 0);
	}
}

namespace ReplayExtras
{
	bool IsWindowVisible()
	{
		return g_windowVisible;
	}

	void SetWindowVisible(bool visible)
	{
		if (g_windowVisible == visible)
		{
			return;
		}
		g_windowVisible = visible;
		ImGui::MarkIniSettingsDirty();
	}

	void RegisterLayoutSettings()
	{
		// AddSettingsHandler asserts on a duplicate type, and init can run again after a
		// device loss.
		if (ImGui::FindSettingsHandler("BBCFIMReplayExtras"))
		{
			return;
		}

		ImGuiSettingsHandler handler;
		handler.TypeName = "BBCFIMReplayExtras";
		handler.TypeHash = ImHashStr("BBCFIMReplayExtras");
		handler.ReadOpenFn = ReplayExtras_ReadOpen;
		handler.ReadLineFn = ReplayExtras_ReadLine;
		handler.WriteAllFn = ReplayExtras_WriteAll;
		ImGui::AddSettingsHandler(&handler);
	}

	Mode CurrentMode(WindowContainer& container)
	{
		if (UnlimitedPlaybackManager::Instance().IsReplayRecording())
		{
			return Mode::Capture;
		}
		ScrWindow* scr = container.GetWindow<ScrWindow>(WindowType_Scr);
		if (scr && scr->IsReplayTakeoverActive())
		{
			return Mode::Takeover;
		}
		return Mode::Idle;
	}

	// Exactly the condition the Rewind button enables itself on, so the key and the button
	// can never disagree about whether rewinding is possible right now.
	bool CanRewind()
	{
		return !IsSearchingForRanked() && InReplayMatch() && g_interfaces.pReplayRewindManager &&
			!g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
	}

	void TickRewindHotkey()
	{
		if (!HotkeyManager::WasPressed(HotkeyManager::Hotkey_ReplayRewind))
		{
			return;
		}
		if (!CanRewind())
		{
			return;
		}
		g_interfaces.pReplayRewindManager->rewind_to_nearest();
	}

	float ToolButtonWidth(const char* label)
	{
		const float em = LabUi::Em();
		return 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(label, nullptr, true).x + 10.0f * em;
	}

	bool ToolButton(const char* id, LabUi::Icon icon, const char* label, ImU32 iconColour,
		bool accent, bool disabled)
	{
		if (accent)
		{
			return LabUi::IconTextButton(id, icon, label, true, disabled);
		}
		// IconTextButton's frame and spacing, with the icon in its own colour.
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const float iconW = 16.0f * em;
		const ImVec2 textSize = ImGui::CalcTextSize(label, nullptr, true);
		const ImVec2 size(ToolButtonWidth(label), h);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		if (disabled) { ImGui::BeginDisabled(); }
		const bool pressed = ImGui::InvisibleButton(id, size);
		if (disabled) { ImGui::EndDisabled(); }
		const bool hovered = ImGui::IsItemHovered() && !disabled;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
			hovered ? LabUi::FieldHover() : LabUi::Field(disabled ? 0.6f : 1.0f), 5.0f * em);
		LabUi::DrawIcon(draw, icon, ImVec2(pos.x + 10.0f * em + iconW * 0.5f, pos.y + h * 0.5f), iconW * 0.85f,
			disabled ? LabUi::Faint(0.6f) : iconColour);
		draw->AddText(ImVec2(pos.x + 10.0f * em + iconW + 6.0f * em, pos.y + (h - textSize.y) * 0.5f),
			disabled ? LabUi::Faint() : LabUi::Text(), label, ImGui::FindRenderedTextEnd(label));
		return pressed && !disabled;
	}

	void DrawRewindBody(WindowContainer& container, const char* idScope, bool compact)
	{
		(void)container;
		(void)idScope;

		const bool searching = IsSearchingForRanked();
		const bool ready = CanRewind();

		const char* why = searching
			? Messages.Ranked_search_warning()
			: Messages.Only_works_during_a_running_replay();

		if (!compact && !ready)
		{
			ImGui::TextWrapped("%s", why);
			return;
		}

		if (compact)
		{
			// One row, like a transport bar: the button, how far one press goes, and the key.
			// The explanation is the button's hover - and while it cannot be pressed, the
			// hover says why first.
			if (ToolButton("##rewind", LabUi::Icon_Rewind, Messages.Rewind(), LabUi::Accent(), false, !ready) && ready)
			{
				g_interfaces.pReplayRewindManager->rewind_to_nearest();
			}
			LabUi::ItemTip(ready ? Messages.Replay_rewind_help_tooltip()
				: (std::string(why) + "\n\n" + Messages.Replay_rewind_help_tooltip()).c_str());
		}
		else
		{
			ImGui::BeginDisabled(!ready);
			if (ImGui::Button(Messages.Rewind()) && ready)
			{
				g_interfaces.pReplayRewindManager->rewind_to_nearest();
			}
			ImGui::EndDisabled();
			ImGui::ShowHelpMarkerSameLine(Messages.Replay_rewind_help_tooltip());
			ImGui::SameLineOrWrap(ImGui::CalcTextSize(Messages.Rewind_Interval()).x);
			ImGui::TextUnformatted(Messages.Rewind_Interval());
			ImGui::ShowHelpMarkerSameLine(Messages.Rewind_interval_help_tooltip());
		}

		// How far back one press goes. Three radios rather than a number box: these are the
		// only three answers anyone wants, and they fit on the same row as the button.
		// Greyed out between replays, but still showing the remembered choice.
		static int unusedStep = 540;
		unusedStep = Settings::settingsIni.replayRewindIntervalFrames;
		int* step = ready ? &g_interfaces.pReplayRewindManager->FRAME_STEP : &unusedStep;

		// A segment (one of three) in the page's look; the hover gives the full explanation.
		ImGui::SameLine();
		const char* labels[] = { Messages._1s(), Messages._3s(), Messages._9s() };
		const int frames[] = { 60, 180, 540 };
		int picked = *step <= 60 ? 0 : *step <= 180 ? 1 : 2;
		const bool stepChanged = LabUi::Segment("##rewind_interval", labels, 3, &picked, !ready);
		if (stepChanged)
		{
			*step = frames[picked];
		}
		LabUi::ItemTip(Messages.Rewind_interval_help_tooltip());

		// Remembered across boots, so the choice does not have to be made again per replay.
		if (stepChanged && ready)
		{
			Settings::settingsIni.replayRewindIntervalFrames = *step;
			Settings::changeSetting("ReplayRewindIntervalFrames", std::to_string(*step));
		}

		// What the key is, on the same row as the button it stands in for, so that nobody has to
		// go looking through the Settings window to find out the rewind has a key at all.
		const std::string key = HotkeyManager::DisplayString(
			HotkeyManager::GetBinding(HotkeyManager::Hotkey_ReplayRewind));
		const std::string keyLine = FormatText(L("Hotkey: %s").c_str(), key.c_str());
		if (compact)
		{
			// A keycap at the row's end; what it is for is its hover.
			LabUi::SameLineRight(KeyTagWidth(key.c_str()));
			LabUi::KeyTag(key.c_str());
			LabUi::ItemTip(keyLine.c_str());
		}
		else
		{
			ImGui::SameLine();
			ImGui::TextDisabled("%s", keyLine.c_str());
		}
	}

	bool PauseHudApplies()
	{
		// Exactly the condition the patch itself is gated on - the game has to be in Replay
		// Theater for the option to change anything. That rules out a takeover, which keeps
		// this window open but switches the game to training.
		return InReplayMatch();
	}

	void DrawPauseHudBody(WindowContainer& container, const char* idScope, bool compact)
	{
		(void)container;
		(void)idScope;

		// L() rather than a generated Messages accessor: the accessor name is the string, and
		// for a sentence this long that is an unreadable 200-character identifier.
		const std::string& why = L("Pausing a replay normally makes the game hide its input display - the button columns down both sides and the two stick-and-button panels. Turn this on to leave them on screen. Pausing still pauses.");
		const std::string& hideWhy = L("Removes the scrolling input history down both sides of the screen. The live stick-and-button panels for each player stay.");

		// Read live rather than cached in a static: the same settings are on the Settings
		// window's Replays page, and a cached copy would leave the two showing different
		// answers until a restart.
		bool keep = Settings::settingsIni.showHudWhenReplayPaused;
		bool hideHistory = Settings::settingsIni.hideReplayInputHistory;

		if (compact)
		{
			// Two switch rows; resting the mouse on a row explains it.
			if (LabUi::OptionSwitch("##keep_hud", &keep, Messages.Keep_input_display_on_replay_pause(), nullptr, why.c_str()))
			{
				Settings::settingsIni.showHudWhenReplayPaused = keep;
				Settings::changeSetting("ShowHudWhenReplayPaused", keep ? "1" : "0");
			}
			if (LabUi::OptionSwitch("##hide_history", &hideHistory, L("Hide replay input history").c_str(), nullptr, hideWhy.c_str()))
			{
				Settings::settingsIni.hideReplayInputHistory = hideHistory;
				Settings::changeSetting("HideReplayInputHistory", hideHistory ? "1" : "0");
			}
			return;
		}

		if (ImGui::CheckboxWrapped(Messages.Keep_input_display_on_replay_pause(), &keep))
		{
			Settings::settingsIni.showHudWhenReplayPaused = keep;
			Settings::changeSetting("ShowHudWhenReplayPaused", keep ? "1" : "0");
		}
		ImGui::ShowHelpMarkerSameLine(why.c_str());

		// Its own row: hides only the scrolling history columns, never the stick panels.
		if (ImGui::CheckboxWrapped(L("Hide replay input history").c_str(), &hideHistory))
		{
			Settings::settingsIni.hideReplayInputHistory = hideHistory;
			Settings::changeSetting("HideReplayInputHistory", hideHistory ? "1" : "0");
		}
		ImGui::ShowHelpMarkerSameLine(hideWhy.c_str());
	}

	void DrawTakeoverBody(WindowContainer& container, const char* idScope, bool compact)
	{
		ScrWindow* scr = container.GetWindow<ScrWindow>(WindowType_Scr);
		if (!scr)
		{
			return;
		}
		scr->DrawReplayTakeoverBody(idScope, compact);
	}

	void DrawCaptureBody(WindowContainer& container, const char* idScope, bool compact)
	{
		ScrWindow* scr = container.GetWindow<ScrWindow>(WindowType_Scr);
		if (!scr)
		{
			return;
		}
		scr->DrawReplayPlaybackCaptureBody(idScope, compact);
	}
}

// Kept for diagnostics: nothing calls these now that the window is three fixed rows with no
// room for a debug tree, but they are the only written-down way to walk the entity list and
// to find the rewind checkpoint nearest the current frame.
unsigned int ReplayExtrasWindow::count_entities(bool unk_status2) {
    if (!g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr()) {
        std::vector<int*> entities{};
        std::vector<CharData**> entities_char_data{};
        for (int i = 0; i < 252; i++) {
            entities.push_back((g_gameVals.pEntityList + i));
        }
        for (auto entity_ptr : entities) {
            entities_char_data.push_back((CharData**)entity_ptr);
        }
        auto r = 0;
        for (auto entity : entities_char_data) {
            if ((*entity)->unknownStatus1 != NULL) {
                if (unk_status2) {
                    if ((*entity)->unknown_status2 != NULL && (*entity)->unknown_status2 == 2) {
                        r++;
                    }
                }
                else {
                    r++;
                }
            }
        }
        return r;
    }
    return 0;
}

std::vector<int> ReplayExtrasWindow::find_nearest_checkpoint(std::vector<unsigned int> frameCount) {
    //returns a vector with the fist being the nearest pos in the checkpoints for a backwards and the second for the fwd, -1 if not available
    auto fc = *g_gameVals.pFrameCount;
    int nearest_back = 9999999;
    int nearest_back_pos = -1;
    int nearest_fwd = 9999999;
    int nearest_fwd_pos = -1;
    int i = 0;
    if (frameCount.size() == 0) {
        static_DAT_of_PTR_on_load_4* DAT_on_load_4_addr = (static_DAT_of_PTR_on_load_4*)(GetBbcfBaseAdress() + 0x612718);
        SnapshotManager* snap_manager = 0;
        snap_manager = DAT_on_load_4_addr->ptr_snapshot_manager_mine;
        auto stru = snap_manager->_saved_states_related_struct;
        frameCount = std::vector<unsigned int>{};
        for (int i = 0; (i < 10) && (stru[i]._framecount != 0); i++) {
            frameCount.push_back(stru[i]._framecount);
        }
    }
    for (auto frameCheckpoint : frameCount) {
        if ((fc - frameCheckpoint < fc - nearest_back && fc - frameCheckpoint >60)) {
            nearest_back = frameCheckpoint;
            nearest_back_pos = i;
        }
        if ((frameCheckpoint - fc < nearest_fwd - fc && frameCheckpoint - fc >60)) {
            nearest_fwd = frameCheckpoint;
            nearest_fwd_pos = i;
        }
        i++;
    }
    if (frameCount.empty()) {
        return std::vector<int>{-1, -1};
    }
    if (frameCount.size() < nearest_back_pos + 1) {
        nearest_fwd_pos = -1;
    }
    return std::vector<int>{nearest_back_pos, nearest_fwd_pos};
}

void ReplayExtrasWindow::Update()
{
	ScrWindow* scr = m_pWindowContainer ? m_pWindowContainer->GetWindow<ScrWindow>(WindowType_Scr) : nullptr;
	const bool takeoverRunning = scr && scr->IsReplayTakeoverActive();

	// While a replay is on screen, and while a takeover taken from one is still running -
	// that switches the game to training, and the window holds the only way back out.
	const bool applicable = g_gameVals.pGameState && *g_gameVals.pGameState == GameState_InMatch &&
		(InReplayMatch() || takeoverRunning);

	if (!applicable || !ReplayExtras::IsWindowVisible())
	{
		// Not the user closing it: either there is nothing to control, or it was switched
		// off from the mod menu. Neither should ask a question.
		if (IsOpen())
		{
			Close();
		}
		m_askClose = false;
		return;
	}

	if (!IsOpen())
	{
		Open();
	}

	IWindow::Update();

	// IWindow::Update hands m_windowOpen to ImGui's close button, so a close that happened
	// inside it is the user pressing the X. Put it back and ask.
	if (!IsOpen())
	{
		Open();
		m_askClose = true;
	}
}

void ReplayExtrasWindow::BeforeDraw()
{
	// Rebuilt per frame rather than at registration, so switching language renames it
	// straight away. Everything after ### is the identity, so ImGui still sees one window.
	m_windowTitle = L("Replay Extras") + "###ReplayExtras";

	// Not resizable, and the width does not change with the mode: it is the widest row any
	// mode draws, measured from the font (the menu size setting scales it) and the labels
	// (a translation can be longer). The height fits whatever the mode shows, so it changes
	// only when the mode does - never under the mouse while you aim at a button.
	const float em = LabUi::Em();
	const float gap = 6.0f * em;                          // LabUi::Scope's item spacing
	const float frame = ImGui::GetFontSize() + 10.0f * em; // LabUi::Scope's frame height
	const float padX = 9.0f * em;                          // LabUi::Segment's label padding
	auto keyW = [&](HotkeyManager::Action hotkey) {
		const std::string key = HotkeyManager::DisplayString(HotkeyManager::GetBinding(hotkey));
		return (std::max)(20.0f * em, ImGui::CalcTextSize(key.c_str()).x + 8.0f * em);
	};
	const float segment = 4.0f * em + 4.0f * em + padX * 6.0f + ImGui::CalcTextSize(Messages._1s()).x +
		ImGui::CalcTextSize(Messages._3s()).x + ImGui::CalcTextSize(Messages._9s()).x;
	const float switchRow = 28.0f * em + 8.0f * em;

	const float rows[] = {
		ReplayExtras::ToolButtonWidth(Messages.Rewind()) + gap + segment + gap * 2.0f + keyW(HotkeyManager::Hotkey_ReplayRewind),
		ReplayExtras::ToolButtonWidth(L("Take over").c_str()) + gap + ReplayExtras::ToolButtonWidth(L("Capture inputs").c_str()),
		ReplayExtras::ToolButtonWidth(L("Restart").c_str()) + gap + ReplayExtras::ToolButtonWidth(L("Back to replay").c_str()) +
			gap + frame + gap * 2.0f + keyW(HotkeyManager::Hotkey_LoadReplayState),
		ReplayExtras::ToolButtonWidth(L("Stop and Save...").c_str()) + gap + ReplayExtras::ToolButtonWidth(L("Cancel").c_str()),
		switchRow + ImGui::CalcTextSize(Messages.Keep_input_display_on_replay_pause()).x,
		switchRow + ImGui::CalcTextSize(L("Hide replay input history").c_str()).x,
	};
	float content = 240.0f * em;
	for (float row : rows)
	{
		content = (std::max)(content, row);
	}
	const float width = content + 10.0f * em * 2.0f + ImGui::GetStyle().WindowPadding.x * 2.0f;
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);

	// It sits over the match you are watching: solid enough to read, a touch of the game
	// still showing through.
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void ReplayExtrasWindow::Draw()
{
	if (!m_pWindowContainer)
	{
		return;
	}

	LabUi::Scope look;
	WindowContainer& container = *m_pWindowContainer;

	// The controls keep their places in every mode, so they never move out from under the
	// mouse. No headings: a heading over a single row spends that row saying what the
	// button next to it already says. Whatever is running - a takeover or a capture - is a
	// tinted strip holding its own controls, the same strip the Replays page shows.
	switch (ReplayExtras::CurrentMode(container))
	{
	case ReplayExtras::Mode::Takeover:
		// The takeover's own panel. Rewinding and capturing both need the replay, which you
		// are no longer watching.
		LabUi::BeginBanner("##extras_takeover", LabUi::Accent(0.18f));
		ReplayExtras::DrawTakeoverBody(container, "extras", true);
		LabUi::EndBanner();
		break;

	case ReplayExtras::Mode::Capture:
		// The capture, plus rewind. Taking over is not offered: it would end the replay the
		// capture is reading from.
		LabUi::BeginBanner("##extras_capture", LabUi::Bad(0.16f));
		ReplayExtras::DrawCaptureBody(container, "extras", true);
		LabUi::EndBanner();
		LabUi::BeginCard("##extras_tools");
		ReplayExtras::DrawRewindBody(container, "extras", true);
		LabUi::EndCard();
		break;

	default:
		// Rewind on top (the one people reach for most), the two that leave the plain
		// replay below it.
		LabUi::BeginCard("##extras_tools");
		ReplayExtras::DrawRewindBody(container, "extras", true);
		ReplayExtras::DrawTakeoverBody(container, "extras", true);
		ImGui::SameLine();
		ReplayExtras::DrawCaptureBody(container, "extras", true);
		LabUi::EndCard();
		break;
	}

	// Last, in every mode that has it, so the controls people reach for keep their places.
	// These are set once and then left alone.
	if (ReplayExtras::PauseHudApplies())
	{
		LabUi::BeginCard("##extras_display");
		ReplayExtras::DrawPauseHudBody(container, "extras", true);
		LabUi::EndCard();
	}

	DrawCloseConfirm();
}

void ReplayExtrasWindow::DrawCloseConfirm()
{
	const std::string title = L("Close Replay Extras?") + std::string("##replay_extras_close");

	if (m_askClose)
	{
		ImGui::OpenPopup(title.c_str());
		m_askClose = false;
	}

	// Explicit size, then centre. Centring is a position plus a (0.5, 0.5) pivot, and ImGui
	// can only apply a pivot once it knows how big the window is - an AlwaysAutoResize popup
	// has measured nothing on the frame it appears, so the pivot lands its top-left corner
	// at the centre of the screen and ImGuiCond_Appearing never corrects it afterwards. That
	// is the "modal spawns at the top middle" bug. See docs/ImGuiModalCentering.md.
	const float em = LabUi::Em();
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	ImGui::SetNextWindowSize(ImVec2(400.0f * em, 150.0f * em), ImGuiCond_Appearing);
	if (display.x > 0.0f && display.y > 0.0f)
	{
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
			ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	}

	{ ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel()); bg.w = 0.98f; ImGui::PushStyleColor(ImGuiCol_PopupBg, bg); }
	const bool open = ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_NoResize);
	ImGui::PopStyleColor();
	if (!open)
	{
		return;
	}

	ImGui::TextWrapped("%s", L("Close the Replay Extras window? Rewind, takeover and capture all live in here.").c_str());
	ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
	LabUi::Hint(L("You can bring it back from the mod menu's Replays page, where the same controls also live.").c_str());

	// The buttons at the bottom right; keeping it is the safe answer, so it is the main one.
	const std::string closeIt = L("Close it");
	const std::string keepIt = L("Keep it open");
	const ImGuiStyle& style = ImGui::GetStyle();
	const float buttonsW = ImGui::CalcTextSize(closeIt.c_str()).x + ImGui::CalcTextSize(keepIt.c_str()).x +
		style.FramePadding.x * 4.0f + style.ItemSpacing.x;
	const float bottom = ImGui::GetWindowHeight() - style.WindowPadding.y - ImGui::GetFrameHeight();
	if (ImGui::GetCursorPosY() < bottom)
	{
		ImGui::SetCursorPosY(bottom);
	}
	ImGui::SetCursorPosX((std::max)(style.WindowPadding.x, ImGui::GetWindowWidth() - style.WindowPadding.x - buttonsW));
	if (LabUi::Button(closeIt.c_str()))
	{
		// Closes the popup before the window it belongs to goes away.
		ImGui::CloseCurrentPopup();
		ReplayExtras::SetWindowVisible(false);
	}
	ImGui::SameLine();
	if (LabUi::Button(keepIt.c_str(), true))
	{
		ImGui::CloseCurrentPopup();
	}

	ImGui::EndPopup();
}
