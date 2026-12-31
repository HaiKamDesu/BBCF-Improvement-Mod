#include "DummyActionsPanel.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Seasonal.h"

#include "Core/HotkeyManager.h"
#include "Core/logger.h"
#include "Core/Localization.h"
#include "Core/NativeFileDialog.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "Core/utils.h"
#include "Game/Playbacks/ActionDelay.h"
#include "Game/Playbacks/DummyActionManager.h"
#include "Game/Playbacks/PlaybackManager.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/Scr/ScrStateNames.h"
#include "Game/TasManager.h"
#include "Game/TrainingSide.h"
#include "Game/gamestates.h"
#include "Network/TestLink.h"
#include "Overlay/Window/ScrWindow.h"
#include "Overlay/Window/UnlimitedPlaybackWindow.h"
#include "Overlay/Widget/TasPlaybackEditorView.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

#include <cmath>
#include <map>
#include <set>

#include <algorithm>
#include <string>
#include <vector>

using Manager = DummyActionManager;
using Source = DummyActionManager::Source;
using TriggerType = DummyActionManager::TriggerType;

namespace
{
	const char* kFileDialogToken = "DummyActionsPanel";

	// A playback frame's direction nibble: 5 is neutral, which is also what
	// PlaybackSlot::load_raw_into_slot fills unused frames with.
	const int kNeutralInput = 5;
	// Neutral frames appended after a notation, so a real input is never the final frame.
	const int kNotationTailFrames = 4;

	// Which trigger's source modal is open, for which source, and which of the trigger's
	// actions it is editing (-1 while adding a new one). Trigger_Count means none.
	//
	// Configuration happens on a DRAFT copy of the action, not on the live one. Editing in
	// place meant Cancel had to guess what to undo: a brand new row appeared the moment you
	// picked a source and vanished again if you backed out, and changing the source of an
	// existing row destroyed it if you then cancelled. The draft is committed on Done and
	// thrown away on Cancel, so the list only ever changes when you say so.
	int g_modalTrigger = UnlimitedPlaybackManager::Trigger_Count;
	int g_modalActionIndex = -1;
	Source g_modalSource = Manager::Source_None;
	bool g_modalNeedsOpen = false;
	Manager::Action g_draft;

	// The trigger settings modal edits its TriggerConfig live, because the firing code
	// reads it every frame - so a copy is taken to put back on Cancel.
	UnlimitedPlaybackManager::TriggerConfig g_settingsBackup;
	bool g_settingsBackupValid = false;
	float g_settingsLoopSetup = 0.0f;
	float g_settingsLoopEnding = 0.0f;
	bool g_settingsLoopRestartLab = false;
	int g_settingsLoopRestartMode = 0;
	int g_settingsSelectionMode = 0;

	// Per-modal scratch, only meaningful while that modal is up.
	char g_notationText[256] = "";
	std::string g_notationError;
	int g_notationFrameCount = 0;
	int g_animSelected = -1;
	int g_animCategory = 3;   // 0 normals, 1 specials, 2 common, 3 all
	// The action's delay override, for every source with a modal. File and Burst have none,
	// so theirs is set from the row's right-click menu ("Set delay...").
	bool g_actionDelayOverride = false;
	int g_actionDelay = 0;
	// Set when the modal opens on an existing action: the first frame that has the move list
	// highlights that action's move, so Done without touching the list keeps it.
	bool g_animSelectFromDraft = false;
	char g_animFilter[64] = "";
	int g_pendingCfSlot = 1;
	// New CF slot actions keep a copy by default: that is what can be renamed, saved to a
	// file, sent to another slot and shared in a training file. Off = follow the slot live.
	bool g_pendingCfSlotKeepCopy = true;
	// The modal reopened an action that already holds a copy: Done keeps its frames unless
	// g_cfRecopy asks for the slot's current recording instead.
	bool g_cfEditingCopy = false;
	bool g_cfRecopy = false;
	char g_cfName[128] = "";

	// The frame editor (TasPlaybackEditorView) for an action's own recording, as a normal
	// window: a captured copy is written back into that action on every change; a live CF slot
	// entry opens the slot itself, which the editor writes through. Opened from a row's "Edit
	// recording..." or the CF Recording Slot dialog's "Edit frames...".
	TasPlaybackEditorView g_recordingEditor;
	bool g_recordingEditorNeedsOpen = false;
	int g_recordingEditorTrigger = -1;
	int g_recordingEditorIndex = -1;
	std::string g_cfSlotError;

	// The trigger-settings modal is separate from the source modals: it configures WHEN the
	// trigger fires, not WHAT it plays, so it is reachable whatever the source is.
	int g_settingsTrigger = UnlimitedPlaybackManager::Trigger_Count;
	bool g_settingsNeedsOpen = false;

	// Trigger and action the pending file pick belongs to, since the picker answers on a
	// later frame. Index -1 adds a new action.
	int g_filePickTrigger = UnlimitedPlaybackManager::Trigger_Count;
	int g_filePickIndex = -1;

	// A trigger whose delete needs confirming because it holds several actions.
	int g_confirmClearTrigger = UnlimitedPlaybackManager::Trigger_Count;

	// Dev builds, in a TestLink copy: "dummy.ui <what> [trigger] [index]" puts one of this
	// panel's dialogs or menus on screen, for screenshots of each (see RegisterDevCommands).
	std::string g_devOpen;
	int g_devTrigger = -1;
	bool DevTake(const char* what, int trigger = -1)
	{
		if (g_devOpen != what || (trigger >= 0 && g_devTrigger >= 0 && g_devTrigger != trigger))
			return false;
		g_devOpen.clear();
		return true;
	}

	void BeginFilePick(TriggerType trigger, int actionIndex);

	// Centres a modal as it appears and gives it a starting size, leaving it free to be
	// moved and resized afterwards.
	//
	// The size is the point: centring against a pivot needs a known size, and a window with
	// AlwaysAutoResize has none on the frame it appears - which is why an earlier attempt at
	// this landed everything in the top-left. Asking for a size up front makes
	// ImGuiCond_Appearing work, and dropping AlwaysAutoResize is what makes the window
	// resizable at all.
	// How much room the footer needs below the scrolling body: the separator and its
	// spacing, then the button row. Shared with the fit calculation below, because the two
	// disagreeing is what left a permanent scrollbar - the body reserved less than the
	// footer actually used, so the window was always a few pixels over its own height.
	float ModalFooterReserve()
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		return (style.ItemSpacing.y * 2.0f) + 2.0f + ImGui::GetFrameHeight();
	}

	// Height of the last body drawn, and whether a modal still wants to be sized to it.
	// Measured rather than guessed: a hand-picked default is either too short for a library
	// list or leaves a slab of dead space above the buttons for a one-field form.
	float g_modalBodyContentHeight = 0.0f;
	// Height of the dialog's header line (DialogHeader) with its spacing, measured as drawn.
	float g_modalHeaderHeight = 40.0f;
	bool g_modalFitPending = false;
	// The fit is applied over a few frames, not one: the body's rounded sections size
	// themselves to their content a frame late, so the first measurement comes up short.
	int g_modalFitFrames = 0;

	// Every modal's size, as the user left it, keyed by its window title. ImGui already keeps
	// each of these windows separate (they have distinct titles), but it only persists them
	// through an ini file, which the mod does not write - so they are kept here for the
	// session and logged, so a size someone settles on can be read back and made the default.
	std::map<std::string, ImVec2> g_modalSizes;
	std::map<std::string, ImVec2> g_modalSizesLogged;
	bool g_modalApplyRememberedSize = false;
	// A remembered size was applied: the fit that follows may only make it taller (a size
	// saved before a modal gained a field must not cut that field off), never smaller.
	bool g_modalFitGrowOnly = false;
	ImVec2 g_modalRememberedApplied(0.0f, 0.0f);

	// A clickable label whose hover/press highlight is a faint white wash rather than the
	// theme's blue Header colour, which reads as a selected list row rather than a button.
	//
	// Takes an optional leading glyph drawn in its own colour: the whole thing is one
	// Selectable, with the text painted over it afterwards, so the highlight covers the
	// glyph too.
	bool DrawFaintSelectable(const char* id, const char* glyph, const char* label,
		const ImVec4& glyphColor)
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		const float glyphWidth = glyph ? ImGui::CalcTextSize(glyph).x + 4.0f : 0.0f;
		const float width = glyphWidth + ImGui::CalcTextSize(label).x
			+ (style.FramePadding.x * 2.0f);

		ImGui::PushStyleColor(ImGuiCol_Header,        ImVec4(1.0f, 1.0f, 1.0f, 0.07f));
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive,  ImVec4(1.0f, 1.0f, 1.0f, 0.16f));
		const bool pressed = ImGui::Selectable(id, false, 0, ImVec2(width, 0.0f));
		ImGui::PopStyleColor(3);

		// Painted over the Selectable that was just drawn, straight into the draw list: moving
		// the cursor back to paint it left the layout at a set position ImGui then refused as the
		// end of a window or group.
		const ImVec2 rmin = ImGui::GetItemRectMin();
		const ImVec2 rmax = ImGui::GetItemRectMax();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float y = rmin.y + (rmax.y - rmin.y - ImGui::GetTextLineHeight()) * 0.5f;
		float x = rmin.x + style.FramePadding.x;
		if (glyph)
		{
			draw->AddText(ImVec2(x, y), ImGui::GetColorU32(glyphColor), glyph);
			x += ImGui::CalcTextSize(glyph).x + 4.0f;
			draw->AddText(ImVec2(x, y), ImGui::GetColorU32(ImGuiCol_Text), label);
		}
		else
		{
			draw->AddText(ImVec2(x, y), ImGui::GetColorU32(glyphColor), label);
		}
		return pressed;
	}

	// ---- the dialogs' look (2026-12-16 restyle) ----
	//
	// Every dialog of the panel is drawn the same way, matching the Jukebox and TAS dialogs: no
	// title bar, a header line (an icon in a round field, the title, a faint line saying what it
	// is for, an x to close), the body, then Cancel and the main button at the bottom right.

	// Solid and a little roomier than a menu popup: a dialog over the menu must not let the text
	// behind it show through (the overlay's own see-through setting included).
	struct DialogLook
	{
		DialogLook()
		{
			const float em = LabUi::Em();
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
			ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 9.0f * em);
			ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
			ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.45f));
		}
		~DialogLook()
		{
			ImGui::PopStyleColor(2);
			ImGui::PopStyleVar(3);
		}
	};

	const ImGuiWindowFlags kDialogFlags = ImGuiWindowFlags_NoTitleBar;

	// The header line. Returns true when its x was pressed.
	bool DialogHeader(LabUi::Icon icon, ImU32 iconColour, const char* title, const char* note)
	{
		const float em = LabUi::Em();
		const float side = 30.0f * em;
		const float closeSide = 22.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float lineH = ImGui::GetTextLineHeight();
		const bool twoLines = note && *note;
		const float textH = twoLines ? lineH * 2.0f + 2.0f * em : lineH;
		const float rowH = (std::max)(side, textH);
		const float right = p.x + ImGui::GetContentRegionAvail().x;

		draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + rowH * 0.5f), side * 0.5f, LabUi::Field(), 32);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + rowH * 0.5f), 15.0f * em, iconColour);

		const float textX = p.x + side + 10.0f * em;
		const float textMax = right - closeSide - 8.0f * em;
		const float textY = p.y + (rowH - textH) * 0.5f;
		LabUi::TextEllipsis(draw, ImVec2(textX, textY), textMax, title, LabUi::Text());
		if (twoLines)
			LabUi::TextEllipsis(draw, ImVec2(textX, textY + lineH + 2.0f * em), textMax, note, LabUi::Faint());

		ImGui::SetCursorScreenPos(ImVec2(right - closeSide, p.y + (rowH - closeSide) * 0.5f));
		const bool close = LabUi::IconButton("##dialog_close", LabUi::Icon_Close, closeSide, LabUi::Soft(),
			L("Close without changing anything").c_str(), false);
		ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + rowH));
		ImGui::Dummy(ImVec2(0.0f, 6.0f * LabUi::Em()));
		return close;
	}

	// Cancel and the main button, at the bottom right. Escape is Cancel. Returns 1 for the main
	// button (never while it is disabled), -1 for Cancel, 0 for neither.
	int DialogFooter(const char* primary, bool primaryDisabled = false, const char* primaryTip = nullptr)
	{
		const float em = LabUi::Em();
		const std::string cancel = L("Cancel");
		const float width = ImGui::ButtonWidth(cancel.c_str()) + 6.0f * em + ImGui::ButtonWidth(primary);
		const float x = ImGui::GetContentRegionMax().x - width;
		if (x > ImGui::GetCursorPosX())
			ImGui::SetCursorPosX(x);
		int result = 0;
		if (LabUi::Button(cancel.c_str()))
			result = -1;
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::Button(primary, true, primaryDisabled))
			result = 1;
		if (primaryTip)
			LabUi::ItemTip(primaryTip);
		if (result == 0 && ImGui::IsKeyPressed(ImGuiKey_Escape, false)
			&& ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive())
			result = -1;
		return result;
	}

	// A rounded block of the body that groups related fields (a card, without the page's veil:
	// the Training page dims its cards while its switch is off, and a dialog must not be).
	void BeginSection(const char* id)
	{
		const float em = LabUi::Em();
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row()));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 8.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
		ImGui::BeginChild(id, ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		ImGui::PopStyleVar(3);
		ImGui::PopStyleColor();
	}

	void EndSection()
	{
		ImGui::EndChild();
	}

	// A section's faint caption, above its block.
	void SectionCaption(const char* text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(text);
		ImGui::PopStyleColor();
	}

	// The name of one field, with its explanation on hover; the control follows at `at`.
	void FieldLabel(const char* label, float at, const char* tip)
	{
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label);
		LabUi::ItemTip(tip);
		ImGui::SameLine(at);
	}

	// Where the controls of a dialog's labelled fields start.
	float FieldColumn()
	{
		return 130.0f * LabUi::Em();
	}

	// How a delay reads next to its stepper: "3f early" in gold, or what a late or zero delay does.
	void DelayNote(int frames, bool canFireEarly)
	{
		ImGui::SameLine(0.0f, 8.0f * LabUi::Em());
		ImGui::AlignTextToFramePadding();
		if (frames < 0)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
			ImGui::TextUnformatted(FormatText(L("%df early").c_str(), -frames).c_str());
			ImGui::PopStyleColor();
		}
		else
		{
			ImGui::TextDisabled("%s", frames == 0 ? L("right away").c_str()
				: canFireEarly ? L("late on purpose; below 0 fires early").c_str() : L("late on purpose").c_str());
		}
	}

	// "Override action delay" and, when it is on, the action's own delay. Off, the action plays
	// with its trigger's delay, which is stated so the choice is not made blind. Shared by the
	// source modals and the row's "Set delay...".
	void DrawDelayOverrideControls(TriggerType trigger, const char* id, bool* overrideOn, int* frames)
	{
		const bool canFireEarly = Manager::CanFireEarly(trigger);
		const int triggerDelay = ActionDelay::Clamp(UnlimitedPlaybackManager::Instance().GetTrigger(trigger).delayFrames, canFireEarly);
		ImGui::PushID(id);
		const bool wasOn = *overrideOn;
		LabUi::OptionSwitch("##override", overrideOn, L("Override action delay").c_str(),
			FormatText(L("the trigger's is %df").c_str(), triggerDelay).c_str(),
			canFireEarly
				? L("Off: this action plays with the trigger's delay, like every action without its own. On: it uses the delay below instead, so one action can come out earlier or later than the rest - for example a 2A at 0 and a super at -6 on a wakeup set to -2. Negative fires early, as the trigger's own delay does.").c_str()
				: L("Off: this action plays with the trigger's delay, like every action without its own. On: it uses the delay below instead, so one action can come out later than the rest.").c_str());
		// Switched on: start from what it plays with now, so nothing moves until the value does.
		if (*overrideOn && !wasOn) { *frames = triggerDelay; }
		if (*overrideOn)
		{
			FieldLabel(L("Delay").c_str(), FieldColumn(), canFireEarly
				? L("This action's own delay, in place of the trigger's. Same scale: 0 starts it so it comes out on the dummy's first actionable frame, positive is that many frames late, negative that many early.").c_str()
				: L("This action's own delay, in place of the trigger's: frames to wait after the condition before it starts.").c_str());
			*frames = ActionDelay::Clamp(*frames, canFireEarly);
			LabUi::Stepper("##frames", frames, canFireEarly ? ActionDelay::kMinEarly : 0, ActionDelay::kMax, "%df");
			DelayNote(*frames, canFireEarly);
		}
		ImGui::PopID();
	}

	// A plain centred confirmation, which does not need the fit-and-remember machinery the
	// configuration modals use.
	void CenterModalOnAppearing()
	{
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		if (display.x <= 0.0f || display.y <= 0.0f)
		{
			return;
		}
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
			ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	}

	void RememberModalSize(const char* title)
	{
		const ImVec2 size = ImGui::GetWindowSize();
		if (size.x <= 0.0f || size.y <= 0.0f)
		{
			return;
		}
		g_modalSizes[title] = size;
		// Written through to the saved file, so a size settled on now is the size next
		// session opens at. SetUiSize ignores a value it already holds, so this is not a
		// write per frame.
		Manager::Instance().SetUiSize(title, size.x, size.y);

		// Logged when it changes, so the last line for a modal is the size it was left at.
		const auto logged = g_modalSizesLogged.find(title);
		if (logged == g_modalSizesLogged.end()
			|| fabsf(logged->second.x - size.x) > 1.0f
			|| fabsf(logged->second.y - size.y) > 1.0f)
		{
			g_modalSizesLogged[title] = size;
			LOG(1, "[DummyActions] modal '%s' size %.0fx%.0f\n", title, size.x, size.y);
		}
	}

	void RequestModalFit()
	{
		g_modalFitPending = true;
		g_modalFitFrames = 4;
		g_modalFitGrowOnly = false;
		// Cleared so a fit can never be applied from the previous modal's measurement.
		g_modalBodyContentHeight = 0.0f;
		// A size the user has already settled on beats fitting to content.
		g_modalApplyRememberedSize = true;
	}

	void BeginCenteredModalLayout(const char* title, float width, float height)
	{
		const ImVec2 display = ImGui::GetIO().DisplaySize;

		// Reopened at whatever size it was last left at, centred once.
		ImVec2 rememberedSize(0.0f, 0.0f);
		bool haveRemembered = false;
		{
			const auto it = g_modalSizes.find(title);
			if (it != g_modalSizes.end())
			{
				rememberedSize = it->second;
				haveRemembered = true;
			}
			else
			{
				float savedW = 0.0f;
				float savedH = 0.0f;
				if (Manager::Instance().GetUiSize(title, &savedW, &savedH))
				{
					rememberedSize = ImVec2(savedW, savedH);
					haveRemembered = true;
				}
			}
		}
		if (g_modalApplyRememberedSize && haveRemembered)
		{
			g_modalApplyRememberedSize = false;
			// A chosen size is kept, but still grown if the content no longer fits in it.
			g_modalFitGrowOnly = true;
			g_modalRememberedApplied = rememberedSize;
			ImGui::SetNextWindowSize(rememberedSize, ImGuiCond_Always);
			if (display.x > 0.0f && display.y > 0.0f)
			{
				ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
					ImGuiCond_Always, ImVec2(0.5f, 0.5f));
			}
			return;
		}
		g_modalApplyRememberedSize = false;

		// Once the body has been measured, snap to exactly what it needs. This happens on the
		// frame after the modal appears, so the provisional size below is never really seen.
		bool fittedThisFrame = false;
		if (g_modalFitPending && g_modalBodyContentHeight > 0.0f)
		{
			if (--g_modalFitFrames <= 0)
			{
				g_modalFitPending = false;
			}
			fittedThisFrame = true;
			const ImGuiStyle& style = ImGui::GetStyle();
			float fitted = g_modalBodyContentHeight
				+ ModalFooterReserve()
				+ (style.WindowPadding.y * 2.0f)
				+ g_modalHeaderHeight;   // the dialog's header line
			const float ceiling = display.y > 0.0f ? display.y * 0.85f : height;
			fitted = (std::min)((std::max)(fitted, 120.0f), ceiling);
			if (g_modalFitGrowOnly)
			{
				if (fitted > g_modalRememberedApplied.y + 0.5f)
				{
					g_modalRememberedApplied.y = fitted;
					ImGui::SetNextWindowSize(ImVec2((std::max)(g_modalRememberedApplied.x, width), fitted), ImGuiCond_Always);
				}
				else
				{
					fittedThisFrame = false;
				}
			}
			else
			{
				ImGui::SetNextWindowSize(ImVec2(width, fitted), ImGuiCond_Always);
			}
		}
		else
		{
			ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_FirstUseEver);
		}

		if (display.x <= 0.0f || display.y <= 0.0f)
		{
			return;
		}
		// Re-centred on the frame the size changes. Appearing-only centring places the window
		// for the provisional size and then never again, so a modal that grew or shrank to
		// fit its content was left hanging off-centre from where it first appeared.
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
			fittedThisFrame ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	}

	// Starting size per source. The animation picker needs room for a move list beside a
	// framedata panel, and the library needs room for a list plus its add buttons.
	ImVec2 ModalStartSizeFor(Source source)
	{
		switch (source)
		{
		// Measured in game rather than guessed - these are the sizes these modals were
		// actually resized to, read back out of dummy_actions.ini.
		case Manager::Source_Animation: return ImVec2(549.0f, 498.0f);
		case Manager::Source_Notation:  return ImVec2(423.0f, 190.0f);
		case Manager::Source_CfSlot:
		case Manager::Source_Recording: return ImVec2(420.0f, 235.0f);
		default: break;
		}
		return ImVec2(400.0f, 200.0f);
	}

	// Splits a modal into a scrolling body and a footer that cannot scroll away.
	//
	// Without this the Done and Cancel buttons are simply the last thing in the window, so
	// they leave the view the moment the content is taller than the modal - which for a
	// library list is most of the time.
	void BeginModalBody()
	{
		ImGui::BeginChild("##modal_body", ImVec2(0.0f, -ModalFooterReserve()), 0);
	}

	void EndModalBodyAndSeparate()
	{
		// Measured while still inside the child, where the cursor is relative to its content.
		g_modalBodyContentHeight = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
		ImGui::EndChild();
		ImGui::Dummy(ImVec2(0.0f, 2.0f));
	}

	// The gray caption Unlimited Playback's own context menus use, so these read the same.
	// Faint and a little smaller, with a rule above it unless it opens the menu.
	void ContextMenuHeader(const char* text)
	{
		const float em = LabUi::Em();
		if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1.0f)
		{
			ImGui::Separator();
		}
		ImGui::Dummy(ImVec2(170.0f * em, 0.0f));   // menus no narrower than this
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 0.86f);
		ImGui::TextUnformatted(text);
		ImGui::PopFont();
		ImGui::PopStyleColor();
	}

	void OpenModal(TriggerType trigger, Source source, int actionIndex)
	{
		g_modalTrigger = trigger;
		g_modalActionIndex = actionIndex;
		g_modalSource = source;
		g_modalNeedsOpen = true;
		RequestModalFit();

		// The draft starts from the live action when one is being edited, so reopening a
		// configured row shows what is set; adding starts clean.
		const Manager::Trigger& slot = Manager::Instance().Get(trigger);
		if (actionIndex >= 0 && static_cast<size_t>(actionIndex) < slot.actions.size()
			&& slot.actions[actionIndex].source == source)
		{
			g_draft = slot.actions[actionIndex];
		}
		else
		{
			g_draft = Manager::Action{};
			g_draft.source = source;
		}

		// Seed the scratch from the draft, so the form shows what is set rather than blank.
		const Manager::Action& action = g_draft;
		g_actionDelayOverride = action.delayOverride;
		g_actionDelay = action.delayFrames;
		// A new override starts from what the action plays with now, so switching it on
		// changes nothing until the value is.
		if (!g_actionDelayOverride)
		{
			g_actionDelay = Manager::Instance().EffectiveDelay(trigger, action);
		}
		switch (source)
		{
		case Manager::Source_Notation:
			strncpy_s(g_notationText, action.notation.c_str(), sizeof(g_notationText) - 1);
			g_notationError.clear();
			g_notationFrameCount = static_cast<int>(action.notationFrames.size());
			break;
		case Manager::Source_Animation:
			// Highlighted from the saved name once the modal can see the move list; see
			// g_animSelectFromDraft.
			g_animSelected = -1;
			g_animSelectFromDraft = true;
			g_animFilter[0] = '\0';
			break;
		case Manager::Source_CfSlot:
		case Manager::Source_Recording:
			g_pendingCfSlot = action.cfSlot;
			{
				const bool editing = actionIndex >= 0 && static_cast<size_t>(actionIndex) < slot.actions.size()
					&& slot.actions[actionIndex].source == source;
				g_pendingCfSlotKeepCopy = editing ? source == Manager::Source_Recording : true;
				g_cfEditingCopy = editing && source == Manager::Source_Recording && !action.recordingFrames.empty();
			}
			g_cfRecopy = false;
			strncpy_s(g_cfName, action.recordingName.c_str(), sizeof(g_cfName) - 1);
			g_cfSlotError.clear();
			break;
		default:
			break;
		}
	}

	void ClearModalState()
	{
		g_modalTrigger = UnlimitedPlaybackManager::Trigger_Count;
		g_modalActionIndex = -1;
		g_modalSource = Manager::Source_None;
		g_draft = Manager::Action{};
	}

	// Commits the draft onto the live table: appended as a new action, or written over the
	// one being edited. The only path by which the trigger list changes from a modal.
	void CommitModal()
	{
		if (g_modalTrigger < UnlimitedPlaybackManager::Trigger_Count)
		{
			const TriggerType trigger = static_cast<TriggerType>(g_modalTrigger);
			// Off keeps whatever own value the action had, so switching it back on restores it.
			g_draft.delayOverride = g_actionDelayOverride;
			if (g_actionDelayOverride)
			{
				g_draft.delayFrames = ActionDelay::Clamp(g_actionDelay, Manager::CanFireEarly(trigger));
			}
			if (g_modalActionIndex >= 0)
			{
				Manager::Instance().Replace(trigger, static_cast<size_t>(g_modalActionIndex), g_draft);
			}
			else
			{
				Manager::Instance().Add(trigger, g_draft);
			}
		}
		ClearModalState();
		ImGui::CloseCurrentPopup();
	}

	// Throws the draft away. The live table is left exactly as it was.
	void CancelModal()
	{
		ClearModalState();
		ImGui::CloseCurrentPopup();
	}

	const char* ModalTitleFor(Source source)
	{
		switch (source)
		{
		case Manager::Source_Notation:  return "Input Notation##dummyaction";
		case Manager::Source_File:      return "From File##dummyaction";
		case Manager::Source_Animation: return "Animation##dummyaction";
		case Manager::Source_CfSlot:
		case Manager::Source_Recording: return "CF Recording Slot##dummyaction";
		default: break;
		}
		return "##dummyaction_none";
	}

	void DrawStateDetails(scrState* selected_state)
	{
	    if (!selected_state) {
	        ImGui::TextDisabled("%s", L("Pick a move on the left.").c_str());
	        return;
	    }

	    ImGui::TextUnformatted(ScrStateNames::Display(selected_state->name).c_str());
	    if (ImGui::IsItemHovered()) {
	        ImGui::SetTooltip("%s\nAddr 0x%x", selected_state->name.c_str(), selected_state->addr);
	    }
	    ImGui::Separator();

	    // The numbers people actually look for, on two lines instead of thirteen.
	    ImGui::Text("%s", FormatText(L("%d frames    %d damage    level %d").c_str(),
	        selected_state->frames, selected_state->damage, selected_state->atk_level).c_str());
	    ImGui::Text("%s", FormatText(L("blockstun %d    hitstun %d    hitstop %d").c_str(),
	        selected_state->blockstun, selected_state->hitstun, selected_state->hitstop).c_str());

	    std::string flags;
	    if (selected_state->hit_overhead) { flags += L("overhead") + "  "; }
	    if (selected_state->hit_low) { flags += L("low") + "  "; }
	    if (selected_state->hit_air_unblockable) { flags += L("air unblockable") + "  "; }
	    if (selected_state->fatal_counter) { flags += L("fatal counter") + "  "; }
	    if (!flags.empty()) {
	        ImGui::TextUnformatted(flags.c_str());
	    }

	    if (ImGui::TreeNode(L("Scaling and rating").c_str())) {
	        ImGui::Text("%s", FormatText(L("Starter rating: %d").c_str(), selected_state->starter_rating).c_str());
	        ImGui::Text("%s", FormatText(L("Proration P1: %d    P2: %d").c_str(),
	            selected_state->attack_p1, selected_state->attack_p2).c_str());
	        ImGui::TreePop();
	    }

	    if (ImGui::TreeNode("Frame Breakdown")) {
	        ImGui::ShowHelpMarker("Red numbers are active frames, blue numbers are startup/recovery, black numbers are inactive. \n\nWhite borders are full invul/GP, green borders are partial invul/GP(hover for details). Projectile invul not yet being displayed.\n\n\"Non-deterministic\" frame length means that it is not fixed, landing recovery for example. After a non-deterministic state all values will be +\"n\", representing that would be n frames after the frames in question. They are not wrong, they just can't be statically computed.  \n\nSome are still incorrect, however they should be for the most part pretty obvious, around ~85% are done so far.");
	        auto iter_scr_frames = 1;
	        float window_visible_x2 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
	        ImGuiStyle& style = ImGui::GetStyle();
	        int after_non_deterministic = 0;
	        for (auto& frame_activity : selected_state->frame_activity_status) {
	            if (iter_scr_frames > 500) {//needed to limit the amount of drawn frames to keep it from crashing on way too long states(rp based probably/too many branches prob)
	                ImGui::Text("+ Too long to show all"); 
	                break; }


	            auto color = IM_COL32(0, 255, 255, 255);

	            if (frame_activity == FrameActivity::Active || frame_activity == FrameActivity::NonDeterministicAcive) {
	                color = IM_COL32(255, 0, 0, 255);
	            }

	            ImGui::PushStyleColor(ImGuiCol_Text, color);
	            //ImGui::PushStyleColor(ImGuiCol_TextBg, ImVec4(0.0f, 1.0f, 0.0f, 1.0f));
	            if (frame_activity == FrameActivity::NonDeterministicAcive || frame_activity == FrameActivity::NonDeterministicInactive) {
	                ImGui::Text("Non Deterministic");// check jin's NmlAtk5B, seems to be wrong, should start hitbox at frame 7 not 8. jn201_03's sprite call says 2 frames, but actually is 3 frames long
	                after_non_deterministic = 1;
	            }
	            else {
	                if (after_non_deterministic) {
	                    ImGui::Text("+%d", after_non_deterministic);
	                    after_non_deterministic++;
	                }
	                else {
	                    ImGui::Text("%d", iter_scr_frames);
	                }
	            }
	            auto invuln_color = IM_COL32(50, 50, 50, 255);
	            if (selected_state->frame_invuln_status.at(iter_scr_frames - 1) == FrameInvuln::All) {
	                invuln_color = IM_COL32(200, 200, 200, 255);
	            }
	            else if (selected_state->frame_invuln_status.at(iter_scr_frames - 1) != FrameInvuln::None) {//its not none and its not full invuln, this is where the permutations come in
	                invuln_color = IM_COL32(100, 200, 100, 255);
	            }
	            ImGui::GetWindowDrawList()->AddRect(ImVec2(ImGui::GetItemRectMin().x - 1.5f, ImGui::GetItemRectMin().y - 1),
	                ImVec2(ImGui::GetItemRectMax().x + 2, ImGui::GetItemRectMax().y + 1),
	                invuln_color);//draws the square around representing invuln
	            ImVec2 mousePos = ImGui::GetMousePos();
	            if ((mousePos.x >= ImGui::GetItemRectMin().x - 1.5f && mousePos.x <= ImGui::GetItemRectMax().x + 2 &&
	                mousePos.y >= ImGui::GetItemRectMin().y - 1 && mousePos.y <= ImGui::GetItemRectMax().y + 1))
	            {
	                ImGui::BeginTooltip();
	                ImGui::PushTextWrapPos(450.0f);
	                ImGui::Text("Invuln/GP: %s", interpret_frame_invuln_enum(selected_state->frame_invuln_status.at(iter_scr_frames - 1)).c_str());
	                ImGui::PopTextWrapPos();
	                ImGui::EndTooltip();
	            }
	            ImGui::PopStyleColor();
	            float last_button_x2 = ImGui::GetItemRectMax().x;
	            float next_button_x2 = last_button_x2 + style.ItemSpacing.x + 10.0f; // Expected position if next button was on same line
	            if (iter_scr_frames < selected_state->frame_activity_status.size() && next_button_x2 < window_visible_x2)
	                ImGui::SameLine();
	            iter_scr_frames++;
	        }

	        for (auto& ea_state_pair : selected_state->frame_EA_effect_pairs) {
	            if (selected_state->frame_EA_effect_pairs.size() > 10) { break;//this is necessary because if you spawn an enourmous amount, the vertices crash. Happened with arakunes "UltimateAntiAirShotOD"
	            }
	            iter_scr_frames = 1;
	            auto frames_before_ptr = &ea_state_pair.first;
	            std::vector<FrameActivity>* frame_activity_status_ptr = &ea_state_pair.second.frame_activity_status;
	            //std::string fstring = "A";
	            if (!std::any_of(frame_activity_status_ptr->begin(), 
	                frame_activity_status_ptr->end(), 
	                [](FrameActivity frame_activity) {
	                    return frame_activity == FrameActivity::Active;})
	                ) {
	                continue;
	            }
	            //if (std::find(frame_activity_status_ptr->begin(), frame_activity_status_ptr->end(), fstring) != frame_activity_status_ptr->end()) {
	           //     continue;
	           // }
	            ImGui::Text("%s", ea_state_pair.second.name.c_str());
	            //will not draw unless there are active frames on the EA state
            
	            std::vector<FrameActivity> temp_vect = {};
	            for (int i = 0; i < *frames_before_ptr; i++) {
	                temp_vect.push_back(FrameActivity::Padding); //adds the padding frames
	            }
	            temp_vect.insert(temp_vect.end(), frame_activity_status_ptr->begin(), frame_activity_status_ptr->end());
	            for (auto& frame_activity : temp_vect) {
	                auto color = IM_COL32(0, 255, 255, 255);
	                if (frame_activity == FrameActivity::Active) {
	                    color = IM_COL32(255, 0, 0, 255);
	                }
	                else if (frame_activity == FrameActivity::Padding) {
	                    color = IM_COL32(0, 0, 0, 255);
	                }

	                ImGui::PushStyleColor(ImGuiCol_Text, color);
	                //ImGui::PushStyleColor(ImGuiCol_TextBg, ImVec4(0.0f, 1.0f, 0.0f, 1.0f));
	                ImGui::Text("%d", iter_scr_frames);
	                ImGui::GetWindowDrawList()->AddRect(ImVec2(ImGui::GetItemRectMin().x - 1.5f, ImGui::GetItemRectMin().y - 1),
	                    ImVec2(ImGui::GetItemRectMax().x + 2, ImGui::GetItemRectMax().y + 1),
	                    IM_COL32(50, 50, 50, 255));//draws the square around
	                ImGui::PopStyleColor();
	                float last_button_x2 = ImGui::GetItemRectMax().x;
	                float next_button_x2 = last_button_x2 + style.ItemSpacing.x + 10.0f; // Expected position if next button was on same line
	                if (iter_scr_frames < temp_vect.size() && next_button_x2 < window_visible_x2)
	                    ImGui::SameLine();
	                iter_scr_frames++;
	            }
	        }
	        ImGui::TreePop();
	    }
	    ImGui::Text("Whiff_cancels:", selected_state->fatal_counter);
	    for (std::string name : selected_state->whiff_cancel) {
	        ImGui::Text("    %s", name.c_str());
	    }
	    ImGui::Text("Hit_or_block_cancels(gatlings):", selected_state->fatal_counter);
	    int item_view_len;
	    if (selected_state->hit_or_block_cancel.size() > 5) {
	        item_view_len = 100;
	    }
	    else {
	        item_view_len = selected_state->hit_or_block_cancel.size() * 20;
	    }
	    ImGui::BeginChild("item view", ImVec2(0, item_view_len));
	    for (std::string name : selected_state->hit_or_block_cancel) {
	        ImGui::Text("    %s", name.c_str());
	    }
	    ImGui::EndChild();
	}

	// How each trigger fires, rather than what it plays: this is the config that used to sit
	// in the Playback Library window behind a trigger-type dropdown, where only one trigger's
	// worth of it was reachable at a time.
	void DrawTriggerSettingsModal()
	{
		if (g_settingsTrigger >= UnlimitedPlaybackManager::Trigger_Count)
		{
			return;
		}
		const TriggerType trigger = static_cast<TriggerType>(g_settingsTrigger);
		// Titled per trigger so each one keeps its own remembered size: the loop carries a
		// hotkey, two times, a reset mode and a snapshot button, and the rest carry three
		// fields.
		const std::string titleText = FormatText("%s settings##dummyaction%d",
			L(Manager::TriggerLabel(trigger)).c_str(), static_cast<int>(trigger));
		const char* title = titleText.c_str();

		if (g_settingsNeedsOpen)
		{
			ImGui::OpenPopup(title);
			g_settingsNeedsOpen = false;
		}
		const float em = LabUi::Em();
		// Sized for the loop, which carries the most controls of any trigger; the others are
		// fitted to their content on the next frame.
		BeginCenteredModalLayout(title, 470.0f * em,
			trigger == UnlimitedPlaybackManager::Trigger_OnLoop ? 560.0f * em : 330.0f * em);
		DialogLook look;
		if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoScrollbar | kDialogFlags))
		{
			// Dismissed by clicking away rather than by a button, so nothing reset the state.
			g_settingsTrigger = UnlimitedPlaybackManager::Trigger_Count;
			return;
		}

		UnlimitedPlaybackManager& playback = UnlimitedPlaybackManager::Instance();
		UnlimitedPlaybackManager::TriggerConfig& config = playback.GetTrigger(trigger);

		RememberModalSize(title);

		const float headerTop = ImGui::GetCursorPosY();
		const bool closePressed = DialogHeader(LabUi::Icon_Settings, LabUi::Accent(),
			FormatText(L("%s settings").c_str(), L(Manager::TriggerLabel(trigger)).c_str()).c_str(),
			FormatText(L("Fires %s.").c_str(), L(Manager::TriggerWhen(trigger)).c_str()).c_str());
		g_modalHeaderHeight = ImGui::GetCursorPosY() - headerTop;

		BeginModalBody();
		const float column = FieldColumn();

		// The loop has no cooldown or delay of its own - its pacing is the setup and ending
		// times below.
		if (trigger != UnlimitedPlaybackManager::Trigger_OnLoop)
		{
			// The conditions the game counts toward, so the only ones that can be
			// anticipated: blockstun and hitstun count down, and wakeup and tech count up to
			// the frame the dummy becomes actionable.
			const bool canFireEarly = Manager::CanFireEarly(trigger);

			SectionCaption(L("Timing").c_str());
			BeginSection("##timing");
			FieldLabel(L("Delay").c_str(), column, canFireEarly
				? L("Frames between the condition and the action. Positive waits, for making a reversal late on purpose. NEGATIVE fires early, which is how a reversal's motion gets delivered before the dummy is actionable so the attack lands on the first frame it can - about the length of the motion, so -3 for a 623C. Only wakeup, the block gap, on hit and throw tech can go negative, because those are the conditions the game counts toward and can therefore be anticipated.").c_str()
				: L("Frames to wait after the trigger condition before the action starts, for making a reversal late on purpose.").c_str());
			// Only a condition the game counts down to can be anticipated.
			if (!canFireEarly && config.delayFrames < 0)
			{
				config.delayFrames = 0;
			}
			LabUi::Stepper("##trigger_delay", &config.delayFrames, canFireEarly ? -60 : 0, 999, "%df");
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::AlignTextToFramePadding();
			if (config.delayFrames < 0)
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
				ImGui::TextUnformatted(FormatText(L("%df early").c_str(), -config.delayFrames).c_str());
				ImGui::PopStyleColor();
			}
			else
			{
				ImGui::TextDisabled("%s", config.delayFrames == 0 ? L("right away").c_str()
					: canFireEarly ? L("late on purpose; below 0 fires early").c_str() : L("late on purpose").c_str());
			}
			// Which actions this is the delay of: the ones that do not set their own.
			{
				const Manager::Trigger& slot = Manager::Instance().Get(trigger);
				int overriding = 0;
				for (const Manager::Action& one : slot.actions)
				{
					if (one.delayOverride) { ++overriding; }
				}
				if (overriding > 0)
				{
					LabUi::Hint(FormatText(L("Used by every action without its own delay. %d of %d set their own (Override action delay).").c_str(),
						overriding, static_cast<int>(slot.actions.size())).c_str());
				}
			}

			FieldLabel(L("Cooldown").c_str(), column,
				L("Blocks this trigger from firing again for this many frames after it activates.").c_str());
			if (config.cooldownFrames < 1)
			{
				config.cooldownFrames = 1;
			}
			LabUi::Stepper("##trigger_cooldown", &config.cooldownFrames, 1, 999, "%df");
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", L("before it can fire again").c_str());
			EndSection();
		}

		SectionCaption(L("Actions").c_str());
		BeginSection("##actions");
		// With more than one action, how the trigger chooses between them - the same three
		// orders the Playback Library offered, since a trigger's list is what a library was.
		if (Manager::Instance().Get(trigger).actions.size() > 1)
		{
			FieldLabel(L("Picking order").c_str(), column,
				L("How the trigger chooses between its actions when it fires. Only actions that are on are considered.").c_str());
			int mode = Manager::Instance().Get(trigger).selectionMode;
			const std::string modeNames[] = { L("Random"), L("In order"), L("No repeats") };
			const char* modes[] = { modeNames[0].c_str(), modeNames[1].c_str(), modeNames[2].c_str() };
			if (LabUi::Segment("##trigger_picking", modes, IM_ARRAYSIZE(modes), &mode))
			{
				Manager::Instance().SetSelectionMode(trigger, mode);
			}
		}
		LabUi::OptionSwitch("##mirror", &config.autoMirror, L("Mirror for the other side").c_str(),
			L("so a forward motion stays forward").c_str(),
			L("Flips left and right when the dummy is on the opposite side from the one this action was written or recorded on, so a forward motion stays forward. Turn it off for something that depends on an absolute direction, like a corner setup.").c_str());
		EndSection();

		if (trigger == UnlimitedPlaybackManager::Trigger_KeyPress)
		{
			SectionCaption(L("Hotkey").c_str());
			BeginSection("##hotkey");
			FieldLabel(L("Hotkey").c_str(), column,
				L("The key that fires this trigger. It is a global binding, shared with the Settings window's Hotkeys.").c_str());
			DrawPlaybackHotkeyBind(playback, HotkeyManager::Hotkey_UnlimitedPlaybackTrigger);
			EndSection();
		}

		if (trigger == UnlimitedPlaybackManager::Trigger_OnLoop)
		{
			SectionCaption(L("Loop").c_str());
			BeginSection("##loop");
			FieldLabel(L("Start and stop hotkey").c_str(), column + 30.0f * em,
				L("The key that starts the loop, and stops it again. It is a global binding, shared with the Settings window's Hotkeys.").c_str());
			DrawPlaybackHotkeyBind(playback, HotkeyManager::Hotkey_UnlimitedPlaybackLoop);

			float setupSeconds = playback.GetLoopSetupSeconds();
			FieldLabel(L("Setup time").c_str(), column + 30.0f * em,
				L("How long the loop waits before each run, so you can get into position.").c_str());
			if (LabUi::StepperF("##loop_setup", &setupSeconds, 0.0f, 60.0f, 0.5f, "%.1fs"))
			{
				playback.SetLoopSetupSeconds(setupSeconds);
			}

			float endingSeconds = playback.GetLoopEndingSeconds();
			FieldLabel(L("Ending time").c_str(), column + 30.0f * em,
				L("How long the loop lets the run play out before resetting.").c_str());
			if (LabUi::StepperF("##loop_ending", &endingSeconds, 0.0f, 60.0f, 0.5f, "%.1fs"))
			{
				playback.SetLoopEndingSeconds(endingSeconds);
			}
			EndSection();

			SectionCaption(L("Between runs").c_str());
			BeginSection("##loop_reset");
			bool restartLab = playback.GetLoopRestartLabState();
			if (LabUi::OptionSwitch("##restart_lab", &restartLab, L("Reset the lab between runs").c_str(),
					L("positions, health and meter").c_str(),
					L("Puts the lab back to its reset position before every run, so each one starts the same.").c_str()))
			{
				playback.SetLoopRestartLabState(restartLab);
			}
			FieldLabel(L("Reset position").c_str(), column,
				L("Where both characters stand when the lab resets between runs. \"Where I set it\" uses a position you save with the button below.").c_str());
			static const char* kResetModes[] = { "Middle", "Left corner", "Right corner", "Where I set it" };
			const std::string resetNames[] = { L(kResetModes[0]), L(kResetModes[1]), L(kResetModes[2]), L(kResetModes[3]) };
			const char* resetLabels[] = { resetNames[0].c_str(), resetNames[1].c_str(), resetNames[2].c_str(), resetNames[3].c_str() };
			int restartMode = playback.GetLoopRestartMode();
			if (LabUi::Segment("##reset_position", resetLabels, 4, &restartMode))
			{
				playback.SetLoopRestartMode(restartMode);
			}
			if (playback.GetLoopRestartMode() == UnlimitedPlaybackManager::LoopReset_Custom)
			{
				ImGui::SetCursorPosX(column);
				if (LabUi::IconTextButton("##save_position", LabUi::Icon_Pin, L("Save the current position").c_str()))
				{
					playback.CaptureLoopCustomSnapshot();
				}
				ImGui::SameLine(0.0f, 8.0f * em);
				ImGui::AlignTextToFramePadding();
				if (playback.HasLoopCustomSnapshot())
				{
					ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Good()));
					ImGui::TextUnformatted(L("saved").c_str());
					ImGui::PopStyleColor();
				}
				else
				{
					ImGui::TextDisabled("%s", L("nothing saved yet").c_str());
				}
			}
			EndSection();
		}

		EndModalBodyAndSeparate();
		const int answer = DialogFooter(L("Done").c_str(), false,
			L("Cancel puts these settings back. A hotkey you rebound stays rebound - that is a global binding, not part of this trigger.").c_str());
		if (answer > 0)
		{
			g_settingsBackupValid = false;
			g_settingsTrigger = UnlimitedPlaybackManager::Trigger_Count;
			// The delay, cooldown and mirror flag live in the saved file too.
			Manager::Instance().Save();
			ImGui::CloseCurrentPopup();
		}
		else if (answer < 0 || closePressed)
		{
			if (g_settingsBackupValid)
			{
				playback.GetTrigger(trigger) = g_settingsBackup;
				playback.SetLoopSetupSeconds(g_settingsLoopSetup);
				playback.SetLoopEndingSeconds(g_settingsLoopEnding);
				playback.SetLoopRestartLabState(g_settingsLoopRestartLab);
				playback.SetLoopRestartMode(g_settingsLoopRestartMode);
				Manager::Instance().SetSelectionMode(trigger, g_settingsSelectionMode);
				g_settingsBackupValid = false;
			}
			g_settingsTrigger = UnlimitedPlaybackManager::Trigger_Count;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	// ---- source pickers, shared by "+ Add Action" and a trigger row's "+" ----

	// Offers every source the trigger accepts and starts configuring the chosen one as a NEW
	// action of that trigger. Nothing is written until the modal is saved.
	void DrawSourceMenuItems(TriggerType trigger)
	{
		ContextMenuHeader(L("Take its inputs from").c_str());
		static const Source kSources[] = {
			Manager::Source_Notation, Manager::Source_File,
			Manager::Source_Animation, Manager::Source_CfSlot, Manager::Source_Burst,
		};
		for (Source source : kSources)
		{
			// Which sources this trigger takes at all - burst only answers a hit, and
			// animations are not offered on hit or on block. See SourceAllowedForTrigger.
			if (!Manager::SourceAllowedForTrigger(source, trigger))
			{
				continue;
			}
			if (ImGui::MenuItem(L(Manager::SourceLabel(source)).c_str()))
			{
				if (source == Manager::Source_Burst)
				{
					// Nothing to configure, so no modal - the row appears straight away.
					Manager::Action burst;
					burst.source = Manager::Source_Burst;
					Manager::Instance().Add(trigger, burst);
				}
				else if (source == Manager::Source_File)
				{
					// A file has exactly one thing to choose, so a window to host a "pick a
					// file" button is a step for nothing. Straight to the OS picker; the
					// answer commits the row when it arrives.
					BeginFilePick(trigger, -1);
				}
				else
				{
					OpenModal(trigger, source, -1);
				}
			}
		}
	}

	void DrawAddActionButton()
	{
		Manager& manager = Manager::Instance();
		const bool anyConfigured = manager.AssignedCount() > 0;

		// An outlined button with a plus, under the list (2026-12-13 Training page redesign).
		{
			const float em = LabUi::Em();
			const std::string label = L("Add an action");
			const float h = ImGui::GetFrameHeight();
			const ImVec2 size(10.0f * em + 12.0f * em + 6.0f * em + ImGui::CalcTextSize(label.c_str()).x + 10.0f * em, h);
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			if (ImGui::InvisibleButton("##dummy_add_action_btn", size))
			{
				ImGui::OpenPopup("##dummy_add_action");
			}
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (ImGui::IsItemHovered())
				draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), LabUi::RowHover(), 5.0f * em);
			draw->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), LabUi::Line(), 5.0f * em, 0, 1.0f);
			LabUi::DrawIcon(draw, LabUi::Icon_Plus, ImVec2(pos.x + 10.0f * em + 6.0f * em, pos.y + h * 0.5f), 12.0f * em, LabUi::Good());
			draw->AddText(ImVec2(pos.x + 10.0f * em + 12.0f * em + 6.0f * em, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
				LabUi::Soft(), label.c_str());
		}

		// Only worth offering when there is something to clear. Behind a confirmation
		// because it throws away every trigger and every action in them at once.
		if (anyConfigured)
		{
			ImGui::SameLine(0.0f, 12.0f);
			ImGui::AlignTextToFramePadding();
			if (DrawFaintSelectable("##dummy_clear_all_btn", nullptr, L("Clear All").c_str(),
					ImVec4(0.90f, 0.35f, 0.35f, 1.0f)))
			{
				ImGui::OpenPopup(L("Clear every dummy action?").c_str());
			}
		}

		if (DevTake("clearall")) { ImGui::OpenPopup(L("Clear every dummy action?").c_str()); }
		if (DevTake("addmenu")) { ImGui::OpenPopup("##dummy_add_action"); }
		CenterModalOnAppearing();
		{
			DialogLook look;
			ImGui::SetNextWindowSize(ImVec2(400.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
			if (ImGui::BeginPopupModal(L("Clear every dummy action?").c_str(), nullptr,
					ImGuiWindowFlags_AlwaysAutoResize | kDialogFlags))
			{
				const bool closePressed = DialogHeader(LabUi::Icon_Trash, LabUi::Bad(),
					L("Clear every dummy action?").c_str(),
					FormatText(L("%d triggers, %d actions").c_str(), static_cast<int>(manager.AssignedCount()), [&]() {
						int n = 0;
						for (TriggerType t : Manager::TriggerOrder()) { n += static_cast<int>(manager.Get(t).actions.size()); }
						return n;
					}()).c_str());
				LabUi::Hint(L("This removes every trigger and every action in them. Export the training file first if you want to keep them.").c_str());
				ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
				const int answer = DialogFooter(L("Clear All").c_str());
				if (answer > 0)
				{
					manager.ClearAll();
				}
				if (answer != 0 || closePressed)
				{
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		}

		if (ImGui::BeginPopup("##dummy_add_action"))
		{
			ContextMenuHeader(L("Trigger type").c_str());
			// Every trigger, not only the empty ones: adding to a trigger that already has
			// actions is how a set is built, and the count says which ones those are.
			for (TriggerType trigger : Manager::TriggerOrder())
			{
				const size_t count = manager.Get(trigger).actions.size();
				const std::string label = count == 0
					? L(Manager::TriggerLabel(trigger))
					: FormatText("%s  (%d)", L(Manager::TriggerLabel(trigger)).c_str(),
						static_cast<int>(count));
				if (ImGui::BeginMenu(label.c_str()))
				{
					DrawSourceMenuItems(trigger);
					ImGui::EndMenu();
				}
			}
			ImGui::EndPopup();
		}
	}

	// Colours shared by the rows, so on and off read the same everywhere.
	const ImVec4 kDetailColor(0.72f, 0.72f, 0.72f, 1.0f);
	const ImVec4 kDetailOffColor(0.45f, 0.45f, 0.45f, 1.0f);
	const ImVec4 kBrokenColor(0.85f, 0.65f, 0.35f, 1.0f);
	const ImVec4 kFiredColor(0.45f, 0.92f, 0.45f, 1.0f);
	// The action that went off, under its trigger: the same flash, a darker green, so the
	// trigger row and the action row read as one event without looking identical.
	const ImVec4 kActionFiredColor(0.28f, 0.70f, 0.28f, 1.0f);
	const ImVec4 kDeleteColor(0.90f, 0.35f, 0.35f, 1.0f);
	// How far the action rows sit in from the trigger row, so they read as its contents.
	const float kActionIndent = 26.0f;
	const char* kActionDragPayload = "BBCFIM_DUMMY_ACTIONS";

	// Row selection, per trigger: ctrl-click toggles, shift-click ranges, plain click picks
	// one - the Playback Library's rows had exactly this, and a set of thirty recordings
	// is unmanageable without it.
	std::map<int, std::set<int>> g_selection;
	std::map<int, int> g_selectionAnchor;

	void ApplySelectionClick(std::set<int>& selection, int& anchor, int clicked, bool ctrl, bool shift)
	{
		if (ctrl)
		{
			if (selection.count(clicked)) { selection.erase(clicked); } else { selection.insert(clicked); }
			anchor = clicked;
		}
		else if (shift && anchor >= 0)
		{
			selection.clear();
			for (int k = (std::min)(anchor, clicked); k <= (std::max)(anchor, clicked); ++k) { selection.insert(k); }
		}
		else
		{
			selection.clear();
			selection.insert(clicked);
			anchor = clicked;
		}
	}

	// The indices a row operation applies to: the selection when the row is part of one,
	// otherwise just the row.
	std::vector<size_t> RowGroup(TriggerType trigger, int index)
	{
		const std::set<int>& selection = g_selection[trigger];
		std::vector<size_t> group;
		if (selection.size() > 1 && selection.count(index))
		{
			for (int i : selection) { group.push_back(static_cast<size_t>(i)); }
		}
		else
		{
			group.push_back(static_cast<size_t>(index));
		}
		std::sort(group.begin(), group.end());
		return group;
	}

	// Drag payload: which trigger's rows, and which.
	struct ActionDragPayload
	{
		int trigger = 0;
		int count = 0;
		int indices[64] = {};
	};

	// What a row asks the block to do once the list is no longer being walked.
	struct RowRequest
	{
		std::vector<size_t> remove;
		int editIndex = -1;
		int renameIndex = -1;
		int keepCopyIndex = -1;
		int editRecordingIndex = -1;
		int sendIndex = -1;
		int saveIndex = -1;
		int setIndexOf = -1;
		int setDelayOf = -1;
		std::vector<size_t> moveFrom;
		int moveInsertion = -1;
	};

	// Modals raised from a row, drawn at block scope (they cannot live inside the scrolling
	// child). Which trigger they belong to is g_rowModalTrigger; the index is inside.
	int g_rowModalTrigger = UnlimitedPlaybackManager::Trigger_Count;
	int g_rowModalIndex = -1;
	int g_rowModalSlot = 1;
	int g_rowModalNewIndex = 1;
	int g_rowModalDelay = 0;
	bool g_rowModalDelayOverride = false;
	std::vector<size_t> g_rowModalDelayGroup;
	char g_rowModalName[128] = "";
	std::vector<size_t> g_rowModalRemove;
	enum RowModal { RowModal_None, RowModal_Send, RowModal_Rename, RowModal_SetIndex, RowModal_SetDelay, RowModal_ConfirmRemove };
	RowModal g_rowModal = RowModal_None;
	bool g_rowModalNeedsOpen = false;

	// The pending "save this action to a playback file" pick.
	const char* kSaveDialogToken = "DummyActionsPanelSave";
	int g_saveTrigger = UnlimitedPlaybackManager::Trigger_Count;
	int g_saveIndex = -1;

	// Which actions carry a frame buffer of their own that can be sent to a slot or written
	// to a file. A CF slot action IS a slot, an animation has no inputs.
	bool ActionHasOwnFrames(const Manager::Action& action)
	{
		return action.source == Manager::Source_Recording || action.source == Manager::Source_Notation
			|| action.source == Manager::Source_File;
	}

	// A captured recording is the slot's raw memory, two bytes per frame (input byte, then a
	// zero); the frame editor works on one byte per frame. Same conversion as the playback
	// library's entries (CompactPlaybackBytes / ExpandPlaybackBytes). Handing the raw bytes to
	// the editor showed every frame followed by a fake neutral one, and Trim cut one byte off
	// the front, shifting every frame after it.
	std::vector<char> CompactRecording(const std::vector<char>& raw)
	{
		std::vector<char> compact;
		compact.reserve(raw.size() / 2);
		for (size_t i = 0; i + 1 < raw.size(); i += 2) { compact.push_back(raw[i]); }
		return compact;
	}

	std::vector<char> ExpandRecording(const std::vector<char>& compact)
	{
		std::vector<char> raw;
		raw.reserve(compact.size() * 2);
		for (char input : compact) { raw.push_back(input); raw.push_back(0); }
		return raw;
	}

	// "Edit recording..." on a row.
	void OpenRecordingEditor(TriggerType trigger, int index)
	{
		const Manager::Trigger& slot = Manager::Instance().Get(trigger);
		if (index < 0 || static_cast<size_t>(index) >= slot.actions.size()) { return; }
		const Manager::Action& action = slot.actions[index];
		bool opened = false;
		if (action.source == Manager::Source_Recording)
		{
			const std::string name = action.recordingName.empty()
				? FormatText(L("Slot %d").c_str(), action.cfSlot) : action.recordingName;
			opened = g_recordingEditor.OpenBuffer(name, CompactRecording(action.recordingFrames), action.recordingFacingLeft);
		}
		else if (action.source == Manager::Source_CfSlot)
		{
			opened = g_recordingEditor.OpenCfSlot(action.cfSlot);
		}
		if (!opened) { return; }
		g_recordingEditor.SetLiveApply(true);
		g_recordingEditorTrigger = static_cast<int>(trigger);
		g_recordingEditorIndex = index;
		g_recordingEditorNeedsOpen = true;
	}

	// A normal window, not a modal: the game keeps running behind it, so the recording can be
	// edited and tried in turn. Live by default (TasPlaybackEditorView::SetLiveApply).
	void DrawRecordingEditorWindow()
	{
		if (!g_recordingEditor.IsOpen()) { return; }
		if (g_recordingEditorNeedsOpen)
		{
			const ImVec2 center(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f);
			ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
			ImGui::SetNextWindowSize(ImVec2(760.0f, 560.0f), ImGuiCond_FirstUseEver);
			ImGui::SetNextWindowFocus();
			g_recordingEditorNeedsOpen = false;
		}
		bool open = true;
		// The mod's look around the frame editor too (it is drawn in it already): solid enough
		// to read over the game, and no smaller than its toolbar.
		LabUi::Scope look;
		const float em = LabUi::Em();
		ImGui::SetNextWindowSizeConstraints(ImVec2(520.0f * em, 320.0f * em), ImVec2(FLT_MAX, FLT_MAX));
		ImGui::SetNextWindowBgAlpha(0.97f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * em, 10.0f * em));
		const bool visible = ImGui::Begin((L("Edit recording") + "###dummyrecording").c_str(), &open, ImGuiWindowFlags_NoCollapse);
		ImGui::PopStyleVar(2);
		if (visible)
		{
			// What is being edited, and that it plays as it changes.
			{
				const Manager::Trigger& slot = Manager::Instance().Get(static_cast<TriggerType>(g_recordingEditorTrigger));
				std::string what = L(Manager::TriggerLabel(static_cast<TriggerType>(g_recordingEditorTrigger)));
				if (g_recordingEditorIndex >= 0 && static_cast<size_t>(g_recordingEditorIndex) < slot.actions.size())
				{
					what += "  -  " + Manager::ActionDisplay(slot.actions[g_recordingEditorIndex]);
				}
				const ImVec2 p = ImGui::GetCursorScreenPos();
				const float side = ImGui::GetFrameHeight();
				LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Edit, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 14.0f * em, LabUi::Accent());
				ImGui::Dummy(ImVec2(side, side));
				ImGui::SameLine(0.0f, 6.0f * em);
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(what.c_str());
				ImGui::SameLine(0.0f, 10.0f * em);
				ImGui::TextDisabled("%s", L("changes play right away").c_str());
				LabUi::ItemTip(L("Each change is written into the action as you make it, so the next time the trigger fires it plays the edited recording. Cancel in the editor puts the recording back as it was when you opened it.").c_str());
			}
			switch (g_recordingEditor.Draw())
			{
			case TasPlaybackEditorView::Outcome::Saved:
			{
				Manager& manager = Manager::Instance();
				const TriggerType trigger = static_cast<TriggerType>(g_recordingEditorTrigger);
				const Manager::Trigger& slot = manager.Get(trigger);
				if (g_recordingEditorIndex >= 0 && static_cast<size_t>(g_recordingEditorIndex) < slot.actions.size()
					&& slot.actions[g_recordingEditorIndex].source == Manager::Source_Recording)
				{
					// A live slot was written through by the editor itself; a copy is ours.
					Manager::Action action = slot.actions[g_recordingEditorIndex];
					action.recordingFrames = ExpandRecording(g_recordingEditor.Frames());
					action.recordingFacingLeft = g_recordingEditor.FacingLeft();
					manager.Replace(trigger, static_cast<size_t>(g_recordingEditorIndex), action);
				}
				break;
			}
			case TasPlaybackEditorView::Outcome::Closed:
				open = false;
				break;
			default:
				break;
			}
		}
		ImGui::End();
		if (!open)
		{
			g_recordingEditor.Close();
		}
	}

	// "Keep a copy" on a live CF slot action: capture the slot now and make it a recording.
	void KeepSlotCopy(TriggerType trigger, int index)
	{
		Manager& manager = Manager::Instance();
		const Manager::Trigger& slot = manager.Get(trigger);
		if (index < 0 || static_cast<size_t>(index) >= slot.actions.size()) { return; }
		Manager::Action action = slot.actions[index];
		if (action.source != Manager::Source_CfSlot) { return; }
		std::vector<char> frames;
		bool facingLeft = false;
		if (!UnlimitedPlaybackManager::Instance().ReadSlotRecording(action.cfSlot, &frames, &facingLeft) || frames.empty())
		{
			return;
		}
		action.source = Manager::Source_Recording;
		action.recordingFrames = frames;
		action.recordingFacingLeft = facingLeft;
		if (action.recordingName.empty())
		{
			action.recordingName = FormatText(L("Slot %d").c_str(), action.cfSlot);
		}
		manager.Replace(trigger, static_cast<size_t>(index), action);
	}

	void BeginActionSave(TriggerType trigger, int index)
	{
		if (NativeFileDialog::IsOpen()) { return; }
		const Manager::Trigger& slot = Manager::Instance().Get(trigger);
		if (index < 0 || static_cast<size_t>(index) >= slot.actions.size()) { return; }
		NativeFileDialog::Request request;
		request.save = true;
		request.title = L("Save this action as a playback file");
		request.filters.push_back({ L("Playback file"), "*.playback" });
		request.defaultExtension = "playback";
		std::string name = Manager::ActionName(slot.actions[index]);
		if (name.empty()) { name = Manager::ActionSourceSummary(slot.actions[index]); }
		for (char& ch : name) { if (strchr("\\/:*?\"<>|", ch)) { ch = '_'; } }
		request.initialPath = UnlimitedPlaybackManager::Instance().GetLibraryFolderPublic() + "\\" + name + ".playback";
		if (NativeFileDialog::Open(kSaveDialogToken, request))
		{
			g_saveTrigger = trigger;
			g_saveIndex = index;
		}
	}

	// One action of a trigger: its switch (when there is more than one), what it is, and
	// the play / edit / remove buttons the Playback Library's rows have - plus that list's
	// selection, drag reordering and right-click menu.
	void DrawActionLine(TriggerType trigger, size_t index, bool multi, bool triggerOn,
		bool inTrainingMatch, RowRequest* request)
	{
		Manager& manager = Manager::Instance();
		const Manager::Trigger& slot = manager.Get(trigger);
		const Manager::Action& action = slot.actions[index];
		const bool actionOn = !multi || action.enabled;
		const bool runnable = Manager::IsActionRunnable(action);
		std::set<int>& selection = g_selection[trigger];
		int& anchor = g_selectionAnchor.emplace(static_cast<int>(trigger), -1).first->second;
		const int i = static_cast<int>(index);

		ImGui::PushID(i);

		// The row's buttons show while the mouse is over it.
		const ImVec2 actionRowMin = ImGui::GetCursorScreenPos();
		const bool actionRowHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
			ImGui::IsMouseHoveringRect(actionRowMin, ImVec2(actionRowMin.x + ImGui::GetContentRegionAvail().x,
				actionRowMin.y + ImGui::GetFrameHeight()));
		if (multi)
		{
			// Clicking the dot of one of a selection switches the selection.
			if (LabUi::Dot("##action_on", action.enabled, L("Turn this action on or off").c_str()))
			{
				manager.SetActionsEnabled(trigger, RowGroup(trigger, i), !action.enabled);
			}
			ImGui::SameLine(0.0f, 6.0f);
		}
		else
		{
			// A lone action has no switch: it is the trigger's whole content. Its dot is only a mark.
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float side = 14.0f * LabUi::Em();
			ImGui::Dummy(ImVec2(side, ImGui::GetFrameHeight()));
			ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + side * 0.5f, at.y + ImGui::GetFrameHeight() * 0.5f),
				4.0f * LabUi::Em(), LabUi::Accent(0.55f), 16);
			ImGui::SameLine(0.0f, 6.0f);
		}

		// Buttons pinned to the right; the row's label takes the rest.
		const float rowIconSide = ImGui::GetFrameHeight() - 2.0f * LabUi::Em();
		const float rowIconGap = 2.0f * LabUi::Em();
		const float buttonsWidth = rowIconSide * 3.0f + rowIconGap * 2.0f;
		const float buttonsAt = ImGui::GetContentRegionMax().x - buttonsWidth;
		const float labelStart = ImGui::GetCursorPosX();
		const float labelWidth = (std::max)(60.0f, buttonsAt - labelStart - 8.0f);

		// A named action shows only its name; the description moves to the tooltip.
		const std::string description = Manager::ActionDescription(action);
		const bool named = !Manager::ActionName(action).empty();
		const std::string summary = Manager::ActionDisplay(action);
		std::string detail = summary;
		if (multi && !action.enabled) { detail += "  "; detail += L("(off)"); }

		// A Selectable the label is painted over, so the row can be picked and dragged and
		// still show its text in the row's own colour.
		ImGui::PushStyleColor(ImGuiCol_Header,        ImVec4(1.0f, 1.0f, 1.0f, 0.10f));
		ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(1.0f, 1.0f, 1.0f, 0.07f));
		ImGui::PushStyleColor(ImGuiCol_HeaderActive,  ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
		const ImVec2 rowMin = ImGui::GetCursorScreenPos();
		if (ImGui::Selectable("##row", selection.count(i) != 0, ImGuiSelectableFlags_AllowOverlap,
				ImVec2(labelWidth, 0.0f)))
		{
			ApplySelectionClick(selection, anchor, i, ImGui::GetIO().KeyCtrl, ImGui::GetIO().KeyShift);
		}
		ImGui::PopStyleColor(3);
		const ImVec2 rowMax = ImGui::GetItemRectMax();
		if (ImGui::IsItemHovered() && !ImGui::IsDragDropActive())
		{
			if (!runnable && named)
			{
				ImGui::SetTooltip("%s\n%s", description.c_str(), L("This action is not set up enough to do anything yet.").c_str());
			}
			else if (!runnable)
			{
				ImGui::SetTooltip("%s", L("This action is not set up enough to do anything yet.").c_str());
			}
			else if (named)
			{
				ImGui::SetTooltip("%s", description.c_str());
			}
		}

		// Drag to reorder, within this trigger. A multi-selection drags as one.
		if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
		{
			ActionDragPayload payload;
			payload.trigger = static_cast<int>(trigger);
			std::vector<size_t> group = RowGroup(trigger, i);
			if (group.size() == 1) { selection.clear(); selection.insert(i); anchor = i; }
			for (size_t k = 0; k < group.size() && payload.count < 64; ++k) { payload.indices[payload.count++] = static_cast<int>(group[k]); }
			ImGui::SetDragDropPayload(kActionDragPayload, &payload, sizeof(payload));
			ImGui::TextUnformatted(payload.count > 1
				? FormatText(L("Dragged %d slots").c_str(), payload.count).c_str()
				: summary.c_str());
			ImGui::EndDragDropSource();
		}
		if (ImGui::BeginDragDropTarget())
		{
			const ImGuiDragDropFlags flags = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
			if (const ImGuiPayload* dropped = ImGui::AcceptDragDropPayload(kActionDragPayload, flags))
			{
				const ActionDragPayload* from = static_cast<const ActionDragPayload*>(dropped->Data);
				if (dropped->DataSize == sizeof(ActionDragPayload) && from->trigger == static_cast<int>(trigger) && from->count > 0)
				{
					const bool after = ImGui::GetIO().MousePos.y >= (rowMin.y + rowMax.y) * 0.5f;
					const float y = after ? rowMax.y : rowMin.y;
					ImGui::GetWindowDrawList()->AddLine(ImVec2(rowMin.x, y), ImVec2(rowMax.x, y), Seasonal::Accent(IM_COL32(120, 200, 255, 220)), 1.5f);
					if (dropped->IsDelivery())
					{
						request->moveFrom.assign(from->indices, from->indices + from->count);
						request->moveInsertion = i + (after ? 1 : 0);
					}
				}
			}
			ImGui::EndDragDropTarget();
		}

		// The label, over the Selectable.
		{
			const unsigned long long firedMs = UnlimitedPlaybackManager::Instance().GetActionLastFiredMs(trigger, index);
			const bool justFired = firedMs != 0 && (GetTickCount64() - firedMs) < 500;
			const bool rowOn = actionOn && triggerOn;
			const ImVec4 color = !runnable ? kBrokenColor : justFired ? kActionFiredColor
				: rowOn ? ImGui::ColorConvertU32ToFloat4(LabUi::Soft()) : ImGui::ColorConvertU32ToFloat4(LabUi::Faint());
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			const ImVec2 textPos(rowMin.x + 4.0f, rowMin.y + (rowMax.y - rowMin.y - ImGui::GetTextLineHeight()) * 0.5f);
			// The source ("Notation", "File", ...) in the faint colour, what it plays in the row's
			// own. Clipped with an ellipsis rather than wrapped, so a row is always one line and
			// the buttons stay on it.
			float textX = textPos.x;
			const char* rest = detail.c_str();
			const std::string source = L(Manager::SourceLabel(action.source));
			if (!named && runnable && !justFired && detail.compare(0, source.size(), source) == 0)
			{
				// The row says it short ("Notation", not "From Input Notation"); the menus keep the long name.
				const char* shortName = nullptr;
				switch (action.source)
				{
				case Manager::Source_Notation:  shortName = "Notation"; break;
				case Manager::Source_File:      shortName = "File"; break;
				case Manager::Source_Animation: shortName = "Animation"; break;
				case Manager::Source_CfSlot:    shortName = "CF slot"; break;
				case Manager::Source_Burst:     shortName = "Burst"; break;
				case Manager::Source_Recording: shortName = "Recording"; break;
				default: break;
				}
				const std::string shown = shortName ? L(shortName) : source;
				ImGui::GetWindowDrawList()->AddText(textPos, LabUi::Faint(), shown.c_str());
				textX += ImGui::CalcTextSize(shown.c_str()).x;
				rest = detail.c_str() + source.size();
				if (strncmp(rest, "  -  ", 5) == 0) { rest += 5; }
				textX += ImGui::CalcTextSize("  ").x;
			}
			// The delay it plays with, at the row's right end, whenever there is one to speak of:
			// its own ("Override action delay") in the accent colour, the trigger's in the faint one.
			float textEnd = rowMax.x - 2.0f;
			if (trigger != UnlimitedPlaybackManager::Trigger_OnLoop)
			{
				const int delay = manager.EffectiveDelay(trigger, action);
				if (action.delayOverride || delay != 0)
				{
					const std::string tag = action.delayOverride
						? FormatText(L("%df (own)").c_str(), delay)
						: FormatText(L("%df (trigger)").c_str(), delay);
					const float tagWidth = ImGui::CalcTextSize(tag.c_str()).x;
					const float tagX = rowMax.x - 4.0f - tagWidth;
					if (tagX > textX + 40.0f * LabUi::Em())
					{
						ImGui::GetWindowDrawList()->AddText(ImVec2(tagX, textPos.y),
							action.delayOverride ? LabUi::Accent() : LabUi::Faint(), tag.c_str());
						textEnd = tagX - 8.0f * LabUi::Em();
						if (ImGui::IsMouseHoveringRect(ImVec2(tagX, rowMin.y), rowMax) && !ImGui::IsDragDropActive())
						{
							ImGui::SetTooltip("%s", action.delayOverride
								? L("This action's own delay (Override action delay). Change it with Edit or right-click > Set delay...").c_str()
								: L("The trigger's delay, which every action without its own plays with. Give this one its own with Edit or right-click > Set delay...").c_str());
						}
					}
				}
			}
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(textX, textPos.y), textEnd, rest);
			ImGui::PopStyleColor();
		}

		// Right-click: the Playback Library's row menu, for actions.
		if (DevTake("context", trigger)) { ImGui::OpenPopup("action_context"); }
		if (ImGui::BeginPopupContextItem("action_context"))
		{
			ContextMenuHeader(summary.empty() ? L(Manager::SourceLabel(action.source)).c_str() : summary.c_str());
			const bool hasFrames = ActionHasOwnFrames(action);
			if (ImGui::MenuItem(L("Send to CF Slot").c_str(), nullptr, false, inTrainingMatch && hasFrames))
			{
				request->sendIndex = i;
			}
			if (ImGui::MenuItem(L("Save to File").c_str(), nullptr, false,
					action.source == Manager::Source_Recording || action.source == Manager::Source_Notation))
			{
				request->saveIndex = i;
			}
			if (ImGui::MenuItem(L("Rename").c_str()))
			{
				request->renameIndex = i;
			}
			// Only where it can work: a recording or a live slot, inside a training match.
			if (inTrainingMatch && (action.source == Manager::Source_Recording || action.source == Manager::Source_CfSlot)
				&& ImGui::MenuItem(L("Edit recording...").c_str()))
			{
				request->editRecordingIndex = i;
			}
			if (action.source == Manager::Source_CfSlot)
			{
				// Turns a live slot into a captured copy: from then on it can be saved, sent and
				// shared, and re-recording the slot no longer changes it.
				if (ImGui::MenuItem(L("Keep a copy").c_str(), nullptr, false, inTrainingMatch))
				{
					request->keepCopyIndex = i;
				}
				if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				{
					ImGui::SetTooltip("%s", L("Copies what the slot holds now into this action, so it can be renamed, saved to a file and sent to a slot, and stays the same when the slot is re-recorded.").c_str());
				}
			}
			if (ImGui::MenuItem(L("Set delay...").c_str()))
			{
				request->setDelayOf = i;
			}
			ImGui::Separator();
			const std::vector<size_t> group = RowGroup(trigger, i);
			const int groupMin = static_cast<int>(group.front());
			const int groupMax = static_cast<int>(group.back());
			const int count = static_cast<int>(slot.actions.size());
			if (ImGui::MenuItem(L("Move up").c_str(), nullptr, false, count > 1 && groupMin > 0))
			{
				request->moveFrom = group;
				request->moveInsertion = groupMin - 1;
			}
			if (ImGui::MenuItem(L("Move down").c_str(), nullptr, false, count > 1 && groupMax < count - 1))
			{
				request->moveFrom = group;
				request->moveInsertion = groupMax + 2;
			}
			if (ImGui::MenuItem(L("Set index...").c_str(), nullptr, false, count > 1))
			{
				request->setIndexOf = i;
			}
			if (multi)
			{
				ImGui::Separator();
				if (ImGui::MenuItem(L("Turn ALL slots off").c_str())) { manager.SetAllActionsEnabled(trigger, false); }
				if (ImGui::MenuItem(L("Turn ALL slots on").c_str()))  { manager.SetAllActionsEnabled(trigger, true); }
			}
			ImGui::EndPopup();
		}

		// The three buttons, while the row is hovered.
		ImGui::SameLine(buttonsAt > labelStart + 60.0f ? buttonsAt : 0.0f);
		if (!actionRowHovered)
		{
			ImGui::Dummy(ImVec2(buttonsWidth, rowIconSide));
		}
		else
		{
			const bool canPlay = inTrainingMatch && runnable;
			if (LabUi::IconButton("##play", LabUi::Icon_Play, rowIconSide, LabUi::Good(),
					inTrainingMatch ? L("Play now").c_str() : L("Play (Disabled due to not being in lab)").c_str(), false, !canPlay))
			{
				UnlimitedPlaybackManager::Instance().PlayActionNow(trigger, index);
			}
			ImGui::SameLine(0.0f, rowIconGap);
			const bool editable = action.source != Manager::Source_Burst;
			if (LabUi::IconButton("##edit", LabUi::Icon_Edit, rowIconSide, LabUi::Soft(),
					editable ? L("Edit").c_str() : L("Nothing to configure for a burst").c_str(), false, !editable))
			{
				request->editIndex = i;
			}
			ImGui::SameLine(0.0f, rowIconGap);
			const std::vector<size_t> group = RowGroup(trigger, i);
			const std::string removeTip = group.size() > 1
				? FormatText(L("Remove these %d actions").c_str(), static_cast<int>(group.size()))
				: multi ? L("Remove this action")
				: L("Remove this action - it is the trigger's last, so the trigger goes with it");
			if (LabUi::IconButton("##remove", LabUi::Icon_Close, rowIconSide, LabUi::Bad(), removeTip.c_str(), false))
			{
				request->remove = group;
			}
		}

		ImGui::PopID();
	}

	void OpenRowModal(TriggerType trigger, int index, RowModal which)
	{
		g_rowModalTrigger = trigger;
		g_rowModalIndex = index;
		g_rowModal = which;
		g_rowModalNeedsOpen = true;
		const Manager::Trigger& slot = Manager::Instance().Get(trigger);
		if (index >= 0 && static_cast<size_t>(index) < slot.actions.size())
		{
			strncpy_s(g_rowModalName, Manager::ActionName(slot.actions[index]).c_str(), sizeof(g_rowModalName) - 1);
			g_rowModalNewIndex = index + 1;
			const Manager::Action& action = slot.actions[index];
			g_rowModalDelayOverride = action.delayOverride;
			g_rowModalDelay = action.delayOverride ? action.delayFrames : Manager::Instance().EffectiveDelay(trigger, action);
		}
	}

	// The row modals, drawn once at panel scope. Titles are fixed, so one of each exists.
	void DrawRowModals()
	{
		if (g_rowModal == RowModal_None || g_rowModalTrigger >= UnlimitedPlaybackManager::Trigger_Count)
		{
			return;
		}
		Manager& manager = Manager::Instance();
		const TriggerType trigger = static_cast<TriggerType>(g_rowModalTrigger);
		const int count = static_cast<int>(manager.Get(trigger).actions.size());
		const char* title = nullptr;
		switch (g_rowModal)
		{
		case RowModal_Send:          title = "Send to CF Slot##dummyrow"; break;
		case RowModal_Rename:        title = "Rename##dummyrow"; break;
		case RowModal_SetIndex:      title = "Set index##dummyrow"; break;
		case RowModal_SetDelay:      title = "Set delay##dummyrow"; break;
		case RowModal_ConfirmRemove: title = "Remove actions?##dummyrow"; break;
		default: return;
		}
		if (g_rowModalNeedsOpen)
		{
			ImGui::OpenPopup(title);
			g_rowModalNeedsOpen = false;
		}
		CenterModalOnAppearing();
		const float em = LabUi::Em();
		DialogLook look;
		ImGui::SetNextWindowSize(ImVec2(380.0f * em, 0.0f), ImGuiCond_Always);
		if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | kDialogFlags))
		{
			g_rowModal = RowModal_None;
			return;
		}
		// The action the dialog is about, under its title.
		std::string about = L(Manager::TriggerLabel(trigger));
		{
			const Manager::Trigger& slot = manager.Get(trigger);
			if (g_rowModal != RowModal_ConfirmRemove && g_rowModalIndex >= 0 && g_rowModalIndex < count)
			{
				about += "  -  " + Manager::ActionDisplay(slot.actions[g_rowModalIndex]);
			}
		}
		bool close = false;
		bool closePressed = false;
		switch (g_rowModal)
		{
		case RowModal_Send:
		{
			closePressed = DialogHeader(LabUi::Icon_Upload, LabUi::Accent(), L("Send to CF Slot").c_str(), about.c_str());
			LabUi::Hint(L("Copies this action's inputs into one of the game's own four recording slots, over what it holds.").c_str());
			ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
			FieldLabel(L("CF Slot").c_str(), 70.0f * em, nullptr);
			const char* slots[] = { "1", "2", "3", "4" };
			int slotIndex = (std::max)(1, (std::min)(4, g_rowModalSlot)) - 1;
			if (LabUi::Segment("##send_slot", slots, 4, &slotIndex))
			{
				g_rowModalSlot = slotIndex + 1;
			}
			g_rowModalSlot = slotIndex + 1;
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			const int answer = DialogFooter(L("Send").c_str());
			if (answer > 0)
			{
				UnlimitedPlaybackManager::Instance().LoadActionIntoSlot(trigger, static_cast<size_t>(g_rowModalIndex), g_rowModalSlot);
			}
			close = answer != 0;
			break;
		}
		case RowModal_Rename:
		{
			closePressed = DialogHeader(LabUi::Icon_Edit, LabUi::Accent(), L("Rename").c_str(), L(Manager::TriggerLabel(trigger)).c_str());
			if (ImGui::IsWindowAppearing()) { ImGui::SetKeyboardFocusHere(); }
			ImGui::SetNextItemWidth(-1.0f);
			const bool entered = ImGui::InputTextWithHint("##rename", L("Name (optional)").c_str(), g_rowModalName, IM_ARRAYSIZE(g_rowModalName),
				ImGuiInputTextFlags_EnterReturnsTrue);
			LabUi::Hint(L("The row shows only this name; the description moves to its tooltip. Leave it empty to show the description again.").c_str());
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			const int answer = entered ? 1 : DialogFooter(L("Save").c_str());
			if (answer > 0)
			{
				manager.SetRecordingName(trigger, static_cast<size_t>(g_rowModalIndex), g_rowModalName);
			}
			close = answer != 0;
			break;
		}
		case RowModal_SetIndex:
		{
			closePressed = DialogHeader(LabUi::Icon_List, LabUi::Accent(), L("Set index").c_str(), about.c_str());
			FieldLabel(L("Index").c_str(), 70.0f * em, L("Where in the trigger's list this action goes. The order matters when the trigger picks its actions in order.").c_str());
			g_rowModalNewIndex = (std::max)(1, (std::min)(count, g_rowModalNewIndex));
			LabUi::Stepper("##set_index", &g_rowModalNewIndex, 1, count, "%d");
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled(L("Valid range: 1-%d").c_str(), count);
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			const int answer = DialogFooter(L("Move").c_str(), g_rowModalNewIndex - 1 == g_rowModalIndex);
			if (answer > 0)
			{
				const int from = g_rowModalIndex;
				const int to = g_rowModalNewIndex - 1;
				if (from >= 0 && from < count && to != from)
				{
					manager.MoveActions(trigger, { static_cast<size_t>(from) }, static_cast<size_t>(to > from ? to + 1 : to));
					g_selection[trigger].clear();
				}
			}
			close = answer != 0;
			break;
		}
		case RowModal_SetDelay:
		{
			closePressed = DialogHeader(LabUi::Icon_Pause, LabUi::Accent(), L("Set delay").c_str(),
				g_rowModalDelayGroup.size() > 1
					? FormatText(L("For these %d actions").c_str(), static_cast<int>(g_rowModalDelayGroup.size())).c_str()
					: about.c_str());
			DrawDelayOverrideControls(trigger, "##set_delay", &g_rowModalDelayOverride, &g_rowModalDelay);
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			const int answer = DialogFooter(L("Done").c_str());
			if (answer > 0)
			{
				manager.SetActionsDelay(trigger, g_rowModalDelayGroup, g_rowModalDelayOverride, g_rowModalDelay);
			}
			close = answer != 0;
			break;
		}
		case RowModal_ConfirmRemove:
		{
			const std::string question = FormatText(L("Remove these %d actions?").c_str(), static_cast<int>(g_rowModalRemove.size()));
			closePressed = DialogHeader(LabUi::Icon_Trash, LabUi::Bad(), question.c_str(), about.c_str());
			LabUi::Hint(L("The selected actions are taken off this trigger. The rest stay as they are.").c_str());
			ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
			const int answer = DialogFooter(L("Remove").c_str());
			if (answer > 0)
			{
				manager.RemoveActions(trigger, g_rowModalRemove);
				g_selection[trigger].clear();
			}
			close = answer != 0;
			break;
		}
		default: break;
		}
		if (close || closePressed)
		{
			g_rowModal = RowModal_None;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	// A trigger and everything in it: the trigger row (switch, name, timing, its own three
	// buttons), then one indented line per action.
	void DrawTriggerBlock(TriggerType trigger, bool inTrainingMatch)
	{
		Manager& manager = Manager::Instance();
		const Manager::Trigger& slot = manager.Get(trigger);
		if (slot.actions.empty())
		{
			g_selection[trigger].clear();
			return;
		}
		const bool multi = slot.actions.size() > 1;
		const bool triggerOn = slot.enabled;
		// A selection that outlived its rows is dropped.
		{
			std::set<int>& selection = g_selection[trigger];
			for (auto it = selection.begin(); it != selection.end();)
			{
				if (*it < 0 || static_cast<size_t>(*it) >= slot.actions.size()) { it = selection.erase(it); } else { ++it; }
			}
		}

		ImGui::PushID(static_cast<int>(trigger));

		// ---- trigger row ----
		// Its buttons show while the mouse is over the row (2026-12-13 Training page redesign).
		const ImVec2 triggerRowMin = ImGui::GetCursorScreenPos();
		const bool triggerRowHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
			ImGui::IsMouseHoveringRect(triggerRowMin, ImVec2(triggerRowMin.x + ImGui::GetContentRegionAvail().x,
				triggerRowMin.y + ImGui::GetFrameHeight()));
		if (triggerRowHovered)
		{
			ImGui::GetWindowDrawList()->AddRectFilled(triggerRowMin, ImVec2(triggerRowMin.x + ImGui::GetContentRegionAvail().x,
				triggerRowMin.y + ImGui::GetFrameHeight()), LabUi::RowHover(), 4.0f * LabUi::Em());
		}
		{
			bool on = slot.enabled;
			if (LabUi::Check("##trigger_on", &on, L("Turn this trigger on or off").c_str()))
			{
				manager.SetTriggerEnabled(trigger, on);
			}
		}
		ImGui::SameLine(0.0f, 8.0f * LabUi::Em());
		ImGui::AlignTextToFramePadding();

		// Everything but the switch fades when the trigger is off, so on and off can be
		// told apart from across the room.
		if (!triggerOn) { ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.45f); }

		// Flashes green for half a second when the trigger goes off, so you can see THAT it
		// fired and exactly when - a toast tells you the same thing but scrolls away and
		// does not say which row it came from.
		UnlimitedPlaybackManager& playback = UnlimitedPlaybackManager::Instance();
		const unsigned long long firedMs = playback.GetTriggerLastFiredMs(trigger);
		const bool justFired = firedMs != 0 && (GetTickCount64() - firedMs) < 500;
		if (justFired) { ImGui::PushStyleColor(ImGuiCol_Text, kFiredColor); }
		ImGui::TextUnformatted(L(Manager::TriggerLabel(trigger)).c_str());
		if (justFired) { ImGui::PopStyleColor(); }
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("%s", FormatText(L("Runs %s.").c_str(),
				L(Manager::TriggerWhen(trigger)).c_str()).c_str());
		}

		// The delay, when there is one. Worth stating on the row because it changes what the
		// trigger does and is otherwise two clicks away inside the settings.
		const int delayFrames = playback.GetTrigger(trigger).delayFrames;
		if (delayFrames != 0)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("%s", delayFrames > 0
				? FormatText(L("%df delay").c_str(), delayFrames).c_str()
				: FormatText(L("%df early").c_str(), -delayFrames).c_str());
		}

		// With several actions, how it picks between them.
		if (multi)
		{
			const char* mode = "random";
			switch (slot.selectionMode)
			{
			case UnlimitedPlaybackManager::Selection_Sequential:         mode = "in order"; break;
			case UnlimitedPlaybackManager::Selection_NonRepeatingRandom: mode = "no repeats"; break;
			default: break;
			}
			ImGui::SameLine();
			ImGui::TextDisabled("%s", FormatText("%d, %s",
				static_cast<int>(slot.actions.size()), L(mode).c_str()).c_str());
			if (ImGui::IsItemHovered())
			{
				ImGui::SetTooltip("%s", L("How many actions this trigger holds, and how it picks one when it fires. Change the picking order in the trigger's settings.").c_str());
			}
		}

		// The two triggers you press yourself say which key does it, since there is no other
		// way to tell from the row what you bound.
		if (trigger == UnlimitedPlaybackManager::Trigger_KeyPress
			|| trigger == UnlimitedPlaybackManager::Trigger_OnLoop)
		{
			const HotkeyManager::Action bind =
				trigger == UnlimitedPlaybackManager::Trigger_KeyPress
					? HotkeyManager::Hotkey_UnlimitedPlaybackTrigger
					: HotkeyManager::Hotkey_UnlimitedPlaybackLoop;
			const std::string key = HotkeyManager::DisplayString(HotkeyManager::GetBinding(bind));
			ImGui::SameLine();
			ImGui::TextDisabled("%s", FormatText(L("press %s").c_str(),
				key.empty() ? L("nothing").c_str() : key.c_str()).c_str());
		}

		// The loop is the one trigger with a state worth showing at rest: it either is or is
		// not going, and nothing else on the page says so.
		if (trigger == UnlimitedPlaybackManager::Trigger_OnLoop)
		{
			ImGui::SameLine();
			if (playback.IsLoopActive())
			{
				ImGui::PushStyleColor(ImGuiCol_Text, kFiredColor);
				ImGui::TextUnformatted(L("(looping)").c_str());
				ImGui::PopStyleColor();
			}
			else
			{
				ImGui::TextDisabled("%s", L("(stopped)").c_str());
			}
		}

		if (!triggerOn)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("%s", L("(off)").c_str());
		}

		// Buttons pinned to the right of the trigger row: settings, add, remove - drawn while the
		// row is hovered; the popup they open is drawn every frame.
		const float iconSide = ImGui::GetFrameHeight();
		const float iconGap = 2.0f * LabUi::Em();
		const float buttonsWidth = iconSide * 3.0f + iconGap * 2.0f;
		const float buttonsAt = ImGui::GetContentRegionMax().x - buttonsWidth;
		if (buttonsAt > 200.0f) { ImGui::SameLine(buttonsAt); } else { ImGui::SameLine(); }

		bool settingsPressed = false;
		bool addPressed = false;
		bool clearPressed = false;
		if (triggerRowHovered)
		{
			settingsPressed = LabUi::IconButton("##settings", LabUi::Icon_Settings, iconSide, LabUi::Soft(),
				L("Configure when this trigger fires").c_str(), false);
			ImGui::SameLine(0.0f, iconGap);
			addPressed = LabUi::IconButton("##add", LabUi::Icon_Plus, iconSide, LabUi::Good(),
				L("Add another action to this trigger").c_str(), false);
			ImGui::SameLine(0.0f, iconGap);
			clearPressed = LabUi::IconButton("##clear", LabUi::Icon_Close, iconSide, LabUi::Bad(),
				L("Remove this trigger and everything in it").c_str(), false);
		}
		else
		{
			ImGui::Dummy(ImVec2(buttonsWidth, iconSide));
		}
		if (DevTake("settings", trigger)) { settingsPressed = true; }
		if (DevTake("add", trigger)) { addPressed = true; }
		if (multi && DevTake("removetrigger", trigger)) { clearPressed = true; }
		if (settingsPressed)
		{
			g_settingsTrigger = trigger;
			g_settingsNeedsOpen = true;
			RequestModalFit();

			// Copied so Cancel can put it back: the firing code reads this config every
			// frame, so the modal has nowhere to edit but the live object.
			g_settingsBackup = playback.GetTrigger(trigger);
			g_settingsLoopSetup = playback.GetLoopSetupSeconds();
			g_settingsLoopEnding = playback.GetLoopEndingSeconds();
			g_settingsLoopRestartLab = playback.GetLoopRestartLabState();
			g_settingsLoopRestartMode = playback.GetLoopRestartMode();
			g_settingsSelectionMode = slot.selectionMode;
			g_settingsBackupValid = true;
		}
		if (addPressed)
		{
			ImGui::OpenPopup("##trigger_add");
		}
		if (ImGui::BeginPopup("##trigger_add"))
		{
			DrawSourceMenuItems(trigger);
			ImGui::EndPopup();
		}

		// ---- action rows ----
		RowRequest request;
		ImGui::Indent(kActionIndent);
		{
			// Past the configured number of rows the list scrolls rather than growing:
			// some people put a great many actions on one trigger, and the page has to
			// stay a page.
			const int maxRows = (std::max)(1, Settings::settingsIni.dummyActionMaxRows);
			const bool scrolls = static_cast<int>(slot.actions.size()) > maxRows;
			if (scrolls)
			{
				const float rowHeight = ImGui::GetFrameHeightWithSpacing();
				ImGui::BeginChild("##trigger_actions",
					ImVec2(0.0f, rowHeight * maxRows + ImGui::GetStyle().ItemSpacing.y),
					false, ImGuiWindowFlags_AlwaysVerticalScrollbar);
			}
			for (size_t i = 0; i < slot.actions.size(); ++i)
			{
				DrawActionLine(trigger, i, multi, triggerOn, inTrainingMatch, &request);
			}
			if (scrolls)
			{
				ImGui::EndChild();
			}
		}
		ImGui::Unindent(kActionIndent);

		if (!triggerOn) { ImGui::PopStyleVar(); }

		// A little air under each block, so a list of them reads as blocks rather than a wall.
		ImGui::Dummy(ImVec2(0.0f, 2.0f * LabUi::Em()));

		// Mutations last, once nothing is reading the list any more.
		if (request.editIndex >= 0 && static_cast<size_t>(request.editIndex) < slot.actions.size())
		{
			const Manager::Action& action = slot.actions[request.editIndex];
			if (action.source == Manager::Source_File)
			{
				BeginFilePick(trigger, request.editIndex);
			}
			else
			{
				OpenModal(trigger, action.source, request.editIndex);
			}
		}
		if (request.sendIndex >= 0)   { OpenRowModal(trigger, request.sendIndex, RowModal_Send); }
		if (request.renameIndex >= 0) { OpenRowModal(trigger, request.renameIndex, RowModal_Rename); }
		if (request.keepCopyIndex >= 0) { KeepSlotCopy(trigger, request.keepCopyIndex); }
		if (request.editRecordingIndex >= 0) { OpenRecordingEditor(trigger, request.editRecordingIndex); }
		if (request.setIndexOf >= 0)  { OpenRowModal(trigger, request.setIndexOf, RowModal_SetIndex); }
		if (request.setDelayOf >= 0)
		{
			// A multi-selection gets one delay for all of it, like the on/off switch.
			g_rowModalDelayGroup = RowGroup(trigger, request.setDelayOf);
			OpenRowModal(trigger, request.setDelayOf, RowModal_SetDelay);
		}
		if (request.saveIndex >= 0)   { BeginActionSave(trigger, request.saveIndex); }
		if (!request.moveFrom.empty() && request.moveInsertion >= 0)
		{
			std::vector<size_t> from = request.moveFrom;
			std::sort(from.begin(), from.end());
			size_t insertedAt = 0;
			if (manager.MoveActions(trigger, from, static_cast<size_t>(request.moveInsertion), &insertedAt))
			{
				std::set<int>& selection = g_selection[trigger];
				selection.clear();
				for (size_t k = 0; k < from.size(); ++k) { selection.insert(static_cast<int>(insertedAt + k)); }
				g_selectionAnchor[trigger] = static_cast<int>(insertedAt);
			}
		}
		if (!request.remove.empty())
		{
			if (request.remove.size() > 1)
			{
				g_rowModalRemove = request.remove;
				OpenRowModal(trigger, static_cast<int>(request.remove.front()), RowModal_ConfirmRemove);
			}
			else
			{
				manager.Remove(trigger, request.remove.front());
				g_selection[trigger].clear();
			}
		}
		if (clearPressed)
		{
			if (multi)
			{
				g_confirmClearTrigger = trigger;
				ImGui::OpenPopup(L("Remove this trigger?").c_str());
			}
			else
			{
				manager.Clear(trigger);
			}
		}

		CenterModalOnAppearing();
		{
			DialogLook look;
			ImGui::SetNextWindowSize(ImVec2(380.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
			if (ImGui::BeginPopupModal(L("Remove this trigger?").c_str(), nullptr,
					ImGuiWindowFlags_AlwaysAutoResize | kDialogFlags))
			{
				const int count = static_cast<int>(manager.Get(trigger).actions.size());
				const bool closePressed = DialogHeader(LabUi::Icon_Trash, LabUi::Bad(),
					L("Remove this trigger?").c_str(), L(Manager::TriggerLabel(trigger)).c_str());
				LabUi::Hint(FormatText(L("Remove %s and its %d actions?").c_str(),
					L(Manager::TriggerLabel(trigger)).c_str(), count).c_str());
				ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
				const int answer = DialogFooter(L("Remove").c_str());
				if (answer > 0)
				{
					manager.Clear(trigger);
				}
				if (answer != 0 || closePressed)
				{
					g_confirmClearTrigger = UnlimitedPlaybackManager::Trigger_Count;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		}

		ImGui::PopID();
	}

	// ---- the source modals ----

	// The action's delay. The same field in every source's modal. The loop has no delay.
	void DrawActionDelayField(TriggerType trigger)
	{
		if (trigger == UnlimitedPlaybackManager::Trigger_OnLoop) { return; }
		DrawDelayOverrideControls(trigger, "##action_delay", &g_actionDelayOverride, &g_actionDelay);
	}

	// One line of status under a field: a dot and the text, both in the colour given.
	void StatusLine(ImU32 colour, const char* text)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float lineH = ImGui::GetTextLineHeight();
		ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 4.0f * em, p.y + lineH * 0.5f), 3.0f * em, colour, 12);
		ImGui::SetCursorScreenPos(ImVec2(p.x + 12.0f * em, p.y));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(text);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	// Returns the dialog's footer answer, for DrawOpenModal to close on.
	int DrawNotationModal(TriggerType trigger)
	{
		(void)trigger;
		const float em = LabUi::Em();
		BeginModalBody();

		LabUi::Hint(L("Type what the dummy should do in numpad notation, one move per frame group. Examples: 5C, 236B, 623C, 41236D.").c_str());
		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));

		BeginSection("##notation_section");
		if (ImGui::IsWindowAppearing()) { ImGui::SetKeyboardFocusHere(); }
		ImGui::SetNextItemWidth(-1.0f);
		if (ImGui::InputTextWithHint("##notation", L("for example 623C").c_str(), g_notationText, IM_ARRAYSIZE(g_notationText)))
		{
			g_notationError.clear();
			g_notationFrameCount = 0;
		}

		// Parsed with the TAS tool's own parser, so the notation the two accept is the same
		// and there is only one place that knows it.
		std::vector<uint16_t> parsed;
		const bool empty = g_notationText[0] == '\0';
		const bool ok = !empty && TasManager::TryParseCommand(g_notationText, &parsed);
		if (!empty && ok)
		{
			g_notationFrameCount = static_cast<int>(parsed.size());
			StatusLine(LabUi::Good(), FormatText(L("%d frame(s)").c_str(), g_notationFrameCount).c_str());

			// A playback frame has room for the four attack buttons and a direction, and
			// nothing else, so the taunt the notation accepts cannot survive the trip.
			bool hasTaunt = false;
			for (uint16_t frame : parsed)
			{
				if (frame & 0x100) { hasTaunt = true; break; }
			}
			if (hasTaunt)
			{
				StatusLine(LabUi::Gold(), L("The taunt button cannot be played back and will be dropped. Everything else in this will work.").c_str());
			}
		}
		else if (!empty)
		{
			StatusLine(LabUi::Bad(), L("That is not notation this can read. Directions are the numpad 1-9, buttons are A B C D, and ap is the taunt button.").c_str());
		}
		else
		{
			StatusLine(LabUi::Faint(), L("Nothing typed yet.").c_str());
		}
		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
		DrawActionDelayField(trigger);
		EndSection();

		EndModalBodyAndSeparate();
		const int answer = DialogFooter(L("Done").c_str(), !ok);
		if (answer > 0 && ok)
		{
			Manager::Action& action = g_draft;
			action.notation = g_notationText;
			// Stored in the RAW slot layout, which is what StartRuntimePlayback wants: two
			// bytes per frame, the input then an aux byte. PlaybackSlot::load_raw_into_slot
			// takes the frame count as size() / 2, so a one-byte-per-frame buffer plays for
			// half its length - a three-token notation lasted a single frame and looked like
			// nothing happening at all.
			//
			// The input byte is direction in the low nibble and buttons in the high one; the
			// aux byte is 0, matching PlaybackSlot::load_into_slot's own expansion. The
			// parser returns 16 bits only because its notation has a taunt bit above the
			// byte, and a slot frame has nowhere to put it.
			action.notationFrames.clear();
			action.notationFrames.reserve((parsed.size() + kNotationTailFrames) * 2);
			for (uint16_t frame : parsed)
			{
				action.notationFrames.push_back(static_cast<char>(frame & 0xFF));
				action.notationFrames.push_back(0);
			}
			// A neutral tail, so the last thing the notation asks for is never also the last
			// frame of the buffer. The game ends playback when the cursor runs past the
			// length, and an input sitting on that boundary is at the mercy of whether it
			// gets applied before the run is torn down - which is what "the C never came
			// out" looked like. Neutral frames change nothing about what is pressed.
			for (int i = 0; i < kNotationTailFrames; ++i)
			{
				action.notationFrames.push_back(static_cast<char>(kNeutralInput));
				action.notationFrames.push_back(0);
			}
			CommitModal();
		}
		else if (answer < 0)
		{
			CancelModal();
		}
		return answer;
	}

	int DrawCfSlotModal(TriggerType trigger)
	{
		const float em = LabUi::Em();
		BeginModalBody();

		LabUi::Hint(L("Play back one of the game's own four recording slots.").c_str());
		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));

		BeginSection("##cf_section");
		FieldLabel(L("Name").c_str(), FieldColumn(), L("Shown on the row instead of the slot's description. Optional.").c_str());
		ImGui::SetNextItemWidth(-1.0f);
		ImGui::InputTextWithHint("##cf_name", L("Name (optional)").c_str(), g_cfName, IM_ARRAYSIZE(g_cfName));
		bool editFrames = false;
		if (g_cfEditingCopy)
		{
			FieldLabel(L("Recording").c_str(), FieldColumn(), nullptr);
			ImGui::TextDisabled("%s", FormatText(L("A copy taken from slot %d, %d frames.").c_str(), g_draft.cfSlot,
				static_cast<int>(g_draft.recordingFrames.size() / 2)).c_str());
			if (!g_cfRecopy)
			{
				ImGui::SetCursorPosX(FieldColumn());
				editFrames = LabUi::IconTextButton("##edit_frames", LabUi::Icon_Edit, L("Edit frames...").c_str());
				LabUi::ItemTip(L("(keeps the name and delay above)").c_str());
			}
			LabUi::OptionSwitch("##recopy", &g_cfRecopy, L("Replace it with what a slot holds now").c_str(), "", nullptr);
		}
		if (!g_cfEditingCopy || g_cfRecopy)
		{
			FieldLabel(L("CF Slot").c_str(), FieldColumn(), nullptr);
			const char* slots[] = { "1", "2", "3", "4" };
			int slotIndex = (std::max)(1, (std::min)(4, g_pendingCfSlot)) - 1;
			if (LabUi::Segment("##cf_slot", slots, 4, &slotIndex))
			{
				g_cfSlotError.clear();
			}
			g_pendingCfSlot = slotIndex + 1;
		}
		if (!g_cfEditingCopy)
		{
			LabUi::OptionSwitch("##keep_copy", &g_pendingCfSlotKeepCopy, L("Keep a copy of the recording").c_str(),
				g_pendingCfSlotKeepCopy ? L("stays as it is now").c_str() : L("follows the slot").c_str(),
				L("Off: plays whatever the slot holds when the trigger fires, so re-recording the slot changes what the dummy does. On: copies the slot's recording into this action now, so it stays the same however the slot changes - and it travels with the training file.").c_str());
		}
		DrawActionDelayField(trigger);
		if (!g_cfSlotError.empty())
		{
			StatusLine(LabUi::Bad(), g_cfSlotError.c_str());
		}
		EndSection();

		if (editFrames)
		{
			// Keeps what the dialog holds (name, delay), closes it, and opens the frame
			// editor window on the action, where edits apply as they are made.
			g_draft.recordingName = g_cfName;
			const int index = g_modalActionIndex;
			EndModalBodyAndSeparate();
			CommitModal();
			OpenRecordingEditor(trigger, index);
			return 1;
		}

		EndModalBodyAndSeparate();
		const int answer = DialogFooter(L("Done").c_str());
		if (answer > 0)
		{
			g_draft.recordingName = g_cfName;
			if (!(g_cfEditingCopy && !g_cfRecopy))
			{
				g_draft.cfSlot = g_pendingCfSlot;
			}
			if (g_cfEditingCopy && !g_cfRecopy)
			{
				// Name and delay only: the captured frames stay as they are.
				CommitModal();
			}
			else if (g_pendingCfSlotKeepCopy || g_cfEditingCopy)  // a new copy, or a copy replaced
			{
				std::vector<char> frames;
				bool facingLeft = false;
				if (!UnlimitedPlaybackManager::Instance().ReadSlotRecording(g_pendingCfSlot, &frames, &facingLeft)
					|| frames.empty())
				{
					g_cfSlotError = FormatText(L("Slot %d is empty. Record something into it first.").c_str(),
						g_pendingCfSlot);
					return 0;   // stays open on the error
				}
				g_draft.source = Manager::Source_Recording;
				g_draft.recordingFrames = frames;
				g_draft.recordingFacingLeft = facingLeft;
				if (g_draft.recordingName.empty())
				{
					g_draft.recordingName = FormatText(L("Slot %d").c_str(), g_pendingCfSlot);
				}
				CommitModal();
			}
			else
			{
				g_draft.source = Manager::Source_CfSlot;
				g_draft.recordingFrames.clear();
				CommitModal();
			}
		}
		else if (answer < 0)
		{
			CancelModal();
		}
		return answer;
	}

	void BeginFilePick(TriggerType trigger, int actionIndex)
	{
		if (NativeFileDialog::IsOpen())
		{
			return;
		}
		NativeFileDialog::Request request;
		request.title = L("Choose a playback file");
		request.filters.push_back({ L("Playback file or library"), "*.playback;*.upl" });
		request.filters.push_back({ L("Playback file"), "*.playback" });
		request.filters.push_back({ L("Playback library"), "*.upl" });
		request.defaultExtension = "playback";
		// A new row takes as many files as were picked, one action each, so a folder of
		// recordings goes in with one pick. Replacing an existing row stays one file.
		request.allowMultiple = actionIndex < 0;
		if (NativeFileDialog::Open(kFileDialogToken, request))
		{
			g_filePickTrigger = trigger;
			g_filePickIndex = actionIndex;
		}
	}

	std::string LeafOf(const std::string& path)
	{
		const size_t slash = path.find_last_of("/\\");
		return slash == std::string::npos ? path : path.substr(slash + 1);
	}

	int DrawAnimationModal(TriggerType trigger)
	{
		(void)trigger;
		const float em = LabUi::Em();
		BeginModalBody();

		Manager::Action& action = g_draft;

		// The move list comes from a parse of the dummy's script that used to happen as a
		// side effect of the old panel drawing itself. Ask for it explicitly, or the modal
		// opens empty for anyone who never visited that panel.
		ScrWindow::EnsureDummyScriptLoadedForUi();
		const std::vector<scrState*>& states = TrainingSide::Dummy().states;

		if (states.empty())
		{
			StatusLine(LabUi::Gold(), L("The dummy's move list could not be read. This happens on the training character select screen.").c_str());
			EndModalBodyAndSeparate();
			const int answer = DialogFooter(L("Done").c_str(), true);
			if (answer < 0) { CancelModal(); }
			return answer;
		}

		// The filter and the four kinds of move, on one line.
		const std::string categoryNames[] = { L("Normals"), L("Specials"), L("Common"), L("All") };
		const char* categories[] = { categoryNames[0].c_str(), categoryNames[1].c_str(), categoryNames[2].c_str(), categoryNames[3].c_str() };
		ImGui::SetNextItemWidth(190.0f * em);
		ImGui::InputTextWithHint("##anim_filter", L("filter moves").c_str(),
			g_animFilter, IM_ARRAYSIZE(g_animFilter));
		LabUi::ItemTip(L("Matches both the readable name and the script's own name, so \"5C\" and \"NmlAtk5C\" both work.").c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		LabUi::Segment("##anim_category", categories, 4, &g_animCategory);

		if (g_animSelectFromDraft)
		{
			g_animSelectFromDraft = false;
			if (!action.animationNames.empty())
			{
				for (int i = 0; i < static_cast<int>(states.size()); ++i)
				{
					if (states[i] && states[i]->name == action.animationNames.front())
					{
						g_animSelected = i;
						break;
					}
				}
			}
		}

		std::vector<int> shown;
		shown.reserve(states.size());
		for (int i = 0; i < static_cast<int>(states.size()); ++i)
		{
			if (!states[i]) { continue; }
			if (g_animCategory != 3)
			{
				const ScrStateNames::Category cat = ScrStateNames::Categorize(states[i]->name);
				const bool wanted =
					(g_animCategory == 0 && cat == ScrStateNames::Category::Normal) ||
					(g_animCategory == 1 && cat == ScrStateNames::Category::Special) ||
					(g_animCategory == 2 && cat == ScrStateNames::Category::Common);
				if (!wanted) { continue; }
			}
			if (!ScrStateNames::Matches(states[i]->name, g_animFilter)) { continue; }
			shown.push_back(i);
		}

		// The list and the highlighted move's numbers, as two rounded panels.
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row()));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f * em, 6.0f * em));
		const float listH = 260.0f * em;
		ImGui::BeginChild("##anim_list", ImVec2(200.0f * em, listH), ImGuiChildFlags_AlwaysUseWindowPadding);
		if (shown.empty())
		{
			ImGui::TextDisabled("%s", L("nothing matches").c_str());
		}
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(shown.size()));
		while (clipper.Step())
		{
			for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
			{
				const int index = shown[row];
				ImGui::PushID(index);
				if (ImGui::Selectable(ScrStateNames::Display(states[index]->name).c_str(),
					g_animSelected == index))
				{
					g_animSelected = index;
				}
				if (ImGui::IsItemHovered())
				{
					ImGui::SetTooltip("%s", states[index]->name.c_str());
				}
				ImGui::PopID();
			}
		}
		ImGui::EndChild();

		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * em, 8.0f * em));
		ImGui::BeginChild("##anim_details", ImVec2(0.0f, listH), ImGuiChildFlags_AlwaysUseWindowPadding);
		scrState* selected = (g_animSelected >= 0 && g_animSelected < static_cast<int>(states.size()))
			? states[g_animSelected] : nullptr;
		DrawStateDetails(selected);
		ImGui::EndChild();
		ImGui::PopStyleVar(4);
		ImGui::PopStyleColor();

		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
		BeginSection("##anim_options");
		DrawActionDelayField(trigger);
		// Lives here because it is what makes some of Naoto's own script states reachable at
		// all, so it is part of choosing an animation rather than a setting of its own.
		LabUi::OptionSwitch("##naoto_en", &action.naotoEnSpecials, L("Naoto: enable EN specials").c_str(),
			L("Naoto only").c_str(),
			L("Holds the flag Naoto's EN specials need while this action is armed. Does nothing for any other character.").c_str());
		EndSection();

		EndModalBodyAndSeparate();

		// Trying a move is how you find out it was the wrong one. Without this, seeing a move meant
		// assigning it to a trigger, closing the window, and arranging for that trigger to fire -
		// so the picker is where the button belongs, next to the move you are looking at.
		const bool canPlayNow = selected != nullptr && !TrainingSide::Dummy().IsCharDataNullPtr();
		if (LabUi::IconTextButton("##anim_play_now", LabUi::Icon_Play, L("Play now").c_str(), false, !canPlayNow) && canPlayNow)
		{
			UnlimitedPlaybackManager::Instance().PlayAnimationNow(selected);
		}
		LabUi::ItemTip(selected
			? L("Plays the highlighted move on the dummy right now. Nothing is assigned or saved - the delay above is ignored too, so this is just a look at the move.").c_str()
			: L("Pick a move on the left to play it.").c_str());
		ImGui::SameLine();

		// The highlighted move is the action; there is nothing to add it to first.
		const bool haveMove = selected != nullptr;
		const int answer = DialogFooter(L("Done").c_str(), !haveMove);
		if (answer > 0 && haveMove)
		{
			action.animations.assign(1, selected);
			CommitModal();
		}
		else if (answer < 0)
		{
			CancelModal();
		}
		return answer;
	}

	LabUi::Icon SourceIcon(Source source)
	{
		switch (source)
		{
		case Manager::Source_Notation:  return LabUi::Icon_Keyboard;
		case Manager::Source_Animation: return LabUi::Icon_Person;
		case Manager::Source_CfSlot:
		case Manager::Source_Recording: return LabUi::Icon_Record;
		default: break;
		}
		return LabUi::Icon_Plus;
	}

	const char* SourceTitle(Source source)
	{
		switch (source)
		{
		case Manager::Source_Notation:  return "Input Notation";
		case Manager::Source_File:      return "From File";
		case Manager::Source_Animation: return "Animation";
		case Manager::Source_CfSlot:
		case Manager::Source_Recording: return "CF Recording Slot";
		default: break;
		}
		return "";
	}

	void DrawOpenModal()
	{
		if (g_modalTrigger >= UnlimitedPlaybackManager::Trigger_Count
			|| g_modalSource == Manager::Source_None)
		{
			return;
		}
		const TriggerType trigger = static_cast<TriggerType>(g_modalTrigger);
		const char* title = ModalTitleFor(g_modalSource);

		if (g_modalNeedsOpen)
		{
			ImGui::OpenPopup(title);
			g_modalNeedsOpen = false;
		}
		const float em = LabUi::Em();
		const ImVec2 startSize = ModalStartSizeFor(g_modalSource);
		BeginCenteredModalLayout(title, startSize.x * em, startSize.y * em);
		DialogLook look;
		if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_NoScrollbar | kDialogFlags))
		{
			// Dismissed by clicking away rather than through a button. That is a cancel,
			// and it has to clear the state, or the row could never be reconfigured: the
			// modal would be gone but still considered open.
			ClearModalState();
			return;
		}

		RememberModalSize(title);

		// The header: what is being chosen, for which trigger, and whether it is a new action.
		const float headerTop = ImGui::GetCursorPosY();
		const std::string note = FormatText(L("%s - %s").c_str(),
			L(Manager::TriggerLabel(trigger)).c_str(),
			g_modalActionIndex >= 0 ? L("editing this action").c_str() : L("a new action").c_str());
		const ImU32 iconColour = (g_modalSource == Manager::Source_CfSlot || g_modalSource == Manager::Source_Recording)
			? LabUi::Bad() : LabUi::Accent();
		const bool closePressed = DialogHeader(SourceIcon(g_modalSource), iconColour,
			L(SourceTitle(g_modalSource)).c_str(), note.c_str());
		g_modalHeaderHeight = ImGui::GetCursorPosY() - headerTop;

		int answer = 0;
		switch (g_modalSource)
		{
		case Manager::Source_Notation:  answer = DrawNotationModal(trigger); break;
		case Manager::Source_Animation: answer = DrawAnimationModal(trigger); break;
		case Manager::Source_CfSlot:
		case Manager::Source_Recording: answer = DrawCfSlotModal(trigger); break;
		default: CancelModal(); break;
		}
		if (closePressed && answer == 0)
		{
			CancelModal();
		}

		ImGui::EndPopup();
	}

	// The picker runs on a worker thread, so its answer arrives on some later frame. Claimed
	// here rather than inside the modal so an answer is not lost if the modal closed first.
	void PumpFileDialog()
	{
		NativeFileDialog::Result result;
		if (!NativeFileDialog::Consume(kFileDialogToken, &result))
		{
			return;
		}
		const int pending = g_filePickTrigger;
		const int index = g_filePickIndex;
		g_filePickTrigger = UnlimitedPlaybackManager::Trigger_Count;
		g_filePickIndex = -1;
		if (!result.accepted || pending >= UnlimitedPlaybackManager::Trigger_Count)
		{
			// Cancelled the picker: the trigger keeps whatever it had, which for a new row
			// is nothing at all.
			return;
		}

		const TriggerType trigger = static_cast<TriggerType>(pending);
		const std::vector<std::string> paths = result.paths.empty()
			? std::vector<std::string>{ result.path } : result.paths;

		// Replacing a row: the picker only allowed one file.
		if (index >= 0)
		{
			Manager::Action action;
			action.source = Manager::Source_File;
			action.filePath = paths.front();
			action.fileName = LeafOf(paths.front());
			const Manager::Trigger& slot = Manager::Instance().Get(trigger);
			if (static_cast<size_t>(index) < slot.actions.size())
			{
				action.delayOverride = slot.actions[index].delayOverride;
				action.delayFrames = slot.actions[index].delayFrames;
			}
			Manager::Instance().Replace(trigger, static_cast<size_t>(index), action);
			return;
		}

		const bool triggerWasEmpty = Manager::Instance().Get(trigger).actions.empty();
		int libraryCount = 0;
		int librarySelectionMode = UnlimitedPlaybackManager::Selection_Random;
		int addedFromLibraries = 0;
		int addedFiles = 0;
		int failedLibraries = 0;
		for (const std::string& path : paths)
		{
			// A Playback Library file is unpacked into one recording action per entry, so a
			// big library built under the old system lands in a trigger in one go.
			std::string lower = path;
			for (char& ch : lower) { ch = static_cast<char>(tolower(static_cast<unsigned char>(ch))); }
			if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".upl") == 0)
			{
				int selectionMode = UnlimitedPlaybackManager::Selection_Random;
				const int added = Manager::Instance().AddLibraryFile(trigger, path, &selectionMode);
				if (added < 0)
				{
					failedLibraries++;
				}
				else
				{
					libraryCount++;
					librarySelectionMode = selectionMode;
					addedFromLibraries += added;
				}
				continue;
			}

			// Committed straight from the picker's answer - there is no modal to save.
			Manager::Action action;
			action.source = Manager::Source_File;
			action.filePath = path;
			action.fileName = LeafOf(path);
			Manager::Instance().Add(trigger, action);
			addedFiles++;
		}

		// A single library that became the whole trigger brings its picking order along.
		if (triggerWasEmpty && libraryCount == 1 && addedFiles == 0)
		{
			Manager::Instance().SetSelectionMode(trigger, librarySelectionMode);
		}
		if (failedLibraries > 0)
		{
			UnlimitedPlaybackManager::Instance().PushToast(L("That library file could not be read."));
		}
		if (libraryCount > 0)
		{
			UnlimitedPlaybackManager::Instance().PushToast(
				FormatText(L("Added %d recording(s) from the library.").c_str(), addedFromLibraries));
		}
		else if (addedFiles > 1)
		{
			UnlimitedPlaybackManager::Instance().PushToast(
				FormatText(L("Added %d playback files.").c_str(), addedFiles));
		}
	}

	// The "save this action as a playback file" picker's answer.
	void PumpSaveDialog()
	{
		NativeFileDialog::Result result;
		if (!NativeFileDialog::Consume(kSaveDialogToken, &result))
		{
			return;
		}
		const int trigger = g_saveTrigger;
		const int index = g_saveIndex;
		g_saveTrigger = UnlimitedPlaybackManager::Trigger_Count;
		g_saveIndex = -1;
		if (!result.accepted || result.path.empty() || trigger >= UnlimitedPlaybackManager::Trigger_Count)
		{
			return;
		}
		const Manager::Trigger& slot = Manager::Instance().Get(static_cast<TriggerType>(trigger));
		if (index < 0 || static_cast<size_t>(index) >= slot.actions.size())
		{
			return;
		}
		const Manager::Action& action = slot.actions[index];
		std::vector<char> raw;
		bool facingLeft = false;
		if (action.source == Manager::Source_Recording) { raw = action.recordingFrames; facingLeft = action.recordingFacingLeft; }
		else if (action.source == Manager::Source_Notation) { raw = action.notationFrames; facingLeft = false; }
		if (raw.empty())
		{
			UnlimitedPlaybackManager::Instance().PushToast(L("That action has no inputs to save."));
			return;
		}
		// Same on-disk layout as every other playback file: one facing byte, one byte per frame.
		const bool ok = PlaybackManager::save_playback_to_path(result.path,
			PlaybackManager::raw_to_trimmed(raw), facingLeft ? 1 : 0);
		UnlimitedPlaybackManager::Instance().PushToast(ok
			? FormatText(L("Saved to %s").c_str(), result.path.c_str())
			: FormatText(L("Could not write %s").c_str(), result.path.c_str()));
	}
}

void DummyActionsPanel::OnDummyScriptReloaded()
{
	Manager::Instance().InvalidateAnimations();
	// The open dialog's copy too: the parsed states it may point at are freed when the new
	// character's script replaces them. The names stay, as they do in the table.
	g_draft.animations.clear();
}

namespace
{
	void RegisterDevCommands()
	{
#ifdef BBCF_DEV_TOOLS
		static bool s_registered = false;
		if (s_registered || !TestLink::TestCopy())
			return;
		s_registered = true;
		TestLink::RegisterCommand("dummy.ui", [](const std::string& args) {
			char what[32] = {};
			int trigger = -1, index = 0;
			sscanf_s(args.c_str(), "%31s %d %d", what, (unsigned)sizeof(what), &trigger, &index);
			g_devOpen = what;
			g_devTrigger = trigger;
		});
#endif
	}

	// The dialogs that open from a function rather than from a button press in a draw pass.
	void RunDevOpen()
	{
		if (g_devOpen.empty())
			return;
		int trigger = g_devTrigger;
		if (trigger < 0)
		{
			for (TriggerType t : Manager::TriggerOrder())
				if (!Manager::Instance().Get(t).actions.empty()) { trigger = t; break; }
		}
		if (trigger < 0 || trigger >= UnlimitedPlaybackManager::Trigger_Count)
			return;
		const TriggerType t = static_cast<TriggerType>(trigger);
		const std::string what = g_devOpen;
		bool taken = true;
		if (what == "send") OpenRowModal(t, 0, RowModal_Send);
		else if (what == "rename") OpenRowModal(t, 0, RowModal_Rename);
		else if (what == "setindex") OpenRowModal(t, 0, RowModal_SetIndex);
		else if (what == "setdelay") { g_rowModalDelayGroup = { 0 }; OpenRowModal(t, 0, RowModal_SetDelay); }
		else if (what == "removeactions") { g_rowModalRemove = { 0, 1 }; OpenRowModal(t, 0, RowModal_ConfirmRemove); }
		else if (what == "notation") OpenModal(t, Manager::Source_Notation, -1);
		else if (what == "animation") OpenModal(t, Manager::Source_Animation, -1);
		else if (what == "cfslot") OpenModal(t, Manager::Source_CfSlot, -1);
		else if (what == "editrec")
		{
			const Manager::Trigger& slot = Manager::Instance().Get(t);
			for (size_t i = 0; i < slot.actions.size(); ++i)
				if (slot.actions[i].source == Manager::Source_Recording || slot.actions[i].source == Manager::Source_CfSlot)
				{
					OpenRecordingEditor(t, static_cast<int>(i));
					break;
				}
		}
		else taken = false;
		if (taken)
			g_devOpen.clear();
		else
			g_devTrigger = trigger;   // the draw passes take the rest
	}
}

void DummyActionsPanel::Draw()
{
	RegisterDevCommands();
	RunDevOpen();
	PumpFileDialog();
	PumpSaveDialog();

	Manager& manager = Manager::Instance();
	const bool inTrainingMatch =
		g_gameVals.pGameMode && g_gameVals.pGameState &&
		(*g_gameVals.pGameMode == GameMode_Training) &&
		(*g_gameVals.pGameState == GameState_InMatch) &&
		(GetGameSceneStatus() >= GameSceneStatus_Running) &&
		!TrainingSide::Dummy().IsCharDataNullPtr();

	if (manager.AssignedCount() == 0)
	{
		ImGui::TextDisabled("%s", L("The dummy is not set to do anything yet.").c_str());
	}
	else
	{
		ImGui::VerticalSpacing(2);
	}
	for (TriggerType trigger : Manager::TriggerOrder())
	{
		DrawTriggerBlock(trigger, inTrainingMatch);
	}

	// Under the rows, as in the Training page's design (2026-12-13).
	DrawAddActionButton();

	DrawOpenModal();
	DrawTriggerSettingsModal();
	DrawRowModals();
	DrawRecordingEditorWindow();
}
