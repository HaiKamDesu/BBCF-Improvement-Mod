#include "MultipleKeyboardOverrideDrawer.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/imgui_utils.h"
#include "Network/TestLink.h"

#include "Overlay/Widget/HotkeyBindWidget.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/ControllerSettings/DeviceArt.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cstring>
#include <utility>
#include <vector>

namespace
{
        // The dialogs' look (2026-12-16 restyle, as on the new controller page): solid, round,
        // no title bar; a header with a mark, the title, a faint line and an x.
        struct DialogLook
        {
                DialogLook()
                {
                        const float em = LabUi::Em();
                        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
                        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 9.0f * em);
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
                        ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
                        ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 140));
                }
                ~DialogLook()
                {
                        ImGui::PopStyleColor(2);
                        ImGui::PopStyleVar(3);
                }
        };

        bool DialogHeader(LabUi::Icon icon, const char* title, const char* note)
        {
                const float em = LabUi::Em();
                const float side = 30.0f * em;
                const float closeSide = 22.0f * em;
                ImDrawList* draw = ImGui::GetWindowDrawList();
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float right = p.x + ImGui::GetContentRegionAvail().x;
                const float lineH = ImGui::GetTextLineHeight();
                draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Field(), 32);
                LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 15.0f * em, LabUi::Accent());
                const float tx = p.x + side + 10.0f * em;
                const float ty = p.y + (side - lineH * 2.0f - 2.0f * em) * 0.5f;
                LabUi::TextEllipsis(draw, ImVec2(tx, ty), right - closeSide - 8.0f * em, title, LabUi::Text());
                LabUi::TextEllipsis(draw, ImVec2(tx, ty + lineH + 2.0f * em), right - closeSide - 8.0f * em, note, LabUi::Faint());
                ImGui::SetCursorScreenPos(ImVec2(right - closeSide, p.y + (side - closeSide) * 0.5f));
                const bool close = LabUi::IconButton("##dialog_close", LabUi::Icon_Close, closeSide, LabUi::Soft(), Messages.Close(), false);
                ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + side));
                ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
                return close;
        }

        void Caption(const char* text)
        {
                ImGui::Dummy(ImVec2(0.0f, 2.0f * LabUi::Em()));
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
                ImGui::TextUnformatted(text);
                ImGui::PopStyleColor();
        }
}

namespace ControllerSettings
{
        void DrawMultipleKeyboardOverride(ControllerOverrideManager& controllerManager)
        {
                // Dev builds, in a TestLink copy: "ctllegacy.ui rename|map|ignored" opens that
                // dialog for the first keyboard, for screenshots of each.
                static std::string s_devOpen;
#ifdef BBCF_DEV_TOOLS
                static bool s_registered = false;
                if (!s_registered && TestLink::TestCopy())
                {
                        s_registered = true;
                        TestLink::RegisterCommand("ctllegacy.ui", [](const std::string& what) { s_devOpen = what; });
                }
#endif
                const float em = LabUi::Em();
                bool multiKeyboardOverride = controllerManager.IsMultipleKeyboardOverrideEnabled();
                const char* renamePopupId = Messages.Rename_keyboard();
                const char* mappingPopupId = Messages.Configure_keyboard_mapping();
                const char* ignoredKeyboardWindowId = Messages.Ignored_keyboards();
                if (LabUi::OptionSwitch("##multi_keyboard", &multiKeyboardOverride, Messages.Multiple_keyboards_override(), "",
                        Messages.Keyboard_player1_help()))
                {
                        controllerManager.SetMultipleKeyboardOverrideEnabled(multiKeyboardOverride);
                }

		if (multiKeyboardOverride)
		{
			bool requestRenamePopup = false;
			bool requestMappingPopup = false;
			static bool renamePopupOpen = false;
			static KeyboardDeviceInfo renameTarget{};
			static char renameBuffer[128] = { 0 };
			static bool ignoredListOpen = false;
			static bool mappingPopupOpen = false;
			static KeyboardDeviceInfo mappingTarget{};
			struct MappingCaptureState
			{
				bool capturing = false;
				bool isMenu = true;
				MenuAction menuAction = MenuAction::Up;
				BattleAction battleAction = BattleAction::Up;

				std::array<BYTE, 256> baselineState{};
				bool baselineValid = false;
			};
			static MappingCaptureState captureState{};

			struct MappingNavState
			{
				bool initialized = false;
				int selectedIndex = 0;                // index in "all rows" (menu+battle)
				std::array<BYTE, 256> lastKeyState{}; // for edge detection (new presses)

				// NEW: tracking for "hold Right for 2 seconds to clear"
				float rightHoldSeconds = 0.0f;
				bool  rightWasDown = false;
			};
			static MappingNavState navState{};

			const auto& keyboards = controllerManager.GetKeyboardDevices();
                        std::vector<const KeyboardDeviceInfo*> selectedInfos;
                        selectedInfos.reserve(keyboards.size());

			for (const auto& device : keyboards)
			{
				if (controllerManager.IsP1KeyboardHandle(device.deviceHandle))
				{
					selectedInfos.push_back(&device);
				}
			}

                        std::string preview;
                        if (selectedInfos.empty())
                        {
                                preview = Messages.No_keyboards_selected();
                        }
                        else
                        {
                                preview = selectedInfos.front()->displayName;
                                for (size_t i = 1; i < selectedInfos.size(); ++i)
				{
					preview += ", " + selectedInfos[i]->displayName;
				}
			}

                        if (keyboards.empty())
                        {
                                ImGui::TextDisabled(Messages.No_keyboards_detected());
                        }
                        else
                        {
                                ImGui::AlignTextToFramePadding();
                                ImGui::TextUnformatted(Messages.P1_Keyboards());
                                ImGui::SameLine(130.0f * em);
                                ImGui::SetNextItemWidth(260.0f * em);
                                if (ImGui::BeginCombo("##p1_keyboards", preview.c_str()))
				{
					for (const auto& device : keyboards)
					{
						bool selected = controllerManager.IsP1KeyboardHandle(device.deviceHandle);
						std::string rowId = !device.canonicalId.empty() ? device.canonicalId : (!device.deviceId.empty() ? device.deviceId : std::to_string(reinterpret_cast<uintptr_t>(device.deviceHandle)));
                                                ImGui::PushID(rowId.c_str());
                                                if (LabUi::Check("##p1-keyboard", &selected, nullptr))
                                                {
                                                        controllerManager.SetP1KeyboardHandleEnabled(device.deviceHandle, selected);
                                                }
                                                ImGui::SameLine(0.0f, 8.0f * em);
                                                ImGui::AlignTextToFramePadding();
                                                ImGui::TextUnformatted(device.displayName.c_str());

                                                ImGui::SameLine();
                                                if (ImGui::SmallButton(Messages.Map()))
                                                {
                                                        mappingTarget = device;
                                                        mappingPopupOpen = true;
                                                        captureState.capturing = false;
                                                        requestMappingPopup = true;
                                                }

                                                ImGui::SameLine();
                                                if (ImGui::SmallButton(Messages.Rename()))
                                                {
                                                        renameTarget = device;
                                                        std::string currentLabel = controllerManager.GetKeyboardLabelForId(renameTarget.canonicalId);
                                                        strncpy(renameBuffer, currentLabel.c_str(), sizeof(renameBuffer));
                                                        renameBuffer[sizeof(renameBuffer) - 1] = '\0';
                                                        renamePopupOpen = true;
                                                        requestRenamePopup = true;
                                                }

                                                ImGui::SameLine();
                                                if (ImGui::SmallButton(Messages.Ignore()))
                                                {
                                                        controllerManager.IgnoreKeyboard(device);
                                                }
                                                ImGui::PopID();
                                        }

					ImGui::EndCombo();
				}
                                if (!s_devOpen.empty())
                                {
                                        const KeyboardDeviceInfo& device = keyboards.front();
                                        if (s_devOpen == "rename")
                                        {
                                                renameTarget = device;
                                                std::string currentLabel = controllerManager.GetKeyboardLabelForId(renameTarget.canonicalId);
                                                strncpy(renameBuffer, currentLabel.c_str(), sizeof(renameBuffer));
                                                renameBuffer[sizeof(renameBuffer) - 1] = '\0';
                                                renamePopupOpen = true;
                                                requestRenamePopup = true;
                                        }
                                        else if (s_devOpen == "map")
                                        {
                                                mappingTarget = device;
                                                mappingPopupOpen = true;
                                                captureState.capturing = false;
                                                requestMappingPopup = true;
                                        }
                                        else if (s_devOpen == "ignored")
                                        {
                                                ignoredListOpen = true;
                                        }
                                        s_devOpen.clear();
                                }
                                if (requestRenamePopup)
                                {
                                        ImGui::OpenPopup(renamePopupId);
                                }

                                if (requestMappingPopup)
                                {
                                        ImGui::OpenPopup(mappingPopupId);
                                }

                                ImGui::SetCursorPosX(130.0f * em);
                                if (LabUi::IconTextButton("##ignored_keyboards", LabUi::Icon_Block, ignoredKeyboardWindowId))
                                {
                                        ignoredListOpen = true;
                                }

                                {
                                        DialogLook look;
                                        const ImVec2 display = ImGui::GetIO().DisplaySize;
                                        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                                        ImGui::SetNextWindowSize(ImVec2(380.0f * em, 0.0f), ImGuiCond_Always);
                                        if (ImGui::BeginPopupModal(renamePopupId, &renamePopupOpen, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
                                        {
                                                bool close = DialogHeader(LabUi::Icon_Keyboard, Messages.Rename_keyboard(), Messages.Set_a_custom_name_for_this_keyboard());
                                                ImGui::SetNextItemWidth(-1.0f);
                                                if (ImGui::IsWindowAppearing())
                                                        ImGui::SetKeyboardFocusHere();
                                                ImGui::InputText("##RenameKeyboardInput", renameBuffer, sizeof(renameBuffer));
                                                ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
                                                // Clear on the left (it is not Cancel), Cancel and Save on the right.
                                                if (LabUi::Button(Messages.Clear()))
                                                {
                                                        controllerManager.RenameKeyboard(renameTarget, "");
                                                        close = true;
                                                }
                                                LabUi::ItemTip(L("Goes back to the keyboard's own name.").c_str());
                                                const float buttonsW = ImGui::ButtonWidth(Messages.Cancel()) + 6.0f * em + ImGui::ButtonWidth(Messages.Save());
                                                LabUi::SameLineRight(buttonsW);
                                                if (LabUi::Button(Messages.Cancel()))
                                                        close = true;
                                                ImGui::SameLine(0.0f, 6.0f * em);
                                                if (LabUi::Button(Messages.Save(), true) && renameTarget.deviceHandle)
                                                {
                                                        controllerManager.RenameKeyboard(renameTarget, std::string(renameBuffer));
                                                        close = true;
                                                }
                                                if (close)
                                                {
                                                        renamePopupOpen = false;
                                                        ImGui::CloseCurrentPopup();
                                                }
                                                ImGui::EndPopup();
                                        }
                                }

                                DialogLook mappingLook;
                                {
                                        const ImVec2 display = ImGui::GetIO().DisplaySize;
                                        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                                }
                                if (ImGui::BeginPopupModal(mappingPopupId, &mappingPopupOpen, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
				{
					// Tell the controller manager that mapping is active this frame.
					controllerManager.SetMappingPopupActive(true);

                                        auto describeBindings = [](const std::vector<uint32_t>& bindings)
                                                {
                                                        if (bindings.empty())
                                                        {
                                                                return std::string(Messages.Unbound());
                                                        }

							std::string text = ControllerOverrideManager::VirtualKeyToLabel(bindings.front());
							for (size_t i = 1; i < bindings.size(); ++i)
							{
								text += ", " + ControllerOverrideManager::VirtualKeyToLabel(bindings[i]);
							}

							return text;
						};

					KeyboardMapping mapping = controllerManager.GetKeyboardMapping(mappingTarget);

					auto commitMenuBinding = [&](MenuAction action, const std::vector<uint32_t>& keys)
						{
							mapping.menuBindings[action] = keys;
							controllerManager.SetKeyboardMapping(mappingTarget, mapping);
						};

					auto commitBattleBinding = [&](BattleAction action, const std::vector<uint32_t>& keys)
						{
							mapping.battleBindings[action] = keys;
							controllerManager.SetKeyboardMapping(mappingTarget, mapping);
						};

					auto detectCapturedKey = [&]() -> uint32_t
						{
							if (!captureState.capturing || !mappingTarget.deviceHandle)
							{
								return 0;
							}

							std::array<BYTE, 256> currentState{};
							if (!controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, currentState))
							{
								return 0;
							}

							if (!captureState.baselineValid)
							{
								captureState.baselineState = currentState;
								captureState.baselineValid = true;
								return 0;
							}

							for (uint32_t vk = 1; vk < 256; ++vk)
							{
								const bool wasPressed = (captureState.baselineState[vk] & 0x80) != 0;
								const bool isPressed = (currentState[vk] & 0x80) != 0;
								if (isPressed && !wasPressed)
								{
									captureState.baselineState = currentState;
									return vk;
								}
							}

							captureState.baselineState = currentState;
							return 0;
						};

					const uint32_t capturedKey = detectCapturedKey();
					bool suppressNavThisFrame = false;
					if (capturedKey != 0)
					{
						if (captureState.isMenu)
						{
							commitMenuBinding(captureState.menuAction, { capturedKey });
						}
						else
						{
							commitBattleBinding(captureState.battleAction, { capturedKey });
						}

						captureState.capturing = false;
						captureState.baselineValid = false;

						// NEW: don't let this key also act as navigation in this frame,
						// and sync navState so it's not treated as a "new press" next frame.
						suppressNavThisFrame = true;
						if (mappingTarget.deviceHandle)
						{
							std::array<BYTE, 256> navStateSnapshot{};
							if (controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, navStateSnapshot))
							{
								navState.lastKeyState = navStateSnapshot;
							}
						}
					}

					// Extra handling while in bind mode: ESC cancels, ENTER clears
					if (captureState.capturing && mappingTarget.deviceHandle)
					{
						std::array<BYTE, 256> currentState{};
						if (controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, currentState))
						{
							const bool escPressed = (currentState[VK_ESCAPE] & 0x80) != 0;
							const bool enterPressed = (currentState[VK_RETURN] & 0x80) != 0;

							if (escPressed)
							{
								// Just exit bind mode, keep existing binding
								captureState.capturing = false;
								captureState.baselineValid = false;

								// NEW: also suppress nav this frame and sync navState
								suppressNavThisFrame = true;
								navState.lastKeyState = currentState;
							}
							else if (enterPressed)
							{
								// Clear binding for the action we were editing
								if (captureState.isMenu)
									commitMenuBinding(captureState.menuAction, {});
								else
									commitBattleBinding(captureState.battleAction, {});

								captureState.capturing = false;
								captureState.baselineValid = false;

								// NEW: also suppress nav this frame and sync navState
								suppressNavThisFrame = true;
								navState.lastKeyState = currentState;
							}
						}
					}


					// ---- Navigation using the device's menu bindings (Up/Down/Confirm/Return) ----
					const int totalRows =
						static_cast<int>(ControllerOverrideManager::GetMenuActions().size()) +
						static_cast<int>(ControllerOverrideManager::GetBattleActions().size());

					if (!navState.initialized)
					{
						navState.selectedIndex = 0;
						navState.lastKeyState.fill(0);
						navState.initialized = true;
					}

					if (totalRows > 0 && navState.selectedIndex >= totalRows)
					{
						navState.selectedIndex = totalRows - 1;
					}

					bool navConfirm = false;
					bool navClose = false;
					bool navClear = false;   // NEW: clear binding on selected row when true

					if (!captureState.capturing && !suppressNavThisFrame && mappingTarget.deviceHandle && totalRows > 0)
					{
						std::array<BYTE, 256> currentState{};
						if (controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, currentState))
						{
							auto isPressedNow = [&](uint32_t vk)
								{
									return (currentState[vk] & 0x80) != 0;
								};

							auto wasPressed = [&](uint32_t vk)
								{
									return (navState.lastKeyState[vk] & 0x80) != 0;
								};

							auto isNewPress = [&](uint32_t vk)
								{
									return isPressedNow(vk) && !wasPressed(vk);
								};

							auto actionNewPress = [&](MenuAction action) -> bool
								{
									auto it = mapping.menuBindings.find(action);
									if (it == mapping.menuBindings.end())
										return false;

									for (uint32_t key : it->second)
									{
										if (isNewPress(key))
											return true;
									}
									return false;
								};

							// NEW: "is this action currently held down?"
							auto actionHeld = [&](MenuAction action) -> bool
								{
									auto it = mapping.menuBindings.find(action);
									if (it == mapping.menuBindings.end())
										return false;

									for (uint32_t key : it->second)
									{
										if (isPressedNow(key))
											return true;
									}
									return false;
								};

							// Move selection with Up/Down
							if (actionNewPress(MenuAction::Up))
							{
								navState.selectedIndex = (navState.selectedIndex + totalRows - 1) % totalRows;
							}
							if (actionNewPress(MenuAction::Down))
							{
								navState.selectedIndex = (navState.selectedIndex + 1) % totalRows;
							}

							// Confirm to enter bind mode on selected row
							navConfirm = actionNewPress(MenuAction::Confirm);

							// Return (C button) to close popup
							bool navCloseByReturn = actionNewPress(MenuAction::ReturnAction);

							// NEW: ESC closes popup when NOT binding
							bool escNow = isPressedNow(VK_ESCAPE);
							bool escWas = wasPressed(VK_ESCAPE);
							bool navCloseByEsc = escNow && !escWas;

							navClose = navCloseByReturn || navCloseByEsc;

							// NEW: Right hold-to-clear: only when not binding
							bool rightHeldThisFrame = actionHeld(MenuAction::Right);
							if (rightHeldThisFrame)
							{
								// accumulate hold time while Right is down
								navState.rightHoldSeconds += ImGui::GetIO().DeltaTime;
								navState.rightWasDown = true;

								if (navState.rightHoldSeconds >= 2.0f)
								{
									// Trigger clear on the currently selected row
									navClear = true;
									navState.rightHoldSeconds = 0.0f; // reset so you can do it again later

									// Optional: prevent this same frame from also doing Up/Down/Confirm nav
									suppressNavThisFrame = true;
								}
							}
							else
							{
								navState.rightHoldSeconds = 0.0f;
								navState.rightWasDown = false;
							}

							navState.lastKeyState = currentState;
						}
					}


					// Each row: the game input as its button prompt (the same art as the new
					// controller page), a short name, the key field (the hotkey look, compact),
					// then Clear and Default. Menu actions on the left, battle on the right, so
					// all 29 rows fit a 720p screen.
					struct RowInfo { uint32_t glyph; std::string name; };
					auto menuInfo = [](MenuAction action) -> RowInfo
						{
							switch (action)
							{
							case MenuAction::Up: return { LocalInput::Btn_Up, L("Up") };
							case MenuAction::Down: return { LocalInput::Btn_Down, L("Down") };
							case MenuAction::Left: return { LocalInput::Btn_Left, L("Left") };
							case MenuAction::Right: return { LocalInput::Btn_Right, L("Right") };
							case MenuAction::PlayerInfo: return { LocalInput::Btn_A, L("Player info") };
							case MenuAction::FriendFilter: return { LocalInput::Btn_B, L("Friend filter") };
							case MenuAction::ReturnAction: return { LocalInput::Btn_C, L("Back") };
							case MenuAction::Confirm: return { LocalInput::Btn_D, L("Confirm") };
							case MenuAction::ChangeCategory: return { LocalInput::Btn_Taunt, L("Change category") };
							case MenuAction::ReplayControls: return { LocalInput::Btn_Special, L("Replay controls") };
							case MenuAction::ChangeCategory2: return { LocalInput::Btn_Fn1, L("Change category 2") };
							case MenuAction::ReplayControls2: return { LocalInput::Btn_Fn2, L("Replay controls 2") };
							default: return { 0, ControllerOverrideManager::GetMenuActionLabel(action) };
							}
						};
					auto battleInfo = [](BattleAction action) -> RowInfo
						{
							switch (action)
							{
							case BattleAction::Up: return { LocalInput::Btn_Up, L("Up") };
							case BattleAction::Down: return { LocalInput::Btn_Down, L("Down") };
							case BattleAction::Left: return { LocalInput::Btn_Left, L("Left") };
							case BattleAction::Right: return { LocalInput::Btn_Right, L("Right") };
							case BattleAction::A: return { LocalInput::Btn_A, L("Weak") };
							case BattleAction::B: return { LocalInput::Btn_B, L("Medium") };
							case BattleAction::C: return { LocalInput::Btn_C, L("Strong") };
							case BattleAction::D: return { LocalInput::Btn_D, L("Drive") };
							case BattleAction::Taunt: return { LocalInput::Btn_Taunt, L("Taunt") };
							case BattleAction::Special: return { LocalInput::Btn_Special, L("Special") };
							case BattleAction::MacroAB: return { LocalInput::Btn_MacroAB, L("Macro") };
							case BattleAction::MacroBC: return { LocalInput::Btn_MacroBC, L("Macro") };
							case BattleAction::MacroABC: return { LocalInput::Btn_MacroABC, L("Macro") };
							case BattleAction::MacroABCD: return { LocalInput::Btn_MacroABCD, L("Macro") };
							case BattleAction::MacroFn1: return { LocalInput::Btn_Fn1, L("Function 1") };
							case BattleAction::MacroFn2: return { LocalInput::Btn_Fn2, L("Function 2") };
							case BattleAction::MacroResetPositions: return { LocalInput::Btn_Reset, L("Reset positions") };
							default: return { 0, ControllerOverrideManager::GetBattleActionLabel(action) };
							}
						};

					// The keyboard as it is right now, so a row's prompt lights while its key is held.
					std::array<BYTE, 256> liveState{};
					const bool liveValid = mappingTarget.deviceHandle && controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, liveState);
					const KeyboardMapping defaultMapping = KeyboardMapping::CreateDefault();

					const float columnWidth = 340.0f * em;
					const float fieldWidth = 108.0f * em;

					auto drawRow = [&](bool isMenu, int actionValue, int rowIndex, bool confirmForRow, bool clearForRow, float glyphSlots)
						{
							const MenuAction menuAction = static_cast<MenuAction>(actionValue);
							const BattleAction battleAction = static_cast<BattleAction>(actionValue);
							const RowInfo info = isMenu ? menuInfo(menuAction) : battleInfo(battleAction);
							const std::vector<uint32_t> keys = isMenu ? mapping.menuBindings[menuAction] : mapping.battleBindings[battleAction];
							std::vector<uint32_t> defaults;
							if (isMenu)
							{
								auto it = defaultMapping.menuBindings.find(menuAction);
								if (it != defaultMapping.menuBindings.end()) defaults = it->second;
							}
							else
							{
								auto it = defaultMapping.battleBindings.find(battleAction);
								if (it != defaultMapping.battleBindings.end()) defaults = it->second;
							}
							auto commit = [&](const std::vector<uint32_t>& value)
								{
									if (isMenu)
										commitMenuBinding(menuAction, value);
									else
										commitBattleBinding(battleAction, value);
								};

							const bool isSelected = (rowIndex == navState.selectedIndex);
							const bool isCapturing = captureState.capturing && captureState.isMenu == isMenu &&
								(isMenu ? captureState.menuAction == menuAction : captureState.battleAction == battleAction);
							bool held = false;
							if (liveValid && !captureState.capturing)
							{
								for (uint32_t vk : keys)
									held = held || (vk < 256 && (liveState[vk] & 0x80) != 0);
							}

							ImDrawList* draw = ImGui::GetWindowDrawList();
							const ImVec2 a = ImGui::GetCursorScreenPos();
							const float h = ImGui::GetFrameHeight();
							const ImVec2 rowMin(a.x - 4.0f * em, a.y - 1.0f * em);
							const ImVec2 rowMax(a.x + columnWidth + 4.0f * em, a.y + h + 1.0f * em);
							if (isSelected)
								draw->AddRectFilled(rowMin, rowMax, LabUi::Accent(0.22f), 4.0f * em);
							else if (rowIndex % 2 == 1)
								draw->AddRectFilled(rowMin, rowMax, LabUi::Row(0.6f), 4.0f * em);

							const float glyphH = h - 1.0f * em;
							DeviceArt::DrawInputGlyph(draw, ImVec2(a.x + 2.0f * em, a.y + 0.5f * em), glyphH, info.glyph, held);
							const float glyphColumn = glyphH * glyphSlots + 10.0f * em;

							const float side = h;
							const float buttonsW = 2.0f * side + 2.0f * 3.0f * em;
							const float labelW = columnWidth - glyphColumn - fieldWidth - buttonsW - 6.0f * em;
							LabUi::TextEllipsis(draw, ImVec2(a.x + glyphColumn, a.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
								a.x + glyphColumn + labelW, info.name.c_str(), isSelected || held ? LabUi::Text() : LabUi::Soft());
							ImGui::Dummy(ImVec2(glyphColumn + labelW + 6.0f * em, h));
							ImGui::SameLine(0.0f, 0.0f);

							const std::string fieldText = isCapturing ? L("Press a key...") : (keys.empty() ? std::string(Messages.Unbound()) : describeBindings(keys));
							bool toggleCapture = ImGuiHotkey::KeyField("##key", fieldText, isCapturing, !keys.empty(), fieldWidth, true);
							if (isCapturing)
								LabUi::ItemTip(L("Press the key you want on this keyboard. Escape or a click here cancels, Enter clears the row.").c_str());
							else
								LabUi::ItemTip(L("Click, then press the key you want on this keyboard.").c_str());
							if (isSelected && confirmForRow && !captureState.capturing)
								toggleCapture = true;
							if (toggleCapture)
							{
								if (isCapturing)
								{
									captureState.capturing = false;
									captureState.baselineValid = false;
								}
								else
								{
									captureState.capturing = true;
									captureState.isMenu = isMenu;
									captureState.menuAction = isMenu ? menuAction : MenuAction::Up;
									captureState.battleAction = isMenu ? BattleAction::Up : battleAction;
									captureState.baselineState.fill(0);
									captureState.baselineValid = false;
									if (mappingTarget.deviceHandle)
										captureState.baselineValid = controllerManager.GetKeyboardStateSnapshot(mappingTarget.deviceHandle, captureState.baselineState);
								}
							}

							ImGui::SameLine(0.0f, 3.0f * em);
							if (LabUi::IconButton("##clear", LabUi::Icon_Close, side, LabUi::Soft(),
								L("Clear: leaves this row without a key.").c_str()) || clearForRow)
							{
								commit({});
								if (isCapturing)
								{
									captureState.capturing = false;
									captureState.baselineValid = false;
								}
							}

							ImGui::SameLine(0.0f, 3.0f * em);
							{
								const std::string defaultText = defaults.empty() ? std::string(Messages.Unbound()) : describeBindings(defaults);
								const std::string tip = FormatText(L("Default: puts this row back to %s.").c_str(), defaultText.c_str());
								if (LabUi::IconButton("##default", LabUi::Icon_Reset, side, LabUi::Soft(), tip.c_str()))
								{
									commit(defaults);
									if (isCapturing)
									{
										captureState.capturing = false;
										captureState.baselineValid = false;
									}
								}
							}
						};


                                        bool headerClose = DialogHeader(LabUi::Icon_Keyboard, Messages.Configure_keyboard_mapping(),
                                                FormatText(Messages.Mapping_for_s(), mappingTarget.displayName.c_str()).c_str());
                                        LabUi::Hint(L("On the keyboard itself: Up and Down pick a row, Confirm binds it, Return or Esc closes, and holding Right for two seconds clears the row.").c_str());

                                        int rowIndex = 0;

                                        // Compact rows, two columns: there are 29 of them, and the dialog has to fit a 720p screen.
                                        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * em, 3.0f * em));
                                        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * em, 3.0f * em));

                                        ImGui::BeginGroup();
                                        Caption(Messages.Menu_action());
                                        ImGui::PushID("MenuSection");
					for (MenuAction action : ControllerOverrideManager::GetMenuActions())
					{
						ImGui::PushID(static_cast<int>(action));
						const bool confirmForRow = navConfirm && (rowIndex == navState.selectedIndex);
						const bool clearForRow = navClear && (rowIndex == navState.selectedIndex);
						drawRow(true, static_cast<int>(action), rowIndex, confirmForRow, clearForRow, 2.0f);
						ImGui::PopID();
						++rowIndex;
					}
					ImGui::PopID();
                                        ImGui::EndGroup();

                                        ImGui::SameLine(0.0f, 22.0f * em);
                                        ImGui::BeginGroup();
                                        Caption(Messages.Battle_action());
					ImGui::PushID("BattleSection");
					for (BattleAction action : ControllerOverrideManager::GetBattleActions())
					{
						ImGui::PushID(static_cast<int>(action));
						const bool confirmForRow = navConfirm && (rowIndex == navState.selectedIndex);
						const bool clearForRow = navClear && (rowIndex == navState.selectedIndex);
						drawRow(false, static_cast<int>(action), rowIndex, confirmForRow, clearForRow, 3.5f);
						ImGui::PopID();
						++rowIndex;
					}
					ImGui::PopID();
                                        ImGui::EndGroup();
                                        ImGui::PopStyleVar(2);

					ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
                                        // "Set all to default" on the left (it is not a way out), Close on the right.
                                        if (LabUi::IconTextButton("##mapping_default", LabUi::Icon_Reset, Messages.Set_all_to_default()))
                                        {
                                                // Reset this keyboard to full BBCF defaults
                                                KeyboardMapping defaultMapping = KeyboardMapping::CreateDefault();
                                                mapping = defaultMapping; // update our local copy
                                                controllerManager.SetKeyboardMapping(mappingTarget, mapping);

						// Kill any ongoing capture
						captureState.capturing = false;
						captureState.baselineValid = false;
					}
                                        LabUi::SameLineRight(ImGui::ButtonWidth(Messages.Close()));
                                        if (LabUi::Button(Messages.Close(), true) || headerClose)
                                        {
                                                mappingPopupOpen = false;
                                                captureState.capturing = false;
                                                captureState.baselineValid = false;
                                                ImGui::CloseCurrentPopup();
                                        }

					// NEW: handle navClose *before* ending the popup
					if (!captureState.capturing && !suppressNavThisFrame && navClose)
					{
						mappingPopupOpen = false;
						captureState.capturing = false;
						captureState.baselineValid = false;
						ImGui::CloseCurrentPopup();
					}

					// Only ONE EndPopup here
					ImGui::EndPopup();

					if (!mappingPopupOpen)
					{
						controllerManager.SetMappingPopupActive(false);
					}
				}

				static bool s_ignoredWasOpen = false;
				if (!ignoredListOpen)
					s_ignoredWasOpen = false;
				if (ignoredListOpen)
				{
					// A window of rows in the page's look: a dot (green = plugged in), the name,
					// whether it is plugged in, and Unignore at the right of the row.
					ImGui::SetNextWindowSize(ImVec2(460.0f * em, 240.0f * em), ImGuiCond_FirstUseEver);
					// In front of the menu it was opened from, each time it opens.
					if (!s_ignoredWasOpen)
						ImGui::SetNextWindowFocus();
					s_ignoredWasOpen = true;
					ImGui::SetNextWindowBgAlpha(0.97f);
					ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 9.0f * em);
					ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * em, 10.0f * em));
					const bool ignoredVisible = ImGui::Begin(ignoredKeyboardWindowId, &ignoredListOpen, ImGuiWindowFlags_NoCollapse);
					ImGui::PopStyleVar(2);
                                        if (ignoredVisible)
                                        {
                                                auto ignoredDevices = controllerManager.GetIgnoredKeyboardSnapshot();
                                                LabUi::Hint(L("Keyboards the mod leaves out of the P1 list. Unignore one to offer it again.").c_str());
                                                if (ignoredDevices.empty())
                                                {
                                                        ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
                                                        ImGui::TextDisabled("%s", Messages.No_ignored_keyboards());
                                                }
                                                else
                                                {
                                                        ImDrawList* draw = ImGui::GetWindowDrawList();
                                                        for (const auto& dev : ignoredDevices)
                                                        {
                                                                const ImVec2 a = ImGui::GetCursorScreenPos();
                                                                const float w = ImGui::GetContentRegionAvail().x;
                                                                const float h = ImGui::GetFrameHeight() + 8.0f * em;
                                                                draw->AddRectFilled(a, ImVec2(a.x + w, a.y + h), LabUi::Row(), 6.0f * em);
                                                                draw->AddCircleFilled(ImVec2(a.x + 12.0f * em, a.y + h * 0.5f), 4.0f * em, dev.connected ? LabUi::Good() : LabUi::Faint(), 12);
                                                                const std::string unignoreLabel = FormatText("%s##%s", Messages.Unignore(), dev.canonicalId.c_str());
                                                                const float bw = ImGui::ButtonWidth(unignoreLabel.c_str());
                                                                const float lineH = ImGui::GetTextLineHeight();
                                                                LabUi::TextEllipsis(draw, ImVec2(a.x + 24.0f * em, a.y + (h - lineH) * 0.5f), a.x + w - bw - 110.0f * em, dev.displayName.c_str(), LabUi::Text());
                                                                const char* state = dev.connected ? Messages.connected() : Messages.not_connected();
                                                                draw->AddText(ImVec2(a.x + w - bw - 100.0f * em, a.y + (h - lineH) * 0.5f), LabUi::Faint(), state);
                                                                ImGui::SetCursorScreenPos(ImVec2(a.x + w - bw - 4.0f * em, a.y + 4.0f * em));
                                                                if (LabUi::Button(unignoreLabel.c_str()))
                                                                {
                                                                        controllerManager.UnignoreKeyboard(dev.canonicalId);
                                                                }
                                                                ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + h + 4.0f * em));
                                                                ImGui::Dummy(ImVec2(0.0f, 0.0f));
                                                        }
                                                }
					}
					ImGui::End();
				}
			}
		}
	}
}