#include "LocalInputPanel.h"
#include "Overlay/Widget/LabUi.h"

#include "DeviceArt.h"

#include "Core/ControllerOverrideManager.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Input/LocalInputManager.h"
#include "Network/TestLink.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace
{
	using namespace LocalInput;

	constexpr ULONGLONG kGlowMs = 180;
	const char* const kPayload = "LOCALINPUT_DEVICE";
	const char* const kConfigurePopup = "##localinput_configure";
	const char* const kDisconnectedPopup = "##localinput_disconnected";

	bool g_hiddenOpen = false;          // the hidden-devices list is expanded
	std::string g_configureId;          // device whose window is open
	bool g_renaming = false;
	char g_renameBuffer[64] = {};
	int g_captureFor = -1;              // index into kGameButtons while listening
	std::string g_quickRenameId;        // device being renamed from the right-click menu
	bool g_openQuickRename = false;
	std::string g_disconnectedName;     // set when the configured device unplugs mid-way
	bool g_openDisconnected = false;
	// Dev builds, in a TestLink copy: "ctl.ui configure|rename|disconnected" opens that dialog
	// on the first device, for screenshots of each.
	std::string g_devOpen;

	// Kept out of the player cards: hidden by the player, keyboards nobody has typed on, and
	// anything unplugged. They live in the "Hidden devices" list instead.
	bool Hidden(const DeviceView& d)
	{
		return d.ignored || d.idle || !d.connected;
	}

	std::string HiddenReason(const DeviceView& d)
	{
		if (!d.connected)
			return d.ignored ? L("hidden, unplugged") : L("unplugged");
		if (d.ignored)
			return L("hidden by you");
		return L("never used");
	}

	std::string KindText(const DeviceView& d)
	{
		if (d.kind == DeviceKind::Keyboard)
			return L("Keyboard");
		const PadFamily family = d.model.Family();
		if (d.model.arcadeStick)
		{
			switch (family)
			{
			case PadFamily::Xbox: return L("Arcade stick (Xbox)");
			case PadFamily::PlayStation: return L("Arcade stick (PlayStation)");
			case PadFamily::Nintendo: return L("Arcade stick (Switch)");
			default: return L("Arcade stick");
			}
		}
		switch (family)
		{
		case PadFamily::Xbox: return L("Xbox controller");
		case PadFamily::PlayStation: return L("PlayStation controller");
		case PadFamily::Nintendo: return L("Switch controller");
		default: return L("Controller");
		}
	}

	// The text cut to maxWidth with "..." at the end, for labels drawn straight onto the draw
	// list (they do not wrap or clip, so a long name would run out of its tile).
	std::string FitText(const std::string& text, float maxWidth)
	{
		if (maxWidth <= 0.0f)
			return std::string();
		if (ImGui::CalcTextSize(text.c_str()).x <= maxWidth)
			return text;
		const float dotsW = ImGui::CalcTextSize("...").x;
		size_t len = text.size();
		while (len > 0)
		{
			--len;
			while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80)
				--len; // never cut a UTF-8 character in half
			if (ImGui::CalcTextSize(text.c_str(), text.c_str() + len).x + dotsW <= maxWidth)
				break;
		}
		return len > 0 ? text.substr(0, len) + "..." : (dotsW <= maxWidth ? std::string("...") : std::string());
	}

	void BigText(const char* text, ImU32 color, float scale)
	{
		ImGui::PushFont(nullptr, ImGui::GetFontSize() * scale);
		ImGui::PushStyleColor(ImGuiCol_Text, color);
		ImGui::TextUnformatted(text);
		ImGui::PopStyleColor();
		ImGui::PopFont();
	}

	// The mod's windows are slightly see-through; a popup over the menu must not be, or the
	// text behind it bleeds through.
	struct OpaquePopup
	{
		OpaquePopup()
		{
			const float em = LabUi::Em();
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 9.0f * em);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
			ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel()));
			ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 140));
		}
		~OpaquePopup()
		{
			ImGui::PopStyleColor(2);
			ImGui::PopStyleVar(3);
		}
	};

	// The dialogs' header (2026-12-16 restyle, like the Training page's dialogs): a mark in a
	// round field, the title, a faint line under it and an x. Returns true when the x is pressed.
	bool DialogHeader(LabUi::Icon icon, ImU32 iconColour, const char* title, const char* note)
	{
		const float em = LabUi::Em();
		const float side = 30.0f * em;
		const float closeSide = 22.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float right = p.x + ImGui::GetContentRegionAvail().x;
		const float lineH = ImGui::GetTextLineHeight();
		const bool two = note && *note;
		const float textH = two ? lineH * 2.0f + 2.0f * em : lineH;
		draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Field(), 32);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 15.0f * em, iconColour);
		const float tx = p.x + side + 10.0f * em;
		const float ty = p.y + (side - textH) * 0.5f;
		LabUi::TextEllipsis(draw, ImVec2(tx, ty), right - closeSide - 8.0f * em, title, LabUi::Text());
		if (two)
			LabUi::TextEllipsis(draw, ImVec2(tx, ty + lineH + 2.0f * em), right - closeSide - 8.0f * em, note, LabUi::Faint());
		ImGui::SetCursorScreenPos(ImVec2(right - closeSide, p.y + (side - closeSide) * 0.5f));
		const bool close = LabUi::IconButton("##dialog_close", LabUi::Icon_Close, closeSide, LabUi::Soft(), L("Close").c_str(), false);
		ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + side));
		ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
		return close;
	}

	// Buttons at the bottom right; the last is the accent one. Returns the index pressed, or -1.
	int DialogButtons(std::initializer_list<const char*> labels)
	{
		const float em = LabUi::Em();
		float width = 0.0f;
		for (const char* label : labels)
			width += ImGui::ButtonWidth(label) + 6.0f * em;
		width -= 6.0f * em;
		ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - width));
		int pressed = -1;
		int i = 0;
		const int last = static_cast<int>(labels.size()) - 1;
		for (const char* label : labels)
		{
			if (i > 0)
				ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(label, i == last))
				pressed = i;
			++i;
		}
		return pressed;
	}

	// A faint caption above a part of a dialog.
	void Caption(const char* text)
	{
		ImGui::Dummy(ImVec2(0.0f, 2.0f * LabUi::Em()));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(text);
		ImGui::PopStyleColor();
	}

	void StopCapture()
	{
		g_captureFor = -1;
		Manager::Get().EndCapture();
	}

	// The item just submitted drags this device onto a player card.
	void DrawDragPayload(const DeviceView& device)
	{
		if (!ImGui::BeginDragDropSource())
			return;
		ImGui::SetDragDropPayload(kPayload, device.id.c_str(), device.id.size() + 1);
		const ImVec2 at = ImGui::GetCursorScreenPos();
		DeviceArt::DrawIcon(ImGui::GetWindowDrawList(), at, ImGui::GetFontSize() * 1.6f,
			DeviceArt::StyleFor(device), IM_COL32(220, 225, 235, 255));
		ImGui::Dummy(ImVec2(ImGui::GetFontSize() * 2.7f, ImGui::GetFontSize() * 1.6f));
		ImGui::SameLine();
		ImGui::TextUnformatted(device.name.c_str());
		ImGui::EndDragDropSource();
	}

	// ------------------------------------------------------------------ player cards

	void DrawTile(const DeviceView& device, bool* openConfigure, DeviceView* target)
	{
		ImGui::PushID(device.id.c_str());
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ULONGLONG now = GetTickCount64();
		const bool active = device.connected && (device.controls.any() || now - device.lastInputMs < kGlowMs);
		const float height = ImGui::GetFontSize() * 2.6f;
		const float width = ImGui::GetContentRegionAvail().x;
		const ImVec2 a = ImGui::GetCursorScreenPos();
		const ImVec2 b(a.x + width, a.y + height);

		ImGui::InvisibleButton("##tile", ImVec2(width, height));
		const bool hovered = ImGui::IsItemHovered();
		if (ImGui::IsItemDeactivated() && hovered && ImGui::GetIO().MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < 36.0f)
		{
			*openConfigure = true;
			*target = device;
		}
		DrawDragPayload(device);
		if (ImGui::BeginPopupContextItem("##tile_menu"))
		{
			if (ImGui::MenuItem(L("Test and buttons...").c_str()))
			{
				*openConfigure = true;
				*target = device;
			}
			if (ImGui::MenuItem(L("Rename...").c_str()))
			{
				g_quickRenameId = device.id;
				strncpy_s(g_renameBuffer, device.name.c_str(), _TRUNCATE);
				g_openQuickRename = true;
			}
			const Side other = device.side == Side_P1 ? Side_P2 : Side_P1;
			if (ImGui::MenuItem(other == Side_P1 ? L("Move to Player 1").c_str() : L("Move to Player 2").c_str()))
				Manager::Get().Assign(device.id, other);
			ImGui::Separator();
			if (ImGui::MenuItem(L("Hide this device").c_str()))
				Manager::Get().SetIgnored(device.id, true);
			ImGui::EndPopup();
		}

		// Tile background: lit in the player's colour while the device is used.
		const ImU32 fill = active ? DeviceArt::PlayerColor(device.side, 0.45f)
			: hovered ? LabUi::FieldHover() : LabUi::Field();
		draw->AddRectFilled(a, b, fill, 6.0f);
		if (active)
			draw->AddRect(a, b, DeviceArt::PlayerColor(device.side), 6.0f, 0, 2.0f);

		const float iconH = height * 0.62f;
		const ImU32 iconColor = device.connected ? LabUi::Soft() : LabUi::Faint(0.7f);
		DeviceArt::DrawIcon(draw, ImVec2(a.x + 10.0f, a.y + (height - iconH) * 0.5f), iconH,
			DeviceArt::StyleFor(device), iconColor);

		const float textX = a.x + 18.0f + iconH * 1.6f;
		const float textW = b.x - 8.0f - textX;
		draw->AddText(ImVec2(textX, a.y + height * 0.14f),
			device.connected ? LabUi::Text() : LabUi::Faint(), FitText(device.name, textW).c_str());
		std::string sub = KindText(device);
		if (!device.connected)
			sub += "  -  " + L("unplugged");
		else if (device.pinned)
			sub += "  -  " + L("always this player");
		draw->AddText(ImVec2(textX, a.y + height * 0.54f), LabUi::Faint(), FitText(sub, textW).c_str());
		if (hovered && (textW < ImGui::CalcTextSize(device.name.c_str()).x || textW < ImGui::CalcTextSize(sub.c_str()).x)
			&& !ImGui::IsMouseDown(ImGuiMouseButton_Left))
			ImGui::SetTooltip("%s\n%s", device.name.c_str(), sub.c_str()); // shortened: the full text

		ImGui::Dummy(ImVec2(0, 2.0f));
		ImGui::PopID();
	}

	void DrawCard(Side side, const std::vector<DeviceView>& devices, float width, float height,
		bool* openConfigure, DeviceView* target)
	{
		ImGui::PushID(side);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * LabUi::Em());
		ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * LabUi::Em(), 8.0f * LabUi::Em()));
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Panel(LabUi::kCardAlpha)));
		ImGui::BeginChild("##card", ImVec2(width, height), ImGuiChildFlags_AlwaysUseWindowPadding);

		// Header: the player's name and a dot that lights while that player presses anything.
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool hasInput = (Manager::Get().PlayerWord(side, false) | Manager::Get().PlayerWord(side, true)) != 0;
		BigText(side == Side_P1 ? L("Player 1").c_str() : L("Player 2").c_str(), LabUi::Text(), 1.15f);
		const float dotR = ImGui::GetFontSize() * 0.32f;
		const ImVec2 dot(p.x + ImGui::GetContentRegionAvail().x - dotR - 2.0f, p.y + ImGui::GetFontSize() * 0.65f);
		draw->AddCircleFilled(dot, dotR, hasInput ? DeviceArt::PlayerColor(side) : LabUi::Line());
		if (ImGui::IsMouseHoveringRect(ImVec2(dot.x - dotR, dot.y - dotR), ImVec2(dot.x + dotR, dot.y + dotR)))
			ImGui::SetTooltip("%s", L("Lights while this player presses anything.").c_str());

		int shown = 0;
		for (const DeviceView& device : devices)
		{
			if (device.side != side || Hidden(device))
				continue;
			DrawTile(device, openConfigure, target);
			++shown;
		}
		if (shown == 0)
		{
			ImGui::Spacing();
			ImGui::TextDisabledWrapped("%s", L("Plug in a controller, or drag one here.").c_str());
		}
		ImGui::EndChild();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(3);

		if (ImGui::BeginDragDropTarget())
		{
			if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kPayload))
				Manager::Get().Assign(std::string(static_cast<const char*>(payload->Data)), side);
			ImGui::EndDragDropTarget();
		}
		ImGui::PopID();
	}

	// ------------------------------------------------------------------ configure window

	void DrawMappingFallback(const DeviceView& device)
	{
		Manager& manager = Manager::Get();
		Mapping mapping = manager.GetMapping(device.id);
		bool changed = false;
		if (g_captureFor >= 0)
		{
			int control = -1;
			if (manager.PollCapture(&control))
			{
				mapping[control] |= kGameButtons[g_captureFor].bit;
				changed = true;
				StopCapture();
			}
		}
		if (ImGui::BeginTable("##mapping", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
		{
			ImGui::TableSetupColumn(L("Game button").c_str(), ImGuiTableColumnFlags_WidthFixed, 130.0f);
			ImGui::TableSetupColumn(L("Bound to").c_str());
			ImGui::TableSetupColumn("##add", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			for (int b = 0; b < kGameButtonCount; ++b)
			{
				const GameButtonInfo& info = kGameButtons[b];
				ImGui::PushID(b);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				if (device.buttons & info.bit)
					ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Good()), "%s", info.name);
				else
					ImGui::TextUnformatted(info.name);
				ImGui::TableNextColumn();
				for (auto it = mapping.begin(); it != mapping.end(); ++it)
				{
					if (!(it->second & info.bit))
						continue;
					ImGui::PushID(it->first);
					const std::string name = Manager::ControlName(device, it->first) + "  x";
					if (ImGui::SmallButton(name.c_str()))
					{
						it->second &= ~info.bit;
						changed = true;
					}
					ImGui::PopID();
					ImGui::SameLine();
				}
				ImGui::NewLine();
				ImGui::TableNextColumn();
				if (g_captureFor == b)
				{
					if (ImGui::SmallButton(L("Cancel").c_str()))
						StopCapture();
				}
				else if (ImGui::SmallButton(L("+ Bind").c_str()))
				{
					g_captureFor = b;
					manager.BeginCapture(device.id);
				}
				ImGui::PopID();
			}
			ImGui::EndTable();
		}
		if (g_captureFor >= 0)
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), L("Press a button on %s for %s... (the game ignores input while listening)").c_str(),
				device.name.c_str(), kGameButtons[g_captureFor].name);
		if (changed)
		{
			for (auto it = mapping.begin(); it != mapping.end();)
				it = it->second ? std::next(it) : mapping.erase(it);
			manager.SetMapping(device.id, mapping);
		}

	}

	void DrawConfigureWindow(const std::vector<DeviceView>& devices)
	{
		// The page's look (2026-12-16 restyle): a header with the device, its name and kind, and
		// an x; the side as two player-coloured buttons; the live displays under faint captions;
		// Done at the bottom right.
		const float em = LabUi::Em();
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		OpaquePopup opaque;
		if (!ImGui::BeginPopupModal(kConfigurePopup, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
			return;

		Manager& manager = Manager::Get();
		auto it = std::find_if(devices.begin(), devices.end(), [](const DeviceView& d) { return d.id == g_configureId; });
		if (it == devices.end() || !it->connected)
		{
			// Unplugged mid-way: close this and say so.
			g_disconnectedName = it != devices.end() ? it->name : std::string();
			g_openDisconnected = true;
			StopCapture();
			g_renaming = false;
			ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
			return;
		}
		const DeviceView& device = *it;
		// Narrower on a small game window, so the window never runs off the screen.
		const float contentWidth = (std::max)(260.0f * em, (std::min)(620.0f * em,
			ImGui::GetIO().DisplaySize.x * 0.92f - ImGui::GetStyle().WindowPadding.x * 2.0f));
		bool close = false;

		// Header: the device's icon, its name (or the rename field) and kind, rename and close.
		{
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float iconH = 26.0f * em;
			const float rowH = 34.0f * em;
			const float side = 22.0f * em;
			const float right = p.x + contentWidth;
			draw->AddRectFilled(p, ImVec2(p.x + iconH * 1.6f + 12.0f * em, p.y + rowH), LabUi::Field(), 7.0f * em);
			DeviceArt::DrawIcon(draw, ImVec2(p.x + 6.0f * em, p.y + (rowH - iconH) * 0.5f), iconH, DeviceArt::StyleFor(device), LabUi::Text());
			const float tx = p.x + iconH * 1.6f + 22.0f * em;
			if (g_renaming)
			{
				ImGui::SetCursorScreenPos(ImVec2(tx, p.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
				const std::string saveText = L("Save");
				const float saveW = ImGui::ButtonWidth(saveText.c_str());
				ImGui::SetNextItemWidth(right - tx - side - saveW - 20.0f * em);
				ImGui::SetKeyboardFocusHere();
				const bool done = ImGui::InputText("##rename", g_renameBuffer, sizeof(g_renameBuffer), ImGuiInputTextFlags_EnterReturnsTrue);
				ImGui::SameLine(0.0f, 6.0f * em);
				if (done || LabUi::Button(saveText.c_str(), true))
				{
					manager.Rename(device.id, g_renameBuffer);
					g_renaming = false;
				}
			}
			else
			{
				const float lineH = ImGui::GetTextLineHeight();
				const float ty = p.y + (rowH - lineH * 2.0f - 2.0f * em) * 0.5f;
				LabUi::TextEllipsis(draw, ImVec2(tx, ty), right - side * 2.0f - 14.0f * em, device.name.c_str(), LabUi::Text());
				LabUi::TextEllipsis(draw, ImVec2(tx, ty + lineH + 2.0f * em), right - side * 2.0f - 14.0f * em, KindText(device).c_str(), LabUi::Faint());
				ImGui::SetCursorScreenPos(ImVec2(right - side * 2.0f - 6.0f * em, p.y + (rowH - side) * 0.5f));
				if (LabUi::IconButton("##rename_start", LabUi::Icon_Edit, side, LabUi::Soft(), L("Rename").c_str(), false))
				{
					strncpy_s(g_renameBuffer, device.name.c_str(), _TRUNCATE);
					g_renaming = true;
				}
			}
			ImGui::SetCursorScreenPos(ImVec2(right - side, p.y + (rowH - side) * 0.5f));
			if (LabUi::IconButton("##configure_close", LabUi::Icon_Close, side, LabUi::Soft(), L("Close").c_str(), false))
				close = true;
			ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + rowH));
			ImGui::Dummy(ImVec2(contentWidth, 4.0f * em));
		}

		// Which player it plays for.
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Plays for").c_str());
		ImGui::SameLine(0.0f, 10.0f * em);
		for (Side side : { Side_P1, Side_P2 })
		{
			const bool current = device.side == side;
			ImGui::PushStyleColor(ImGuiCol_Button, current ? DeviceArt::PlayerColor(side) : LabUi::Field());
			ImGui::PushStyleColor(ImGuiCol_ButtonHovered, DeviceArt::PlayerColor(side, 0.75f));
			ImGui::PushStyleColor(ImGuiCol_Text, current ? IM_COL32(15, 20, 20, 255) : LabUi::Text());
			if (ImGui::Button(side == Side_P1 ? L("Player 1").c_str() : L("Player 2").c_str(), ImVec2(110.0f * em, 0.0f)) && !current)
				manager.Assign(device.id, side);
			ImGui::PopStyleColor(3);
			if (side == Side_P1)
				ImGui::SameLine(0.0f, 4.0f * em);
		}

		Caption(L("What the game sees").c_str());
		DeviceArt::DrawGameInput(device.buttons, ImGui::GetFontSize() * 6.0f);

		Caption(KindText(device).c_str());
		const float artWidth = device.kind == DeviceKind::Keyboard ? contentWidth : contentWidth * 0.72f;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (contentWidth - artWidth) * 0.5f);
		DeviceArt::DrawDevice(device, manager.GetMapping(device.id), artWidth);

		ImGui::Dummy(ImVec2(0.0f, 2.0f * em));
		const bool custom = manager.HasCustomMapping(device.id);
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + contentWidth);
		if (custom)
		{
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s",
				L("This device uses the buttons set below instead of the game's Button Settings.").c_str());
			if (LabUi::IconTextButton("##mapping_reset", LabUi::Icon_Reset, L("Use the game's Button Settings again").c_str()))
				manager.ResetMapping(device.id);
		}
		else
		{
			LabUi::Hint(L("Set this device's buttons in the game's own Button Settings (Options, character select, or the pause menu). They are remembered for this device, on either player.").c_str());
		}
		ImGui::PopTextWrapPos();
		ImGui::SetNextItemWidth(contentWidth);
		if (ImGui::CollapsingHeader(L("Change this device's buttons in the mod instead").c_str()))
			DrawMappingFallback(device);

		ImGui::Dummy(ImVec2(0.0f, 4.0f * em));
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + contentWidth - ImGui::ButtonWidth(L("Done").c_str()));
		if (LabUi::Button(L("Done").c_str(), true))
			close = true;
		if (close)
		{
			StopCapture();
			g_renaming = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}

	void DrawQuickRenamePopup()
	{
		const char* const id = "##localinput_quick_rename";
		if (g_openQuickRename)
		{
			ImGui::OpenPopup(id);
			g_openQuickRename = false;
		}
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		OpaquePopup opaque;
		ImGui::SetNextWindowSize(ImVec2(360.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
		if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		{
			bool close = DialogHeader(LabUi::Icon_Edit, LabUi::Accent(), L("Rename").c_str(),
				L("Shown on the player cards.").c_str());
			ImGui::SetNextItemWidth(-1.0f);
			if (ImGui::IsWindowAppearing())
				ImGui::SetKeyboardFocusHere();
			const bool enter = ImGui::InputText("##quick_rename", g_renameBuffer, sizeof(g_renameBuffer), ImGuiInputTextFlags_EnterReturnsTrue);
			ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
			const int pressed = DialogButtons({ L("Cancel").c_str(), L("Save").c_str() });
			if (enter || pressed == 1)
			{
				Manager::Get().Rename(g_quickRenameId, g_renameBuffer);
				close = true;
			}
			if (pressed == 0 || (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive()))
				close = true;
			if (close)
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}

	void DrawDisconnectedPopup()
	{
		if (g_openDisconnected)
		{
			ImGui::OpenPopup(kDisconnectedPopup);
			g_openDisconnected = false;
		}
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		// Always, not Appearing: an auto-sized window has no size on its first frame, so a
		// centred pivot would land it off to one side (docs/ImGuiModalCentering.md).
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		OpaquePopup opaque;
		ImGui::SetNextWindowSize(ImVec2(380.0f * LabUi::Em(), 0.0f), ImGuiCond_Always);
		if (ImGui::BeginPopupModal(kDisconnectedPopup, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize))
		{
			bool close = DialogHeader(LabUi::Icon_Block, LabUi::Gold(), L("Controller disconnected").c_str(),
				g_disconnectedName.empty() ? nullptr : g_disconnectedName.c_str());
			if (!g_disconnectedName.empty())
				LabUi::Hint(FormatText(L("%s was unplugged. Plug it back in and it returns to the same player.").c_str(), g_disconnectedName.c_str()).c_str());
			ImGui::Dummy(ImVec2(0.0f, 4.0f * LabUi::Em()));
			if (DialogButtons({ L("OK").c_str() }) == 0 || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
				close = true;
			if (close)
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}
}

namespace
{
	// The devices kept out of the cards. Its header lights exactly while one of them is held -
	// hold and it stays lit, tap and it blinks once - so a device hidden by mistake can be
	// matched to what the player is doing.
	// The item just submitted takes a device dropped on it and hides it.
	void HideDropTarget(const std::vector<DeviceView>& devices)
	{
		if (!ImGui::BeginDragDropTarget())
			return;
		if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kPayload))
		{
			const std::string id(static_cast<const char*>(payload->Data));
			auto it = std::find_if(devices.begin(), devices.end(), [&](const DeviceView& d) { return d.id == id; });
			if (it != devices.end() && !Hidden(*it))
				Manager::Get().SetIgnored(id, true);
		}
		ImGui::EndDragDropTarget();
	}

	void DrawHiddenList(const std::vector<DeviceView>& devices)
	{
		std::vector<const DeviceView*> hidden;
		bool held = false;
		const ULONGLONG now = GetTickCount64();
		for (const DeviceView& d : devices)
		{
			if (!Hidden(d))
				continue;
			hidden.push_back(&d);
			if (d.connected && (d.controls.any() || now - d.lastInputMs < kGlowMs))
				held = true; // steady while used, short trailing glow like the tiles, never blinking
		}
		// Dragging a device from a player card: the list is where it can be dropped to hide it,
		// shown as a drop zone while it is empty.
		const ImGuiPayload* drag = ImGui::GetDragDropPayload();
		const bool dragging = drag && drag->IsDataType(kPayload);
		if (hidden.empty())
		{
			if (!dragging)
				return;
			ImGui::Spacing();
			const float height = ImGui::GetFontSize() * 2.0f;
			const ImVec2 a = ImGui::GetCursorScreenPos();
			const float width = ImGui::GetContentRegionAvail().x;
			ImGui::InvisibleButton("##hide_drop", ImVec2(width, height));
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(a, ImVec2(a.x + width, a.y + height), LabUi::Panel(LabUi::kCardAlpha), 7.0f * LabUi::Em());
			draw->AddRect(a, ImVec2(a.x + width, a.y + height), LabUi::Faint(), 7.0f * LabUi::Em(), 0, 1.5f);
			const std::string text = L("Drop here to hide it");
			const ImVec2 size = ImGui::CalcTextSize(text.c_str());
			draw->AddText(ImVec2(a.x + (width - size.x) * 0.5f, a.y + (height - size.y) * 0.5f), LabUi::Soft(), text.c_str());
			HideDropTarget(devices);
			return;
		}
		const bool flashing = held;

		// A slim bar: how many are hidden, and Show / Hide for the list. It lights in Player 1's
		// colour while a hidden device is pressed, and it is where a dragged device is dropped
		// to hide it.
		{
			const float em = LabUi::Em();
			char label[128];
			snprintf(label, sizeof(label), L("%d hidden devices").c_str(), static_cast<int>(hidden.size()));
			std::string text = label;
			if (dragging)
				text += "  -  " + L("Drop here to hide it");
			ImGui::PushStyleColor(ImGuiCol_ChildBg, flashing ? ImGui::ColorConvertU32ToFloat4(DeviceArt::PlayerColor(Side_P1, 0.45f))
				: ImGui::ColorConvertU32ToFloat4(LabUi::Panel(LabUi::kCardAlpha)));
			ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
			ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * em, 5.0f * em));
			ImGui::BeginChild("##hidden_bar", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
				ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", text.c_str());
			const std::string toggle = g_hiddenOpen ? L("Hide list") : L("Show list");
			LabUi::SameLineRight(ImGui::ButtonWidth(toggle.c_str()));
			if (LabUi::Button(toggle.c_str()))
				g_hiddenOpen = !g_hiddenOpen;
			LabUi::ItemTip(L("Devices you hid, never used, or that are unplugged. Drag one onto a player to use it there; drop a device on this bar to hide it.").c_str());
			ImGui::EndChild();
			ImGui::PopStyleVar(3);
			ImGui::PopStyleColor();
		}
		HideDropTarget(devices);
		if (held && !g_hiddenOpen && ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("A hidden device is being pressed. Open the list to see which one.").c_str());
		if (!g_hiddenOpen)
			return;

		ImGui::BeginGroup();
		for (const DeviceView* d : hidden)
		{
			ImGui::PushID(d->id.c_str());
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float height = ImGui::GetFontSize() * 2.0f;
			const ImVec2 a = ImGui::GetCursorScreenPos();
			const float width = ImGui::GetContentRegionAvail().x;
			const bool active = d->connected && (d->controls.any() || now - d->lastInputMs < kGlowMs);
			draw->AddRectFilled(a, ImVec2(a.x + width, a.y + height),
				active ? DeviceArt::PlayerColor(Side_P1, 0.45f) : LabUi::Row(LabUi::kCardAlpha), 5.0f * LabUi::Em());
			const float iconH = height * 0.62f;
			DeviceArt::DrawIcon(draw, ImVec2(a.x + 8.0f, a.y + (height - iconH) * 0.5f), iconH,
				DeviceArt::StyleFor(*d), d->connected ? LabUi::Soft() : LabUi::Faint(0.7f));
			const float textX = a.x + 16.0f + iconH * 1.6f;
			// Unplugged devices that were never hidden have nothing to show; they reappear on
			// their own when plugged back in.
			const bool canShow = d->ignored || (d->idle && d->connected);
			const std::string show = L("Show");
			const float buttonW = ImGui::CalcTextSize(show.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
			// Name, then why it is here; both shortened to stay clear of the Show button.
			const float textRight = a.x + width - (canShow ? buttonW + 16.0f : 8.0f);
			const std::string name = FitText(d->name, textRight - textX);
			draw->AddText(ImVec2(textX, a.y + height * 0.18f), d->connected ? LabUi::Text() : LabUi::Faint(), name.c_str());
			const float reasonX = textX + ImGui::CalcTextSize(name.c_str()).x + 10.0f;
			const std::string reason = FitText(HiddenReason(*d), textRight - reasonX);
			if (!reason.empty())
				draw->AddText(ImVec2(reasonX, a.y + height * 0.18f), LabUi::Faint(), reason.c_str());

			if (canShow)
			{
				// The row itself drags onto a player: that shows it and puts it on that side.
				ImGui::SetCursorScreenPos(a);
				ImGui::InvisibleButton("##hidden_row", ImVec2((std::max)(1.0f, width - buttonW - 16.0f), height));
				if (ImGui::IsItemHovered() && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
				{
					// The row may show the name shortened: the tooltip has all of it.
					ImGui::SetTooltip("%s - %s\n%s", d->name.c_str(), HiddenReason(*d).c_str(),
						L("Drag onto Player 1 or Player 2 to use it there.").c_str());
				}
				DrawDragPayload(*d);
				ImGui::SetCursorScreenPos(ImVec2(a.x + width - buttonW - 8.0f, a.y + (height - ImGui::GetFrameHeight()) * 0.5f));
				if (ImGui::Button(show.c_str()))
					Manager::Get().SetIgnored(d->id, false);
			}
			ImGui::SetCursorScreenPos(ImVec2(a.x, a.y + height + 3.0f));
			ImGui::Dummy(ImVec2(0, 0));
			ImGui::PopID();
		}
		ImGui::EndGroup();
		HideDropTarget(devices);
	}

	void DrawFooter()
	{
		Manager& manager = Manager::Get();
		const float em = LabUi::Em();
		if (manager.SteamInputLikely())
		{
			LabUi::BeginBanner("##steam_input", LabUi::Gold(0.13f));
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
			ImGui::TextWrapped("%s", Messages.Steam_input_active_notice());
			ImGui::PopStyleColor();
			LabUi::ItemTip(Messages.Steam_input_limitations());
			LabUi::EndBanner();
		}

		// One card: the automatic detection switch, and the three things you do by hand.
		LabUi::BeginCard("##controller_tools");
		bool autoDetect = Settings::settingsIni.autoUpdateControllers;
		const std::string refreshLabel = L("Refresh");
		const std::string resetLabel = L("Reset sides");
		const std::string reportLabel = L("Report");
		const float bw = [&](const std::string& s, bool icon) {
			return (icon ? 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(s.c_str()).x + 10.0f * em : ImGui::ButtonWidth(s.c_str()));
		}(refreshLabel, true);
		const float buttonsW = bw + ImGui::ButtonWidth(resetLabel.c_str())
			+ 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(reportLabel.c_str()).x + 10.0f * em + 12.0f * em;
		const ImVec2 rowStart = ImGui::GetCursorScreenPos();
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - 15.0f * em) * 0.5f);
		if (LabUi::Switch("##auto_detect", &autoDetect, 28.0f / 34.0f))
		{
			Settings::settingsIni.autoUpdateControllers = autoDetect;
			Settings::changeSetting("AutomaticallyUpdateControllers", autoDetect ? "1" : "0");
			manager.SetAutoDetect(autoDetect);
		}
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, rowStart.y));
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Detect controllers automatically").c_str());
		LabUi::ItemTip(L("Notices controllers being plugged in and out while the game runs. Turn off only if your PC stutters when devices change; then use Refresh after plugging something in.").c_str());

		LabUi::SameLineRight(buttonsW);
		if (LabUi::IconTextButton("##refresh_controllers", LabUi::Icon_Refresh, refreshLabel.c_str()))
			manager.Refresh();
		LabUi::ItemTip(L("Look for controllers again now (for when automatic detection is off).").c_str());
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::Button(resetLabel.c_str()))
			manager.ResetAssignments();
		LabUi::ItemTip(L("Forgets every device you moved by hand: keyboards go back to Player 1, the first controller to Player 1, the second to Player 2.").c_str());

		// For testers: one click writes the whole input state and recent presses to DEBUG.txt,
		// so a report can point at the exact moment something went wrong.
		static int s_lastReport = -1;
		static double s_reportShownAt = -100.0;
		ImGui::SameLine(0.0f, 6.0f * em);
		if (LabUi::IconTextButton("##controller_report", LabUi::Icon_Bug, reportLabel.c_str()))
		{
			s_lastReport = manager.LogReport("the player pressed Report on the Controllers page");
			s_reportShownAt = ImGui::GetTime();
		}
		LabUi::ItemTip(L("Found a controller problem? Press this right when it happens: everything about your controllers and your last button presses goes into DEBUG.txt in the BBCF_IM folder for the bug report.").c_str());
		if (ImGui::GetTime() - s_reportShownAt < 6.0)
		{
			char done[128];
			snprintf(done, sizeof(done), L("Written to DEBUG.txt as report #%d").c_str(), s_lastReport);
			const std::string status = s_lastReport > 0 ? std::string(done)
				: L("Debug logs are off. Turn on Generate debug logs in Settings first.");
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(s_lastReport > 0 ? LabUi::Good() : LabUi::Gold()));
			ImGui::TextWrapped("%s", status.c_str());
			ImGui::PopStyleColor();
		}

		if (Settings::settingsIni.enableInDevelopmentFeatures)
		{
			if (LabUi::Button(Messages.Open_Joy_cpl()))
				ControllerOverrideManager::GetInstance().OpenControllerControlPanel();
			char steam[128];
			snprintf(steam, sizeof(steam), Messages.STEAM_INPUT_s(), manager.SteamInputLikely() ? Messages.ON() : Messages.OFF());
			ImGui::SameLine();
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", steam);
		}
		LabUi::EndCard();
	}
}

void LocalInputPanel::Draw()
{
	Manager& manager = Manager::Get();
	manager.Tick(false);
	if (!manager.IsActive())
	{
		ImGui::HorizontalSpacing();
		ImGui::TextDisabled("%s", L("The new controller system is off (NewControllerSystem in Settings), or controller hooks are disabled on this platform.").c_str());
		return;
	}

	const std::vector<DeviceView> devices = manager.Devices();
#ifdef BBCF_DEV_TOOLS
	static bool s_registered = false;
	if (!s_registered && TestLink::Active())
	{
		s_registered = true;
		TestLink::RegisterCommand("ctl.ui", [](const std::string& what) { g_devOpen = what; });
	}
#endif

	LabUi::Hint(L("Drag a device to the other player to switch sides. Click one to test it.").c_str());
	LabUi::ItemTip(L("Controllers can be plugged in at any time: the first one joins Player 1, the second Player 2.").c_str());

	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const float avail = ImGui::GetContentRegionAvail().x;
	// Side by side while each card can still show a device name; one above the other below that.
	const bool stacked = (avail - spacing) * 0.5f < ImGui::GetFontSize() * 14.0f;
	const float cardWidth = stacked ? avail : (avail - spacing) * 0.5f;
	int rows[2] = {};
	for (const DeviceView& d : devices)
		if (!Hidden(d))
			rows[d.side]++;
	// A tile is its button and a 2px spacer, each followed by the item spacing. Stacked, each
	// card fits its own devices; side by side, both match the taller one.
	const float tile = ImGui::GetFontSize() * 2.6f + ImGui::GetStyle().ItemSpacing.y * 2.0f + 2.0f;
	const auto cardHeight = [&](int count) {
		return ImGui::GetFontSize() * 3.2f + tile * (std::max)(stacked ? 1 : 2, count) + 12.0f;
	};
	const int both = (std::max)(rows[0], rows[1]);

	bool openConfigure = false;
	DeviceView target;
	DrawCard(Side_P1, devices, cardWidth, cardHeight(stacked ? rows[0] : both), &openConfigure, &target);
	if (!stacked)
		ImGui::SameLine();
	DrawCard(Side_P2, devices, cardWidth, cardHeight(stacked ? rows[1] : both), &openConfigure, &target);
	if (!g_devOpen.empty())
	{
		auto first = std::find_if(devices.begin(), devices.end(), [](const DeviceView& d) { return !Hidden(d); });
		if (first != devices.end())
		{
			if (g_devOpen == "configure") { openConfigure = true; target = *first; }
			else if (g_devOpen == "rename")
			{
				g_quickRenameId = first->id;
				strncpy_s(g_renameBuffer, first->name.c_str(), _TRUNCATE);
				g_openQuickRename = true;
			}
			else if (g_devOpen == "disconnected") { g_disconnectedName = first->name; g_openDisconnected = true; }
		}
		g_devOpen.clear();
	}
	if (openConfigure)
	{
		g_configureId = target.id;
		g_renaming = false;
		StopCapture();
		ImGui::OpenPopup(kConfigurePopup);
	}
	DrawConfigureWindow(devices);
	DrawQuickRenamePopup();
	DrawDisconnectedPopup();

	DrawHiddenList(devices);
	DrawFooter();
}
