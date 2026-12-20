#include "UpdateNotifierWindow.h"

#include "Overlay/WindowManager.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/UpdateProgressWidget.h"
#include "Overlay/WindowContainer/WindowContainer.h"

#include "Core/info.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/MarkdownRenderer.h"
#include "Web/update_check.h"
#include "Updater/UpdateCoordinator.h"

#include <algorithm>
#include <cfloat>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <shellapi.h>
#include <sstream>
#include <string>
#include <vector>

namespace
{

	std::string FormatGitHubDate(const std::string& value)
	{
		int year = 0;
		int month = 0;
		int day = 0;
		int hour = 0;
		int minute = 0;
		if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d", &year, &month, &day, &hour, &minute) != 5)
			return value;

		static const char* months[] = {
			"Jan", "Feb", "Mar", "Apr", "May", "Jun",
			"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
		};
		if (month < 1 || month > 12)
			return value;

		char buffer[64] = {};
		std::snprintf(buffer, sizeof(buffer), "%s %d, %d at %02d:%02d UTC", months[month - 1], day, year, hour, minute);
		return buffer;
	}

	void OpenUrl(const std::string& url)
	{
		if (url.empty())
			return;
		const std::wstring wide(url.begin(), url.end());
		ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// A small rounded tag in a colour ("Development channel").
	void Badge(const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const ImVec2 ts = ImGui::CalcTextSize(text);
		const ImVec2 b(at.x + ts.x + 12.0f * em, at.y + ts.y + 4.0f * em);
		const ImVec4 c = ImGui::ColorConvertU32ToFloat4(colour);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(at, b, ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, 0.16f)), 9.0f * em);
		draw->AddRect(at, b, colour, 9.0f * em, 0, 1.2f);
		draw->AddText(ImVec2(at.x + 6.0f * em, at.y + 2.0f * em), colour, text);
		ImGui::Dummy(ImVec2(b.x - at.x, b.y - at.y));
	}

	// The install button: green with a download arrow, like the "Update IM to vX" button in the
	// menu's footer that opens this window.
	bool UpdateButton(const char* id, const char* label, bool disabled)
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		const float iconW = 14.0f * em;
		const ImVec2 textSize = ImGui::CalcTextSize(label);
		const ImVec2 size(10.0f * em + iconW + 6.0f * em + textSize.x + 12.0f * em, h);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::BeginDisabled(disabled);
		const bool pressed = ImGui::InvisibleButton(id, size);
		ImGui::EndDisabled();
		const bool hovered = ImGui::IsItemHovered() && !disabled;
		const bool held = ImGui::IsItemActive();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
			disabled ? LabUi::Good(0.35f) : LabUi::Good(held ? 0.7f : hovered ? 1.0f : 0.85f), 5.0f * em);
		const ImU32 fg = IM_COL32(255, 255, 255, disabled ? 140 : 255);
		LabUi::DrawIcon(draw, LabUi::Icon_Download, ImVec2(pos.x + 10.0f * em + iconW * 0.5f, pos.y + h * 0.5f), iconW, fg);
		draw->AddText(ImVec2(pos.x + 10.0f * em + iconW + 6.0f * em, pos.y + (h - textSize.y) * 0.5f), fg, label);
		return pressed && !disabled;
	}

	// One release's notes, the way the releases window shows the picked one: the title (a link
	// to its GitHub page), the tag and date in faint, then the notes.
	void DrawReleaseNotes(const Updater::GitHubRelease& release)
	{
		const float em = LabUi::Em();
		const std::string title = release.name.empty() ? release.tagName : release.name;

		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.3f);
		const ImVec2 textSize = ImGui::CalcTextSizeBold(title.c_str());
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::InvisibleButton(("##ReleaseLink" + release.tagName).c_str(),
			ImVec2((std::max)(1.0f, (std::min)(textSize.x, ImGui::GetContentRegionAvail().x)), textSize.y));
		const bool hovered = ImGui::IsItemHovered();
		const bool clicked = ImGui::IsItemClicked();
		ImGui::AddTextBold(ImGui::GetWindowDrawList(), pos, hovered ? LabUi::Accent() : LabUi::Text(), title.c_str());
		if (hovered)
		{
			ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x, pos.y + textSize.y), ImVec2(pos.x + textSize.x, pos.y + textSize.y), LabUi::Accent());
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		}
		ImGui::PopFont();
		LabUi::ItemTip(L("Open this release on GitHub").c_str());
		if (clicked)
			OpenUrl(release.htmlUrl);

		std::string meta = release.tagName;
		if (!release.publishedAt.empty())
			meta += "   " + FormatGitHubDate(release.publishedAt);
		ImGui::TextDisabled("%s", meta.c_str());

		if (!release.body.empty())
		{
			ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
			ImGuiMarkdown::Render(release.body);
		}
	}

	// Both the opening size and the floor below which the window cannot be resized.
	const ImVec2 kWindowSize(760, 600);
}

void UpdateNotifierWindow::Update()
{
	if (!m_windowOpen)
		return;

	// Last in the exclusive order. An out-of-date install is exactly the install whose
	// settings.ini also predates the consent settings, so this prompt and a first-launch
	// prompt come up together - and before this check the two evicted each other from
	// ImGui's popup slot on every frame.
	if (WindowManager::GetInstance().GetWindowContainer()->ShouldDeferExclusivePopup(WindowType_UpdateNotifier))
		return;

	BeforeDraw();
	const char* popupTitle = L("Update available").c_str();
	ImGui::OpenPopup(popupTitle);
	if (ImGui::BeginPopupModal(popupTitle, nullptr, m_windowFlags))
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		Draw();
		Seasonal::WindowFront();
		ImGui::EndPopup();
	}
}

void UpdateNotifierWindow::BeforeDraw()
{
	const ImGuiIO& io = ImGui::GetIO();
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(kWindowSize, ImGuiCond_FirstUseEver);

	// FirstUseEver alone was not enough: the size is remembered in imgui.ini, so anyone who
	// once shrank this window - or inherited a small size from an older build - reopens it
	// too small to read the release notes, with no hint that it is meant to be bigger. A
	// floor makes that unreachable. Clamped to the display so it stays usable when the game
	// renders at a low resolution.
	const ImVec2 minSize(
		(std::min)(kWindowSize.x, io.DisplaySize.x * 0.9f),
		(std::min)(kWindowSize.y, io.DisplaySize.y * 0.9f));
	ImGui::SetNextWindowSizeConstraints(minSize, ImVec2(FLT_MAX, FLT_MAX));
	// Solid: this is read like a page.
	ImGui::SetNextWindowBgAlpha(0.98f);
}

void UpdateNotifierWindow::Draw()
{
	LabUi::Scope look;
	const float em = LabUi::Em();
	Updater::UpdateUiSnapshot update = Updater::UpdateCoordinator::GetInstance().GetSnapshot();
	const char* tag = update.tag.empty() ? GetNewVersionNum().c_str() : update.tag.c_str();
	const bool busy = UpdateProgressWidget::IsBusy(update);
	if (ImGui::IsWindowAppearing() || m_lastReleaseNotesTag != tag)
	{
		m_lastReleaseNotesTag = tag;
		m_resetReleaseNotesScroll = true;
	}

	// ---- the head: what this is, and what you have now
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float s = 36.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddCircleFilled(ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.5f, LabUi::Good(0.18f), 32);
		LabUi::DrawIcon(draw, LabUi::Icon_Download, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), 17.0f * em, LabUi::Good());
		ImGui::Dummy(ImVec2(s, s));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::BeginGroup();
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
		ImGui::TextUnformatted(FormatText(L("BBCF Improvement Mod %s is available").c_str(), tag).c_str());
		ImGui::PopFont();
		ImGui::TextDisabled("%s", FormatText(L("You have %s").c_str(), MOD_VERSION).c_str());
		if (update.developmentChannel)
		{
			ImGui::SameLine(0.0f, 8.0f * em);
			Badge(L("Development update channel").c_str(), LabUi::Gold());
		}
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(ImVec2(p.x, (std::max)(p.y + s, ImGui::GetItemRectMax().y)));
		ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
	}

	// Room at the bottom for the install progress and the buttons.
	const float wrapWidth = ImGui::GetContentRegionAvail().x;
	float bottomReserve = ImGui::GetStyle().ItemSpacing.y + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y;
	bottomReserve += UpdateProgressWidget::EstimateHeight(update, wrapWidth, true);
	bottomReserve += ImGui::GetStyle().ItemSpacing.y + 4.0f * em;

	// ---- the release notes, in a card
	if (!update.releaseNotes.empty() || !update.body.empty())
	{
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(LabUi::Row(LabUi::kCardAlpha)));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * em, 12.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f * em);
		ImGui::BeginChild("ReleaseNotes", ImVec2(0, -bottomReserve), ImGuiChildFlags_AlwaysUseWindowPadding);
		ImGui::PopStyleVar(2);
		if (m_resetReleaseNotesScroll)
			ImGui::SetScrollY(0.0f);
		if (!update.releaseNotes.empty())
		{
			for (size_t i = 0; i < update.releaseNotes.size(); ++i)
			{
				DrawReleaseNotes(update.releaseNotes[i]);
				if (i + 1 < update.releaseNotes.size())
				{
					// Between releases: a rule across the card.
					ImGui::Dummy(ImVec2(1.0f, 8.0f * em));
					const ImVec2 a = ImGui::GetCursorScreenPos();
					ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), LabUi::Line(), 1.0f);
					ImGui::Dummy(ImVec2(1.0f, 10.0f * em));
				}
			}
		}
		else
		{
			ImGuiMarkdown::Render(update.body);
		}
		ImGui::EndChild();
		ImGui::PopStyleColor();
	}
	else
	{
		ImGui::Dummy(ImVec2(1.0f, (std::max)(0.0f, ImGui::GetContentRegionAvail().y - bottomReserve)));
	}
	m_resetReleaseNotesScroll = false;

	UpdateProgressWidget::Draw(update, true);

	// ---- the answers: skip on the left, quietly; later and update on the right
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
	{
		const std::string skip = L("Skip this version");
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::BeginDisabled(busy);
		if (ImGui::Button(skip.c_str()))
		{
			Updater::UpdateCoordinator::GetInstance().SkipCurrentVersion();
			ImGui::CloseCurrentPopup();
			Close();
		}
		ImGui::EndDisabled();
		ImGui::PopStyleColor(2);
		LabUi::ItemTip(L("No more pop-ups about this version. The menu's footer still offers it.").c_str());

		const std::string later = L("Later");
		const std::string install = update.autoApplySupported ? L("Update") : L("Open release page");
		const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
		const float laterW = ImGui::CalcTextSize(later.c_str()).x + pad;
		const float installW = update.autoApplySupported
			? 10.0f * em + 14.0f * em + 6.0f * em + ImGui::CalcTextSize(install.c_str()).x + 12.0f * em
			: 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(install.c_str()).x + 10.0f * em;
		LabUi::SameLineRight(laterW + 6.0f * em + installW);
		if (LabUi::Button(later.c_str(), false, busy))
		{
			ImGui::CloseCurrentPopup();
			Close();
		}
		ImGui::SameLine(0.0f, 6.0f * em);
		if (update.autoApplySupported)
		{
			if (UpdateButton("##update_now", install.c_str(), busy))
				Updater::UpdateCoordinator::GetInstance().StartUpdate();
			LabUi::ItemTip(L("Downloads it, checks it and restarts the game into it.").c_str());
		}
		else if (LabUi::IconTextButton("##update_page", LabUi::Icon_OpenOut, install.c_str(), true))
		{
			ShellExecuteW(nullptr, L"open", GetNewVersionReleaseUrl(), nullptr, nullptr, SW_SHOWNORMAL);
			ImGui::CloseCurrentPopup();
			Close();
		}
	}
}
