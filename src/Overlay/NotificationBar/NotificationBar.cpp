#include "NotificationBar.h"

#include "Core/Settings.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/LabUi.h"

#include <cstdarg>
#include <cstdio>

#include <imgui.h>

NotificationBar* g_notificationBar = new NotificationBar();

void NotificationBar::DrawNotifications()
{
	// Test copies only: "notify <text>" puts a notice up even with notifications turned off,
	// so the bar can be looked at without waiting for something to announce.
	static bool s_devCommands = false;
	if (!s_devCommands && TestLink::TestCopy())
	{
		s_devCommands = true;
		TestLink::RegisterCommand("notify", [this](const std::string& text) {
			NotificationEntry entry;
			entry.text = text;
			entry.formatter = [text]() { return text; };
			m_notifications.push(std::move(entry));
		});
	}

        if (m_notifications.empty())
                return;

        NotificationEntry& entry = m_notifications.front();

        if (entry.formatter)
        {
                std::string refreshed = entry.formatter();
                if (refreshed != entry.text)
                {
                        entry.text = std::move(refreshed);
                        m_isTextOffsetInitialized = false;
                }
        }

	// A thin strip across the very top, the height of the ImGui menu bar it replaces, drawn on
	// the foreground list: over every window, and it never takes a click or the focus, so it
	// cannot get in the way of the game or the menus (Kam: it must never block the game).
	// The menus' panel colour, a hairline of the accent under it, a dot that says "news", and
	// the text fading in and out at the ends instead of being cut off.
	{
		const float em = LabUi::Em();
		const float h = ImGui::GetFontSize() + 2.0f * ImGui::GetStyle().FramePadding.y;
		m_screenWidth = ImGui::GetIO().DisplaySize.x;
		if (!m_isTextOffsetInitialized)
		{
			CalculateTextStartingOffset(entry.text);
			m_isTextOffsetInitialized = true;
		}

		ImDrawList* draw = ImGui::GetForegroundDrawList();
		const float right = m_screenWidth;
		// The panel's colour made nearly opaque (the menus' own panel is see-through), so the
		// text reads over any stage.
		ImVec4 panel = ImGui::ColorConvertU32ToFloat4(LabUi::Panel());
		panel.w = 0.94f;
		const ImU32 solid = ImGui::ColorConvertFloat4ToU32(panel);
		panel.w = 0.0f;
		const ImU32 clear = ImGui::ColorConvertFloat4ToU32(panel);
		draw->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(right, h), solid);
		draw->AddLine(ImVec2(0.0f, h - 0.5f), ImVec2(right, h - 0.5f), LabUi::Accent(0.6f), 1.0f);

		const float badgeW = 22.0f * em;
		const float textY = (h - ImGui::GetFontSize()) * 0.5f;
		draw->PushClipRect(ImVec2(badgeW, 0.0f), ImVec2(right, h), true);
		draw->AddText(ImVec2(m_textOffset, textY), LabUi::Text(), entry.text.c_str());
		draw->PopClipRect();

		// The fades: the strip's colour over the text, from solid to clear.
		const float fade = 40.0f * em;
		draw->AddRectFilledMultiColor(ImVec2(badgeW, 0.0f), ImVec2(badgeW + fade, h - 1.0f), solid, clear, clear, solid);
		draw->AddRectFilledMultiColor(ImVec2(right - fade, 0.0f), ImVec2(right, h - 1.0f), clear, solid, solid, clear);

		const ImVec2 dot(11.0f * em, h * 0.5f);
		draw->AddCircleFilled(dot, 5.5f * em, LabUi::Accent(0.25f), 16);
		draw->AddCircleFilled(dot, 3.0f * em, LabUi::Accent(), 16);

		// More waiting behind this one: "+2" in a small pill at the right end.
		if (m_notifications.size() > 1)
		{
			char more[16];
			snprintf(more, sizeof(more), "+%d", (int)m_notifications.size() - 1);
			const float tw = ImGui::CalcTextSize(more).x;
			const float x = right - tw - 9.0f * em;
			draw->AddRectFilled(ImVec2(x - 5.0f * em, 2.0f * em), ImVec2(right - 4.0f * em, h - 3.0f * em), LabUi::Field(), h * 0.5f);
			draw->AddText(ImVec2(x, textY), LabUi::Soft(), more);
		}
	}

	m_textOffset -= ImGui::GetIO().DeltaTime * (m_screenWidth / m_secondsToSlide);

	bool isTextOffscreen = m_textOffset < -m_textWidth;
	if (isTextOffscreen)
	{
                m_notifications.pop();
                m_isTextOffsetInitialized = false;
        }
}

void NotificationBar::AddNotification(const char* text, ...)
{
        if (!Settings::settingsIni.notifications)
                return;

        va_list args;
        va_start(args, text);

        // The sizing pass consumes its own copy: reusing one va_list for both passes is
        // undefined, and a bad size here would turn vsprintf into a stack overrun.
        va_list sizing;
        va_copy(sizing, args);
        const int required = std::vsnprintf(nullptr, 0, text, sizing);
        va_end(sizing);
        std::string msg;
        if (required > 0)
        {
                msg.resize(static_cast<size_t>(required) + 1);
                std::vsnprintf(&msg[0], msg.size(), text, args);
                msg.resize(static_cast<size_t>(required));
        }
        va_end(args);

        NotificationEntry entry;
        entry.text = std::move(msg);
        entry.formatter = [cached = entry.text]() { return cached; };

        m_notifications.push(std::move(entry));
}

void NotificationBar::AddLocalizedNotification(std::function<std::string()> formatter)
{
        if (!Settings::settingsIni.notifications || !formatter)
                return;

        NotificationEntry entry;
        entry.formatter = std::move(formatter);
        entry.text = entry.formatter();

        m_notifications.push(std::move(entry));
}

void NotificationBar::ClearNotifications()
{
	m_notifications = {};
	m_isTextOffsetInitialized = false;
}

void NotificationBar::CalculateTextStartingOffset(const std::string& text)
{
	m_textWidth = ImGui::CalcTextSize(text.c_str()).x;
	m_textOffset = m_screenWidth;
}
