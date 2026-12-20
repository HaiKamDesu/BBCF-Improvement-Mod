#include "HotkeyBindWidget.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Input/LocalInputManager.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"

#include <imgui.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace
{
	// Only one widget can be listening at a time, so the capture owner is tracked globally by
	// the ImGui id it was drawn under.
	ImGuiID g_capturingWidget = 0;

	// Which game buttons each keyboard key presses (index: virtual-key code), recomputed at
	// most once a second: working it out walks every keyboard's whole mapping.
	uint32_t g_keyGameButtons[LocalInput::kMaxControls] = {};
	ULONGLONG g_keyGameButtonsAt = 0;
	bool g_keyGameButtonsValid = false;

	uint32_t LegacyActionBit(BattleAction action)
	{
		switch (action)
		{
		case BattleAction::Up: return LocalInput::Btn_Up;
		case BattleAction::Down: return LocalInput::Btn_Down;
		case BattleAction::Left: return LocalInput::Btn_Left;
		case BattleAction::Right: return LocalInput::Btn_Right;
		case BattleAction::A: return LocalInput::Btn_A;
		case BattleAction::B: return LocalInput::Btn_B;
		case BattleAction::C: return LocalInput::Btn_C;
		case BattleAction::D: return LocalInput::Btn_D;
		case BattleAction::Taunt: return LocalInput::Btn_Taunt;
		case BattleAction::Special: return LocalInput::Btn_Special;
		case BattleAction::MacroAB: return LocalInput::Btn_MacroAB;
		case BattleAction::MacroBC: return LocalInput::Btn_MacroBC;
		case BattleAction::MacroABC: return LocalInput::Btn_MacroABC;
		case BattleAction::MacroABCD: return LocalInput::Btn_MacroABCD;
		case BattleAction::MacroFn1: return LocalInput::Btn_Fn1;
		case BattleAction::MacroFn2: return LocalInput::Btn_Fn2;
		case BattleAction::MacroResetPositions: return LocalInput::Btn_Reset;
		}
		return 0;
	}

	void RefreshKeyGameButtons()
	{
		const ULONGLONG now = GetTickCount64();
		if (g_keyGameButtonsValid && now - g_keyGameButtonsAt < 1000)
			return;
		g_keyGameButtonsValid = true;
		g_keyGameButtonsAt = now;
		LocalInput::Manager& input = LocalInput::Manager::Get();
		ControllerOverrideManager& legacy = ControllerOverrideManager::GetInstance();
		if (!input.IsActive() && legacy.IsMultipleKeyboardOverrideEnabled())
		{
			// The older per-keyboard override: its own key lists per battle action.
			std::fill(std::begin(g_keyGameButtons), std::end(g_keyGameButtons), 0u);
			for (const KeyboardDeviceInfo& keyboard : legacy.GetKeyboardDevices())
			{
				const KeyboardMapping mapping = legacy.GetKeyboardMapping(keyboard);
				for (const auto& binding : mapping.battleBindings)
					for (uint32_t vk : binding.second)
						if (vk > 0 && vk < (uint32_t)LocalInput::kMaxControls)
							g_keyGameButtons[vk] |= LegacyActionBit(binding.first);
			}
			return;
		}
		input.KeyboardGameButtonTable(g_keyGameButtons);
	}
}

uint32_t ImGuiHotkey::GameButtonsOf(const HotkeyBinding& binding)
{
	// A combination with Ctrl, Shift or Alt is not the bare key the game reads as a button.
	if (binding.source != HotkeyBinding::Source_Keyboard || binding.ctrl || binding.shift || binding.alt
		|| binding.virtualKey <= 0 || binding.virtualKey >= LocalInput::kMaxControls)
		return 0;
	RefreshKeyGameButtons();
	return g_keyGameButtons[binding.virtualKey];
}

std::string ImGuiHotkey::GameButtonConflict(HotkeyManager::Action action, const HotkeyBinding& binding)
{
	const uint32_t buttons = GameButtonsOf(binding);
	if (!buttons)
		return "";
	std::string names;
	for (const LocalInput::GameButtonInfo& info : LocalInput::kGameButtons)
	{
		if (!(buttons & info.bit))
			continue;
		if (!names.empty())
			names += " / ";
		names += info.name;
	}
	const std::string key = HotkeyManager::DisplayString(binding);
	const char* format =
		action == HotkeyManager::Hotkey_FreezeFrame
			? "%s is also your game's %s button - pressing it in training or a replay will freeze the game."
		: action == HotkeyManager::Hotkey_StepFrames
			? "%s is also your game's %s button - pressing it while the game is frozen will step it forward."
			: "%s is also your game's %s button - pressing it while you play will also do what this hotkey does.";
	return FormatText(L(format).c_str(), key.c_str(), names.c_str());
}

// The binding as a key field: a keyboard mark, then the key in the middle. While it listens it
// turns to the accent with a gently pulsing edge; with no key it says so, faintly. `compact`
// fits the mark to a short frame (a dialog with a small FramePadding) and tightens its margins;
// the default look is untouched.
bool ImGuiHotkey::KeyField(const char* id, const std::string& text, bool capturing, bool bound, float width, bool compact)
{
	const float em = LabUi::Em();
	const float h = ImGui::GetFrameHeight();
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	const bool pressed = ImGui::InvisibleButton(id, ImVec2(width, h));
	const bool hovered = ImGui::IsItemHovered();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const ImVec2 end(pos.x + width, pos.y + h);
	const float r = (compact ? 4.0f : 5.0f) * em;
	if (capturing)
	{
		const float pulse = 0.55f + 0.45f * std::sin((float)ImGui::GetTime() * 6.0f);
		draw->AddRectFilled(pos, end, LabUi::Accent(0.20f), r);
		draw->AddRect(pos, end, LabUi::Accent(0.5f + 0.5f * pulse), r, 0, 1.5f * em);
	}
	else
	{
		draw->AddRectFilled(pos, end, hovered ? LabUi::FieldHover() : LabUi::Field(), r);
	}
	const float iconW = compact ? (std::min)(14.0f * em, h * 0.72f) : 14.0f * em;
	const float margin = (compact ? 5.0f : 7.0f) * em;
	const float gap = (compact ? 4.0f : 6.0f) * em;
	const ImU32 iconColour = capturing ? LabUi::Accent() : LabUi::Faint(bound ? 1.0f : 0.6f);
	LabUi::DrawIcon(draw, LabUi::Icon_Keyboard, ImVec2(pos.x + margin + iconW * 0.5f, pos.y + h * 0.5f), iconW, iconColour);
	const ImU32 textColour = capturing ? LabUi::Accent() : (bound ? LabUi::Text() : LabUi::Faint());
	const float left = pos.x + margin + iconW + gap;
	const float tw = ImGui::CalcTextSize(text.c_str()).x;
	const float x = (std::max)(left, pos.x + (width - tw) * 0.5f + iconW * 0.5f);
	LabUi::TextEllipsis(draw, ImVec2(x, pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f), end.x - (compact ? 4.0f : 6.0f) * em, text.c_str(), textColour);
	if (hovered)
		ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
	return pressed;
}

bool ImGuiHotkey::IsAnyCapturing()
{
	return g_capturingWidget != 0 && HotkeyManager::IsCapturing();
}

bool ImGuiHotkey::BindWidget(const char* id, HotkeyBinding& binding, const char* defaultBindingText,
	const char* warning)
{
	bool changed = false;
	const float em = LabUi::Em();

	ImGui::PushID(id);
	const ImGuiID widgetId = ImGui::GetID("##bind");
	const bool capturing = (g_capturingWidget == widgetId);

	if (capturing && !HotkeyManager::IsCapturing())
	{
		// Escape, or another widget stole the capture.
		g_capturingWidget = 0;
	}
	else if (capturing)
	{
		HotkeyBinding captured;
		if (HotkeyManager::PollCapture(captured))
		{
			binding = captured;
			g_capturingWidget = 0;
			changed = true;
		}
	}

	const bool stillCapturing = (g_capturingWidget == widgetId);
	const std::string label = stillCapturing
		? L("Press a key...")
		: (binding.IsBound() ? HotkeyManager::DisplayString(binding) : L("Not set"));

	if (KeyField("##bind", label, stillCapturing, binding.IsBound(), 160.0f * em, false))
	{
		if (stillCapturing)
		{
			HotkeyManager::CancelCapture();
			g_capturingWidget = 0;
		}
		else
		{
			HotkeyManager::BeginCapture();
			g_capturingWidget = widgetId;
		}
	}

	if (stillCapturing)
		LabUi::ItemTip(L("Press the key or controller button you want, with Ctrl, Shift or Alt held to include them. Escape or a click here cancels.").c_str());
	else
		LabUi::ItemTip(L("Click, then press the key or controller button you want. Hold Ctrl, Shift or Alt while pressing to include them. Escape cancels.").c_str());

	const float side = ImGui::GetFrameHeight();
	ImGui::SameLine(0.0f, 4.0f * em);
	if (LabUi::IconButton("##clear", LabUi::Icon_Close, side, LabUi::Soft(),
		L("Clear: removes this shortcut entirely. The feature still works from the menu, it just has no key.").c_str()))
	{
		binding = HotkeyBinding();
		HotkeyManager::CancelCapture();
		g_capturingWidget = 0;
		changed = true;
	}

	ImGui::SameLine(0.0f, 4.0f * em);
	{
		const HotkeyBinding defaultBinding = HotkeyManager::BindingFromString(defaultBindingText ? defaultBindingText : "");
		const std::string defaultLabel = defaultBinding.IsBound() ? HotkeyManager::DisplayString(defaultBinding) : L("no key");
		const std::string tip = FormatText(L("Default: puts this shortcut back to %s.").c_str(), defaultLabel.c_str());
		if (LabUi::IconButton("##default", LabUi::Icon_Reset, side, LabUi::Soft(), tip.c_str()))
		{
			binding = defaultBinding;
			HotkeyManager::CancelCapture();
			g_capturingWidget = 0;
			changed = true;
		}
	}

	if (warning && warning[0])
	{
		// Wrapped, not TextColored: these warnings are full sentences and the widget lives in
		// a fixed-width table cell, so an unwrapped one is simply cut off. Wrapping also grows
		// the table row to fit, since table rows size to their content.
		const float wrapWidth = (std::max)(120.0f, ImGui::GetContentRegionAvail().x);
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
		ImGui::TextUnformatted(warning);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	ImGui::PopID();
	return changed;
}
