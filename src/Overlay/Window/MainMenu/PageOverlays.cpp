#include "MainMenuPages.h"

#include "Audio/GameMute.h"
#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayPauseHud.h"
#include "Game/ReplayAi/BotNotes.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/TasManager.h"
#include "Network/TestLink.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Window/FrameAdvantage/FrameAdvantage.h"
#include "Overlay/Window/FrameHistory/FrameHistoryWindow.h"
#include "Overlay/Window/HitboxOverlay.h"
#include "Overlay/Window/ScrWindow.h"
#include "Overlay/Widget/GameToast.h"
#include "Overlay/Widget/HotkeyBindWidget.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/WindowManager.h"

#include "imgui.h"

namespace MainMenu
{
	namespace
	{
		// The most idle frames the frame history's "Stop when idle" count goes to (10 seconds).
		constexpr int kMaxIdleFramesToStop = 600;

		// How many frames one press of the step hotkey (or the button) moves forward. File
		// scope rather than a static inside the draw function, because the hotkeys are
		// polled from WindowManager whether this page is on screen or not.
		int g_framesToStep = 1;

		bool InTrainingOrReplay()
		{
			return g_gameVals.pGameMode
				&& (*g_gameVals.pGameMode == GameMode_Training || *g_gameVals.pGameMode == GameMode_ReplayTheater);
		}

		// A card title with a switch at its right end, and the "where it works" note beside the
		// title. Returns true when the switch changed.
		bool TitleWithSwitch(const char* title, const char* reason, const char* id, bool* on, const char* tip)
		{
			const float em = LabUi::Em();
			LabUi::CardTitle(title, reason);
			LabUi::SameLineRight(28.0f * em);
			const float y = ImGui::GetCursorPosY();
			ImGui::SetCursorPosY(y + (ImGui::GetFrameHeight() - 15.0f * em) * 0.5f);
			const bool changed = LabUi::Switch(id, on, 28.0f / 34.0f);
			LabUi::ItemTip(tip);
			return changed;
		}

		// Out of its mode (Kam 2026-12-17): drawn faded like the Hitboxes and Frame history cards,
		// with the "where it works" note beside the title, but still live - its settings can be
		// set ahead of time; what it does only happens in its mode.
		struct OutOfMode
		{
			bool on;
			explicit OutOfMode(bool out) : on(out)
			{
				if (on)
					ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * ImGui::GetStyle().DisabledAlpha);
			}
			// Before the card ends: a window has to end with the style stack it began with.
			void End() { if (on) ImGui::PopStyleVar(); on = false; }
			~OutOfMode() { End(); }
		};

		void DrawHitboxCard(const PageContext& ctx)
		{
			const float em = LabUi::Em();
			const bool usable = isHitboxOverlayEnabledInCurrentState();
			HitboxOverlay* overlay = ctx.container->GetWindow<HitboxOverlay>(WindowType_HitboxOverlay);
			static bool isOpen = false;

			Anchor(Overlays_Hitboxes);
			LabUi::BeginCard("##hitboxes");
			ImGui::BeginDisabled(!usable);
			if (TitleWithSwitch(L("Hitboxes").c_str(), usable ? nullptr : L("in training, versus or a replay").c_str(),
					"##hitbox_on", &isOpen, Messages.Enable_hitbox_overlay_tooltip()))
			{
				if (isOpen)
					overlay->Open();
				else
				{
					g_gameVals.isFrameFrozen = false;
					overlay->Close();
				}
			}

			if (!isOpen || !usable)
			{
				LabUi::Hint(L("Off. Turn it on to draw the boxes over both characters.").c_str());
			}
			else
			{
				const float labelW = 52.0f * em;
				const bool charsLoaded = !g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
				if (charsLoaded)
				{
					ImGui::AlignTextToFramePadding();
					ImGui::TextDisabled("%s", L("Show").c_str());
					ImGui::SameLine(labelW);
					LabUi::BeginChips();
					for (int i = 0; i < 2; ++i)
					{
						Player& player = i == 0 ? g_interfaces.player1 : g_interfaces.player2;
						const std::string label = FormatText("%s %s", i == 0 ? "P1" : "P2",
							getCharacterNameByIndexA(player.GetData()->charIndex).c_str());
						ImGui::PushID(i);
						if (LabUi::Chip(label.c_str(), overlay->drawCharacterHitbox[i],
								FormatText(L("Draw %s's boxes. Doing now: %s").c_str(), label.c_str(), player.GetData()->currentAction).c_str()))
							overlay->drawCharacterHitbox[i] = !overlay->drawCharacterHitbox[i];
						ImGui::PopID();
					}
				}

				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", L("Draw").c_str());
				ImGui::SameLine(labelW);
				LabUi::BeginChips();
				struct Opt { bool* value; const char* label; const char* tip; };
				const Opt opts[] = {
					{ &overlay->drawHitboxHurtbox, L("Hit & hurtboxes").c_str(), Messages.Draw_hitbox_hurtbox_tooltip() },
					{ &overlay->drawOriginLine, L("Origin").c_str(), Messages.Origin_point_note() },
					{ &overlay->drawCollisionBoxes, L("Collision").c_str(), Messages.Collision_box_note() },
					{ &overlay->drawRangeCheckBoxes, L("Throw range").c_str(), Messages.Throw_range_help() },
				};
				for (const Opt& o : opts)
				{
					if (LabUi::Chip(o.label, *o.value, o.tip))
						*o.value = !*o.value;
				}

				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", L("Border").c_str());
				ImGui::SameLine(labelW);
				LabUi::StepperF("##border", &overlay->RectThickness(), 0.0f, 5.0f, 0.5f, "%.1f");
				LabUi::ItemTip(L("How thick the box outlines are.").c_str());
				ImGui::SameLine(0.0f, 16.0f * em);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", L("Fill").c_str());
				ImGui::SameLine();
				float fillPct = overlay->RectFillTransparency() * 100.0f;
				if (LabUi::StepperF("##fill", &fillPct, 0.0f, 100.0f, 5.0f, "%.0f%%"))
					overlay->RectFillTransparency() = fillPct / 100.0f;
				LabUi::ItemTip(L("How see-through the inside of the boxes is.").c_str());
			}
			ImGui::EndDisabled();
			LabUi::EndCard();
		}

		// The freeze key (default C) or the step key is also one of the player's game buttons
		// (Kam 2026-12-18: keep C, but say so): a warning under the card's controls, drawn at full
		// strength even when the card is faded, and the key right there to change it.
		void DrawFreezeKeyConflicts()
		{
			const float em = LabUi::Em();
			const HotkeyManager::Action actions[] = { HotkeyManager::Hotkey_FreezeFrame, HotkeyManager::Hotkey_StepFrames };
			for (HotkeyManager::Action action : actions)
			{
				HotkeyBinding binding = HotkeyManager::GetBinding(action);
				const std::string warning = ImGuiHotkey::GameButtonConflict(action, binding);
				if (warning.empty())
					continue;
				ImGui::PushID((int)action);
				ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
				const float icon = 14.0f * em;
				const ImVec2 at = ImGui::GetCursorScreenPos();
				LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_Keyboard,
					ImVec2(at.x + icon * 0.5f, at.y + ImGui::GetTextLineHeight() * 0.5f), icon, LabUi::Gold());
				ImGui::SetCursorScreenPos(ImVec2(at.x + icon + 6.0f * em, at.y));
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
				ImGui::PushTextWrapPos(0.0f);
				ImGui::TextUnformatted(warning.c_str());
				ImGui::PopTextWrapPos();
				ImGui::PopStyleColor();
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + icon + 6.0f * em);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", action == HotkeyManager::Hotkey_FreezeFrame
					? L("Freeze key").c_str() : L("Step key").c_str());
				ImGui::SameLine(0.0f, 8.0f * em);
				if (ImGuiHotkey::BindWidget("##conflict_bind", binding, HotkeyManager::DefaultBindingString(action), nullptr))
					HotkeyManager::SetBinding(action, binding);
				ImGui::PopID();
			}
		}

		// Freezing and stepping: it works anywhere the hitbox overlay does, with or without boxes
		// drawn, but only in training and replays - in versus a pause is not something one player
		// should be able to do to the other. A freeze that holds the game anyway (in versus the
		// palette editor's Freeze frame box) can always be undone here: the freeze notice sends
		// players without a freeze key to this card.
		void DrawFreezeCard()
		{
			const float em = LabUi::Em();
			const bool usable = isHitboxOverlayEnabledInCurrentState() && InTrainingOrReplay();
			const bool holding = g_gameVals.isFrameFrozen && g_gameVals.pGameMode && g_gameVals.pGameState
				&& isFramePauseEnabledInCurrentState();
			Anchor(Overlays_FrameStep);
			LabUi::BeginCard("##freeze");
			OutOfMode faded(!usable && !holding);
			LabUi::CardTitle(L("Freeze & frame step").c_str(), usable ? nullptr : L("in training or a replay").c_str());
			{
				const std::string freezeKey = HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_FreezeFrame));
				const std::string stepKey = HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_StepFrames));
				const float w1 = (std::max)(20.0f * em, ImGui::CalcTextSize(freezeKey.c_str()).x + 8.0f * em);
				const float w2 = (std::max)(20.0f * em, ImGui::CalcTextSize(stepKey.c_str()).x + 8.0f * em);
				LabUi::SameLineRight(w1 + w2 + 4.0f * em);
				LabUi::KeyTag(freezeKey.c_str());
				LabUi::ItemTip(FormatText(L("%s freezes and unfreezes.").c_str(), freezeKey.c_str()).c_str());
				ImGui::SameLine(0.0f, 4.0f * em);
				LabUi::KeyTag(stepKey.c_str());
				LabUi::ItemTip(FormatText(L("%s steps forward while frozen.").c_str(), stepKey.c_str()).c_str());
			}

			const float side = ImGui::GetFrameHeight();
			const bool frozen = g_gameVals.isFrameFrozen;
			// Unfreezing always works; freezing only where it is allowed.
			if (LabUi::IconButton("##freeze_toggle", frozen ? LabUi::Icon_Play : LabUi::Icon_Pause, side,
					frozen ? LabUi::Text() : LabUi::Soft(), Messages.Freeze_frame_tooltip())
				&& (frozen || usable))
			{
				g_gameVals.isFrameFrozen = !frozen;
			}
			ImGui::SameLine(0.0f, 4.0f * em);
			if (LabUi::IconButton("##step", LabUi::Icon_Step, side, LabUi::Soft(), Messages.Step_frames_tooltip(), true, !frozen)
				&& g_gameVals.pFrameCount)
			{
				g_gameVals.framesToReach = *g_gameVals.pFrameCount + g_framesToStep;
			}
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", L("by").c_str());
			ImGui::SameLine();
			LabUi::Stepper("##frames_to_step", &g_framesToStep, 1, 60, "%df");
			LabUi::ItemTip(Messages.Step_frames_count_tooltip());

			if (g_gameVals.pFrameCount)
			{
				const std::string count = std::to_string(*g_gameVals.pFrameCount);
				const std::string frameWord = L("frame");
				const float countW = (std::max)(ImGui::CalcTextSize("000000").x, ImGui::CalcTextSize(count.c_str()).x);
				LabUi::SameLineRight(ImGui::CalcTextSize(frameWord.c_str()).x + 6.0f * em + countW + 6.0f * em + side);
				ImGui::AlignTextToFramePadding();
				ImGui::TextDisabled("%s", frameWord.c_str());
				ImGui::SameLine(0.0f, 6.0f * em);
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + countW - ImGui::CalcTextSize(count.c_str()).x);
				ImGui::TextUnformatted(count.c_str());
				ImGui::SameLine(0.0f, 6.0f * em);
				// The counter is a game timer as well: only reset where the freeze itself works.
				if (LabUi::IconButton("##reset_count", LabUi::Icon_Reset, side, LabUi::Soft(), Messages.Reset_frame_counter_tooltip())
					&& usable)
				{
					*g_gameVals.pFrameCount = 0;
					g_gameVals.framesToReach = 0;
				}
			}
			faded.End();
			DrawFreezeKeyConflicts();
			LabUi::EndCard();
		}

		// Greyed on the same terms as the others: the figure is drawn in a training match only.
		// The switch stays live either way - it writes a setting, worth setting before loading in.
		void DrawHpNumbersCard(float width, float height)
		{
			const bool usable = isInMatch() && g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_Training;
			static bool showHpNumbers = Settings::settingsIni.showHpNumbers;
			Anchor(Overlays_HpNumbers);
			LabUi::BeginCard("##hp_numbers", width, height);
			OutOfMode faded(!usable);
			if (TitleWithSwitch(L("HP numbers").c_str(), usable ? nullptr : L("in training").c_str(), "##hp_on", &showHpNumbers,
					L("Abyss mode draws the remaining HP as a number over each health bar; this turns the same display on in training. It stays off in every other mode.").c_str()))
			{
				Settings::settingsIni.showHpNumbers = showHpNumbers;
				Settings::changeSetting("ShowHpNumbers", showHpNumbers ? "1" : "0");
			}
			LabUi::Hint(L("The exact HP over each health bar, like Abyss mode.").c_str());
			faded.End();
			LabUi::EndCard();
		}

		void DrawFrameHistoryCard(const PageContext& ctx)
		{
			const float em = LabUi::Em();
			const bool usable = isFrameHistoryEnabledInCurrentState()
				&& !g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
			FrameHistoryWindow* frameHistWin = ctx.container->GetWindow<FrameHistoryWindow>(WindowType_FrameHistory);

			Anchor(Overlays_FrameHistory);
			LabUi::BeginCard("##frame_history");
			ImGui::BeginDisabled(!usable);
			// "Frame data" (Kam 12-23): three independent parts of one readout. Each part's own
			// options sit under it, indented, and only while it is on. Everything here writes
			// settingsIni, which both windows read every frame - no copy to sync, no restart.
			LabUi::CardTitle(L("Frame data").c_str(), usable ? nullptr : L("in a match, in training or a replay").c_str());
			const float nameW = 130.0f * em;
			const float childIndent = 22.0f * em;
			bool showBar = Settings::settingsIni.frameHistoryEnabled;
			bool showAdv = Settings::settingsIni.frameDataShowAdvantage;
			bool showGaps = Settings::settingsIni.frameDataShowGaps;
			ImVec2 gearMax(0.0f, 0.0f);

			if (LabUi::OptionCheck("##fd_bar", &showBar, L("Show frame bar").c_str(),
					L("what each player does, frame by frame").c_str(), Messages.FrameHistory_help(), nameW))
				SetFrameDataShown(showBar, showAdv, showGaps);
			if (showBar)
			{
				ImGui::Indent(childIndent);
				// When the bar stops, then whether idle frames get a box.
				{
					const ImVec2 rowStart = ImGui::GetCursorScreenPos();
					const std::string stopName = L("Stop when idle");
					const float childNameW = nameW - childIndent;
					bool stopWhenIdle = Settings::settingsIni.frameHistoryAutoReset;
					if (LabUi::OptionCheck("##fh_reset", &stopWhenIdle, stopName.c_str(), "",
							Messages.FrameHistory_auto_reset_help(), childNameW))
					{
						Settings::settingsIni.frameHistoryAutoReset = stopWhenIdle;
						Settings::changeSetting("FrameHistoryAutoReset", stopWhenIdle ? "1" : "0");
					}
					const ImVec2 rowEnd = ImGui::GetCursorScreenPos();
					// Where OptionCheck would put its description: the idle-frame count, or what off means.
					const float rowH = 24.0f * em;
					const float descX = rowStart.x + 14.0f * em + 8.0f * em
						+ (std::max)(ImGui::CalcTextSize(stopName.c_str()).x, childNameW) + 8.0f * em;
					ImGui::SetCursorScreenPos(ImVec2(descX, rowStart.y + (rowH - 22.0f * em) * 0.5f));
					if (stopWhenIdle)
					{
						int idleFrames = (std::max)(1, (std::min)(kMaxIdleFramesToStop, Settings::settingsIni.frameHistoryIdleFramesToStop));
						ImGui::AlignTextToFramePadding();
						ImGui::TextDisabled("%s", L("after").c_str());
						ImGui::SameLine(0.0f, 6.0f * em);
						if (LabUi::Stepper("##fh_idle_frames", &idleFrames, 1, kMaxIdleFramesToStop, "%df"))
						{
							Settings::settingsIni.frameHistoryIdleFramesToStop = idleFrames;
							Settings::changeSetting("FrameHistoryIdleFramesToStop", std::to_string(idleFrames));
						}
						ImGui::SameLine(0.0f, 6.0f * em);
						ImGui::AlignTextToFramePadding();
						ImGui::TextDisabled("%s", L("idle in a row").c_str());
					}
					else
					{
						ImGui::AlignTextToFramePadding();
						ImGui::TextDisabled("%s", L("never: one continuous bar").c_str());
					}
					ImGui::SetCursorScreenPos(rowEnd);
				}
				bool showIdle = Settings::settingsIni.frameHistoryCountEmptyFrames;
				if (LabUi::OptionCheck("##fh_empty", &showIdle, L("Show idle frames").c_str(),
						L("blank boxes, so gaps show").c_str(), Messages.FrameHistory_count_empty_frames_help(), nameW - childIndent))
				{
					Settings::settingsIni.frameHistoryCountEmptyFrames = showIdle;
					Settings::changeSetting("FrameHistoryCountEmptyFrames", showIdle ? "1" : "0");
				}
				// Box size: the gear opens the sliders, the current size beside it.
				{
					const float side = ImGui::GetFrameHeight();
					const float rowH = 24.0f * em;
					const ImVec2 rowStart = ImGui::GetCursorScreenPos();
					ImGui::SetCursorScreenPos(ImVec2(rowStart.x, rowStart.y + (rowH - side) * 0.5f));
					if (LabUi::IconButton("##fh_size", LabUi::Icon_Settings, side, LabUi::Soft(), L("Box width, height and spacing").c_str(), false, !usable))
						ImGui::OpenPopup("##fh_size_popup");
					gearMax = ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y);
					ImGui::SameLine(0.0f, 8.0f * em);
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted(L("Box size").c_str());
					ImGui::SameLine(0.0f, 8.0f * em);
					ImGui::AlignTextToFramePadding();
					ImGui::TextDisabled("%.0f x %.0f px, %s %.0f px", frameHistWin->width, frameHistWin->height,
						Messages.spacing(), frameHistWin->spacing);
					ImGui::SetCursorScreenPos(ImVec2(rowStart.x, rowStart.y + rowH));
					ImGui::Dummy(ImVec2(0.0f, 0.0f));
				}
				ImGui::Unindent(childIndent);
			}

			// Advantage and gaps: what the Frame advantage window showed. A stagger recovery counts
			// as free for advantage by itself now (PlayerExtendedData.cpp, the idle list), so the
			// "Stagger hits too" child of 9.0 is gone.
			if (LabUi::OptionCheck("##fd_adv", &showAdv, L("Show advantage").c_str(),
					L("who can act first after each exchange").c_str(),
					L("Frame advantage after each exchange, per player: how many frames sooner (+) or later (-) each one can act than the other. At the frame bar's right end with the bar on; on its own, the small Frame advantage window.").c_str(), nameW))
				SetFrameDataShown(showBar, showAdv, showGaps);
			if (LabUi::OptionCheck("##fd_gaps", &showGaps, L("Show gaps").c_str(),
					L("frames between blocked or hit moves").c_str(),
					L("The gap between two blocked or hit moves of the last string, per player (30 at most). Small gaps are frame traps; a gap lets the defender act. At the frame bar's right end with the bar on; on its own, the small Frame advantage window.").c_str(), nameW))
				SetFrameDataShown(showBar, showAdv, showGaps);

#ifdef BBCF_DEV_TOOLS
			// "overlays.ui fhsize": the box size popup, for screenshots of it (TestLink copies).
			static bool s_registered = false;
			static bool s_devOpen = false;
			if (!s_registered && TestLink::TestCopy())
			{
				s_registered = true;
				TestLink::RegisterCommand("overlays.ui", [](const std::string& what) { if (what == "fhsize") s_devOpen = true; });
			}
			if (s_devOpen) { s_devOpen = false; ImGui::OpenPopup("##fh_size_popup"); }
#endif
			// Under the gear, its left edge on the gear's: a small panel of three labelled
			// sliders and a preview of one box at the size set (2026-12-16 restyle).
			ImGui::SetNextWindowPos(ImVec2(gearMax.x, gearMax.y + 4.0f * em), ImGuiCond_Appearing, ImVec2(0.0f, 0.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * em, 10.0f * em));
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // solid over the page, whatever the overlay's see-through setting
			ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
			const bool sizeOpen = ImGui::BeginPopup("##fh_size_popup");
			ImGui::PopStyleColor();
			ImGui::PopStyleVar(2);
			if (sizeOpen)
			{
				// Drawn inside the card's BeginDisabled: a popup of an enabled card must not look
				// disabled, and this one only opens while the card is usable.
				ImGui::EndDisabled();
				ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
				ImGui::TextUnformatted(L("Frame history boxes").c_str());
				ImGui::PopStyleColor();
				const float column = 80.0f * em;
				const auto row = [&](const char* id, const char* label, float* value, const char* key)
				{
					ImGui::AlignTextToFramePadding();
					ImGui::TextUnformatted(label);
					ImGui::SameLine(column);
					ImGui::SetNextItemWidth(170.0f * em);
					if (ImGui::SliderFloat(id, value, 1.0f, 100.0f, "%.0f px"))
						Settings::changeSetting(key, std::to_string(*value));
				};
				row("##fh_w", Messages.Box_width(), &frameHistWin->width, "FrameHistoryWidth");
				row("##fh_h", Messages.Box_height(), &frameHistWin->height, "FrameHistoryHeight");
				row("##fh_s", Messages.spacing(), &frameHistWin->spacing, "FrameHistorySpacing");
				// Three boxes at the size and spacing set (capped to the popup), so a change shows
				// here as well as on the bar itself.
				{
					ImDrawList* draw = ImGui::GetWindowDrawList();
					const float maxW = ImGui::GetContentRegionAvail().x;
					const float bw = (std::min)(frameHistWin->width, 40.0f * em);
					const float bh = (std::min)(frameHistWin->height, 40.0f * em);
					const float gap = (std::min)(frameHistWin->spacing, 20.0f * em);
					ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
					const ImVec2 p = ImGui::GetCursorScreenPos();
					const ImU32 colours[3] = { LabUi::Good(), LabUi::Bad(), LabUi::Accent() };
					float x = p.x + column;
					for (int i = 0; i < 3 && x + bw <= p.x + maxW; ++i)
					{
						draw->AddRectFilled(ImVec2(x, p.y), ImVec2(x + bw, p.y + bh), colours[i], 2.0f * em);
						x += bw + gap;
					}
					ImGui::Dummy(ImVec2(maxW, bh));
				}
				ImGui::BeginDisabled(!usable);
				ImGui::EndPopup();
			}
			ImGui::EndDisabled();
			LabUi::EndCard();
		}

		// A window tile; out of its mode faded, with the "where it works" note right of its name
		// (where a card's goes), and still clickable.
		bool ModeTile(const char* id, LabUi::Icon icon, const char* name, const char* tip, bool open, float w, float h, const std::string& reason)
		{
			OutOfMode faded(!reason.empty());
			const bool pressed = LabUi::Tile(id, icon, name, nullptr, tip, open, w, h);
			if (!reason.empty())
			{
				// Tile's own layout: padding 8, a 14 icon and 6 before the name.
				const float em = LabUi::Em();
				const ImVec2 min = ImGui::GetItemRectMin();
				const float x = min.x + 8.0f * em + 14.0f * em + 6.0f * em + ImGui::CalcTextSize(name).x + 8.0f * em;
				const float right = ImGui::GetItemRectMax().x - 8.0f * em - 14.0f * em;
				LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(x, min.y + 8.0f * em), right, reason.c_str(), LabUi::Faint());
			}
			return pressed;
		}

		void DrawWindowTiles(const PageContext& ctx)
		{
			const float em = LabUi::Em();
			const float gap = 6.0f * em;
			const float h = 44.0f * em;
			IWindow* combo = ctx.container->GetWindow(WindowType_ComboData);
			// They show the characters' data, so only in a match (any mode); they open anyway.
			const bool usable = isInMatch() && !g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr();
			const std::string reason = usable ? std::string() : L("in a match");
#ifdef BBCF_DEV_TOOLS
			// The raw input buffers (the game's 66/44/236/623... motion timers): a developer
			// readout, kept for future work but off the menu in normal builds (Kam 2026-12-15).
			const float w = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
			IWindow* p1 = ctx.container->GetWindow(WindowType_InputBufferP1);
			IWindow* p2 = ctx.container->GetWindow(WindowType_InputBufferP2);
			Anchor(Overlays_InputDisplay);
			if (ModeTile("##inputs_p1", LabUi::Icon_Keyboard, "Input buffers P1 (dev)",
					Messages.Input_buffer_button_tooltip(), p1 && p1->IsOpen(), w, h, reason) && p1)
				p1->ToggleOpen();
			ImGui::SameLine(0.0f, gap);
			if (ModeTile("##inputs_p2", LabUi::Icon_Keyboard, "Input buffers P2 (dev)",
					Messages.Input_buffer_button_tooltip(), p2 && p2->IsOpen(), w, h, reason) && p2)
				p2->ToggleOpen();
			ImGui::SameLine(0.0f, gap);
#else
			const float w = ImGui::GetContentRegionAvail().x;
			(void)gap;
#endif
			Anchor(Overlays_ComboData);
			if (ModeTile("##combo_data", LabUi::Icon_Chart, L("Combo data").c_str(),
					L("The combo being done, as it goes: combo time against the hitstun decay steps, hitstun left, proration, heat and the moves already used.").c_str(), combo && combo->IsOpen(), w, h, reason) && combo)
				combo->ToggleOpen();
		}
	}

#ifdef _DEBUG
	// Focus-free test commands for the freeze in the replay theater (TestLink copies only):
	//   freeze.step              the step key's press
	//   freeze.probe             logs the state once, now (with the trace on)
	//   freeze.trace 0|1         logs the battle's state every 60 frames and at each match
	//                            state change ("[FreezeTrace]"), to compare a replay watched
	//                            straight through with the same replay watched with freezes
	//   replay.pause 0|1         the replay theater's own pause
	//   replay.watch <path>      starts that replay file in the theater (from the main menu)
	namespace
	{
		bool s_testStep = false;
		bool s_trace = false;
		bool s_probe = false;
	}

	static void TickFreezeTestCommands()
	{
		static bool s_registered = false;
		if (!s_registered && TestLink::TestCopy())
		{
			s_registered = true;
			TestLink::RegisterCommand("freeze.step", [](const std::string&) { s_testStep = true; });
			TestLink::RegisterCommand("freeze.trace", [](const std::string& on) { s_trace = on != "0"; });
			TestLink::RegisterCommand("freeze.probe", [](const std::string&) { s_probe = true; });
			TestLink::RegisterCommand("replay.pause", [](const std::string& on) {
				const bool paused = ReplayPauseHud::SetPaused(on != "0");
				LOG(1, "[FreezeTrace] replay.pause %s: %d\n", on.c_str(), paused ? 1 : 0);
			});
			TestLink::RegisterCommand("replay.watch", [](const std::string& path) {
				std::string whyNot;
				const std::wstring wide(path.begin(), path.end());
				const bool ok = BotBuilder::WatchReplay(wide, whyNot);
				LOG(1, "[FreezeTrace] replay.watch %s: %s\n", path.c_str(), ok ? "started" : whyNot.c_str());
			});
		}
		if (!s_trace || !g_gameVals.pGameMode || !g_gameVals.pGameState || !g_gameVals.pFrameCount || !g_gameVals.pMatchState
			|| *g_gameVals.pGameMode != GameMode_ReplayTheater || *g_gameVals.pGameState != GameState_InMatch
			|| g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr())
			return;
		static int s_lastFrame = -1;
		static int s_lastMatchState = -1;
		const int frame = *g_gameVals.pFrameCount;
		const int matchState = *g_gameVals.pMatchState;
		const bool bucket = frame != s_lastFrame && frame % 60 == 0;
		const bool stateChange = matchState != s_lastMatchState;
		s_lastFrame = frame;
		s_lastMatchState = matchState;
		const bool probe = s_probe;
		s_probe = false;
		if (!bucket && !stateChange && !probe)
			return;
		char* base = GetBbcfBaseAdress();
		const CharData* p1 = g_interfaces.player1.GetData();
		const CharData* p2 = g_interfaces.player2.GetData();
		LOG(1, "[FreezeTrace] f=%d rframe=%d round=%d ms=%d timer=%d frozen=%d | P1 hp=%d x=%d y=%d act=%s | P2 hp=%d x=%d y=%d act=%s\n",
			frame, *reinterpret_cast<int*>(base + 0x11C0348), (int)*(base + 0x11C034C), matchState,
			g_gameVals.pMatchTimer ? *g_gameVals.pMatchTimer : -1, g_gameVals.isFrameFrozen ? 1 : 0,
			p1->currentHP, p1->position_x, p1->position_y, p1->currentAction,
			p2->currentHP, p2->position_x, p2->position_y, p2->currentAction);
	}
#endif

	// Freezing and frame-stepping, polled once a frame from WindowManager::HandleButtons.
	//
	// This is deliberately not read from DrawFreezeAndStep: that runs only while the mod
	// menu is open on the Overlays page, so the freeze hotkey silently did nothing for
	// anyone playing with the menu shut - which is everyone. The same gate the section
	// draws under still applies, so the key is inert outside training/versus/replay.
	void TickFreezeAndStepHotkeys()
	{
#ifdef _DEBUG
		// "freeze.toggle": the freeze key's press, for focus-free tests (TestLink copies).
		static bool s_registered = false;
		static bool s_testToggle = false;
		if (!s_registered && TestLink::TestCopy())
		{
			s_registered = true;
			TestLink::RegisterCommand("freeze.toggle", [](const std::string&) { s_testToggle = true; });
		}
		const bool testToggle = s_testToggle;
		s_testToggle = false;
		TickFreezeTestCommands();
		const bool testStep = s_testStep;
		s_testStep = false;
#else
		const bool testToggle = false;
		const bool testStep = false;
#endif
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState)
		{
			return;
		}
		if (!isHitboxOverlayEnabledInCurrentState())
		{
			return;
		}

		// The hotkey only freezes in training and replays. In versus the key belongs to the
		// players (a plain "C" is a common keyboard button for player 2), so a stray press
		// froze a live match. The menu checkbox is training and replays only too.
		// Not while a Ghost Bot is being built: its replays run in the theater at ~60x and a
		// stray press would hold the build.
		const bool hotkeyFreezeAllowed =
			(*g_gameVals.pGameMode == GameMode_Training ||
			*g_gameVals.pGameMode == GameMode_ReplayTheater) && !BotBuilder::Busy();

		// No Ctrl check needed: HotkeyManager matches modifiers exactly, so a plain "C"
		// freeze binding does not also fire on the Ctrl+C room-link shortcut.
		//
		// Unfreezing is looser than freezing (2026-12-17, "it doesn't unpause sometimes"): the
		// key the freeze notice names has to get the player out every time. So it also works
		// with Shift/Alt held (a keyboard player holding a modifier bound as a game button,
		// which the exact-modifier match silently refused), and in versus, where something
		// else - the palette editor's Freeze frame box - can freeze the match but the key
		// used to be refused outright.
		if (g_gameVals.isFrameFrozen)
		{
			if (testToggle || HotkeyManager::WasPressedAnyModifiers(HotkeyManager::Hotkey_FreezeFrame))
			{
				g_gameVals.isFrameFrozen = false;
				LOG(2, "[Freeze] unfrozen by the freeze key\n");
			}
		}
		else if (hotkeyFreezeAllowed && (testToggle || HotkeyManager::WasPressed(HotkeyManager::Hotkey_FreezeFrame)))
		{
			g_gameVals.isFrameFrozen = true;
			LOG(2, "[Freeze] frozen by the freeze key\n");
			BotRuntime::MarkFightLog();   // a moment noted while watching a bot, findable in its fight log
		}

		if (g_gameVals.isFrameFrozen && g_gameVals.pFrameCount &&
			(testStep || HotkeyManager::WasPressedOrRepeated(HotkeyManager::Hotkey_StepFrames)))
		{
			g_gameVals.framesToReach = *g_gameVals.pFrameCount + g_framesToStep;
		}
	}

	// The game is held by the plain freeze (the key, the menu's button, the palette editor's
	// box), as opposed to a freeze that tells the player about itself and ends on its own:
	// a save state's setup countdown, the playback loop's setup time, the TAS timeline, a
	// bot note being written.
	static bool PlainFreezeHoldsTheGame()
	{
		if (!g_gameVals.isFrameFrozen || !g_gameVals.pGameMode || !g_gameVals.pGameState)
			return false;
		// Where the pause hook (GameUpdatePause) actually stops the game. Anywhere else the
		// flag holds nothing, and a notice saying the game is paused would be a lie.
		if (!isFramePauseEnabledInCurrentState())
			return false;
		if (TasManager::Instance().IsActive() || UnlimitedPlaybackManager::Instance().IsLoopSetupFreezeActive() || BotNotes::IsOpen())
			return false;
		float remaining = 0.0f, total = 0.0f;
		ScrWindow* scr = WindowManager::GetInstance().GetWindowContainer()->GetWindow<ScrWindow>(WindowType_Scr);
		if (scr && scr->GetSetupDelayCountdown(&remaining, &total))
			return false;
		return true;
	}

	// "Press <key> to ...": the key drawn as a key, the sentence around it from the translation
	// (formatWithKey has one %s). With nothing bound, `unbound` instead.
	static void DrawPressKeyLine(HotkeyManager::Action action, const char* formatWithKey, const char* unbound)
	{
		const float em = LabUi::Em();
		const HotkeyBinding& binding = HotkeyManager::GetBinding(action);
		const ImVec4 soft = ImGui::ColorConvertU32ToFloat4(LabUi::Soft());
		if (binding.IsBound())
		{
			const std::string format = L(formatWithKey);
			const size_t at = format.find("%s");
			const std::string before = at == std::string::npos ? format : format.substr(0, at);
			const std::string after = at == std::string::npos ? std::string() : format.substr(at + 2);
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(soft, "%s", before.c_str());
			if (at != std::string::npos)
			{
				ImGui::SameLine(0.0f, 4.0f * em);
				LabUi::KeyTag(HotkeyManager::DisplayString(binding).c_str());
				if (!after.empty())
				{
					ImGui::SameLine(0.0f, 4.0f * em);
					ImGui::AlignTextToFramePadding();
					ImGui::TextColored(soft, "%s", after.c_str());
				}
			}
		}
		else
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(soft, "%s", L(unbound).c_str());
		}
	}

	// "Paused by the Improvement Mod - press C to unpause", under the round timer for as long
	// as the freeze holds (2026-12-17). People with the freeze key also bound as a game button
	// froze the match by accident and had no idea what had happened or how to get out.
	void DrawFreezeToast()
	{
		if (!PlainFreezeHoldsTheGame())
			return;

		LabUi::Scope look;
		const float em = LabUi::Em();
		if (GameToast::Begin("##freeze_toast", GameToast::Slot_Freeze, 0.0f, false))
		{
			GameToast::Header(LabUi::Icon_Pause, L("Paused by the Improvement Mod"), LabUi::Text());
			ImGui::SameLine(0.0f, 14.0f * em);
			DrawPressKeyLine(HotkeyManager::Hotkey_FreezeFrame, "Press %s to unpause",
				"Unpause it from the mod menu: Overlays, Freeze & frame step");
		}
		GameToast::End(GameToast::Slot_Freeze);
	}

	// "Game muted by the Improvement Mod - press Ctrl+F12 to unmute", for as long as the mute
	// hotkey has the game muted, anywhere the overlay draws: whoever muted it by accident sees
	// why there is no sound and how to get it back.
	void DrawMuteToast()
	{
		if (!GameMute::IsMuted())
			return;

		LabUi::Scope look;
		const float em = LabUi::Em();
		if (GameToast::Begin("##mute_toast", GameToast::Slot_Mute, 0.0f, false))
		{
			GameToast::Header(LabUi::Icon_Muted, L("Game muted by the Improvement Mod"), LabUi::Text());
			ImGui::SameLine(0.0f, 14.0f * em);
			DrawPressKeyLine(HotkeyManager::Hotkey_MuteGame, "Press %s to unmute",
				"Bind the mute hotkey in Settings, Hotkeys, then press it to unmute");
		}
		GameToast::End(GameToast::Slot_Mute);
	}

	void DrawOverlaysPage(const PageContext& ctx)
	{
		LabUi::Scope look;
		const float em = LabUi::Em();
		const float gap = 6.0f * em;

		DrawHitboxCard(ctx);
		DrawFreezeCard();

		// (Frame advantage is part of the frame history now, 2026-12-15.)
		(void)gap;
		DrawHpNumbersCard(ImGui::GetContentRegionAvail().x, 60.0f * em);

		DrawFrameHistoryCard(ctx);
		DrawWindowTiles(ctx);
	}
}
