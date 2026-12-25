#include "MaintenanceDialogs.h"

#include "Core/FirewallMirror.h"
#include "Core/Localization.h"
#include "Core/ModUninstall.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <thread>

namespace
{
	// Firewall rules naming BBCF_IM_4GB.exe, the copy 4 GB mode ran from before 9.0. Only those
	// make the uninstaller ask for admin rights. Counted off the game thread when the Uninstall
	// popup opens (enumerating every rule can take a moment): -2 not counted yet, -1 the query
	// failed, otherwise the count.
	std::atomic<int> g_oldCopyFirewallRules{ -2 };
	std::atomic<bool> g_firewallCountStarted{ false };

	void StartFirewallCount()
	{
		if (g_firewallCountStarted.exchange(true))
			return;
		const std::wstring copyPath = GamePathW(L"BBCF_IM_4GB.exe");
		std::thread([copyPath]()
		{
			const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			const int found = FirewallMirror::RemoveFor(copyPath, false, nullptr);
			if (SUCCEEDED(init))
				CoUninitialize();
			g_oldCopyFirewallRules = found;
		}).detach();
	}

	// What is checked when the popup first opens. Old save snapshots (a restore option on the
	// Online page) and caches (cost a slower next launch) have to be picked on purpose.
	bool DefaultSelected(ModCleanup::Category category)
	{
		return category != ModCleanup::Cat_OldSaveSnapshots && category != ModCleanup::Cat_Caches;
	}

	// The two dialogs are read on top of the Settings window: solid, whatever the overlay's
	// see-through setting is.
	struct SolidPopup
	{
		SolidPopup()
		{
			ImVec4 c = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			c.w = 1.0f;
			ImGui::PushStyleColor(ImGuiCol_PopupBg, c);
			ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
		}
		~SolidPopup() { ImGui::PopStyleVar(); ImGui::PopStyleColor(); }
	};

	bool BeginDialog(const char* id)
	{
		const float em = LabUi::Em();
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * em, 16.0f * em));
		const bool open = ImGui::BeginPopupModal(id, nullptr,
			ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
		ImGui::PopStyleVar();
		return open;
	}

	// The head of a dialog: an icon in a tinted circle, the title a size up, a faint line under it.
	void DialogHeader(LabUi::Icon icon, ImU32 tint, const char* title, const char* subtitle)
	{
		const float em = LabUi::Em();
		const float side = 34.0f * em;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec4 t = ImGui::ColorConvertU32ToFloat4(tint);
		draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f,
			ImGui::ColorConvertFloat4ToU32(ImVec4(t.x, t.y, t.z, 0.18f)), 32);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), 17.0f * em, tint);
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::BeginGroup();
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
		ImGui::TextUnformatted(title);
		ImGui::PopFont();
		if (subtitle && *subtitle)
			ImGui::TextDisabled("%s", subtitle);
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(ImVec2(p.x, (std::max)(p.y + side, ImGui::GetItemRectMax().y)));
		ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
	}

	// A button filled with the "bad" colour, for the answers that delete something.
	bool DangerButton(const char* label, bool disabled = false)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.80f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(LabUi::Bad(0.95f)));
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(LabUi::Bad()));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
		const bool pressed = LabUi::Button(label, false, disabled);
		ImGui::PopStyleColor(4);
		return pressed;
	}

	// A checkbox box in the pages' look that can also show "some of them" (a dash).
	// state: 0 off, 1 on, 2 mixed.
	void DrawCheckBox(ImDrawList* draw, const ImVec2& a, int state, bool hovered, bool disabled)
	{
		const float em = LabUi::Em();
		const float box = 14.0f * em;
		const ImVec2 b(a.x + box, a.y + box);
		const float alpha = disabled ? 0.4f : 1.0f;
		if (state == 0)
		{
			draw->AddRectFilled(a, b, hovered ? LabUi::FieldHover(alpha) : LabUi::Field(alpha), 3.0f * em);
			draw->AddRect(a, b, LabUi::Faint(0.7f * alpha), 3.0f * em, 0, 1.0f);
			return;
		}
		draw->AddRectFilled(a, b, LabUi::Accent(hovered ? 0.85f : alpha), 3.0f * em);
		const ImU32 white = IM_COL32(255, 255, 255, (int)(255 * alpha));
		if (state == 2)
		{
			draw->AddLine(ImVec2(a.x + box * 0.25f, a.y + box * 0.5f), ImVec2(a.x + box * 0.75f, a.y + box * 0.5f), white, 2.0f * em);
			return;
		}
		const ImVec2 tick[3] = { ImVec2(a.x + box * 0.24f, a.y + box * 0.52f), ImVec2(a.x + box * 0.43f, a.y + box * 0.72f), ImVec2(a.x + box * 0.78f, a.y + box * 0.30f) };
		draw->AddPolyline(tick, 3, white, ImDrawFlags_None, 2.0f * em);
	}

	// One row of the cleanup list: the box, the name, and on the right how much it holds. The
	// whole row is the click target; the explanation shows when the mouse rests on it.
	bool CheckRow(const char* id, int state, const char* name, const std::string& right, const char* tooltip, bool disabled, bool strong = false)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		const float h = 26.0f * em;
		ImGui::BeginDisabled(disabled);
		const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
		ImGui::EndDisabled();
		const bool hovered = ImGui::IsItemHovered() && !disabled;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (hovered)
			draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), LabUi::RowHover(), 5.0f * em);
		const float box = 14.0f * em;
		DrawCheckBox(draw, ImVec2(p.x + 8.0f * em, p.y + (h - box) * 0.5f), state, hovered, disabled);
		const float line = ImGui::GetTextLineHeight();
		const float ty = p.y + (h - line) * 0.5f;
		draw->AddText(ImVec2(p.x + 8.0f * em + box + 9.0f * em, ty), disabled ? LabUi::Faint() : (strong ? LabUi::Text() : LabUi::Soft()), name);
		const float rw = ImGui::CalcTextSize(right.c_str()).x;
		draw->AddText(ImVec2(p.x + w - rw - 10.0f * em, ty), disabled ? LabUi::Faint(0.7f) : LabUi::Faint(), right.c_str());
		if (tooltip && *tooltip)
			LabUi::ItemTip(tooltip);
		return pressed && !disabled;
	}

	// One point of a list: a small dot in a colour, then the text wrapped beside it.
	void Point(const std::string& text, ImU32 dot)
	{
		const float em = LabUi::Em();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float line = ImGui::GetTextLineHeight();
		ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 5.0f * em, p.y + line * 0.5f), 2.5f * em, dot, 12);
		ImGui::SetCursorScreenPos(ImVec2(p.x + 16.0f * em, p.y));
		ImGui::TextWrapped("%s", text.c_str());
	}

	void ColouredWrapped(ImU32 colour, const std::string& text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(colour));
		ImGui::TextWrapped("%s", text.c_str());
		ImGui::PopStyleColor();
	}

	std::string FileCount(int files)
	{
		return std::to_string(files) + " " + L(files == 1 ? "file" : "files");
	}
}

void MaintenanceDialogs::DrawButtons()
{
	if (LabUi::IconTextButton("##clear_cache", LabUi::Icon_Trash, L("Clear cache...").c_str()))
	{
		m_openCleanup = true;
		m_confirmClear = false;
		m_showClearResult = false;
		ModCleanup::StartScan();
	}
	LabUi::ItemTip(L("Free up space: delete old logs, crash reports, update backups and other leftovers from the game folder.").c_str());
	ImGui::SameLine(0.0f, 6.0f * LabUi::Em());
	if (LabUi::IconTextButton("##uninstall", LabUi::Icon_Trash, L("Uninstall...").c_str()))
	{
		m_openUninstall = true;
		m_uninstallError.clear();
	}
	LabUi::ItemTip(L("Remove the mod from this game folder.").c_str());
}

void MaintenanceDialogs::DrawModals()
{
	if (m_openCleanup)
	{
		ImGui::OpenPopup("###clear_cache_modal");
		m_openCleanup = false;
	}
	if (m_openUninstall)
	{
		StartFirewallCount();
		ImGui::OpenPopup("###uninstall_modal");
		m_openUninstall = false;
	}
	DrawCleanupModal();
	DrawUninstallModal();
}

void MaintenanceDialogs::DrawCleanupModal()
{
	LabUi::Scope look;
	SolidPopup solid;
	if (!BeginDialog("###clear_cache_modal"))
		return;

	const float em = LabUi::Em();
	const float width = 500.0f * em;
	const bool busy = ModCleanup::IsBusy();
	const ModCleanup::ScanSummary scan = ModCleanup::GetScan();

	DialogHeader(LabUi::Icon_Trash, LabUi::Accent(), L("Clear cache").c_str(), L("Free up space in the game folder").c_str());
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	ImGui::TextUnformatted(L("Deletes leftovers the mod and the game pile up in the game folder. Your settings, palettes, music, recordings, saves and replays are never touched. Deleted files do not go to the Recycle Bin.").c_str());
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(width, 4.0f * em));

	if (!scan.valid)
	{
		LabUi::BeginCard("##cleanup_scanning", width, 0.0f, 12.0f * em, true);
		ImGui::TextDisabled("%s", L("Looking through the game folder...").c_str());
		LabUi::EndCard();
	}
	else
	{
		if (!m_selectionInitialised)
		{
			for (int i = 0; i < ModCleanup::Cat_Count; i++)
				m_selected[i] = DefaultSelected((ModCleanup::Category)i);
			m_selectionInitialised = true;
		}

		int available = 0, checked = 0;
		uint64_t selectedBytes = 0, totalBytes = 0;
		for (int i = 0; i < ModCleanup::Cat_Count; i++)
		{
			if (scan.totals[i].files == 0)
				continue;
			available++;
			totalBytes += scan.totals[i].bytes;
			if (m_selected[i])
			{
				checked++;
				selectedBytes += scan.totals[i].bytes;
			}
		}

		LabUi::BeginCard("##cleanup_list", width, 0.0f, 6.0f * em, true);
		{
			ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
			const int allState = checked == 0 ? 0 : (checked == available ? 1 : 2);
			if (CheckRow("##all", allState, L("Select all").c_str(), ModCleanup::FormatBytes(totalBytes), nullptr, busy || available == 0, true))
			{
				const bool all = allState != 1;
				for (int i = 0; i < ModCleanup::Cat_Count; i++)
					if (scan.totals[i].files > 0)
						m_selected[i] = all;
				m_confirmClear = false;
			}
			{
				ImGui::Dummy(ImVec2(1.0f, 3.0f * em));
				const ImVec2 a = ImGui::GetCursorScreenPos();
				ImGui::GetWindowDrawList()->AddLine(ImVec2(a.x + 6.0f * em, a.y), ImVec2(a.x + ImGui::GetContentRegionAvail().x - 6.0f * em, a.y), LabUi::Line(), 1.0f);
				ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
			}
			for (int i = 0; i < ModCleanup::Cat_Count; i++)
			{
				const ModCleanup::Category category = (ModCleanup::Category)i;
				const ModCleanup::CategoryTotals& totals = scan.totals[i];
				const bool empty = totals.files == 0;
				ImGui::PushID(i);
				const std::string size = empty ? L("nothing to clear") : ModCleanup::FormatBytes(totals.bytes) + "  -  " + FileCount(totals.files);
				if (CheckRow("##cat", (m_selected[i] && !empty) ? 1 : 0, L(ModCleanup::CategoryLabel(category)).c_str(), size,
						L(ModCleanup::CategoryDescription(category)).c_str(), busy || empty))
				{
					m_selected[i] = !m_selected[i];
					m_confirmClear = false;
				}
				ImGui::PopID();
			}
			ImGui::PopStyleVar();
		}
		LabUi::EndCard();

		if (m_showClearResult && !busy)
		{
			const ModCleanup::ClearSummary result = ModCleanup::GetLastClear();
			if (result.valid)
			{
				ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
				ImGui::Spacing();
				ColouredWrapped(LabUi::Good(), L("Done: deleted") + " " + FileCount(result.deletedFiles) + ", " +
					ModCleanup::FormatBytes(result.freedBytes) + " " + L("freed."));
				if (result.skippedInUse > 0)
					ColouredWrapped(LabUi::Faint(), std::to_string(result.skippedInUse) + " " +
						L("in use by the game right now were left; they can be cleared after a restart."));
				if (result.failed > 0)
					ColouredWrapped(LabUi::Bad(), std::to_string(result.failed) + " " +
						L("could not be deleted; see BBCF_IM\\DEBUG.txt."));
				ImGui::PopTextWrapPos();
			}
		}

		ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
		if (busy)
		{
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", L("Working...").c_str());
		}
		else if (m_confirmClear)
		{
			// The last word, in a strip of its own: how much goes, for good.
			LabUi::BeginBanner("##cleanup_confirm", LabUi::Bad(0.18f));
			ImGui::AlignTextToFramePadding();
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Bad()), "%s",
				(L("Permanently delete") + " " + ModCleanup::FormatBytes(selectedBytes) + "?").c_str());
			const std::string yes = L("Yes, delete"), no = L("No");
			const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
			LabUi::SameLineRight(ImGui::CalcTextSize(yes.c_str()).x + ImGui::CalcTextSize(no.c_str()).x + pad * 2.0f + 6.0f * em);
			if (DangerButton(yes.c_str()))
			{
				ModCleanup::StartClear(m_selected);
				m_confirmClear = false;
				m_showClearResult = true;
			}
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::Button(no.c_str()))
				m_confirmClear = false;
			LabUi::EndBanner();
		}
		else
		{
			const std::string label = L("Delete selected") + " (" + ModCleanup::FormatBytes(selectedBytes) + ")";
			if (DangerButton(label.c_str(), checked == 0))
			{
				m_confirmClear = true;
				m_showClearResult = false;
			}
		}
	}

	// Close, bottom right (on the line of the delete button when there is one).
	const std::string close = L("Close");
	const float closeW = ImGui::CalcTextSize(close.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
	if (!scan.valid || m_confirmClear || busy)
		ImGui::Dummy(ImVec2(1.0f, 2.0f * em));
	if (scan.valid && !m_confirmClear && !busy)
		LabUi::SameLineRight(closeW);
	else
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + width - closeW);
	if (LabUi::Button(close.c_str(), false, busy))
	{
		m_confirmClear = false;
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}

void MaintenanceDialogs::DrawUninstallModal()
{
	LabUi::Scope look;
	SolidPopup solid;
	if (!BeginDialog("###uninstall_modal"))
		return;

	const float em = LabUi::Em();
	const float width = 470.0f * em;
	DialogHeader(LabUi::Icon_Trash, LabUi::Bad(), L("Uninstall BBCF Improvement Mod").c_str(), L("Restarts the game without the mod").c_str());

	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	ImGui::TextUnformatted(L("Removes the mod from this game folder and restarts the game without it. The game itself, your save data and your replays are not touched.").c_str());
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(width, 4.0f * em));

	LabUi::BeginCard("##uninstall_keep", width, 0.0f, 8.0f * em, true);
	LabUi::OptionCheck("##keep_user_data", &m_keepUserData, L("Keep my settings, palettes, music and recordings").c_str(), nullptr,
		L("They stay in the game folder (settings.ini, palettes.ini and the BBCF_IM folder), so installing the mod again later picks them up. Untick to remove everything the mod ever made, including custom songs it converted into data\\Sound\\BGM.").c_str());
	LabUi::EndCard();

	LabUi::BeginCard("##uninstall_what", width, 0.0f, 12.0f * em, true);
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::TextUnformatted(L("What gets removed:").c_str());
		ImGui::PopStyleColor();
		ImGui::Dummy(ImVec2(1.0f, 1.0f * em));
		const ImU32 dot = LabUi::Bad(0.8f);
		Point(L("The mod itself (dinput8.dll), its updater, readme and old version backups."), dot);
		Point(L("4 GB mode: BBCF.exe goes back to exactly the file Steam installed."), dot);
		Point(L("Logs, crash reports and caches."), dot);
		if (!m_keepUserData)
			Point(L("Your settings, palettes, music, recordings, rank history and every other file in BBCF_IM."), LabUi::Bad());
	}
	LabUi::EndCard();

	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	// Versions before 9.0 ran 4 GB mode from a copy of the game and may have given it firewall
	// rules; the start that removed the copy cannot remove them (they need admin rights). Only
	// said when such rules exist; if they could not be counted, as before, for 4 GB mode users.
	const int oldCopyRules = g_oldCopyFirewallRules.load();
	if (oldCopyRules > 0 || (oldCopyRules == -1 && Settings::settingsIni.largeAddressSpace == 1))
	{
		ImGui::Spacing();
		ColouredWrapped(LabUi::Faint(), L("Windows may ask for administrator permission once, to remove the firewall rules 4 GB mode added."));
	}
	if (!m_uninstallError.empty())
	{
		ImGui::Spacing();
		ColouredWrapped(LabUi::Bad(), m_uninstallError);
	}
	ImGui::PopTextWrapPos();

	ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
	if (DangerButton(L("Uninstall and restart the game").c_str()))
	{
		m_uninstallError.clear();
		std::string error;
		if (!ModUninstall::UninstallAndExit(m_keepUserData, &error))
			m_uninstallError = error;
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(L("Cancel").c_str()))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}
