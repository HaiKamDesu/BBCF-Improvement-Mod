#include "ReplayStatsView.h"

#include "DbTheme.h"
#include "Overlay/Widget/LabUi.h"
#include "Core/Localization.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayAi/ReplayBrowser.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Game/ReplayAi/ReplayStats.h"
#include "Game/ReplayFiles/ReplayLibrary.h"
#include "Game/characters.h"
#include "Game/StageCatalog.h"
#include "Audio/MusicCatalog.h"
#include "Palette/ColourSlotArt.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/SteamUserMenu.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using ReplayDb::JsonValue;

namespace ReplayStatsView
{
namespace
{
	const DbTheme::Palette& Pal() { return DbTheme::P(); }
	ImU32 Col(const ImVec4& c, float a = 1.0f) { return DbTheme::Col(c, a); }

	// A checkbox and its words (LabUi's look: a rounded square, filled with the accent when on);
	// one group, so a tooltip set after it covers both.
	bool CheckLabel(const char* label, bool* value)
	{
		ImGui::BeginGroup();
		ImGui::PushID(label);
		bool changed = LabUi::Check("##check", value, nullptr);
		ImGui::PopID();
		ImGui::SameLine(0, 6.0f * LabUi::Em());
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));
		if (ImGui::IsItemClicked())
		{
			*value = !*value;
			changed = true;
		}
		ImGui::EndGroup();
		return changed;
	}

	constexpr int kCharacters = 36;
	constexpr int kPageSize = 50;

	// ---- formatting ---------------------------------------------------------------------------

	std::string CharName(int c) { return c >= 0 && c < getCharactersCount() ? getCharacterNameByIndexA(c) : std::string("?"); }

	std::string Lower(const std::string& s)
	{
		std::string out = s;
		for (char& ch : out)
			if ((unsigned char)ch < 0x80)
				ch = (char)tolower((unsigned char)ch);
		return out;
	}

	// 1461586 -> "1,461,586"
	std::string Num(long long n)
	{
		std::string digits = std::to_string(n < 0 ? -n : n), out;
		for (size_t i = 0; i < digits.size(); ++i)
		{
			if (i && (digits.size() - i) % 3 == 0)
				out += ',';
			out += digits[i];
		}
		return (n < 0 ? "-" : "") + out;
	}

	// 1461586 -> "1.46M", 23400 -> "23.4K"
	std::string Short(long long n)
	{
		char buf[32];
		if (n >= 1000000) _snprintf_s(buf, _TRUNCATE, "%.2fM", n / 1e6);
		else if (n >= 10000) _snprintf_s(buf, _TRUNCATE, "%.1fK", n / 1e3);
		else return Num(n);
		return buf;
	}

	std::string Percent(double rate)
	{
		char buf[16];
		_snprintf_s(buf, _TRUNCATE, "%.0f%%", rate * 100.0);
		return buf;
	}

	std::string RankText(long long rank) { return rank > 0 ? std::string(RankName((int)rank)) : L("Unranked"); }
	ImVec4 RankColour(long long rank) { return rank > 0 ? GetVisibleRankColor((uint32_t)rank, false) : Pal().textFaint; }

	time_t ParseUtc(const std::string& text)
	{
		int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
		if (sscanf_s(text.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) < 3 || y < 2000)
			return 0;
		tm t = {};
		t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = h; t.tm_min = mi; t.tm_sec = s;
		return _mkgmtime(&t);
	}

	// "2026-11-14 02:40:36" -> "2 days ago" / "3 months ago"
	std::string Ago(const std::string& when)
	{
		const time_t t = ParseUtc(when);
		if (!t)
			return "-";
		const long long s = (long long)time(nullptr) - (long long)t;
		const long long days = s / 86400;
		if (s < 3600) return L("just now");
		if (s < 86400) return FormatText(L("%d h ago").c_str(), (int)(s / 3600));
		if (days < 2) return L("yesterday");
		if (days < 45) return FormatText(L("%d days ago").c_str(), (int)days);
		if (days < 700) return FormatText(L("%d months ago").c_str(), (int)(days / 30));
		return FormatText(L("%d years ago").c_str(), (int)(days / 365));
	}

	const char* const kMonths[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

	// "2026-11-14 ..." -> "14 Nov 2026"
	std::string Day(const std::string& when)
	{
		int y = 0, m = 0, d = 0;
		if (sscanf_s(when.c_str(), "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12)
			return when;
		char buf[32];
		sprintf_s(buf, "%d %s %d", d, kMonths[m - 1], y);
		return buf;
	}

	std::string MonthLabel(const std::string& ym)   // "2026-03" -> "Mar 26"
	{
		int y = 0, m = 0;
		if (sscanf_s(ym.c_str(), "%d-%d", &y, &m) != 2 || m < 1 || m > 12)
			return ym;
		char buf[16];
		sprintf_s(buf, "%s %02d", kMonths[m - 1], y % 100);
		return buf;
	}

	// ---- drawing pieces -----------------------------------------------------------------------

	float Em() { return ImGui::GetFontSize(); }

	void TextColoured(const ImVec4& c, const std::string& text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, c);
		ImGui::TextUnformatted(text.c_str());
		ImGui::PopStyleColor();
	}

	void TextSized(float scale, const ImVec4& c, const std::string& text)
	{
		LabUi::PushFontPx(ImGui::GetFontSize() * scale);
		TextColoured(c, text);
		ImGui::PopFont();
	}

	// The text cut to fit a width, ending in "..." when it had to be cut (whole UTF-8 letters).
	std::string Fit(const std::string& s, float width, bool* cut = nullptr)
	{
		if (cut)
			*cut = false;
		if (ImGui::CalcTextSize(s.c_str()).x <= width)
			return s;
		if (cut)
			*cut = true;
		const float dots = ImGui::CalcTextSize("...").x;
		size_t lo = 0, hi = s.size();
		// the longest prefix that fits, by halves (on byte positions moved to letter starts)
		auto start = [&](size_t n) { while (n > 0 && n < s.size() && ((unsigned char)s[n] & 0xC0) == 0x80) --n; return n; };
		while (lo < hi)
		{
			const size_t mid = start((lo + hi + 1) / 2);
			if (mid <= lo) break;
			if (ImGui::CalcTextSize(s.c_str(), s.c_str() + mid).x + dots <= width) lo = mid;
			else hi = mid - 1;
		}
		return s.substr(0, start(lo)) + "...";
	}

	// Text at a point, cut to a width; a tooltip with all of it when cut.
	void DrawFitted(ImDrawList* draw, ImVec2 at, float width, const ImVec4& colour, const std::string& text, float scale = 1.0f,
		const std::string& tooltip = std::string())
	{
		LabUi::PushFontPx(ImGui::GetFontSize() * scale);
		bool cut = false;
		const std::string shown = Fit(text, width, &cut);
		draw->AddText(at, Col(colour), shown.c_str());
		const ImVec2 size = ImGui::CalcTextSize(shown.c_str());
		ImGui::PopFont();
		if ((cut || !tooltip.empty()) && ImGui::IsMouseHoveringRect(at, ImVec2(at.x + size.x, at.y + size.y)) && ImGui::IsWindowHovered())
			ImGui::SetTooltip("%s", (tooltip.empty() ? text : tooltip).c_str());
	}

	// A card: a rounded panel with a title (and a soft line under it); EndCard closes it.
	bool BeginCard(const char* id, const std::string& title, const std::string& subtitle, ImVec2 size)
	{
		ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 16));
		const bool open = ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
		if (!title.empty())
		{
			TextSized(1.15f, Pal().text, title);
			if (!subtitle.empty())
			{
				// cut to the card (a big Mod GUI scale), all of it on hover
				bool cut = false;
				TextColoured(Pal().textFaint, Fit(subtitle, ImGui::GetContentRegionAvail().x, &cut));
				if (cut && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", subtitle.c_str());
			}
			ImGui::Dummy(ImVec2(0, 4));
		}
		return open;
	}
	void EndCard() { ImGui::EndChild(); }

	// A pill with the rank's name in its colour.
	void RankBadge(long long rank, float scale = 0.9f)
	{
		const std::string text = RankText(rank);
		LabUi::PushFontPx(ImGui::GetFontSize() * scale);
		const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const ImVec2 size(ts.x + 16, ts.y + 6);
		const ImVec4 c = RankColour(rank);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), Col(c, 0.16f), size.y * 0.5f);
		draw->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), Col(c, 0.55f), size.y * 0.5f);
		draw->AddText(ImVec2(p.x + 8, p.y + 3), Col(c), text.c_str());
		ImGui::Dummy(size);
		ImGui::PopFont();
	}

	// The same pill, drawn at a point (rows).
	void RankBadgeAt(ImDrawList* draw, float x, float midY, long long rank)
	{
		const std::string t = RankText(rank);
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.9f);
		const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
		const ImVec4 c = RankColour(rank);
		const ImVec2 a(x, midY - ts.y * 0.5f - 3), z(x + ts.x + 16, midY + ts.y * 0.5f + 3);
		if (rank > 0)
		{
			draw->AddRectFilled(a, z, Col(c, 0.16f), 99.0f);
			draw->AddRect(a, z, Col(c, 0.55f), 99.0f);
		}
		draw->AddText(ImVec2(x + 8, midY - ts.y * 0.5f), Col(c), t.c_str());
		ImGui::PopFont();
	}

	void Icon(int character, float size)
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImGui::Dummy(ImVec2(size, size));
		if (character >= 0 && character < kCharacters)
			CharacterIcon::Draw(ImGui::GetWindowDrawList(), character, p, ImVec2(p.x + size, p.y + size));
	}

	void Avatar(uint64_t steam, float size)
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + size, p.y + size), Col(Pal().field), size * 0.2f);
		if (steam)
			SteamAvatars::Draw(draw, steam, p, ImVec2(p.x + size, p.y + size));
		ImGui::Dummy(ImVec2(size, size));
	}

	// A win-rate bar drawn at a point: track, the filled part, a mark at 50%.
	void RateBarAt(ImDrawList* draw, float x, float midY, float width, double rate)
	{
		const ImVec4 c = DbTheme::RateColour(rate);
		draw->AddRectFilled(ImVec2(x, midY - 4), ImVec2(x + width, midY + 4), Col(Pal().barTrack), 4.0f);
		draw->AddRectFilled(ImVec2(x, midY - 4), ImVec2(x + (std::max)(8.0f, width * (float)rate), midY + 4), Col(c), 4.0f);
		draw->AddLine(ImVec2(x + width * 0.5f, midY - 6), ImVec2(x + width * 0.5f, midY + 6), Col(Pal().textFaint, 0.7f), 1.0f);
	}

	// A button that looks like a soft chip.
	bool Chip(const std::string& label, bool selected, const char* id = nullptr)
	{
		ImGui::PushStyleColor(ImGuiCol_Button, selected ? Pal().accent : Pal().field);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, selected ? Pal().accentHover : Pal().fieldHover);
		ImGui::PushStyleColor(ImGuiCol_Text, selected ? Pal().accentText : Pal().text);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 99.0f);
		const bool pressed = ImGui::Button(id ? (label + "##" + id).c_str() : label.c_str());
		ImGui::PopStyleVar();
		ImGui::PopStyleColor(3);
		return pressed;
	}

	bool PrimaryButton(const std::string& label, ImVec2 size = ImVec2(0, 0))
	{
		ImGui::PushStyleColor(ImGuiCol_Button, Pal().accent);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Pal().accentHover);
		ImGui::PushStyleColor(ImGuiCol_Text, Pal().accentText);
		const bool pressed = ImGui::Button(label.c_str(), size);
		ImGui::PopStyleColor(3);
		return pressed;
	}

	void Hand() { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }

	// Loading / failed placeholder. Returns true when there is data to draw.
	bool Ready(const ReplayStats::Result& r)
	{
		if (r.json)
			return true;
		if (r.state == ReplayStats::Failed)
		{
			TextColoured(Pal().bad, L("Could not load this."));
			TextColoured(Pal().textFaint, r.error);
		}
		else
		{
			const int dots = (int)(ImGui::GetTime() * 3) % 4;
			TextColoured(Pal().textFaint, L("Loading") + std::string(dots, '.'));
		}
		return false;
	}

	// A message in the middle of the space left.
	void Centred(const std::string& text, const ImVec4& colour)
	{
		const ImVec2 avail = ImGui::GetContentRegionAvail();
		const ImVec2 size = ImGui::CalcTextSize(text.c_str());
		const ImVec2 at = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddText(ImVec2(at.x + (avail.x - size.x) * 0.5f, at.y + (avail.y - size.y) * 0.45f), Col(colour), text.c_str());
		ImGui::Dummy(ImVec2(avail.x, (std::max)(1.0f, avail.y)));
	}

	// A character picker: the icon and name of the chosen one; a grid of icons when opened.
	// allowAny: -1 means "any" (anyText).
	bool CharacterPicker(const char* id, int& character, bool allowAny, const std::string& anyText, float width)
	{
		bool changed = false;
		const std::string shown = character >= 0 ? CharName(character) : anyText;
		// Never narrower than its widest choice (the "any" text in a long translation, or the
		// longest name behind its icon): the same width whatever is picked, so nothing moves.
		{
			float widest = ImGui::CalcTextSize(anyText.c_str()).x;
			for (int c = 0; c < kCharacters; ++c)
				widest = (std::max)(widest, ImGui::CalcTextSize(("      " + CharName(c)).c_str()).x);
			width = (std::max)(width, widest + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetFrameHeight());
		}
		ImGui::SetNextItemWidth(width);
		const float icon = Em() * 1.4f;
		const ImVec2 at = ImGui::GetCursorScreenPos();
		if (ImGui::BeginCombo(id, ((character >= 0 ? "      " : "") + shown).c_str(), ImGuiComboFlags_HeightLargest))
		{
			if (allowAny && ImGui::Selectable(anyText.c_str(), character < 0))
			{
				character = -1;
				changed = true;
			}
			const float cell = Em() * 3.2f;
			const int columns = 6;
			for (int c = 0; c < kCharacters; ++c)
			{
				if (c % columns)
					ImGui::SameLine(0, 4);
				ImGui::PushID(c);
				const ImVec2 p = ImGui::GetCursorScreenPos();
				if (ImGui::Selectable("##c", character == c, 0, ImVec2(cell, cell)))
				{
					character = c;
					changed = true;
				}
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", CharName(c).c_str());
				CharacterIcon::Draw(ImGui::GetWindowDrawList(), c, ImVec2(p.x + 3, p.y + 3), ImVec2(p.x + cell - 3, p.y + cell - 3));
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		const float frameH = ImGui::GetFrameHeight();
		if (character >= 0)
			CharacterIcon::Draw(ImGui::GetWindowDrawList(), character, ImVec2(at.x + 6, at.y + (frameH - icon) * 0.5f),
				ImVec2(at.x + 6 + icon, at.y + (frameH + icon) * 0.5f));
		return changed;
	}

	// A row of labelled filters, every label at the same height: Field("Rank"); control; EndField().
	// A field that would run past the window's edge starts a new row (a big Mod GUI scale or a long
	// translation): its width is the one it had last frame.
	struct Filters
	{
		float y = ImGui::GetCursorPosY();
		bool first = true;
		ImGuiID field = 0;
		int index = 0;
		static std::unordered_map<ImGuiID, float>& Widths() { static std::unordered_map<ImGuiID, float> w; return w; }
		// need > 0: the field's width, when known up front
		void Field(const std::string& label, float need = 0.0f)
		{
			field = ImGui::GetID(("##filterfield" + std::to_string(index++) + label).c_str());   // two " " fields stay apart
			if (need <= 0.0f)
			{
				const auto it = Widths().find(field);
				need = it != Widths().end() ? it->second : 0.0f;
			}
			if (!first && need > 0.0f &&
				ImGui::GetItemRectMax().x + Em() * 1.2f + need > ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x)
				y = ImGui::GetCursorPosY();
			else if (!first)
				ImGui::SameLine(0, Em() * 1.2f);
			first = false;
			ImGui::SetCursorPosY(y);
			// SameLine after a control would push this text down by its frame padding
			ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0;
			ImGui::BeginGroup();
			TextColoured(Pal().textFaint, label);
		}
		void EndField()
		{
			ImGui::EndGroup();
			Widths()[field] = ImGui::GetItemRectSize().x;
		}
	};

	template <size_t N, typename T>
	bool Choice(const char* id, int& value, const T(&choices)[N], float width)
	{
		bool changed = false;
		for (int i = 0; i < (int)N; ++i)   // fits its longest choice in any language
			width = (std::max)(width, ImGui::CalcTextSize(L(choices[i].label).c_str()).x + ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetFrameHeight());
		ImGui::SetNextItemWidth(width);
		if (ImGui::BeginCombo(id, L(choices[value].label).c_str()))
		{
			for (int i = 0; i < (int)N; ++i)
				if (ImGui::Selectable(L(choices[i].label).c_str(), value == i))
				{
					value = i;
					changed = true;
				}
			ImGui::EndCombo();
		}
		return changed;
	}

	// A sortable column title: small capitals, the current one in the accent with an arrow.
	// Returns true when clicked. Cut to the width, with the whole title in a tooltip.
	bool ColumnTitle(const char* id, float x, float y, float width, const std::string& title, bool current, bool desc, bool sortable,
		const std::string& tip = std::string())
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		const float arrow = current ? ImGui::GetFontSize() * 0.9f : 0.0f;
		bool cut = false;
		const std::string shown = Fit(title, width - arrow, &cut);
		const ImVec2 ts = ImGui::CalcTextSize(shown.c_str());
		ImGui::SetCursorScreenPos(ImVec2(x, y));
		bool clicked = false;
		bool hovered = false;
		if (sortable)
		{
			clicked = ImGui::InvisibleButton(id, ImVec2(ts.x + arrow + 2, ts.y + 4));
			hovered = ImGui::IsItemHovered();
		}
		else
			hovered = ImGui::IsMouseHoveringRect(ImVec2(x, y), ImVec2(x + ts.x, y + ts.y)) && ImGui::IsWindowHovered();
		const ImVec4 c = current ? Pal().accentHover : hovered && sortable ? Pal().textSoft : Pal().textFaint;
		draw->AddText(ImVec2(x, y), Col(c), shown.c_str());
		if (current)
		{
			const float ax = x + ts.x + arrow * 0.55f, ay = y + ts.y * 0.5f, s = ts.y * 0.22f;
			if (desc)
				draw->AddTriangleFilled(ImVec2(ax - s, ay - s * 0.6f), ImVec2(ax + s, ay - s * 0.6f), ImVec2(ax, ay + s * 0.8f), Col(c));
			else
				draw->AddTriangleFilled(ImVec2(ax - s, ay + s * 0.6f), ImVec2(ax + s, ay + s * 0.6f), ImVec2(ax, ay - s * 0.8f), Col(c));
		}
		ImGui::PopFont();
		if (hovered)
		{
			std::string text = cut ? title : std::string();
			if (!tip.empty())
				text += (text.empty() ? "" : "\n") + tip;
			if (sortable)
			{
				text += (text.empty() ? "" : "\n") + L("Click to sort by this; again to reverse");
				Hand();
			}
			if (!text.empty())
				ImGui::SetTooltip("%s", text.c_str());
		}
		return clicked;
	}

	// ---- shared state ---------------------------------------------------------------------------

	enum DirSort { Sort_Games, Sort_WinRate, Sort_Rank, Sort_Recent, Sort_Name, Sort_Characters, Sort_Uploads, Sort_Count };
	const char* const kDirSortKeys[Sort_Count] = { "games", "win_rate", "rank", "recent", "name", "characters", "uploads" };

	struct State
	{
		Page page = Page_Overview;   // the page being drawn

		// Players
		char search[64] = "";
		int character = -1;
		int opponent = -1;
		int rankFrom = 0, rankTo = 0;
		int activeChoice = 0;   // kActiveChoices
		int minGames = 50;
		int sort = Sort_Games;
		bool sortDesc = true;
		int pages = 1;          // pages of 50 shown

		// Win rates from games where both players were ranked, or every game
		bool rankedOnly = true;
		bool friendsOnly = false;   // only the asker's Steam friends

		// Overview: matchups list, activity chart
		int muCharacter = -1, muOpponent = -1, muMinGames = 300;
		int muSort = 1;          // 0 matchup (names), 1 win rate, 2 games
		bool muDesc = true;
		bool byYear = false;
		// Favourite colours: leave Colour 1 (every character's default, which tops nearly every
		// character) out of the ranking and the percentages, as the website does
		bool ignoreColour1 = true;

		// Profile
		uint64_t profile = 0;
		Page profileFrom = Page_Players;   // where "Back" goes
		int profileCharacter = -1;
		bool profileRequested = false;
		int pmSort = 1;          // 0 opponent, 1 games, 2 win rate
		int profileYear = 0;     // rank chart: one year, 0 = every year
		uint64_t yearProfile = 0;
		int yearCharacter = -2;  // the player and character profileYear was chosen for
		bool pmDesc = true;
		// The full profile (servers with /api/v2/players/<id>/profile)
		int chSort = 1;          // most played: 0 name, 1 games, 2 win rate, 3 highest rank
		bool chDesc = true;
		int opSort = 1;          // most played against: 0 name, 1 games, 2 win rate, 3 last played
		bool opDesc = true;
		int clock = -1;          // play times: 0 their time, 1 your time, 2 UTC (-1: theirs when known)
		int histLimit = 30;      // matches shown
		std::string histKey;     // the player and character histLimit is for
	};
	State g;
	const Links* g_links = nullptr;   // this frame's
	State g_pickState;                // the bot wizard's own copy of the Players page (DrawPlayerPicker)
	const PickPlayer* g_pick = nullptr;   // set while the wizard draws it: a click picks the player

	struct ActiveChoice { const char* label; int days; };
	const ActiveChoice kActiveChoices[] = { { "Any time", 0 }, { "This week", 7 }, { "This month", 30 }, { "Last 3 months", 90 }, { "This year", 365 } };

	// The names of the players these pages showed (their full Steam name where the replay cut it):
	// a list of replays opened for one of them shows the name, never the bare Steam ID.
	std::map<uint64_t, std::string> g_knownNames;
	void RememberName(uint64_t steam, const std::string& name)
	{
		if (steam && !name.empty())
			g_knownNames[steam] = name;
	}
	std::string KnownName(uint64_t steam)
	{
		const auto it = g_knownNames.find(steam);
		return it == g_knownNames.end() ? std::string() : it->second;
	}

	void ShowReplays(const ReplayQuery& query)
	{
		ReplayQuery q = query;
		if (q.steam && q.name.empty())
			q.name = KnownName(q.steam);
		if (g_links && g_links->showReplays)
			g_links->showReplays(q);
	}

	// The Players page with only these filters (a click on the overview).
	void ShowPlayers(Page& next, int character, int rankFrom, int rankTo, int sort)
	{
		g.search[0] = 0;
		g.character = character;
		g.opponent = -1;
		g.rankFrom = rankFrom;
		g.rankTo = rankTo;
		g.activeChoice = 0;
		g.sort = sort;
		g.sortDesc = sort != Sort_Name;
		g.pages = 1;
		next = Page_Players;
	}

	// The "ranked games only" switch, the same everywhere. available = false: there is nothing
	// ranked to show (greyed, off).
	void RankedSwitch(const char* id, bool available = true)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 4));
		if (!available)
		{
			bool off = false;
			ImGui::BeginDisabled();
			CheckLabel((L("Ignore LV1 / AUTH players") + "##" + id).c_str(), &off);
			ImGui::EndDisabled();
		}
		else
			CheckLabel((L("Ignore LV1 / AUTH players") + "##" + id).c_str(), &g.rankedOnly);
		ImGui::PopStyleVar();
		if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", (available
				? L("Leave out every game where either player was LV1 / AUTH on their character (never ranked it up). This is not \"ranked matches only\": a replay does not say whether it was a ranked or a lobby match, so lobby games between two ranked-up players still count. It leaves out most casual games, which often have lopsided results.")
				: L("Every game here has a LV1 / AUTH player: every game is counted.")).c_str());
	}

	// ---- Overview -------------------------------------------------------------------------------

	struct Overview
	{
		unsigned serial = 0;
		long long replays = 0, players = 0, ranked = 0, up1 = 0, up7 = 0, up30 = 0;
		std::vector<std::pair<std::string, int>> perDay, perMonth;
		struct Char { int c; long long games, wins, players, topPlayers; };
		std::vector<Char> chars;
		long long games[kCharacters][kCharacters] = {}, wins[kCharacters][kCharacters] = {};
		long long rgames[kCharacters][kCharacters] = {}, rwins[kCharacters][kCharacters] = {};   // ranked games
		std::vector<std::pair<int, long long>> byRank;
		std::string made;
		// Match settings from the replay headers (servers with "tastes", migration 012): stages
		// and music by matches, most first; each character's colour slots and Stylish by appearances.
		bool tastes = false;
		std::vector<std::pair<int, long long>> stages, music;
		long long colours[kCharacters][24] = {};
		long long online = 0, local = 0;
		long long stylish[kCharacters][2] = {};   // [character][0 Technical, 1 Stylish]
	};
	Overview g_over;

	void Convert(const ReplayStats::Result& r)
	{
		if (!r.json || r.serial == g_over.serial)
			return;
		Overview o;
		o.serial = r.serial;
		const JsonValue& j = *r.json;
		o.replays = j.Int("replays"); o.players = j.Int("players"); o.ranked = j.Int("ranked_players");
		o.up1 = j.Int("uploads_1d"); o.up7 = j.Int("uploads_7d"); o.up30 = j.Int("uploads_30d");
		o.made = j.Str("made");
		if (const JsonValue* a = j.Get("uploads_per_day"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 2) o.perDay.emplace_back(v.items[0].text, (int)v.items[1].AsInt());
		if (const JsonValue* a = j.Get("matches_per_month"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 2) o.perMonth.emplace_back(v.items[0].text, (int)v.items[1].AsInt());
		if (const JsonValue* a = j.Get("characters"))
			for (const JsonValue& v : a->items)
			{
				const int c = (int)v.Int("character", -1);
				if (c >= 0 && c < kCharacters)
					o.chars.push_back({ c, v.Int("games"), v.Int("wins"), v.Int("players"), v.Int("top_players") });
			}
		if (const JsonValue* a = j.Get("matchups"))
			for (const JsonValue& v : a->items)
				if (v.items.size() >= 4)
				{
					const int t = (int)v.items[0].AsInt(), ot = (int)v.items[1].AsInt();
					if (t >= 0 && t < kCharacters && ot >= 0 && ot < kCharacters)
					{
						o.games[t][ot] = v.items[2].AsInt();
						o.wins[t][ot] = v.items[3].AsInt();
						if (v.items.size() >= 6)
						{
							o.rgames[t][ot] = v.items[4].AsInt();
							o.rwins[t][ot] = v.items[5].AsInt();
						}
					}
				}
		if (const JsonValue* a = j.Get("players_by_rank"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 2) o.byRank.emplace_back((int)v.items[0].AsInt(), v.items[1].AsInt());
		if (const JsonValue* a = j.Get("stages"))
		{
			o.tastes = true;
			for (const JsonValue& v : a->items)
				if (v.items.size() == 2) o.stages.emplace_back((int)v.items[0].AsInt(), v.items[1].AsInt());
		}
		if (const JsonValue* a = j.Get("music"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 2) o.music.emplace_back((int)v.items[0].AsInt(), v.items[1].AsInt());
		if (const JsonValue* a = j.Get("colours"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 3)
				{
					const int c = (int)v.items[0].AsInt(), s = (int)v.items[1].AsInt();
					if (c >= 0 && c < kCharacters && s >= 0 && s < 24)
						o.colours[c][s] = v.items[2].AsInt();
				}
		if (const JsonValue* a = j.Get("stylish"))
			for (const JsonValue& v : a->items)
				if (v.items.size() == 3)
				{
					const int c = (int)v.items[0].AsInt();
					if (c >= 0 && c < kCharacters)
					{
						o.stylish[c][1] = v.items[1].AsInt();
						o.stylish[c][0] = v.items[2].AsInt();
					}
				}
		o.online = j.Int("online_matches");
		o.local = j.Int("local_matches");
		g_over = o;
	}

	long long MuGames(int a, int b) { return g.rankedOnly ? g_over.rgames[a][b] : g_over.games[a][b]; }
	long long MuWins(int a, int b) { return g.rankedOnly ? g_over.rwins[a][b] : g_over.wins[a][b]; }

	// A whole card as one button: hovered = brighter border, a click runs it.
	bool CardClicked(const std::string& tip)
	{
		if (!ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
			return false;
		const ImVec2 a = ImGui::GetWindowPos(), z(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
		ImGui::GetWindowDrawList()->AddRect(a, z, Col(Pal().accent, 0.7f), 12.0f, 0, 1.5f);
		Hand();
		ImGui::SetTooltip("%s", tip.c_str());
		return ImGui::IsMouseClicked(0);
	}

	bool StatTile(const char* id, const std::string& value, const std::string& label, const std::string& note, float width,
		const std::string& clickTip, const std::vector<std::pair<std::string, int>>* spark = nullptr)
	{
		const float h = Em() * 6.2f;
		bool clicked = false;
		if (BeginCard(id, "", "", ImVec2(width, h)))
		{
			const float textW = ImGui::GetContentRegionAvail().x;
			TextColoured(Pal().textSoft, Fit(label, textW));
			TextSized(2.0f, Pal().text, Fit(value, textW / 2.0f));
			TextColoured(Pal().textFaint, Fit(note, textW));
			bool sparkTip = false;
			// the bars start right of the words (a big Mod GUI scale makes them wider)
			const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
			const float wordsEnd = 20 + (std::max)(ImGui::CalcTextSize(label.c_str()).x, ImGui::CalcTextSize(note.c_str()).x) + Em() * 0.8f;
			if (spark && spark->size() > 1 && ws.x - 18 - (std::max)(ws.x * 0.52f, wordsEnd) >= Em() * 3)
			{
				// the last 30 days as a small area under the numbers
				const float x0 = wp.x + (std::max)(ws.x * 0.52f, wordsEnd), x1 = wp.x + ws.x - 18, y0 = wp.y + 18, y1 = wp.y + ws.y - 18;
				const size_t n = (std::min)((size_t)30, spark->size());
				const size_t first = spark->size() - n;
				int top = 1;
				for (size_t i = first; i < spark->size(); ++i) top = (std::max)(top, (*spark)[i].second);
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const float bw = (x1 - x0) / n;
				for (size_t i = 0; i < n; ++i)
				{
					const float v = (float)(*spark)[first + i].second / top;
					draw->AddRectFilled(ImVec2(x0 + i * bw + 1, y1 - (y1 - y0) * v), ImVec2(x0 + (i + 1) * bw - 1, y1), Col(Pal().accent, 0.25f + 0.55f * v), 2.0f);
				}
				if (ImGui::IsWindowHovered())
				{
					const float mx = ImGui::GetIO().MousePos.x;
					if (mx >= x0 && mx < x1)
					{
						const size_t i = first + (size_t)((mx - x0) / bw);
						if (i < spark->size())
						{
							ImGui::SetTooltip("%s: %s %s\n%s", Day((*spark)[i].first).c_str(), Num((*spark)[i].second).c_str(), L("uploads").c_str(), clickTip.c_str());
							sparkTip = true;
						}
					}
				}
			}
			if (!sparkTip)
				clicked = CardClicked(clickTip);
			else
			{
				Hand();
				clicked = ImGui::IsMouseClicked(0);
			}
		}
		EndCard();
		return clicked;
	}

	// Right-click menu of a character (overview).
	void CharacterMenu(int c, Page& next)
	{
		ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through

		if (ImGui::BeginPopup("##charmenu"))
		{
			TextColoured(Pal().textFaint, CharName(c));
			if (ImGui::MenuItem(FormatText(L("See %s replays").c_str(), CharName(c).c_str()).c_str()))
			{
				ReplayQuery q;
				q.character = c;
				ShowReplays(q);
			}
			if (ImGui::MenuItem(FormatText(L("%s players").c_str(), CharName(c).c_str()).c_str()))
				ShowPlayers(next, c, 0, 0, Sort_Games);
			if (ImGui::MenuItem(FormatText(L("Best %s players").c_str(), CharName(c).c_str()).c_str()))
				ShowPlayers(next, c, 0, 0, Sort_WinRate);
			if (ImGui::MenuItem(FormatText(L("%s matchups").c_str(), CharName(c).c_str()).c_str()))
			{
				g.muCharacter = c;
				g.muOpponent = -1;
			}
			ImGui::EndPopup();
		}
	}

	void DrawCharactersCard(float width, float height, Page& next)
	{
		static int s_menuChar = -1;
		if (BeginCard("chars", L("Characters"), L("Play rate and win rate. Click one for its replays."), ImVec2(width, height)))
		{
			long long total = 0, top = 1;
			for (const auto& c : g_over.chars) { total += c.games; top = (std::max)(top, c.games); }
			ImGui::BeginChild("list", ImVec2(0, 0), ImGuiChildFlags_None);
			const float icon = Em() * 1.9f;
			// right of the bar: "6%  51% wins", room measured so a long translation isn't cut
			const float figuresW = ImGui::CalcTextSize("100%").x + Em() + ImGui::CalcTextSize(FormatText(L("%s wins").c_str(), "100%").c_str()).x
				+ ImGui::GetStyle().ItemSpacing.x * 2 + Em() * 0.5f;
			const float nameW = Em() * 7.5f, barW = (std::max)(60.0f, ImGui::GetContentRegionAvail().x - icon - nameW - (std::max)(Em() * 9.5f, figuresW));
			ImDrawList* draw = ImGui::GetWindowDrawList();
			for (const auto& c : g_over.chars)
			{
				ImGui::PushID(c.c);
				const ImVec2 rowStart = ImGui::GetCursorScreenPos();
				const float rowW = ImGui::GetContentRegionAvail().x;
				const bool hovered = ImGui::IsMouseHoveringRect(rowStart, ImVec2(rowStart.x + rowW, rowStart.y + icon)) && ImGui::IsWindowHovered();
				if (hovered)
					draw->AddRectFilled(ImVec2(rowStart.x - 4, rowStart.y - 2), ImVec2(rowStart.x + rowW, rowStart.y + icon + 2), Col(Pal().rowHover), 6.0f);
				Icon(c.c, icon);
				ImGui::SameLine();
				ImGui::BeginGroup();
				ImGui::Dummy(ImVec2(0, (icon - Em()) * 0.5f - 4));
				ImGui::TextUnformatted(CharName(c.c).c_str());
				ImGui::EndGroup();
				ImGui::SameLine(icon + nameW);
				ImGui::BeginGroup();
				ImGui::Dummy(ImVec2(0, icon * 0.5f - 5));
				const ImVec2 bp = ImGui::GetCursorScreenPos();
				draw->AddRectFilled(bp, ImVec2(bp.x + barW, bp.y + 10), Col(Pal().barTrack), 5.0f);
				draw->AddRectFilled(bp, ImVec2(bp.x + (std::max)(10.0f, barW * (float)c.games / top), bp.y + 10), Col(Pal().accent), 5.0f);
				ImGui::Dummy(ImVec2(barW, 10));
				ImGui::EndGroup();
				ImGui::SameLine();
				ImGui::BeginGroup();
				ImGui::Dummy(ImVec2(0, (icon - Em()) * 0.5f - 4));
				const double share = total ? (double)c.games / total : 0, rate = c.games ? (double)c.wins / c.games : 0;
				TextColoured(Pal().textSoft, Percent(share));
				ImGui::SameLine(0, Em());
				TextColoured(DbTheme::RateColour(rate), FormatText(L("%s wins").c_str(), Percent(rate).c_str()));
				ImGui::EndGroup();
				if (hovered)
				{
					Hand();
					ImGui::SetTooltip("%s\n%s %s (%s %s)\n%s %s\n%s %s\n\n%s\n%s", CharName(c.c).c_str(),
						Num(c.games).c_str(), L("games played").c_str(), Percent(share).c_str(), L("of all").c_str(),
						Num(c.players).c_str(), L("players").c_str(),
						Num(c.topPlayers).c_str(), L("players ranked Leader or above").c_str(),
						L("Click: their replays").c_str(), L("Right-click: players, matchups").c_str());
					if (ImGui::IsMouseClicked(0))
					{
						ReplayQuery q;
						q.character = c.c;
						ShowReplays(q);
					}
					if (ImGui::IsMouseClicked(1))
					{
						s_menuChar = c.c;
						ImGui::OpenPopup("##charmenu");
					}
				}
				ImGui::PopID();
			}
			if (s_menuChar >= 0)
			{
				ImGui::PushID(s_menuChar);
				CharacterMenu(s_menuChar, next);
				ImGui::PopID();
			}
			ImGui::EndChild();
		}
		EndCard();
	}

	// Every matchup in the database as a list: filter by either character, sort by name, win
	// rate or games ("the worst matchup in the game": win rate, lowest first).
	void DrawMatchupsCard(float width, float height)
	{
		if (BeginCard("matchups", L("Matchups"), L("How each character does against each other one. Click a matchup for its replays."), ImVec2(width, height)))
		{
			Filters f;
			f.Field(L("Character"));
			CharacterPicker("##muc", g.muCharacter, true, L("Any character"), Em() * 11);
			f.EndField();
			f.Field(L("Against"));
			CharacterPicker("##muo", g.muOpponent, true, L("Any character"), Em() * 11);
			f.EndField();
			f.Field(L("Games, at least"));
			ImGui::SetNextItemWidth(Em() * 7);
			ImGui::InputInt("##mug", &g.muMinGames, 100, 1000);
			g.muMinGames = (std::max)(0, g.muMinGames);
			f.EndField();
			f.Field(" ", ImGui::CalcTextSize(L("Ignore LV1 / AUTH players").c_str()).x + ImGui::GetFrameHeight() + 12);
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
			RankedSwitch("mu");
			f.EndField();
			ImGui::Dummy(ImVec2(0, 2));

			struct Row { int a, b; long long games, wins; double rate; };
			std::vector<Row> rows;
			rows.reserve(kCharacters * kCharacters);
			for (int a = 0; a < kCharacters; ++a)
			{
				if (g.muCharacter >= 0 && a != g.muCharacter) continue;
				for (int b = 0; b < kCharacters; ++b)
				{
					if (a == b || (g.muOpponent >= 0 && b != g.muOpponent)) continue;
					const long long gm = MuGames(a, b);
					if (gm <= 0 || gm < g.muMinGames) continue;
					rows.push_back({ a, b, gm, MuWins(a, b), (double)MuWins(a, b) / gm });
				}
			}
			std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) {
				int c = 0;
				if (g.muSort == 0) c = x.a != y.a ? (CharName(x.a) < CharName(y.a) ? -1 : 1) : x.b != y.b ? (CharName(x.b) < CharName(y.b) ? -1 : 1) : 0;
				else if (g.muSort == 1) c = x.rate < y.rate ? -1 : x.rate > y.rate ? 1 : 0;
				else c = x.games < y.games ? -1 : x.games > y.games ? 1 : 0;
				if (c == 0) return x.games > y.games;
				return g.muDesc ? c > 0 : c < 0;
			});

			// Column titles
			const float icon = Em() * 1.6f;
			const ImVec2 o = ImGui::GetCursorScreenPos();
			const float w = ImGui::GetContentRegionAvail().x - Em();   // room for the scrollbar
			const float gamesW = Em() * 6.5f, rateW = (std::max)(Em() * 9, w * 0.32f), nameW = w - gamesW - rateW;
			const float xRate = o.x + nameW, xGames = o.x + nameW + rateW;
			auto title = [&](const char* id, float x, float cw, const std::string& t, int key) {
				if (ColumnTitle(id, x, o.y, cw, t, g.muSort == key, g.muDesc, true))
				{
					if (g.muSort == key) g.muDesc = !g.muDesc;
					else { g.muSort = key; g.muDesc = key != 0; }
				}
			};
			title("##t0", o.x, nameW, L("MATCHUP"), 0);
			title("##t1", xRate, rateW, L("WIN RATE"), 1);
			title("##t2", xGames, gamesW, L("GAMES"), 2);
			ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + Em() * 1.1f));
			ImGui::Dummy(ImVec2(w, 0));

			ImGui::BeginChild("rows", ImVec2(0, 0));
			if (rows.empty())
				Centred(g.muMinGames > 0 ? L("No matchup has that many games. Lower \"Games, at least\".") : L("No games yet."), Pal().textSoft);
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float rowH = icon + 6;
			ImGuiListClipper clipper;
			clipper.Begin((int)rows.size(), rowH + ImGui::GetStyle().ItemSpacing.y);
			while (clipper.Step())
				for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
				{
					const Row& r = rows[i];
					ImGui::PushID(i);
					const ImVec2 p = ImGui::GetCursorScreenPos();
					const bool clicked = ImGui::InvisibleButton("mu", ImVec2(w, rowH));
					const bool hovered = ImGui::IsItemHovered();
					if (hovered)
						draw->AddRectFilled(ImVec2(p.x - 4, p.y), ImVec2(p.x + w, p.y + rowH), Col(Pal().rowHover), 6.0f);
					const float mid = p.y + rowH * 0.5f;
					float x = p.x;
					CharacterIcon::Draw(draw, r.a, ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f), true);   // faces B
					x += icon + 8;
					const std::string a = CharName(r.a), vs = L("vs"), b = CharName(r.b);
					const float textY = mid - Em() * 0.5f;
					// the names cut to their columns (a big Mod GUI scale), never under the bar
					const float vsX = p.x + (std::max)(icon + 8 + Em() * 6.5f, (nameW - icon * 2) * 0.42f);
					draw->AddText(ImVec2(x, textY), Col(Pal().text), Fit(a, vsX - x - 6).c_str());
					x = vsX;
					draw->AddText(ImVec2(x, textY), Col(Pal().textFaint), vs.c_str());
					x += ImGui::CalcTextSize(vs.c_str()).x + 10;
					CharacterIcon::Draw(draw, r.b, ImVec2(x, mid - icon * 0.5f), ImVec2(x + icon, mid + icon * 0.5f));
					x += icon + 8;
					draw->AddText(ImVec2(x, textY), Col(Pal().textSoft), Fit(b, xRate - x - 8).c_str());
					const float barW = rateW - Em() * 4;
					const ImVec4 rc = DbTheme::RateColour(0.5 + (r.rate - 0.5) * 2.5);
					RateBarAt(draw, xRate, mid, barW, r.rate);
					draw->AddText(ImVec2(xRate + barW + 10, textY), Col(rc), Percent(r.rate).c_str());
					draw->AddText(ImVec2(xGames, textY), Col(Pal().textSoft), Short(r.games).c_str());
					if (hovered)
					{
						Hand();
						ImGui::SetTooltip("%s\n%s\n\n%s", FormatText(L("%s wins %s against %s").c_str(), a.c_str(), Percent(r.rate).c_str(), b.c_str()).c_str(),
							FormatText(L("%s wins out of %s games").c_str(), Num(r.wins).c_str(), Num(r.games).c_str()).c_str(),
							L("Click: the replays of this matchup").c_str());
					}
					if (clicked)
					{
						ReplayQuery q;
						q.character = r.a;
						q.opponent = r.b;
						ShowReplays(q);
					}
					ImGui::PopID();
				}
			ImGui::EndChild();
		}
		EndCard();
	}

	void DrawRanksCard(float width, float height, Page& next)
	{
		if (BeginCard("ranks", L("Players by rank"), L("Each player at their highest rank. Click a bar to list them."), ImVec2(width, height)))
		{
			// LV1-35 in groups, then each named rank.
			struct Bucket { std::string label; long long n; ImVec4 colour; int from, to; };
			std::vector<Bucket> b;
			const int groups[][2] = { { 1, 9 }, { 10, 19 }, { 20, 29 }, { 30, 35 } };
			for (auto& gr : groups)
			{
				long long n = 0;
				for (auto& r : g_over.byRank) if (r.first >= gr[0] && r.first <= gr[1]) n += r.second;
				b.push_back({ FormatText("LV%d-%d", gr[0], gr[1]), n, RankColour(gr[1]), gr[0], gr[1] });
			}
			for (int rank = 36; rank <= 40; ++rank)
			{
				long long n = 0;
				for (auto& r : g_over.byRank) if (r.first == rank) n += r.second;
				b.push_back({ RankText(rank), n, RankColour(rank), rank, rank });
			}
			long long top = 1;
			for (auto& x : b) top = (std::max)(top, x.n);
			const ImVec2 avail = ImGui::GetContentRegionAvail();
			const float labelH = Em() * 2.6f;
			const float bw = avail.x / b.size();
			const ImVec2 o = ImGui::GetCursorScreenPos();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float chartH = avail.y - labelH;
			for (size_t i = 0; i < b.size(); ++i)
			{
				const bool hover = ImGui::IsMouseHoveringRect(ImVec2(o.x + i * bw, o.y), ImVec2(o.x + (i + 1) * bw, o.y + avail.y)) && ImGui::IsWindowHovered();
				const float h = (std::max)(2.0f, chartH * 0.85f * (float)b[i].n / top);
				const ImVec2 a(o.x + i * bw + bw * 0.18f, o.y + chartH - h), z(o.x + (i + 1) * bw - bw * 0.18f, o.y + chartH);
				draw->AddRectFilled(a, z, Col(b[i].colour, hover ? 1.0f : 0.8f), 4.0f, ImDrawFlags_RoundCornersTop);
				const std::string n = Short(b[i].n);
				const ImVec2 ns = ImGui::CalcTextSize(n.c_str());
				draw->AddText(ImVec2(o.x + i * bw + (bw - ns.x) * 0.5f, a.y - ns.y - 2), Col(hover ? Pal().text : Pal().textSoft), n.c_str());
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
				const ImVec2 ls = ImGui::CalcTextSize(b[i].label.c_str());
				draw->AddText(ImVec2(o.x + i * bw + (bw - ls.x) * 0.5f, o.y + chartH + 6), Col(b[i].colour), b[i].label.c_str());
				ImGui::PopFont();
				if (hover)
				{
					Hand();
					ImGui::SetTooltip("%s: %s %s\n%s", b[i].label.c_str(), Num(b[i].n).c_str(), L("players").c_str(), L("Click: list them").c_str());
					if (ImGui::IsMouseClicked(0))
						ShowPlayers(next, -1, b[i].from, b[i].to, Sort_Rank);
				}
			}
			ImGui::Dummy(avail);
		}
		EndCard();
	}

	int YyyyMmDd(int y, int m, int d) { return y * 10000 + m * 100 + d; }

	void DrawActivityCard(float width, float height)
	{
		if (BeginCard("activity", g.byYear ? L("Matches per year") : L("Matches per month"),
			L("When the replays in the database were played. Click a bar for its replays."), ImVec2(width, height)))
		{
			// Months or years (a chip pair at the card's top right).
			{
				const ImVec2 keep = ImGui::GetCursorPos();
				const float chipsW = ImGui::CalcTextSize(L("Months").c_str()).x + ImGui::CalcTextSize(L("Years").c_str()).x + 60;
				ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - chipsW - 20, 16));
				if (Chip(L("Months"), !g.byYear, "m")) g.byYear = false;
				ImGui::SameLine(0, 6);
				if (Chip(L("Years"), g.byYear, "y")) g.byYear = true;
				ImGui::SetCursorPos(keep);
			}
			// The bars: the last 24 months, or every year.
			struct Bar { std::string label, tip; long long n; int from, to; };
			std::vector<Bar> bars;
			if (g.byYear)
			{
				std::map<int, long long> years;
				for (const auto& m : g_over.perMonth)
				{
					int y = 0, mo = 0;
					if (sscanf_s(m.first.c_str(), "%d-%d", &y, &mo) == 2)
						years[y] += m.second;
				}
				for (const auto& y : years)
					bars.push_back({ std::to_string(y.first), std::to_string(y.first), y.second, YyyyMmDd(y.first, 1, 1), YyyyMmDd(y.first, 12, 31) });
			}
			else
			{
				const size_t n = (std::min)((size_t)24, g_over.perMonth.size());
				for (size_t i = g_over.perMonth.size() - n; i < g_over.perMonth.size(); ++i)
				{
					const auto& m = g_over.perMonth[i];
					int y = 0, mo = 0;
					sscanf_s(m.first.c_str(), "%d-%d", &y, &mo);
					bars.push_back({ MonthLabel(m.first), MonthLabel(m.first), m.second, YyyyMmDd(y, mo, 1), YyyyMmDd(y, mo, 31) });
				}
			}
			long long top = 1;
			for (const Bar& b : bars) top = (std::max)(top, b.n);
			const ImVec2 avail = ImGui::GetContentRegionAvail();
			const ImVec2 o = ImGui::GetCursorScreenPos();
			const float labelH = Em() * 1.6f, chartH = avail.y - labelH;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const size_t n = bars.size();
			const float bw = n ? avail.x / n : avail.x;
			// every label when they fit, else every few
			const int every = (std::max)(1, (int)std::ceil(Em() * 3.2f / (std::max)(1.0f, bw)));
			float lastLabelEnd = -1e9f;
			for (size_t i = 0; i < n; ++i)
			{
				const float h = (std::max)(2.0f, chartH * 0.92f * bars[i].n / top);
				const ImVec2 a(o.x + i * bw + bw * 0.15f, o.y + chartH - h), z(o.x + (i + 1) * bw - bw * 0.15f, o.y + chartH);
				const bool hover = ImGui::IsMouseHoveringRect(ImVec2(o.x + i * bw, o.y), ImVec2(o.x + (i + 1) * bw, o.y + avail.y)) && ImGui::IsWindowHovered();
				draw->AddRectFilled(a, z, Col(Pal().accent, hover ? 1.0f : 0.7f), 3.0f, ImDrawFlags_RoundCornersTop);
				if (g.byYear)
				{
					const std::string v = Short(bars[i].n);
					const ImVec2 vs = ImGui::CalcTextSize(v.c_str());
					draw->AddText(ImVec2(o.x + i * bw + (bw - vs.x) * 0.5f, a.y - vs.y - 2), Col(Pal().textSoft), v.c_str());
				}
				if (hover)
				{
					Hand();
					ImGui::SetTooltip("%s: %s %s\n%s", bars[i].tip.c_str(), Num(bars[i].n).c_str(), L("matches").c_str(), L("Click: the replays played then").c_str());
					if (ImGui::IsMouseClicked(0))
					{
						ReplayQuery q;
						q.dateFrom = bars[i].from;
						q.dateTo = bars[i].to;
						ShowReplays(q);
					}
				}
				if (i % every == 0 || i == n - 1)
				{
					LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
					const ImVec2 ls = ImGui::CalcTextSize(bars[i].label.c_str());
					const float lx = o.x + i * bw + (bw - ls.x) * 0.5f;
					if (lx > lastLabelEnd + 8)   // the last one only when it does not run into the one before
					{
						draw->AddText(ImVec2(lx, o.y + chartH + 4), Col(Pal().textFaint), bars[i].label.c_str());
						lastLabelEnd = lx + ls.x;
					}
					ImGui::PopFont();
				}
			}
			ImGui::Dummy(avail);
		}
		EndCard();
	}

	// The website's overview under the first screen (servers with migration 012): biggest
	// rivalries, how the matches were played, stages, music, favourite colours. Defined with the
	// profile's helpers further down.
	int Capability(const char* key);
	float DrawOverviewMore(float width, Page& next);

	void DrawOverview(Page& next)
	{
		const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/stats/overview", 600);
		Convert(r);
		if (!r.json)
		{
			Ready(r);
			return;
		}
		// With the website's further sections the page scrolls, as the site does; the first screen
		// keeps its layout (sized from the window's height, not from what follows).
		const bool more = Capability("rivalries") == 1 || (Capability("tastes") == 1 && g_over.tastes);
		const float pageH = ImGui::GetContentRegionAvail().y;
		if (more)
			ImGui::BeginChild("ovpage", ImVec2(0, 0), ImGuiChildFlags_None);
		const float gap = ImGui::GetStyle().ItemSpacing.x;
		const float w = ImGui::GetContentRegionAvail().x - (more ? ImGui::GetStyle().ScrollbarSize + 4 : 0);
		const float tile = (w - gap * 3) / 4;
		if (StatTile("t1", Num(g_over.replays), L("Replays"), L("every match uploaded so far"), tile, L("Click: the newest replays")))
			ShowReplays(ReplayQuery());
		ImGui::SameLine();
		if (StatTile("t2", Num(g_over.players), L("Players"), FormatText(L("%s of them above LV1").c_str(), Num(g_over.ranked).c_str()), tile, L("Click: every player")))
			ShowPlayers(next, -1, 0, 0, Sort_Games);
		ImGui::SameLine();
		ReplayQuery newest;
		newest.newestUpload = true;
		if (StatTile("t3", Num(g_over.up7), L("Uploaded this week"), FormatText(L("%s today").c_str(), Num(g_over.up1).c_str()), tile, L("Click: the newest uploads"), &g_over.perDay))
			ShowReplays(newest);
		ImGui::SameLine();
		if (StatTile("t4", Num(g_over.up30), L("Uploaded this month"), L("last 30 days"), tile, L("Click: the newest uploads")))
			ShowReplays(newest);
		ImGui::Dummy(ImVec2(0, 2));
		const float rest = pageH - ImGui::GetCursorPosY();
		const float rowH = (std::max)(Em() * 22, rest * 0.58f);
		DrawCharactersCard((w - gap) * 0.40f, rowH, next);
		ImGui::SameLine();
		DrawMatchupsCard((w - gap) * 0.60f, rowH);
		const float h2 = (std::max)(Em() * 14, rest - rowH - ImGui::GetStyle().ItemSpacing.y - 4);
		DrawRanksCard((w - gap) * 0.40f, h2, next);
		ImGui::SameLine();
		DrawActivityCard((w - gap) * 0.60f, h2);
		if (more)
		{
			DrawOverviewMore(w, next);
			ImGui::EndChild();
		}
	}

	// ---- Players ----------------------------------------------------------------------------------

	// The characters whose name contains the search (3 letters or more): "koko" also finds
	// everyone who plays Kokonoe.
	std::vector<int> CharactersNamed(const std::string& text)
	{
		std::vector<int> out;
		const std::string t = Lower(text);
		if (t.size() < 3)
			return out;
		for (int c = 0; c < kCharacters; ++c)
			if (Lower(CharName(c)).find(t) != std::string::npos)
				out.push_back(c);
		return out;
	}

	// The search box as a Steam account: a Steam ID, a profile link, or a custom profile link
	// (steamcommunity.com/id/<name>, asked of Steam once). 0 = not one; *pending while Steam is
	// being asked; *failed when Steam does not know the link.
	uint64_t SearchedSteam(bool* pending = nullptr, bool* failed = nullptr)
	{
		if (pending) *pending = false;
		if (failed) *failed = false;
		uint64_t id = 0;
		if (ReplayDb::ParseSteamId(g.search, id))
			return id;
		const std::string text = g.search;
		if (text.find("steamcommunity.com/id/") == std::string::npos)
			return 0;
		static std::mutex mutex;
		static std::map<std::string, uint64_t> resolved;   // link -> id, 0 = Steam does not know it
		// Asked once the link has stopped changing for a moment: not once per letter typed
		// (Steam turns away a burst of requests).
		static std::string s_typed;
		static double s_typedAt = 0;
		if (text != s_typed)
		{
			s_typed = text;
			s_typedAt = ImGui::GetTime();
		}
		std::lock_guard<std::mutex> lock(mutex);
		auto it = resolved.find(text);
		if (it == resolved.end() && ImGui::GetTime() - s_typedAt < 0.7)
		{
			if (pending) *pending = true;
			return 0;
		}
		if (it == resolved.end())
		{
			resolved[text] = ~0ull;   // asking
			std::thread([text]() {
				uint64_t out = 0;
				if (!ReplayDb::ResolveSteamLink(text, out))
					out = 0;
				std::lock_guard<std::mutex> lock(mutex);
				resolved[text] = out;
			}).detach();
			if (pending) *pending = true;
			return 0;
		}
		if (it->second == ~0ull)
		{
			if (pending) *pending = true;
			return 0;
		}
		if (!it->second && failed)
			*failed = true;
		return it->second;
	}

	// steams: only these accounts (a comma list), for the Steam friends a chunk at a time.
	std::string DirectoryPath(int page, const std::string& steams = std::string())
	{
		std::string p = "/api/v2/directory?limit=" + std::to_string(kPageSize) + "&offset=" + std::to_string(page * kPageSize) +
			"&sort=" + kDirSortKeys[g.sort] + (g.sortDesc ? "&order=desc" : "&order=asc") + (g.rankedOnly ? "&ranked=1" : "");
		if (g.character >= 0) p += "&character=" + std::to_string(g.character);
		if (g.opponent >= 0) p += "&opponent=" + std::to_string(g.opponent);
		bool linkPending = false;
		const uint64_t account = SearchedSteam(&linkPending);
		if (account || linkPending)
		{
			// One account asked for by its Steam ID: shown whatever its game count or last game.
			p += "&steam=" + std::to_string(account);
			return p;
		}
		if (!steams.empty()) p += "&steam=" + steams;
		if (g.minGames > 0) p += "&min_games=" + std::to_string(g.minGames);
		if (g.rankFrom > 0) p += "&min_rank=" + std::to_string(g.rankFrom);
		if (g.rankTo > 0) p += "&max_rank=" + std::to_string(g.rankTo);
		if (kActiveChoices[g.activeChoice].days > 0) p += "&active_days=" + std::to_string(kActiveChoices[g.activeChoice].days);
		if (strlen(g.search) >= 2)
		{
			p += "&q=" + ReplayStats::Escape(g.search);
			std::string plays;
			for (int c : CharactersNamed(g.search))
				plays += (plays.empty() ? "" : ",") + std::to_string(c);
			if (!plays.empty())
				p += "&plays=" + plays;
		}
		return p;
	}

	// What the list shows, in a few words: "Kokonoe players against Ragna, best win rate first".
	std::string ListTitle()
	{
		std::string who = g.character >= 0 ? FormatText(L("%s players").c_str(), CharName(g.character).c_str()) : L("Players");
		if (g.opponent >= 0)
			who += " " + FormatText(L("against %s").c_str(), CharName(g.opponent).c_str());
		const char* order = "";
		switch (g.sort)
		{
		case Sort_Games: order = g.sortDesc ? "most games first" : "fewest games first"; break;
		case Sort_WinRate: order = g.sortDesc ? "best win rate first" : "worst win rate first"; break;
		case Sort_Rank: order = g.sortDesc ? "highest rank first" : "lowest rank first"; break;
		case Sort_Recent: order = g.sortDesc ? "played most recently first" : "played longest ago first"; break;
		case Sort_Name: order = g.sortDesc ? "by name, Z to A" : "by name, A to Z"; break;
		case Sort_Characters: order = g.sortDesc ? "most characters first" : "fewest characters first"; break;
		case Sort_Uploads: order = g.sortDesc ? "most uploads first" : "fewest uploads first"; break;
		}
		if (SearchedSteam())
			return L("The player with that Steam ID");
		if (g.friendsOnly)
			who = g.character >= 0 ? FormatText(L("Your Steam friends who play %s").c_str(), CharName(g.character).c_str()) : L("Your Steam friends");
		// A name search lists the closest names first; the sort orders each group.
		if (strlen(g.search) >= 2)
			return who + ", " + L("closest names first, then") + " " + L(order);
		return who + ", " + L(order);
	}

	// The columns of the player list, shared by the titles and the rows.
	struct PlayerColumns
	{
		float pos, avatar, name, chars, rank, rate, games, uploads, last, right;
		bool showUploads = true;
		PlayerColumns(float x, float width)
		{
			const float em = Em();
			pos = x + 12;
			avatar = x + em * 3.0f;
			name = avatar + em * 2.4f + 12;
			// Too narrow for the names (a big Mod GUI scale): the uploads column goes first, then
			// the characters column narrows to its first icons.
			float charsW = (std::max)(em * 7.0f, (std::min)(em * 15.0f, width * 0.17f));
			const float fixedW = em * (7.5f + 6.5f + 6.5f + 9.5f + 7.0f);
			if (x + width - fixedW - charsW - name < em * 10.0f)
				showUploads = false;
			if (x + width - fixedW + em * 6.5f - charsW - name < em * 10.0f)
				charsW = em * 4.5f;
			right = x + width;
			last = right - em * 7.5f;
			uploads = showUploads ? last - em * 6.5f : last;
			games = uploads - em * 6.5f;
			rate = games - em * 9.5f;
			rank = rate - em * 7.0f;
			chars = rank - charsW;
		}
	};

	void CharacterIconsAt(ImDrawList* draw, const JsonValue* list, float x, float midY, float width)
	{
		if (!list || list->items.empty())
			return;
		const float ic = Em() * 1.55f, step = ic + 3;
		const int fit = (std::max)(1, (int)((width - Em() * 2.2f) / step));
		const int count = (int)list->items.size();
		const int shown = count <= fit + 1 ? (std::min)(count, (int)(width / step)) : fit;
		for (int i = 0; i < shown; ++i)
		{
			const JsonValue& c = list->items[i];
			if (c.items.empty()) continue;
			const float ix = x + i * step;
			CharacterIcon::Draw(draw, (int)c.items[0].AsInt(), ImVec2(ix, midY - ic * 0.5f), ImVec2(ix + ic, midY + ic * 0.5f));
		}
		if (shown < count)
		{
			const std::string more = "+" + std::to_string(count - shown);
			draw->AddText(ImVec2(x + shown * step + 4, midY - Em() * 0.5f), Col(Pal().textFaint), more.c_str());
		}
		if (ImGui::IsMouseHoveringRect(ImVec2(x, midY - ic * 0.5f), ImVec2(x + width, midY + ic * 0.5f)) && ImGui::IsWindowHovered())
		{
			std::string tip;
			for (const JsonValue& c : list->items)
			{
				if (c.items.size() < 3) continue;
				const long long gm = c.items[1].AsInt(), w = c.items[2].AsInt();
				const long long best = c.items.size() > 3 && !c.items[3].IsNull() ? c.items[3].AsInt() : 0;
				tip += FormatText("%s  -  %s %s, %s %s", CharName((int)c.items[0].AsInt()).c_str(), Num(gm).c_str(), L("games").c_str(),
					Percent(gm ? (double)w / gm : 0).c_str(), L("wins").c_str());
				if (best > 0)
					tip += ", " + L("best") + " " + RankText(best);
				tip += "\n";
			}
			ImGui::SetTooltip("%s", tip.c_str());
		}
	}

	// One player row: returns 1 when clicked, 2 when right-clicked.
	int PlayerRow(const JsonValue& v, int position, float width)
	{
		const uint64_t steam = _strtoui64(v.Str("steamid64").c_str(), nullptr, 10);
		const float h = Em() * 3.5f;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const PlayerColumns col(p.x, width);
		ImGui::PushID(position);
		const bool clicked = ImGui::InvisibleButton("row", ImVec2(width, h));
		const bool hovered = ImGui::IsItemHovered();
		const bool rightClicked = hovered && ImGui::IsMouseClicked(1);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), Col(hovered ? Pal().rowHover : Pal().row), 10.0f);
		const long long games = v.Int("games"), wins = v.Int("wins");
		const double rate = games ? (double)wins / games : 0;
		const float mid = p.y + h * 0.5f;
		const float line = Em();
		auto text = [&](float at, const ImVec4& c, const std::string& t) { draw->AddText(ImVec2(at, mid - line * 0.5f), Col(c), t.c_str()); };

		text(col.pos, Pal().textFaint, std::to_string(position + 1));
		const float av = Em() * 2.4f;
		draw->AddRectFilled(ImVec2(col.avatar, mid - av * 0.5f), ImVec2(col.avatar + av, mid + av * 0.5f), Col(Pal().field), 6.0f);
		SteamAvatars::Draw(draw, steam, ImVec2(col.avatar, mid - av * 0.5f), ImVec2(col.avatar + av, mid + av * 0.5f));

		// Name, and under it every other name they used.
		const std::string name = FullPlayerName(v.Str("name"), steam);
		RememberName(steam, name);
		std::string aka;
		std::string akaTip;
		if (const JsonValue* names = v.Get("names"))
			for (const JsonValue& n : names->items)
			{
				aka += (aka.empty() ? "" : ", ") + n.text;
				akaTip += "\n  " + n.text;
			}
		const float nameW = col.chars - col.name - Em();
		const float nameScale = 1.08f, akaScale = 0.82f;
		const float nameH = Em() * nameScale, akaH = Em() * akaScale;
		const float top = aka.empty() ? mid - nameH * 0.5f : mid - (nameH + akaH + 2) * 0.5f;
		const std::string fullTip = name + (akaTip.empty() ? "" : "\n\n" + L("Also played as:") + akaTip);
		DrawFitted(draw, ImVec2(col.name, top), nameW, Pal().text, name, nameScale, Fit(name, nameW) != name ? fullTip : std::string());
		if (!aka.empty())
			DrawFitted(draw, ImVec2(col.name, top + nameH + 2), nameW, Pal().textFaint, L("aka") + " " + aka, akaScale, fullTip);

		CharacterIconsAt(draw, v.Get("characters"), col.chars, mid, col.rank - col.chars - Em());
		const JsonValue* lvl = v.Get("max_level");
		RankBadgeAt(draw, col.rank, mid, lvl && !lvl->IsNull() ? lvl->AsInt() : 0);
		const float barW = col.games - col.rate - Em() * 4.2f;
		RateBarAt(draw, col.rate, mid, barW, rate);
		text(col.rate + barW + 10, DbTheme::RateColour(rate), Percent(rate));
		text(col.games, Pal().textSoft, Num(games));
		if (col.showUploads)
			text(col.uploads, Pal().textFaint, Num(v.Int("uploads")));
		text(col.last, Pal().textFaint, Ago(v.Str("last_played")));
		if (hovered)
		{
			Hand();
			if (!ImGui::IsMouseHoveringRect(ImVec2(col.name, p.y), ImVec2(col.rank, p.y + h)))
				ImGui::SetTooltip("%s\n%s: %s - %s (%s)\n\n%s%s%s", name.c_str(), L("Record").c_str(), Num(wins).c_str(), Num(games - wins).c_str(),
					Percent(rate).c_str(), g_pick ? L("Click: the bot plays like them").c_str() : L("Click: their profile").c_str(),
					g_pick ? "" : "\n", g_pick ? "" : L("Right-click: replays, make a bot, Steam").c_str());
		}
		ImGui::PopID();
		ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h + 6));
		ImGui::Dummy(ImVec2(0, 0));
		return clicked ? 1 : rightClicked ? 2 : 0;
	}

	void OpenProfileFrom(uint64_t steam, int character, Page from, Page& next)
	{
		g.profile = steam;
		g.profileCharacter = character;
		g.profileFrom = from;
		next = Page_Profile;
	}

	void DrawPlayers(Page& next)
	{
		bool changed = false;
		Filters f;
		f.Field(L("Search"));
		ImGui::SetNextItemWidth(Em() * 13);
		changed |= ImGui::InputTextWithHint("##search", L("A name, a character, a Steam ID or link").c_str(), g.search, sizeof(g.search));
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Any name a player used. A character's name (3 letters or more) also finds everyone who played that character. A Steam ID or a Steam profile link finds that one account.").c_str());
		f.EndField();
		f.Field(L("Character"));
		changed |= CharacterPicker("##pc", g.character, true, L("Any character"), Em() * 11);
		f.EndField();
		f.Field(L("Against"));
		changed |= CharacterPicker("##po", g.opponent, true, L("Any character"), Em() * 11);
		f.EndField();
		f.Field(L("Best rank, from"));
		changed |= RankPicker("##rf", g.rankFrom, L("Any").c_str(), Em() * 7.5f);
		f.EndField();
		f.Field(L("to"));
		changed |= RankPicker("##rt", g.rankTo, L("Any").c_str(), Em() * 7.5f);
		f.EndField();
		f.Field(L("Games, at least"));
		ImGui::SetNextItemWidth(Em() * 8);
		changed |= ImGui::InputInt("##min", &g.minGames, 50, 500);
		g.minGames = (std::max)(0, g.minGames);
		f.EndField();
		f.Field(L("Played"));
		changed |= Choice("##act", g.activeChoice, kActiveChoices, Em() * 9);
		f.EndField();
		f.Field(" ");
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
		const bool rankedBefore = g.rankedOnly;
		RankedSwitch("players");
		changed |= rankedBefore != g.rankedOnly;
		f.EndField();
		f.Field(" ");
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
		changed |= CheckLabel(L("Friends only").c_str(), &g.friendsOnly);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("Only your Steam friends who have replays on the database.").c_str());
		f.EndField();
		if (changed)
			g.pages = 1;
		ImGui::Dummy(ImVec2(0, 6));

		// What is listed, in words, and for a matchup how it goes overall.
		TextSized(1.25f, Pal().text, ListTitle());
		bool linkPending = false, linkFailed = false;
		const uint64_t account = SearchedSteam(&linkPending, &linkFailed);
		const bool friends = g.friendsOnly && !account && !linkPending;
		// Friends: asked for 50 at a time (the database filters each chunk), put together and
		// sorted here. Everything else: the database's own pages.
		std::vector<ReplayStats::Result> chunks;
		std::vector<const JsonValue*> merged;
		bool chunksReady = true;
		if (friends)
		{
			std::vector<ReplayBrowser::Friend> list = ReplayBrowser::GetFriends();
			for (size_t at = 0; at < list.size(); at += 50)
			{
				std::string ids;
				for (size_t k = at; k < list.size() && k < at + 50; ++k)
					ids += (ids.empty() ? "" : ",") + std::to_string(list[k].steamId);
				chunks.push_back(ReplayStats::Fetch(DirectoryPath(0, ids), 300));
				chunksReady = chunksReady && chunks.back().json != nullptr;
			}
			for (const ReplayStats::Result& r : chunks)
				if (r.json)
					if (const JsonValue* rows = r.json->Get("players"))
						for (const JsonValue& v : rows->items)
							merged.push_back(&v);
			auto rate = [](const JsonValue* v) { const long long gm = v->Int("games"); return gm ? (double)v->Int("wins") / gm : 0.0; };
			auto key = [&](const JsonValue* a, const JsonValue* b) -> int {   // <0: a first
				double x = 0, y = 0;
				switch (g.sort)
				{
				case Sort_WinRate: x = rate(a); y = rate(b); break;
				case Sort_Rank: x = (double)a->Int("max_level"); y = (double)b->Int("max_level"); break;
				case Sort_Recent: { const int c = a->Str("last_played").compare(b->Str("last_played")); x = c; y = 0; break; }
				case Sort_Name: { const int c = Lower(a->Str("name")).compare(Lower(b->Str("name"))); x = c; y = 0; break; }
				case Sort_Characters: x = (double)(a->Get("characters") ? a->Get("characters")->items.size() : 0);
					y = (double)(b->Get("characters") ? b->Get("characters")->items.size() : 0); break;
				case Sort_Uploads: x = (double)a->Int("uploads"); y = (double)b->Int("uploads"); break;
				default: x = (double)a->Int("games"); y = (double)b->Int("games"); break;
				}
				return x == y ? 0 : ((x > y) == g.sortDesc ? -1 : 1);
			};
			std::stable_sort(merged.begin(), merged.end(), [&](const JsonValue* a, const JsonValue* b) { return key(a, b) < 0; });
		}
		const ReplayStats::Result first = friends ? ReplayStats::Result() : ReplayStats::Fetch(DirectoryPath(0), 300);
		{
			std::string sub;
			if (friends)
				sub = FormatText(L("%s players (count)").c_str(), Num((long long)merged.size()).c_str());
			else if (first.json)
			{
				const long long total = first.json->Int("total");
				sub = FormatText(L("%s players (count)").c_str(), Num(total).c_str());
			}
			if (g.character >= 0 && g.opponent >= 0)
			{
				const ReplayStats::Result o = ReplayStats::Fetch("/api/v2/stats/overview", 600);
				Convert(o);
				const long long gm = MuGames(g.character, g.opponent);
				if (gm > 0)
					sub += "  -  " + FormatText(L("%s wins %s of %s games against %s").c_str(), CharName(g.character).c_str(),
						Percent((double)MuWins(g.character, g.opponent) / gm).c_str(), Num(gm).c_str(), CharName(g.opponent).c_str());
			}
			else if (g.character >= 0)
				sub += "  -  " + FormatText(L("numbers on %s only").c_str(), CharName(g.character).c_str());
			const std::vector<int> named = CharactersNamed(g.search);
			if (!named.empty())
			{
				std::string list;
				for (size_t i = 0; i < named.size() && i < 3; ++i)
					list += (i ? ", " : "") + CharName(named[i]);
				sub += "  -  " + FormatText(L("including everyone who played %s").c_str(), list.c_str());
			}
			if (g.rankedOnly)
				sub += "  -  " + L("games with a LV1 / AUTH player left out");
			TextColoured(Pal().textFaint, sub);
		}
		ImGui::Dummy(ImVec2(0, 4));
		if (linkPending)
		{
			TextColoured(Pal().textFaint, L("Asking Steam which account that link is..."));
			return;
		}
		if (linkFailed)
		{
			TextColoured(Pal().bad, L("Steam does not know that profile link."));
			return;
		}
		if (friends && ReplayBrowser::GetFriends().empty())
		{
			TextColoured(Pal().textFaint, L("No Steam friends to list (Steam is not running, or the list is empty)."));
			return;
		}
		if (friends ? !chunksReady : !first.json)
		{
			for (const ReplayStats::Result& r : chunks)
				if (!r.json && !Ready(r))
					break;
			if (!friends)
				Ready(first);
			return;
		}

		// Column titles (click to sort)
		const float width = ImGui::GetContentRegionAvail().x - Em();
		const ImVec2 o = ImGui::GetCursorScreenPos();
		const PlayerColumns col(o.x, width);
		auto title = [&](const char* id, float x, float w, const std::string& t, int key, const std::string& tip = std::string()) {
			if (ColumnTitle(id, x, o.y, w, t, g.sort == key, g.sortDesc, key >= 0, tip) && key >= 0)
			{
				if (g.sort == key) g.sortDesc = !g.sortDesc;
				else { g.sort = key; g.sortDesc = key != Sort_Name; }
				g.pages = 1;
			}
		};
		title("##h0", col.pos, col.avatar - col.pos, "#", -1, L("Place in this list"));
		title("##h1", col.name, col.chars - col.name, L("PLAYER"), Sort_Name);
		title("##h2", col.chars, col.rank - col.chars - 4, L("CHARACTERS"), Sort_Characters, L("Every character they played, most played first"));
		title("##h3", col.rank, col.rate - col.rank - 4, L("BEST RANK"), Sort_Rank, L("The highest rank they reached"));
		title("##h4", col.rate, col.games - col.rate - 4, L("WIN RATE"), Sort_WinRate,
			L("Sorted by win rate adjusted for how many games it comes from: 30 wins out of 40 ranks above 3 out of 3."));
		title("##h5", col.games, col.uploads - col.games - 4, L("GAMES"), Sort_Games);
		if (col.showUploads)
			title("##h7", col.uploads, col.last - col.uploads - 4, L("UPLOADED"), Sort_Uploads,
				L("Replays they uploaded themselves: they were the one who recorded the match"));
		title("##h6", col.last, col.right - col.last, L("LAST PLAYED"), Sort_Recent);
		ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + Em() * 1.2f));
		ImGui::Dummy(ImVec2(width, 0));

		static uint64_t s_menuSteam = 0;
		ImGui::BeginChild("players", ImVec2(0, 0));
		const long long total = friends ? (long long)merged.size() : first.json->Int("total");
		if (total == 0)
			Centred(account ? L("That account has no replays on the database.") : L("No player matches these filters."), Pal().textSoft);
		int position = 0;
		auto row = [&](const JsonValue& v) {
			const int hit = PlayerRow(v, position++, ImGui::GetContentRegionAvail().x);
			const uint64_t steam = _strtoui64(v.Str("steamid64").c_str(), nullptr, 10);
			if (hit == 1 && g_pick)
			{
				std::vector<std::string> names;
				if (const JsonValue* list = v.Get("names"))
					for (const JsonValue& n : list->items)
						names.push_back(n.text);
				(*g_pick)(steam, FullPlayerName(v.Str("name"), steam), names);
			}
			else if (hit == 1)
				OpenProfileFrom(steam, g.character, Page_Players, next);
			else if (hit == 2 && !g_pick)
			{
				s_menuSteam = steam;
				ImGui::OpenPopup("##playermenu");
			}
		};
		if (friends)
			for (const JsonValue* v : merged)
				row(*v);
		else
			for (int page = 0; page < g.pages; ++page)
			{
				const ReplayStats::Result r = page == 0 ? first : ReplayStats::Fetch(DirectoryPath(page), 300);
				if (!r.json)
				{
					Ready(r);
					break;
				}
				if (const JsonValue* list = r.json->Get("players"))
					for (const JsonValue& v : list->items)
						row(v);
			}
		ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through

		if (ImGui::BeginPopup("##playermenu"))
		{
			if (g_links)
				PlayerMenuItems(s_menuSteam, g.character, *g_links, true);
			ImGui::EndPopup();
		}
		if (!friends && position < total && position == g.pages * kPageSize)
		{
			ImGui::Dummy(ImVec2(0, 4));
			if (ImGui::Button(L("Show more").c_str(), ImVec2(ImGui::GetContentRegionAvail().x, 0)))
				++g.pages;
		}
		ImGui::EndChild();
	}

	// ---- Profile ------------------------------------------------------------------------------------

	// A profile tooltip laid out like the website's: a title (with the character's portrait), a
	// grey line under it, label / value rows with the numbers coloured, and what a click does at
	// the bottom, small and grey. Call while the thing it describes is hovered.
	struct TipRow { std::string label, value; ImVec4 colour; };
	void RichTip(const std::string& title, int character, const std::string& sub, const std::vector<TipRow>& rows,
		const std::vector<std::string>& hints, const std::string& note = std::string())
	{
		ImGui::SetNextWindowBgAlpha(1.0f);
		if (!ImGui::BeginTooltip())
			return;
		if (character >= 0)
		{
			const float s = Em() * 1.3f;
			const ImVec2 at = ImGui::GetCursorScreenPos();
			CharacterIcon::Draw(ImGui::GetWindowDrawList(), character, at, ImVec2(at.x + s, at.y + s));
			ImGui::Dummy(ImVec2(s, s));
			ImGui::SameLine(0, 6);
		}
		TextColoured(Pal().text, title);
		if (!sub.empty())
			TextColoured(Pal().textSoft, sub);
		if (!rows.empty())
		{
			ImGui::Dummy(ImVec2(0, 2));
			float lw = 0, vw = 0;
			for (const TipRow& r : rows)
			{
				lw = (std::max)(lw, ImGui::CalcTextSize(r.label.c_str()).x);
				vw = (std::max)(vw, ImGui::CalcTextSize(r.value.c_str()).x);
			}
			const float x = ImGui::GetCursorPosX();
			for (const TipRow& r : rows)
			{
				TextColoured(Pal().textFaint, r.label);
				ImGui::SameLine(x + lw + Em() * 1.4f + vw - ImGui::CalcTextSize(r.value.c_str()).x);
				TextColoured(r.colour, r.value);
			}
		}
		if (!note.empty())
		{
			ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + Em() * 20);
			ImGui::PushStyleColor(ImGuiCol_Text, Pal().textFaint);
			ImGui::TextWrapped("%s", note.c_str());
			ImGui::PopStyleColor();
			ImGui::PopTextWrapPos();
		}
		if (!hints.empty())
		{
			ImGui::Dummy(ImVec2(0, 1));
			ImGui::Separator();
			LabUi::PushFontPx(Em() * 0.85f);
			for (const std::string& h : hints)
				TextColoured(Pal().textFaint, h);
			ImGui::PopFont();
		}
		ImGui::EndTooltip();
	}
	TipRow RateRow(const std::string& label, double rate) { return { label, Percent(rate), DbTheme::RateColour(rate) }; }
	TipRow PlainRow(const std::string& label, const std::string& value) { return { label, value, Pal().text }; }
	std::string Record(long long wins, long long games) { return Num(wins) + " W - " + Num(games - wins) + " L"; }

	void DrawRankChart(const JsonValue& history, float width, float height)
	{
		const JsonValue* pts = history.Get("points");
		int lo = 40, hi = 1;
		if (pts)
			for (const JsonValue& p : pts->items)
			{
				const JsonValue* r = p.Get("rank");
				if (r && !r->IsNull()) { lo = (std::min)(lo, (int)r->AsInt()); hi = (std::max)(hi, (int)r->AsInt()); }
			}
		if (!pts || pts->items.empty() || lo > hi)
		{
			Centred(L("Never above LV1 on this character"), Pal().textFaint);
			return;
		}
		const ImVec2 o = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float left = Em() * 4.5f, bottom = Em() * 1.6f;
		const float x0 = o.x + left, x1 = o.x + width - 8, y0 = o.y + 6, y1 = o.y + height - bottom;
		lo = (std::max)(1, lo - 2); hi = (std::min)(40, hi + 1);
		auto yOf = [&](double rank) { return y1 - (float)((rank - lo) / (std::max)(1, hi - lo)) * (y1 - y0); };
		// guide lines at named ranks and every 5 levels; a label only where it has room
		float lastLabelY = -1e9f;
		for (int r = hi; r >= lo; --r)
			if (r >= 36 || r % 5 == 0)
			{
				const float y = yOf(r);
				draw->AddLine(ImVec2(x0, y), ImVec2(x1, y), Col(Pal().line, 0.6f));
				if (y - lastLabelY < Em() * 0.9f)
					continue;
				lastLabelY = y;
				const std::string t = RankText(r);
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
				draw->AddText(ImVec2(o.x, y - Em() * 0.4f), Col(RankColour(r)), t.c_str());
				ImGui::PopFont();
			}
		const size_t n = pts->items.size();
		// The highest rank in each slice, faint under the line: a short peak (a few games at
		// Ruler) can fall between two points of the line.
		{
			ImVec2 prevBest(-1, -1);
			int peak = -1, peakRank = 0;
			for (size_t i = 0; i < n; ++i)
			{
				const JsonValue* b = pts->items[i].Get("best_rank");
				if (!b || b->IsNull())
					continue;
				const float x = x0 + (n > 1 ? (float)i / (n - 1) : 0.5f) * (x1 - x0);
				const ImVec2 pt(x, yOf((double)b->AsInt()));
				if (prevBest.x >= 0)
					draw->AddLine(prevBest, pt, Col(Pal().accent, 0.28f), 1.5f);
				prevBest = pt;
				if (b->AsInt() > peakRank) { peakRank = (int)b->AsInt(); peak = (int)i; }
			}
			if (peak >= 0)
			{
				const float x = x0 + (n > 1 ? (float)peak / (n - 1) : 0.5f) * (x1 - x0);
				const float y = yOf(peakRank);
				draw->AddCircleFilled(ImVec2(x, y), 5.0f, Col(RankColour(peakRank)));
				const std::string t = L("Peak:") + " " + RankText(peakRank);
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.85f);
				const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
				const float tx = (std::min)(x1 - ts.x, (std::max)(x0, x - ts.x * 0.5f));
				draw->AddText(ImVec2(tx, (std::max)(o.y, y - ts.y - 6)), Col(RankColour(peakRank)), t.c_str());
				ImGui::PopFont();
			}
		}
		ImVec2 prev(-1, -1);
		int hover = -1;
		for (size_t i = 0; i < n; ++i)
		{
			const JsonValue* r = pts->items[i].Get("rank");
			if (!r || r->IsNull())
				continue;
			const float x = x0 + (n > 1 ? (float)i / (n - 1) : 0.5f) * (x1 - x0);
			const ImVec2 pt(x, yOf((double)r->AsInt()));
			if (prev.x >= 0)
				draw->AddLine(prev, pt, Col(Pal().accent), 2.5f);
			prev = pt;
			if (ImGui::IsWindowHovered() && std::abs(ImGui::GetIO().MousePos.x - x) < (x1 - x0) / (2.0f * n) + 1)
				hover = (int)i;
		}
		if (hover >= 0)
		{
			const JsonValue& p = pts->items[hover];
			const float x = x0 + (n > 1 ? (float)hover / (n - 1) : 0.5f) * (x1 - x0);
			draw->AddLine(ImVec2(x, y0), ImVec2(x, y1), Col(Pal().textFaint, 0.6f));
			const long long gm = p.Int("games"), w = p.Int("wins");
			const std::string from = Day(hover > 0 ? pts->items[hover - 1].Str("until") : history.Str("first")), until = Day(p.Str("until"));
			const long long rk = p.Int("rank"), bk = p.Int("best_rank");
			RichTip(from == until ? until : from + " - " + until, -1, "",
				{ { L("Rank"), RankText(rk), rk > 0 ? RankColour(rk) : Pal().textFaint },
				  { L("Highest in the stretch"), RankText(bk), bk > 0 ? RankColour(bk) : Pal().textFaint },
				  PlainRow(L("Games"), Num(gm)), RateRow(L("Win rate"), gm ? (double)w / gm : 0) }, {});
		}
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		draw->AddText(ImVec2(x0, y1 + 4), Col(Pal().textFaint), Day(history.Str("first")).c_str());
		const std::string last = Day(pts->items.back().Str("until"));
		draw->AddText(ImVec2(x1 - ImGui::CalcTextSize(last.c_str()).x, y1 + 4), Col(Pal().textFaint), last.c_str());
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(width, height));
	}

	// ---- rank over time, match by match (servers with "rank_series") ---------------------------
	// One line through every ranked match (/rank_series), oldest to newest, as on the website.
	// The x axis is the match number (every match the same width), with a narrow marked break for
	// two weeks or more without ranked matches, and month ticks under it. All characters: a line
	// per ranked character. Thousands of matches: the line is drawn per pixel column (the first,
	// lowest, highest and last rank in it); the hover finds the exact match.
	struct RankSeries
	{
		const void* source = nullptr;   // the answer it was made from
		std::vector<long long> t;       // unix time (UTC)
		std::vector<unsigned char> lv, oc, ol, won, ch;
		std::vector<int> month;         // local year * 12 + month (the axis ticks; localtime once, not per frame)
		std::vector<int> day;           // month * 32 + day of the month (zoomed-in ticks)
		std::vector<unsigned char> mday, wday, hour;
		bool perCharacter = false;      // "ch" given: every character
	};

	const RankSeries& RankSeriesOf(const JsonValue& json)
	{
		static RankSeries s_series;
		if (s_series.source == &json)
			return s_series;
		RankSeries s;
		s.source = &json;
		const JsonValue* dt = json.Get("dt");
		const JsonValue* lv = json.Get("lv");
		const JsonValue* oc = json.Get("oc");
		const JsonValue* ol = json.Get("ol");
		const JsonValue* ch = json.Get("ch");
		const std::string w = json.Str("w");
		const size_t n = dt && lv && oc && ol ? (std::min)({ dt->items.size(), lv->items.size(), oc->items.size(), ol->items.size(), w.size() }) : 0;
		s.perCharacter = ch && ch->items.size() >= n;
		long long at = json.Int("t0");
		for (size_t i = 0; i < n; ++i)
		{
			at += dt->items[i].AsInt();
			const long long level = lv->items[i].AsInt();
			if (level < 1 || level > 40)
				continue;
			s.t.push_back(at);
			s.lv.push_back((unsigned char)level);
			s.oc.push_back((unsigned char)oc->items[i].AsInt());
			s.ol.push_back((unsigned char)(std::max)(0LL, (std::min)(40LL, ol->items[i].AsInt())));
			s.won.push_back(w[i] == '1');
			s.ch.push_back(s.perCharacter ? (unsigned char)ch->items[i].AsInt() : 0);
			const time_t tt = (time_t)at;
			tm l = {};
			localtime_s(&l, &tt);
			s.month.push_back((l.tm_year + 1900) * 12 + l.tm_mon);
			s.day.push_back(s.month.back() * 32 + l.tm_mday);
			s.mday.push_back((unsigned char)l.tm_mday);
			s.wday.push_back((unsigned char)l.tm_wday);
			s.hour.push_back((unsigned char)l.tm_hour);
		}
		s_series = std::move(s);
		return s_series;
	}

	std::string LocalWhen(long long t)
	{
		const time_t tt = (time_t)t;
		tm l = {};
		localtime_s(&l, &tt);
		char buf[48];
		sprintf_s(buf, "%d %s %d, %02d:%02d", l.tm_mday, kMonths[l.tm_mon], l.tm_year + 1900, l.tm_hour, l.tm_min);
		return buf;
	}

	std::string SpanText(long long seconds)
	{
		const int days = (int)std::lround(seconds / 86400.0);
		if (days >= 60) return FormatText(L("%d months").c_str(), (int)std::lround(days / 30.4));
		if (days >= 14) return FormatText(L("%d weeks").c_str(), (int)std::lround(days / 7.0));
		return FormatText(L("%d days").c_str(), days);
	}

	// The chart's fixed part (axes, lines, marks, legend) is worked out once per answer, size, look
	// and zoom and kept as a list of shapes relative to the chart's corner: a frame only replays
	// them (a few thousand shapes) and draws the hover, instead of walking thousands of matches.
	struct ChartRecorder
	{
		struct Prim { unsigned char kind; ImVec2 a, b; ImU32 c1, c2; float f; int icon; std::string text; };
		std::vector<Prim> prims;
		void AddLine(const ImVec2& a, const ImVec2& b, ImU32 c, float thick = 1.0f) { prims.push_back({ 0, a, b, c, 0, thick, -1, {} }); }
		void AddRectFilled(const ImVec2& a, const ImVec2& b, ImU32 c) { prims.push_back({ 1, a, b, c, 0, 0, -1, {} }); }
		void AddRectFilledMultiColor(const ImVec2& a, const ImVec2& b, ImU32 top, ImU32, ImU32 bottom, ImU32) { prims.push_back({ 2, a, b, top, bottom, 0, -1, {} }); }
		void AddCircleFilled(const ImVec2& c, float r, ImU32 col) { prims.push_back({ 3, c, c, col, 0, r, -1, {} }); }
		void AddText(const ImVec2& at, ImU32 c, const char* text) { prims.push_back({ 4, at, at, c, 0, ImGui::GetFontSize(), -1, text }); }
		void Icon(int character, const ImVec2& a, const ImVec2& b) { prims.push_back({ 5, a, b, 0, 0, 0, character, {} }); }
		void PushClip(const ImVec2& a, const ImVec2& b) { prims.push_back({ 6, a, b, 0, 0, 0, -1, {} }); }
		void PopClip() { prims.push_back({ 7, {}, {}, 0, 0, 0, -1, {} }); }
		void AddCircle(const ImVec2& c, float r, ImU32 col, float thick) { prims.push_back({ 8, c, c, col, 0, r, (int)(thick * 100), {} }); }
		void AddRect(const ImVec2& a, const ImVec2& b, ImU32 c) { prims.push_back({ 9, a, b, c, 0, 0, -1, {} }); }
		void Replay(ImDrawList* d, const ImVec2& o) const
		{
			for (const Prim& p : prims)
			{
				const ImVec2 a(p.a.x + o.x, p.a.y + o.y), b(p.b.x + o.x, p.b.y + o.y);
				switch (p.kind)
				{
				case 0: d->AddLine(a, b, p.c1, p.f); break;
				case 1: d->AddRectFilled(a, b, p.c1); break;
				case 2: d->AddRectFilledMultiColor(a, b, p.c1, p.c1, p.c2, p.c2); break;
				case 3: d->AddCircleFilled(a, p.f, p.c1); break;
				case 4: d->AddText(ImGui::GetFont(), p.f, a, p.c1, p.text.c_str()); break;
				case 5: CharacterIcon::Draw(d, p.icon, a, b); break;
				case 6: d->PushClipRect(a, b, true); break;
				case 7: d->PopClipRect(); break;
				case 8: d->AddCircle(a, p.f, p.c1, 0, p.icon / 100.0f); break;
				case 9: d->AddRect(a, b, p.c1, 3.0f); break;
				}
			}
		}
	};
	struct RankChartCache
	{
		const void* source = nullptr;
		float width = 0, height = 0, fontSize = 0, k = 0, off = 0;
		ImU32 look = 0;
		ChartRecorder shapes;
		std::vector<float> X;       // each match's x, from the chart's corner (at the zoom drawn)
		std::vector<int> gaps;      // the matches after a stretch of time off
		float x0 = 0, x1 = 0, y0 = 0, y1 = 0, unit = 0, yb0 = 0, yb1 = 0;
		int lo = 1, hi = 40, pk = 0, iA = 0, iB = 0;
	};
	// The zoom: k = how many times the whole width the matches are spread over, off = how far
	// along (px of that width) the chart's left edge is. Per answer (a new player or character fits).
	struct RankZoom
	{
		const void* source = nullptr;
		float k = 1, off = 0;
		bool strip = false, moved = false;   // the press: on the strip, dragged
		float pressX = 0, pressOff = 0;
	};

	// character: the one chosen above, -1 for all of them (a line each).
	// Zoom (as the website's): the wheel zooms around the mouse, a drag moves along, a double click
	// or "Fit" shows every match again; the strip under it is the whole series with the part shown,
	// dragged or clicked to move. Down to single matches, each a dot ringed with its result.
	void DrawRankSeries(const JsonValue& json, int character, float width, float height, uint64_t steam, const std::string& name)
	{
		const RankSeries& s = RankSeriesOf(json);
		const int n = (int)s.t.size();
		if (n == 0)
		{
			Centred(character >= 0 ? L("No ranked matches on this character") : L("No ranked matches"), Pal().textFaint);
			return;
		}
		const long long kGap = 14 * 86400;   // seconds between two matches that count as time off
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImDrawList* real = ImGui::GetWindowDrawList();
		static RankChartCache s_chart;
		static RankZoom s_zoom;
		RankChartCache& C = s_chart;
		RankZoom& Z = s_zoom;
		if (Z.source != &json)
			Z = RankZoom(), Z.source = &json;
		const ImU32 look = Col(Pal().accent) ^ (Col(Pal().panel) * 31u) ^ (Col(Pal().line) * 131u);
		const float emFull = Em();   // the card's own size (the chart's text is smaller)
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.78f);

		// the layout that does not depend on the zoom
		const float legendH = emFull * 1.4f, brushH = emFull * 0.85f;
		const float x0 = emFull * 4.2f, x1 = width - 10, y0 = emFull * 1.5f;   // y0: room for the zoom buttons
		const float yb1 = height - legendH, yb0 = yb1 - brushH;
		const float y1 = yb0 - emFull * 1.45f;
		const float pw = x1 - x0;
		std::vector<int> gaps;
		for (int i = 1; i < n; ++i)
			if (s.t[i] - s.t[i - 1] > kGap)
				gaps.push_back(i);
		struct Lay { float wv, gp, unit; };
		auto layout = [&](float k) {
			Lay o;
			o.wv = pw * k;
			o.gp = gaps.empty() ? 0.0f : (std::min)(16.0f * sqrtf(k), 0.22f * o.wv / gaps.size());
			o.unit = n > 1 ? (o.wv - gaps.size() * o.gp) / (n - 1) : 0.0f;
			return o;
		};
		auto gapsBefore = [&](int i) { return (int)(std::upper_bound(gaps.begin(), gaps.end(), i) - gaps.begin()); };
		auto baseOf = [&](const Lay& la, int i) { return n > 1 ? i * la.unit + gapsBefore(i) * la.gp : pw * 0.5f; };
		const float kMax = (std::max)(1.0f, 48.0f * (n - 1) / (std::max)(1.0f, pw));
		auto clampZoom = [&]() {
			Z.k = (std::max)(1.0f, (std::min)(kMax, Z.k));
			const Lay lay = layout(Z.k);
			Z.off = (std::max)(0.0f, (std::min)(lay.wv - pw, Z.off));
		};
		clampZoom();

		if (C.source != &json || C.width != width || C.height != height || C.look != look || C.fontSize != ImGui::GetFontSize() || C.k != Z.k || C.off != Z.off)
		{
			C = RankChartCache();
			C.source = &json; C.width = width; C.height = height; C.look = look; C.fontSize = ImGui::GetFontSize(); C.k = Z.k; C.off = Z.off;
			const ImVec2 o(0, 0);
			ChartRecorder* draw = &C.shapes;
			const bool zoomed = Z.k > 1.001f;
			const Lay lay = layout(Z.k);
			const float unit = lay.unit;
			std::vector<float> X(n);
			for (int i = 0, g = 0; i < n; ++i)
			{
				while (g < (int)gaps.size() && gaps[g] <= i) ++g;
				X[i] = n > 1 ? x0 - Z.off + i * unit + g * lay.gp : (x0 + x1) * 0.5f;
			}
			// the matches in view, one more either side so the line runs to the edges
			const int iA = (std::max)(0, (int)(std::lower_bound(X.begin(), X.end(), x0) - X.begin()) - 1);
			const int iB = (std::min)(n - 1, (int)(std::lower_bound(X.begin(), X.end(), x1 + 0.01f) - X.begin()));
			// the ranks shown: every match's, or zoomed in, those in view
			auto range = [&](int a, int b, int& lo, int& hi) {
				lo = 40; hi = 1;
				for (int i = a; i <= b; ++i) { lo = (std::min)(lo, (int)s.lv[i]); hi = (std::max)(hi, (int)s.lv[i]); }
				lo = (std::max)(1, lo - 1); hi = (std::min)(40, hi + 1);
				if (hi - lo < 4) { lo = (std::max)(1, hi - 4); hi = (std::min)(40, lo + 4); }
			};
			int loAll, hiAll, lo, hi;
			range(0, n - 1, loAll, hiAll);
			if (zoomed) range(iA, iB, lo, hi); else { lo = loAll; hi = hiAll; }
			auto yOf = [&](int rank) { return y1 - (float)(rank - lo) / (float)(std::max)(1, hi - lo) * (y1 - y0); };

			// rank guides: named ranks and every 5 (2, 1) levels, a label where there is room
			{
				const int step = hi - lo > 20 ? 5 : hi - lo > 10 ? 2 : 1;
				float lastY = -1e9f;
				for (int r = hi; r >= lo; --r)
				{
					if (!(r >= 36 || r % step == 0))
						continue;
					const float y = yOf(r);
					draw->AddLine(ImVec2(x0, y), ImVec2(x1, y), Col(Pal().line, 0.55f));
					if (y - lastY < Em() * 1.15f)
						continue;
					lastY = y;
					draw->AddText(ImVec2(o.x, y - Em() * 0.5f), Col(RankColour(r)), RankText(r).c_str());
				}
			}
			draw->PushClip(ImVec2(x0 - 5, 0), ImVec2(x1 + 5, y1 + 2));
			// time off: a faint band with a dotted line down its middle
			for (int gi : gaps)
			{
				if (gi < iA || gi - 1 > iB)
					continue;
				const float a = X[gi - 1] + unit * 0.5f, b = X[gi] - unit * 0.5f, m = (a + b) * 0.5f;
				draw->AddRectFilled(ImVec2(a + 1, y0), ImVec2((std::max)(a + 2, b - 1), y1), Col(Pal().textFaint, 0.08f));
				for (float y = y0; y < y1; y += 5)
					draw->AddLine(ImVec2(m, y), ImVec2(m, (std::min)(y1, y + 2)), Col(Pal().textFaint, 0.45f));
			}
			draw->PopClip();
			// date ticks for what is in view: months, days or hours, the most telling first, each where it has room
			{
				const long long span = s.t[iB] - s.t[iA];
				const int unitT = span > 75 * 86400LL ? 0 : span > 5 * 86400LL / 2 ? 1 : 2;   // months, days, hours
				struct Tick { int i, prio; };
				std::vector<Tick> ticks;
				long long prevKey = -1;
				for (int i = iA; i <= iB; ++i)
				{
					const long long key = unitT == 0 ? s.month[i] : unitT == 1 ? s.day[i] : s.day[i] * 24LL + s.hour[i];
					if (key == prevKey)
						continue;
					prevKey = key;
					if (X[i] < x0 - 1 || X[i] > x1 + 1)
						continue;
					const int m = s.month[i] % 12;
					const int prio = unitT == 0 ? (m == 0 ? 0 : m == 6 ? 1 : m % 3 == 0 ? 2 : 3)
						: unitT == 1 ? (s.mday[i] == 1 ? 0 : s.wday[i] == 1 ? 1 : 2)
						: (ticks.empty() || s.hour[i] == 0 ? 0 : s.hour[i] % 6 == 0 ? 1 : 2);
					ticks.push_back({ i, prio });
				}
				const float tickW = Em() * (unitT == 0 ? 4.6f : unitT == 1 ? 4.4f : 6.2f);
				std::vector<const Tick*> placed;
				for (int p = 0; p < 4; ++p)
					for (const Tick& t : ticks)
					{
						if (t.prio != p)
							continue;
						bool room = true;
						for (const Tick* q : placed)
							if (std::abs(X[q->i] - X[t.i]) < tickW) { room = false; break; }
						if (room)
							placed.push_back(&t);
					}
				std::sort(placed.begin(), placed.end(), [](const Tick* a, const Tick* b) { return a->i < b->i; });
				int shownDay = -1;
				for (size_t k = 0; k < placed.size(); ++k)
				{
					const int i = placed[k]->i, m = s.month[i] % 12, y = s.month[i] / 12;
					char lbl[40];
					if (unitT == 0)
					{
						if (m == 0 || k == 0) sprintf_s(lbl, "%s %d", kMonths[m], y);
						else sprintf_s(lbl, "%s", kMonths[m]);
					}
					else if (unitT == 1)
					{
						if (k == 0 || (m == 0 && s.mday[i] == 1)) sprintf_s(lbl, "%d %s %d", s.mday[i], kMonths[m], y);
						else sprintf_s(lbl, "%d %s", s.mday[i], kMonths[m]);
					}
					else
					{
						const time_t tt = (time_t)s.t[i];
						tm l = {};
						localtime_s(&l, &tt);
						if (k == 0 || s.day[i] != shownDay) sprintf_s(lbl, "%d %s, %02d:%02d", s.mday[i], kMonths[m], l.tm_hour, l.tm_min);
						else sprintf_s(lbl, "%02d:%02d", l.tm_hour, l.tm_min);
						shownDay = s.day[i];
					}
					const float tx = X[i], tw = ImGui::CalcTextSize(lbl).x;
					draw->AddLine(ImVec2(tx, y1), ImVec2(tx, y1 + 4), Col(Pal().textFaint));
					draw->AddText(ImVec2((std::max)(x0, (std::min)(x1 - tw, tx - tw * 0.5f)), y1 + 5), Col(Pal().textFaint), lbl);
				}
				draw->AddLine(ImVec2(x0, y1), ImVec2(x1, y1), Col(Pal().line));
			}

			// the lines: one (coloured by rank), or one per character (most matches first)
			struct Line { int character; ImVec4 colour; int matches; };
			std::vector<Line> lines;
			if (s.perCharacter)
			{
				int count[256] = {};
				for (unsigned char c : s.ch) ++count[c];
				for (int c = 0; c < 256; ++c)
					if (count[c])
						lines.push_back({ c, ImVec4(), count[c] });
				std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.matches > b.matches; });
				const ImVec4 others[] = { ImVec4(0.94f, 0.63f, 0.27f, 1), ImVec4(0.36f, 0.82f, 0.52f, 1), ImVec4(0.84f, 0.44f, 0.84f, 1) };
				for (size_t k = 0; k < lines.size(); ++k)
					lines[k].colour = k == 0 ? Pal().accent : k <= 3 ? others[k - 1] : Pal().textFaint;
			}
			else
				lines.push_back({ character, Pal().accent, n });
			const bool single = lines.size() == 1;
			auto inLine = [&](int i, const Line& ln) { return !s.perCharacter || s.ch[i] == ln.character; };
			auto lineColour = [&](const Line& ln, int rank) { return single ? Col(RankColour(rank)) : Col(ln.colour); };
			draw->PushClip(ImVec2(x0 - 5, 0), ImVec2(x1 + 5, y1 + 2));
			for (int li = (int)lines.size() - 1; li >= 0; --li)
			{
				const Line& ln = lines[li];
				const float thick = single || li == 0 ? 1.7f : 1.3f;
				// per pixel column: the first, lowest, highest and last rank of its matches
				int col = INT_MIN, cf = 0, cmin = 0, cmax = 0, clast = 0;
				float prevX = 0; int prevLast = 0; bool pen = false;
				long long prevT = 0; bool any = false;
				auto flush = [&]() {
					if (col == INT_MIN)
						return;
					const float x = (float)col;
					if (pen)
					{
						draw->AddLine(ImVec2(prevX, yOf(prevLast)), ImVec2(x, yOf(prevLast)), lineColour(ln, prevLast), thick);
						if (cf != prevLast)
							draw->AddLine(ImVec2(x, yOf(prevLast)), ImVec2(x, yOf(cf)), lineColour(ln, cf), thick);
					}
					if (single)   // the area under the line, faint
					{
						const ImU32 top = Col(Pal().accent, 0.16f), bottom = Col(Pal().accent, 0.0f);
						if (pen && x > prevX + 1)   // [prevX + 1, x): the rank held since the column before
							draw->AddRectFilledMultiColor(ImVec2(prevX + 1, yOf(prevLast)), ImVec2(x, y1), top, top, bottom, bottom);
						draw->AddRectFilledMultiColor(ImVec2(x, yOf(clast)), ImVec2(x + 1, y1), top, top, bottom, bottom);
					}
					if (cmin != cmax)
						draw->AddLine(ImVec2(x, yOf(cmin)), ImVec2(x, yOf(cmax)), lineColour(ln, cmax), thick);
					else if (clast != cf)
						draw->AddLine(ImVec2(x, yOf(cf)), ImVec2(x, yOf(clast)), lineColour(ln, clast), thick);
					pen = true; prevX = x; prevLast = clast;
				};
				// a character last played before the view still runs in from the left
				int from = iA;
				if (!single)
					while (from > 0 && !inLine(from, ln)) --from;
				for (int i = from; i <= iB; ++i)
				{
					if (!inLine(i, ln))
						continue;
					const int v = s.lv[i];
					const int x = (int)std::lround((std::max)(-1.0e6f, (std::min)(1.0e6f, X[i])));
					if (any && s.t[i] - prevT > kGap)
					{
						// time off: the line stops; a faint dotted line carries the rank across
						flush();
						col = INT_MIN;
						for (float dx = (std::max)(prevX, x0 - 10); dx < (std::min)((float)x, x1 + 10); dx += 5)
							draw->AddLine(ImVec2(dx, yOf(prevLast)), ImVec2((std::min)((float)x, dx + 2), yOf(prevLast)), single ? Col(RankColour(prevLast), 0.4f) : Col(ln.colour, 0.4f));
						pen = false;
					}
					if (x != col) { flush(); col = x; cf = cmin = cmax = clast = v; }
					else { cmin = (std::min)(cmin, v); cmax = (std::max)(cmax, v); clast = v; }
					prevT = s.t[i]; any = true;
				}
				flush();
				// a character that keeps playing after the view: its rank runs on to the right edge
				if (pen && !single)
				{
					int j = iB + 1;
					while (j < n && !inLine(j, ln)) ++j;
					if (j < n && s.t[j] - prevT <= kGap)
						draw->AddLine(ImVec2(prevX, yOf(prevLast)), ImVec2((std::min)(X[j], x1 + 5), yOf(prevLast)), lineColour(ln, prevLast), thick);
				}
			}
			// a dot per match when they have room (zoomed in further, ringed with its result); a dot at each new high
			if (unit >= 5)
			{
				const float r = (std::min)(3.6f, 1.2f + unit * 0.12f);
				const bool ring = unit >= 12;
				for (int i = iA; i <= iB; ++i)
				{
					const Line* mine = nullptr;
					for (const Line& l : lines) if (inLine(i, l)) { mine = &l; break; }
					const ImVec2 at(X[i], yOf(s.lv[i]));
					draw->AddCircleFilled(at, r, single || !mine ? Col(RankColour(s.lv[i])) : Col(mine->colour));
					if (ring)
						draw->AddCircle(at, r + 1.0f, Col(s.won[i] ? Pal().good : Pal().bad), 1.5f);
				}
			}
			{
				int best[256] = {};
				for (int i = 0; i <= iB; ++i)
				{
					const int c = s.ch[i], v = s.lv[i];
					if (v > best[c])
					{
						if (best[c] && i >= iA)
						{
							draw->AddCircleFilled(ImVec2(X[i], yOf(v)), 3.0f, Col(Pal().panel));
							draw->AddCircleFilled(ImVec2(X[i], yOf(v)), 2.3f, Col(RankColour(v)));
						}
						best[c] = v;
					}
				}
			}
			// the peak: the first match at their highest rank
			int pk = 0;
			for (int i = 1; i < n; ++i)
				if (s.lv[i] > s.lv[pk])
					pk = i;
			if (pk >= iA && pk <= iB)
			{
				const int v = s.lv[pk];
				const ImVec2 at(X[pk], yOf(v));
				draw->AddCircleFilled(at, 5.5f, Col(Pal().panel));
				draw->AddCircleFilled(at, 4.3f, Col(RankColour(v)));
				const std::string t = L("Peak:") + " " + RankText(v);
				const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
				const float tx = (std::min)(x1 - ts.x, (std::max)(x0, at.x - ts.x * 0.5f));
				// above the point, or under it where the zoom buttons (top right) would cover it
				const float ty = (std::max)(o.y, at.y - ts.y - 5);
				const bool under = ty < y0 && tx + ts.x > x1 - Em() * 12;
				draw->AddText(ImVec2(tx, under ? at.y + 7 : ty), Col(RankColour(v)), t.c_str());
			}
			draw->PopClip();

			// the strip: every match (lowest to highest rank of each pixel column), the part in view lit
			{
				draw->AddRectFilled(ImVec2(x0, yb0), ImVec2(x1, yb1), Col(Pal().textFaint, 0.08f));
				const Lay L1 = layout(1);
				auto yS = [&](int r) { return yb1 - 2 - (float)(r - loAll) / (float)(std::max)(1, hiAll - loAll) * (brushH - 4); };
				int col = INT_MIN, cmin = 0, cmax = 0;
				auto put = [&]() { if (col != INT_MIN) draw->AddLine(ImVec2((float)col, yS(cmin)), ImVec2((float)col, yS(cmax) - 1.0f), Col(Pal().textSoft, 0.7f)); };
				for (int i = 0, g = 0; i < n; ++i)
				{
					while (g < (int)gaps.size() && gaps[g] <= i) ++g;
					const int x = (int)std::lround(n > 1 ? x0 + i * L1.unit + g * L1.gp : (x0 + x1) * 0.5f);
					if (x != col) { put(); col = x; cmin = cmax = s.lv[i]; }
					else { cmin = (std::min)(cmin, (int)s.lv[i]); cmax = (std::max)(cmax, (int)s.lv[i]); }
				}
				put();
				const float wa = x0 + Z.off / Z.k, ww = (std::max)(6.0f, pw / Z.k);
				draw->AddRectFilled(ImVec2(wa, yb0), ImVec2(wa + ww, yb1), Col(Pal().accent, zoomed ? 0.22f : 0.1f));
				draw->AddRect(ImVec2(wa, yb0), ImVec2(wa + ww, yb1), Col(Pal().accent, zoomed ? 0.8f : 0.3f));
			}

			// legend
			{
				float lx = x0;
				const float ly = o.y + height - legendH * 0.5f;
				auto item = [&](const std::string& text, int icon, auto mark) {
					mark(lx);
					lx += Em() * 1.4f;
					if (icon >= 0)
					{
						const float s2 = Em() * 1.1f;
						draw->Icon(icon, ImVec2(lx, ly - s2 * 0.5f), ImVec2(lx + s2, ly + s2 * 0.5f));
						lx += s2 + 3;
					}
					draw->AddText(ImVec2(lx, ly - ImGui::GetFontSize() * 0.5f), Col(Pal().textFaint), text.c_str());
					lx += ImGui::CalcTextSize(text.c_str()).x + Em() * 1.1f;
				};
				if (single)
					item(L("Rank"), -1, [&](float x) {
						const int tiers[] = { 10, 25, 32, 38 };
						for (int k = 0; k < 4; ++k)
							draw->AddLine(ImVec2(x + k * Em() * 0.25f, ly), ImVec2(x + (k + 1) * Em() * 0.25f, ly), Col(RankColour(tiers[k])), 2.5f);
					});
				else
					for (size_t k = 0; k < lines.size() && k < 4; ++k)
					{
						const ImVec4 c = lines[k].colour;
						item(CharName(lines[k].character), lines[k].character, [&](float x) { draw->AddLine(ImVec2(x, ly), ImVec2(x + Em(), ly), Col(c), 2.5f); });
					}
				item(L("New high"), -1, [&](float x) { draw->AddCircleFilled(ImVec2(x + Em() * 0.5f, ly), 3.0f, Col(RankColour(25))); });
				item(L("Time off"), -1, [&](float x) {
					draw->AddRectFilled(ImVec2(x + Em() * 0.3f, ly - Em() * 0.4f), ImVec2(x + Em() * 0.8f, ly + Em() * 0.4f), Col(Pal().textFaint, 0.15f));
				});
			}
			C.X = std::move(X); C.gaps = gaps;
			C.x0 = x0; C.x1 = x1; C.y0 = y0; C.y1 = y1; C.yb0 = yb0; C.yb1 = yb1; C.unit = unit; C.lo = lo; C.hi = hi; C.pk = pk; C.iA = iA; C.iB = iB;
		}
		C.shapes.Replay(real, origin);

		// zoom buttons at the top right (and how many matches are in view)
		const bool zoomed = Z.k > 1.001f;
		bool overButtons = false;
		auto zoomTo = [&](float k, float mx) {
			k = (std::max)(1.0f, (std::min)(kMax, k));
			if (fabsf(k - Z.k) < 1e-5f)
				return;
			mx = (std::max)(C.x0, (std::min)(C.x1, mx));
			// the match under mx stays under it
			int i = (int)(std::upper_bound(C.X.begin(), C.X.end(), mx) - C.X.begin()) - 1;
			i = (std::max)(0, (std::min)(n - 1, i));
			const int j = (std::min)(n - 1, i + 1);
			const float t = j > i && C.X[j] > C.X[i] ? (std::max)(0.0f, (std::min)(1.0f, (mx - C.X[i]) / (C.X[j] - C.X[i]))) : 0.0f;
			Z.k = k;
			const Lay lay = layout(k);
			Z.off = x0 + baseOf(lay, i) + t * (baseOf(lay, j) - baseOf(lay, i)) - mx;
			clampZoom();
		};
		{
			const float bh = ImGui::GetFontSize() + 6, bw = bh + 4;
			const std::string fit = L("Fit");
			const float fitW = zoomed ? ImGui::CalcTextSize(fit.c_str()).x + 14 : 0.0f;
			float bx = origin.x + x1 - fitW - (zoomed ? 4 : 0) - bw * 2 - 4;
			const float by = origin.y - 2;
			if (zoomed)
			{
				const std::string count = FormatText(L("%s of %s").c_str(), Num((std::max)(1, C.iB - C.iA - 1)).c_str(), Num(n).c_str());
				const ImVec2 cs = ImGui::CalcTextSize(count.c_str());
				real->AddText(ImVec2(bx - cs.x - 8, by + (bh - cs.y) * 0.5f), Col(Pal().textFaint), count.c_str());
			}
			auto button = [&](const char* id, const char* label, float w, const std::string& tip) {
				ImGui::SetCursorScreenPos(ImVec2(bx, by));
				const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, bh));
				const bool hov = ImGui::IsItemHovered();
				overButtons |= hov;
				real->AddRectFilled(ImVec2(bx, by), ImVec2(bx + w, by + bh), hov ? LabUi::FieldHover() : LabUi::Field(), 4.0f);
				const ImVec2 ts = ImGui::CalcTextSize(label);
				real->AddText(ImVec2(bx + (w - ts.x) * 0.5f, by + (bh - ts.y) * 0.5f), Col(Pal().textSoft), label);
				if (hov)
					ImGui::SetTooltip("%s", tip.c_str());
				bx += w + 4;
				return pressed;
			};
			const float mid = (C.x0 + C.x1) * 0.5f;
			if (button("##zout", "-", bw, L("Zoom out")))
				zoomTo(Z.k / 2, mid);
			if (button("##zin", "+", bw, L("Zoom in (or turn the mouse wheel over the chart)")))
				zoomTo(Z.k * 2, mid);
			if (zoomed && button("##zfit", fit.c_str(), fitW, L("Show every match again (or double click the chart)")))
				Z.k = 1, Z.off = 0;
		}
		ImGui::PopFont();

		// the chart and the strip take the mouse: the wheel zooms, a drag moves along
		ImGui::SetCursorScreenPos(ImVec2(origin.x + C.x0 - 6, origin.y + C.y0 - 6));
		ImGui::InvisibleButton("##rankzoom", ImVec2(C.x1 - C.x0 + 12, C.yb1 - C.y0 + 6));
		const bool chartHovered = ImGui::IsItemHovered() && !overButtons;
		const bool chartActive = ImGui::IsItemActive();
		ImGuiIO& io = ImGui::GetIO();
		const ImVec2 mouse(io.MousePos.x - origin.x, io.MousePos.y - origin.y);   // from the chart's corner
		if (chartHovered)
		{
			ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);   // the wheel zooms instead of scrolling the page
			if (io.MouseWheel != 0.0f)
				zoomTo(Z.k * powf(1.25f, io.MouseWheel), mouse.x);
			if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
				Z.k = 1, Z.off = 0;
		}
		if (ImGui::IsItemActivated())
		{
			Z.strip = mouse.y >= C.yb0 - 3;
			Z.moved = Z.strip;
			if (Z.strip)
			{
				const float wa = C.x0 + Z.off / Z.k, ww = (C.x1 - C.x0) / Z.k;
				if (mouse.x < wa || mouse.x > wa + ww)   // a press beside the lit part: jump there
				{
					Z.off = (mouse.x - C.x0 - ww * 0.5f) * Z.k;
					clampZoom();
				}
			}
			Z.pressX = mouse.x;
			Z.pressOff = Z.off;
		}
		if (chartActive)
		{
			const float dx = mouse.x - Z.pressX;
			if (!Z.moved && fabsf(dx) > 4)
				Z.moved = true;
			if (Z.moved)
			{
				Z.off = Z.strip ? Z.pressOff + dx * Z.k : Z.pressOff - dx;
				clampZoom();
				ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
			}
		}
		const bool released = ImGui::IsItemDeactivated();

		// hover: the nearest match (or the stretch of time off under the mouse); click: that day's
		// matches of that matchup in Replays
		const std::vector<float>& X = C.X;
		const int pk = C.pk;
		auto yOf = [&](int rank) { return C.y1 - (float)(rank - C.lo) / (float)(std::max)(1, C.hi - C.lo) * (C.y1 - C.y0); };
		const bool inside = chartHovered && !(chartActive && Z.moved) && mouse.x >= C.x0 - 6 && mouse.x <= C.x1 + 6 && mouse.y >= C.y0 - 6 && mouse.y <= C.y1 + 6;
		if (chartHovered && mouse.y >= C.yb0 - 3 && !chartActive)
			ImGui::SetTooltip("%s", L("Every ranked match: drag the lit part, or click where to look").c_str());
		if (inside)
		{
			int gapAt = -1;
			for (int gi : C.gaps)
				if (gi >= C.iA && gi - 1 <= C.iB && mouse.x > X[gi - 1] + C.unit * 0.5f && mouse.x < X[gi] - C.unit * 0.5f) { gapAt = gi; break; }
			if (gapAt >= 0)
				RichTip(FormatText(L("No ranked matches for %s").c_str(), SpanText(s.t[gapAt] - s.t[gapAt - 1]).c_str()), -1,
					LocalWhen(s.t[gapAt - 1]) + "  -  " + LocalWhen(s.t[gapAt]), {}, {});
			else
			{
				const int i = (int)(std::lower_bound(X.begin() + C.iA, X.begin() + C.iB + 1, mouse.x) - X.begin());
				const int at = i > C.iB ? C.iB : i > C.iA && mouse.x - X[i - 1] < X[i] - mouse.x ? i - 1 : i;
				const int v = s.lv[at], c = s.perCharacter ? s.ch[at] : character;
				real->AddLine(ImVec2(origin.x + X[at], origin.y + C.y0), ImVec2(origin.x + X[at], origin.y + C.y1), Col(Pal().textSoft, 0.5f));
				real->AddCircle(ImVec2(origin.x + X[at], origin.y + yOf(v)), 4.5f, Col(RankColour(v)), 0, 2.0f);
				std::vector<TipRow> rows;
				if (at == pk)
					rows.push_back({ L("Peak"), FormatText(L("First time at %s").c_str(), RankText(v).c_str()), RankColour(v) });
				rows.push_back({ L("Rank"), RankText(v), RankColour(v) });
				rows.push_back({ L("Result"), s.won[at] ? L("Win") : L("Loss"), s.won[at] ? Pal().good : Pal().bad });
				rows.push_back({ L("Opponent"), CharName(s.oc[at]) + (s.ol[at] ? "  -  " + RankText(s.ol[at]) : std::string()), s.ol[at] ? RankColour(s.ol[at]) : Pal().text });
				rows.push_back(PlainRow(L("Match"), FormatText(L("%s of %s").c_str(), Num(at + 1).c_str(), Num(n).c_str())));
				RichTip(LocalWhen(s.t[at]), c, CharName(c) + " vs " + CharName(s.oc[at]), rows,
					{ L("Click: that day's matches of this matchup"), L("Mouse wheel: zoom. Drag: move along.") });
				if (released && !Z.moved)
				{
					const time_t tt = (time_t)s.t[at];
					tm u = {};
					gmtime_s(&u, &tt);   // the server's dates are UTC
					ReplayQuery q;
					q.steam = steam;
					q.name = name;
					q.character = c;
					q.opponent = s.oc[at];
					q.dateFrom = q.dateTo = (u.tm_year + 1900) * 10000 + (u.tm_mon + 1) * 100 + u.tm_mday;
					ShowReplays(q);
				}
			}
		}
		ImGui::SetCursorScreenPos(origin);
		ImGui::Dummy(ImVec2(width, height));
	}

	// The characters a player plays, as chips that wrap onto more lines (never a scrollbar).
	void DrawCharacterChips(const JsonValue* chars)
	{
		if (!chars)
			return;
		const float icon = Em() * 2.0f;
		const float h = icon + 16;
		const float gap = 8;
		const float avail = ImGui::GetContentRegionAvail().x;
		float x = 0;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		for (const JsonValue& c : chars->items)
		{
			const int ch = (int)c.Int("character");
			const long long gm = c.Int("replays"), w = c.Int("wins");
			const double rate = gm ? (double)w / gm : 0;
			const std::string name = CharName(ch);
			const std::string sub = Short(gm) + " " + (gm == 1 ? L("game") : L("games")) + "  ";
			const std::string pct = Percent(rate);
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.85f);
			const float subW = ImGui::CalcTextSize((sub + pct).c_str()).x;
			ImGui::PopFont();
			const float cw = 12 + icon + 10 + (std::max)(ImGui::CalcTextSize(name.c_str()).x, subW) + 14;
			if (x > 0 && x + cw <= avail)
				ImGui::SameLine(0, gap);
			else
				x = 0;
			x += cw + gap;
			ImGui::PushID(ch);
			const ImVec2 at = ImGui::GetCursorScreenPos();
			const bool sel = ch == g.profileCharacter;
			if (ImGui::InvisibleButton("c", ImVec2(cw, h)))
				g.profileCharacter = ch;
			const bool hovered = ImGui::IsItemHovered();
			draw->AddRectFilled(at, ImVec2(at.x + cw, at.y + h), Col(sel || hovered ? Pal().rowHover : Pal().row), 10.0f);
			if (sel)
				draw->AddRect(at, ImVec2(at.x + cw, at.y + h), Col(Pal().accent), 10.0f, 0, 2.0f);
			CharacterIcon::Draw(draw, ch, ImVec2(at.x + 10, at.y + 8), ImVec2(at.x + 10 + icon, at.y + 8 + icon));
			const float tx = at.x + 12 + icon + 10;
			draw->AddText(ImVec2(tx, at.y + 7), Col(Pal().text), name.c_str());
			LabUi::PushFontPx(ImGui::GetFontSize() * 0.85f);
			const float sy = at.y + 9 + Em() / 0.85f;
			draw->AddText(ImVec2(tx, sy), Col(Pal().textFaint), sub.c_str());
			draw->AddText(ImVec2(tx + ImGui::CalcTextSize(sub.c_str()).x, sy), Col(DbTheme::RateColour(rate)), pct.c_str());
			ImGui::PopFont();
			if (hovered)
			{
				Hand();
				const JsonValue* m = c.Get("max_level");
				ImGui::SetTooltip("%s\n%s %s, %s %s\n%s %s", name.c_str(), Num(gm).c_str(), L("games").c_str(), Percent(rate).c_str(), L("wins").c_str(),
					L("Best rank:").c_str(), RankText(m && !m->IsNull() ? m->AsInt() : 0).c_str());
			}
			ImGui::PopID();
		}
	}

	// ---- the full profile (servers with /api/v2/players/<id>/profile) ------------------------------

	// Whether the database answers the full profile: GET /api/v2/capabilities says
	// {"player_profile":1}. A server without it (404, the live one until it is updated) is asked
	// again after 10 minutes, never every frame. 1 yes, 0 no, -1 still asking.
	int ProfileAvailable()
	{
		static int s_state = -1;
		static ULONGLONG s_noSince = 0;
		if (s_state == 1)
			return 1;
		if (s_state == 0 && GetTickCount64() - s_noSince < 10 * 60 * 1000)
			return 0;
		const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/capabilities", 3600);
		int now = -1;
		if (r.json)
			now = r.json->Int("player_profile") == 1 ? 1 : 0;
		else if (r.state == ReplayStats::Failed)
			now = 0;
		if (now < 0)
			return s_state;   // asking (again): what was known before
		if (now != s_state)
			LOG(1, "[ReplayStats] full player profile: %s\n", now ? "available" : "not on this server");
		s_state = now;
		if (now == 0)
			s_noSince = GetTickCount64();
		return now;
	}

	// Another flag of /api/v2/capabilities ("rivalries", "tastes", "match_settings": migration 012
	// of the server): 1 yes, 0 no (a server without it, or without capabilities), -1 still asking.
	// The answer is the one ProfileAvailable keeps fresh, read again at most once an hour.
	int Capability(const char* key)
	{
		if (ProfileAvailable() == 0)
			return 0;
		const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/capabilities", 3600);
		if (r.json)
			return r.json->Int(key) == 1 ? 1 : 0;
		return r.state == ReplayStats::Failed ? 0 : -1;
	}

	// This PC's offset from UTC in minutes (east positive), summer time included.
	int LocalUtcOffset()
	{
		const time_t now = time(nullptr);
		tm u = {};
		gmtime_s(&u, &now);
		u.tm_isdst = -1;
		return (int)std::lround(difftime(now, mktime(&u)) / 60.0);
	}

	std::string TzName(int minutes)
	{
		char buf[24];
		const int a = std::abs(minutes);
		if (a % 60)
			sprintf_s(buf, "UTC%c%d:%02d", minutes < 0 ? '-' : '+', a / 60, a % 60);
		else
			sprintf_s(buf, "UTC%c%d", minutes < 0 ? '-' : '+', a / 60);
		return buf;
	}

	// A match's date and time: the viewer's clock when the server knows it in UTC (recorder_tz),
	// else the recorder's own clock.
	std::string MatchWhen(const JsonValue& r, std::string* tip)
	{
		const std::string dt = r.Str("datetime_");
		const JsonValue* tz = r.Get("recorder_tz");
		if (!tz || tz->IsNull())
		{
			if (tip)
				*tip = L("The time on the recorder's own clock: their time zone is not known.");
			return Day(dt) + (dt.size() >= 16 ? "  " + dt.substr(11, 5) : std::string());
		}
		const time_t t = ParseUtc(dt);
		tm l = {};
		if (!t || localtime_s(&l, &t) != 0)
			return Day(dt);
		char buf[48];
		sprintf_s(buf, "%d %s %d  %02d:%02d", l.tm_mday, kMonths[l.tm_mon], l.tm_year + 1900, l.tm_hour, l.tm_min);
		if (tip)
			*tip = L("Your time.");
		return buf;
	}

	// "Top 3% of 15,203 ranked players"
	std::string StandingText(const JsonValue* s)
	{
		if (!s || s->IsNull() || s->Int("ranked_players") <= 0)
			return std::string();
		const double top = (std::max)(0.1, 100.0 * (s->Int("higher") + 1) / s->Int("ranked_players"));
		char pct[16];
		_snprintf_s(pct, _TRUNCATE, top < 1 ? "%.1f" : "%.0f", top);
		return FormatText(L("Top %s%% of %s ranked players").c_str(), pct, Num(s->Int("ranked_players")).c_str());
	}

	// One row of a list: hovered background, returns clicked; right-click sets *menu.
	bool ListRow(const char* id, float width, float height, bool selected, bool* hovered, bool* rightClicked = nullptr)
	{
		const ImVec2 at = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, height));
		*hovered = ImGui::IsItemHovered();
		if (rightClicked)
			*rightClicked = ImGui::IsItemClicked(1);
		if (*hovered || selected)
			ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x - 4, at.y), ImVec2(at.x + width, at.y + height),
				Col(selected && !*hovered ? Pal().accent : Pal().rowHover, selected && !*hovered ? 0.18f : 1.0f), 6.0f);
		if (*hovered)
			Hand();
		return clicked;
	}

	// Sort titles over a list: each column (x offset, width, title, key, tip, align: 0 left, 1 right
	// over a right-aligned number, 2 centred); clicking the current one reverses it, another one
	// sorts by it (the ascKeys - names - a-z first, numbers highest first). A negative key: a title
	// that does not sort.
	struct ColDef { float x, w; std::string title; int key; std::string tip; int align = 0; };
	void SortTitles(const char* id, const std::vector<ColDef>& cols, int& sort, bool& desc, std::initializer_list<int> ascKeys = { 0 })
	{
		const ImVec2 o = ImGui::GetCursorScreenPos();
		ImGui::PushID(id);
		for (size_t i = 0; i < cols.size(); ++i)
		{
			const ColDef& c = cols[i];
			const bool can = c.key >= 0, cur = can && sort == c.key;
			float x = o.x + c.x;
			if (c.align)
			{
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
				const float tw = (std::min)(c.w, ImGui::CalcTextSize(c.title.c_str()).x + (cur ? ImGui::GetFontSize() * 0.9f : 0.0f));
				ImGui::PopFont();
				x += c.align == 1 ? c.w - tw : (c.w - tw) * 0.5f;
			}
			if (ColumnTitle(("##c" + std::to_string(i)).c_str(), x, o.y, c.w, c.title, cur, desc, can, c.tip) && can)
			{
				if (sort == c.key) desc = !desc;
				else { sort = c.key; desc = std::find(ascKeys.begin(), ascKeys.end(), c.key) == ascKeys.end(); }
			}
		}
		ImGui::PopID();
		ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + Em() * 1.25f));
		ImGui::Dummy(ImVec2(1, 0));
	}

	struct MuRow { int opp; long long games, wins; };
	std::vector<MuRow> MatchupRows(const JsonValue& p, bool* anyRanked)
	{
		std::vector<MuRow> rows;
		bool any = false;
		if (const JsonValue* list = p.Get("matchups"))
		{
			for (const JsonValue& m : list->items)
				if (m.items.size() >= 5 && m.items[3].AsInt() > 0)
					any = true;
			const bool ranked = g.rankedOnly && any;
			for (const JsonValue& m : list->items)
				if (m.items.size() >= 5)
				{
					const long long gm = m.items[ranked ? 3 : 1].AsInt(), w = m.items[ranked ? 4 : 2].AsInt();
					if (gm > 0)
						rows.push_back({ (int)m.items[0].AsInt(), gm, w });
				}
		}
		if (anyRanked)
			*anyRanked = any;
		return rows;
	}

	// Best or worst matchup: only opponents with at least 20 games (5 when fewer than two reach
	// 20), so that 2 wins out of 2 is not anyone's best matchup. The server uses the same rule.
	const MuRow* PickMatchup(const std::vector<MuRow>& rows, bool worst, int* need)
	{
		for (int n : { 20, 5 })
		{
			*need = n;
			const MuRow* pick = nullptr;
			int count = 0;
			for (const MuRow& r : rows)
			{
				if (r.games < n)
					continue;
				++count;
				const double rate = (double)r.wins / r.games;
				if (!pick)
					pick = &r;
				else
				{
					const double pr = (double)pick->wins / pick->games;
					if (worst ? (rate < pr || (rate == pr && r.games > pick->games)) : (rate > pr || (rate == pr && r.games > pick->games)))
						pick = &r;
				}
			}
			if (count >= 2)
				return pick;
		}
		return nullptr;
	}

	void MatchupCard(const char* id, const MuRow* r, bool best, int need, ImVec2 size, const std::string& name)
	{
		const ImVec4 tone = best ? Pal().good : Pal().bad;
		ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20, 12));
		ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 a = ImGui::GetWindowPos(), z(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
		draw->AddRectFilledMultiColor(ImVec2(a.x + 2, a.y + 2), ImVec2(a.x + (z.x - a.x) * 0.6f, z.y - 2), Col(tone, 0.12f), Col(tone, 0.0f), Col(tone, 0.0f), Col(tone, 0.12f));
		draw->AddRectFilled(ImVec2(a.x + 1, a.y + 8), ImVec2(a.x + 5, z.y - 8), Col(tone), 2.0f);
		LabUi::PushFontPx(Em() * 0.78f);
		TextColoured(Pal().textFaint, best ? L("BEST MATCHUP") : L("WORST MATCHUP"));
		ImGui::PopFont();
		if (!r)
			TextColoured(Pal().textFaint, FormatText(L("Not enough games yet (%d+ against a character)").c_str(), need));
		else
		{
			const float art = (z.y - a.y) - 10;
			CharacterIcon::Draw(draw, r->opp, ImVec2(z.x - art - 12, z.y - art - 2), ImVec2(z.x - 12, z.y - 2));
			TextSized(1.4f, Pal().text, FormatText(L("vs %s").c_str(), CharName(r->opp).c_str()));
			const double rate = (double)r->wins / r->games;
			TextSized(1.8f, tone, Percent(rate));
			ImGui::SameLine(0, Em() * 0.8f);
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + Em() * 0.55f);
			TextColoured(Pal().textFaint, Num(r->wins) + "-" + Num(r->games - r->wins) + "  -  " + Num(r->games) + " " + L("games"));
			if (ImGui::IsWindowHovered())
			{
				draw->AddRect(a, z, Col(Pal().accent, 0.7f), 12.0f, 0, 1.5f);
				Hand();
				RichTip(FormatText(L("%s vs %s").c_str(), name.c_str(), CharName(r->opp).c_str()), r->opp, "",
					{ RateRow(L("Win rate"), rate), PlainRow(L("Record"), Record(r->wins, r->games)), PlainRow(L("Games"), Num(r->games)) },
					{ L("Click: these replays") }, FormatText(L("Best and worst count only matchups with %d+ games.").c_str(), need));
				if (ImGui::IsMouseClicked(0))
				{
					ReplayQuery q;
					q.steam = g.profile;
					q.character = g.profileCharacter;
					q.opponent = r->opp;
					ShowReplays(q);
				}
			}
		}
		ImGui::EndChild();
	}

	void DrawPlayTimes(const JsonValue& p, ImVec2 size)
	{
		if (BeginCard("hours", L("Play times"), "", size))
		{
			const JsonValue* tzv = p.Get("tz");
			const bool theirs = tzv && !tzv->IsNull();
			if (g.clock < 0 || (g.clock == 0 && !theirs))
				g.clock = theirs ? 0 : 1;
			const int mine = LocalUtcOffset();
			const int offset = g.clock == 0 ? (int)tzv->AsInt() : g.clock == 1 ? mine : 0;
			// the clock switch, top right
			const ImVec2 keep = ImGui::GetCursorPos();
			std::vector<std::pair<int, std::string>> clocks;
			if (theirs)
				clocks.push_back({ 0, FormatText(L("Their time (%s)").c_str(), TzName((int)tzv->AsInt()).c_str()) });
			clocks.push_back({ 1, FormatText(L("Your time (%s)").c_str(), TzName(mine).c_str()) });
			clocks.push_back({ 2, "UTC" });
			float sw = 0;
			for (const auto& c : clocks)
				sw += ImGui::CalcTextSize(c.second.c_str()).x + ImGui::GetStyle().FramePadding.x * 2 + 4;
			ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - sw - 20, 12));
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, 3));
			for (size_t i = 0; i < clocks.size(); ++i)
			{
				if (i)
					ImGui::SameLine(0, 4);
				if (Chip(clocks[i].second, g.clock == clocks[i].first, ("clk" + std::to_string(i)).c_str()))
					g.clock = clocks[i].first;
			}
			ImGui::PopStyleVar();
			ImGui::SetCursorPos(keep);
			long long h[24] = {}, top = 1, total = p.Int("hours_games");
			const int shift = (int)std::lround(offset / 60.0);
			if (const JsonValue* list = p.Get("hours_utc"))
				for (int i = 0; i < 24 && i < (int)list->items.size(); ++i)
					h[((i + shift) % 24 + 24) % 24] = list->items[i].AsInt();
			int peak = 0;
			for (int i = 0; i < 24; ++i)
			{
				top = (std::max)(top, h[i]);
				if (h[i] > h[peak]) peak = i;
			}
			char busiest[32];
			sprintf_s(busiest, "%02d:00-%02d:00", peak, (peak + 1) % 24);
			TextColoured(Pal().textFaint, total ? FormatText(L("When their %s matches with a known time were played. Busiest: %s").c_str(), Num(total).c_str(), busiest)
				: L("No match of theirs has a known time of day."));
			const ImVec2 o = ImGui::GetCursorScreenPos();
			const ImVec2 avail = ImGui::GetContentRegionAvail();
			const float axis = Em() * 1.2f, y1 = o.y + avail.y - axis, y0 = o.y + 6;
			const float bw = avail.x / 24.0f;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			int hover = -1;
			for (int i = 0; i < 24; ++i)
			{
				const float x = o.x + i * bw;
				const float v = (float)h[i] / top;
				if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(x, y0), ImVec2(x + bw, y1 + axis)))
				{
					hover = i;
					draw->AddRectFilled(ImVec2(x + 1, y0), ImVec2(x + bw - 1, y1), Col(Pal().accent, 0.08f), 4.0f);
				}
				if (h[i] > 0)
					draw->AddRectFilled(ImVec2(x + 2, y1 - (std::max)(3.0f, (y1 - y0) * v)), ImVec2(x + bw - 2, y1), Col(Pal().accent, 0.35f + 0.65f * v), 4.0f);
				if (i % 3 == 0)
				{
					LabUi::PushFontPx(Em() * 0.75f);
					draw->AddText(ImVec2(x + 2, y1 + 4), Col(Pal().textFaint), std::to_string(i).c_str());
					ImGui::PopFont();
				}
			}
			if (hover >= 0)
			{
				char span[32];
				sprintf_s(span, "%02d:00 - %02d:00", hover, (hover + 1) % 24);
				RichTip(span, -1, g.clock == 0 ? L("Their time") : g.clock == 1 ? L("Your time") : "UTC",
					{ PlainRow(L("Matches"), Num(h[hover])), PlainRow(L("Share of the day"), Percent(total ? (double)h[hover] / total : 0)) },
					hover == peak && h[hover] ? std::vector<std::string>{ L("Their busiest hour") } : std::vector<std::string>{});
			}
			ImGui::Dummy(avail);
		}
		EndCard();
	}

	void DrawMostPlayed(const JsonValue& p, ImVec2 size)
	{
		const JsonValue* chars = p.Get("characters");
		const int n = chars ? (int)chars->items.size() : 0;
		if (BeginCard("chars", n == 1 ? L("Most played  (1 character)") : FormatText(L("Most played  (%d characters)").c_str(), n), "", size))
		{
			std::vector<const JsonValue*> rows;
			if (chars)
				for (const JsonValue& c : chars->items)
					rows.push_back(&c);
			auto lv = [](const JsonValue* c) { const JsonValue* m = c->Get("max_level"); return m && !m->IsNull() ? m->AsInt() : 0LL; };
			auto rate = [](const JsonValue* c) { return c->Int("games") ? (double)c->Int("wins") / c->Int("games") : 0.0; };
			std::stable_sort(rows.begin(), rows.end(), [&](const JsonValue* a, const JsonValue* b) {
				double x = 0, y = 0;
				if (g.chSort == 0) { const std::string na = CharName((int)a->Int("character")), nb = CharName((int)b->Int("character")); if (na == nb) return false; return g.chDesc ? na > nb : na < nb; }
				if (g.chSort == 1) { x = (double)a->Int("games"); y = (double)b->Int("games"); }
				else if (g.chSort == 2) { x = rate(a); y = rate(b); }
				else { x = (double)lv(a); y = (double)lv(b); }
				if (x == y) return a->Int("games") > b->Int("games");
				return g.chDesc ? x > y : x < y;
			});
			const float cw = ImGui::GetContentRegionAvail().x - 8;
			const float xRank = cw - Em() * 13.5f, xGames = cw - Em() * 6.5f, xRate = cw - Em() * 2.8f;
			SortTitles("chs", { { 0, xRank, L("CHARACTER"), 0 }, { xRank, Em() * 6.5f, L("HIGHEST"), 3, L("The highest rank they reached on the character") },
				{ xGames, Em() * 3.6f, L("GAMES"), 1 }, { xRate, Em() * 2.8f, L("WR"), 2, L("Win rate") } }, g.chSort, g.chDesc);
			ImGui::BeginChild("rows");
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float icon = Em() * 1.6f, rowH = icon + 6;
			for (const JsonValue* c : rows)
			{
				const int ch = (int)c->Int("character");
				ImGui::PushID(ch);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				bool hovered = false;
				if (ListRow("r", cw, rowH, ch == g.profileCharacter, &hovered))
					g.profileCharacter = ch == g.profileCharacter ? -1 : ch;
				const float mid = at.y + rowH * 0.5f, ty = mid - Em() * 0.5f;
				CharacterIcon::Draw(draw, ch, ImVec2(at.x, mid - icon * 0.5f), ImVec2(at.x + icon, mid + icon * 0.5f));
				draw->AddText(ImVec2(at.x + icon + 8, ty), Col(Pal().text), CharName(ch).c_str());
				const long long l = lv(c);
				LabUi::PushFontPx(Em() * 0.9f);
				draw->AddText(ImVec2(at.x + xRank, mid - Em() * 0.45f), Col(l > 0 ? RankColour(l) : Pal().textFaint), l > 0 ? RankText(l).c_str() : "-");
				ImGui::PopFont();
				draw->AddText(ImVec2(at.x + xGames, ty), Col(Pal().textSoft), Num(c->Int("games")).c_str());
				draw->AddText(ImVec2(at.x + xRate, ty), Col(DbTheme::RateColour(rate(c))), Percent(rate(c)).c_str());
				if (hovered)
				{
					const std::string reached = c->Str("max_level_reached");
					std::vector<TipRow> tr = { PlainRow(L("Games"), Num(c->Int("games"))), RateRow(L("Win rate"), rate(c)),
						PlainRow(L("Record"), Record(c->Int("wins"), c->Int("games"))), { L("Highest rank"), RankText(l), l > 0 ? RankColour(l) : Pal().textFaint } };
					if (!reached.empty())
						tr.push_back(PlainRow(L("First reached"), Day(reached)));
					RichTip(CharName(ch), ch, L("Last played") + " " + Ago(c->Str("last_played")), tr,
						{ ch == g.profileCharacter ? L("Click: every character") : FormatText(L("Click: only %s").c_str(), CharName(ch).c_str()) });
				}
				ImGui::PopID();
			}
			ImGui::EndChild();
		}
		EndCard();
	}

	void DrawProfileMatchups(const JsonValue& p, ImVec2 size, const std::string& who)
	{
		if (BeginCard("mus", L("Matchups  vs each character"), "", size))
		{
			bool any = false;
			std::vector<MuRow> rows = MatchupRows(p, &any);
			RankedSwitch("pmf", any);
			std::sort(rows.begin(), rows.end(), [](const MuRow& a, const MuRow& b) {
				int c = 0;
				if (g.pmSort == 0) c = CharName(a.opp) < CharName(b.opp) ? -1 : CharName(a.opp) > CharName(b.opp) ? 1 : 0;
				else if (g.pmSort == 1) c = a.games < b.games ? -1 : a.games > b.games ? 1 : 0;
				else { const double x = (double)a.wins / a.games, y = (double)b.wins / b.games; c = x < y ? -1 : x > y ? 1 : 0; }
				if (c == 0) return a.games > b.games;
				return g.pmDesc ? c > 0 : c < 0;
			});
			long long top = 1;
			for (const MuRow& r : rows) top = (std::max)(top, r.games);
			const float cw = ImGui::GetContentRegionAvail().x - 8;
			const float xGames = cw * 0.42f, rateW = Em() * 6.5f, xRate = cw - rateW;
			SortTitles("mut", { { 0, xGames, L("OPPONENT"), 0 }, { xGames, xRate - xGames, L("GAMES"), 1 }, { xRate, rateW, L("WIN RATE"), 2 } }, g.pmSort, g.pmDesc);
			ImGui::BeginChild("rows");
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (rows.empty())
				Centred(L("No games here."), Pal().textFaint);
			const float icon = Em() * 1.6f, rowH = icon + 6;
			for (const MuRow& r : rows)
			{
				ImGui::PushID(r.opp);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				bool hovered = false;
				const bool clicked = ListRow("r", cw, rowH, false, &hovered);
				const float mid = at.y + rowH * 0.5f, ty = mid - Em() * 0.5f;
				CharacterIcon::Draw(draw, r.opp, ImVec2(at.x, mid - icon * 0.5f), ImVec2(at.x + icon, mid + icon * 0.5f));
				draw->AddText(ImVec2(at.x + icon + 8, ty), Col(Pal().text), Fit(CharName(r.opp), xGames - icon - 14).c_str());
				const float gx = at.x + xGames, barW = (std::max)(20.0f, xRate - xGames - Em() * 3.6f);
				draw->AddRectFilled(ImVec2(gx, mid - 3), ImVec2(gx + barW, mid + 3), Col(Pal().barTrack), 3.0f);
				draw->AddRectFilled(ImVec2(gx, mid - 3), ImVec2(gx + (std::max)(6.0f, barW * (float)r.games / top), mid + 3), Col(Pal().accent), 3.0f);
				draw->AddText(ImVec2(gx + barW + 8, ty), Col(Pal().textSoft), Num(r.games).c_str());
				const double rate = (double)r.wins / r.games;
				RateBarAt(draw, at.x + xRate, mid, rateW - Em() * 2.9f, rate);
				draw->AddText(ImVec2(at.x + xRate + rateW - Em() * 2.9f + 6, ty), Col(DbTheme::RateColour(rate)), Percent(rate).c_str());
				if (hovered)
					RichTip(FormatText(L("%s vs %s").c_str(), who.c_str(), CharName(r.opp).c_str()), r.opp, "",
						{ RateRow(L("Win rate"), rate), PlainRow(L("Record"), Record(r.wins, r.games)), PlainRow(L("Games"), Num(r.games)) },
						{ L("Click: these replays") }, g.rankedOnly && any ? L("Games with a LV1 / AUTH player left out.") : std::string());
				if (clicked)
				{
					ReplayQuery q;
					q.steam = g.profile;
					q.character = g.profileCharacter;
					q.opponent = r.opp;
					ShowReplays(q);
				}
				ImGui::PopID();
			}
			ImGui::EndChild();
		}
		EndCard();
	}

	void DrawOpponents(const JsonValue& p, ImVec2 size, const Links& links)
	{
		if (BeginCard("opps", FormatText(L("Most played against  (%s players)").c_str(), Num(p.Int("opponents_total")).c_str()), "", size))
		{
			std::vector<const JsonValue*> rows;
			if (const JsonValue* list = p.Get("opponents"))
				for (const JsonValue& o : list->items)
					rows.push_back(&o);
			auto rate = [](const JsonValue* o) { return o->Int("games") ? (double)o->Int("wins") / o->Int("games") : 0.0; };
			std::stable_sort(rows.begin(), rows.end(), [&](const JsonValue* a, const JsonValue* b) {
				if (g.opSort == 0 || g.opSort == 3)
				{
					const std::string x = g.opSort == 0 ? Lower(a->Str("name")) : a->Str("last_played"), y = g.opSort == 0 ? Lower(b->Str("name")) : b->Str("last_played");
					if (x == y) return false;
					return g.opDesc ? x > y : x < y;
				}
				const double x = g.opSort == 1 ? (double)a->Int("games") : rate(a), y = g.opSort == 1 ? (double)b->Int("games") : rate(b);
				if (x == y) return a->Int("games") > b->Int("games");
				return g.opDesc ? x > y : x < y;
			});
			const float cw = ImGui::GetContentRegionAvail().x - 8;
			const float xLast = cw - Em() * 7.6f, xRate = xLast - Em() * 3.4f, xGames = xRate - Em() * 4.0f;
			SortTitles("opt", { { 0, xGames, L("PLAYER"), 0 }, { xGames, Em() * 3.8f, L("GAMES"), 1 }, { xRate, Em() * 3.2f, L("WR"), 2, L("Their win rate against this player") },
				{ xLast, Em() * 7.6f, L("LAST GAME"), 3, L("Their last replay together in the database") } }, g.opSort, g.opDesc);
			ImGui::BeginChild("rows");
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (rows.empty())
				Centred(L("No other player here."), Pal().textFaint);
			const float av = Em() * 1.6f, rowH = av + 6;
			for (const JsonValue* o : rows)
			{
				const uint64_t sid = _strtoui64(o->Str("steamid64").c_str(), nullptr, 10);
				ImGui::PushID((int)(sid & 0x7fffffff));
				const ImVec2 at = ImGui::GetCursorScreenPos();
				bool hovered = false, right = false;
				const bool clicked = ListRow("r", cw, rowH, false, &hovered, &right);
				const float mid = at.y + rowH * 0.5f, ty = mid - Em() * 0.5f;
				draw->AddRectFilled(ImVec2(at.x, mid - av * 0.5f), ImVec2(at.x + av, mid + av * 0.5f), Col(Pal().field), av * 0.2f);
				SteamAvatars::Draw(draw, sid, ImVec2(at.x, mid - av * 0.5f), ImVec2(at.x + av, mid + av * 0.5f));
				const std::string name = FullPlayerName(o->Str("name"), sid);
				RememberName(sid, name);
				draw->AddText(ImVec2(at.x + av + 8, ty), Col(Pal().text), Fit(name, xGames - av - 14).c_str());
				const double rt = rate(o);
				draw->AddText(ImVec2(at.x + xGames, ty), Col(Pal().textSoft), Num(o->Int("games")).c_str());
				draw->AddText(ImVec2(at.x + xRate, ty), Col(DbTheme::RateColour(rt)), Percent(rt).c_str());
				draw->AddText(ImVec2(at.x + xLast, ty), Col(Pal().textFaint), Fit(Ago(o->Str("last_played")), Em() * 7.6f).c_str());
				if (hovered)
				{
					const std::string lp = o->Str("last_played");
					RichTip(name, -1, g.profileCharacter >= 0 ? FormatText(L("Against them as %s").c_str(), CharName(g.profileCharacter).c_str()) : std::string(),
						{ PlainRow(L("Games together"), Num(o->Int("games"))), RateRow(L("Win rate"), rt), PlainRow(L("Record"), Record(o->Int("wins"), o->Int("games"))),
						  PlainRow(L("Last replay together"), lp.empty() ? "-" : Day(lp) + "  (" + Ago(lp) + ")") },
						{ L("Click: their profile"), L("Right-click: replays, Steam") });
				}
				if (clicked)
					OpenProfile(sid, -1);
				if (right)
					ImGui::OpenPopup("##oppmenu");
				ImGui::SetNextWindowBgAlpha(1.0f);
				if (ImGui::BeginPopup("##oppmenu"))
				{
					TextColoured(Pal().textFaint, name);
					PlayerMenuItems(sid, -1, links, true);
					ImGui::EndPopup();
				}
				ImGui::PopID();
			}
			ImGui::EndChild();
		}
		EndCard();
	}

	// ---- the website's further overview sections and the profile's favourites ------------------
	// (servers with migration 012: /api/v2/stats/rivalries, the overview's match settings, the
	// profile's "tastes"; each only when /api/v2/capabilities lists it)

	std::string StageNameOf(int id)
	{
		const int i = StageCatalog::FindByStageId(id);
		return i >= 0 ? std::string(StageCatalog::Get(i).name) : L("Stage") + " " + std::to_string(id);
	}
	std::string MusicNameOf(int id)
	{
		const int i = MusicCatalog::FindById(id);
		return i >= 0 ? std::string(MusicCatalog::Get(i).title) : L("Track") + " " + std::to_string(id);
	}
	std::string ColourNameOf(int slot) { return FormatText(L("Colour %d").c_str(), slot + 1); }

	// A stage's picture (the game's stage select art, as the website's img/stages) covering
	// [a, z]: the art inside the picture's octagonal frame, cut to the box's shape.
	bool StagePictureOf(ImDrawList* draw, int id, ImVec2 a, ImVec2 z, float alpha, float rounding)
	{
		const int i = StageCatalog::FindByStageId(id);
		int w = 0, h = 0;
		const ImTextureID tex = i >= 0 ? StageCatalog::Picture(i, &w, &h) : 0;
		if (!tex || w <= 0 || h <= 0 || z.x - a.x < 2 || z.y - a.y < 2)
			return false;
		ImVec2 u0(0.225f, 0.0625f), u1(0.776f, 0.9375f);   // the game's 1024x256 pictures
		if (w < h * 3)
		{
			u0 = ImVec2(0.09f, 0.07f);   // the mod's own screenshots (hidden stages): the same frame, drawn in
			u1 = ImVec2(0.91f, 0.93f);
		}
		const float artA = (u1.x - u0.x) * w / ((u1.y - u0.y) * h), boxA = (z.x - a.x) / (z.y - a.y);
		if (artA > boxA)
		{
			const float k = (u1.x - u0.x) * (1 - boxA / artA) * 0.5f;
			u0.x += k; u1.x -= k;
		}
		else
		{
			const float k = (u1.y - u0.y) * (1 - artA / boxA) * 0.5f;
			u0.y += k; u1.y -= k;
		}
		draw->AddImageRounded(ImTextureRef(tex), a, z, u0, u1, IM_COL32(255, 255, 255, (int)(255 * alpha)), rounding);
		return true;
	}

	// The favourite star (the replay browser's): filled gold when on.
	void DrawStar(ImDrawList* draw, ImVec2 c, float r, bool on, bool hovered)
	{
		ImVec2 pts[10];
		for (int k = 0; k < 10; ++k)
		{
			const float angle = -1.5707963f + k * 0.6283185f;
			const float rr = (k % 2) ? r * 0.45f : r;
			pts[k] = ImVec2(c.x + cosf(angle) * rr, c.y + sinf(angle) * rr);
		}
		const ImVec4 gold(0.96f, 0.78f, 0.26f, 1.0f);
		if (on)
			for (int k = 0; k < 10; ++k)   // a star is not convex: fill it as a fan from the centre
				draw->AddTriangleFilled(c, pts[k], pts[(k + 1) % 10], Col(gold));
		draw->AddPolyline(pts, 10, Col(on || hovered ? gold : Pal().textFaint), ImDrawFlags_Closed, 1.5f);
	}

	// A database replay of an API answer as the replay browser lists it (watch, save, favourite).
	ReplayLibrary::Item ItemOf(const JsonValue& m)
	{
		ReplayLibrary::Item item;
		item.source = ReplayLibrary::Source_Database;
		item.dbFile = item.fileName = m.Str("filename");
		for (int s = 0; s < 2; ++s)
		{
			const std::string p = "p" + std::to_string(s + 1);
			item.name[s] = m.Str(p.c_str());
			item.steam[s] = _strtoui64(m.Str((p + "_steamid64").c_str()).c_str(), nullptr, 10);
			item.character[s] = (int)m.Int((p + "_toon").c_str(), -1);
			item.level[s] = (int)m.Int((p + "_level").c_str(), -1);
			item.colour[s] = (int)m.Int((p + "_color").c_str(), -1);
		}
		item.winner = (int)m.Int("winner", -1);
		item.stage = (int)m.Int("stage", -1);
		return item;
	}

	// A profile's matches, newest first. The same fields as the website's (histRow in its app.js)
	// and as a replay row: result and rounds, both characters in their colours, the stage, the
	// opponent (character, rank, Stylish), the music and the length (Local: played on one PC),
	// when, then favourite, watch and save.
	void DrawMatchHistory(const std::string& id, ImVec2 size, const Links& links)
	{
		const int sel = g.profileCharacter;
		const std::string key = id + "_" + std::to_string(sel);
		if (g.histKey != key)
		{
			g.histKey = key;
			g.histLimit = 30;
		}
		const std::string title = sel >= 0 ? FormatText(L("Match history  as %s").c_str(), CharName(sel).c_str()) : L("Match history");
		if (BeginCard("hist", title, L("Newest first. Click a row for the opponent's profile."), size))
		{
			const std::string path = "/api/v2/replays?player=" + id + "&limit=" + std::to_string(g.histLimit) + "&sort=newest" +
				(sel >= 0 ? "&character=" + std::to_string(sel) : "");
			static std::shared_ptr<const JsonValue> s_last;
			static std::string s_lastKey;
			const ReplayStats::Result r = ReplayStats::Fetch(path, 300);
			if (r.json) { s_last = r.json; s_lastKey = key; }
			const JsonValue* data = r.json ? r.json.get() : (s_lastKey == key ? s_last.get() : nullptr);
			if (!data)
				Ready(r);
			else
			{
				ImGui::BeginChild("rows");
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const float cw = ImGui::GetContentRegionAvail().x - 8;
				const float rowH = Em() * 2.9f, inner = rowH - 4;
				const float icon = inner - 6;
				const JsonValue* list = data->Get("replays");
				if (!list || list->items.empty())
					Centred(L("No matches."), Pal().textFaint);
				std::string whyNot;
				const bool canWatch = ReplayLibrary::CanWatch(whyNot);
				auto flag = [](const JsonValue* v) { return v && (v->text == "true" || v->text == "1"); };
				int i = 0;
				if (list)
					for (const JsonValue& m : list->items)
					{
						ImGui::PushID(i++);
						const int me = m.Str("p1_steamid64") == id ? 1 : 2, them = 3 - me;
						const bool won = m.Int("winner", -1) == me - 1;
						const std::string ps = "p" + std::to_string(them), mp = "p" + std::to_string(me);
						const uint64_t oid = _strtoui64(m.Str((ps + "_steamid64").c_str()).c_str(), nullptr, 10);
						const std::string oname = oid ? FullPlayerName(m.Str(ps.c_str()), oid) : L("Offline player");
						const int myChar = (int)m.Int((mp + "_toon").c_str()), oc = (int)m.Int((ps + "_toon").c_str());
						const int myCol = (int)m.Int((mp + "_color").c_str(), -1), oCol = (int)m.Int((ps + "_color").c_str(), -1);
						const JsonValue* olv = m.Get((ps + "_level").c_str());
						const int stage = (int)m.Int("stage", -1), bgm = (int)m.Int("bgm", -1);
						const bool local = m.Int("netplay", -1) == 0;
						const bool oStylish = flag(m.Get((ps + "_stylish").c_str())), myStylish = flag(m.Get((mp + "_stylish").c_str()));
						const MatchFacts facts = RoundsFacts(m.Str("rounds"), (int)m.Int("match_frames"), me - 1, m.Str("p1"), m.Str("p2"));
						const ImVec2 at = ImGui::GetCursorScreenPos();
						draw->AddRectFilled(ImVec2(at.x - 4, at.y), ImVec2(at.x + cw, at.y + inner), Col(Pal().row), 8.0f);
						bool hovered = false;
						ImGui::SetNextItemAllowOverlap();
						const bool clicked = ListRow("r", cw, inner, false, &hovered);
						if (oid)
							SteamUserMenu::Attach(oid, oname, oc);
						const float mid = at.y + inner * 0.5f;

						// the right end first (the columns in between take what is left): actions, when, music
						const float side = Em() * 1.75f, actW = side * 3 + 8;
						const float dateW = Em() * 6.4f;
						const float xAct = at.x + cw - actW - 2, xDate = xAct - dateW - 6;
						// result and rounds: "WIN" over "2-1"
						const ImVec4 tone = won ? Pal().good : Pal().bad;
						const float pw = Em() * 3.4f;
						draw->AddRectFilled(ImVec2(at.x + 2, at.y + 4), ImVec2(at.x + 2 + pw, at.y + inner - 4), Col(tone, 0.16f), 5.0f);
						LabUi::PushFontPx(Em() * 0.8f);
						{
							const std::string res = won ? L("WIN") : L("LOSS");
							const ImVec2 rs = ImGui::CalcTextSize(res.c_str());
							const float ry = facts.score.empty() ? mid - rs.y * 0.5f : mid - rs.y;
							draw->AddText(ImVec2(at.x + 2 + (pw - rs.x) * 0.5f, ry), Col(tone), res.c_str());
							if (!facts.score.empty())
							{
								const ImVec2 ss = ImGui::CalcTextSize(facts.score.c_str());
								draw->AddText(ImVec2(at.x + 2 + (pw - ss.x) * 0.5f, mid), Col(tone, 0.8f), facts.score.c_str());
								if (ImGui::IsMouseHoveringRect(ImVec2(at.x + 2, at.y), ImVec2(at.x + 2 + pw, at.y + inner)) && ImGui::IsWindowHovered())
									hovered = false, ImGui::SetTooltip("%s", facts.tip.c_str());
							}
						}
						ImGui::PopFont();
						// both characters in the colours they played, facing each other
						float x = at.x + pw + 12;
						auto sprite = [&](int c, int col, bool flip) {
							const ImVec2 a(x, mid - icon * 0.5f), z(x + icon, mid + icon * 0.5f);
							if (col >= 0 && col < ColourSlotArt::kSlotCount)
								ColourSlotArt::Draw(draw, c, col, a, z, flip);
							else
								CharacterIcon::Draw(draw, c, a, z, flip);
						};
						sprite(myChar, myCol, true);
						x += icon + 2;
						draw->AddText(ImVec2(x, mid - Em() * 0.5f), Col(Pal().textFaint), "vs");
						x += ImGui::CalcTextSize("vs").x + 2;
						sprite(oc, oCol, false);
						x += icon + 10;
						// the stage
						{
							const float sh = inner - 10, sw = sh * 2.6f;
							if (StagePictureOf(draw, stage, ImVec2(x, mid - sh * 0.5f), ImVec2(x + sw, mid + sh * 0.5f), 1.0f, 5.0f))
								draw->AddRect(ImVec2(x, mid - sh * 0.5f), ImVec2(x + sw, mid + sh * 0.5f), Col(Pal().text, 0.08f), 5.0f);
							else
								draw->AddRectFilled(ImVec2(x, mid - sh * 0.5f), ImVec2(x + sw, mid + sh * 0.5f), Col(Pal().panel), 5.0f);
							if (stage >= 0 && ImGui::IsMouseHoveringRect(ImVec2(x, at.y), ImVec2(x + sw, at.y + inner)) && ImGui::IsWindowHovered())
								hovered = false, ImGui::SetTooltip("%s", (L("Stage:") + " " + StageNameOf(stage) + (bgm >= 0 ? "\n" + L("Music:") + " " + MusicNameOf(bgm) : std::string())).c_str());
							x += sw + 12;
						}
						// music and length: only when the opponent keeps room for a name
						const float musW = Em() * 8.5f;
						const bool showMus = xDate - x - musW - 10 >= Em() * 7.0f;
						const float xMus = showMus ? xDate - musW - 6 : xDate;
						// the opponent: name, then character - rank (and Stylish)
						draw->AddText(ImVec2(x, mid - Em() * 1.02f), Col(Pal().text), Fit(oname, xMus - x - 10).c_str());
						LabUi::PushFontPx(Em() * 0.85f);
						{
							float sx = x;
							const std::string sub = CharName(oc);
							draw->AddText(ImVec2(sx, mid + 1), Col(Pal().textFaint), sub.c_str());
							sx += ImGui::CalcTextSize((sub + "  ").c_str()).x;
							if (olv && !olv->IsNull() && olv->AsInt() > 0)
							{
								const std::string rk = RankText(olv->AsInt());
								draw->AddText(ImVec2(sx, mid + 1), Col(RankColour(olv->AsInt())), rk.c_str());
								sx += ImGui::CalcTextSize((rk + "  ").c_str()).x;
							}
							if (oStylish && sx + Em() * 3.5f < xMus)
							{
								const std::string tag = L("Stylish");
								const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
								draw->AddRect(ImVec2(sx, mid + 1), ImVec2(sx + ts.x + 10, mid + 2 + ts.y), Col(Pal().line), 4.0f);
								draw->AddText(ImVec2(sx + 5, mid + 1), Col(Pal().textSoft), tag.c_str());
							}
							// music over length (and Local)
							if (showMus)
							{
								if (bgm >= 0)
								{
									LabUi::DrawIcon(draw, LabUi::Icon_Note, ImVec2(xMus + Em() * 0.4f, mid - Em() * 0.45f), Em() * 0.75f, Col(Pal().accent));
									draw->AddText(ImVec2(xMus + Em() * 0.95f, mid - Em() * 0.95f), Col(Pal().textSoft), Fit(MusicNameOf(bgm), musW - Em()).c_str());
								}
								float lx = xMus;
								if (!facts.length.empty())
								{
									draw->AddText(ImVec2(lx, mid + 1), Col(Pal().textFaint), facts.length.c_str());
									lx += ImGui::CalcTextSize((facts.length + "  ").c_str()).x;
								}
								if (local)
								{
									const std::string tag = L("Local");
									const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
									draw->AddRect(ImVec2(lx, mid + 1), ImVec2(lx + ts.x + 10, mid + 2 + ts.y), Col(Pal().line), 4.0f);
									draw->AddText(ImVec2(lx + 5, mid + 1), Col(Pal().textSoft), tag.c_str());
								}
							}
						}
						ImGui::PopFont();
						// when: day over time
						{
							std::string tip;
							const std::string when = MatchWhen(m, &tip);
							const size_t cut = when.rfind("  ");
							std::string day = cut == std::string::npos ? when : when.substr(0, cut), time = cut == std::string::npos ? std::string() : when.substr(cut + 2);
							const JsonValue* tz = m.Get("recorder_tz");
							if ((!tz || tz->IsNull()) && !time.empty())
								time += " " + L("(their clock)");
							LabUi::PushFontPx(Em() * 0.9f);
							draw->AddText(ImVec2(xDate, mid - Em() * 1.0f), Col(Pal().text), day.c_str());
							draw->AddText(ImVec2(xDate, mid + 1), Col(Pal().textFaint), Fit(time, dateW).c_str());
							ImGui::PopFont();
							if (ImGui::IsMouseHoveringRect(ImVec2(xDate, at.y), ImVec2(xDate + dateW, at.y + inner)) && ImGui::IsWindowHovered())
								hovered = false, ImGui::SetTooltip("%s", tip.c_str());
						}
						// favourite, watch, save
						{
							const ReplayLibrary::Item item = ItemOf(m);
							const float by = mid - side * 0.5f;
							ImGui::SetCursorScreenPos(ImVec2(xAct, by));
							const bool favorite = ReplayLibrary::IsFavorite(item);
							if (ImGui::InvisibleButton("##fav", ImVec2(side, side)))
								ReplayLibrary::SetFavorite(item, !favorite);
							const bool starHovered = ImGui::IsItemHovered();
							if (starHovered)
								ImGui::SetTooltip("%s", (favorite ? L("Remove from your favourites") : L("Keep this replay in your favourites")).c_str());
							DrawStar(draw, ImVec2(xAct + side * 0.5f, mid), side * 0.36f, favorite, starHovered);
							ImGui::SetCursorScreenPos(ImVec2(xAct + side + 4, by));
							if (LabUi::IconButton("##watch", LabUi::Icon_Play, side, Col(canWatch ? Pal().accent : Pal().textFaint),
								canWatch ? L("Watch").c_str() : (L("To watch a replay:") + " " + L(whyNot.c_str())).c_str(), true, !canWatch) && canWatch)
							{
								std::string why;
								if (ReplayLibrary::Watch(item, why))
								{
									if (links.watched)
										links.watched();
								}
							}
							ImGui::SetCursorScreenPos(ImVec2(xAct + (side + 4) * 2, by));
							if (LabUi::IconButton("##save", LabUi::Icon_Download, side, Col(Pal().textSoft), L("Keep a copy in your archive").c_str()))
								ReplayLibrary::SaveToArchive(item);
						}
						ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + inner));
						ImGui::Dummy(ImVec2(cw, 4));
						if (hovered)
						{
							const JsonValue* mlv = m.Get((mp + "_level").c_str());
							auto lvRow = [&](const std::string& label, const JsonValue* v) {
								const long long lv = v && !v->IsNull() ? v->AsInt() : 0;
								return TipRow{ label, lv > 0 ? RankText(lv) : L("Unranked"), lv > 0 ? RankColour(lv) : Pal().textFaint };
							};
							std::vector<TipRow> rows = { { L("Result"), (won ? L("WIN") : L("LOSS")) + (facts.score.empty() ? std::string() : "  " + facts.score), won ? Pal().good : Pal().bad },
								lvRow(L("Their rank"), olv), lvRow(L("Own rank"), mlv) };
							if (myStylish || oStylish)
								rows.push_back(PlainRow(L("Stylish"), myStylish && oStylish ? L("Both") : myStylish ? L("Own") : L("Theirs")));
							if (!facts.length.empty())
								rows.push_back(PlainRow(L("Length"), facts.length + (local ? "  (" + L("Local") + ")" : std::string())));
							if (stage >= 0)
								rows.push_back(PlainRow(L("Stage"), StageNameOf(stage)));
							if (bgm >= 0)
								rows.push_back(PlainRow(L("Music"), MusicNameOf(bgm)));
							RichTip(FormatText(won ? L("Won against %s").c_str() : L("Lost to %s").c_str(), oname.c_str()), oc,
								CharName(myChar) + " vs " + CharName(oc), rows,
								oid ? std::vector<std::string>{ L("Click: their profile") } : std::vector<std::string>{});
						}
						if (clicked && oid)
							OpenProfile(oid, -1);
						ImGui::PopID();
					}
				if (data->Get("next_cursor") && !data->Get("next_cursor")->IsNull() && g.histLimit < 300)
				{
					ImGui::Dummy(ImVec2(0, 2));
					if (ImGui::Button((r.json ? L("Show more") : L("Loading")).c_str(), ImVec2(cw, 0)) && r.json)
						g.histLimit = (std::min)(300, g.histLimit + 30);
				}
				ImGui::EndChild();
			}
		}
		EndCard();
	}

	// A bar of shares: each part's width and colour, left to right.
	void SplitBar(ImDrawList* draw, ImVec2 a, ImVec2 z, const std::vector<std::pair<double, ImVec4>>& parts)
	{
		draw->AddRectFilled(a, z, Col(Pal().barTrack), (z.y - a.y) * 0.5f);
		float x = a.x;
		for (const auto& p : parts)
		{
			const float w = (float)((z.x - a.x) * p.first);
			if (w > 0.5f)
				draw->AddRectFilled(ImVec2(x, a.y), ImVec2(x + w, z.y), Col(p.second), (z.y - a.y) * 0.5f,
					x == a.x ? (x + w >= z.x - 0.5f ? ImDrawFlags_RoundCornersAll : ImDrawFlags_RoundCornersLeft) : (x + w >= z.x - 0.5f ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersNone));
			x += w;
		}
	}

	// A search box at a card's top right (the website's cardsearch), over the title line. Typing
	// is taken after a short pause (each change would be another request); Enter takes it at once.
	// Returns true when the text to search changed.
	bool CardSearch(const char* id, char* buf, size_t size, std::string& applied, double& typedAt, const std::string& hint, float width,
		float delay = 0.35f)
	{
		const ImVec2 back = ImGui::GetCursorScreenPos();
		ImGuiWindow* card = ImGui::GetCurrentWindow();
		ImGui::SetCursorScreenPos(ImVec2(card->Pos.x + card->Size.x - 20 - width, card->Pos.y + 13));
		ImGui::SetNextItemWidth(width);
		const bool enter = ImGui::InputTextWithHint(id, hint.c_str(), buf, size, ImGuiInputTextFlags_EnterReturnsTrue);
		if (ImGui::IsItemEdited())
			typedAt = ImGui::GetTime();
		ImGui::SetCursorScreenPos(back);
		std::string now = buf;
		while (!now.empty() && now.back() == ' ') now.pop_back();
		while (!now.empty() && now.front() == ' ') now.erase(0, 1);
		if (now != applied && (enter || ImGui::GetTime() - typedAt > delay))
		{
			applied = now;
			return true;
		}
		return false;
	}

	// Biggest rivalries: the pairs of players who met most (the website's overview). With a server
	// that has rivalry_search: a player search (that player on the left) and every column sorted
	// by the server.
	int g_rivLimit = 20;
	struct RivState { char q[64] = ""; std::string applied; double typedAt = 0; int sort = 1; bool desc = true; } g_riv;
	const char* const kRivSorts[5] = { "player", "games", "record", "opponent", "last" };
	void DrawRivalriesCard(float width, float height)
	{
		const bool search = Capability("rivalry_search") == 1;
		std::string path = "/api/v2/stats/rivalries?limit=" + std::to_string(g_rivLimit);
		if (search)
		{
			path += std::string("&sort=") + kRivSorts[g_riv.sort] + "&order=" + (g_riv.desc ? "desc" : "asc");
			if (g_riv.applied.size() >= 2)
				path += "&q=" + ReplayStats::Escape(g_riv.applied);
		}
		const ReplayStats::Result r = ReplayStats::Fetch(path, 300);
		static std::shared_ptr<const JsonValue> s_last;   // the last list stays up while the next one loads
		if (r.json)
			s_last = r.json;
		const std::shared_ptr<const JsonValue> j = r.json ? r.json : s_last;
		std::string title = L("Biggest rivalries");
		if (BeginCard("rivals", title, L("The two players who met each other most often. Click a pair for their replays together."), ImVec2(width, height)))
		{
			if (search && CardSearch("##rivq", g_riv.q, sizeof(g_riv.q), g_riv.applied, g_riv.typedAt, L("Search a player"), Em() * 12))
				g_rivLimit = 20;
			if (j)
			{
				// the count next to the title, as the site has it
				const long long pairs = j->Int("pairs"), matched = j->Int("matched", pairs);
				const std::string count = g_riv.applied.size() >= 2 && search
					? FormatText(L("%s of %s pairs").c_str(), Num(matched).c_str(), Num(pairs).c_str())
					: FormatText(L("%s pairs with %s+ games").c_str(), Num(pairs).c_str(), Num(j->Int("min_games", 50)).c_str());
				ImGuiWindow* card = ImGui::GetCurrentWindow();
				LabUi::PushFontPx(Em() * 1.15f);
				const float tw = ImGui::CalcTextSize(title.c_str()).x;
				ImGui::PopFont();
				ImGui::GetWindowDrawList()->AddText(nullptr, Em() * 0.85f, ImVec2(card->Pos.x + 20 + tw + Em() * 0.6f, card->Pos.y + 16 + Em() * 0.3f),
					Col(Pal().textFaint), count.c_str());
			}
			if (!j)
				Ready(r);
			else
			{
				// The rows' scrollbar is always there, so the titles over them are placed on the
				// same width and each one stays over its column.
				const float cw = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize;
				const float numW = Em() * 3.4f, recW = Em() * 8.5f, gamesW = Em() * 4.2f, lastW = Em() * 7.6f;
				const float sideW = (cw - numW - recW - gamesW - lastW - Em() * 2.0f) * 0.5f;
				const float xA = numW, xRec = xA + sideW + Em() * 0.5f, xB = xRec + recW + Em() * 0.5f, xGames = xB + sideW + Em() * 0.5f, xLast = xGames + gamesW;
				int sort = search ? g_riv.sort : -1000;
				bool desc = g_riv.desc;
				const int k = search ? 0 : -100;   // without the server's sorting, titles only
				SortTitles("rvt", { { 0, numW, "#", -1, L("Their place among the biggest rivalries") },
					{ xA, sideW, L("PLAYER"), k + 0 }, { xRec, recW, L("RECORD"), k + 2, L("Wins of each, left - right. Sorted by the left player's share of the wins"), 2 },
					{ xB, sideW, L("OPPONENT"), k + 3, std::string(), 1 }, { xGames, gamesW - Em() * 0.6f, L("GAMES"), k + 1, std::string(), 1 },
					{ xLast, lastW, L("LAST GAME"), k + 4, L("Their last replay together in the database"), 1 } }, sort, desc, { 0, 3 });
				if (search && (sort != g_riv.sort || desc != g_riv.desc))
				{
					g_riv.sort = sort;
					g_riv.desc = desc;
					g_rivLimit = 20;
				}
				ImGui::BeginChild("rows", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar);
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const JsonValue* list = j->Get("rivalries");
				if (!list || list->items.empty())
					Centred(g_riv.applied.size() >= 2 && search ? L("No rivalry with a player of that name.") : L("No two players have met that often yet."), Pal().textFaint);
				const float av = Em() * 1.7f, icon = Em() * 2.4f, rowH = icon + 8;
				int n = 0;
				if (list)
					for (const JsonValue& v : list->items)
					{
						++n;
						const uint64_t a = _strtoui64(v.Str("a").c_str(), nullptr, 10), b = _strtoui64(v.Str("b").c_str(), nullptr, 10);
						const long long games = v.Int("games"), aw = v.Int("a_wins"), bw = v.Int("b_wins");
						const int ca = (int)v.Int("a_character", -1), cb = (int)v.Int("b_character", -1);
						const std::string an = FullPlayerName(v.Str("a_name"), a), bn = FullPlayerName(v.Str("b_name"), b);
						RememberName(a, an);
						RememberName(b, bn);
						ImGui::PushID(n);
						const ImVec2 at = ImGui::GetCursorScreenPos();
						bool hovered = false;
						const bool clicked = ListRow("r", cw, rowH, false, &hovered);
						const float mid = at.y + rowH * 0.5f;
						// the pair's place among the biggest (the server's rank, whatever the order)
						const long long place = v.Int("rank", search ? 0 : n);
						if (place > 0)
							DrawFitted(draw, ImVec2(at.x + 2, mid - Em() * 0.5f), numW - 4, Pal().textFaint, Num(place));
						// a side: the character (facing the other, in the look's hat), the avatar, the name over the character's name
						auto side = [&](float x, float w, uint64_t sid, const std::string& name, int c, bool right) {
							const float ix = right ? x + w - icon : x, ax = right ? ix - 6 - av : ix + icon + 6;
							if (c >= 0)
								CharacterIcon::Draw(draw, c, ImVec2(ix, mid - icon * 0.5f), ImVec2(ix + icon, mid + icon * 0.5f), !right, Em() * 0.62f);
							draw->AddRectFilled(ImVec2(ax, mid - av * 0.5f), ImVec2(ax + av, mid + av * 0.5f), Col(Pal().field), av * 0.2f);
							SteamAvatars::Draw(draw, sid, ImVec2(ax, mid - av * 0.5f), ImVec2(ax + av, mid + av * 0.5f));
							const float tw = w - icon - av - 18;
							const std::string nm = Fit(name, tw), cn = c >= 0 ? Fit(CharName(c), tw) : std::string();
							LabUi::PushFontPx(Em() * 0.85f);
							const float cnW = ImGui::CalcTextSize(cn.c_str()).x;
							ImGui::PopFont();
							const float nmW = ImGui::CalcTextSize(nm.c_str()).x;
							const float tx = right ? ax - 8 - nmW : ax + av + 8, cx = right ? ax - 8 - cnW : ax + av + 8;
							draw->AddText(ImVec2(tx, mid - Em() * 0.95f), Col(Pal().text), nm.c_str());
							draw->AddText(nullptr, Em() * 0.85f, ImVec2(cx, mid + Em() * 0.05f), Col(Pal().textFaint), cn.c_str());
						};
						side(at.x + xA, sideW, a, an, ca, false);
						side(at.x + xB, sideW, b, bn, cb, true);
						// the record, each side's number in its win-rate colour, a bar of both
						const double ra = games ? (double)aw / games : 0, rb = games ? (double)bw / games : 0;
						{
							const std::string sa = Num(aw), sb = Num(bw), dash = " - ";
							const float wa = ImGui::CalcTextSize(sa.c_str()).x, wd = ImGui::CalcTextSize(dash.c_str()).x, wb = ImGui::CalcTextSize(sb.c_str()).x;
							float x = at.x + xRec + (recW - wa - wd - wb) * 0.5f;
							draw->AddText(ImVec2(x, mid - Em() * 0.95f), Col(DbTheme::RateColour(ra)), sa.c_str());
							draw->AddText(ImVec2(x + wa, mid - Em() * 0.95f), Col(Pal().textFaint), dash.c_str());
							draw->AddText(ImVec2(x + wa + wd, mid - Em() * 0.95f), Col(DbTheme::RateColour(rb)), sb.c_str());
							SplitBar(draw, ImVec2(at.x + xRec, mid + Em() * 0.35f), ImVec2(at.x + xRec + recW, mid + Em() * 0.35f + 6),
								{ { ra, DbTheme::RateColour(ra) }, { rb, DbTheme::RateColour(rb) } });
						}
						const std::string gs = Num(games);
						draw->AddText(ImVec2(at.x + xGames + gamesW - ImGui::CalcTextSize(gs.c_str()).x - Em() * 0.6f, mid - Em() * 0.5f), Col(Pal().textSoft), gs.c_str());
						const std::string lp = v.Str("last_played"), ago = Fit(Ago(lp), lastW);
						draw->AddText(ImVec2(at.x + xLast + lastW - ImGui::CalcTextSize(ago.c_str()).x, mid - Em() * 0.5f), Col(Pal().textFaint), ago.c_str());
						// a name opens that player's profile; the rest of the row, their replays together
						const float mx = ImGui::GetIO().MousePos.x - at.x;
						const bool onA = hovered && mx >= xA && mx < xA + sideW, onB = hovered && mx >= xB && mx < xB + sideW;
						SteamUserMenu::AttachWhen(onA || onB, onA ? a : b, onA ? an : bn, onA ? ca : cb);
						if (hovered)
						{
							const long long draws = games - aw - bw;
							std::vector<TipRow> rows = { { an, Num(aw) + " " + L("wins") + " (" + Percent(ra) + ")", DbTheme::RateColour(ra) },
								{ bn, Num(bw) + " " + L("wins") + " (" + Percent(rb) + ")", DbTheme::RateColour(rb) } };
							if (draws > 0)
								rows.push_back(PlainRow(L("Draws"), Num(draws)));
							rows.push_back(PlainRow(L("Last game"), lp.empty() ? "-" : Day(lp) + "  (" + Ago(lp) + ")"));
							RichTip(an + " vs " + bn, -1, FormatText(L("%s games against each other").c_str(), Num(games).c_str()), rows,
								{ onA || onB ? L("Click: their profile") : L("Click: their replays together") });
						}
						if (clicked)
						{
							if (onA || onB)
								OpenProfile(onA ? a : b, -1);
							else
							{
								ReplayQuery q;
								q.steam = a;
								q.name = an;
								q.opponentSteam = b;
								q.opponentName = bn;
								ShowReplays(q);
							}
						}
						ImGui::PopID();
					}
				const long long matched = j->Int("matched", j->Int("pairs"));
				if (list && (int)list->items.size() >= g_rivLimit && g_rivLimit < 100 && (long long)list->items.size() < matched)
				{
					ImGui::Dummy(ImVec2(0, 4));
					if (ImGui::Button((r.json ? L("Show more") : L("Loading")).c_str(), ImVec2(cw, 0)) && r.json)
						g_rivLimit = (std::min)(100, g_rivLimit + 20);
				}
				ImGui::EndChild();
			}
		}
		EndCard();
	}

	// How the matches were played: online or on one PC, Stylish controls (the website's overview):
	// every character's Stylish share, searched by name and sorted by any column (all from the
	// overview's numbers, no request).
	struct StyState { char q[40] = ""; std::string applied; double typedAt = 0; int sort = 1; bool desc = true; } g_sty;
	void DrawPlayCard(float width, float height)
	{
		if (BeginCard("play", L("How they play"), L("From the settings each replay file keeps."), ImVec2(width, height)))
		{
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const float cw = ImGui::GetContentRegionAvail().x;
			const long long tot = g_over.online + g_over.local;
			if (tot > 0)
			{
				const double on = (double)g_over.online / tot;
				const ImVec2 at = ImGui::GetCursorScreenPos();
				char lp[16];
				_snprintf_s(lp, _TRUNCATE, "%.1f%%", 100.0 * g_over.local / tot);
				LabUi::PushFontPx(Em() * 1.6f);
				const std::string big = Percent(on), big2 = lp;
				const float bw = ImGui::CalcTextSize(big.c_str()).x, b2w = ImGui::CalcTextSize(big2.c_str()).x;
				draw->AddText(at, Col(Pal().text), big.c_str());
				ImGui::PopFont();
				const std::string onl = L("online"), loc = L("on one PC");
				draw->AddText(ImVec2(at.x + bw + 6, at.y + Em() * 0.55f), Col(Pal().text), onl.c_str());
				const float lw = ImGui::CalcTextSize(loc.c_str()).x;
				draw->AddText(ImVec2(at.x + cw - lw, at.y + Em() * 0.55f), Col(Pal().textSoft), loc.c_str());
				LabUi::PushFontPx(Em() * 1.6f);
				draw->AddText(ImVec2(at.x + cw - lw - 6 - b2w, at.y), Col(Pal().textSoft), big2.c_str());
				ImGui::PopFont();
				SplitBar(draw, ImVec2(at.x, at.y + Em() * 2.2f), ImVec2(at.x + cw, at.y + Em() * 2.2f + 10), { { on, Pal().accent }, { 1 - on, Pal().textFaint } });
				ImGui::Dummy(ImVec2(cw, Em() * 2.2f + 10));
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", FormatText(L("%s online matches\n%s local versus matches (two players on one PC)").c_str(), Num(g_over.online).c_str(), Num(g_over.local).c_str()).c_str());
				ImGui::Dummy(ImVec2(0, Em() * 0.4f));
			}
			long long st = 0, all = 0;
			struct Sty { int c; long long st, n; double r; };
			std::vector<Sty> rows;
			double top = 0.0001;
			const std::string q = Lower(g_sty.applied);
			for (int c = 0; c < kCharacters; ++c)
			{
				const long long n = g_over.stylish[c][0] + g_over.stylish[c][1];
				st += g_over.stylish[c][1];
				all += n;
				if (n <= 0)
					continue;
				const double r = (double)g_over.stylish[c][1] / n;
				top = (std::max)(top, r);
				if (q.empty() || Lower(CharName(c)).find(q) != std::string::npos)
					rows.push_back({ c, g_over.stylish[c][1], n, r });
			}
			if (all > 0)
			{
				char sp[16];
				_snprintf_s(sp, _TRUNCATE, "%.1f%%", 100.0 * st / all);
				TextColoured(Pal().text, L("Stylish controls"));
				ImGui::SameLine(0, Em() * 0.6f);
				TextSized(1.25f, Pal().text, sp);
				ImGui::SameLine(0, Em() * 0.6f);
				TextColoured(Pal().textFaint, L("of the players in a match"));
				ImGui::Dummy(ImVec2(0, Em() * 0.3f));
				// the list's caption, with its search box at the right end of the line
				{
					const ImVec2 at = ImGui::GetCursorScreenPos();
					const float sw = Em() * 11;
					LabUi::PushFontPx(Em() * 0.8f);
					draw->AddText(ImVec2(at.x, at.y + Em() * 0.35f), Col(Pal().textFaint), L("STYLISH BY CHARACTER").c_str());
					ImGui::PopFont();
					ImGui::SetCursorScreenPos(ImVec2(at.x + cw - sw, at.y));
					ImGui::SetNextItemWidth(sw);
					const bool enter = ImGui::InputTextWithHint("##styq", L("Search a character").c_str(), g_sty.q, sizeof(g_sty.q), ImGuiInputTextFlags_EnterReturnsTrue);
					(void)enter;
					g_sty.applied = g_sty.q;   // no request: the list follows every key
					ImGui::Dummy(ImVec2(0, 2));
				}
				const float lw = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize;
				const float pctW = Em() * 3.6f, nW = Em() * 4.2f, barW = (std::min)(Em() * 6.0f, (std::max)(Em() * 3.0f, lw * 0.25f));
				const float xN = lw - nW, xPct = xN - Em() * 0.6f - pctW, xBar = xPct - Em() * 0.6f - barW;
				SortTitles("sty", { { 0, xBar - Em() * 0.6f, L("CHARACTER"), 0 }, { xBar, barW, L("STYLISH"), 1, L("Share of their players who used Stylish controls") },
					{ xN, nW, L("PLAYED"), 2, L("Times the character was played (each side of a match counts)"), 1 } }, g_sty.sort, g_sty.desc);
				std::sort(rows.begin(), rows.end(), [](const Sty& x, const Sty& y) {
					int c = g_sty.sort == 0 ? CharName(x.c).compare(CharName(y.c)) : g_sty.sort == 2 ? (x.n < y.n ? -1 : x.n > y.n) : (x.r < y.r ? -1 : x.r > y.r);
					if (g_sty.desc) c = -c;
					return c != 0 ? c < 0 : x.n > y.n;
				});
				ImGui::BeginChild("sty", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar);
				ImDrawList* d2 = ImGui::GetWindowDrawList();
				const float icon = Em() * 2.0f, rowH = icon + 6;
				if (rows.empty())
					Centred(L("No character by that name."), Pal().textFaint);
				for (const Sty& s : rows)
				{
					ImGui::PushID(s.c);
					const ImVec2 at = ImGui::GetCursorScreenPos();
					bool hovered = false;
					const bool clicked = ListRow("r", lw, rowH, false, &hovered);
					const float mid = at.y + rowH * 0.5f;
					CharacterIcon::Draw(d2, s.c, ImVec2(at.x, mid - icon * 0.5f), ImVec2(at.x + icon, mid + icon * 0.5f), false, Em() * 0.55f);
					DrawFitted(d2, ImVec2(at.x + icon + 8, mid - Em() * 0.5f), xBar - icon - 16, Pal().text, CharName(s.c));
					char pc[16];
					_snprintf_s(pc, _TRUNCATE, "%.1f%%", 100.0 * s.r);
					const float pw = ImGui::CalcTextSize(pc).x;
					d2->AddRectFilled(ImVec2(at.x + xBar, mid - 4), ImVec2(at.x + xBar + barW, mid + 4), Col(Pal().barTrack), 4);
					d2->AddRectFilled(ImVec2(at.x + xBar, mid - 4), ImVec2(at.x + xBar + (std::max)(8.0f, barW * (float)(s.r / top)), mid + 4), Col(Pal().accent), 4);
					d2->AddText(ImVec2(at.x + xPct + pctW - pw, mid - Em() * 0.5f), Col(Pal().textSoft), pc);
					const std::string ns = Short(s.n);
					d2->AddText(ImVec2(at.x + xN + nW - ImGui::CalcTextSize(ns.c_str()).x, mid - Em() * 0.5f), Col(Pal().textFaint), ns.c_str());
					if (hovered)
						ImGui::SetTooltip("%s", FormatText(L("%s: %s of %s played with Stylish controls").c_str(), CharName(s.c).c_str(), Num(s.st).c_str(), Num(s.n).c_str()).c_str());
					if (clicked)
					{
						ReplayQuery rq;
						rq.character = s.c;
						ShowReplays(rq);
					}
					ImGui::PopID();
				}
				ImGui::EndChild();
			}
		}
		EndCard();
	}

	// Most played stages / most heard music: a ranked list of shares (the website's overview).
	void DrawSharesCard(const char* id, const std::string& title, const std::string& sub, float width, float height, bool stages)
	{
		if (BeginCard(id, title, sub, ImVec2(width, height)))
		{
			const auto& list = stages ? g_over.stages : g_over.music;
			long long tot = 0, top = 1;
			for (const auto& s : list) { tot += s.second; top = (std::max)(top, s.second); }
			ImGui::BeginChild("rows");
			ImDrawList* draw = ImGui::GetWindowDrawList();
			if (list.empty())
				Centred(stages ? L("No stage read from the replays yet.") : L("No music read from the replays yet."), Pal().textFaint);
			const float cw = ImGui::GetContentRegionAvail().x - 8;
			const float rowH = stages ? Em() * 2.4f : Em() * 1.75f, picW = Em() * 5.4f;
			const float lead = stages ? picW + Em() * 0.6f : Em() * 3.2f;
			const float pctW = Em() * 3.6f, barW = (std::min)(Em() * 7.0f, cw * 0.25f);
			int n = 0;
			for (const auto& s : list)
			{
				if (s.second <= 0)
					continue;
				++n;
				ImGui::PushID(n);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				bool hovered = false;
				ListRow("r", cw, rowH, false, &hovered);
				const float mid = at.y + rowH * 0.5f;
				const std::string name = stages ? StageNameOf(s.first) : MusicNameOf(s.first);
				if (stages)
				{
					const ImVec2 a(at.x + 2, mid - Em() * 1.05f), z(at.x + 2 + picW, mid + Em() * 1.05f);
					draw->AddRectFilled(a, z, Col(Pal().windowBg), 5.0f);
					StagePictureOf(draw, s.first, a, z, 1.0f, 5.0f);
				}
				else
				{
					draw->AddText(ImVec2(at.x + 2, mid - Em() * 0.5f), Col(Pal().textFaint), std::to_string(n).c_str());
					LabUi::DrawIcon(draw, LabUi::Icon_Note, ImVec2(at.x + Em() * 2.3f, mid), Em() * 0.85f, Col(Pal().accentHover));
				}
				draw->AddText(ImVec2(at.x + lead, mid - Em() * 0.5f), Col(Pal().text), Fit(name, cw - lead - barW - pctW - Em()).c_str());
				const float bx = at.x + cw - pctW - barW;
				draw->AddRectFilled(ImVec2(bx, mid - 4), ImVec2(bx + barW, mid + 4), Col(Pal().barTrack), 4);
				draw->AddRectFilled(ImVec2(bx, mid - 4), ImVec2(bx + barW * (float)s.second / top, mid + 4), Col(Pal().accent), 4);
				char pc[16];
				_snprintf_s(pc, _TRUNCATE, "%.1f%%", tot ? 100.0 * s.second / tot : 0.0);
				draw->AddText(ImVec2(at.x + cw - ImGui::CalcTextSize(pc).x - 4, mid - Em() * 0.5f), Col(Pal().textSoft), pc);
				if (hovered)
				{
					ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
					ImGui::SetTooltip("%s\n%s", name.c_str(), FormatText(L("%s matches (%s)").c_str(), Num(s.second).c_str(), pc).c_str());
				}
				ImGui::PopID();
			}
			ImGui::EndChild();
		}
		EndCard();
	}

	// Each character's most picked colour, in that colour (with the look's hat, as everywhere).
	float ColoursCardHeight(float width)
	{
		const float cellW = Em() * 8.2f, cellH = Em() * 9.4f;
		const int cols = (std::max)(1, (int)((width - 40) / (cellW + 8)));
		const int rows = (kCharacters + cols - 1) / cols;
		return Em() * 6.2f + rows * (cellH + 8) + 16;
	}
	void DrawColoursCard(float width)
	{
		if (BeginCard("colours", L("Favourite colours"), L("The colour each character is picked in most. Hover for the runners-up."), ImVec2(width, ColoursCardHeight(width))))
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 4));
			CheckLabel((L("Ignore Colour 1") + "##colours").c_str(), &g.ignoreColour1);
			ImGui::PopStyleVar();
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Colour 1 is every character's default colour, so it tops nearly every character. Leaving it out shows which of the other colours people actually pick; the percentages count only those.").c_str());
			ImGui::Dummy(ImVec2(0, 2));
			const int firstSlot = g.ignoreColour1 ? 1 : 0;
			ImDrawList* draw = ImGui::GetWindowDrawList();
			std::vector<int> chars;
			for (int c = 0; c < kCharacters; ++c)
				chars.push_back(c);
			std::sort(chars.begin(), chars.end(), [](int a, int b) { return CharName(a) < CharName(b); });
			const float cw = ImGui::GetContentRegionAvail().x;
			const int cols = (std::max)(1, (int)((cw + 8) / (Em() * 8.2f + 8)));
			const float cellW = (cw - (cols - 1) * 8) / cols, cellH = Em() * 9.4f;
			const ImVec2 o = ImGui::GetCursorScreenPos();
			int k = 0;
			for (int c : chars)
			{
				long long tot = 0;
				int best = -1;
				for (int s = firstSlot; s < 24; ++s)
				{
					tot += g_over.colours[c][s];
					if (g_over.colours[c][s] > 0 && (best < 0 || g_over.colours[c][s] > g_over.colours[c][best]))
						best = s;
				}
				if (best < 0)
					continue;
				const ImVec2 a(o.x + (k % cols) * (cellW + 8), o.y + (k / cols) * (cellH + 8)), z(a.x + cellW, a.y + cellH);
				++k;
				const bool hovered = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, z);
				draw->AddRectFilled(a, z, Col(hovered ? Pal().rowHover : Pal().row), 10.0f);
				ColourSlotArt::Draw(draw, c, best, ImVec2(a.x + 6, a.y + 10), ImVec2(z.x - 6, z.y - Em() * 2.6f));
				const std::string nm = Fit(CharName(c), cellW - 8);
				const float nw = ImGui::CalcTextSize(nm.c_str()).x;
				draw->AddText(ImVec2(a.x + (cellW - nw) * 0.5f, z.y - Em() * 2.4f), Col(Pal().text), nm.c_str());
				const std::string note = ColourNameOf(best) + "  " + Percent((double)g_over.colours[c][best] / tot);
				LabUi::PushFontPx(Em() * 0.85f);
				const float tw = ImGui::CalcTextSize(note.c_str()).x;
				draw->AddText(ImVec2(a.x + (cellW - tw) * 0.5f, z.y - Em() * 1.15f), Col(Pal().textFaint), note.c_str());
				ImGui::PopFont();
				if (hovered)
				{
					Hand();
					std::vector<std::pair<long long, int>> order;
					for (int s = firstSlot; s < 24; ++s)
						if (g_over.colours[c][s] > 0)
							order.emplace_back(g_over.colours[c][s], s);
					std::sort(order.rbegin(), order.rend());
					std::vector<TipRow> rows;
					for (size_t i = 0; i < order.size() && i < 5; ++i)
					{
						char pc[16];
						_snprintf_s(pc, _TRUNCATE, "%.1f%%", 100.0 * order[i].first / tot);
						rows.push_back(PlainRow(ColourNameOf(order[i].second), pc));
					}
					RichTip(CharName(c), c, L("Most picked colours"), rows, { L("Click: their replays") });
					if (ImGui::IsMouseClicked(0))
					{
						ReplayQuery q;
						q.character = c;
						ShowReplays(q);
					}
				}
			}
			ImGui::Dummy(ImVec2(cw, ((k + cols - 1) / cols) * (cellH + 8)));
		}
		EndCard();
	}

	float DrawOverviewMore(float width, Page& next)
	{
		(void)next;
		const float gap = ImGui::GetStyle().ItemSpacing.x;
		const bool rivals = Capability("rivalries") == 1, tastes = Capability("tastes") == 1 && g_over.tastes;
		const float start = ImGui::GetCursorPosY();
		if (rivals || tastes)
		{
			const float h = Em() * 24;
			if (rivals && tastes)
			{
				DrawRivalriesCard((width - gap) * 0.62f, h);
				ImGui::SameLine();
				DrawPlayCard((width - gap) * 0.38f, h);
			}
			else if (rivals)
				DrawRivalriesCard(width, h);
			else
				DrawPlayCard(width, h);
		}
		if (tastes)
		{
			const float h = Em() * 20;
			DrawSharesCard("stages", L("Most played stages"), L("Where the matches were fought."), (width - gap) * 0.5f, h, true);
			ImGui::SameLine();
			DrawSharesCard("music", L("Most heard music"), L("The battle theme each match played to."), (width - gap) * 0.5f, h, false);
			DrawColoursCard(width);
		}
		return ImGui::GetCursorPosY() - start;
	}

	// The profile's favourites from the replay headers (migration 012's "tastes"): [[kind, k1, k2, games]].
	struct Tastes
	{
		struct T { int kind, k1, k2; long long games; };
		std::vector<T> all;
		// the most played of a kind (optionally only rows with k1 == only), and the total of those rows
		const T* Top(int kind, int only = -1, long long* total = nullptr) const
		{
			const T* best = nullptr;
			long long sum = 0;
			for (const T& t : all)
				if (t.kind == kind && (only < 0 || t.k1 == only))
				{
					sum += t.games;
					if (!best || t.games > best->games)
						best = &t;
				}
			if (total)
				*total = sum;
			return best;
		}
	};
	Tastes ReadTastes(const JsonValue& p)
	{
		Tastes t;
		if (const JsonValue* list = p.Get("tastes"))
			for (const JsonValue& v : list->items)
				if (v.items.size() == 4)
					t.all.push_back({ (int)v.items[0].AsInt(), (int)v.items[1].AsInt(), (int)v.items[2].AsInt(), v.items[3].AsInt() });
		return t;
	}

	// The row of favourites under the profile's tiles: stage, music, signature colour, how they play.
	void DrawFavourites(const Tastes& t, int sel, int mostChar, float W, float gap)
	{
		// four in a row; two rows of two when they would be too narrow for their text (a big Mod GUI scale)
		const int cols = (W - gap * 3) / 4 < Em() * 15 ? 2 : 4;
		const float fw = (W - gap * (cols - 1)) / cols, fh = Em() * 5.4f;
		auto next = [&](int i) { if (i % cols) ImGui::SameLine(0, gap); else ImGui::Dummy(ImVec2(0, gap * 0.25f)); };
		long long stTot = 0, muTot = 0;
		const Tastes::T* stage = t.Top(1, -1, &stTot);
		const Tastes::T* song = t.Top(2, -1, &muTot);
		const int sigChar = sel >= 0 ? sel : mostChar;
		long long colTot = 0;
		const Tastes::T* colour = sigChar >= 0 ? t.Top(3, sigChar, &colTot) : nullptr;
		long long online = 0, local = 0, sty = 0, styAll = 0;
		for (const Tastes::T& x : t.all)
		{
			if (x.kind == 4) (x.k1 ? online : local) += x.games;
			if (x.kind == 5 && (sel < 0 || x.k1 == sel)) { styAll += x.games; if (x.k2) sty += x.games; }
		}
		auto card = [&](const char* id, const std::string& label, const std::string& value, const ImVec4& vc, const std::string& note, int stageId, int artChar, int artSlot) {
			ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
			ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
			ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 12));
			ImGui::BeginChild(id, ImVec2(fw, fh), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
			ImGui::PopStyleVar(2);
			ImGui::PopStyleColor();
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
			if (stageId >= 0)
			{
				// the stage at the card's right, fading in from the left as on the site
				const ImVec2 a(wp.x + ws.x * 0.3f, wp.y + 1), z(wp.x + ws.x - 1, wp.y + ws.y - 1);
				if (StagePictureOf(draw, stageId, a, z, 0.9f, 11.0f))
					draw->AddRectFilledMultiColor(a, ImVec2(a.x + ws.x * 0.45f, z.y), Col(Pal().panel), Col(Pal().panel, 0.0f), Col(Pal().panel, 0.0f), Col(Pal().panel));
			}
			float x0 = 0;
			if (artChar >= 0 && artSlot >= 0)
			{
				const float aw = Em() * 3.4f;
				ColourSlotArt::Draw(draw, artChar, artSlot, ImVec2(wp.x + 8, wp.y + 6), ImVec2(wp.x + 8 + aw, wp.y + ws.y - 6));
				x0 = aw - 4;
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + x0);
			}
			TextColoured(Pal().textSoft, Fit(label, fw - 36 - x0));
			if (x0 > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + x0);
			TextSized(1.35f, vc, Fit(value, (fw - 36 - x0) / 1.35f));
			if (x0 > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + x0);
			TextColoured(Pal().textFaint, Fit(note, fw - 36 - x0));
			ImGui::EndChild();
		};
		card("fav0", L("Favourite stage"), stage ? StageNameOf(stage->k1) : "-", Pal().text,
			stage ? FormatText(L("%s of their matches").c_str(), Percent((double)stage->games / stTot).c_str()) : L("not known yet"), stage ? stage->k1 : -1, -1, -1);
		if (stage && ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", StageNameOf(stage->k1).c_str());
		next(1);
		card("fav1", L("Favourite music"), song ? MusicNameOf(song->k1) : "-", Pal().text,
			song ? FormatText(L("%s of their matches").c_str(), Percent((double)song->games / muTot).c_str()) : L("not known yet"), -1, -1, -1);
		if (song && ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", MusicNameOf(song->k1).c_str());
		next(2);
		card("fav2", L("Signature colour"), colour ? ColourNameOf(colour->k2) : "-", Pal().accentHover,
			colour ? FormatText(L("on %s, %s of the time").c_str(), CharName(sigChar).c_str(), Percent((double)colour->games / colTot).c_str()) : L("not known yet"),
			-1, colour ? sigChar : -1, colour ? colour->k2 : -1);
		if (colour && ImGui::IsItemHovered())
		{
			std::vector<std::pair<long long, int>> order;
			for (const Tastes::T& x : t.all)
				if (x.kind == 3 && x.k1 == sigChar)
					order.emplace_back(x.games, x.k2);
			std::sort(order.rbegin(), order.rend());
			std::vector<TipRow> rows;
			for (size_t i = 0; i < order.size() && i < 5; ++i)
				rows.push_back(PlainRow(ColourNameOf(order[i].second), Percent((double)order[i].first / colTot)));
			RichTip(FormatText(L("%s's colours they pick most").c_str(), CharName(sigChar).c_str()), sigChar, "", rows, {});
		}
		next(3);
		std::string note = styAll ? FormatText(L("%s with Stylish controls").c_str(), Percent((double)sty / styAll).c_str()) : std::string();
		if (local)
			note += (note.empty() ? "" : "  -  ") + FormatText(L("%s on one PC").c_str(), Num(local).c_str());
		card("fav3", L("How they play"), online + local ? Percent((double)online / (online + local)) + " " + L("online") : "-", Pal().text, note, -1, -1, -1);
	}

	// A profile of an account with nothing on the database (the server's "player not found",
	// ReplayStats::Result::notFound): say so, and why, in place of "Could not load this.", which
	// stays for a server that failed or did not answer.
	void DrawPlayerNotFound(uint64_t steam)
	{
		const float avail = ImGui::GetContentRegionAvail().x;
		const float W = (std::min)(avail, Em() * 34);
		ImGui::Dummy(ImVec2(0, Em() * 2));
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - W) * 0.5f);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, Pal().panel);
		ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 14.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(Em() * 1.6f, Em() * 1.4f));
		const bool open = ImGui::BeginChild("notfound", ImVec2(W, 0),
			ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoScrollbar);
		ImGui::PopStyleVar(2);
		ImGui::PopStyleColor();
		if (open)
		{
			const float inner = ImGui::GetContentRegionAvail().x;
			const auto centre = [&](float w) { ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, (inner - w) * 0.5f)); };
			const float av = Em() * 4.5f;
			centre(av);
			Avatar(steam, av);
			ImGui::Dummy(ImVec2(0, Em() * 0.3f));
			const std::string title = L("This player has no replays in the database yet");
			// as large as fits on one line (up to 1.3x), wrapped only when even 1x does not fit
			const float titleW = ImGui::CalcTextSize(title.c_str()).x;
			const float scale = titleW > 0 ? (std::max)(1.0f, (std::min)(1.3f, inner / titleW)) : 1.3f;
			LabUi::PushFontPx(ImGui::GetFontSize() * scale);
			centre((std::min)(inner, ImGui::CalcTextSize(title.c_str()).x));
			ImGui::PushTextWrapPos(0.0f);
			TextColoured(Pal().text, title);
			ImGui::PopTextWrapPos();
			ImGui::PopFont();
			const std::string name = KnownName(steam);
			const std::string who = (name.empty() ? std::string() : name + "  -  ") + L("Steam ID") + " " + std::to_string(steam);
			centre(ImGui::CalcTextSize(who.c_str()).x);
			TextColoured(Pal().textFaint, who);
			ImGui::Dummy(ImVec2(0, Em() * 0.4f));
			ImGui::PushTextWrapPos(0.0f);
			TextColoured(Pal().textSoft, L("Nothing from this Steam account is on the replay database. Their matches show up here once they play online against someone who uploads replays with the Improvement Mod, unless they have turned replay uploads off."));
			ImGui::PopTextWrapPos();
		}
		ImGui::EndChild();
	}

	void DrawProfileFull(Page& next, const Links& links)
	{
		const std::string id = std::to_string(g.profile);
		const int sel = g.profileCharacter;
		const std::string path = "/api/v2/players/" + id + "/profile" + (sel >= 0 ? "?character=" + std::to_string(sel) : "");
		const ReplayStats::Result r = ReplayStats::Fetch(path, 300);
		// While another character's numbers load, the last ones stay up (no flash of "Loading").
		static std::shared_ptr<const JsonValue> s_last;
		static uint64_t s_lastId = 0;
		if (r.json) { s_last = r.json; s_lastId = g.profile; }
		const std::shared_ptr<const JsonValue> shown = r.json ? r.json : (s_lastId == g.profile ? s_last : nullptr);
		if (Chip("< " + L("Back"), false, "back"))
			next = g.profileFrom;
		if (!shown && r.notFound)
		{
			DrawPlayerNotFound(g.profile);
			return;
		}
		if (!shown)
		{
			Ready(r);
			return;
		}
		if (!r.json)
		{
			ImGui::SameLine(0, Em());
			ImGui::AlignTextToFramePadding();
			TextColoured(Pal().textFaint, L("Loading") + std::string((int)(ImGui::GetTime() * 3) % 4, '.'));
		}
		const JsonValue& p = *shown;
		const JsonValue* chars = p.Get("characters");
		ImGui::BeginChild("profile", ImVec2(0, 0), ImGuiChildFlags_None);
		const float W = ImGui::GetContentRegionAvail().x - 4, gap = Em() * 0.8f;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const std::string name = FullPlayerName(p.Str("name"), g.profile);
		RememberName(g.profile, name);

		// ---- hero: avatar, name, past names, Steam; the highest rank on the right --------------
		long long level = 0;
		int rankChar = -1;
		std::string reached;
		const JsonValue* standing = nullptr;
		const JsonValue* best = p.Get("best_rank");
		const JsonValue* crank = p.Get("character_rank");
		if (sel >= 0)
		{
			if (crank && !crank->IsNull()) { level = crank->Int("level"); rankChar = sel; reached = crank->Str("reached"); standing = crank; }
		}
		else if (best && !best->IsNull())
		{
			level = best->Int("level"); rankChar = (int)best->Int("character"); reached = best->Str("reached"); standing = best;
		}
		const ImVec4 rc = level > 0 ? RankColour(level) : Pal().textFaint;
		// The rank column's lines (drawn further down), measured first: the column is as wide as
		// its longest line needs (a long translation), within a share of the header.
		std::string upper = CharName(sel);
		for (char& ch : upper)
			ch = (char)toupper((unsigned char)ch);
		struct RankLine { std::string text; float scale; ImVec4 colour; };
		std::vector<RankLine> rankLines;
		rankLines.push_back({ sel >= 0 ? FormatText(L("HIGHEST RANK ON %s").c_str(), upper.c_str()) : L("HIGHEST RANK"), 0.78f, Pal().textFaint });
		if (level > 0)
		{
			rankLines.push_back({ RankText(level), 2.6f, rc });
			std::string on = sel >= 0 ? std::string() : FormatText(L("on %s").c_str(), CharName(rankChar).c_str());
			if (!reached.empty())
				on += (on.empty() ? "" : "  -  ") + FormatText(L("first reached %s").c_str(), Day(reached).c_str());
			rankLines.push_back({ on, 0.95f, Pal().textSoft });
			rankLines.push_back({ StandingText(standing), 0.9f, Pal().textFaint });
		}
		else
		{
			rankLines.push_back({ L("Unranked"), 2.0f, Pal().textFaint });
			rankLines.push_back({ sel >= 0 ? FormatText(L("Never ranked up %s").c_str(), CharName(sel).c_str()) : L("No ranked level in their replays"), 0.9f, Pal().textFaint });
		}
		float rankNeed = 0.0f;
		for (const RankLine& line : rankLines)
		{
			LabUi::PushFontPx(Em() * line.scale);
			rankNeed = (std::max)(rankNeed, ImGui::CalcTextSize(line.text.c_str()).x);
			ImGui::PopFont();
		}
		const float rankW = (std::max)(Em() * 23, (std::min)(rankNeed + Em() * 2.5f + 2, W * 0.45f));
		const float av = Em() * 6.0f;
		// the highest-ranked character, whole, left of the rank
		const float artW = level > 0 && rankChar >= 0 ? Em() * 5.2f : 0.0f;
		const float tx0 = Em() * 1.5f + av + Em() * 1.3f, textW = W - rankW - artW - tx0 - Em();
		// The buttons under the name, in rows that fit left of the rank (a big Mod GUI scale or a
		// long translation wraps them instead of running under the rank and the art).
		const ImVec2 btnPad(10, 5);
		std::vector<std::string> btns = { L("Steam ID") + "  " + id, L("Steam page"), L("Add friend"), L("See their replays") };
		if (links.makeBot)
			btns.push_back(L("Make a bot of this player"));
		std::vector<bool> btnBreak(btns.size(), false);
		int btnRows = 1;
		{
			float x = 0.0f;
			for (size_t i = 0; i < btns.size(); ++i)
			{
				const float w = ImGui::CalcTextSize(btns[i].c_str()).x + btnPad.x * 2;
				if (i > 0 && x + 6 + w > textW)
				{
					btnBreak[i] = true;
					++btnRows;
					x = w;
				}
				else
					x += (i > 0 ? 6 : 0) + w;
			}
		}
		const float btnRowH = ImGui::GetFontSize() + btnPad.y * 2 + 6;
		const float heroH = Em() * 8.6f + (btnRows - 1) * btnRowH;
		const ImVec2 h0 = ImGui::GetCursorScreenPos(), h1(h0.x + W, h0.y + heroH);
		draw->AddRectFilled(h0, h1, Col(Pal().panel), 14.0f);
		// Their favourites (servers with "tastes"): their most played stage behind the header,
		// fading in from the left, and their own colour on the character art, as on the website
		const Tastes tastes = Capability("tastes") == 1 ? ReadTastes(p) : Tastes();
		{
			const Tastes::T* fav = tastes.Top(1);
			if (fav && StagePictureOf(draw, fav->k1, ImVec2(h0.x + 1, h0.y + 1), ImVec2(h1.x - 1, h1.y - 1), 0.32f, 14.0f))
				draw->AddRectFilledMultiColor(ImVec2(h0.x + 1, h0.y + 1), ImVec2(h0.x + W * 0.55f, h1.y - 1),
					Col(Pal().panel, 0.85f), Col(Pal().panel, 0.0f), Col(Pal().panel, 0.0f), Col(Pal().panel, 0.85f));
		}
		draw->AddRectFilledMultiColor(ImVec2(h0.x + W * 0.4f, h0.y + 1), ImVec2(h1.x - 1, h1.y - 1), Col(rc, 0.0f), Col(rc, 0.17f), Col(rc, 0.04f), Col(rc, 0.0f));
		draw->AddRect(h0, h1, Col(Pal().line), 14.0f);
		draw->AddRectFilled(ImVec2(h0.x + 1, h0.y + 14), ImVec2(h0.x + 5, h1.y - 14), Col(rc, 0.85f), 2.0f);
		ImGui::SetCursorScreenPos(ImVec2(h0.x + Em() * 1.5f, h0.y + (heroH - av) * 0.5f));
		Avatar(g.profile, av);
		{
			const ImVec2 a = ImGui::GetItemRectMin(), z = ImGui::GetItemRectMax();
			draw->AddRect(ImVec2(a.x - 1, a.y - 1), ImVec2(z.x + 1, z.y + 1), Col(rc, 0.7f), av * 0.2f, 0, 2.0f);
		}
		if (artW > 0)
		{
			const Tastes::T* sig = tastes.Top(3, rankChar);
			if (sig)
				ColourSlotArt::Draw(draw, rankChar, sig->k2, ImVec2(h1.x - rankW - artW - Em() * 0.6f, h0.y + 8), ImVec2(h1.x - rankW - Em() * 0.6f, h1.y - 6));
			else
				CharacterIcon::Draw(draw, rankChar, ImVec2(h1.x - rankW - artW - Em() * 0.6f, h0.y + 8), ImVec2(h1.x - rankW - Em() * 0.6f, h1.y - 6));
		}
		const float tx = h0.x + tx0;
		float ty = h0.y + Em() * 1.0f;
		DrawFitted(draw, ImVec2(tx, ty), textW, Pal().text, name, 2.2f);
		ty += Em() * 2.4f;
		{
			std::string aka, akaTip;
			if (const JsonValue* names = p.Get("names"))
				for (const JsonValue& n : names->items)
				{
					aka += (aka.empty() ? "" : ", ") + n.text;
					akaTip += (akaTip.empty() ? "" : "\n") + n.text;
				}
			if (!aka.empty())
				DrawFitted(draw, ImVec2(tx, ty), textW, Pal().textFaint, L("aka") + " " + aka, 1.0f, L("Also played as:") + "\n" + akaTip);
		}
		ImGui::SetCursorScreenPos(ImVec2(tx, h1.y - Em() * 2.9f - (btnRows - 1) * btnRowH));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, btnPad);
		for (size_t i = 0; i < btns.size(); ++i)
		{
			if (i > 0 && !btnBreak[i])
				ImGui::SameLine(0, 6);
			else if (i > 0)
				ImGui::SetCursorScreenPos(ImVec2(tx, ImGui::GetItemRectMax().y + 6));
			switch (i)
			{
			case 0:
				if (ImGui::Button(btns[i].c_str()))
					ImGui::SetClipboardText(id.c_str());
				if (ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", L("Click: copy their Steam ID").c_str());
				break;
			case 1:
				if (ImGui::Button(btns[i].c_str()) && g_interfaces.pSteamFriendsWrapper)
					g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("steamid", CSteamID(g.profile));
				break;
			case 2:
				if (ImGui::Button(btns[i].c_str()) && g_interfaces.pSteamFriendsWrapper)
					g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("friendadd", CSteamID(g.profile));
				break;
			case 3:
				if (PrimaryButton(btns[i]))
				{
					ReplayQuery q;
					q.steam = g.profile;
					q.name = name;
					q.character = sel;
					ShowReplays(q);
				}
				break;
			default:
				if (ImGui::Button(btns[i].c_str()))
					links.makeBot(g.profile, sel);
				break;
			}
		}
		ImGui::PopStyleVar();
		{
			// the highest rank, right-aligned
			const float rx = h1.x - Em() * 1.5f;
			float ry = h0.y + Em() * 1.1f;
			draw->AddLine(ImVec2(h1.x - rankW, h0.y + Em()), ImVec2(h1.x - rankW, h1.y - Em()), Col(rc, 0.25f));
			auto right = [&](const std::string& text, float scale, const ImVec4& c) {
				LabUi::PushFontPx(Em() * scale);
				const std::string t = Fit(text, rankW - Em() * 2.5f);   // kept right of the divider
				const ImVec2 ts = ImGui::CalcTextSize(t.c_str());
				draw->AddText(ImVec2(rx - ts.x, ry), Col(c), t.c_str());
				ry += ts.y + 2;
				ImGui::PopFont();
			};
			for (const RankLine& line : rankLines)
				right(line.text, line.scale, line.colour);
			if (standing && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(ImVec2(h1.x - rankW - artW, h0.y), h1))
			{
				std::string top = StandingText(standing);
				top = top.substr(0, top.find(" ", 5));   // "Top 3%"
				RichTip(FormatText(L("%s on %s").c_str(), RankText(level).c_str(), CharName(rankChar).c_str()), rankChar,
					reached.empty() ? std::string() : FormatText(L("first reached %s").c_str(), Day(reached).c_str()),
					{ PlainRow(sel >= 0 ? FormatText(L("Ranked players of %s").c_str(), CharName(sel).c_str()) : L("Ranked players"), Num(standing->Int("ranked_players"))),
					  { L("Reached a higher rank"), Num(standing->Int("higher")), RankColour((std::min)(40LL, level + 1)) },
					  PlainRow(L("Reached the same one"), Num((std::max)(0LL, standing->Int("same") - 1))), { L("Standing"), top, rc } }, {});
			}
		}
		// right-click on the hero: the player menu
		if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(h0, h1) && ImGui::IsMouseClicked(1))
			ImGui::OpenPopup("##profilemenu");
		ImGui::SetNextWindowBgAlpha(1.0f);
		if (ImGui::BeginPopup("##profilemenu"))
		{
			PlayerMenuItems(g.profile, sel, links, false);
			ImGui::EndPopup();
		}
		ImGui::SetCursorScreenPos(ImVec2(h0.x, h1.y + gap));
		ImGui::Dummy(ImVec2(W, 0));

		// ---- tiles: games, win rate, characters, last played, uploads ----------------------------
		{
			long long allGames = 0;
			if (chars)
				for (const JsonValue& c : chars->items)
					allGames += c.Int("games");
			const long long games = p.Int("games"), wins = p.Int("wins");
			const double rate = games ? (double)wins / games : 0;
			// five in a row; 3 + 2 when they would be too narrow for their text (a big Mod GUI scale)
			const int cols = (W - gap * 4) / 5 < Em() * 12 ? 3 : 5;
			const float tw = (W - gap * (cols - 1)) / cols, th = Em() * 6.6f;
			auto next = [&](int i) { if (i % cols) ImGui::SameLine(0, gap); else ImGui::Dummy(ImVec2(0, gap * 0.25f)); };
			auto tile = [&](const char* tid, const std::string& label, const std::string& value, const ImVec4& vc, const std::string& note, int icons) {
				if (BeginCard(tid, "", "", ImVec2(tw, th)))
				{
					TextColoured(Pal().textSoft, Fit(label, tw - 40));
					TextSized(1.8f, vc, Fit(value, (tw - 40) / 1.8f));
					if (icons > 0 && chars)
					{
						const float s = Em() * 1.5f;
						const ImVec2 o = ImGui::GetCursorScreenPos();
						int k = 0;
						for (const JsonValue& c : chars->items)
						{
							if (k == icons)
								break;
							CharacterIcon::Draw(ImGui::GetWindowDrawList(), (int)c.Int("character"), ImVec2(o.x + k * (s + 2), o.y), ImVec2(o.x + k * (s + 2) + s, o.y + s));
							++k;
						}
						if ((int)chars->items.size() > icons)
							ImGui::GetWindowDrawList()->AddText(ImVec2(o.x + k * (s + 2) + 4, o.y + (s - Em()) * 0.5f), Col(Pal().textFaint), ("+" + std::to_string(chars->items.size() - icons)).c_str());
						ImGui::Dummy(ImVec2(s, s));
					}
					else
						TextColoured(Pal().textFaint, Fit(note, tw - 40));
				}
				EndCard();
			};
			char pct[16];
			_snprintf_s(pct, _TRUNCATE, "%.1f%%", rate * 100);
			tile("t0", sel >= 0 ? FormatText(L("Games as %s").c_str(), CharName(sel).c_str()) : L("Games"), Num(games), Pal().text,
				sel >= 0 ? FormatText(L("%s of all %s").c_str(), Percent(allGames ? (double)games / allGames : 0).c_str(), Num(allGames).c_str()) : L("in the database"), 0);
			next(1);
			tile("t1", L("Win rate"), pct, DbTheme::RateColour(rate), Num(wins) + " W  -  " + Num(games - wins) + " L", 0);
			next(2);
			tile("t2", L("Characters"), std::to_string(chars ? chars->items.size() : 0), Pal().text, "", 6);
			next(3);
			tile("t3", L("Last played"), Ago(p.Str("last_played")), Pal().text, Day(p.Str("last_played")), 0);
			next(4);
			tile("t4", L("Uploaded by them"), Num(p.Int("uploads")), Pal().text,
				FormatText(L("%s of their replays").c_str(), Percent(p.Int("replays") ? (double)p.Int("uploads") / p.Int("replays") : 0).c_str()), 0);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Replays they uploaded themselves: they were the one who recorded the match").c_str());
		}
		if (!tastes.all.empty())
		{
			int mostChar = -1;
			if (chars && !chars->items.empty())
				mostChar = (int)chars->items[0].Int("character", -1);
			ImGui::Dummy(ImVec2(0, gap * 0.25f));
			DrawFavourites(tastes, sel, mostChar, W, gap);
		}
		ImGui::Dummy(ImVec2(0, gap * 0.5f));

		// ---- character filter: everything under it is for the chosen character -------------------
		{
			ImGui::AlignTextToFramePadding();
			LabUi::PushFontPx(Em() * 0.8f);
			TextColoured(Pal().textFaint, L("VIEW WITH"));
			ImGui::PopFont();
			ImGui::SameLine(0, Em() * 0.6f);
			const float icon = Em() * 1.4f, h = icon + 10;
			float x = ImGui::GetCursorPosX();
			const float right = ImGui::GetContentRegionMax().x;
			auto chip = [&](int c, const std::string& label, long long games, long long lv) {
				const std::string n = Num(games);
				LabUi::PushFontPx(Em() * 0.85f);
				const float nw = ImGui::CalcTextSize(n.c_str()).x;
				ImGui::PopFont();
				const float cw = 8 + (c >= 0 ? icon + 6 : 4) + ImGui::CalcTextSize(label.c_str()).x + 8 + nw + 12;
				if (x + cw > right && x > Em() * 6)
				{
					ImGui::NewLine();
					ImGui::SetCursorPosX(Em() * 5.6f);
					x = Em() * 5.6f;
				}
				ImGui::PushID(c + 1);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				const bool on = sel == c;
				if (ImGui::InvisibleButton("f", ImVec2(cw, h)))
					g.profileCharacter = c;
				const bool hv = ImGui::IsItemHovered();
				draw->AddRectFilled(at, ImVec2(at.x + cw, at.y + h), Col(on ? Pal().accent : hv ? Pal().rowHover : Pal().row, on ? 0.25f : 1.0f), 8.0f);
				draw->AddRect(at, ImVec2(at.x + cw, at.y + h), Col(on ? Pal().accent : Pal().line), 8.0f);
				float cx = at.x + 8;
				if (c >= 0)
				{
					CharacterIcon::Draw(draw, c, ImVec2(cx, at.y + 5), ImVec2(cx + icon, at.y + 5 + icon));
					cx += icon + 6;
				}
				else
					cx += 4;
				draw->AddText(ImVec2(cx, at.y + (h - Em()) * 0.5f), Col(Pal().text), label.c_str());
				cx += ImGui::CalcTextSize(label.c_str()).x + 8;
				LabUi::PushFontPx(Em() * 0.85f);
				draw->AddText(ImVec2(cx, at.y + (h - Em() * 0.85f) * 0.5f), Col(Pal().textFaint), n.c_str());
				ImGui::PopFont();
				if (lv > 0)
					draw->AddCircleFilled(ImVec2(at.x + cw - 5, at.y + 5), 3.0f, Col(RankColour(lv)));
				if (hv)
				{
					Hand();
					if (c >= 0)
						RichTip(label, c, "", { PlainRow(L("Games"), n), { L("Highest rank"), RankText(lv), lv > 0 ? RankColour(lv) : Pal().textFaint } },
							{ sel == c ? L("Click: every character") : FormatText(L("Click: only %s").c_str(), label.c_str()) });
				}
				ImGui::PopID();
				x += cw + 6;
				ImGui::SameLine(0, 6);
			};
			long long all = 0;
			if (chars)
				for (const JsonValue& c : chars->items)
					all += c.Int("games");
			chip(-1, L("All characters"), all, 0);
			if (chars)
				for (const JsonValue& c : chars->items)
				{
					const JsonValue* m = c.Get("max_level");
					chip((int)c.Int("character"), CharName((int)c.Int("character")), c.Int("games"), m && !m->IsNull() ? m->AsInt() : 0);
				}
			ImGui::NewLine();
		}
		ImGui::Dummy(ImVec2(0, gap * 0.5f));

		// ---- play times | best and worst matchup ------------------------------------------------
		const std::string who = sel >= 0 ? CharName(sel) : name;
		{
			const float rowH = Em() * 12;
			const float left = (W - gap) * 0.62f, rightW = W - gap - left;
			DrawPlayTimes(p, ImVec2(left, rowH));
			ImGui::SameLine(0, gap);
			ImGui::BeginGroup();
			bool any = false;
			const std::vector<MuRow> rows = MatchupRows(p, &any);
			int need = 20;
			const MuRow* bestMu = PickMatchup(rows, false, &need);
			const MuRow* worstMu = PickMatchup(rows, true, &need);
			MatchupCard("best", bestMu, true, need, ImVec2(rightW, (rowH - gap) * 0.5f), who);
			MatchupCard("worst", worstMu, false, need, ImVec2(rightW, (rowH - gap) * 0.5f), who);
			ImGui::EndGroup();
		}
		ImGui::Dummy(ImVec2(0, gap * 0.25f));

		// ---- most played | matchups | most played against ---------------------------------------
		{
			const float rowH = Em() * 19;
			const float w1 = (W - gap * 2) * 0.31f, w2 = (W - gap * 2) * 0.33f, w3 = W - gap * 2 - w1 - w2;
			DrawMostPlayed(p, ImVec2(w1, rowH));
			ImGui::SameLine(0, gap);
			DrawProfileMatchups(p, ImVec2(w2, rowH), who);
			ImGui::SameLine(0, gap);
			DrawOpponents(p, ImVec2(w3, rowH), links);
		}
		ImGui::Dummy(ImVec2(0, gap * 0.25f));

		// ---- rank over time | match history --------------------------------------------------------
		{
			const float rowH = Em() * 22;
			const float w1 = (W - gap) * 0.44f, w2 = W - gap - w1;
			int chartChar = sel >= 0 ? sel : rankChar >= 0 ? rankChar : (chars && !chars->items.empty() ? (int)chars->items[0].Int("character") : 0);
			// A newer server: one line through every ranked match (all characters: a line each).
			const ReplayStats::Result series = Capability("rank_series") == 1
				? ReplayStats::Fetch("/api/v2/players/" + id + "/rank_series" + (sel >= 0 ? "?character=" + std::to_string(sel) : std::string()), 300)
				: ReplayStats::Result();
			if (Capability("rank_series") == 1)
			{
				const long long count = series.json ? series.json->Int("count") : 0;
				bool perChar = false;   // more than one character with ranked matches
				if (series.json && series.json->Get("ch"))
				{
					const RankSeries& rs = RankSeriesOf(*series.json);
					for (size_t i = 1; i < rs.ch.size() && !perChar; ++i)
						perChar = rs.ch[i] != rs.ch[0];
				}
				const std::string sub = !series.json ? L("Their rank in every ranked match")
					: FormatText((perChar ? L("%s ranked matches, oldest to newest, a line per character") : L("%s ranked matches, oldest to newest")).c_str(), Num(count).c_str());
				if (BeginCard("rank", sel >= 0 ? FormatText(L("Rank over time on %s").c_str(), CharName(sel).c_str()) : L("Rank over time"), sub, ImVec2(w1, rowH)))
				{
					if (Ready(series))
					{
						const ImVec2 avail = ImGui::GetContentRegionAvail();
						DrawRankSeries(*series.json, sel, avail.x, avail.y, g.profile, name);
					}
				}
			}
			else if (BeginCard("rank", FormatText(L("Rank over time on %s").c_str(), CharName(chartChar).c_str()),
				sel >= 0 ? L("Their rank across their replays, oldest to newest") : rankChar >= 0 ? L("Their highest-ranked character. Pick a character above for another.")
				: L("Their most played character. Pick a character above for another."), ImVec2(w1, rowH)))
			{
				// A newer server sends the chart's points with the profile (one call less).
				const JsonValue* sent = p.Get("rank_history");
				if (sent && !sent->IsNull() && sent->Int("character", -1) == chartChar)
				{
					const ImVec2 avail = ImGui::GetContentRegionAvail();
					DrawRankChart(*sent, avail.x, avail.y);
				}
				else
				{
					const ReplayStats::Result hist = ReplayStats::Fetch("/api/v2/players/" + id + "/history?points=120&character=" + std::to_string(chartChar), 300);
					if (Ready(hist))
					{
						const ImVec2 avail = ImGui::GetContentRegionAvail();
						DrawRankChart(*hist.json, avail.x, avail.y);
					}
				}
			}
			EndCard();
			ImGui::SameLine(0, gap);
			DrawMatchHistory(id, ImVec2(w2, rowH), links);
		}
		ImGui::Dummy(ImVec2(0, gap));
		ImGui::EndChild();
	}

	void DrawProfile(Page& next, const Links& links)
	{
		if (!g.profile)
		{
			next = Page_Players;
			return;
		}
		// The full profile where the database has it (capabilities); the older one elsewhere.
		const int full = ProfileAvailable();
		if (full == 1)
		{
			DrawProfileFull(next, links);
			return;
		}
		const std::string id = std::to_string(g.profile);
		const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/players/" + id, 300);
		if (Chip("< " + L("Back"), false, "back"))
			next = g.profileFrom;
		if (!r.json && r.notFound)
		{
			DrawPlayerNotFound(g.profile);
			return;
		}
		if (!r.json)
		{
			Ready(r);
			return;
		}
		const JsonValue& p = *r.json;
		const JsonValue* chars = p.Get("characters");
		long long games = 0, wins = 0, best = 0;
		int main = -1, bestChar = -1;
		if (chars)
			for (const JsonValue& c : chars->items)
			{
				games += c.Int("replays"); wins += c.Int("wins");
				const JsonValue* m = c.Get("max_level");
				if (m && !m->IsNull() && m->AsInt() > best) { best = m->AsInt(); bestChar = (int)c.Int("character"); }
				if (main < 0) main = (int)c.Int("character");
			}
		if (g.profileCharacter < 0)
			g.profileCharacter = main;

		// Header: avatar, name, other names, rank, numbers; actions on the right.
		const float actionsW = Em() * 24;
		ImGui::Dummy(ImVec2(0, 4));
		const ImVec2 headerTop = ImGui::GetCursorScreenPos();
		Avatar(g.profile, Em() * 5.5f);
		ImGui::SameLine(0, Em());
		ImGui::BeginGroup();
		const float textW = ImGui::GetContentRegionAvail().x - actionsW - Em() * 2;
		const std::string name = FullPlayerName(p.Str("name"), g.profile);
		RememberName(g.profile, name);
		{
			ImDrawList* draw = ImGui::GetWindowDrawList();
			const ImVec2 at = ImGui::GetCursorScreenPos();
			DrawFitted(draw, at, textW, Pal().text, name, 1.9f);
			ImGui::Dummy(ImVec2(textW, Em() * 1.9f));
			std::string aka, akaTip;
			if (const JsonValue* names = p.Get("names"))
				for (const JsonValue& n : names->items)
					if (n.text != p.Str("name"))
					{
						aka += (aka.empty() ? "" : ", ") + n.text;
						akaTip += (akaTip.empty() ? "" : "\n") + n.text;
					}
			if (!aka.empty())
			{
				const ImVec2 a2 = ImGui::GetCursorScreenPos();
				DrawFitted(draw, a2, textW, Pal().textFaint, L("Also played as") + " " + aka, 1.0f, L("Also played as:") + "\n" + akaTip);
				ImGui::Dummy(ImVec2(textW, Em()));
			}
		}
		RankBadge(best, 1.0f);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", L("The highest rank they reached, on any character").c_str());
		if (bestChar >= 0)
		{
			ImGui::SameLine(0, 6);
			ImGui::AlignTextToFramePadding();
			TextColoured(Pal().textFaint, FormatText(L("on %s").c_str(), CharName(bestChar).c_str()));
		}
		ImGui::SameLine(0, Em());
		TextColoured(Pal().textSoft, FormatText(L("%s replays  -  %s wins  -  last played %s").c_str(), Num(games).c_str(),
			Percent(games ? (double)wins / games : 0).c_str(), Ago(p.Str("last_played")).c_str()));
		if (p.Get("uploads"))
		{
			ImGui::SameLine(0, 0);
			TextColoured(Pal().textSoft, FormatText(L("  -  %s uploaded by them").c_str(), Num(p.Int("uploads")).c_str()));
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("Replays they uploaded themselves: they were the one who recorded the match").c_str());
		}
		ImGui::EndGroup();
		const ImVec2 headerEnd = ImGui::GetItemRectMax();
		ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - actionsW);
		ImGui::BeginGroup();
		if (PrimaryButton(L("See their replays"), ImVec2(actionsW, 0)))
		{
			ReplayQuery q;
			q.steam = g.profile;
			q.name = name;
			q.character = g.profileCharacter;
			ShowReplays(q);
		}
		if (links.makeBot && ImGui::Button(L("Make a bot of this player").c_str(), ImVec2(actionsW, 0)))
			links.makeBot(g.profile, g.profileCharacter);
		const float third = (actionsW - ImGui::GetStyle().ItemSpacing.x * 2) / 3;
		if (ImGui::Button(L("Steam page").c_str(), ImVec2(third, 0)) && g_interfaces.pSteamFriendsWrapper)
			g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("steamid", CSteamID(g.profile));
		ImGui::SameLine();
		if (ImGui::Button(L("Add friend").c_str(), ImVec2(third, 0)) && g_interfaces.pSteamFriendsWrapper)
			g_interfaces.pSteamFriendsWrapper->ActivateGameOverlayToUser("friendadd", CSteamID(g.profile));
		ImGui::SameLine();
		if (ImGui::Button(L("Copy ID").c_str(), ImVec2(third, 0)))
			ImGui::SetClipboardText(id.c_str());
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s %s", L("Copy their Steam ID:").c_str(), id.c_str());
		ImGui::EndGroup();
		// Right-click on the header: the same menu as in the player list.
		if (ImGui::IsMouseHoveringRect(headerTop, ImVec2(headerTop.x + ImGui::GetContentRegionAvail().x, headerEnd.y)) &&
			ImGui::IsWindowHovered() && ImGui::IsMouseClicked(1))
			ImGui::OpenPopup("##profilemenu");
		ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through

		if (ImGui::BeginPopup("##profilemenu"))
		{
			PlayerMenuItems(g.profile, g.profileCharacter, links, false);
			ImGui::EndPopup();
		}
		ImGui::Dummy(ImVec2(0, 6));

		if (full == 0)
			TextColoured(Pal().textFaint, L("The full player profile (play times, opponents, match history) is not available on this server yet."));
		DrawCharacterChips(chars);
		ImGui::Dummy(ImVec2(0, 4));

		// Matchups and rank over time for the chosen character.
		const float gap = ImGui::GetStyle().ItemSpacing.x;
		const float w = ImGui::GetContentRegionAvail().x, h = (std::max)(Em() * 12, ImGui::GetContentRegionAvail().y - 4);
		const std::string ch = std::to_string(g.profileCharacter);
		const ReplayStats::Result m = ReplayStats::Fetch("/api/v2/players/" + id + "/matchups?character=" + ch, 300);
		long long rankedGames = 0;
		if (m.json)
			if (const JsonValue* list = m.json->Get("matchups"))
				for (const JsonValue& v : list->items)
					rankedGames += v.Int("ranked_games");
		const bool ranked = g.rankedOnly && rankedGames > 0;
		if (BeginCard("pm", FormatText(L("%s against each character").c_str(), CharName(g.profileCharacter).c_str()),
			L("Click an opponent for those replays. 100+ games: enough for a bot of that matchup."), ImVec2((w - gap) * 0.5f, h)))
		{
			RankedSwitch("pm", rankedGames > 0 || !m.json);
			if (Ready(m))
			{
				struct Row { int opp; long long games, wins; double rate; };
				std::vector<Row> rows;
				long long top = 1;
				if (const JsonValue* list = m.json->Get("matchups"))
					for (const JsonValue& v : list->items)
					{
						const long long gm = ranked ? v.Int("ranked_games") : v.Int("games");
						const long long wn = ranked ? v.Int("ranked_wins") : v.Int("wins");
						if (gm <= 0)
							continue;
						rows.push_back({ (int)v.Int("opp_toon"), gm, wn, (double)wn / gm });
						top = (std::max)(top, gm);
					}
				std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
					int c = 0;
					if (g.pmSort == 0) c = CharName(a.opp) < CharName(b.opp) ? -1 : CharName(a.opp) > CharName(b.opp) ? 1 : 0;
					else if (g.pmSort == 1) c = a.games < b.games ? -1 : a.games > b.games ? 1 : 0;
					else c = a.rate < b.rate ? -1 : a.rate > b.rate ? 1 : 0;
					if (c == 0) return a.games > b.games;
					return g.pmDesc ? c > 0 : c < 0;
				});
				const float icon = Em() * 1.6f;
				const ImVec2 o = ImGui::GetCursorScreenPos();
				const float cw = ImGui::GetContentRegionAvail().x - Em();
				const float xGames = o.x + icon + Em() * 7.5f, rateW = Em() * 8.5f, xRate = o.x + cw - rateW;
				auto title = [&](const char* tid, float x, float tw, const std::string& t, int key) {
					if (ColumnTitle(tid, x, o.y, tw, t, g.pmSort == key, g.pmDesc, true))
					{
						if (g.pmSort == key) g.pmDesc = !g.pmDesc;
						else { g.pmSort = key; g.pmDesc = key != 0; }
					}
				};
				title("##p0", o.x, xGames - o.x, L("OPPONENT"), 0);
				title("##p1", xGames, xRate - xGames, L("GAMES"), 1);
				title("##p2", xRate, rateW, L("WIN RATE"), 2);
				ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + Em() * 1.2f));
				ImGui::Dummy(ImVec2(cw, 0));
				ImGui::BeginChild("rows");
				ImDrawList* draw = ImGui::GetWindowDrawList();
				if (rows.empty())
					Centred(L("No games on this character."), Pal().textFaint);
				const float rowH = icon + 6;
				for (const Row& row : rows)
				{
					ImGui::PushID(row.opp);
					const ImVec2 at = ImGui::GetCursorScreenPos();
					const bool clicked = ImGui::InvisibleButton("r", ImVec2(cw, rowH));
					const bool hovered = ImGui::IsItemHovered();
					if (hovered)
						draw->AddRectFilled(ImVec2(at.x - 4, at.y), ImVec2(at.x + cw, at.y + rowH), Col(Pal().rowHover), 6.0f);
					const float mid = at.y + rowH * 0.5f, ty = mid - Em() * 0.5f;
					CharacterIcon::Draw(draw, row.opp, ImVec2(at.x, mid - icon * 0.5f), ImVec2(at.x + icon, mid + icon * 0.5f));
					draw->AddText(ImVec2(at.x + icon + 8, ty), Col(Pal().text), CharName(row.opp).c_str());
					// games: a bar of how many (full colour from 100: enough for a matchup bot) and the number
					const float gx = xGames - o.x + at.x;
					const float barW = (std::max)(30.0f, xRate - xGames - Em() * 4.5f);
					const ImVec4 bc = row.games >= 100 ? Pal().accent : ImVec4(Pal().accent.x, Pal().accent.y, Pal().accent.z, 0.45f);
					draw->AddRectFilled(ImVec2(gx, mid - 4), ImVec2(gx + barW, mid + 4), Col(Pal().barTrack), 4.0f);
					draw->AddRectFilled(ImVec2(gx, mid - 4), ImVec2(gx + (std::max)(8.0f, barW * (float)row.games / top), mid + 4), Col(bc), 4.0f);
					draw->AddText(ImVec2(gx + barW + 10, ty), Col(Pal().textSoft), Num(row.games).c_str());
					const float rx = xRate - o.x + at.x;
					RateBarAt(draw, rx, mid, rateW - Em() * 3.2f, row.rate);
					draw->AddText(ImVec2(rx + rateW - Em() * 3.2f + 8, ty), Col(DbTheme::RateColour(row.rate)), Percent(row.rate).c_str());
					if (hovered)
					{
						Hand();
						ImGui::SetTooltip("%s\n%s\n\n%s", FormatText(L("%s wins %s against %s").c_str(), CharName(g.profileCharacter).c_str(),
								Percent(row.rate).c_str(), CharName(row.opp).c_str()).c_str(),
							FormatText(L("%s wins out of %s games").c_str(), Num(row.wins).c_str(), Num(row.games).c_str()).c_str(),
							L("Click: these replays").c_str());
					}
					if (clicked)
					{
						ReplayQuery q;
						q.steam = g.profile;
						q.name = name;
						q.character = g.profileCharacter;
						q.opponent = row.opp;
						ShowReplays(q);
					}
					ImGui::PopID();
				}
				ImGui::EndChild();
			}
		}
		EndCard();
		ImGui::SameLine();
		if (g.yearProfile != g.profile || g.yearCharacter != g.profileCharacter)
		{
			g.yearProfile = g.profile;
			g.yearCharacter = g.profileCharacter;
			g.profileYear = 0;
		}
		if (BeginCard("rank", FormatText(L("Rank over time on %s").c_str(), CharName(g.profileCharacter).c_str()),
			L("Their rank across their replays, oldest to newest"), ImVec2((w - gap) * 0.5f, h)))
		{
			// Every year: the whole history (its list of years), then the chosen year's own.
			const std::string base = "/api/v2/players/" + id + "/history?points=120&character=" + ch;
			const ReplayStats::Result all = ReplayStats::Fetch(base, 300);
			if (all.json)
				if (const JsonValue* years = all.json->Get("years"))
					if (!years->items.empty())
					{
						// The year picker, top right: each year with the highest rank of that year.
						auto label = [&](const JsonValue* y) {
							if (!y)
								return L("Every year");
							const JsonValue* b = y->Get("best_rank");
							return std::to_string(y->Int("year")) + "  -  " + (b && !b->IsNull() ? RankText(b->AsInt()) : L("no rank"));
						};
						const JsonValue* chosen = nullptr;
						for (const JsonValue& y : years->items)
							if (y.Int("year") == g.profileYear) chosen = &y;
						if (!chosen) g.profileYear = 0;
						const ImVec2 keep = ImGui::GetCursorPos();
						const float comboW = Em() * 11;
						ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - comboW - 20, 16));
						ImGui::SetNextItemWidth(comboW);
						ImGui::SetNextWindowBgAlpha(1.0f);
						if (ImGui::BeginCombo("##year", label(chosen).c_str()))
						{
							if (ImGui::Selectable(L("Every year").c_str(), g.profileYear == 0))
								g.profileYear = 0;
							for (int i = (int)years->items.size() - 1; i >= 0; --i)
							{
								const JsonValue& y = years->items[i];
								const JsonValue* b = y.Get("best_rank");
								ImGui::PushStyleColor(ImGuiCol_Text, b && !b->IsNull() ? RankColour(b->AsInt()) : Pal().textFaint);
								if (ImGui::Selectable(label(&y).c_str(), g.profileYear == y.Int("year")))
									g.profileYear = (int)y.Int("year");
								ImGui::PopStyleColor();
								if (ImGui::IsItemHovered())
								{
									const long long gm = y.Int("games"), wn = y.Int("wins");
									const JsonValue* last = y.Get("last_rank");
									ImGui::SetTooltip("%s: %s %s, %s %s\n%s %s", std::to_string(y.Int("year")).c_str(), Num(gm).c_str(), L("games").c_str(),
										Percent(gm ? (double)wn / gm : 0).c_str(), L("wins").c_str(), L("Ended the year at").c_str(),
										RankText(last && !last->IsNull() ? last->AsInt() : 0).c_str());
								}
							}
							ImGui::EndCombo();
						}
						if (ImGui::IsItemHovered())
							ImGui::SetTooltip("%s", L("One year at a time, with the highest rank of each year").c_str());
						ImGui::SetCursorPos(keep);
					}
			const ReplayStats::Result hist = g.profileYear ? ReplayStats::Fetch(base + "&year=" + std::to_string(g.profileYear), 300) : all;
			if (Ready(hist))
			{
				const ImVec2 avail = ImGui::GetContentRegionAvail();
				DrawRankChart(*hist.json, avail.x, avail.y);
			}
		}
		EndCard();
	}

	int g_available = -1;
}

const char* RankName(int rank)
{
	static std::string names[41];
	if (rank < 1 || rank > 40)
		return "";
	if (names[rank].empty())
		names[rank] = FormatVisibleRankLabel((uint32_t)rank, false);
	return names[rank].c_str();
}

bool RankPicker(const char* id, int& rank, const char* anyText, float width)
{
	static std::map<ImGuiID, std::string> s_text;   // what is typed, per box
	bool changed = false;
	ImGui::PushID(id);
	const ImGuiID key = ImGui::GetID("##text");
	std::string& typed = s_text[key];
	char buf[32];
	strncpy_s(buf, typed.c_str(), _TRUNCATE);
	if (!ImGui::IsPopupOpen("##ranks") && ImGui::GetActiveID() != key)
		strncpy_s(buf, rank > 0 ? RankName(rank) : "", _TRUNCATE);
	ImGui::SetNextItemWidth(width);
	if (rank > 0)
		ImGui::PushStyleColor(ImGuiCol_Text, GetVisibleRankColor((uint32_t)rank, false));
	const bool entered = ImGui::InputTextWithHint("##text", anyText, buf, sizeof(buf), ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
	if (rank > 0)
		ImGui::PopStyleColor();
	typed = buf;
	const bool edited = ImGui::IsItemEdited();
	const bool active = ImGui::IsItemActive();
	const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
	if (ImGui::IsItemActivated())
		ImGui::OpenPopup("##ranks");
	if (ImGui::IsItemHovered() && !active && !ImGui::IsPopupOpen("##ranks"))
		ImGui::SetTooltip("%s", L("Type a rank (\"20\", \"lead\") or pick one").c_str());

	// Ranks matching what was typed, highest first; an exact match first of all.
	const std::string t = Lower(typed);
	std::vector<int> matches;
	for (int r = 40; r >= 1; --r)
	{
		const std::string n = Lower(RankName(r));
		if (t.empty() || n.find(t) != std::string::npos)
			matches.push_back(r);
	}
	std::stable_sort(matches.begin(), matches.end(), [&](int a, int b) {
		const std::string na = Lower(RankName(a)), nb = Lower(RankName(b));
		const bool ea = na == t || na == "lv" + t, eb = nb == t || nb == "lv" + t;
		if (ea != eb) return ea;
		const bool pa = na.compare(0, t.size(), t) == 0, pb = nb.compare(0, t.size(), t) == 0;
		return pa > pb;
	});
	auto choose = [&](int r) {
		changed = r != rank;
		rank = r;
		typed = r > 0 ? RankName(r) : "";
	};
	if (entered)
		choose(t.empty() || matches.empty() ? 0 : matches[0]);
	// What is typed counts as soon as it names a rank (the one Enter would take, first in the
	// list), so leaving the box any way keeps it: 9.0 kept it only on Enter or a pick, and
	// typing "ruler" then pressing Apply searched for any rank. Text naming no rank changes
	// nothing (the box shows the rank again when left).
	else if (edited)
	{
		const int r = t.empty() ? 0 : matches.empty() ? rank : matches[0];
		changed |= r != rank;
		rank = r;
	}

	ImGui::SetNextWindowPos(ImVec2(min.x, max.y + 2));
	ImGui::SetNextWindowSizeConstraints(ImVec2((std::max)(max.x - min.x, ImGui::GetFontSize() * 8), 0), ImVec2(FLT_MAX, ImGui::GetFontSize() * 18));
	ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through

	if (ImGui::BeginPopup("##ranks", ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings))
	{
		// On top of the window the box is in. The list does not take focus (typing goes on in
		// the box), so ImGui does not raise it when it opens again: a new window starts on top,
		// a reused one keeps its old place, under a parent drawn later (More filters, opened
		// again). It was open, invisible and swallowing clicks from the second time on.
		if (ImGui::IsWindowAppearing())
			ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
		if (t.empty() && ImGui::Selectable(anyText, rank == 0))
		{
			choose(0);
			ImGui::CloseCurrentPopup();
		}
		for (int r : matches)
		{
			ImGui::PushStyleColor(ImGuiCol_Text, GetVisibleRankColor((uint32_t)r, false));
			const bool picked = ImGui::Selectable(RankName(r), rank == r);
			ImGui::PopStyleColor();
			if (picked)
			{
				choose(r);
				ImGui::CloseCurrentPopup();
			}
		}
		if (matches.empty())
			ImGui::TextDisabled("%s", L("No such rank").c_str());
		if (entered || (!active && !ImGui::IsWindowFocused() && !ImGui::IsWindowHovered()))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
	// An emptied box is "any".
	if (!active && !ImGui::IsPopupOpen("##ranks"))
	{
		if (typed.empty() && rank != 0)
			choose(0);
		typed = rank > 0 ? RankName(rank) : "";
	}
	ImGui::PopID();
	return changed;
}

void PlayerMenuItems(uint64_t steamId, int character, const Links&, bool withProfile)
{
	// The mod's one Steam user menu (Overlay/Widget/SteamUserMenu), the same everywhere.
	SteamUserMenu::Items(steamId, KnownName(steamId), character,
		SteamUserMenu::Flags_CharacterReplays | (withProfile ? SteamUserMenu::Flags_None : SteamUserMenu::Flags_NoProfile));
}

std::string MusicName(int bgm)
{
	return bgm >= 0 ? MusicNameOf(bgm) : std::string();
}

bool StagePicture(ImDrawList* draw, int stage, ImVec2 a, ImVec2 z, float alpha, float rounding)
{
	return stage >= 0 && StagePictureOf(draw, stage, a, z, alpha, rounding);
}

MatchFacts RoundsFacts(const std::string& rounds, int matchFrames, int first, const std::string& p1, const std::string& p2)
{
	MatchFacts f;
	int won[3] = {};
	std::string lines;
	int n = 0;
	auto clock = [](int frames) {
		const int secs = (int)std::lround(frames / 60.0);
		char buf[16];
		sprintf_s(buf, "%d:%02d", secs / 60, secs % 60);
		return std::string(buf);
	};
	size_t at = 0;
	while (at < rounds.size())
	{
		size_t end = rounds.find(',', at);
		if (end == std::string::npos)
			end = rounds.size();
		const std::string part = rounds.substr(at, end - at);
		at = end + 1;
		const size_t colon = part.find(':');
		if (colon == std::string::npos)
			continue;
		const int w = atoi(part.c_str()), frames = atoi(part.c_str() + colon + 1);
		++n;
		if (w == 1 || w == 2)
			++won[w];
		const std::string who = w == 1 ? (p1.empty() ? L("Offline player") : p1) : w == 2 ? (p2.empty() ? L("Offline player") : p2) : std::string();
		lines += "\n" + (w == 1 || w == 2 ? FormatText(L("Round %d: %s won (%s)").c_str(), n, who.c_str(), clock(frames).c_str())
			: FormatText(L("Round %d: draw (%s)").c_str(), n, clock(frames).c_str()));
	}
	if (!n)
		return f;
	f.score = std::to_string(first == 1 ? won[2] : won[1]) + "-" + std::to_string(first == 1 ? won[1] : won[2]);
	if (matchFrames > 0)
		f.length = clock(matchFrames);
	f.tip = FormatText(L("Rounds %s, %s of fighting").c_str(), f.score.c_str(), f.length.empty() ? "-" : f.length.c_str()) + lines;
	return f;
}

std::string FullPlayerName(const std::string& recorded, uint64_t steamId)
{
	// A replay stores at most 18 characters of a name and marks the cut with "...". Steam is
	// asked for the player's name instead (once per player; until it answers the short one shows).
	if (recorded.size() < 3 || recorded.compare(recorded.size() - 3, 3, "...") != 0 || !steamId || !g_interfaces.pSteamFriendsWrapper)
		return recorded;
	static std::map<uint64_t, std::string> names;
	static std::set<uint64_t> asked;
	auto it = names.find(steamId);
	if (it != names.end())
		return it->second;
	if (asked.insert(steamId).second)
		g_interfaces.pSteamFriendsWrapper->RequestUserInformation(CSteamID(steamId), true);
	const char* persona = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(steamId));
	const std::string prefix = recorded.substr(0, recorded.size() - 3);
	// Only when it is the same name, longer (they may have renamed since).
	if (persona && persona[0] && strncmp(persona, prefix.c_str(), prefix.size()) == 0)
	{
		names[steamId] = persona;
		return persona;
	}
	return recorded;
}

void OpenProfile(uint64_t steamId, int character)
{
	g.profileFrom = g.page == Page_Profile ? g.profileFrom : g.page;
	g.profile = steamId;
	g.profileCharacter = character;
	g.profileRequested = true;
}

int ServerCapability(const char* key)
{
	if (ProfileAvailable() == 0)
		return 0;
	const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/capabilities", 3600);
	if (r.json)
		return (int)r.json->Int(key);
	return r.state == ReplayStats::Failed ? 0 : -1;
}

int Available()
{
	// A server without statistics (today's) is asked once per 10 minutes, not every frame.
	static ULONGLONG s_noSince = 0;
	if (g_available == 0 && GetTickCount64() - s_noSince < 10 * 60 * 1000)
		return 0;
	if (ReplayDb::V2State() == 0)
	{
		g_available = 0;
		s_noSince = GetTickCount64();
		return 0;
	}
	const ReplayStats::Result r = ReplayStats::Fetch("/api/v2/stats/overview", 600);
	if (r.json)
		g_available = 1;
	else if (r.state == ReplayStats::Failed)
	{
		g_available = 0;
		s_noSince = GetTickCount64();
	}
	return g_available;
}

void DrawPlayerPicker(const PickPlayer& pick)
{
	// The Players page itself, with its own filters (the database window's Players tab keeps its own).
	std::swap(g, g_pickState);
	g_pick = &pick;
	Page next = Page_Players;
	DrawPlayers(next);
	g_pick = nullptr;
	std::swap(g, g_pickState);
}

Page Draw(Page page, const Links& links)
{
	if (g.profileRequested)
	{
		g.profileRequested = false;
		page = Page_Profile;
	}
	g.page = page;
	g_links = &links;
	Page next = page;
	ImGui::BeginChild("stats", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
	switch (page)
	{
	case Page_Overview: DrawOverview(next); break;
	case Page_Players: DrawPlayers(next); break;
	case Page_Profile: DrawProfile(next, links); break;
	}
	ImGui::EndChild();
	g_links = nullptr;
	if (g.profileRequested)   // a menu asked for a profile while drawing
	{
		g.profileRequested = false;
		next = Page_Profile;
	}
	return next;
}
}
