#include "SetupWizardWindow.h"

#include "Core/LaaExe.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Network/TestLink.h"
#include "Overlay/Seasonal.h"
#include "Overlay/Window/LargeAddressPopupWindow.h"
#include "Overlay/Window/MusicSharePopupWindow.h"
#include "Overlay/Window/PaletteSharePopupWindow.h"
#include "Overlay/Window/ReplayDBPopupWindow.h"
#include "Overlay/Window/StartupQuestionUi.h"
#include "Overlay/Window/WinePopupWindow.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>

// See SetupWizardWindow.h. The page body sits between a fixed header (title, step counter,
// progress row) and a fixed footer (Back / Next), and every page is given the height of the
// tallest one, so the buttons never move while you page through. The heights are measured: each
// page is laid out once, off screen, in the first frames after the wizard opens (one per frame),
// so a longer translation still fits.

namespace
{
	constexpr float kWidthEm = 640.0f;

	// A tick, for the dots of the pages already done.
	void DrawTick(ImDrawList* draw, const ImVec2& c, float r, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 pts[3] = {
			ImVec2(c.x - r * 0.45f, c.y + r * 0.02f),
			ImVec2(c.x - r * 0.10f, c.y + r * 0.36f),
			ImVec2(c.x + r * 0.48f, c.y - r * 0.34f) };
		draw->AddPolyline(pts, 3, colour, 0, 1.8f * em);
	}

	// One "where to find it" line: a key (or an icon), then what it opens.
	void WhereLine(const char* key, LabUi::Icon icon, const char* text, float column)
	{
		const float x = ImGui::GetCursorPosX();
		if (key)
			LabUi::KeyTag(key);
		else
		{
			const float side = ImGui::GetFrameHeight();
			const ImVec2 p = ImGui::GetCursorScreenPos();
			LabUi::DrawIcon(ImGui::GetWindowDrawList(), icon, ImVec2(p.x + 10.0f * LabUi::Em(), p.y + side * 0.5f), 15.0f * LabUi::Em(), LabUi::Soft());
			ImGui::Dummy(ImVec2(20.0f * LabUi::Em(), side));
		}
		ImGui::SameLine(x + column);
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(text);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	// A key's name as set in settings.ini, or the default when it is empty.
	const char* KeyName(const std::string& bound, const char* fallback)
	{
		return bound.empty() ? fallback : bound.c_str();
	}
}

bool SetupWizardWindow::IsNewPlayer()
{
	const auto& s = Settings::settingsIni;
	// LargeAddressSpace is not looked at: since 9.0.1 the first start turns it on by itself
	// (LaaExe::OnProcessAttach), before this runs, so it is 1 on a brand-new install too.
	return !s.setupWizardDone && s.uploadReplayData == -1 && s.allowPaletteDownloads == -1 &&
		!s.musicShareAsked;
}

void SetupWizardWindow::AddQuestion(const std::string& name, const std::string& title, LabUi::Icon icon, std::function<void()> draw,
	std::function<std::string()> answer, std::function<bool()> save)
{
	Step step;
	step.name = name;
	step.title = title;
	step.icon = icon;
	step.draw = std::move(draw);
	step.answer = std::move(answer);
	step.save = std::move(save);
	m_steps.push_back(std::move(step));
}

void SetupWizardWindow::Start(bool askWine)
{
	m_steps.clear();
	m_current = 0;
	m_saved = false;
	m_laaError.clear();
	m_upload = 1;
	m_wine = 0;
	m_palette = 1;
	m_share = m_listen = true;
	m_laa = LargeAddressPopupWindow::Choice_Restart;
	m_askLaa = LaaExe::ShouldAsk();

	Step welcome;
	welcome.name = "Welcome";
	welcome.icon = LabUi::Icon_Star;
	welcome.draw = [this]() { DrawWelcome(); };
	m_steps.push_back(welcome);

	// The questions, in the order the separate popups come in (WindowContainer's queue), with
	// 4 GB mode last: choosing it restarts the game when the wizard finishes. 4 GB mode is only
	// asked under plain Wine (LaaExe::ShouldAsk); everywhere else it is on by default.
	AddQuestion("Replays", "Replay uploads", LabUi::Icon_Upload,
		[this]() { ReplayDBPopupWindow::DrawBody(&m_upload, false); },
		[this]() { return std::string(ReplayDBPopupWindow::AnswerName(m_upload)); },
		[this]() { ReplayDBPopupWindow::Save(m_upload == 0 ? 0 : 1); return true; });
	if (askWine)
	{
		AddQuestion("Controllers", "Controller tools on Wine/Proton", LabUi::Icon_Keyboard,
			[this]() { WinePopupWindow::DrawBody(&m_wine); },
			[this]() { return std::string(WinePopupWindow::AnswerName(m_wine)); },
			[this]() { WinePopupWindow::Save(m_wine); return true; });
	}
	AddQuestion("Palettes", "Palette sharing", LabUi::Icon_Download,
		[this]() { PaletteSharePopupWindow::DrawBody(&m_palette); },
		[this]() { return std::string(PaletteSharePopupWindow::AnswerName(m_palette)); },
		[this]() { PaletteSharePopupWindow::Save(m_palette == 0 ? 0 : 1); return true; });
	AddQuestion("Music", "Music sharing", LabUi::Icon_Note,
		[this]() { MusicSharePopupWindow::DrawBody(&m_share, &m_listen); },
		[this]() {
			if (m_share && m_listen) return L("Share and listen along");
			if (m_share) return L("Share only");
			if (m_listen) return L("Listen along only");
			return L("Neither");
		},
		[this]() { MusicSharePopupWindow::Save(m_share, m_listen); return true; });
	if (m_askLaa)
	{
		AddQuestion("4 GB mode", "4 GB mode", LabUi::Icon_Chart,
			[this]() { LargeAddressPopupWindow::DrawBody(&m_laa, m_laaError, true); },
			[this]() { return std::string(LargeAddressPopupWindow::AnswerName(m_laa)); },
			[this]() { return LargeAddressPopupWindow::Apply(m_laa, m_laaError); });
	}

	Step done;
	done.name = "Done";
	done.icon = LabUi::Icon_StarFilled;
	done.draw = [this]() { DrawDone(); };
	m_steps.push_back(done);

	m_heights.assign(m_steps.size(), 0.0f);
	m_started = true;
	LOG(1, "[SetupWizard] Opened for a new player (%d pages, wine %d, 4 GB %d).\n", (int)m_steps.size(), askWine ? 1 : 0, m_askLaa ? 1 : 0);
	Open();
}

void SetupWizardWindow::Update()
{
	static bool s_commands = false;
	if (!s_commands && TestLink::TestCopy())
	{
		s_commands = true;
		// "wizard.open [wine]": the wizard as a new player sees it (nothing is saved until Finish).
		TestLink::RegisterCommand("wizard.open", [this](const std::string& args) { Start(args.find("wine") != std::string::npos); });
		// "wizard.step <n>": jump to a page (0 = welcome).
		TestLink::RegisterCommand("wizard.step", [this](const std::string& args) {
			if (!m_steps.empty()) m_current = (std::max)(0, (std::min)(atoi(args.c_str()), (int)m_steps.size() - 1));
		});
	}

	if (!m_windowOpen)
	{
		m_started = false;
		return;
	}
	if (!m_started)
	{
		// Opened some other way than Start (ui.open): as a new player, without the Wine page.
		Start(false);
	}
	if (m_pWindowContainer->ShouldDeferExclusivePopup(WindowType_SetupWizard))
		return;

	BeforeDraw();
	Draw();
	AfterDraw();
}

void SetupWizardWindow::DrawWelcome()
{
	const float em = LabUi::Em();
	StartupUi::Heading(LabUi::Icon_Star, LabUi::Accent(), L("Welcome to the BBCF Improvement Mod").c_str());
	StartupUi::Lead(L("Oceanya Laboratories' Improvement Mod adds to BlazBlue Centralfiction: training tools, frame data and hitboxes, online and lobby fixes, custom palettes, a replay database, a jukebox and much more.").c_str());

	LabUi::BeginCard("##wiz_f1", 0.0f, 0.0f, 12.0f * em);
	LabUi::KeyTag(KeyName(Settings::settingsIni.togglebutton, "F1"));
	ImGui::SameLine(0.0f, 8.0f * em);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(L("opens the mod menu at any time. Everything the mod does starts there.").c_str());
	LabUi::EndCard();

	ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	ImGui::TextUnformatted(L("First, a few quick questions:").c_str());
	ImGui::PopStyleColor();
	for (const Step& step : m_steps)
	{
		if (!step.answer)
			continue;
		StartupUi::LineIcon(step.icon, LabUi::Accent(), 15.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L(step.title).c_str());
	}

	ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
	LabUi::Hint(L("The recommended answer is already selected on each one, so Next keeps it. You can change any of them later in Settings: the cog at the bottom of the F1 menu.").c_str());
}

void SetupWizardWindow::DrawDone()
{
	const float em = LabUi::Em();
	StartupUi::Heading(LabUi::Icon_StarFilled, LabUi::Good(), L("You're all set").c_str());
	StartupUi::Lead(m_saved ? L("Your answers are saved.").c_str()
		: L("Your answers are saved when you press Finish.").c_str());

	// The answers, one line each.
	LabUi::BeginCard("##wiz_answers", 0.0f, 0.0f, 12.0f * em);
	for (const Step& step : m_steps)
	{
		if (!step.answer)
			continue;
		StartupUi::LineIcon(step.icon, LabUi::Soft(), 15.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L(step.title).c_str());
		const std::string answer = step.answer();
		ImGui::SameLine();
		LabUi::SameLineRight(ImGui::CalcTextSize(answer.c_str()).x);
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Text()));
		ImGui::TextUnformatted(answer.c_str());
		ImGui::PopStyleColor();
	}
	LabUi::EndCard();

	// Where things are.
	ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	ImGui::TextUnformatted(L("Where to find things").c_str());
	ImGui::PopStyleColor();
	const float column = 44.0f * em;
	WhereLine(KeyName(Settings::settingsIni.togglebutton, "F1"), LabUi::Icon_Gear,
		L("The mod menu: training, overlays, online, replays, palettes, music and more.").c_str(), column);
	WhereLine(KeyName(Settings::settingsIni.toggleOnlineButton, "F2"), LabUi::Icon_Gear,
		L("The in-game window: both players and their palettes, the stage, the music and the connection.").c_str(), column);
	WhereLine(KeyName(Settings::settingsIni.toggleJukeboxButton, "F10"), LabUi::Icon_Gear,
		L("The Jukebox: choose the songs the game plays.").c_str(), column);
	WhereLine(nullptr, LabUi::Icon_Gear,
		L("Settings: the cog at the bottom of the F1 menu. Every answer above can be changed there, and every hotkey too.").c_str(), column);

	if (m_askLaa && m_laa == LargeAddressPopupWindow::Choice_Restart && m_laaError.empty())
	{
		ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
		LabUi::BeginBanner("##wiz_restart", LabUi::Gold(0.16f));
		StartupUi::LineIcon(LabUi::Icon_Refresh, LabUi::Gold(), 15.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::PushTextWrapPos(0.0f);
		ImGui::TextUnformatted(L("When you press Finish, the game closes and starts again by itself in 4 GB mode.").c_str());
		ImGui::PopTextWrapPos();
		LabUi::EndBanner();
	}
	else if (!m_laaError.empty())
	{
		ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
		StartupUi::ColouredWrapped(LabUi::Bad(), (L("Could not switch to 4 GB mode:") + " " + m_laaError + " " +
			L("The game will ask again the next time it starts.")).c_str());
	}
}

void SetupWizardWindow::DrawProgress(float width)
{
	const float em = LabUi::Em();
	const int count = (int)m_steps.size();
	const float r = 9.0f * em;
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	const float slot = width / count;
	const float lineY = origin.y + r + 1.0f * em;
	ImDrawList* draw = ImGui::GetWindowDrawList();

	// The track between the dots: accent up to the current page.
	for (int i = 0; i + 1 < count; ++i)
	{
		const float x0 = origin.x + slot * (i + 0.5f) + r + 3.0f * em;
		const float x1 = origin.x + slot * (i + 1.5f) - r - 3.0f * em;
		draw->AddLine(ImVec2(x0, lineY), ImVec2(x1, lineY), i < m_current ? LabUi::Accent() : LabUi::Line(), 2.0f * em);
	}
	for (int i = 0; i < count; ++i)
	{
		const ImVec2 c(origin.x + slot * (i + 0.5f), lineY);
		char number[8];
		snprintf(number, sizeof(number), "%d", i + 1);
		const ImVec2 ns = ImGui::CalcTextSize(number);
		if (i < m_current)
		{
			draw->AddCircleFilled(c, r, LabUi::Accent(), 24);
			DrawTick(draw, c, r, IM_COL32(255, 255, 255, 255));
		}
		else if (i == m_current)
		{
			draw->AddCircleFilled(c, r + 3.0f * em, LabUi::Accent(0.25f), 24);
			draw->AddCircleFilled(c, r, LabUi::Accent(), 24);
			draw->AddText(ImVec2(c.x - ns.x * 0.5f, c.y - ns.y * 0.5f), IM_COL32(255, 255, 255, 255), number);
		}
		else
		{
			draw->AddCircleFilled(c, r, LabUi::Field(), 24);
			draw->AddCircle(c, r, LabUi::Line(), 24, 1.0f * em);
			draw->AddText(ImVec2(c.x - ns.x * 0.5f, c.y - ns.y * 0.5f), LabUi::Faint(), number);
		}
		const char* name = L(m_steps[i].name).c_str();
		const ImVec2 ts = ImGui::CalcTextSize(name);
		draw->AddText(ImVec2(c.x - ts.x * 0.5f, lineY + r + 5.0f * em),
			i == m_current ? LabUi::Text() : i < m_current ? LabUi::Soft() : LabUi::Faint(), name);

		// A page already seen can be gone back to by its dot.
		if (i < m_current && !m_saved)
		{
			ImGui::SetCursorScreenPos(ImVec2(c.x - slot * 0.5f, origin.y));
			ImGui::PushID(i);
			if (ImGui::InvisibleButton("##wiz_dot", ImVec2(slot, r * 2.0f + ts.y + 8.0f * em)))
				m_current = i;
			if (ImGui::IsItemHovered())
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::PopID();
		}
	}
	ImGui::SetCursorScreenPos(origin);
	ImGui::Dummy(ImVec2(width, r * 2.0f + ImGui::GetTextLineHeight() + 8.0f * em));
}

void SetupWizardWindow::Finish()
{
	// Done first: a 4 GB restart does not come back. Then each answer through its popup's own
	// Save, in page order, so 4 GB mode (last) goes after everything else is written.
	Settings::changeSetting("SetupWizardDone", "1");
	Settings::settingsIni.setupWizardDone = true;
	m_saved = true;
	bool allDone = true;
	for (Step& step : m_steps)
	{
		if (step.save && !step.save())
			allDone = false;
	}
	LOG(1, "[SetupWizard] Finished (uploads %d, palettes %d, share %d, listen %d, 4 GB %d).\n",
		m_upload, m_palette, m_share ? 1 : 0, m_listen ? 1 : 0, m_askLaa ? m_laa : -1);
	if (allDone)
		Close();
}

void SetupWizardWindow::Draw()
{
	LabUi::Scope look;
	const float em = LabUi::Em();
	const int count = (int)m_steps.size();
	if (count == 0)
	{
		Close();
		return;
	}
	m_current = (std::max)(0, (std::min)(m_current, count - 1));

	// A page not measured yet is laid out this frame, off screen, instead of the wizard.
	int measuring = -1;
	for (int i = 0; i < count; ++i)
	{
		if (m_heights[i] <= 0.0f)
		{
			measuring = i;
			break;
		}
	}

	const char* id = "###SetupWizard";
	ImGui::OpenPopup(id);
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float width = (std::min)(kWidthEm * em, display.x * 0.94f);
	ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
	if (measuring >= 0)
		ImGui::SetNextWindowPos(ImVec2(-20000.0f, -20000.0f), ImGuiCond_Always);
	else
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * em, 14.0f * em));
	{ ImVec4 bg = ImGui::ColorConvertU32ToFloat4(LabUi::Panel()); bg.w = 0.98f; ImGui::PushStyleColor(ImGuiCol_PopupBg, bg); }
	const bool open = ImGui::BeginPopupModal(id, NULL,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(2);
	if (!open)
		return;
	Seasonal::WindowBack();

	if (measuring >= 0)
	{
		ImGui::BeginGroup();
		m_steps[measuring].draw();
		ImGui::EndGroup();
		m_heights[measuring] = (std::max)(1.0f, ImGui::GetItemRectSize().y);
		Seasonal::WindowFront();
		ImGui::EndPopup();
		return;
	}

	// No close button and no Esc: the wizard ends only through Finish, after every page.
	const float contentW = ImGui::GetContentRegionAvail().x;

	// ---- Title bar: the wizard's name, the step counter ----
	{
		const float side = ImGui::GetFrameHeight();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddCircleFilled(ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.5f, LabUi::Accent(0.20f), 24);
		LabUi::DrawIcon(draw, LabUi::Icon_Gear, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.55f, LabUi::Accent());
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 8.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("BBCF IM Oceanya Laboratories Initial Setup Wizard").c_str());

		char counter[64];
		snprintf(counter, sizeof(counter), L("Step %d of %d").c_str(), m_current + 1, count);
		const float counterW = ImGui::CalcTextSize(counter).x;
		ImGui::SameLine();
		LabUi::SameLineRight(counterW);
		ImGui::AlignTextToFramePadding();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::TextUnformatted(counter);
		ImGui::PopStyleColor();
	}
	ImGui::Dummy(ImVec2(0.0f, 6.0f * em));
	DrawProgress(contentW);
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + contentW, p.y), LabUi::Line(), 1.0f);
		ImGui::Dummy(ImVec2(0.0f, 10.0f * em));
	}

	// ---- The page, as tall as the tallest page ----
	float bodyH = 0.0f;
	for (float h : m_heights)
		bodyH = (std::max)(bodyH, h);
	{
		const float top = ImGui::GetCursorPosY();
		ImGui::BeginGroup();
		m_steps[m_current].draw();
		ImGui::EndGroup();
		m_heights[m_current] = (std::max)(m_heights[m_current], ImGui::GetItemRectSize().y);
		ImGui::SetCursorPosY(top + bodyH);
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
	}

	// ---- Footer: Back on the left, Next / Finish on the right ----
	{
		ImGui::Dummy(ImVec2(0.0f, 8.0f * em));
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + contentW, p.y), LabUi::Line(), 1.0f);
		ImGui::Dummy(ImVec2(0.0f, 10.0f * em));

		const float buttonH = ImGui::GetFrameHeight() + 4.0f * em;
		const float buttonW = 140.0f * em;
		const float rowY = ImGui::GetCursorPosY();
		if (m_current > 0 && !m_saved)
		{
			if (LabUi::Button((L("Back") + "##wiz_back").c_str(), false, false, buttonH))
				--m_current;
		}
		else
		{
			ImGui::Dummy(ImVec2(1.0f, buttonH));
		}

		const bool last = m_current == count - 1;
		std::string next;
		if (!last)
			next = L("Next");
		else if (m_saved)
			next = L("Close");
		else if (m_askLaa && m_laa == LargeAddressPopupWindow::Choice_Restart)
			next = L("Finish and restart");
		else
			next = L("Finish");
		ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - buttonW, rowY));
		if (StartupUi::AccentButton((next + "##wiz_next").c_str(), buttonW))
		{
			if (!last)
				++m_current;
			else if (m_saved)
				Close();
			else
				Finish();
		}
	}

	Seasonal::WindowFront();
	if (!m_windowOpen)
	{
		ImGui::CloseCurrentPopup();
		m_started = false;
	}
	ImGui::EndPopup();
}
