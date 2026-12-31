#include "ReplayBrowserWindow.h"
#include "Overlay/Seasonal.h"
#include "Core/BackgroundIo.h"
#include "DbTheme.h"
#include "Overlay/Widget/LabUi.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/info.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayFiles/ReplayFileManager.h"
#include "Game/ReplayAi/ReplayBrowser.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Game/ReplayAi/ConnectionTest.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotData.h"
#include "Game/ReplayAi/BotList.h"
#include "Game/ReplayAi/BotPipeline.h"
#include "Game/ReplayAi/BotRecorder.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/characters.h"
#include "Overlay/Branding.h"
#include "Game/StageCatalog.h"
#include "Palette/ColourSlotArt.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Window/ReplayAiWindow.h"
#include "Overlay/WindowManager.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"
#include "Overlay/imgui_utils.h"
#include "Network/TestLink.h"
#include "Web/UploadQueue.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <set>

#define kAccent (DbTheme::P().accent)
#define kAccentHover (DbTheme::P().accentHover)
#define kGood (DbTheme::P().good)
#define kBad (DbTheme::P().bad)
#define kGold (DbTheme::P().gold)
#define kText (DbTheme::P().text)
#define kTextSoft (DbTheme::P().textSoft)
#define kTextFaint (DbTheme::P().textFaint)
#define kWindowBg (DbTheme::P().windowBg)
#define kPanel (DbTheme::P().panel)
#define kRow (DbTheme::P().row)
#define kRowHover (DbTheme::P().rowHover)
#define kField (DbTheme::P().field)
#define kFieldHover (DbTheme::P().fieldHover)
#define kLine (DbTheme::P().line)

namespace
{
	// The database search's waiting line. A server that takes the connection and never answers
	// keeps a search waiting up to 2 minutes (WinHTTP's receive timeout, 2026-12-29 test), so after
	// 20 s the line stops promising "about 10 seconds" and says how long it has been.
	std::string AskingDatabaseText()
	{
		static ULONGLONG s_since = 0, s_seen = 0;
		const ULONGLONG now = GetTickCount64();
		if (s_since == 0 || now - s_seen > 1000)
			s_since = now;   // not drawn for a second: that wait ended, this is a new one
		s_seen = now;
		const int waited = (int)((now - s_since) / 1000);
		if (waited >= 20)
			return FormatText(L("Still waiting for the online database (%d s). It may be busy or down.").c_str(), waited);
		return ReplayDb::V2State() == 1 ? L("Asking the online database...") : L("Asking the online database (about 10 seconds)...");
	}

	// The window's palette: DbTheme (one of its looks), shared with the statistics pages.
	const float kScale = 1.3f;            // text and controls, against the overlay's normal size
	const float kRowHeight = 104.0f;

	// A replay row: 104 px, taller when its text needs it (a big Mod GUI scale: the date column's
	// three lines, the name and the line under it).
	float RowHeight() { return (std::max)(kRowHeight, ImGui::GetTextLineHeight() * 3.0f + 40.0f); }

	ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }

	std::string CharName(int c) { return c >= 0 && c < getCharactersCount() ? getCharacterNameByIndexA(c) : std::string("?"); }

	// "2026-11-16" (or 2026/11/16) -> 20261116; 0 when empty or not a date.
	int DateKeyOf(const char* text)
	{
		int y = 0, m = 0, d = 0;
		if (!text[0] || sscanf_s(text, "%d%*[-/.]%d%*[-/.]%d", &y, &m, &d) != 3 || y < 2000 || m < 1 || m > 12 || d < 1 || d > 31)
			return 0;
		return y * 10000 + m * 100 + d;
	}

	std::string Lower(const std::string& s)
	{
		std::string out = s;
		for (char& ch : out)
			if ((unsigned char)ch < 0x80)
				ch = (char)tolower((unsigned char)ch);
		return out;
	}

	// 20261114024036 -> "14 Nov 2026" and "02:40"
	void DateText(long long when, std::string& day, std::string& time)
	{
		day.clear();
		time.clear();
		if (when <= 0)
			return;
		static const char* const months[13] = { "", "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		const int month = (int)(when / 100000000LL % 100);
		char buf[32];
		sprintf_s(buf, "%d %s %04d", (int)(when / 1000000LL % 100), months[month >= 1 && month <= 12 ? month : 0], (int)(when / 10000000000LL));
		day = buf;
		sprintf_s(buf, "%02d:%02d", (int)(when / 10000LL % 100), (int)(when / 100LL % 100));
		time = buf;
	}

	// The same look for every control in the window: the mod's redesigned look (LabUi), plus the
	// see-through children and the table colours the window's lists and pages are drawn on.
	struct Theme
	{
		LabUi::Scope look;
		Theme()
		{
			ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
			ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, kPanel);
			ImGui::PushStyleColor(ImGuiCol_TableBorderLight, kLine);
			ImGui::PushStyleColor(ImGuiCol_TableBorderStrong, kLine);
			ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 8.0f);
		}
		~Theme()
		{
			ImGui::PopStyleVar();
			ImGui::PopStyleColor(4);
		}
	};

	bool Disabled() { return (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0; }

	// A row's middle (the stage, VS, the music): a third of the matchup's width at most.
	float MatchMiddleWidth(float matchW) { return (std::max)(90.0f, (std::min)(220.0f, matchW * 0.22f)); }

	// text cut with "..." to fit width
	std::string FitText(const std::string& text, float width)
	{
		if (ImGui::CalcTextSize(text.c_str()).x <= width)
			return text;
		std::string t = text;
		while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > width)
		{
			t.pop_back();
			while (!t.empty() && ((unsigned char)t.back() & 0xC0) == 0x80)
				t.pop_back();
		}
		return t + "...";
	}

	// A button of a given size, its icon before its label, centred (LabUi's look); accent = the
	// window's main colour, danger = the bad colour. Follows BeginDisabled.
	bool SizedIconButton(const char* id, LabUi::Icon icon, const char* label, const ImVec2& sizeIn, bool accent, bool danger = false)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(label, nullptr, true);
		const float iconW = 15.0f * em, gap = 6.0f * em;
		// never narrower than its icon and label (a fixed width that fits the English one cut the
		// Spanish "Conservar")
		const float natural = ts.x + iconW + gap + 22.0f * em;
		const ImVec2 size((std::max)(sizeIn.x, natural), sizeIn.y > 0 ? sizeIn.y : ImGui::GetFrameHeight());
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton(id, size);
		const bool off = Disabled();
		const bool hovered = ImGui::IsItemHovered() && !off;
		const bool held = ImGui::IsItemActive() && !off;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		ImU32 bg, fg;
		if (accent || danger)
		{
			const ImVec4& base = danger ? kBad : kAccent;
			bg = off ? Col(base, 0.35f) : held ? Col(base, 0.85f) : hovered ? Col(danger ? kBad : kAccentHover) : Col(base);
			fg = Col(DbTheme::P().accentText, off ? 0.6f : 1.0f);
		}
		else
		{
			bg = hovered ? LabUi::FieldHover() : LabUi::Field();
			fg = off ? LabUi::Faint() : LabUi::Text();
		}
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), bg, 5.0f * em);
		const float contentW = iconW + gap + ts.x;
		const float x = pos.x + (size.x - contentW) * 0.5f;
		LabUi::DrawIcon(draw, icon, ImVec2(x + iconW * 0.5f, pos.y + size.y * 0.5f), iconW * 0.9f, (accent || danger) ? fg : off ? LabUi::Faint() : LabUi::Soft());
		draw->AddText(ImVec2(x + iconW + gap, pos.y + (size.y - ts.y) * 0.5f), fg, label, ImGui::FindRenderedTextEnd(label));
		return pressed && !off;
	}

	// "< Back to ...": a left chevron and the words, on a field-coloured button.
	bool BackButton(const char* id, const std::string& label)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const float h = ImGui::GetFrameHeight();
		const ImVec2 size(ts.x + 34.0f * em, h);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool pressed = ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), hovered ? LabUi::FieldHover() : LabUi::Field(), 5.0f * em);
		const float cx = pos.x + 14.0f * em, cy = pos.y + h * 0.5f, r = 4.5f * em;
		const ImVec2 chevron[3] = { ImVec2(cx + r * 0.5f, cy - r), ImVec2(cx - r * 0.5f, cy), ImVec2(cx + r * 0.5f, cy + r) };
		draw->AddPolyline(chevron, 3, hovered ? LabUi::Text() : LabUi::Soft(), ImDrawFlags_None, 1.8f * em);
		draw->AddText(ImVec2(pos.x + 26.0f * em, pos.y + (h - ts.y) * 0.5f), LabUi::Text(), label.c_str());
		return pressed;
	}

	// A switch with its words after it, on one line (LabUi's look of an on/off setting).
	bool SwitchLabel(const char* id, const std::string& label, bool* value)
	{
		const float y = ImGui::GetCursorPosY();
		const bool changed = LabUi::Switch(id, value);
		const bool hovered = ImGui::IsItemHovered();
		ImGui::SameLine(0, 8.0f * LabUi::Em());
		ImGui::SetCursorPosY(y);
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(*value ? kText : kTextSoft, "%s", label.c_str());
		// the words switch it too
		const bool textClicked = ImGui::IsItemClicked();
		if (textClicked)
			*value = !*value;
		if (hovered || ImGui::IsItemHovered())
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
		return changed || textClicked;
	}

	// A dialog's title row: the icon on a tinted square, then the title.
	void DialogTitle(LabUi::Icon icon, const std::string& title, ImU32 tint)
	{
		const float em = LabUi::Em();
		const float side = ImGui::GetFrameHeight();
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec4 t = ImGui::ColorConvertU32ToFloat4(tint);
		draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), ImGui::GetColorU32(ImVec4(t.x, t.y, t.z, 0.18f)), 6.0f * em);
		LabUi::DrawIcon(draw, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.6f, tint);
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0, 10.0f * em);
		ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f);   // (not GetFontSize: scaled twice at a Mod GUI scale other than 1)
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (side - ImGui::GetFontSize()) * 0.5f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0, 2.0f * em));
	}

	bool PrimaryButton(const char* label, const ImVec2& size = ImVec2(0, 0))
	{
		ImGui::PushStyleColor(ImGuiCol_Button, kAccent);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
		ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccent);
		const bool clicked = ImGui::Button(label, size);
		ImGui::PopStyleColor(3);
		return clicked;
	}

	// A quiet button: text only until hovered.
	bool GhostButton(const char* label, const ImVec2& size = ImVec2(0, 0))
	{
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
		ImGui::PushStyleColor(ImGuiCol_Text, kTextSoft);
		const bool clicked = ImGui::Button(label, size);
		ImGui::PopStyleColor(2);
		return clicked;
	}

	// A filter field: a small caption above the control. Fields are placed at explicit
	// positions along one row (never with SameLine: a group begun after SameLine inherits the
	// previous line's text baseline, which put the first field a few pixels above the rest).
	float g_fieldX = 0, g_fieldY = 0;   // where the next field starts
	void BeginField(const char* caption)
	{
		ImGui::SetCursorPos(ImVec2(g_fieldX, g_fieldY));
		ImGui::BeginGroup();
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		ImGui::TextColored(kTextFaint, "%s", caption);
		ImGui::PopFont();
	}
	void EndField(float gap = 14.0f)
	{
		ImGui::EndGroup();
		g_fieldX = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX() + gap;
	}

	// A player box: type a name and pick the actual person. The list under it shows your
	// Steam friends that match and, once asked for (Enter, or the row that offers it: each
	// costs the database a search), the database's players that match, one row per Steam
	// account with the other names that account has used. Picking one filters by Steam ID;
	// leaving it as typed text filters by name. True when the filter changed.
	bool PlayerPicker(const char* id, char* text, size_t textSize, uint64_t& steam, float width, bool database, bool& enterPressed, bool& wantList,
		const char* hint = nullptr)
	{
		bool changed = false;
		ImGui::PushID(id);
		ImGui::SetNextItemWidth(width - (steam ? ImGui::GetFrameHeight() + 2 : 0));
		if (steam)
			ImGui::PushStyleColor(ImGuiCol_Text, kAccentHover);
		const bool entered = ImGui::InputTextWithHint("##text", hint ? hint : L("Any player").c_str(), text, textSize, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
		if (steam)
			ImGui::PopStyleColor();
		const bool edited = ImGui::IsItemEdited();
		const bool active = ImGui::IsItemActive();
		const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
		if (ImGui::IsItemActivated())
			wantList = true;
		if (edited)
		{
			if (steam)
				steam = 0;   // typing again: back to a name
			changed = true;
		}
		if (steam)
		{
			ImGui::SameLine(0, 2);
			if (LabUi::IconButton("##clear", LabUi::Icon_Close, ImGui::GetFrameHeight(), LabUi::Soft(), nullptr, true))
			{
				steam = 0;
				text[0] = 0;
				changed = true;
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Any player").c_str());
		}
		if (entered)
		{
			// Enter searches the replays (as the Search button), and with a name typed also looks
			// the name up, so the list under the bar offers the accounts that used it. 9.0 only
			// looked it up, so Enter in a name box never searched.
			if (database && strlen(text) >= 2 && !steam)
			{
				ReplayBrowser::Search(text);   // the list shows the results
				wantList = true;
			}
			enterPressed = true;
		}
		ImGui::PopID();
		return changed;
	}

	// The list of people for a player box, drawn under the filter row while that box is being
	// filled in. Returns true when one was picked (steam and text are set) or it was closed.
	bool PlayerList(char* text, size_t textSize, uint64_t& steam, bool database, bool& changed)
	{
		bool done = false;
		const std::string typed = Lower(text);
		auto heading = [](const std::string& label) {
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
			ImGui::TextColored(kTextFaint, "%s", label.c_str());
			ImGui::PopFont();
		};
		// One entry: the name, and underneath in small print whatever tells accounts apart.
		// Entries flow left to right and wrap.
		const float entryW = 330.0f;
		int column = 0;
		auto entry = [&](uint64_t id64, const std::string& name, const std::string& detail, const std::string& tooltip = std::string()) {
			const float avail = ImGui::GetContentRegionAvail().x;
			const int perRow = (std::max)(1, (int)(avail / (entryW + 8)));
			if (column % perRow)
				ImGui::SameLine(0, 8);
			++column;
			ImGui::PushID((int)(id64 & 0x7FFFFFFF));
			ImGui::PushID((int)(id64 >> 31));
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const float h = ImGui::GetFontSize() * 1.8f + 12;
			const bool clicked = ImGui::Selectable("##entry", id64 == steam, 0, ImVec2(entryW, h));
			if (!tooltip.empty() && ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", tooltip.c_str());
			SteamUserMenu::Attach(id64, name);
			ImDrawList* draw = ImGui::GetWindowDrawList();
			// Their Steam picture on the left, so friends are known at a glance.
			const float pic = h - 10;
			SteamAvatars::Draw(draw, id64, ImVec2(at.x + 6, at.y + 5), ImVec2(at.x + 6 + pic, at.y + 5 + pic));
			const float tx = at.x + 6 + pic + 10;
			draw->AddText(ImVec2(tx, at.y + 4), Col(kText), name.c_str());
			ImGui::PushClipRect(at, ImVec2(at.x + entryW - 6, at.y + h), true);
			draw->AddText(nullptr, ImGui::GetFontSize() * 0.8f, ImVec2(tx, at.y + 6 + ImGui::GetFontSize()), Col(kTextFaint), detail.c_str());
			ImGui::PopClipRect();
			ImGui::PopID();
			ImGui::PopID();
			if (clicked)
			{
				steam = id64;
				strncpy_s(text, textSize, name.c_str(), _TRUNCATE);
				changed = true;
				done = true;
			}
		};

		ImGui::Dummy(ImVec2(0, 8));
		ImGui::Separator();
		ImGui::Dummy(ImVec2(0, 6));
		// Steam friends: free and instant. Sorted by name, and found by any name they go by
		// (their earlier Steam names, the nickname you gave them).
		int friends = 0;
		for (const ReplayBrowser::Friend& f : ReplayBrowser::GetFriends())
		{
			std::string alias;
			if (friends >= 16 || !ReplayBrowser::FriendMatches(f, typed, &alias))
				continue;
			if (friends++ == 0)
				heading(typed.empty() ? L("STEAM FRIENDS") : L("STEAM FRIENDS WITH THAT NAME"));
			// The name that matched first, then the others.
			std::vector<std::string> names;
			if (!alias.empty())
				names.push_back(alias);
			for (const std::string& a : f.aliases)
				if (a != alias)
					names.push_back(a);
			std::string detail;
			for (size_t k = 0; k < names.size() && k < 3; ++k)
				detail += (k ? std::string(", ") : L("also known as") + " ") + names[k];
			std::string tooltip = f.name;
			if (!f.aliases.empty())
			{
				tooltip += "\n" + L("Also goes by:");
				for (const std::string& a : f.aliases)
					tooltip += "\n  " + a;
			}
			tooltip += "\n\n" + L("Steam ID") + " " + std::to_string(f.steamId);
			entry(f.steamId, f.name, detail.empty() ? L("Steam friend") : detail, tooltip);
		}
		// Players of the database, one entry per Steam account.
		if (database)
		{
			const ReplayBrowser::Players found = ReplayBrowser::GetSearch();
			const bool forThis = !typed.empty() && Lower(found.query) == typed;
			if (friends)
				ImGui::Dummy(ImVec2(0, 6));
			column = 0;
			heading(L("PLAYERS ON THE DATABASE"));
			if (typed.size() < 2)
				ImGui::TextColored(kTextFaint, "%s", L("Type at least two letters of a name and press Enter.").c_str());
			else if (forThis && found.state == ReplayBrowser::State::Loading)
				ImGui::TextColored(kTextSoft, "%s", L("Searching the database...").c_str());
			else if (forThis && found.state == ReplayBrowser::State::Failed)
				ImGui::TextColored(kTextSoft, "%s", found.error.c_str());
			else if (forThis && found.state == ReplayBrowser::State::Ready)
			{
				if (found.players.empty())
					ImGui::TextColored(kTextFaint, "%s", L("Nobody on the database has a name like that.").c_str());
				for (const ReplayDb::PlayerMatch& p : found.players)
				{
					std::string detail = std::to_string(p.total) + (p.partial ? "+ " : " ") + L("replays");
					if (!p.otherNames.empty())
					{
						detail += "  -  " + L("also known as") + " ";
						for (size_t k = 0; k < p.otherNames.size() && k < 3; ++k)
							detail += (k ? ", " : "") + p.otherNames[k];
					}
					entry(p.steamId, p.name, detail);
				}
			}
			else
			{
				const std::string ask = L("Search the database for") + " \"" + text + "\"";
				if (GhostButton(ask.c_str()))
					ReplayBrowser::Search(text);
				ImGui::SameLine();
				ImGui::AlignTextToFramePadding();
				ImGui::TextColored(kTextFaint, "%s", L("or press Enter. Lists every account that used a name like it.").c_str());
			}
		}
		else if (!friends)
			ImGui::TextColored(kTextFaint, "%s", L("Filtering by the name as typed.").c_str());
		ImGui::Dummy(ImVec2(0, 4));
		if (GhostButton(L("Close the list").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			done = true;
		return done;
	}

	// A character box you can type in: the list under it narrows as you type, Enter takes the
	// first match, an empty box is "any character".
	bool CharacterPicker(const char* id, int& character, char* text, size_t textSize, float width)
	{
		bool changed = false;
		ImGui::PushID(id);
		ImGui::SetNextItemWidth(width);
		const bool edited = ImGui::InputTextWithHint("##text", L("Any character").c_str(), text, textSize, ImGuiInputTextFlags_AutoSelectAll);
		const bool active = ImGui::IsItemActive();
		const bool entered = ImGui::IsItemDeactivatedAfterEdit();
		const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
		if (ImGui::IsItemActivated())
			ImGui::OpenPopup("##list");

		const std::string typed = Lower(text);
		std::vector<int> matches;
		for (int c = 0; c < getCharactersCount(); ++c)
		{
			const std::string name = Lower(CharName(c));
			if (typed.empty() || name.find(typed) != std::string::npos)
				matches.push_back(c);
		}
		// Names that start with what was typed come first.
		std::stable_sort(matches.begin(), matches.end(), [&](int a, int b) {
			return (Lower(CharName(a)).compare(0, typed.size(), typed) == 0) > (Lower(CharName(b)).compare(0, typed.size(), typed) == 0);
		});
		auto choose = [&](int c) {
			character = c;
			strncpy_s(text, textSize, c >= 0 ? CharName(c).c_str() : "", _TRUNCATE);
			changed = true;
		};
		if (edited && !text[0] && character >= 0)
			choose(-1);
		if (entered)
			choose(text[0] && !matches.empty() ? matches[0] : -1);

		// Under the box, or above it when that is where it fits (a box near the bottom of the
		// screen, like "The bot plays" when making a bot from a search).
		const float pickRowH = ImGui::GetTextLineHeight() * 1.7f;
		const float rowsH = (pickRowH + ImGui::GetStyle().ItemSpacing.y) * (float)(matches.size() + 1) + ImGui::GetStyle().WindowPadding.y * 2;
		const float wantH = (std::min)(380.0f, rowsH);
		const float display = ImGui::GetIO().DisplaySize.y;
		const float below = display - max.y - 8, above = min.y - 8;
		const bool up = below < wantH && above > below;
		const float maxH = (std::min)(380.0f, up ? above : below);
		if (up)
			ImGui::SetNextWindowPos(ImVec2(min.x, min.y - 2), ImGuiCond_Always, ImVec2(0, 1));
		else
			ImGui::SetNextWindowPos(ImVec2(min.x, max.y + 2));
		ImGui::SetNextWindowSizeConstraints(ImVec2(max.x - min.x, 0), ImVec2(max.x - min.x, (std::max)(80.0f, maxH)));
		ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through

		if (ImGui::BeginPopup("##list", ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings))
		{
			// It does not take focus (typing stays in the box), so nothing raises it: without
			// this it could be drawn under the database window, which is a modal.
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
			if (typed.empty() && ImGui::Selectable(L("Any character").c_str(), character < 0))
			{
				choose(-1);
				ImGui::CloseCurrentPopup();
			}
			for (int c : matches)
			{
				ImGui::PushID(c);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				const bool picked = ImGui::Selectable("##pick", character == c, 0, ImVec2(0, pickRowH));
				const float side = pickRowH;
				ImDrawList* listDraw = ImGui::GetWindowDrawList();
				CharacterIcon::Draw(listDraw, c, ImVec2(at.x, at.y), ImVec2(at.x + side, at.y + side), false);
				listDraw->AddText(ImVec2(at.x + side + 8.0f * LabUi::Em(), at.y + (pickRowH - ImGui::GetTextLineHeight()) * 0.5f),
					Col(character == c ? kText : kTextSoft), CharName(c).c_str());
				ImGui::PopID();
				if (picked)
				{
					choose(c);
					ImGui::CloseCurrentPopup();
				}
			}
			if (matches.empty())
				ImGui::TextColored(kTextFaint, "%s", L("No such character").c_str());
			if (entered || (!active && !ImGui::IsWindowFocused() && !ImGui::IsWindowHovered()))
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		// Left with something half typed: show what is actually chosen.
		if (!active && !ImGui::IsPopupOpen("##list") && Lower(text) != Lower(character >= 0 ? CharName(character) : std::string()))
			strncpy_s(text, textSize, character >= 0 ? CharName(character).c_str() : "", _TRUNCATE);
		ImGui::PopID();
		return changed;
	}
}

void ReplayBrowserWindow::Update()
{
	// Test commands (TestLink copies only): put a page or a dialog of this window on screen.
	static bool s_commands = false;
	if (!s_commands && TestLink::TestCopy())
	{
		s_commands = true;
		TestLink::RegisterCommand("rs.browser", [this](const std::string& args) {
			// "<page>": 0 overview, 1 players, 2 profile, 100 replays, 101 ghost bots
			m_page = args.empty() ? kPageReplays : atoi(args.c_str());
			m_windowOpen = true;
		});
		TestLink::RegisterCommand("rs.profile", [this](const std::string& args) {
			// "<steam id> [character]": a player's profile (character -1 or none: every character)
			unsigned long long steam = 0;
			int character = -1;
			if (sscanf_s(args.c_str(), "%llu %d", &steam, &character) < 1 || !steam)
				return;
			ReplayStatsView::OpenProfile(steam, character);
			m_page = ReplayStatsView::Page_Profile;
			m_windowOpen = true;
		});
		TestLink::RegisterCommand("rs.browserclose",[this](const std::string&) { m_windowOpen = false; });
		TestLink::RegisterCommand("rs.conntest", [this](const std::string&) {
			// "Test connection" pressed: the window, the test started and its results shown
			m_windowOpen = true;
			ConnectionTest::Start();
			m_connTestOpen = true;
		});
		TestLink::RegisterCommand("rs.datamodal", [this](const std::string& args) {
			// "confirm" / "leave": the save and leave questions of a bot's training replays
			if (args == "leave") m_dataAskLeave = true;
			else m_devDataConfirm = true;
		});
	}
	// A modal over everything: the game and the other windows are dimmed behind it.
	static bool s_dimSet = false;
	static ImVec4 s_previousDim;
	ImVec4& dim = ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg];
	// A bot's job window that started from here was closed: back to where it was left.
	if (!m_windowOpen)
	{
		WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
		if (ReplayAiWindow* ai = container ? container->GetWindow<ReplayAiWindow>(WindowType_ReplayAi) : nullptr)
			if (ai->TakeReopenDatabase())
			{
				m_windowOpen = true;
				m_page = kPageGhost;
			}
	}
	if (!m_windowOpen)
	{
		// Closed from outside the window (F1): take its modal off the popup stack too, or
		// the next opening finds it still "open" and the dim behind it stale.
		const ImGuiID popupId = ImGui::GetID(m_windowTitle.c_str());
		ImGuiContext& g = *GImGui;
		for (int i = 0; i < g.OpenPopupStack.Size; ++i)
			if (g.OpenPopupStack[i].PopupId == popupId)
			{
				ImGui::ClosePopupToLevel(i, false);
				break;
			}
		if (s_dimSet)
		{
			dim = s_previousDim;
			s_dimSet = false;
		}
		m_newestAsked = false;   // the next opening looks at the newest replays again
		return;
	}
	// This window is a modal too, so it shares ImGui's one popup slot with the start-up questions:
	// opened while one waits (the menu, a test command), the two evicted each other every frame and
	// neither was ever drawn. It stays open and waits its turn instead, and comes up the frame the
	// question is answered - as the update notifier and the bug report dialog do.
	if (WindowContainer* container = WindowManager::GetInstance().GetWindowContainer())
		if (container->ShouldDeferExclusivePopup(WindowType_ReplayBrowser))
		{
			if (s_dimSet)
			{
				dim = s_previousDim;
				s_dimSet = false;
			}
			return;
		}
	if (!s_dimSet)
	{
		s_previousDim = dim;
		s_dimSet = true;
	}
	dim = ImVec4(0.0f, 0.0f, 0.0f, 0.75f);
	const char* id = m_windowTitle.c_str();
	if (!ImGui::IsPopupOpen(id))
		ImGui::OpenPopup(id);
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float margin = display.x > 1400 ? 56.0f : 16.0f;
	ImGui::SetNextWindowSize(ImVec2(display.x - margin * 2, display.y - margin * 1.2f));
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleColor(ImGuiCol_PopupBg, kWindowBg);
	ImGui::PushStyleColor(ImGuiCol_Border, kLine);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28, 22));
	const bool shown = ImGui::BeginPopupModal(id, nullptr, m_windowFlags | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor(2);
	if (shown)
	{
		Seasonal::WindowBack();   // no-ops unless a seasonal look is on
		Draw();
		// the roof only: the corner hat would sit right next to the logo, which wears one (DrawHeader)
		Seasonal::WindowFront(false);
		if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !ImGui::IsAnyItemActive())
			m_windowOpen = false;
		if (!m_windowOpen)
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	else if (!ImGui::IsPopupOpen(id))
		m_windowOpen = false;
}

void ReplayBrowserWindow::Draw()
{
	const Theme theme;
	LabUi::PushFontPx(ImGui::GetFontSize() * kScale);
	// While this window is open, a replay database that is down is asked again every minute
	// (on a worker thread); when it goes down or comes back, the database tab searches again so
	// its list comes from the server in use (the backup search or the database).
	ReplayDb::KeepChecking();
	const int v2 = ReplayDb::V2State();
	if (v2 != -1)
	{
		if (m_dbKnownState != -1 && v2 != m_dbKnownState)
		{
			m_dbSearchAgain = true;
			LOG(1, "[ReplayBrowser] replay database %s: the database tab searches again\n", v2 ? "is back" : "is down");
		}
		m_dbKnownState = v2;
	}
	if (m_dbSearchAgain && m_page == kPageReplays && m_source == ReplayLibrary::Source_Database)
	{
		std::string why;
		if (ReplayLibrary::SearchAgain(why))
			m_dbSearchAgain = false;   // else a search is still running: next frame
	}
	DrawHeader();
	DrawPages();
	if (m_page == kPageReplays)
	{
		DrawTabs();
		DrawFilters();
		DrawList();
	}
	else if (m_page == kPageGhost)
	{
		WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
		if (ReplayAiWindow* ai = container ? container->GetWindow<ReplayAiWindow>(WindowType_ReplayAi) : nullptr)
		{
			if (ai->CreatingFromSearch() || (ai->ViewingTrainingData() && m_addMode))
				DrawGhostFromSearch(*ai);
			else if (ai->ViewingTrainingData())
			{
				if (ai->TakeAddFromSearch())
				{
					m_addMode = true;   // "Add replays > From a replay search": the search first
					m_makeError.clear();
				}
				else
					DrawTrainingData(*ai);
			}
			else
				ai->DrawGhostPage();
			// A build started: out of the way, so its progress window can be seen.
			if (ai->TakeBuildStarted())
			{
				m_windowOpen = false;
				ai->NoteDatabaseClosedForJob();
			}
		}
	}
	else
	{
		ReplayStatsView::Links links;
		links.showReplays = [this](const ReplayStatsView::ReplayQuery& query) { ShowReplays(query); };
		links.watched = [this]() {
			// Out of the way: the replay starts behind the menus (as Watch on a replay row).
			Close();
			if (IWindow* menu = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Main))
				menu->Close();
		};
		links.makeBot = [this](uint64_t steamId, int character) {
			WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
			if (ReplayAiWindow* ai = container ? container->GetWindow<ReplayAiWindow>(WindowType_ReplayAi) : nullptr)
			{
				const char* persona = g_interfaces.pSteamFriendsWrapper ? g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(steamId)) : nullptr;
				ai->BeginCreateFromPlayer(steamId, persona && persona[0] ? persona : std::to_string(steamId), character);
				m_page = kPageGhost;
				m_pageForced = true;
			}
		};
		m_pageForced = false;
		const int next = ReplayStatsView::Draw((ReplayStatsView::Page)m_page, links);
		if (m_page != kPageReplays && !m_pageForced)   // a link to the replays or bots wins over the page's own choice
			m_page = next;
	}
	DrawConnectionTest();
	ImGui::PopFont();
}

// "Test connection": every server the mod uses, whether it answered, one screenshot's worth.
void ReplayBrowserWindow::DrawConnectionTest()
{
	const char* id = "##conntest_dialog";
	if (m_connTestOpen)
	{
		ImGui::OpenPopup(id);
		m_connTestOpen = false;
	}
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float em = LabUi::Em();
	ImGui::SetNextWindowSize(ImVec2((std::min)(620.0f * em, display.x - 40), 0), ImGuiCond_Always);
	ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, display.y - 20));
	ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowBgAlpha(1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
	const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoScrollbar);
	ImGui::PopStyleVar(2);
	if (!open)
		return;
	namespace CT = ConnectionTest;
	const CT::Snapshot snap = CT::Get();
	int failed = 0;
	for (const CT::Row& row : snap.rows)
		failed += row.state == CT::State_Failed || row.state == CT::State_Skipped;
	const bool done = snap.done;
	const bool allGood = done && failed == 0;
	// the replay server down for everyone, not this player's connection: said plainly, no VPN advice
	const bool serverDown = CT::Judge(snap) == CT::Verdict_ServerDown;

	DialogTitle(LabUi::Icon_Refresh, L("Connection test"), Col(kAccent));
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float line = ImGui::GetTextLineHeight();
	const float right = ImGui::GetWindowContentRegionMax().x;
	// what and when, so a screenshot says it by itself
	ImGui::TextColored(kTextFaint, "%s", FormatText(L("BBCF Improvement Mod %s  -  tested %s").c_str(), MOD_VERSION, snap.when.c_str()).c_str());
	if (snap.simulated)
		ImGui::TextColored(kGold, "%s", L("(simulated failures: conntest_fail.txt)").c_str());
	ImGui::Dummy(ImVec2(0, 4.0f * em));

	// the verdict, big
	// still running: neutral (the accent is red in some looks, which would read as a failure)
	const ImVec4 tone = !done ? kTextSoft : allGood ? kGood : serverDown ? kGold : kBad;
	LabUi::BeginBanner("##conntest_verdict", Col(tone, !done ? 0.08f : 0.16f));
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float big = ImGui::GetFontSize() * 1.25f;
		const float r = big * 0.42f;
		const ImVec2 c(p.x + r + 2.0f * em, p.y + big * 0.5f + 1.0f * em);
		if (!done)
		{
			const float a0 = (float)ImGui::GetTime() * 6.0f;
			draw = ImGui::GetWindowDrawList();
			draw->PathArcTo(c, r, a0, a0 + 4.4f, 24);
			draw->PathStroke(Col(tone), ImDrawFlags_None, 2.5f * em);
		}
		else
		{
			draw = ImGui::GetWindowDrawList();
			draw->AddCircleFilled(c, r, Col(tone), 24);
			const ImU32 ink = Col(kWindowBg);
			if (allGood)
			{
				draw->PathLineTo(ImVec2(c.x - r * 0.45f, c.y + r * 0.02f));
				draw->PathLineTo(ImVec2(c.x - r * 0.1f, c.y + r * 0.38f));
				draw->PathLineTo(ImVec2(c.x + r * 0.5f, c.y - r * 0.35f));
				draw->PathStroke(ink, ImDrawFlags_None, 2.4f * em);
			}
			else
			{
				draw->AddLine(ImVec2(c.x - r * 0.38f, c.y - r * 0.38f), ImVec2(c.x + r * 0.38f, c.y + r * 0.38f), ink, 2.4f * em);
				draw->AddLine(ImVec2(c.x + r * 0.38f, c.y - r * 0.38f), ImVec2(c.x - r * 0.38f, c.y + r * 0.38f), ink, 2.4f * em);
			}
		}
		ImGui::SetCursorScreenPos(ImVec2(p.x + r * 2.0f + 12.0f * em, p.y + 1.0f * em));
		ImGui::BeginGroup();
		ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
		ImGui::TextColored(done ? tone : kText, "%s", (!done ? L("Testing your connection...") : allGood ? L("All good - everything answered")
			: serverDown ? L("The replay server is down right now")
			: L("Some services can't be reached from your connection")).c_str());
		ImGui::PopFont();
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(kTextSoft, "%s", (!done ? L("Each server gets up to 10 seconds. Nothing is sent or changed.")
			: allGood ? L("The replay database, uploads, downloads and updates all work from here.")
			: serverDown ? L("It's down for everyone, not just you: your connection is fine. It usually comes back on its own, so try again in a little while.")
			: L("If you're in a country that blocks these servers, a VPN may be needed, or the server may be down for everyone. Send a screenshot of this window to the mod's Discord.")).c_str());
		ImGui::PopTextWrapPos();
		ImGui::EndGroup();
	}
	LabUi::EndBanner();
	ImGui::Dummy(ImVec2(0, 4.0f * em));

	// one row per server: dot, name, the time or why not; below, what it is for (or the reason)
	LabUi::BeginCard("##conntest_rows", 0.0f, 0.0f, -1.0f, true);
	{
		draw = ImGui::GetWindowDrawList();
		const float subSize = ImGui::GetFontSize() * 0.86f;
		const float rowH = line + subSize + 10.0f * em;
		const float cardRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		for (int i = 0; i < CT::Check_Count; ++i)
		{
			const CT::Row& row = snap.rows[i];
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const float r = line * 0.3f;
			const ImVec2 c(p.x + r + 2.0f * em, p.y + line * 0.5f);
			switch (row.state)
			{
			case CT::State_Ok: draw->AddCircleFilled(c, r, Col(kGood), 16); break;
			case CT::State_Failed: draw->AddCircleFilled(c, r, Col(kBad), 16); break;
			case CT::State_Skipped: draw->AddCircle(c, r, Col(kTextFaint), 16, 1.5f * em); break;
			case CT::State_Running:
			{
				const float a0 = (float)ImGui::GetTime() * 6.0f + i;
				draw->PathArcTo(c, r, a0, a0 + 4.4f, 16);
				draw->PathStroke(Col(kTextSoft), ImDrawFlags_None, 2.0f * em);
				break;
			}
			default: draw->AddCircle(c, r, Col(kTextFaint, 0.5f), 16, 1.2f * em); break;
			}
			const float textX = p.x + r * 2.0f + 14.0f * em;
			// right: the time, or the state
			std::string result;
			ImVec4 resultCol = kTextSoft;
			switch (row.state)
			{
			case CT::State_Ok: result = FormatText(L("%d ms").c_str(), row.ms); resultCol = kGood; break;
			case CT::State_Failed: result = L("Failed"); resultCol = kBad; break;
			case CT::State_Skipped: result = L("Skipped"); resultCol = kTextFaint; break;
			case CT::State_Running: result = L("Testing..."); resultCol = kTextSoft; break;
			default: result = L("Waiting..."); resultCol = kTextFaint; break;
			}
			const float resultW = ImGui::CalcTextSize(result.c_str()).x;
			draw->AddText(ImVec2(cardRight - resultW, p.y), Col(resultCol), result.c_str());
			LabUi::TextEllipsis(draw, ImVec2(textX, p.y), cardRight - resultW - 10.0f * em, L(CT::CheckName((CT::Check)i)).c_str(), Col(kText));
			const bool showReason = row.state == CT::State_Failed || row.state == CT::State_Skipped;
			const std::string sub = showReason ? CT::ReasonText(row, true, (CT::Check)i) : L(CT::CheckWhat((CT::Check)i));
			ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.86f);
			LabUi::TextEllipsis(draw, ImVec2(textX, p.y + line + 1.0f * em), cardRight,
				sub.c_str(), Col(showReason && row.state == CT::State_Failed ? kBad : kTextFaint));
			ImGui::PopFont();
			ImGui::Dummy(ImVec2(cardRight - p.x, rowH - ImGui::GetStyle().ItemSpacing.y));
			if (showReason)
				LabUi::RowTip(("##conntest_tip" + std::to_string(i)).c_str(), p, rowH, L(CT::CheckWhat((CT::Check)i)).c_str());
			if (i + 1 < CT::Check_Count)
			{
				const float ly = p.y + rowH - ImGui::GetStyle().ItemSpacing.y * 0.5f - 3.0f * em;
				draw->AddLine(ImVec2(textX, ly), ImVec2(cardRight, ly), Col(kLine, 0.6f), 1.0f);
			}
		}
	}
	LabUi::EndCard();
	ImGui::Dummy(ImVec2(0, 6.0f * em));

	// Copy results, Test again, Close
	const std::string copy = L("Copy results"), again = L("Test again"), close = L("Close");
	const float padX = ImGui::GetStyle().FramePadding.x * 2, gapB = 6.0f * em;
	const float w1 = ImGui::CalcTextSize(copy.c_str()).x + padX, w2 = ImGui::CalcTextSize(again.c_str()).x + padX, w3 = ImGui::CalcTextSize(close.c_str()).x + padX;
	if (!m_connTestNotice.empty() && ImGui::GetTime() < m_connTestNoticeUntil)
	{
		ImGui::AlignTextToFramePadding();
		ImGui::TextColored(kGood, "%s", m_connTestNotice.c_str());
		ImGui::SameLine();
	}
	ImGui::SetCursorPosX(right - w1 - w2 - w3 - gapB * 2);
	if (LabUi::Button((copy + "##conntest_copy").c_str(), false, !done))
	{
		ImGui::SetClipboardText(CT::ResultsText().c_str());
		m_connTestNotice = L("Copied");
		m_connTestNoticeUntil = ImGui::GetTime() + 2.5;
	}
	ImGui::SameLine(0, gapB);
	if (LabUi::Button((again + "##conntest_again").c_str(), false, !done))
		CT::Start();
	ImGui::SameLine(0, gapB);
	if (LabUi::Button((close + "##conntest_close").c_str(), true) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		ImGui::CloseCurrentPopup();
	ImGui::EndPopup();
}

// The pages along the top, as a website's navigation: plain words, the current one underlined.
void ReplayBrowserWindow::DrawPages()
{
	const int stats = ReplayStatsView::Available();
	if (m_page < 0)
		m_page = stats == 1 ? ReplayStatsView::Page_Overview : stats == 0 ? kPageReplays : -1;
	if (m_page < 0)
		m_page = ReplayStatsView::Page_Overview;   // still asking: the overview shows "Loading"
	if (stats == 0 && m_page != kPageReplays && m_page != kPageGhost)
		m_page = kPageReplays;
	struct Tab { int page; std::string label; };
	std::vector<Tab> tabs;
	if (stats != 0)
	{
		tabs.push_back({ ReplayStatsView::Page_Overview, L("Overview") });
		tabs.push_back({ ReplayStatsView::Page_Players, L("Players") });
	}
	tabs.push_back({ kPageReplays, L("Replays") });
	tabs.push_back({ kPageGhost, L("Ghost Bots") });
	ImDrawList* draw = ImGui::GetWindowDrawList();
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
	for (size_t i = 0; i < tabs.size(); ++i)
	{
		if (i)
			ImGui::SameLine(0, 28);
		const bool current = m_page == tabs[i].page || (tabs[i].page == ReplayStatsView::Page_Players && m_page == ReplayStatsView::Page_Profile);
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const ImVec2 size = ImGui::CalcTextSize(tabs[i].label.c_str());
		ImGui::PushID((int)i);
		if (ImGui::InvisibleButton("page", ImVec2(size.x, size.y + 10)))
			m_page = tabs[i].page;
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();
		draw->AddText(at, Col(current ? kText : hovered ? kTextSoft : kTextFaint), tabs[i].label.c_str());
		if (current)
			draw->AddRectFilled(ImVec2(at.x, at.y + size.y + 5), ImVec2(at.x + size.x, at.y + size.y + 8), Col(kAccent), 2.0f);
	}
	ImGui::PopFont();
	const ImVec2 p = ImGui::GetCursorScreenPos();
	draw->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), Col(kLine));
	ImGui::Dummy(ImVec2(0, 8));
}

// A link from the statistics: the replay page, online database, with only these filters.
void ReplayBrowserWindow::OpenGhostBots()
{
	m_page = kPageGhost;
	Open();
}

void ReplayBrowserWindow::OpenProfileOf(uint64_t steamId, int character)
{
	ReplayStatsView::OpenProfile(steamId, character);
	m_page = ReplayStatsView::Page_Profile;
	m_pageForced = true;
	Open();
}

void ReplayBrowserWindow::OpenReplaysOf(const ReplayStatsView::ReplayQuery& query)
{
	ShowReplays(query);
	m_pageForced = true;
	Open();
}

void ReplayBrowserWindow::OpenMakeBot(uint64_t steamId, const std::string& name, int character)
{
	WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
	ReplayAiWindow* ai = container ? container->GetWindow<ReplayAiWindow>(WindowType_ReplayAi) : nullptr;
	if (!ai)
		return;
	ai->BeginCreateFromPlayer(steamId, name, character);
	m_page = kPageGhost;
	m_pageForced = true;
	Open();
}

void ReplayBrowserWindow::ShowReplays(const ReplayStatsView::ReplayQuery& q)
{
	m_source = ReplayLibrary::Source_Database;
	m_page = kPageReplays;
	m_steamA = q.steam;
	m_steamB = q.opponentSteam;
	m_player[0] = m_playerB[0] = 0;
	if (q.opponentSteam)
	{
		// the other player of a pair (the overview's rivalries): their name in the box, the Steam ID as the filter
		if (!q.opponentName.empty())
			strncpy_s(m_playerB, q.opponentName.c_str(), _TRUNCATE);
		else
			sprintf_s(m_playerB, "%llu", (unsigned long long)q.opponentSteam);
	}
	if (q.steam)
	{
		// The box shows their name (Steam's, else the Steam ID); the filter is the Steam ID.
		const char* persona = g_interfaces.pSteamFriendsWrapper ? g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(q.steam)) : nullptr;
		if (!q.name.empty())
			strncpy_s(m_player, q.name.c_str(), _TRUNCATE);
		else if (persona && persona[0] && strcmp(persona, "[unknown]") != 0)
			strncpy_s(m_player, persona, _TRUNCATE);
		else
			sprintf_s(m_player, "%llu", (unsigned long long)q.steam);
	}
	m_charA = q.character;
	m_charB = q.opponent;
	strncpy_s(m_charAText, q.character >= 0 ? CharName(q.character).c_str() : "", _TRUNCATE);
	strncpy_s(m_charBText, q.opponent >= 0 ? CharName(q.opponent).c_str() : "", _TRUNCATE);
	m_winner = 0;
	m_minLevelA = q.minRank;
	m_minLevelB = 0;
	m_sort = q.newestUpload ? 4 : 0;
	m_dateFrom[0] = m_dateTo[0] = 0;
	m_upFrom[0] = m_upTo[0] = 0;
	m_stage = m_netplay = m_rounds = m_roundTime = m_stylish = -1;
	m_recorder[0] = 0;
	if (q.dateFrom)
		sprintf_s(m_dateFrom, "%04d-%02d-%02d", q.dateFrom / 10000, q.dateFrom / 100 % 100, q.dateFrom % 100);
	if (q.dateTo)
		sprintf_s(m_dateTo, "%04d-%02d-%02d", q.dateTo / 10000, q.dateTo / 100 % 100, q.dateTo % 100);
	m_playerList = 0;
	m_filtersChanged = true;
	m_searchPending = true;   // DrawFilters runs it with every filter, as soon as the database takes it
	m_newestAsked = true;
}

// The website's top bar (index.html of the replay server): its logo, "BBCF Improvement Mod" in
// bold italic over "REPLAY DATABASE", the look's centrepiece in the free space between, and on
// the right what the site's buttons are here: uploading my replays, the website, close. The
// pages (DrawPages) sit under it as the site's tabs do.
void ReplayBrowserWindow::DrawHeader()
{
	const float em = LabUi::Em();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float fs = ImGui::GetFontSize();
	const float mark = fs * 3.7f;   // the logo's height (the site: 96 px over 15 px text, at this window's scale)
	const ImVec2 top = ImGui::GetCursorScreenPos();
	float titleEnd = top.x;
	{
		// the site's top bar: the accent fading out from the window's top edge
		ImGuiWindow* win = ImGui::GetCurrentWindow();
		const ImVec2 a = win->Pos, z(win->Pos.x + win->Size.x, top.y + mark + 6.0f * em);
		draw->AddRectFilledMultiColor(a, z, Col(kAccent, 0.10f), Col(kAccent, 0.10f), Col(kAccent, 0.0f), Col(kAccent, 0.0f));

		float x = top.x;
		const Branding::Logo& logo = Branding::ReplayDbLogo();
		if (logo.IsValid())
		{
			const float lw = mark * logo.Aspect();
			// the site's glow behind it (drop-shadow in the accent)
			for (int k = 3; k >= 1; --k)
				draw->AddRectFilled(ImVec2(x + lw * 0.2f - k * 4.0f, top.y + mark * 0.25f - k * 3.0f), ImVec2(x + lw * 0.8f + k * 4.0f, top.y + mark * 0.85f + k * 3.0f),
					Col(kAccent, 0.035f), mark * 0.4f);
			draw->AddImage(logo.texture, ImVec2(x, top.y), ImVec2(x + lw, top.y + mark), logo.uv0, logo.uv1);
			// the look's hat on the logo's circle (the website's logo wears the same); it rises
			// above the window's top edge, as the corner hat of the other windows does
			draw->PushClipRectFullScreen();
			Seasonal::HatOnLogo(draw, ImVec2(x, top.y), ImVec2(x + lw, top.y + mark));
			draw->PopClipRect();
			x += lw + fs * 0.9f;
		}
		// "BBCF Improvement Mod": bold (drawn twice, a pixel apart) and italic (the glyphs leant),
		// from white through a pale tint of the accent to the accent, as the site's title
		ImFont* font = ImGui::GetFont();
		const char* title = "BBCF Improvement Mod";
		const float ts = fs * 1.62f;
		const ImVec2 tsz = font->CalcTextSizeA(ts, FLT_MAX, 0.0f, title);
		const float ty = top.y + mark * 0.5f - tsz.y * 0.92f;
		const int v0 = draw->VtxBuffer.Size;
		draw->AddText(font, ts, ImVec2(x, ty), IM_COL32_WHITE, title);
		draw->AddText(font, ts, ImVec2(x + 1.0f, ty), IM_COL32_WHITE, title);
		const int v1 = draw->VtxBuffer.Size;
		const ImVec4 hi = kAccentHover;
		const ImVec4 pale(0.8f + hi.x * 0.2f, 0.85f + hi.y * 0.15f, 0.85f + hi.z * 0.15f, 1.0f);
		for (int i = v0; i < v1; ++i)
		{
			ImDrawVert& v = draw->VtxBuffer[i];
			v.pos.x += (ty + tsz.y - v.pos.y) * 0.2f;
			const float t = (std::max)(0.0f, (std::min)(1.0f, (v.pos.x - x) / (tsz.x + 1)));
			const ImVec4 a2 = t < 0.45f ? ImVec4(1, 1, 1, 1) : pale, b2 = t < 0.45f ? pale : hi;
			const float k = t < 0.45f ? t / 0.45f : (t - 0.45f) / 0.55f;
			const ImU32 c = ImGui::GetColorU32(ImVec4(a2.x + (b2.x - a2.x) * k, a2.y + (b2.y - a2.y) * k, a2.z + (b2.z - a2.z) * k, 1.0f));
			v.col = (c & ~IM_COL32_A_MASK) | (v.col & IM_COL32_A_MASK);
		}
		// "REPLAY DATABASE", spaced out in capitals
		std::string sub = L("Replay Database");
		for (char& ch : sub)
			if ((unsigned char)ch < 0x80)
				ch = (char)toupper((unsigned char)ch);
		const float ss = fs * 0.74f, spacing = ss * 0.32f;
		float sx = x + 2.0f;
		const float sy = ty + tsz.y + fs * 0.25f;
		for (const char* s = sub.c_str(); *s;)
		{
			unsigned int cp = 0;
			const int len = ImTextCharFromUtf8(&cp, s, nullptr);
			if (len <= 0)
				break;
			const std::string one(s, s + len);
			draw->AddText(font, ss, ImVec2(sx, sy), Col(kAccentHover), one.c_str());
			sx += font->CalcTextSizeA(ss, FLT_MAX, 0.0f, one.c_str()).x + spacing;
			s += len;
		}
		titleEnd = (std::max)(x + tsz.x + tsz.y * 0.2f, sx);
		ImGui::Dummy(ImVec2(titleEnd - top.x, mark));
	}

	// Right side: uploading my replays (a switch, its words kept so it is plain whether it is on),
	// then icon buttons with tooltips - my profile, the connection test, the database's website -
	// and close (an x). Icons keep the row short enough for the title and the look's centrepiece.
	const std::string uploads = L("Upload my replays");
	const float h = ImGui::GetFrameHeight();
	const float closeW = h;
	const float gap = 16.0f * em;
	const float iconGap = 6.0f * em;
	const float right = ImGui::GetWindowContentRegionMax().x;
	const float iconsW = h * 3 + iconGap * 2;
	// when its words would run into the title (a big Mod GUI scale), the switch keeps an upload
	// icon in front of it instead, and its name moves into the tooltip
	const float uploadIconW = h * 0.8f;
	float uploadsW = 34.0f * em + 8.0f * em + ImGui::CalcTextSize(uploads.c_str()).x;
	const bool uploadsCompact = right - closeW - iconsW - uploadsW - gap * 2 < titleEnd - ImGui::GetWindowPos().x + gap;
	if (uploadsCompact)
		uploadsW = uploadIconW + 4.0f * em + 34.0f * em;
	const float y = ImGui::GetCursorStartPos().y + (mark - h) * 0.5f - fs * 0.45f;
	// the look's centrepiece (tree, egg basket, cake, pumpkins) in the space between, as the site's
	{
		const float x0 = titleEnd + fs, x1 = ImGui::GetWindowPos().x + right - closeW - iconsW - uploadsW - gap * 3;
		if (Seasonal::Active() && x1 - x0 > mark * 1.6f)
			Seasonal::DrawCentrepiece(draw, Seasonal::Current(), ImVec2((x0 + x1) * 0.5f, top.y + mark + 2.0f * em), mark * 1.12f);
	}
	ImGui::SameLine(right - closeW - iconsW - uploadsW - gap * 2);
	ImGui::SetCursorPosY(y);
	{
		// The same setting the first-run question and the settings ask about (UploadReplayData).
		bool on = Settings::settingsIni.uploadReplayData == 1;
		ImGui::BeginGroup();
		bool changed = false;
		if (uploadsCompact)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImGui::Dummy(ImVec2(uploadIconW, h));
			LabUi::DrawIcon(draw, LabUi::Icon_Upload, ImVec2(p.x + uploadIconW * 0.5f, p.y + h * 0.5f), (std::min)(16.0f * em, h * 0.62f),
				on ? LabUi::Text() : LabUi::Faint());
			ImGui::SameLine(0, 4.0f * em);
			ImGui::SetCursorPosY(y);
			changed = LabUi::Switch("##uploads", &on);
		}
		else
			changed = SwitchLabel("##uploads", uploads, &on);
		if (changed)
		{
			Settings::changeSetting("UploadReplayData", std::to_string(on ? 1 : 0));
			Settings::settingsIni.uploadReplayData = on ? 1 : 0;
			g_modVals.uploadReplayData = on ? 1 : 0;
		}
		ImGui::EndGroup();
		const std::string uploadsTip = L("Sends the replays of your online matches to the community replay database, so they can be searched, watched and learned from here. A match is not sent when your opponent turned this off.");
		LabUi::ItemTip((uploadsCompact ? uploads + "\n" + uploadsTip : uploadsTip).c_str());
	}
	// an icon button's tooltip: its name, then what it does
	auto tip = [](const std::string& name, const std::string& what) {
		LabUi::ItemTip((name + "\n" + what).c_str());
	};
	ImGui::SameLine(0, gap);
	ImGui::SetCursorPosY(y);
	{
		// my own page among the Players: the same profile a click on a player opens (the
		// "nothing on the database" state when I have no replays there)
		const uint64_t me = g_interfaces.pSteamUserWrapper ? g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64() : 0;
		if (LabUi::IconButton("##myprofile", LabUi::Icon_Person, h, LabUi::Text(), nullptr, true, me == 0))
		{
			ReplayStatsView::OpenProfile(me, -1);
			m_page = ReplayStatsView::Page_Profile;
			m_pageForced = true;
			LOG(1, "[ReplayBrowser] My profile: opening %llu\n", (unsigned long long)me);
		}
		tip(L("My profile"), L("Your own page on the replay database: your characters, ranks, matchups and replays, the same page a click on a player in Players opens."));
	}
	ImGui::SameLine(0, iconGap);
	ImGui::SetCursorPosY(y);
	if (LabUi::IconButton("##conntest", LabUi::Icon_Refresh, h, LabUi::Text(), nullptr))
	{
		ConnectionTest::Start();
		m_connTestOpen = true;
	}
	tip(L("Test connection"), L("Checks that every server the mod uses answers from your connection (the replay database, its uploads and downloads, the update check, the game's own server). Nothing is sent or changed."));
	ImGui::SameLine(0, iconGap);
	ImGui::SetCursorPosY(y);
	// the site's "Download the mod" place: filled with the accent
	bool siteClicked = false;
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		siteClicked = ImGui::InvisibleButton("##site", ImVec2(h, h));
		draw->AddRectFilled(p, ImVec2(p.x + h, p.y + h), Col(ImGui::IsItemHovered() ? kAccentHover : kAccent), 5.0f * em);
		LabUi::DrawIcon(draw, LabUi::Icon_OpenOut, ImVec2(p.x + h * 0.5f, p.y + h * 0.5f), (std::min)(16.0f * em, h * 0.62f), Col(DbTheme::P().accentText));
	}
	if (siteClicked)
	{
		LOG(1, "[ReplayBrowser] Open the website\n");
		ShellExecuteW(nullptr, L"open", ReplayDb::WebsiteUrl().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}
	tip(L("Open the website"), L("The community replay database's own page, in your web browser"));
	ImGui::SameLine(0, gap);
	ImGui::SetCursorPosY(y);
	if (LabUi::IconButton("##close", LabUi::Icon_Close, closeW, LabUi::Soft(), L("Close").c_str(), false))
		m_windowOpen = false;
	{
		// the site's credits line under its buttons
		const std::string credits = L("Page by HaiKamDesu  -  Hosted by libreoffice");
		LabUi::PushFontPx(fs * 0.82f);
		const ImVec2 cs = ImGui::CalcTextSize(credits.c_str());
		// left out when it would run into the title
		if (ImGui::GetWindowPos().x + right - cs.x > titleEnd + gap)
			draw->AddText(ImVec2(ImGui::GetWindowPos().x + right - cs.x, ImGui::GetWindowPos().y + y + h + fs * 0.45f - ImGui::GetScrollY()), Col(kTextFaint), credits.c_str());
		ImGui::PopFont();
	}
	ImGui::SetCursorPosY(ImGui::GetCursorStartPos().y + mark + 8.0f * em);
}

// ---- Ghost bot from a replay search -----------------------------------------------------------

// The search's own words for a bot's name: "Leader+ Ragna vs Kokonoe", "Heythan's Ragna".
std::string ReplayBrowserWindow::SuggestedBotName(int character) const
{
	const bool learnB = m_charB == character && m_charA != character;
	const int rank = learnB ? m_minLevelB : m_minLevelA;
	const char* player = learnB ? m_playerB : m_player;
	const bool hasPlayer = learnB ? (m_steamB || m_playerB[0]) : (m_steamA || m_player[0]);
	std::string name;
	if (rank > 0)
		name += std::string(ReplayStatsView::RankName(rank)) + "+ ";
	if (hasPlayer && player[0])
		name += std::string(player) + "'s ";
	name += CharName(character);
	const int other = learnB ? m_charA : m_charB;
	if (other >= 0)
		name += " " + L("vs") + " " + CharName(other);
	return name;
}

BotList::Criteria ReplayBrowserWindow::SearchCriteria() const
{
	BotList::Criteria c;
	c.characterA = m_charA;
	c.characterB = m_charB;
	c.player = m_steamA ? std::string() : m_player;
	c.playerB = m_steamB ? std::string() : m_playerB;
	c.steamA = m_steamA;
	c.steamB = m_steamB;
	c.winner = m_winner;
	c.minLevelA = m_minLevelA;
	c.minLevelB = m_minLevelB;
	c.dateFrom = DateKeyOf(m_dateFrom);
	c.dateTo = DateKeyOf(m_dateTo);
	c.sort = SortShown() == 1 ? 1 : SortShown() == 4 ? 2 : 0;
	return c;
}

void ReplayBrowserWindow::DrawGhostFromSearch(ReplayAiWindow& ai)
{
	ImGui::PushStyleColor(ImGuiCol_Button, kField);
	if (BackButton("##back", m_addMode ? L("Back to its training replays") : L("Back to my bots")))
	{
		BotList::CancelListing();
		if (m_addMode)
			m_addMode = false;
		else
			ai.EndCreate();
	}
	ImGui::PopStyleColor();
	ImGui::SameLine(0, 16);
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.25f);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted((m_addMode ? FormatText(L("Add replays to %s").c_str(), ai.DataTitle().c_str()) : L("Create a ghost bot from a replay search")).c_str());
	ImGui::PopFont();
	ImGui::TextColored(kTextFaint, "%s", (m_addMode
		? L("Filter until the list is the replays to add: every page of the search counts. The bot learns its own character's side of each.")
		: L("Filter until the list is the replays you want the bot to learn from: every page of the search counts, not just the one on screen. Then choose the character it plays below.")).c_str());
	ImGui::Dummy(ImVec2(0, 4));
	m_pickMode = true;
	m_ghost = &ai;
	DrawTabs();
	DrawFilters();
	DrawList();
	m_pickMode = false;
	m_ghost = nullptr;
}

// The bottom of the "from a replay search" screen: which character, its name, how many, Make.
void ReplayBrowserWindow::DrawMakePanel(const ReplayLibrary::Listing& listing)
{
	const ImVec2 top = ImGui::GetCursorScreenPos();
	ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 14));
	ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
	ImGui::BeginChild("##make_panel", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders);
	const bool database = m_source == ReplayLibrary::Source_Database;
	if (m_addMode && m_ghost)
	{
		m_makeCharacter = m_ghost->DataCharacter();   // the bot's own: fixed
		m_makeCharFromSearch = false;
		m_makeNameEdited = true;
		strncpy_s(m_makeName, m_ghost->DataTitle().c_str(), _TRUNCATE);
	}
	// The character: the search's own when it names one.
	else if (m_makeCharacter < 0 || (m_makeCharFromSearch && m_makeCharacter != (m_charA >= 0 ? m_charA : m_charB)))
	{
		m_makeCharacter = m_charA >= 0 ? m_charA : m_charB;
		m_makeCharFromSearch = true;
		m_makeNameEdited = false;
	}
	if (!m_makeNameEdited && m_makeCharacter >= 0)
		strncpy_s(m_makeName, SuggestedBotName(m_makeCharacter).c_str(), _TRUNCATE);

	// How many replays the search has, and how many the bot takes.
	const int found = database ? (listing.matches >= 0 ? listing.matches : 0) : (int)m_rows.size();
	const int cap = database ? 5000 : 10000;
	if (m_makeCount <= 0)
		m_makeCount = 1000;
	auto caption = [](const std::string& t) {
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		ImGui::TextColored(kTextFaint, "%s", t.c_str());
		ImGui::PopFont();
	};
	const float fieldH = ImGui::GetFrameHeight();
	// Every field's caption on one line: each group starts at the same height (a group begun
	// after SameLine would inherit the previous control's text baseline).
	const float rowY = ImGui::GetCursorPosY();
	auto field = [&]() {
		ImGui::SetCursorPosY(rowY);
		ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0;
		ImGui::BeginGroup();
	};
	field();
	caption(L("THE BOT PLAYS"));
	int picked = m_makeCharacter;
	if (m_addMode)
		ImGui::BeginDisabled();
	if (CharacterPicker("##make_char", picked, m_makeCharText, sizeof(m_makeCharText), 200))
	{
		m_makeCharacter = picked;
		m_makeCharFromSearch = false;
		m_makeNameEdited = false;
	}
	if (!ImGui::IsItemActive() && m_makeCharacter >= 0 && Lower(m_makeCharText) != Lower(CharName(m_makeCharacter)))
		strncpy_s(m_makeCharText, CharName(m_makeCharacter).c_str(), _TRUNCATE);
	if (m_addMode)
		ImGui::EndDisabled();
	ImGui::EndGroup();
	ImGui::SameLine(0, 18);
	field();
	caption(L("LEARNS FROM"));
	ImGui::SetNextItemWidth(130);
	ImGui::InputInt("##make_count", &m_makeCount, 100, 1000);
	m_makeCount = (std::max)(1, (std::min)(m_makeCount, cap));
	ImGui::SameLine(0, 8);
	ImGui::AlignTextToFramePadding();
	const int uses = (std::min)(m_makeCount, found);
	ImGui::TextColored(kTextSoft, "%s", (found > 0 ? FormatText(L("replays (the first %s of %s found)").c_str(), FormatText("%d", uses).c_str(),
		found >= 10000 && database ? "10,000+" : FormatText("%d", found).c_str()) : L("replays")).c_str());
	ImGui::EndGroup();

	// The button, right-aligned on the same row, and what is going on under it.
	const BotList::Status ls = BotList::GetStatus();
	const std::string make = ls.running ? L("Listing the replays...") : m_addMode ? FormatText(L("Add %d replays").c_str(), uses)
		: FormatText(L("Use these replays (%d replays)").c_str(), uses);
	const float mw = ImGui::CalcTextSize(make.c_str()).x + 48;
	ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - mw);
	field();
	caption(" ");
	std::string whyNot;
	const bool canStart = BotBuilder::CanStartHere(whyNot);
	const bool ready = m_makeCharacter >= 0 && uses > 0 && !ls.running && !BotBuilder::Busy() && (canStart || m_addMode);
	if (!ready)
		ImGui::BeginDisabled();
	if (PrimaryButton(make.c_str(), ImVec2(mw, fieldH)))
	{
		m_makeError.clear();
		if (database)
		{
			if (!BotList::StartListing(SearchCriteria(), m_makeCharacter, m_makeCount, m_makeError))
				m_makeError = L(m_makeError.c_str());
			m_makeWaiting = true;
		}
		else
		{
			// Replays of this PC: the rows on screen are the whole search.
			std::vector<BotList::Pick> picks;
			const auto items = ReplayLibrary::Get(m_source);
			const BotList::Criteria c = SearchCriteria();
			for (const Row& r : m_rows)
			{
				if ((int)picks.size() >= m_makeCount)
					break;
				const ReplayLibrary::Item& it = items->items[r.item];
				const int level[2] = { it.level[0], it.level[1] };
				const int side = BotList::SideFor(c, m_makeCharacter, it.steam, it.name, it.character, level);
				if (side < 0)
					continue;
				BotList::Pick p;
				p.id = BotList::CacheLocalFile(it.path);
				if (p.id.empty())
					continue;
				p.side = side;
				p.winner = it.winner;
				p.character[0] = it.character[0];
				p.character[1] = it.character[1];
				picks.push_back(p);
			}
			StartGhostBuild(picks);
		}
	}
	if (!ready)
	{
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", (m_makeCharacter < 0 ? L("Choose the character the bot plays.")
				: uses <= 0 ? L("The search found no replays.")
				: BotBuilder::Busy() ? L("A bot is being built already.")
				: !canStart ? L("To make a bot:") + " " + whyNot : std::string()).c_str());
	}
	ImGui::EndGroup();
	// Listing done: the build starts. (Its status read now, not the one from before the click.)
	if (m_makeWaiting)
	{
		const BotList::Status now = BotList::GetStatus();
		if (!now.running)
		{
			m_makeWaiting = false;
			if (now.finished && !now.picks.empty())
				StartGhostBuild(now.picks);
			else
				m_makeError = now.error.empty() ? L("The listing was stopped.") : now.error;
			BotList::ClearStatus();
		}
	}
	if (ls.running)
	{
		ImGui::TextColored(kAccent, "%s", FormatText(L("Listing the replays of the search: %d so far...").c_str(), ls.listed).c_str());
		ImGui::SameLine();
		if (GhostButton(L("Stop").c_str()))
			BotList::CancelListing();
	}
	else if (!m_makeError.empty())
		ImGui::TextColored(kBad, "%s", m_makeError.c_str());
	else
		ImGui::TextColored(kTextFaint, "%s", (m_makeCharacter >= 0 && m_charA >= 0 && m_charB >= 0 && m_makeCharacter == m_charB && m_charA != m_charB
			? L("The bot learns the opponent's side of each replay (it plays their character).")
			: L("The bot learns the side of each replay that fits the first player, character and rank of the search.")).c_str());
	ImGui::EndChild();
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor();
	m_makePanelH = ImGui::GetCursorScreenPos().y - top.y + 4;
}

void ReplayBrowserWindow::StartGhostBuild(const std::vector<BotList::Pick>& picks)
{
	if (picks.empty())
	{
		m_makeError = L("None of these replays has the bot's character on the side the search describes.");
		return;
	}
	if (m_addMode)
	{
		// Adding to a bot: kept as a change of its training replays until it is saved.
		std::set<std::string> have;
		for (const BotList::Pick& p : m_addPicks)
			have.insert(p.id);
		if (const auto listing = ReplayLibrary::Get(ReplayLibrary::Source_Bot))
			for (const ReplayLibrary::Item& it : listing->items)
				have.insert(it.fileName);
		int added = 0;
		for (const BotList::Pick& p : picks)
			if (have.insert(p.id).second)
			{
				m_addPicks.push_back(p);
				++added;
			}
		m_dataNotice = added ? FormatText(L("%d replays will be added when you save.").c_str(), added) : L("The bot already learned from all of those.");
		m_addMode = false;
		return;
	}
	// The replays are chosen: on to "Configure your bot", which builds with what it names.
	if (!m_ghost)
		return;
	m_searchPicks = picks;
	const int character = m_makeCharacter;
	m_ghost->BeginConfigureFromSearch(character, (int)picks.size(), SuggestedBotName(character),
		[this, character](const std::string& name, std::string& error) -> uint64_t {
			const uint64_t key = BotList::NewKey(character);
			std::string why;
			if (!key || !BotList::WriteList(key, character, name, m_searchPicks, why))
			{
				error = why.empty() ? L("Could not make the bot's folder.") : L(why.c_str());
				return 0;
			}
			BotBuilder::Request request;
			request.steamId = key;
			request.playerName = name;
			request.character = character;
			request.replayCount = (int)m_searchPicks.size();
			if (!BotBuilder::Start(request, why))
			{
				error = L(why.c_str());
				return 0;
			}
			BotPipeline::FollowBuild(key, character);   // then trained, tested and scored
			m_searchPicks.clear();
			m_makeNameEdited = false;
			m_makeCharacter = -1;
			return key;
		});
}

// ---- a bot's training replays -----------------------------------------------------------------

void ReplayBrowserWindow::DrawTrainingData(ReplayAiWindow& ai)
{
	// A bot opened (again): read what it learned from - on the background I/O thread. Read here,
	// frames.bin's thousands of segment headers froze the game for seconds on a hard drive
	// (online: the match stalls and the room drops the player; 2026-11-22).
	if (m_dataSteam != ai.DataSteam() || m_dataCharacter != ai.DataCharacter() || m_dataReload)
	{
		const bool sameBot = m_dataSteam == ai.DataSteam() && m_dataCharacter == ai.DataCharacter();
		m_dataSteam = ai.DataSteam();
		m_dataCharacter = ai.DataCharacter();
		m_dataReload = false;
		m_dataSameBot = sameBot;
		auto pending = std::make_shared<PendingRecorded>();
		m_dataPending = pending;
		const uint64_t steam = m_dataSteam;
		const int character = m_dataCharacter;
		BackgroundIo::Post([pending, steam, character]() {
			std::vector<ReplayLibrary::BotReplay> recorded;   // its training cache: one small file once made
			ReplayLibrary::ReadBotReplays(steam, character, recorded);
			std::lock_guard<std::mutex> lock(pending->mutex);
			pending->recorded.swap(recorded);
			pending->ready = true;
		}, true);
	}
	if (m_dataPending)
	{
		std::vector<ReplayLibrary::BotReplay> recorded;
		const std::shared_ptr<PendingRecorded> pending = m_dataPending;   // alive while locked, whatever happens to the member
		{
			std::lock_guard<std::mutex> lock(pending->mutex);
			if (!pending->ready)
			{
				ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.65f, 1), "%s", L("Reading what it learned from...").c_str());
				if (BackButton("##back", L("Back to my bots")))
				{
					m_dataPending.reset();
					ai.EndTrainingData();
				}
				return;
			}
			recorded.swap(pending->recorded);
		}
		m_dataPending.reset();
		const bool sameBot = m_dataSameBot;
		m_dataFrames = 0;
		for (const ReplayLibrary::BotReplay& r : recorded)
			m_dataFrames += r.frames;
		ReplayLibrary::ShowBotReplays(recorded, m_dataCharacter);
		m_removeIds.clear();
		m_addPicks.clear();
		if (!sameBot)
			m_dataNotice.clear();   // "Saved: ..." stays when it is the same bot read again
		m_filtersChanged = true;
	}
	const auto listing = ReplayLibrary::Get(ReplayLibrary::Source_Bot);
	const int removing = (int)m_removeIds.size(), adding = (int)m_addPicks.size();
	const bool changed = removing || adding;

	// Header: back, the bot, its two views.
	if (BackButton("##back", L("Back to my bots")))
	{
		if (changed)
			m_dataAskLeave = true;
		else
			ai.EndTrainingData();
	}
	ImGui::SameLine(0, 16);
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.25f);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(FormatText(L("What %s learned from").c_str(), ai.DataTitle().c_str()).c_str());
	ImGui::PopFont();
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const char* views[2] = { "Summary", "Replays" };
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
		for (int v = 0; v < 2; ++v)
		{
			if (v)
				ImGui::SameLine(0, 24);
			const std::string label = L(views[v]);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
			ImGui::PushID(v);
			if (ImGui::InvisibleButton("view", ImVec2(ts.x, ts.y + 10)))
				m_dataTab = v;
			const bool hovered = ImGui::IsItemHovered();
			ImGui::PopID();
			draw->AddText(at, Col(m_dataTab == v ? kText : hovered ? kTextSoft : kTextFaint), label.c_str());
			if (m_dataTab == v)
				draw->AddRectFilled(ImVec2(at.x, at.y + ts.y + 5), ImVec2(at.x + ts.x, at.y + ts.y + 8), Col(kAccent), 2.0f);
		}
		ImGui::PopFont();
		const ImVec2 lp = ImGui::GetCursorScreenPos();
		draw->AddLine(lp, ImVec2(lp.x + ImGui::GetContentRegionAvail().x, lp.y), Col(kLine));
		ImGui::Dummy(ImVec2(0, 6));
	}

	const float bar = ImGui::GetFrameHeight() * 1.2f + 22;
	if (m_dataTab == 0)
	{
		ImGui::BeginChild("##data_summary", ImVec2(0, -bar));
		DrawTrainingSummary(*listing);
		ImGui::EndChild();
	}
	else
	{
		// The replays, with the same filters as the Replays page; Remove / Keep on each.
		const ReplayLibrary::Source keep = m_source;
		m_source = ReplayLibrary::Source_Bot;
		DrawFilters();
		// Every replay the filters match (on every page): remove them all, or keep them all.
		// (The rows are of the bot listing only once the list below has been drawn for it.)
		if (m_rowsSource == ReplayLibrary::Source_Bot)
		{
			int matchRemoving = 0;
			for (const Row& r : m_rows)
				if (m_removeIds.count(listing->items[r.item].fileName))
					++matchRemoving;
			const bool filtered = m_rows.size() != listing->items.size();
			if (matchRemoving < (int)m_rows.size() && GhostButton((filtered ? FormatText(L("Remove all %d that match").c_str(), (int)m_rows.size()) : L("Remove all")).c_str()))
				for (const Row& r : m_rows)
					m_removeIds.insert(listing->items[r.item].fileName);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Marks every replay the filters match, on every page (nothing changes until you save)").c_str());
			if (matchRemoving > 0)
			{
				ImGui::SameLine(0, 8);
				if (GhostButton((filtered ? FormatText(L("Keep all %d that match").c_str(), matchRemoving) : L("Keep all")).c_str()))
					for (const Row& r : m_rows)
						m_removeIds.erase(listing->items[r.item].fileName);
			}
		}
		m_dataBarH = bar;
		DrawList();
		m_dataBarH = 0;
		m_source = keep;
	}

	// The bottom: add more; then either Close, or the changes and how to keep them.
	ImGui::Separator();
	ImGui::Dummy(ImVec2(0, 2));
	const float bh = ImGui::GetFrameHeight() * 1.2f;
	if (SizedIconButton("##data_add", LabUi::Icon_Plus, L("Add replays from the database...").c_str(), ImVec2(0, bh), false))
	{
		m_addMode = true;
		m_makeError.clear();
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Search replays exactly like the Replays page and add what it finds.").c_str());
	ImGui::SameLine(0, 18);
	ImGui::AlignTextToFramePadding();
	if (changed)
	{
		std::string what;
		if (removing)
			what += FormatText(L("%d to remove").c_str(), removing);
		if (adding)
			what += (what.empty() ? "" : ", ") + FormatText(L("%d to add").c_str(), adding);
		ImGui::TextColored(kAccentHover, "%s", (L("Not saved yet:") + " " + what).c_str());
	}
	else if (!m_dataNotice.empty())
		ImGui::TextColored(kGood, "%s", m_dataNotice.c_str());
	const float right = ImGui::GetWindowContentRegionMax().x;
	if (changed)
	{
		const std::string discard = L("Discard changes"), save = L("Save");
		const float w1 = ImGui::CalcTextSize(discard.c_str()).x + 30, w2 = ImGui::CalcTextSize(save.c_str()).x + 70;
		ImGui::SameLine(right - w1 - w2 - 10);
		if (GhostButton(discard.c_str(), ImVec2(w1, bh)))
		{
			m_removeIds.clear();
			m_addPicks.clear();
			m_dataNotice.clear();
		}
		ImGui::SameLine(0, 10);
		if (PrimaryButton(save.c_str(), ImVec2(w2, bh)))
		{
			m_dataConfirmRetrain = true;   // a bot is always trained and tested again after its replays change
			ImGui::OpenPopup("##data_confirm");
		}
	}
	else
	{
		const std::string close = L("Close");
		const float w = ImGui::CalcTextSize(close.c_str()).x + 60;
		ImGui::SameLine(right - w);
		if (LabUi::Button((close + "##data_close").c_str(), false, false, bh))   // (the window's own Close is above)
			ai.EndTrainingData();
	}
	if (m_devDataConfirm)
	{
		m_devDataConfirm = false;
		m_dataConfirmRetrain = true;
		ImGui::OpenPopup("##data_confirm");
	}
	if (m_dataAskLeave)
	{
		ImGui::OpenPopup("##data_leave");
		m_dataAskLeave = false;
	}
	DrawTrainingConfirm(ai);
}

// What the bot learned from, at a glance: totals, opponents, players, ranks, years.
void ReplayBrowserWindow::DrawTrainingSummary(const ReplayLibrary::Listing& listing)
{
	if (listing.loading && listing.items.empty())
	{
		ImGui::TextColored(kTextFaint, "%s", L("Reading the bot's replays...").c_str());
		return;
	}
	const auto& items = listing.items;
	int wins = 0, decided = 0, perOpp[64] = {}, oppWins[64] = {}, missing = 0;
	std::map<uint64_t, std::pair<std::string, int>> players;
	std::map<int, int> ranks, years;
	for (const ReplayLibrary::Item& it : items)
	{
		const int s = it.learnedSide < 0 ? 0 : it.learnedSide, o = 1 - s;
		const bool removed = m_removeIds.count(it.fileName) != 0;
		if (removed)
			continue;
		if (it.fileMissing)
			++missing;
		if (it.winner >= 0)
		{
			++decided;
			if (it.winner == s)
				++wins;
		}
		if (it.character[o] >= 0 && it.character[o] < 64)
		{
			++perOpp[it.character[o]];
			if (it.winner == s)
				++oppWins[it.character[o]];
		}
		if (it.steam[s])
		{
			auto& pl = players[it.steam[s]];
			if (pl.first.empty())
				pl.first = it.name[s];
			++pl.second;
		}
		if (!it.fileMissing)
		{
			int lv = it.level[s] > 0 ? it.level[s] : (it.level[o] > 0 ? 1 : 0);
			++ranks[lv];
			if (it.when > 0)
				++years[(int)(it.when / 10000000000LL)];
		}
	}
	const int total = (int)items.size() - (int)m_removeIds.size();
	const ImVec4 panel = kPanel;
	auto card = [&](const char* id, const std::string& title, float w, float h) {
		ImGui::PushStyleColor(ImGuiCol_ChildBg, panel);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 14));
		const bool open = ImGui::BeginChild(id, ImVec2(w, h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.1f);
		ImGui::TextUnformatted(title.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(0, 4));
		return open;
	};
	const float gap = ImGui::GetStyle().ItemSpacing.x;
	const float W = ImGui::GetContentRegionAvail().x;
	// Tiles
	{
		const float tw = (W - gap * 3) / 4, th = ImGui::GetFontSize() * 7.0f;
		const double hours = (double)m_dataFrames / 60.0 / 3600.0;
		struct T { std::string label, value, note; } tiles[4] = {
			{ L("Replays"), FormatText("%d", total), m_removeIds.empty() ? L("in what it learned") : FormatText(L("%d marked to remove").c_str(), (int)m_removeIds.size()) },
			{ L("Hours of fighting"), FormatText("%.1f", hours), L("fight time recorded") },
			{ L("Wins"), decided ? FormatText("%.0f%%", 100.0 * wins / decided) : std::string("-"), FormatText(L("%d won, %d lost").c_str(), wins, decided - wins) },
			{ L("Players"), FormatText("%d", (int)players.size()), players.size() == 1 ? L("one player's replays") : L("different players learned from") },
		};
		for (int i = 0; i < 4; ++i)
		{
			if (i)
				ImGui::SameLine(0, gap);
			char id[16];
			sprintf_s(id, "##tile%d", i);
			if (card(id, tiles[i].label, tw, th))
			{
				LabUi::PushFontPx(ImGui::GetFontSize() * 1.8f);
				ImGui::TextUnformatted(tiles[i].value.c_str());
				ImGui::PopFont();
				ImGui::TextColored(kTextFaint, "%s", tiles[i].note.c_str());
			}
			ImGui::EndChild();
		}
	}
	const float h = (std::max)(ImGui::GetFontSize() * 14, ImGui::GetContentRegionAvail().y - 4);
	const float cw = (W - gap * 2) / 3;
	// Opponents
	if (card("##opps", L("Against each character"), cw, h))
	{
		std::vector<int> order;
		for (int c = 0; c < 64; ++c)
			if (perOpp[c])
				order.push_back(c);
		std::sort(order.begin(), order.end(), [&](int a, int b) { return perOpp[a] > perOpp[b]; });
		int top = 1;
		for (int c : order) top = (std::max)(top, perOpp[c]);
		ImGui::BeginChild("rows");
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float icon = ImGui::GetFontSize() * 1.5f, avail = ImGui::GetContentRegionAvail().x;
		for (int c : order)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			CharacterIcon::Draw(draw, c, p, ImVec2(p.x + icon, p.y + icon));
			const float mid = p.y + icon * 0.5f;
			draw->AddText(ImVec2(p.x + icon + 8, mid - ImGui::GetFontSize() * 0.5f), Col(kText), CharName(c).c_str());
			const float bx = p.x + icon + ImGui::GetFontSize() * 7, bw = (std::max)(30.0f, avail - icon - ImGui::GetFontSize() * 11.5f);
			draw->AddRectFilled(ImVec2(bx, mid - 4), ImVec2(bx + bw, mid + 4), Col(kField), 4.0f);
			draw->AddRectFilled(ImVec2(bx, mid - 4), ImVec2(bx + (std::max)(8.0f, bw * perOpp[c] / top), mid + 4), Col(kAccent), 4.0f);
			const std::string n = FormatText("%d", perOpp[c]);
			draw->AddText(ImVec2(bx + bw + 10, mid - ImGui::GetFontSize() * 0.5f), Col(kTextSoft), n.c_str());
			ImGui::Dummy(ImVec2(avail, icon + 4));
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s: %d %s, %d %s", CharName(c).c_str(), perOpp[c], L("replays").c_str(), oppWins[c], L("won").c_str());
		}
		ImGui::EndChild();
	}
	ImGui::EndChild();
	ImGui::SameLine(0, gap);
	// Players
	if (card("##players", L("Whose replays"), cw, h))
	{
		std::vector<std::pair<int, std::string>> list;
		for (const auto& kv : players)
			list.push_back({ kv.second.second, kv.second.first });
		std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		ImGui::BeginChild("rows");
		for (const auto& pl : list)
		{
			ImGui::TextUnformatted(pl.second.empty() ? L("Offline player").c_str() : pl.second.c_str());
			ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize("00000").x);
			ImGui::TextColored(kTextSoft, "%d", pl.first);
		}
		if (missing)
		{
			ImGui::PushTextWrapPos(0);   // a third of the window: wraps at smaller resolutions
			ImGui::TextColored(kTextFaint, "%s", FormatText(L("+ %d replays whose file is no longer on this PC").c_str(), missing).c_str());
			ImGui::PopTextWrapPos();
		}
		ImGui::EndChild();
	}
	ImGui::EndChild();
	ImGui::SameLine(0, gap);
	// Ranks and years
	if (card("##ranks", L("Its rank, and when"), cw, h))
	{
		int top = 1;
		for (const auto& kv : ranks) top = (std::max)(top, kv.second);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float avail = ImGui::GetContentRegionAvail().x;
		for (auto it = ranks.rbegin(); it != ranks.rend(); ++it)
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const std::string name = it->first > 0 ? ReplayStatsView::RankName(it->first) : L("No rank");
			const ImVec4 c = it->first > 0 ? GetVisibleRankColor((uint32_t)it->first, false) : kTextFaint;
			const float line = ImGui::GetFontSize();
			draw->AddText(p, Col(c), name.c_str());
			const float bx = p.x + ImGui::GetFontSize() * 5.5f, bw = (std::max)(30.0f, avail - ImGui::GetFontSize() * 9);
			draw->AddRectFilled(ImVec2(bx, p.y + line * 0.5f - 4), ImVec2(bx + (std::max)(6.0f, bw * it->second / top), p.y + line * 0.5f + 4), Col(c, 0.8f), 4.0f);
			draw->AddText(ImVec2(bx + bw + 8, p.y), Col(kTextSoft), FormatText("%d", it->second).c_str());
			ImGui::Dummy(ImVec2(avail, line + 6));
		}
		if (!years.empty())
		{
			ImGui::Dummy(ImVec2(0, 6));
			std::string y;
			for (const auto& kv : years)
				y += (y.empty() ? "" : "   ") + FormatText("%d: %d", kv.first, kv.second);
			ImGui::PushTextWrapPos(0);
			ImGui::TextColored(kTextSoft, "%s", y.c_str());
			ImGui::PopTextWrapPos();
		}
	}
	ImGui::EndChild();
}

// "You are about to change your ghost bot": what will happen, then do it.
void ReplayBrowserWindow::DrawTrainingConfirm(ReplayAiWindow& ai)
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	auto begin = [&](const char* id) {
		const float em = LabUi::Em();
		ImGui::SetNextWindowSize(ImVec2((std::min)(500.0f * em, display.x - 40), 0), ImGuiCond_Always);
		ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowBgAlpha(1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
		ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10.0f * em);
		const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
		ImGui::PopStyleVar(2);
		return open;
	};
	const int removing = (int)m_removeIds.size(), adding = (int)m_addPicks.size();
	if (begin("##data_confirm"))
	{
		DialogTitle(LabUi::Icon_Bot, FormatText(L("Change what %s learned from?").c_str(), ai.DataTitle().c_str()), Col(kAccent));
		ImGui::PushTextWrapPos(0);
		// what happens, as a short list on a card
		LabUi::BeginCard("##confirm_points", 0.0f, 0.0f, -1.0f, true);
		ImGui::PushTextWrapPos(0);
		auto point = [](const std::string& text) {
			const float em = LabUi::Em();
			const ImVec2 p = ImGui::GetCursorScreenPos();
			ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 4.0f * em, p.y + ImGui::GetTextLineHeight() * 0.5f), 2.5f * em, LabUi::Accent(), 12);
			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 14.0f * em);
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextWrapped("%s", text.c_str());
			ImGui::PopStyleColor();
		};
		if (removing)
			point(FormatText(L("%d replays are taken out of its recordings for good (to have them back, add them again).").c_str(), removing));
		if (adding)
		{
			const int minutes = (std::max)(1, (adding * 2 + 59) / 60);
			point(FormatText(L("%d replays are recorded into it now: the game goes to the replay theater for about %s and this window closes.").c_str(), adding,
				minutes == 1 ? L("a minute").c_str() : FormatText(L("%d minutes").c_str(), minutes).c_str()));
		}
		point(L("Then it is trained, tested and scored again, as every bot is: a few minutes of training in the background, and about 5 minutes of testing in the replay theater (from the main menu). It cannot fight until that is done."));
		ImGui::PopTextWrapPos();
		LabUi::EndCard();
		std::string why;
		const bool needGame = adding && !BotBuilder::CanStartHere(why);
		if (needGame)
			ImGui::TextColored(kBad, "%s", (L("To record the new replays:") + " " + why).c_str());
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, 8));
		const std::string cancel = L("Cancel"), go = L("Save");
		const float padX = ImGui::GetStyle().FramePadding.x * 2, gapB = 6.0f * LabUi::Em();
		const float w1 = ImGui::CalcTextSize(cancel.c_str()).x + padX, w2 = ImGui::CalcTextSize(go.c_str()).x + padX;
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - w1 - w2 - gapB);
		if (LabUi::Button(cancel.c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			ImGui::CloseCurrentPopup();
		ImGui::SameLine(0, gapB);
		if (LabUi::Button(go.c_str(), true, needGame))
		{
			ApplyTrainingChanges(ai, m_dataConfirmRetrain);
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
	if (begin("##data_leave"))
	{
		DialogTitle(LabUi::Icon_Question, L("Leave without saving?"), Col(kGold));
		ImGui::PushTextWrapPos(0);
		ImGui::TextColored(kTextSoft, "%s", L("The replays you marked to remove or add stay as they were.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::Dummy(ImVec2(0, 6.0f * LabUi::Em()));
		const std::string stay = L("Stay"), leave = L("Leave without saving");
		const float padX = ImGui::GetStyle().FramePadding.x * 2, gapB = 6.0f * LabUi::Em();
		const float w1 = ImGui::CalcTextSize(stay.c_str()).x + padX, w2 = ImGui::CalcTextSize(leave.c_str()).x + padX;
		ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - w1 - w2 - gapB);
		if (LabUi::Button(stay.c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
			ImGui::CloseCurrentPopup();
		ImGui::SameLine(0, gapB);
		if (LabUi::Button(leave.c_str(), true))
		{
			m_removeIds.clear();
			m_addPicks.clear();
			ai.EndTrainingData();
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
	}
}

void ReplayBrowserWindow::ApplyTrainingChanges(ReplayAiWindow& ai, bool retrain)
{
	const uint64_t steam = m_dataSteam;
	const int character = m_dataCharacter;
	// Its files are about to change: not while it is playing.
	for (int slot = 0; slot < 2; ++slot)
	{
		const BotRuntime::Status rt = BotRuntime::GetStatus(slot);
		if (BotRuntime::Active(slot) && rt.steamId == steam && rt.character == character)
			slot == 0 ? BotRuntime::Stop() : BotRuntime::StopBot(1);
	}
	std::string error;
	if (!m_removeIds.empty() && !BotRecorder::RemoveRecorded(steam, character, m_removeIds, error))
	{
		m_dataNotice = L(error.c_str());
		return;
	}
	const int removed = (int)m_removeIds.size();
	m_removeIds.clear();
	if (!m_addPicks.empty())
	{
		std::set<std::string> ids;
		for (const BotList::Pick& p : m_addPicks)
			ids.insert(p.id);
		BotRecorder::Unremove(steam, character, ids);
		BotList::AppendList(steam, character, m_addPicks);
		// a player's bot that learns a search's replays is no longer that player alone
		if (!BotData::IsList(steam))
			BotData::WriteCustom(steam, character, L"Mixed", L"1");
		BotBuilder::Request request;
		request.steamId = steam;
		request.character = character;
		request.playerName = ai.DataTitle();
		request.replayCount = (int)m_addPicks.size();
		request.fromList = true;
		std::string why;
		if (!BotBuilder::Start(request, why))
		{
			m_dataNotice = L("Could not record the new replays:") + " " + L(why.c_str());
			m_dataReload = true;
			return;
		}
		m_addPicks.clear();
		BotPipeline::FollowBuild(steam, character);   // then trained, tested and scored again
		ai.NoteBuildStarted();
		m_dataReload = true;
		m_windowOpen = false;   // the build's progress window shows
		return;
	}
	m_dataNotice = FormatText(L("Saved: %d replays removed.").c_str(), removed);
	m_dataReload = true;
	(void)retrain;
	// Trained, tested and scored again; back to the bots, where its steps show.
	std::string why;
	if (!BotPipeline::Retrain(steam, character, why))
		m_dataNotice += " " + why;
	ai.EndTrainingData();
}

void ReplayBrowserWindow::DrawTabs()
{
	// Where the replays come from: plain text tabs with an underline on the chosen one, and
	// on the same line, to the right, what can be done with that source.
	struct Tab { ReplayLibrary::Source source; const char* label; };
	static const Tab tabs[] = {
		{ ReplayLibrary::Source_Local, "My replays" },
		{ ReplayLibrary::Source_Archive, "Archive" },
		{ ReplayLibrary::Source_Favorites, "Favourites" },
		{ ReplayLibrary::Source_Database, "Online database" },
	};
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float lineY = ImGui::GetCursorScreenPos().y + ImGui::GetFontSize() * 1.15f + 20;
	const float left = ImGui::GetCursorScreenPos().x;
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
	for (const Tab& tab : tabs)
	{
		if (tab.source == ReplayLibrary::Source_Database && !ReplayLibrary::kDatabaseEnabled)
			continue;
		const bool selected = m_source == tab.source;
		const std::string label = L(tab.label);
		const ImVec2 size(ImGui::CalcTextSize(label.c_str()).x + 28, ImGui::GetFontSize() + 20);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::PushID(tab.label);
		if (ImGui::InvisibleButton("##tab", size) && !selected)
		{
			m_source = tab.source;
			m_filtersChanged = true;
			m_message.clear();
		}
		ImGui::PopID();
		const bool hovered = ImGui::IsItemHovered();
		draw->AddText(ImVec2(p.x + 14, p.y + 8), Col(selected ? kText : hovered ? kTextSoft : kTextFaint), label.c_str());
		if (selected)
			draw->AddRectFilled(ImVec2(p.x + 6, lineY - 3), ImVec2(p.x + size.x - 6, lineY), Col(kAccent), 2.0f);
		ImGui::SameLine(0, 6);
	}
	ImGui::PopFont();
	draw->AddLine(ImVec2(left, lineY), ImVec2(left + ImGui::GetContentRegionAvail().x + (ImGui::GetCursorScreenPos().x - left), lineY), Col(kLine));

	// Actions for this source, right-aligned on the tab line.
	const float right = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
	if (m_source == ReplayLibrary::Source_Local)
	{
		const std::string copy = L("Copy all to the archive");
		const std::string refresh = L("Refresh");
		const std::string autoArchive = L("Archive every new replay");
		const float w = ImGui::CalcTextSize(copy.c_str()).x + ImGui::CalcTextSize(refresh.c_str()).x + ImGui::CalcTextSize(autoArchive.c_str()).x + 24 * 2 + 12 * 2 + ImGui::GetFrameHeight() + 8 + 28;
		ImGui::SameLine(right - w);
		if (SwitchLabel("##autoarchive", autoArchive, &Settings::settingsIni.autoArchive))
			Settings::changeSetting("autoArchive", std::to_string((int)Settings::settingsIni.autoArchive));
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("The game keeps only its last 100 replays. The archive (Save/Replay/archive) keeps as many as you like.").c_str());
		ImGui::SameLine();
		if (GhostButton(copy.c_str()))
		{
			g_rep_manager.archive_replays();
			ReplayLibrary::Rescan(ReplayLibrary::Source_Archive);
		}
		ImGui::SameLine();
		if (GhostButton(refresh.c_str()))
			ReplayLibrary::Rescan(m_source);
	}
	else if (m_source != ReplayLibrary::Source_Database)
	{
		const std::string refresh = L("Refresh");
		ImGui::SameLine(right - ImGui::CalcTextSize(refresh.c_str()).x - 24 - 28);
		if (GhostButton(refresh.c_str()))
			ReplayLibrary::Rescan(m_source);
	}
	else
		ImGui::NewLine();
	ImGui::Dummy(ImVec2(0, 10));
}

namespace
{
	// ---- the filter bar's pieces (the website's #/replays bar: app.js pageReplays) ----

	// A character chip: the portrait and the name (or "Any"), a grid of the 36 when clicked.
	// flip: the left side's portrait faces right, towards the other side.
	bool CharChip(const char* id, int& character, float width, bool flip)
	{
		bool changed = false;
		const float em = LabUi::Em();
		const float h = ImGui::GetFrameHeight();
		ImGui::PushID(id);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton("##chip", ImVec2(width, h));
		const bool hovered = ImGui::IsItemHovered();
		const bool open = ImGui::IsPopupOpen("##grid");
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool on = character >= 0;
		draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), on ? Col(kAccent, 0.14f) : Col(hovered ? kFieldHover : kField), 6.0f);
		if (on || open)
			draw->AddRect(p, ImVec2(p.x + width, p.y + h), Col(kAccent, open ? 1.0f : 0.7f), 6.0f, 0, 1.0f);
		else
		{
			// a dashed outline: nothing chosen yet
			const ImU32 line = Col(kLine);
			for (float x = p.x + 6; x < p.x + width - 6; x += 7)
			{
				draw->AddLine(ImVec2(x, p.y + 0.5f), ImVec2((std::min)(x + 3.5f, p.x + width - 6), p.y + 0.5f), line);
				draw->AddLine(ImVec2(x, p.y + h - 0.5f), ImVec2((std::min)(x + 3.5f, p.x + width - 6), p.y + h - 0.5f), line);
			}
			for (float y = p.y + 6; y < p.y + h - 6; y += 7)
			{
				draw->AddLine(ImVec2(p.x + 0.5f, y), ImVec2(p.x + 0.5f, (std::min)(y + 3.5f, p.y + h - 6)), line);
				draw->AddLine(ImVec2(p.x + width - 0.5f, y), ImVec2(p.x + width - 0.5f, (std::min)(y + 3.5f, p.y + h - 6)), line);
			}
		}
		const float icon = h - 6;
		if (on)
			CharacterIcon::Draw(draw, character, ImVec2(p.x + 3, p.y + 3), ImVec2(p.x + 3 + icon, p.y + 3 + icon), flip, 7.0f * em);
		else
			LabUi::DrawIcon(draw, LabUi::Icon_Person, ImVec2(p.x + 3 + icon * 0.5f, p.y + h * 0.5f), icon * 0.55f, Col(kTextFaint));
		if (width > h * 2)   // room for the name (a narrow window shows the portrait only)
		{
			const std::string name = on ? CharName(character) : L("Any");
			ImGui::PushClipRect(p, ImVec2(p.x + width - 6, p.y + h), true);
			draw->AddText(ImVec2(p.x + 3 + icon + 5, p.y + (h - ImGui::GetFontSize()) * 0.5f), Col(on ? kText : kTextFaint), name.c_str());
			ImGui::PopClipRect();
		}
		if (hovered)
		{
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::SetTooltip("%s", (on ? CharName(character) + "\n" + L("Click: another character") : L("Any character") + "\n" + L("Click: pick one")).c_str());
		}
		if (clicked)
			ImGui::OpenPopup("##grid");
		ImGui::SetNextWindowPos(ImVec2(p.x, p.y + h + 4));
		ImGui::SetNextWindowBgAlpha(1.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
		if (ImGui::BeginPopup("##grid"))
		{
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
			const float cell = 3.2f * ImGui::GetFontSize();
			if (ImGui::Selectable(L("Any character").c_str(), character < 0, 0, ImVec2(cell * 6 + 4 * 5, 0)))
			{
				character = -1;
				changed = true;
			}
			for (int c = 0; c < getCharactersCount(); ++c)
			{
				if (c % 6)
					ImGui::SameLine(0, 4);
				ImGui::PushID(c);
				const ImVec2 q = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##c", character == c, 0, ImVec2(cell, cell)))
				{
					character = c;
					changed = true;
				}
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", CharName(c).c_str());
				CharacterIcon::Draw(ImGui::GetWindowDrawList(), c, ImVec2(q.x + 3, q.y + 3), ImVec2(q.x + cell - 3, q.y + cell - 3));
				ImGui::PopID();
			}
			if (changed)
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
		ImGui::PopStyleVar();
		ImGui::PopID();
		return changed;
	}

	// An active filter under the bar: its words and an x; a click anywhere on it removes it.
	bool FilterChip(const char* id, const std::string& label, const ImVec4* colour)
	{
		const float h = ImGui::GetFontSize() * 1.75f;
		const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
		const float w = ts.x + h + 10;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
		const bool hovered = ImGui::IsItemHovered();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec4 c = colour ? *colour : kAccent;
		draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), Col(kAccent, hovered ? 0.24f : 0.12f), h * 0.5f);
		draw->AddRect(p, ImVec2(p.x + w, p.y + h), Col(c, 0.6f), h * 0.5f);
		draw->AddText(ImVec2(p.x + 11, p.y + (h - ts.y) * 0.5f), Col(colour ? *colour : kText), label.c_str());
		const ImVec2 x(p.x + w - h * 0.55f, p.y + h * 0.5f);
		const float r = h * 0.16f;
		if (hovered)
			draw->AddCircleFilled(x, h * 0.32f, Col(kText, 0.12f));
		draw->AddLine(ImVec2(x.x - r, x.y - r), ImVec2(x.x + r, x.y + r), Col(hovered ? kText : kTextSoft), 1.5f);
		draw->AddLine(ImVec2(x.x - r, x.y + r), ImVec2(x.x + r, x.y - r), Col(hovered ? kText : kTextSoft), 1.5f);
		if (hovered)
		{
			ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::SetTooltip("%s", L("Click: remove this filter").c_str());
		}
		return clicked;
	}

	// The stages the database knows by id (the replay header's), by name: every id the stage
	// catalogue names, once per stage.
	const std::vector<std::pair<int, std::string>>& StagesById()
	{
		static std::vector<std::pair<int, std::string>> s_list;
		if (s_list.empty())
		{
			std::set<int> seen;
			for (int id = 0; id < 0x100; ++id)
			{
				const int i = StageCatalog::FindByStageId(id);
				if (i >= 0 && seen.insert(i).second)
					s_list.push_back({ id, StageCatalog::Get(i).name });
			}
			std::sort(s_list.begin(), s_list.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
		}
		return s_list;
	}
	std::string StageName(int id)
	{
		for (const auto& s : StagesById())
			if (s.first == id)
				return s.second;
		return L("Stage") + " " + std::to_string(id);
	}

	const int kRoundTimes[] = { 99, 75, 60, 45, 30, 0 };
	std::string RoundTimeName(int t) { return t == 0 ? L("No timer") : t == 99 ? L("99 s (usual)") : std::to_string(t) + " s"; }
	std::string RoundsName(int n) { return n == 2 ? L("First to 2 (usual)") : FormatText(L("First to %d").c_str(), n); }

	// A combo of (value, words) pairs; value -1 = the first, "any" entry.
	bool ValueCombo(const char* id, int& value, const std::vector<std::pair<int, std::string>>& items, float width)
	{
		bool changed = false;
		std::string shown = items.empty() ? std::string() : items[0].second;
		for (const auto& it : items)
			if (it.first == value)
				shown = it.second;
		ImGui::SetNextItemWidth(width);
		if (ImGui::BeginCombo(id, shown.c_str(), ImGuiComboFlags_HeightLarge))
		{
			for (const auto& it : items)
				if (ImGui::Selectable(it.second.c_str(), it.first == value))
				{
					value = it.first;
					changed = true;
				}
			ImGui::EndCombo();
		}
		return changed;
	}
}

// The database search the filters describe, every filter included (the Search button, Enter, a
// pick, Apply, and the newest replays the tab opens on all run this one).
ReplayLibrary::DbQuery ReplayBrowserWindow::BuildDbQuery() const
{
	const bool serverFilters = ReplayDb::V2State() == 1;
	ReplayLibrary::DbQuery query;
	query.characterA = m_charA;
	query.characterB = m_charB;
	query.player = SideName(m_player, m_steamA);
	query.playerB = SideName(m_playerB, m_steamB);
	query.steamA = m_steamA;
	query.steamB = m_steamB;
	query.winner = m_winner;
	query.minLevelA = m_minLevelA;
	query.minLevelB = m_minLevelB;
	query.dateFrom = DateKeyOf(m_dateFrom);
	query.dateTo = DateKeyOf(m_dateTo);
	// The order the sort box shows. Newest upload (the default) is the version 2 database's
	// own; before the browser knows whether the database has version 2 (the first search of a
	// session asks), it is asked for anyway: an older database ignores it.
	const int sort = m_sort == 4 && ReplayDb::V2State() != 0 ? 4 : SortShown();
	query.sort = sort == 1 ? 1 : sort == 4 ? 2 : 0;
	if (serverFilters && ReplayStatsView::ServerCapability("match_settings") == 1)
	{
		query.stage = m_stage;
		query.netplay = m_netplay;
		query.roundsToWin = m_rounds;
	}
	if (serverFilters && ReplayStatsView::ServerCapability("replay_filters") >= 2)
	{
		query.roundTime = m_roundTime;
		query.stylish = m_stylish;
		query.uploadedFrom = DateKeyOf(m_upFrom);
		query.uploadedTo = DateKeyOf(m_upTo);
		query.recorderName = m_recorder;
	}
	return query;
}

// The filter bar (the website's, app.js pageReplays): one row of who against whom (a name box and
// a character chip per side), More filters with how many are on, the order and Search; under it,
// every other filter that is on as a chip that removes it, and Clear all. The other filters are
// in the More filters panel, edited as a draft and applied together.
void ReplayBrowserWindow::DrawFilters()
{
	const bool database = m_source == ReplayLibrary::Source_Database;
	// The database's own API (version 2) filters levels and dates itself; bbreplay.ovh cannot.
	const bool serverFilters = database && ReplayDb::V2State() == 1;
	// what this server filters beyond that (migration 009's match settings, replay_filters 2)
	const bool matchSettings = serverFilters && ReplayStatsView::ServerCapability("match_settings") == 1;
	const bool moreSettings = serverFilters && ReplayStatsView::ServerCapability("replay_filters") >= 2;
	bool changed = false;
	ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 12));
	// What a pick changes. A pick (a person from the list, a character, the x that clears a
	// person, a chip, Clear all) searches the database by itself; typing does not, Enter or Search does.
	const uint64_t steamABefore = m_steamA, steamBBefore = m_steamB;
	const int charABefore = m_charA, charBBefore = m_charB;
	bool cleared = false;
	if (ImGui::BeginChild("##browser_filters", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders))
	{
		const float em = LabUi::Em();
		const float fs = ImGui::GetFontSize();
		const float gap = 8.0f;
		const float avail = ImGui::GetContentRegionAvail().x;
		g_fieldX = ImGui::GetCursorPosX();
		g_fieldY = ImGui::GetCursorPosY();
		const float rowY = ImGui::GetCursorPosY();

		// What is on behind More filters, each with what removes it (the chips under the bar).
		struct Chip { std::string label; std::function<void()> remove; bool coloured; ImVec4 colour; };
		std::vector<Chip> chips;
		{
			const std::string nameA = SideName(m_player, m_steamA), nameB = SideName(m_playerB, m_steamB);
			const std::string left = m_charA >= 0 ? CharName(m_charA) : !nameA.empty() ? nameA : L("Left side");
			const std::string right = m_charB >= 0 ? CharName(m_charB) : !nameB.empty() ? nameB : L("Right side");
			auto range = [](const char* a, const char* b) {
				return a[0] && b[0] ? FormatText(L("%s to %s").c_str(), a, b) : a[0] ? FormatText(L("from %s").c_str(), a) : FormatText(L("until %s").c_str(), b);
			};
			if (m_winner)
				chips.push_back({ FormatText(L("Winner: %s").c_str(), (m_winner == 1 ? left : right).c_str()), [this] { m_winner = 0; }, false, {} });
			if (m_minLevelA > 0)
				chips.push_back({ left + ": " + ReplayStatsView::RankName(m_minLevelA) + "+", [this] { m_minLevelA = 0; }, true, GetVisibleRankColor((uint32_t)m_minLevelA, false) });
			if (m_minLevelB > 0)
				chips.push_back({ right + ": " + ReplayStatsView::RankName(m_minLevelB) + "+", [this] { m_minLevelB = 0; }, true, GetVisibleRankColor((uint32_t)m_minLevelB, false) });
			if (m_dateFrom[0] || m_dateTo[0])
				chips.push_back({ FormatText(L("Played %s").c_str(), range(m_dateFrom, m_dateTo).c_str()), [this] { m_dateFrom[0] = m_dateTo[0] = 0; }, false, {} });
			if (database)
			{
				if (m_upFrom[0] || m_upTo[0])
					chips.push_back({ FormatText(L("Uploaded %s").c_str(), range(m_upFrom, m_upTo).c_str()), [this] { m_upFrom[0] = m_upTo[0] = 0; }, false, {} });
				if (m_stage >= 0)
					chips.push_back({ FormatText(L("Stage: %s").c_str(), StageName(m_stage).c_str()), [this] { m_stage = -1; }, false, {} });
				if (m_netplay >= 0)
					chips.push_back({ m_netplay ? L("Online") : L("On one PC"), [this] { m_netplay = -1; }, false, {} });
				if (m_rounds > 0)
					chips.push_back({ RoundsName(m_rounds), [this] { m_rounds = -1; }, false, {} });
				if (m_roundTime >= 0)
					chips.push_back({ FormatText(L("Timer: %s").c_str(), RoundTimeName(m_roundTime).c_str()), [this] { m_roundTime = -1; }, false, {} });
				if (m_stylish >= 0)
					chips.push_back({ left + ": " + (m_stylish ? L("Stylish controls") : L("Technical controls")), [this] { m_stylish = -1; }, false, {} });
				if (m_recorder[0])
					chips.push_back({ FormatText(L("Uploaded by %s").c_str(), m_recorder), [this] { m_recorder[0] = 0; }, false, {} });
			}
		}

		// One row, its widths worked out from the space there is (it never wraps): the two name
		// boxes share what the fixed parts leave.
		const std::string moreLabel = L("More filters");
		const std::string sortLabels[5] = { L("Newest matches"), L("Oldest matches"), L("Highest rank"), L("Player name"), L("Newest uploads") };
		const std::string vs = L("vs");
		float chipW = 8.6f * fs;
		const float moreW = ImGui::CalcTextSize(moreLabel.c_str()).x + 3.6f * fs + (chips.empty() ? 0.0f : 1.6f * fs);
		float sortTextW = 0;
		for (const std::string& label : sortLabels)
			sortTextW = (std::max)(sortTextW, ImGui::CalcTextSize(label.c_str()).x);
		LabUi::PushFontPx(fs * 0.9f);
		const float sortWordW = ImGui::CalcTextSize(L("Sort").c_str()).x + 16;
		ImGui::PopFont();
		const float sortW = sortWordW + sortTextW + ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2;
		const float goW = database ? 7.0f * fs : 0.0f;
		const float vsW = ImGui::CalcTextSize(vs.c_str()).x;
		const int items = database ? 8 : 7;   // two boxes, two chips, vs, More filters, the order, Search
		const float h = ImGui::GetFrameHeight();
		// a narrow window (1280 x 720): the character chips keep the portrait only
		if ((avail - (chipW * 2 + vsW + moreW + sortW + goW + gap * (items - 1))) * 0.5f < 9.0f * fs)
			chipW = h + 4;
		const float fixed = chipW * 2 + vsW + moreW + sortW + goW + gap * (items - 1);
		const float playerW = (std::max)(7.0f * fs, (avail - fixed) * 0.5f);
		bool enter = false;
		bool moreOpen = false;   // More filters is open (this frame)
		bool listA = false, listB = false;
		float x = g_fieldX;
		auto at = [&](float w) { ImGui::SetCursorPos(ImVec2(x, rowY)); x += w + gap; };

		at(playerW);
		changed |= PlayerPicker("##browser_player", m_player, sizeof(m_player), m_steamA, playerW, database, enter, listA, L("Player").c_str());
		at(chipW);
		changed |= CharChip("##browser_charA", m_charA, chipW, true);
		at(vsW);
		ImGui::SetCursorPosY(rowY + (h - fs) * 0.5f);
		ImGui::TextColored(kTextFaint, "%s", vs.c_str());
		at(playerW);
		changed |= PlayerPicker("##browser_playerB", m_playerB, sizeof(m_playerB), m_steamB, playerW, database, enter, listB, L("Opponent").c_str());
		if (listA) m_playerList = 1;
		if (listB) m_playerList = 2;
		at(chipW);
		changed |= CharChip("##browser_charB", m_charB, chipW, false);

		// More filters: a funnel, the words, and how many are on (a filled count)
		at(moreW);
		{
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const bool open = ImGui::IsPopupOpen("##more_filters");
			if (ImGui::InvisibleButton("##filters", ImVec2(moreW, h)))
			{
				ImGui::OpenPopup("##more_filters");
				m_draft = { m_winner, m_minLevelA, m_minLevelB, m_stage, m_netplay, m_rounds, m_roundTime, m_stylish };
				memcpy(m_draftDates, m_dateFrom, sizeof(m_dateFrom));
				memcpy(m_draftDates + 16, m_dateTo, sizeof(m_dateTo));
				memcpy(m_draftDates + 32, m_upFrom, sizeof(m_upFrom));
				memcpy(m_draftDates + 48, m_upTo, sizeof(m_upTo));
				memcpy(m_draftRecorder, m_recorder, sizeof(m_recorder));
			}
			const bool hovered = ImGui::IsItemHovered();
			if (hovered)
				ImGui::SetTooltip("%s", L("Winner, ranks, dates, stage, online or local, rules, controls, uploader").c_str());
			const bool lit = !chips.empty() || open;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(p, ImVec2(p.x + moreW, p.y + h), Col(hovered ? kFieldHover : kField), 6.0f);
			if (lit)
				draw->AddRect(p, ImVec2(p.x + moreW, p.y + h), Col(kAccent, 0.7f), 6.0f);
			const ImU32 ink = Col(lit ? kAccentHover : kTextSoft);
			const ImVec2 c(p.x + 1.1f * fs, p.y + h * 0.5f);
			const float k = fs / 13.0f;
			draw->AddTriangleFilled(ImVec2(c.x - 6 * k, c.y - 5 * k), ImVec2(c.x + 6 * k, c.y - 5 * k), ImVec2(c.x, c.y + 1 * k), ink);
			draw->AddRectFilled(ImVec2(c.x - 1.3f * k, c.y), ImVec2(c.x + 1.3f * k, c.y + 6 * k), ink);
			draw->AddText(ImVec2(p.x + 2.0f * fs, p.y + (h - fs) * 0.5f), ink, moreLabel.c_str());
			if (!chips.empty())
			{
				const std::string n = std::to_string(chips.size());
				const float r = fs * 0.62f, cx = p.x + moreW - 0.4f * fs - r;
				draw->AddCircleFilled(ImVec2(cx, p.y + h * 0.5f), r, Col(kAccent));
				const ImVec2 ns = ImGui::CalcTextSize(n.c_str());
				draw->AddText(ImVec2(cx - ns.x * 0.5f, p.y + (h - ns.y) * 0.5f), Col(DbTheme::P().accentText), n.c_str());
			}
			if (hovered)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			ImGui::SetNextWindowPos(ImVec2(p.x + moreW, p.y + h + 6), ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 16));
			ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 8.0f);
			ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through
			moreOpen = ImGui::IsPopupOpen("##more_filters");
			if (ImGui::BeginPopup("##more_filters"))
			{
				if (DrawMoreFilters(database, serverFilters, matchSettings, moreSettings))
				{
					changed = true;
					if (serverFilters)
						m_searchPending = true;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
			ImGui::PopStyleVar(2);
		}

		// The order: "Sort" and a combo, as one compact box
		at(sortW);
		{
			static const int kSortOrder[5] = { 4, 0, 1, 2, 3 };   // as listed: the upload order first
			const int shown = SortShown();
			const ImVec2 p = ImGui::GetCursorScreenPos();
			const std::string sortWord = L("Sort");
			const float lw = sortWordW;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			draw->AddRectFilled(p, ImVec2(p.x + sortW, p.y + h), Col(kField), 6.0f);
			LabUi::PushFontPx(fs * 0.9f);
			draw->AddText(ImVec2(p.x + 10, p.y + (h - fs * 0.9f) * 0.5f), Col(kTextFaint), sortWord.c_str());
			ImGui::PopFont();
			ImGui::SetCursorScreenPos(ImVec2(p.x + lw, p.y));
			ImGui::SetNextItemWidth(sortW - lw);
			ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
			if (ImGui::BeginCombo("##browser_sort", sortLabels[shown].c_str()))
			{
				for (int i : kSortOrder)
				{
					if (i == 4 && !serverFilters)
						continue;   // only the database knows when a replay was uploaded
					if (ImGui::Selectable(sortLabels[i].c_str(), shown == i))
					{
						// The database sorts the whole result; the other orders sort what was fetched.
						if (shown != i && serverFilters && (i <= 1 || i == 4 || shown <= 1 || shown == 4))
							m_searchPending = true;
						m_sort = i;
						changed = true;
					}
				}
				ImGui::EndCombo();
			}
			ImGui::PopStyleColor();
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("The order of the list").c_str());
		}
		if (database)
		{
			at(goW);
			const auto listing = ReplayLibrary::Get(m_source);
			// Search pressed while More filters is open: ImGui gives that click to closing the
			// panel (it blocks the window under an open popup), so the button never saw it and
			// the panel's changes were thrown away. It applies them and searches, as the
			// website does.
			const ImVec2 goAt = ImGui::GetCursorScreenPos();
			const bool throughPanel = moreOpen && !listing->loading && ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
				ImGui::IsMouseHoveringRect(goAt, ImVec2(goAt.x + goW, goAt.y + h), false);
			if (throughPanel)
			{
				ApplyDraft();
				changed = true;
			}
			if (listing->loading)
				ImGui::BeginDisabled();
			if (PrimaryButton(L("Search").c_str(), ImVec2(goW, 0)) || (enter && !listing->loading) || throughPanel)
			{
				// The search below builds the query with every filter, More filters included. The
				// button used to send only the people and characters, so it dropped a rank, dates,
				// stage etc. that were on and showed every replay (9.0, Kam's Ruler search).
				m_searchPending = true;
			}
			if (listing->loading)
				ImGui::EndDisabled();
		}
		ImGui::SetCursorPos(ImVec2(g_fieldX, rowY + h));
		ImGui::Dummy(ImVec2(1, 0));

		// The chips: every filter that is on behind More filters, then Clear all (also for the
		// people and characters of the row, which show themselves there).
		const bool anything = !chips.empty() || m_player[0] || m_playerB[0] || m_steamA || m_steamB || m_charA >= 0 || m_charB >= 0;
		if (anything)
		{
			ImGui::Dummy(ImVec2(0, 4));
			const ImVec2 lineA = ImGui::GetCursorScreenPos();
			ImGui::GetWindowDrawList()->AddLine(lineA, ImVec2(lineA.x + avail, lineA.y), Col(kLine));
			ImGui::Dummy(ImVec2(0, 6));
			float cx = 0;
			const float lineH = fs * 1.75f;
			for (size_t i = 0; i < chips.size(); ++i)
			{
				const float w = ImGui::CalcTextSize(chips[i].label.c_str()).x + lineH + 10;
				if (cx > 0 && cx + w > avail)
					cx = 0;
				else if (cx > 0)
					ImGui::SameLine(0, 6);
				ImGui::PushID((int)i);
				if (FilterChip("##chip", chips[i].label, chips[i].coloured ? &chips[i].colour : nullptr))
				{
					chips[i].remove();
					changed = true;
					if (serverFilters)
						m_searchPending = true;
				}
				ImGui::PopID();
				cx += w + 6;
			}
			if (!chips.empty())
				ImGui::SameLine(0, 10);
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (lineH - ImGui::GetFrameHeight()) * 0.5f);
			if (GhostButton((L("Clear all") + "##clear").c_str()))
			{
				m_charA = m_charB = -1;
				m_player[0] = m_playerB[0] = 0;
				m_steamA = m_steamB = 0;
				m_charAText[0] = m_charBText[0] = 0;
				m_winner = 0;
				m_minLevelA = m_minLevelB = 0;
				m_sort = 4;
				m_dateFrom[0] = m_dateTo[0] = 0;
				m_upFrom[0] = m_upTo[0] = 0;
				m_stage = m_netplay = m_rounds = m_roundTime = m_stylish = -1;
				m_recorder[0] = 0;
				changed = true;
				cleared = true;
			}
		}
		// The people to choose from, for the player box being filled in (under the chips).
		if (m_playerList)
		{
			ImGui::SetCursorPos(ImVec2(ImGui::GetStyle().WindowPadding.x, ImGui::GetCursorPosY() + ImGui::GetStyle().ItemSpacing.y));
			const bool first = m_playerList == 1;
			if (PlayerList(first ? m_player : m_playerB, sizeof(m_player), first ? m_steamA : m_steamB, database, changed))
				m_playerList = 0;
		}
	}
	ImGui::EndChild();
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
	if (changed)
		m_filtersChanged = true;
	// The filters are shared by every tab. Changed on a tab of this PC's replays (Clear all
	// there, a name typed), the database's list is from the old ones: it was left showing the
	// old list, count and no chips. It is searched again when its tab is next shown.
	if (changed && !database)
		m_databaseStale = true;
	if (database && m_databaseStale)
	{
		m_databaseStale = false;
		m_searchPending = true;
	}
	// A person counts as picked when one was chosen or the box was emptied, not when typing
	// over a chosen one turned it back into text.
	auto picked = [](uint64_t before, uint64_t now, const char* text) { return before != now && (now != 0 || !text[0]); };
	if (database && (cleared || charABefore != m_charA || charBBefore != m_charB ||
		picked(steamABefore, m_steamA, m_player) || picked(steamBBefore, m_steamB, m_playerB)))
		m_searchPending = true;
	// Run it as soon as the database takes it: not while a search runs, nor within the few
	// seconds it wants between searches (the refusal says so; the search stays pending).
	if (database && m_searchPending && !ReplayLibrary::Get(m_source)->loading)
	{
		const ReplayLibrary::DbQuery query = BuildDbQuery();
		std::string why;
		if (ReplayLibrary::SearchDatabase(query, why))
		{
			m_searchPending = false;
			m_message.clear();
		}
		else if (why.find("wait") == std::string::npos && why.find("already") == std::string::npos)
		{
			m_searchPending = false;
			m_message = why;
		}
	}
	ImGui::Dummy(ImVec2(0, 4));
}

// More filters: every other filter in two columns, edited as a draft (m_draft); Apply takes it.
// The database-only ones are greyed out over this PC's replays, and on a server without them.
bool ReplayBrowserWindow::DrawMoreFilters(bool database, bool serverFilters, bool matchSettings, bool moreSettings)
{
	const float fs = ImGui::GetFontSize();
	const float colW = 15.0f * fs, colGap = 1.4f * fs;
	auto caption = [](const std::string& text, float width) {
		// small capitals, the names put in it too ("RANK OF the left side" read as a typo); cut with
		// "..." at the column's width (a long player name ran into the next column's caption)
		std::string upper = text;
		for (char& ch : upper)
			if ((unsigned char)ch < 128)
				ch = (char)toupper((unsigned char)ch);
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const float textW = ImGui::CalcTextSize(upper.c_str()).x;
		LabUi::TextEllipsis(ImGui::GetWindowDrawList(), at, at.x + width, upper.c_str(), ImGui::GetColorU32(kTextFaint));
		ImGui::Dummy(ImVec2((std::min)(textW, width), ImGui::GetTextLineHeight()));
		if (textW > width && ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", upper.c_str());
		ImGui::PopFont();
	};
	const std::string nameA = SideName(m_player, m_steamA), nameB = SideName(m_playerB, m_steamB);
	const std::string sideA = m_charA >= 0 ? CharName(m_charA) : !nameA.empty() ? nameA : L("the left side");
	const std::string sideB = m_charB >= 0 ? CharName(m_charB) : !nameB.empty() ? nameB : L("the right side");
	const float x0 = ImGui::GetCursorPosX();
	float rowY = ImGui::GetCursorPosY();
	int column = 0;
	float rowBottom = rowY;
	// a field: its caption and control in one of the two columns; a row ends after the second
	auto field = [&](const std::string& cap, bool enabled, const std::string& offWhy, const std::function<void(float)>& control, bool wide = false) {
		if (wide && column == 1)
		{
			rowY = rowBottom + 10;
			column = 0;
		}
		ImGui::SetCursorPos(ImVec2(x0 + column * (colW + colGap), rowY));
		ImGui::BeginGroup();
		caption(cap, wide ? colW * 2 + colGap : colW);
		if (!enabled)
			ImGui::BeginDisabled();
		control(wide ? colW * 2 + colGap : colW);
		if (!enabled)
			ImGui::EndDisabled();
		ImGui::EndGroup();
		if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !offWhy.empty())
			ImGui::SetTooltip("%s", offWhy.c_str());
		rowBottom = (std::max)(rowBottom, ImGui::GetItemRectMax().y - ImGui::GetWindowPos().y + ImGui::GetScrollY());
		if (wide || ++column == 2)
		{
			column = 0;
			rowY = rowBottom + 10;
		}
	};
	const std::string dbOnly = L("The online database's replays only.");
	const std::string newer = L("This replay database cannot filter by this yet.");
	const bool noLevels = database && !serverFilters;
	field(L("Winner"), true, std::string(), [&](float w) {
		ValueCombo("##browser_winner", m_draft.winner, { { 0, L("Either side") }, { 1, m_charA >= 0 ? CharName(m_charA) : L("Left side") },
			{ 2, m_charB >= 0 ? CharName(m_charB) : L("Right side") } }, w);
	});
	field(L("Played"), database && matchSettings, database ? newer : dbOnly, [&](float w) {
		ValueCombo("##browser_netplay", m_draft.netplay, { { -1, L("Online or on one PC") }, { 1, L("Online") }, { 0, L("On one PC (local versus)") } }, w);
	});
	const std::string noRanks = L("This replay database does not list ranks, so they cannot be filtered here. A replay you save shows them.");
	field(FormatText(L("RANK OF %s, AT LEAST").c_str(), sideA.c_str()), !noLevels, noRanks, [&](float w) {
		ReplayStatsView::RankPicker("##browser_lvlA", m_draft.minLevelA, L("Any rank").c_str(), w);
	});
	field(FormatText(L("RANK OF %s, AT LEAST").c_str(), sideB.c_str()), !noLevels, noRanks, [&](float w) {
		ReplayStatsView::RankPicker("##browser_lvlB", m_draft.minLevelB, L("Any rank").c_str(), w);
	});
	auto dates = [&](const char* id, char* from, char* to, float w) {
		ImGui::PushID(id);
		const float dw = (w - ImGui::CalcTextSize("-").x - 12) * 0.5f;
		ImGui::SetNextItemWidth(dw);
		ImGui::InputTextWithHint("##from", "YYYY-MM-DD", from, 16, ImGuiInputTextFlags_CharsDecimal);
		ImGui::SameLine(0, 6);
		ImGui::TextColored(kTextFaint, "-");
		ImGui::SameLine(0, 6);
		ImGui::SetNextItemWidth(dw);
		ImGui::InputTextWithHint("##to", "YYYY-MM-DD", to, 16, ImGuiInputTextFlags_CharsDecimal);
		if ((from[0] && !DateKeyOf(from)) || (to[0] && !DateKeyOf(to)))
		{
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
			ImGui::TextColored(kBad, "%s", L("Dates as 2026-11-16.").c_str());
			ImGui::PopFont();
		}
		ImGui::PopID();
	};
	field(L("Played between"), !(database && !serverFilters), newer, [&](float w) { dates("##played", m_draftDates, m_draftDates + 16, w); });
	field(L("Uploaded between"), database && moreSettings, database ? newer : dbOnly, [&](float w) { dates("##uploaded", m_draftDates + 32, m_draftDates + 48, w); });
	field(L("Stage"), database && matchSettings, database ? newer : dbOnly, [&](float w) {
		std::vector<std::pair<int, std::string>> items = { { -1, L("Any stage") } };
		for (const auto& s : StagesById())
			items.push_back(s);
		ValueCombo("##browser_stage", m_draft.stage, items, w);
	});
	field(FormatText(L("CONTROLS OF %s").c_str(), sideA.c_str()), database && moreSettings, database ? newer : dbOnly, [&](float w) {
		ValueCombo("##browser_stylish", m_draft.stylish, { { -1, L("Stylish or Technical") }, { 1, L("Stylish") }, { 0, L("Technical") } }, w);
	});
	field(L("Rounds"), database && matchSettings, database ? newer : dbOnly, [&](float w) {
		ValueCombo("##browser_rounds", m_draft.rounds, { { -1, L("Any") }, { 1, RoundsName(1) }, { 2, RoundsName(2) }, { 3, RoundsName(3) } }, w);
	});
	field(L("Round timer"), database && moreSettings, database ? newer : dbOnly, [&](float w) {
		std::vector<std::pair<int, std::string>> items = { { -1, L("Any") } };
		for (int t : kRoundTimes)
			items.push_back({ t, RoundTimeName(t) });
		ValueCombo("##browser_timer", m_draft.roundTime, items, w);
	});
	field(L("Uploaded by"), database && moreSettings, database ? newer : dbOnly, [&](float w) {
		ImGui::SetNextItemWidth(w);
		ImGui::InputTextWithHint("##browser_recorder", L("Anyone (a name)").c_str(), m_draftRecorder, sizeof(m_draftRecorder));
	}, true);

	// Reset these | a note | Apply
	ImGui::SetCursorPos(ImVec2(x0, rowY + 4));
	const ImVec2 a = ImGui::GetCursorScreenPos();
	ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + colW * 2 + colGap, a.y), Col(kLine));
	ImGui::Dummy(ImVec2(colW * 2 + colGap, 8));
	if (GhostButton(L("Reset these").c_str()))
	{
		m_draft = {};
		memset(m_draftDates, 0, sizeof(m_draftDates));
		m_draftRecorder[0] = 0;
	}
	const bool datesOk = [&] {
		for (int i = 0; i < 4; ++i)
			if (m_draftDates[i * 16] && !DateKeyOf(m_draftDates + i * 16))
				return false;
		return true;
	}();
	const float applyW = 8.0f * fs;
	ImGui::SameLine(x0 + colW * 2 + colGap - applyW);
	if (!datesOk)
		ImGui::BeginDisabled();
	const bool apply = PrimaryButton((L("Apply") + "##apply").c_str(), ImVec2(applyW, 0)) ||
		(datesOk && ImGui::IsKeyPressed(ImGuiKey_Enter) && !ImGui::IsAnyItemActive());
	if (!datesOk)
		ImGui::EndDisabled();
	if (!apply)
		return false;
	ApplyDraft();
	return true;
}

// More filters' draft becomes the filters (Apply, or Search pressed while the panel is open).
void ReplayBrowserWindow::ApplyDraft()
{
	m_winner = m_draft.winner;
	m_minLevelA = m_draft.minLevelA;
	m_minLevelB = m_draft.minLevelB;
	m_stage = m_draft.stage;
	m_netplay = m_draft.netplay;
	m_rounds = m_draft.rounds;
	m_roundTime = m_draft.roundTime;
	m_stylish = m_draft.stylish;
	memcpy(m_dateFrom, m_draftDates, sizeof(m_dateFrom));
	memcpy(m_dateTo, m_draftDates + 16, sizeof(m_dateTo));
	memcpy(m_upFrom, m_draftDates + 32, sizeof(m_upFrom));
	memcpy(m_upTo, m_draftDates + 48, sizeof(m_upTo));
	memcpy(m_recorder, m_draftRecorder, sizeof(m_recorder));
}

std::string ReplayBrowserWindow::SideName(const char* text, uint64_t steam) const
{
	if (!steam && m_source == ReplayLibrary::Source_Database && strlen(text) < 2)
		return std::string();   // V2Params does not send it either
	return text;
}

// The order in use: newest upload is the database's (version 2) own; elsewhere it is newest played.
int ReplayBrowserWindow::SortShown() const
{
	const bool serverSort = m_source == ReplayLibrary::Source_Database && ReplayDb::V2State() == 1;
	return m_sort == 4 && !serverSort ? 0 : m_sort;
}

void ReplayBrowserWindow::Refilter(const ReplayLibrary::Listing& listing)
{
	m_rows.clear();
	const std::string player = Lower(SideName(m_player, m_steamA)), playerB = Lower(SideName(m_playerB, m_steamB));
	const bool database = m_source == ReplayLibrary::Source_Database;
	// The database's own API (version 2) searched with these filters itself. With no player,
	// name or character on either side its sides are the recorded ones (a rank "at least" and
	// the winner are side 1's / side 2's), so the rows keep them: turning a row round would
	// put a Ruler found on side 1 on the right, under "Left side: Ruler+".
	const bool serverSearch = database && ReplayDb::V2State() == 1;
	const bool sided = m_steamA || m_steamB || !player.empty() || !playerB.empty() || m_charA >= 0 || m_charB >= 0;
	const int orientations = serverSearch && !sided ? 1 : 2;
	// A typed name: the server matched it against every name the account ever used, so a
	// replay recorded under another of its names is a match too (9.0 hid those: "354 (32 shown
	// here)"). Pass 0 matches the name as recorded; pass 1 the accounts known to have it (found
	// by pass 0 or by the name's lookup), so the person still goes left in a replay recorded
	// under another name; pass 2 keeps what is left, the name not deciding the sides.
	const int passes = serverSearch && (!player.empty() || !playerB.empty()) ? 3 : 1;
	std::vector<int> flipOf(listing.items.size(), -1);
	std::set<uint64_t> namedA, namedB;   // the accounts with the typed names: found by pass 0, or by the name's lookup
	if (passes > 1)
	{
		// The accounts the player lookup (Enter in the box) found for a typed name: what the
		// server matched, whatever name each replay was recorded under.
		const ReplayBrowser::Players found = ReplayBrowser::GetSearch();
		if (found.state == ReplayBrowser::State::Ready && !found.bySteamId)
			for (const ReplayDb::PlayerMatch& p : found.players)
			{
				if (!player.empty() && !m_steamA && Lower(found.query) == player)
					namedA.insert(p.steamId);
				if (!playerB.empty() && !m_steamB && Lower(found.query) == playerB)
					namedB.insert(p.steamId);
			}
	}
	for (int pass = 0; pass < passes; ++pass)
		for (int i = 0; i < (int)listing.items.size(); ++i)
		{
			if (flipOf[i] >= 0)
				continue;
			const ReplayLibrary::Item& item = listing.items[i];
			// Left = the side the first filter describes: as recorded, or the other way round. A
			// bot's training replay shows the side it learned on the left when the filters allow.
			for (int k = 0; k < orientations; ++k)
			{
				const int flip = item.learnedSide == 1 ? 1 - k : k;
				const int a = flip, b = 1 - flip;
				// A typed name, by the pass: as recorded, by the accounts found with it, or not at all.
				auto nameFits = [&](const std::string& typed, const std::set<uint64_t>& named, int side) {
					if (typed.empty() || pass == 2)
						return true;
					if (pass == 1)
						return named.empty() || named.count(item.steam[side]) > 0;
					// Names over 14 characters are recorded cut, so a longer typed name is cut the same way.
					return Lower(item.name[side]).find(ReplayDb::RecordedName(typed)) != std::string::npos;
				};
				// A chosen player is matched by Steam ID (every name they had); typed text by name.
				if (m_steamA ? item.steam[a] != m_steamA : !nameFits(player, namedA, a)) continue;
				if (m_steamB ? item.steam[b] != m_steamB : !nameFits(playerB, namedB, b)) continue;
				if (m_charA >= 0 && item.character[a] != m_charA) continue;
				if (m_charB >= 0 && item.character[b] != m_charB) continue;
				if (m_winner == 1 && item.winner != a) continue;
				if (m_winner == 2 && item.winner != b) continue;
				if (!database)
				{
					if (m_minLevelA > 0 && item.level[a] < m_minLevelA) continue;
					if (m_minLevelB > 0 && item.level[b] < m_minLevelB) continue;
					const long long day = item.when / 1000000;   // yyyymmdd
					if (DateKeyOf(m_dateFrom) && day < DateKeyOf(m_dateFrom)) continue;
					if (DateKeyOf(m_dateTo) && day > DateKeyOf(m_dateTo)) continue;
				}
				flipOf[i] = flip;
				if (pass == 0 && passes > 1)
				{
					if (!player.empty() && !m_steamA && item.steam[a])
						namedA.insert(item.steam[a]);
					if (!playerB.empty() && !m_steamB && item.steam[b])
						namedB.insert(item.steam[b]);
				}
				break;
			}
		}
	for (int i = 0; i < (int)listing.items.size(); ++i)
		if (flipOf[i] >= 0)
			m_rows.push_back({ i, flipOf[i] == 1 });
	const auto& items = listing.items;
	std::stable_sort(m_rows.begin(), m_rows.end(), [&](const Row& x, const Row& y) {
		const ReplayLibrary::Item& a = items[x.item];
		const ReplayLibrary::Item& b = items[y.item];
		switch (SortShown())
		{
		case 1: return a.when < b.when;
		case 2: return (std::max)(a.level[0], a.level[1]) > (std::max)(b.level[0], b.level[1]);
		case 3: return Lower(a.name[x.flipped ? 1 : 0]) < Lower(b.name[y.flipped ? 1 : 0]);
		case 4: return false;   // the database's own order (newest upload first)
		default: return a.when > b.when;
		}
	});
}

void ReplayBrowserWindow::DrawList()
{
	// The database tab with nothing searched yet shows the newest replays, as the website
	// does: one search (kept ten minutes like any other).
	if (m_source == ReplayLibrary::Source_Database && !m_newestAsked)
	{
		const auto shown = ReplayLibrary::Get(m_source);
		if (!shown->loading && shown->matches < 0 && shown->items.empty())
		{
			std::string why;
			// with the filters and order shown (the sort box says Newest uploads; this asked for
			// the newest matches with no filters, 9.0)
			if (ReplayLibrary::SearchDatabase(BuildDbQuery(), why))
				m_newestAsked = true;
		}
		else
			m_newestAsked = true;   // something is already listed
	}
	const auto listing = ReplayLibrary::Get(m_source);
	// A name's lookup that finished picks the sides of the replays recorded under the account's
	// other names (Refilter), so the rows are made again when it does.
	static std::string s_rowsLookup;
	std::string lookup;
	if (m_source == ReplayLibrary::Source_Database)
	{
		const ReplayBrowser::Players found = ReplayBrowser::GetSearch();
		lookup = found.query + "|" + std::to_string((int)found.state) + "|" + std::to_string(found.players.size());
	}
	if (m_filtersChanged || m_rowsSerial != listing->serial || m_rowsSource != m_source || lookup != s_rowsLookup)
	{
		s_rowsLookup = lookup;
		if (m_filtersChanged || m_rowsSource != m_source)
			m_localPage[m_source] = 0;   // new filters: back to the first page
		Refilter(*listing);
		m_rowsSerial = listing->serial;
		m_rowsSource = m_source;
		m_filtersChanged = false;
	}
	// Replays of this PC and a bot's training replays are paged here (100 at a time), like the
	// database's: a long list is never drawn whole.
	const bool localPaged = m_source != ReplayLibrary::Source_Database;
	const int localPages = (std::max)(1, ((int)m_rows.size() + kLocalPageSize - 1) / kLocalPageSize);
	int& localPage = m_localPage[m_source];
	localPage = (std::max)(0, (std::min)(localPage, localPages - 1));
	const int firstRow = localPaged ? localPage * kLocalPageSize : 0;
	const int endRow = localPaged ? (std::min)((int)m_rows.size(), firstRow + kLocalPageSize) : (int)m_rows.size();

	// The database is down: the list comes from the backup search (ReplayDb::QueryPage) - say so
	// instead of falling back silently.
	if (m_source == ReplayLibrary::Source_Database && ReplayDb::V2State() == 0)
	{
		LabUi::BeginBanner("##db_down", LabUi::Gold(0.14f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::TextWrapped("%s", L("The replay database is down right now: showing the backup search. Watching and uploading will work again when it's back.").c_str());
		ImGui::PopStyleColor();
		LabUi::EndBanner();
	}
	// Replays whose upload found the server down wait in BBCF_IM\upload_queue (UploadQueue).
	if (m_source == ReplayLibrary::Source_Database)
	{
		const int waiting = UploadQueue::Count();
		if (waiting > 0)
			ImGui::TextDisabled("%s", FormatText(L("%d of your replays are waiting to upload: they are sent when the database answers again.").c_str(), waiting).c_str());
	}
	m_watchWhy.clear();
	m_canWatch = ReplayLibrary::CanWatch(m_watchWhy);
	const float footer = ImGui::GetFrameHeightWithSpacing() + 6 + (m_pickMode ? m_makePanelH : 0.0f) + m_dataBarH;
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12, 6));
	if (ImGui::BeginChild("##browser_list", ImVec2(0, -footer)))
	{
		if (m_rows.empty())
		{
			// Centred, in the middle of the list.
			const std::string empty = listing->loading
				? (m_source == ReplayLibrary::Source_Database ? AskingDatabaseText() : L("Reading the folder..."))
				: listing->items.empty()
				// the database: a search that found nothing says so (it read "Choose what to look
				// for" as if nothing had been searched), one that failed says why
				? (m_source == ReplayLibrary::Source_Database ? (!listing->error.empty() ? listing->error
					: listing->matches >= 0 ? L("No replay matches these filters.") : L("Choose what to look for and press Search."))
					: m_source == ReplayLibrary::Source_Archive ? L("The archive is empty. Copy your replays to it from \"My replays\".")
					: m_source == ReplayLibrary::Source_Favorites ? L("No favourites yet. Press the star on a replay to keep it here for good.")
					: L("No replays yet: play a match and it will be here."))
				: L("No replay matches these filters.");
			const ImVec2 avail = ImGui::GetContentRegionAvail();
			const ImVec2 size = ImGui::CalcTextSize(empty.c_str());
			ImGui::SetCursorPos(ImVec2((avail.x - size.x) * 0.5f, avail.y * 0.4f));
			ImGui::TextColored(kTextSoft, "%s", empty.c_str());
		}
		const int pageNow = localPaged ? localPage + 1000 * (int)m_source : listing->page;
		if (m_pageShown != pageNow || m_pageSerial != listing->serial)
		{
			if (m_pageShown != pageNow)
				ImGui::SetScrollY(0);   // a new page starts at its top
			m_pageShown = pageNow;
			m_pageSerial = listing->serial;
		}
		const float width = ImGui::GetContentRegionAvail().x;
		ImGuiListClipper clipper;
		clipper.Begin(endRow - firstRow, RowHeight() + ImGui::GetStyle().ItemSpacing.y);
		while (clipper.Step())
			for (int k = clipper.DisplayStart; k < clipper.DisplayEnd; ++k)
			{
				const int r = firstRow + k;
				DrawRow(listing->items[m_rows[r].item], m_rows[r].flipped, r, width);
			}
	}
	ImGui::EndChild();
	ImGui::PopStyleVar();
	DrawFooter(*listing);
	if (m_pickMode)
		DrawMakePanel(*listing);
}

void ReplayBrowserWindow::DrawFooter(const ReplayLibrary::Listing& listing)
{
	// Left: which replays these are. Middle: what is going on. Right: the pages of a database search.
	ImGui::AlignTextToFramePadding();
	std::string count;
	const bool database = m_source == ReplayLibrary::Source_Database;
	const bool paged = database && listing.pageCount > 0;
	if (!database)
	{
		const int total = (int)m_rows.size();
		const int first = m_localPage[m_source] * kLocalPageSize;
		count = total == 0 ? FormatText(L("0 of %d replays").c_str(), (int)listing.items.size())
			: total <= kLocalPageSize ? FormatText(L("%d of %d replays").c_str(), total, (int)listing.items.size())
			: FormatText(L("Replays %d-%d of %d").c_str(), first + 1, (std::min)(total, first + kLocalPageSize), total) +
				(total != (int)listing.items.size() ? "  " + FormatText(L("(%d in all)").c_str(), (int)listing.items.size()) : std::string());
	}
	else if (paged && listing.matches >= 0)
	{
		const int first = listing.page * 100 + 1, last = listing.page * 100 + (int)listing.items.size();
		const std::string total = listing.matches >= 10000 ? "10,000+" : FormatText("%d", listing.matches);
		count = listing.items.empty() ? L("No replays found") : FormatText(L("Replays %d-%d of %s").c_str(), first, last, total.c_str());
		if ((int)m_rows.size() != (int)listing.items.size())
			count += "  " + FormatText(L("(%d shown here)").c_str(), (int)m_rows.size());
	}
	else
		count = FormatText(L("%d of %d replays").c_str(), (int)m_rows.size(), (int)listing.items.size());
	ImGui::TextColored(kTextFaint, "%s", count.c_str());

	bool failed = false;
	const std::string status = ReplayLibrary::Status(failed);
	const bool mine = !m_message.empty();
	std::string line = mine ? L(m_message.c_str()) : !listing.error.empty() ? listing.error : status.empty() ? std::string() : L(status.c_str());
	if (listing.loading && !mine)
	{
		static const char* const frames[4] = { "|", "/", "-", "\\" };
		line = std::string(frames[(GetTickCount64() / 150) % 4]) + "  " +
			(m_source == ReplayLibrary::Source_Database ? AskingDatabaseText() : L("Reading the folder..."));
	}
	if (!line.empty())
	{
		ImGui::SameLine(0, 28);
		ImGui::TextColored(mine || failed || !listing.error.empty() ? kBad : listing.loading ? kAccent : kGood, "%s", line.c_str());
	}
	const int localPages = (std::max)(1, ((int)m_rows.size() + kLocalPageSize - 1) / kLocalPageSize);
	if (database ? (!paged || listing.pageCount <= 1) : localPages <= 1)
		return;

	// The pages: First, Back, "Page [n] of N" (type a page and press Enter), Next, Last.
	const int page = database ? listing.page : m_localPage[m_source];
	const int pages = database ? listing.pageCount : localPages;
	const bool capped = database && listing.matches >= 10000;   // only the first 10,000 can be paged to
	const std::string first = L("First"), back = std::string("< ") + L("Back"), next = L("Next") + " >", lastL = L("Last");
	const std::string of = FormatText(L("of %d").c_str(), pages) + (capped ? "+" : "");
	const float boxW = ImGui::CalcTextSize("00000").x + 24;
	auto bw = [](const std::string& t) { return ImGui::CalcTextSize(t.c_str()).x + 28; };
	const float gap = 6;
	const float total = bw(first) + bw(back) + ImGui::CalcTextSize(L("Page").c_str()).x + boxW + ImGui::CalcTextSize(of.c_str()).x + bw(next) + bw(lastL) + gap * 6 + 16;
	ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - total);
	int go = -1;
	const bool busy = database && listing.loading;
	auto pageButton = [&](const std::string& label, int target, bool enabled) {
		if (!enabled || busy)
			ImGui::BeginDisabled();
		if (ImGui::Button(label.c_str(), ImVec2(bw(label), 0)))
			go = target;
		if (!enabled || busy)
			ImGui::EndDisabled();
		ImGui::SameLine(0, gap);
	};
	pageButton(first, 0, page > 0);
	pageButton(back, page - 1, page > 0);
	ImGui::TextColored(kTextSoft, "%s", L("Page").c_str());
	ImGui::SameLine(0, gap);
	if (m_pageTextFor != page + 1000 * (int)m_source)
	{
		sprintf_s(m_pageText, "%d", page + 1);
		m_pageTextFor = page + 1000 * (int)m_source;
	}
	ImGui::SetNextItemWidth(boxW);
	if (ImGui::InputText("##page", m_pageText, sizeof(m_pageText), ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll))
	{
		const int typed = atoi(m_pageText) - 1;
		if (typed >= 0 && typed < pages)
			go = typed;
		else
			sprintf_s(m_pageText, "%d", page + 1);
	}
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Type a page and press Enter").c_str());
	ImGui::SameLine(0, gap);
	ImGui::TextColored(kTextSoft, "%s", of.c_str());
	if (capped && ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("More than 10,000 replays match: the first 10,000 can be paged through. Add a filter to narrow it down.").c_str());
	ImGui::SameLine(0, gap);
	pageButton(next, page + 1, page + 1 < pages);
	pageButton(lastL, pages - 1, page + 1 < pages);
	ImGui::NewLine();
	if (go >= 0 && go != page)
	{
		if (!database)
			m_localPage[m_source] = go;
		else
		{
			std::string why;
			m_message.clear();
			if (!ReplayLibrary::SearchPage(go, why))
				m_message = why;
		}
	}
}

void ReplayBrowserWindow::DrawRow(const ReplayLibrary::Item& item, bool flipped, int index, float width)
{
	ImGui::PushID(index);
	const ImVec2 p = ImGui::GetCursorScreenPos();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const float h = RowHeight();
	const bool hovered = ImGui::IsMouseHoveringRect(p, ImVec2(p.x + width, p.y + h)) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
	draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), Col(hovered ? kRowHover : kRow), 10.0f);

	const float line = ImGui::GetTextLineHeight();
	const float icon = kRowHeight - 8;
	// The actions (favourite, Watch, and Keep / Remove or Save) sized to their labels: at the larger
	// menu sizes the Spanish "Eliminar" ran past the row's edge.
	const float buttonH = ImGui::GetFrameHeight() * 1.15f;
	auto labelled = [](const std::string& label, float least) {
		return (std::max)(least, ImGui::CalcTextSize(label.c_str()).x + 43.0f * LabUi::Em());   // SizedIconButton's icon and padding
	};
	const float watchW = labelled(L("Watch"), 128.0f);
	// Keep and Remove the same width, so the button does not jump when it is pressed
	const float markW = (std::max)(labelled(L("Keep"), 100.0f), labelled(L("Remove"), 100.0f));
	const float saveW = labelled(L("Save"), 100.0f);
	const float lastW = item.source == ReplayLibrary::Source_Bot ? 8 + markW : item.source == ReplayLibrary::Source_Database ? 8 + saveW : 0.0f;
	const float actionsW = (std::max)(330.0f, 6 + buttonH + 14 + watchW + lastW + 12);
	// the day and time, and the score and length under them, fit by their own text
	const float dateW = (std::max)(150.0f, ImGui::CalcTextSize("88 Mmm 8888").x + 24.0f);
	// The matchup takes what is left, up to a comfortable width, with the stage (and VS) in its
	// middle: as big as the row lets it be, the music under it (the website's replay rows).
	const float matchW = (std::min)(width - actionsW - dateW - 40, 1150.0f);
	const float midW = MatchMiddleWidth(matchW);
	const float sideW = (matchW - midW) * 0.5f;
	const float x0 = p.x + 14;

	for (int k = 0; k < 2; ++k)
	{
		const int side = flipped ? 1 - k : k;
		const bool won = item.winner == side;
		const bool right = k == 1;
		const float sx = x0 + k * (sideW + midW);
		const float iconX = right ? sx + sideW - icon : sx;
		const float iconY = p.y + (h - icon) * 0.5f;
		// The sprites face each other: the art faces left, so the left one is mirrored.
		// in the colour they played (database replays: the replay header's colour slot), as the website
		if (item.colour[side] >= 0 && item.colour[side] < ColourSlotArt::kSlotCount)
			ColourSlotArt::Draw(draw, item.character[side], item.colour[side], ImVec2(iconX, iconY), ImVec2(iconX + icon, iconY + icon), !right);
		else
			CharacterIcon::Draw(draw, item.character[side], ImVec2(iconX, iconY), ImVec2(iconX + icon, iconY + icon), !right);

		const bool offline = item.name[side].empty();   // an offline match has no player names or levels
		const std::string name = offline ? L("Offline player") : ReplayStatsView::FullPlayerName(item.name[side], item.steam[side]);
		if (!offline && item.steam[side])
			SteamUserMenu::AttachWhen(hovered && ImGui::IsMouseHoveringRect(ImVec2(sx, p.y), ImVec2(sx + sideW, p.y + h)),
				item.steam[side], name, item.character[side]);
		LabUi::PushFontPx(ImGui::GetFontSize() * 1.25f);
		// cut to its side (a big Mod GUI scale), never under the stage picture
		const std::string shownName = FitText(name, sideW - icon - 28);
		const ImVec2 nameSize = ImGui::CalcTextSize(shownName.c_str());
		const float nameH = ImGui::GetFontSize();
		const float textTop = p.y + (h - nameH - line - 6) * 0.5f;
		const float nameX = right ? iconX - 14 - nameSize.x : iconX + icon + 14;
		draw->AddText(ImVec2(nameX, textTop), Col(kText), shownName.c_str());
		ImGui::PopFont();

		// Under the name: character, level, and the winner's tag.
		// The rank as the game names it (LV1-35, then Leader, Hero, Kishin, Hades, Ruler), in
		// its colour.
		const std::string charText = CharName(item.character[side]);
		// A replay keeps no level for a player still at LV1 on that character (never ranked up
		// with it): when the other side has a level, this one is LV1.
		int level = item.level[side];
		if (level <= 0 && item.level[1 - side] > 0 && !offline)
			level = 1;
		const std::string rankText = level > 0 && !offline ? FormatVisibleRankLabel((uint32_t)level, false) : std::string();
		const std::string sub = charText + (rankText.empty() ? "" : "  -  " + rankText);
		// Stylish controls: a tag after the rank (database replays: the replay header)
		const std::string styTag = item.stylish[side] == 1 ? L("Stylish") : std::string();
		const float styW = styTag.empty() ? 0.0f : ImGui::CalcTextSize(styTag.c_str()).x + 22;
		ImVec2 subSize = ImGui::CalcTextSize(sub.c_str());
		subSize.x += styW;
		const std::string tag = L("WIN");
		const ImVec2 tagSize = ImGui::CalcTextSize(tag.c_str());
		// too long for its side (a big Mod GUI scale or a long translation): one plain line, cut
		const float subAvail = sideW - icon - 28 - (won ? tagSize.x + 24 : 0.0f);
		const bool subCut = subSize.x > subAvail;
		const std::string subShown = subCut ? FitText(sub, subAvail) : std::string();
		if (subCut)
			subSize = ImGui::CalcTextSize(subShown.c_str());
		const float subY = textTop + nameH + 6;
		float subX = right ? iconX - 14 - subSize.x : iconX + icon + 14;
		if (won && !right)
		{
			draw->AddRectFilled(ImVec2(subX, subY - 2), ImVec2(subX + tagSize.x + 14, subY + tagSize.y + 2), Col(kGood, 0.18f), 5.0f);
			draw->AddText(ImVec2(subX + 7, subY), Col(kGood), tag.c_str());
			subX += tagSize.x + 24;
		}
		else if (won)
		{
			const float tx = iconX - 14 - tagSize.x - 14;
			draw->AddRectFilled(ImVec2(tx, subY - 2), ImVec2(tx + tagSize.x + 14, subY + tagSize.y + 2), Col(kGood, 0.18f), 5.0f);
			draw->AddText(ImVec2(tx + 7, subY), Col(kGood), tag.c_str());
			subX -= tagSize.x + 24;
		}
		const std::string lead = charText + (rankText.empty() ? "" : "  -  ");
		if (subCut)
			draw->AddText(ImVec2(subX, subY), Col(kTextSoft), subShown.c_str());
		else
			draw->AddText(ImVec2(subX, subY), Col(kTextSoft), lead.c_str());
		if (!subCut && !rankText.empty())
			draw->AddText(ImVec2(subX + ImGui::CalcTextSize(lead.c_str()).x, subY),
				ImGui::GetColorU32(GetVisibleRankColor((uint32_t)level, false)), rankText.c_str());
		if (!subCut && !styTag.empty())
		{
			const float tx = subX + subSize.x - styW + 10;
			const ImVec2 ts = ImGui::CalcTextSize(styTag.c_str());
			draw->AddRect(ImVec2(tx, subY - 2), ImVec2(tx + ts.x + 12, subY + ts.y + 2), Col(kLine), 4.0f);
			draw->AddText(ImVec2(tx + 6, subY), Col(kTextSoft), styTag.c_str());
			if (ImGui::IsMouseHoveringRect(ImVec2(tx, subY - 2), ImVec2(tx + ts.x + 12, subY + ts.y + 2)) && ImGui::IsWindowHovered())
				ImGui::SetTooltip("%s", L("Played with Stylish controls").c_str());
		}
	}
	{
		// The stage, the VS on it, and under it the music (database replays: the replay header).
		const ImVec2 vs = ImGui::CalcTextSize("VS");
		const std::string music = ReplayStatsView::MusicName(item.bgm);
		const float capH = music.empty() ? 0.0f : line + 4;
		const float sw = midW - 12, sh = (std::min)(sw / 2.6f, h - 14 - capH);
		const float cx = x0 + sideW + midW * 0.5f, top = p.y + (h - sh - capH) * 0.5f;
		const ImVec2 a(cx - sw * 0.5f, top), z(cx + sw * 0.5f, top + sh);
		const bool pic = ReplayStatsView::StagePicture(draw, item.stage, a, z, 1.0f, 8.0f);
		if (pic)
		{
			draw->AddRect(a, z, Col(kText, 0.08f), 8.0f);
			if (ImGui::IsMouseHoveringRect(a, z) && ImGui::IsWindowHovered())
			{
				const int st = StageCatalog::FindByStageId(item.stage);
				ImGui::SetTooltip("%s", (L("Stage:") + " " + (st >= 0 ? std::string(StageCatalog::Get(st).name) : std::to_string(item.stage)) +
					(music.empty() ? std::string() : "\n" + L("Music:") + " " + music)).c_str());
			}
		}
		const ImVec2 c(cx, pic ? top + sh * 0.5f : p.y + h * 0.5f);
		draw->AddCircleFilled(c, vs.x * 0.5f + 9, Col(kWindowBg, pic ? 0.8f : 1.0f));
		draw->AddText(ImVec2(c.x - vs.x * 0.5f, c.y - vs.y * 0.5f), Col(kTextFaint), "VS");
		if (!music.empty())
		{
			const float iconW = line * 0.9f;
			const std::string shown = FitText(music, sw - iconW - 6);
			const float tw = iconW + 6 + ImGui::CalcTextSize(shown.c_str()).x, mx = cx - tw * 0.5f, my = top + sh + 4;
			LabUi::DrawIcon(draw, LabUi::Icon_Note, ImVec2(mx + iconW * 0.5f, my + line * 0.5f), iconW * 0.85f, Col(kAccent));
			draw->AddText(ImVec2(mx + iconW + 6, my), Col(kTextSoft), shown.c_str());
		}
	}

	// When: the upload time while the list is in upload order, else when it was played. Both in this PC's
	// time, except a match time whose recorder's time zone is unknown (their own clock, said so).
	{
		const bool byUpload = SortShown() == 4 && item.uploaded > 0;
		std::string day, time;
		DateText(byUpload ? item.uploaded : item.when, day, time);
		if (!byUpload && item.whenTheirClock && item.source == ReplayLibrary::Source_Database && !time.empty())
			time += " " + L("(their clock)");
		const float dx = p.x + width - actionsW - dateW;
		const ReplayStatsView::MatchFacts facts = ReplayStatsView::RoundsFacts(item.rounds, item.matchFrames, flipped ? 1 : 0, item.name[0], item.name[1]);
		std::string meta = facts.score.empty() ? std::string() : facts.score + (facts.length.empty() ? "" : "  -  " + facts.length);
		const bool local = item.netplay == 0;
		const float top = meta.empty() && !local ? p.y + h * 0.5f - line - 1 : p.y + h * 0.5f - line * 1.5f - 5;
		draw->AddText(ImVec2(dx, top), Col(kText), day.c_str());
		draw->AddText(ImVec2(dx, top + line + 4), Col(kTextFaint), time.c_str());
		if (!meta.empty() || local)
		{
			const float my = top + line * 2 + 10;
			float mx = dx;
			if (!meta.empty())
			{
				draw->AddText(ImVec2(mx, my), Col(kTextSoft), meta.c_str());
				const float mw = ImGui::CalcTextSize(meta.c_str()).x;
				if (ImGui::IsMouseHoveringRect(ImVec2(mx, my), ImVec2(mx + mw, my + line)) && ImGui::IsWindowHovered())
					ImGui::SetTooltip("%s", facts.tip.c_str());
				mx += mw + 10;
			}
			if (local)
			{
				const std::string tag = L("Local");
				const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
				draw->AddRect(ImVec2(mx, my - 2), ImVec2(mx + ts.x + 12, my + ts.y + 2), Col(kLine), 4.0f);
				draw->AddText(ImVec2(mx + 6, my), Col(kTextSoft), tag.c_str());
				if (ImGui::IsMouseHoveringRect(ImVec2(mx, my - 2), ImVec2(mx + ts.x + 12, my + ts.y + 2)) && ImGui::IsWindowHovered())
					ImGui::SetTooltip("%s", L("Played on one PC (local versus)").c_str());
			}
		}
		if (item.source == ReplayLibrary::Source_Database && item.when > 0 &&
			ImGui::IsMouseHoveringRect(ImVec2(dx, p.y), ImVec2(dx + dateW, top + line * 2 + 6)) && ImGui::IsWindowHovered())
		{
			std::string pd, pt, ud, ut;
			DateText(item.when, pd, pt);
			DateText(item.uploaded, ud, ut);
			std::string tip = item.whenTheirClock
				? FormatText(L("Played: %s %s on the recorder's own clock (their time zone is not known)").c_str(), pd.c_str(), pt.c_str())
				: FormatText(L("Played: %s %s, your time").c_str(), pd.c_str(), pt.c_str());
			if (item.uploaded > 0)
				tip += "\n" + FormatText(L("Uploaded: %s %s, your time").c_str(), ud.c_str(), ut.c_str());
			ImGui::SetTooltip("%s", tip.c_str());
		}
	}

	// Actions: favourite, watch, and for a database replay, save.
	ImGui::SetCursorScreenPos(ImVec2(p.x + width - actionsW + 6, p.y + (h - buttonH) * 0.5f));
	{
		const bool favorite = ReplayLibrary::IsFavorite(item);
		const ImVec2 sp = ImGui::GetCursorScreenPos();
		const ImVec2 size(buttonH, buttonH);
		if (ImGui::InvisibleButton("##fav", size))
			ReplayLibrary::SetFavorite(item, !favorite);
		const bool starHovered = ImGui::IsItemHovered();
		if (starHovered)
			ImGui::SetTooltip("%s", (favorite ? L("Remove from your favourites") : L("Keep this replay in your favourites")).c_str());
		const ImVec2 c(sp.x + size.x * 0.5f, sp.y + size.y * 0.5f);
		const float r = size.x * 0.36f;
		ImVec2 pts[10];
		for (int k = 0; k < 10; ++k)
		{
			const float angle = -1.5707963f + k * 0.6283185f;
			const float rr = (k % 2) ? r * 0.45f : r;
			pts[k] = ImVec2(c.x + cosf(angle) * rr, c.y + sinf(angle) * rr);
		}
		if (favorite)
			for (int k = 0; k < 10; ++k)   // a star is not convex: fill it as a fan from the centre
				draw->AddTriangleFilled(c, pts[k], pts[(k + 1) % 10], Col(kGold));
		draw->AddPolyline(pts, 10, Col(favorite || starHovered ? kGold : kTextFaint), ImDrawFlags_Closed, 1.6f);
		ImGui::SameLine(0, 14);
	}
	// Only when the game is somewhere a replay can start from (and not while picking replays for a bot).
	const bool canWatch = m_canWatch && !m_pickMode && !item.fileMissing;
	if (!canWatch)
		ImGui::BeginDisabled();
	const bool watch = SizedIconButton("##watch", LabUi::Icon_Play, L("Watch").c_str(), ImVec2(watchW, buttonH), true);
	if (!canWatch)
	{
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", m_pickMode ? L("Watching is off while you choose replays for a bot.").c_str()
				: (L("To watch a replay:") + " " + m_watchWhy).c_str());
	}
	if (watch && canWatch)
	{
		std::string why;
		m_message.clear();
		if (ReplayLibrary::Watch(item, why))
		{
			// Out of the way: the replay starts behind the menus.
			Close();
			if (IWindow* menu = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Main))
				menu->Close();
		}
		else
			m_message = L("To watch a replay:") + " " + why;
	}
	if (item.source == ReplayLibrary::Source_Bot)
	{
		// A training replay: take it out of what the bot learned (or keep it after all).
		const bool removing = m_removeIds.count(item.fileName) != 0;
		ImGui::SameLine(0, 8);
		if (removing)
		{
			if (SizedIconButton("##keep", LabUi::Icon_Reset, L("Keep").c_str(), ImVec2(markW, buttonH), true))
				m_removeIds.erase(item.fileName);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Keep it in what the bot learned from").c_str());
		}
		else
		{
			if (SizedIconButton("##remove", LabUi::Icon_Trash, L("Remove").c_str(), ImVec2(markW, buttonH), false))
				m_removeIds.insert(item.fileName);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Take this replay out of what the bot learned from (nothing changes until you save)").c_str());
		}
		if (removing)
		{
			// The row greyed out with a clear tag, so several can be marked before saving.
			draw->AddRectFilled(p, ImVec2(p.x + width - actionsW - 10, p.y + h), Col(kWindowBg, 0.62f), 10.0f);
			// the tag where "VS" is, in the middle of the matchup
			const std::string tag = L("Will be removed");
			const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
			const float vsX = x0 + sideW + midW * 0.5f;
			const ImVec2 tp(vsX - ts.x * 0.5f, p.y + (h - ts.y) * 0.5f);
			draw->AddRectFilled(ImVec2(tp.x - 12, tp.y - 6), ImVec2(tp.x + ts.x + 12, tp.y + ts.y + 6), Col(kWindowBg), 8.0f);
			draw->AddRectFilled(ImVec2(tp.x - 12, tp.y - 6), ImVec2(tp.x + ts.x + 12, tp.y + ts.y + 6), Col(kBad, 0.22f), 8.0f);
			draw->AddRect(ImVec2(tp.x - 12, tp.y - 6), ImVec2(tp.x + ts.x + 12, tp.y + ts.y + 6), Col(kBad, 0.6f), 8.0f);
			draw->AddText(tp, Col(kBad), tag.c_str());
		}
		if (item.fileMissing && ImGui::IsMouseHoveringRect(p, ImVec2(p.x + width - actionsW - 10, p.y + h)))
			ImGui::SetTooltip("%s", L("This replay's file is no longer on this PC, so only its characters and result are known.").c_str());
	}
	else if (item.source == ReplayLibrary::Source_Database)
	{
		ImGui::SameLine(0, 8);
		if (SizedIconButton("##save", LabUi::Icon_Download, L("Save").c_str(), ImVec2(saveW, buttonH), false))
			ReplayLibrary::SaveToArchive(item);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Keep a copy in your archive").c_str());
	}

	ImGui::SetCursorScreenPos(p);
	ImGui::Dummy(ImVec2(width, h));
	ImGui::PopID();
}
