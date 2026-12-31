#include "JukeboxToastWindow.h"

#include "Audio/MusicShare.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/GameToast.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr double kStayOpen = 10.0;   // seconds untouched before it shrinks to a pill
	constexpr double kNotice = 6.0;      // seconds an answer stays

	bool JukeboxOpen()
	{
		IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Jukebox);
		return w && w->IsOpen();
	}
}

JukeboxToastWindow::JukeboxToastWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags)
	: IWindow(windowTitle, windowClosable, windowFlags)
{
}

void JukeboxToastWindow::Update()
{
	m_wantCursor = false;
	const double now = ImGui::GetTime();
	MusicShare::Notice n;
	while (MusicShare::PopNotice(n))
		m_notices.push_back({ n.text, n.good, now + (std::max)(kNotice, n.text.size() / 15.0) });   // long ones stay longer to be read
	m_notices.erase(std::remove_if(m_notices.begin(), m_notices.end(), [&](const Shown& s) { return s.until < now; }), m_notices.end());
	while (m_notices.size() > 3) m_notices.erase(m_notices.begin());

	const std::vector<MusicShare::Suggestion>& requests = MusicShare::Suggestions();
	const uint32_t topId = requests.empty() ? 0 : requests.back().id;
	if (topId != 0 && topId != m_lastTopId) { m_collapsed = false; m_expandedAt = now; }
	m_lastTopId = topId;
	// This side's own requests still waiting for the owner's answer (Kam 2026-12-15: the one who
	// asked sees that it was sent and is waiting).
	std::vector<MusicShare::MyRequest> waiting;
	for (const MusicShare::MyRequest& r : MusicShare::MyRequests())
		if (r.state == MusicShare::Asked::Waiting) waiting.push_back(r);
	if (JukeboxOpen() || (requests.empty() && m_notices.empty() && waiting.empty()))
		return;

	ImGuiIO& io = ImGui::GetIO();
	if (io.MousePos.x != m_lastMouseX || io.MousePos.y != m_lastMouseY)
	{
		if (m_lastMouseX >= 0.0f) m_mouseMovedAt = now;
		m_lastMouseX = io.MousePos.x;
		m_lastMouseY = io.MousePos.y;
	}

	LabUi::Scope look;
	const float em = LabUi::Em();
	const ImVec2 display = io.DisplaySize;
	const float width = (std::min)(500.0f * em, display.x * 0.36f);
	const bool collapsed = !requests.empty() && m_collapsed;
	bool hovered = false;
	if (GameToast::Begin("##jukebox_toast", GameToast::Slot_Jukebox, collapsed ? 0.0f : width, !requests.empty()))
	{
		hovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float icon = ImGui::GetFrameHeight();
		auto header = [&](const std::string& text, ImU32 colour) { GameToast::Header(LabUi::Icon_Note, text, colour); };
		if (collapsed)
		{
			// The pill: how many wait; a click opens it again.
			const std::string text = requests.size() == 1 ? L("Jukebox: 1 song request") : FormatText(L("Jukebox: %d song requests").c_str(), (int)requests.size());
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const ImVec2 size(icon + 6.0f * em + ImGui::CalcTextSize(text.c_str()).x + 8.0f * em, icon);
			if (ImGui::InvisibleButton("##pill", size)) { m_collapsed = false; m_expandedAt = now; }
			ImGui::SetCursorScreenPos(p);
			header(text, LabUi::Text());
			LabUi::ItemTip(L("Click to see them.").c_str());
		}
		else
		{
			if (!requests.empty())
			{
				header(L("JUKEBOX  -  song request").c_str(), LabUi::Gold());
				// Open the Jukebox, shrink.
				const float side = ImGui::GetFrameHeight();
				LabUi::SameLineRight(side * 2.0f + 4.0f * em);
				if (LabUi::IconButton("##open", LabUi::Icon_OpenOut, side, LabUi::Accent(), L("Open the Jukebox").c_str(), false))
					JukeboxUi::OpenJukebox(false);
				ImGui::SameLine(0.0f, 4.0f * em);
				if (LabUi::IconButton("##shrink", LabUi::Icon_Close, side, LabUi::Soft(), L("Hide for now (the requests wait)").c_str(), false))
					m_collapsed = true;
				// The newest first, three at most.
				const int shown = (std::min)(3, (int)requests.size());
				const int total = (int)requests.size();
				bool acted = false;   // the list changed: the rest is drawn next frame
				for (int k = 0; k < shown && !acted; ++k)
				{
					const MusicShare::Suggestion r = requests[requests.size() - 1 - k];
					ImGui::PushID((int)r.id);
					ImGui::Spacing();
					const ImVec2 p = ImGui::GetCursorScreenPos();
					const float pic = 30.0f * em;
					SteamAvatars::Draw(draw, r.fromId, p, ImVec2(p.x + pic, p.y + pic));
					const float tx = p.x + pic + 8.0f * em;
					const float right = p.x + ImGui::GetContentRegionAvail().x;
					LabUi::TextEllipsis(draw, ImVec2(tx, p.y), right, FormatText(L("%s asks to play").c_str(), r.fromName.c_str()).c_str(), LabUi::Soft());
					std::string title = "\"" + r.title + "\"";
					if (r.seconds > 0) title += FormatText("  %d:%02d", r.seconds / 60, r.seconds % 60);
					LabUi::TextEllipsis(draw, ImVec2(tx, p.y + ImGui::GetTextLineHeight() + 2.0f * em), right, title.c_str(), LabUi::Text());
					// who asked: their picture and the line, a right-click on them for the player menu
					ImGui::Dummy(ImVec2(1.0f, pic + 2.0f * em));
					SteamUserMenu::AttachWhen(ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(p, ImVec2(right, p.y + pic)), r.fromId, r.fromName);
					ImGui::SetCursorScreenPos(ImVec2(tx, ImGui::GetCursorScreenPos().y));
					if (LabUi::Button(L("Play now").c_str(), true)) { MusicShare::AcceptSuggestion(r.id, false); m_expandedAt = now; acted = true; }
					LabUi::ItemTip(L("Everyone hears it in a moment: it is sent by whoever asked.").c_str());
					if (MusicShare::CanPlayNext())
					{
						ImGui::SameLine(0.0f, 6.0f * em);
						if (LabUi::Button(L("Play next").c_str())) { MusicShare::AcceptSuggestion(r.id, true); m_expandedAt = now; acted = true; }
						LabUi::ItemTip(L("After the song playing now; then your queue goes on.").c_str());
					}
					ImGui::SameLine(0.0f, 6.0f * em);
					if (LabUi::Button(L("No").c_str())) { MusicShare::DismissSuggestion(r.id); m_expandedAt = now; acted = true; }
					ImGui::SameLine(0.0f, 6.0f * em);
					if (LabUi::Button(L("Block").c_str())) { MusicShare::Block(r.fromId, r.fromName); m_expandedAt = now; acted = true; }
					LabUi::ItemTip(FormatText(L("Never use music from %s, nor take their requests (undo in the Listening party window).").c_str(), r.fromName.c_str()).c_str());
					ImGui::PopID();
				}
				if (!acted && total > shown)
				{
					ImGui::Spacing();
					ImGui::AlignTextToFramePadding();
					ImGui::TextDisabled("%s", FormatText(L("+%d more in the Jukebox").c_str(), total - shown).c_str());
					ImGui::SameLine();
					if (LabUi::Button(L("No to all").c_str())) MusicShare::DismissAll();
				}
			}
			for (const MusicShare::MyRequest& r : waiting)
			{
				if (!requests.empty()) ImGui::Spacing();
				header(FormatText(L("You asked %s to play \"%s\"").c_str(), r.owner.empty() ? "-" : r.owner.c_str(), r.title.c_str()), LabUi::Text());
				// A slow pulse of dots: waiting, not stuck.
				const int dots = 1 + (int)(ImGui::GetTime() * 2.0) % 3;
				ImGui::TextDisabled("%s%s", FormatText(L("Waiting for %s to play it or pass").c_str(), r.owner.empty() ? "-" : r.owner.c_str()).c_str(), std::string(dots, '.').c_str());
			}
			for (const Shown& s : m_notices)
			{
				if (!requests.empty() || !waiting.empty()) ImGui::Spacing();
				GameToast::Header(LabUi::Icon_Note, s.text, s.good ? LabUi::Text() : LabUi::Soft(), true);   // long ones wrap (the slow-link notice)
			}
		}
		if (hovered) m_expandedAt = now;
	}
	GameToast::End(GameToast::Slot_Jukebox);
	if (!requests.empty() && !m_collapsed && now - m_expandedAt > kStayOpen && !hovered)
		m_collapsed = true;
	// The cursor while the mouse is being used on it (not every time a request comes in a match).
	m_wantCursor = !requests.empty() && (hovered || now - m_mouseMovedAt < 3.0);
}
