#include "ReplayAiScorecard.h"
#include "DbTheme.h"
#include "Overlay/Widget/LabUi.h"

#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/Seasonal.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ReplayAiScorecard
{
namespace
{
	std::vector<std::string> SplitTabs(const std::string& line)
	{
		std::vector<std::string> out;
		size_t start = 0;
		for (;;)
		{
			const size_t tab = line.find('\t', start);
			out.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
			if (tab == std::string::npos)
				break;
			start = tab + 1;
		}
		return out;
	}

	bool ReadLines(const std::wstring& path, std::vector<std::string>& lines)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return false;
		std::string all;
		char buf[8192];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && all.size() < (4u << 20))
			all.append(buf, n);
		fclose(f);
		size_t start = 0;
		while (start < all.size())
		{
			size_t end = all.find('\n', start);
			if (end == std::string::npos)
				end = all.size();
			std::string line = all.substr(start, end - start);
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			lines.push_back(line);
			start = end + 1;
		}
		return !lines.empty() && lines[0].rfind("scorecard\t", 0) == 0;
	}

	// The mod's palette (DbTheme, LabUi's colours).
	ImVec4 Muted() { return DbTheme::P().textFaint; }
	ImVec4 Accent() { return DbTheme::P().accent; }

	std::string Commas(long long v)
	{
		std::string s = std::to_string(v < 0 ? -v : v);
		for (int i = (int)s.size() - 3; i > 0; i -= 3)
			s.insert((size_t)i, ",");
		return v < 0 ? "-" + s : s;
	}

	std::string Number(double v)
	{
		char buf[32];
		if (std::fabs(v) >= 100)
			return Commas((long long)std::llround(v));
		_snprintf_s(buf, _TRUNCATE, "%.1f", v);
		return buf;
	}

	std::string Percent(double v)
	{
		char buf[32];
		_snprintf_s(buf, _TRUNCATE, "%.1f%%", v * 100.0);
		return buf;
	}

	std::string FormatValue(const Metric& m, bool player)
	{
		const bool has = player ? m.hasPlayer : m.hasBot;
		const double v = player ? m.player : m.bot;
		if (!has)
			return m.kind == "match" && player ? "-" : "";
		return m.kind == "rate" || m.kind == "match" ? Percent(v) : Number(v);
	}

	std::string FormatRowValue(const Metric& m, const std::string& v)
	{
		if (v.empty())
			return "";
		return m.rowFormat == "pct" ? Percent(atof(v.c_str())) : Number(atof(v.c_str()));
	}

	// "2026-11-16" -> "16 Nov 2026"
	std::string LongDate(const std::string& iso)
	{
		static const char* const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
		int y = 0, mo = 0, d = 0;
		if (sscanf_s(iso.c_str(), "%d-%d-%d", &y, &mo, &d) != 3 || mo < 1 || mo > 12)
			return iso;
		char buf[32];
		sprintf_s(buf, "%d %s %d", d, months[mo - 1], y);
		return buf;
	}

	// A bar filled to the score, its number on it.
	void ScoreBar(double score, float width)
	{
		const float h = ImGui::GetFontSize() + 4;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		ImDrawList* draw = ImGui::GetWindowDrawList();
		if (score < 0)
		{
			ImGui::TextColored(Muted(), "%s", L("not scored").c_str());
			return;
		}
		const float r = 4.0f * LabUi::Em();
		draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), LabUi::Field(), r);
		const float fill = (float)(std::min)(100.0, (std::max)(0.0, score)) / 100.0f;
		if (fill > 0)
			draw->AddRectFilled(p, ImVec2(p.x + width * fill, p.y + h), ImGui::GetColorU32(ScoreColour(score)), r);
		char text[16];
		_snprintf_s(text, _TRUNCATE, "%.0f", score);
		const ImVec2 ts = ImGui::CalcTextSize(text);
		draw->AddText(ImVec2(p.x + (width - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f), IM_COL32(255, 255, 255, 255), text);
		ImGui::Dummy(ImVec2(width, h));
	}

	// The overall score as a ring.
	void Ring(double score, float radius)
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const ImVec2 c(p.x + radius, p.y + radius);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float thick = radius * 0.18f;
		draw->AddCircle(c, radius - thick * 0.5f, ImGui::GetColorU32(ImGuiCol_FrameBg), 64, thick);
		if (score >= 0)
		{
			const float a0 = -3.14159265f * 0.5f;
			const float a1 = a0 + 2 * 3.14159265f * (float)(std::min)(100.0, score) / 100.0f;
			draw->PathArcTo(c, radius - thick * 0.5f, a0, a1, 64);
			draw->PathStroke(ImGui::GetColorU32(ScoreColour(score)), 0, thick);
		}
		char text[16];
		_snprintf_s(text, _TRUNCATE, score >= 0 ? "%.0f%%" : "-", score);
		LabUi::PushFontPx(radius * 0.62f);
		const ImVec2 ts = ImGui::CalcTextSize(text);
		draw->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), text);
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(radius * 2, radius * 2));
	}

	std::string AsText(const Card& card, const std::string& playerName)
	{
		// The name comes from the replay server and the date from the card file: sized to fit.
		std::string out = FormatText("Scorecard: plays %.0f%% like %s (%s, %d moments of %d test replays)\n",
			card.overall, playerName.c_str(), card.date.c_str(), card.windows, card.replays);
		for (const Category& c : card.categories)
		{
			out += FormatText("\n%s: %.0f\n", c.title.c_str(), c.score);
			for (const Metric& m : card.metrics)
				if (m.category == c.id)
					out += FormatText("  %-40s player %-10s bot %-10s score %s\n", m.title.c_str(), FormatValue(m, true).c_str(),
						FormatValue(m, false).c_str(), m.score >= 0 ? std::to_string((int)std::lround(m.score)).c_str() : "-");
		}
		return out;
	}

	std::string MetricText(const Metric& m)
	{
		std::string out = m.title + ": player " + FormatValue(m, true) + ", bot " + FormatValue(m, false);
		if (m.score >= 0)
			out += ", score " + std::to_string((int)std::lround(m.score));
		for (const Row& r : m.rows)
			out += "\n  " + r.label + ": player " + FormatRowValue(m, r.player) + ", bot " + FormatRowValue(m, r.bot);
		return out;
	}
}

bool Load(const std::wstring& botFolder, Card& out)
{
	out = Card();
	std::vector<std::string> lines;
	if (!ReadLines(botFolder + L"\\scorecard.txt", lines))
		return false;
	for (const std::string& line : lines)
	{
		const std::vector<std::string> f = SplitTabs(line);
		if (f[0] == "overall" && f.size() >= 2)
			out.overall = atof(f[1].c_str());
		else if (f[0] == "meta" && f.size() >= 3)
		{
			if (f[1] == "date") out.date = f[2];
			else if (f[1] == "windows") out.windows = atoi(f[2].c_str());
			else if (f[1] == "replays") out.replays = atoi(f[2].c_str());
		}
		else if (f[0] == "category" && f.size() >= 5)
			out.categories.push_back({ f[1], f[2], f[4], atof(f[3].c_str()) });
		else if (f[0] == "metric" && f.size() >= 11)
		{
			Metric m;
			m.category = f[1]; m.id = f[2]; m.title = f[3]; m.kind = f[4]; m.rowFormat = f[5];
			m.hasPlayer = !f[6].empty(); m.player = atof(f[6].c_str());
			m.hasBot = !f[7].empty(); m.bot = atof(f[7].c_str());
			m.score = atof(f[8].c_str()); m.n = atoi(f[9].c_str()); m.help = f[10];
			out.metrics.push_back(m);
		}
		else if (f[0] == "row" && f.size() >= 6)
		{
			for (Metric& m : out.metrics)
				if (m.id == f[1])
				{
					m.rows.push_back({ f[2], f[3], f[4], atoi(f[5].c_str()) });
					break;
				}
		}
	}
	out.loaded = out.overall >= 0;
	return out.loaded;
}

double ReadOverall(const std::wstring& botFolder)
{
	std::vector<std::string> lines;
	if (!ReadLines(botFolder + L"\\scorecard.txt", lines))
		return -1;
	for (const std::string& line : lines)
		if (line.rfind("overall\t", 0) == 0)
			return atof(line.c_str() + 8);
	return -1;
}

ImVec4 ScoreColour(double score)
{
	if (score > 100.5) return ImVec4(0.30f, 0.60f, 0.95f, 1.0f);   // a mistake the bot makes less often than the player (above 100)
	if (score >= 90) return ImVec4(0.30f, 0.75f, 0.40f, 1.0f);
	if (score >= 80) return ImVec4(0.52f, 0.72f, 0.28f, 1.0f);
	if (score >= 65) return ImVec4(0.85f, 0.62f, 0.20f, 1.0f);
	return ImVec4(0.85f, 0.35f, 0.32f, 1.0f);
}

bool Badge(const char* id, double score, float height)
{
	char text[32];
	if (score >= 0)
		_snprintf_s(text, _TRUNCATE, "%.0f%%", score);
	else
		strcpy_s(text, L("Not tested").c_str());
	const ImVec2 ts = ImGui::CalcTextSize(text);
	const ImVec2 size(ts.x + height, height);
	const ImVec2 p = ImGui::GetCursorScreenPos();
	const bool clicked = ImGui::InvisibleButton(id, size);
	const bool hovered = ImGui::IsItemHovered();
	ImVec4 colour = score >= 0 ? ScoreColour(score) : DbTheme::P().field;
	if (hovered)
		colour = ImVec4((std::min)(1.0f, colour.x * 1.15f), (std::min)(1.0f, colour.y * 1.15f), (std::min)(1.0f, colour.z * 1.15f), 1.0f);
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), ImGui::GetColorU32(colour), height * 0.5f);
	draw->AddText(ImVec2(p.x + (size.x - ts.x) * 0.5f, p.y + (size.y - ts.y) * 0.5f),
		score >= 0 ? IM_COL32(255, 255, 255, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled), text);
	return clicked;
}

void Draw(const Card& card, const std::string& playerName, View& view, float bottomReserve)
{
	// ---- Overall
	const float radius = 52;
	Ring(card.overall, radius);
	ImGui::SameLine(0, 18);
	ImGui::BeginGroup();
	ImGui::Dummy(ImVec2(0, radius * 0.25f));
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.6f);
	// The player name comes from the replay server and the date from the card file: sized to fit.
	ImGui::TextUnformatted(FormatText(L("Plays %.0f%% like %s").c_str(), card.overall, playerName.c_str()).c_str());
	ImGui::PopFont();
	// wrapped at the dialog's edge: in Spanish, or at the larger menu sizes, these lines ran past it
	ImGui::PushTextWrapPos(0.0f);
	ImGui::TextColored(Muted(), "%s", FormatText(L("Tested on %s moments of %d replays it never learned from, %s.").c_str(),
		Commas(card.windows).c_str(), card.replays, LongDate(card.date).c_str()).c_str());
	ImGui::TextColored(Muted(), "%s", L("Each score compares the bot with what the player really did from the same moments: 100 = the same.").c_str());
	ImGui::TextColored(Muted(), "%s", L("Mistakes the bot makes less often than the player score above 100 (in blue).").c_str());
	ImGui::PopTextWrapPos();
	ImGui::SameLine();
	ImGui::TextDisabled("(?)");
	if (ImGui::IsItemHovered())
	{
		ImGui::BeginTooltip();
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34);
		ImGui::TextUnformatted(L("The bot takes the player's seat in replays it was not built from, at moments of every kind (neutral, combos, pressure, blocking, wake-up...), and plays a few seconds. Each metric compares what it did with what the player did from the very same moments.\n\nHow often or how much: 100 minus the difference relative to the larger of the two. Mistakes (drops, missed hits, getting hit on wake-up...) score 100 when the bot makes them less often than the player. Which moves: 100 minus the share of moves that would have to change. Telling apart: a classifier tries to tell the bot's clips from the player's; 100 = it cannot.\n\nA category scores the average of its metrics; the overall score is the average of the categories. Results vary by a few points between tests.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
	ImGui::EndGroup();
	ImGui::Dummy(ImVec2(0, 6));

	// ---- Categories as tiles, three to a row; click one to show only its metrics
	const int perRow = 3;
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const float tileW = (ImGui::GetContentRegionAvail().x - spacing * (perRow - 1)) / perRow;
	const float tileH = ImGui::GetFontSize() * 3.6f;
	for (int i = 0; i < (int)card.categories.size(); ++i)
	{
		const Category& c = card.categories[i];
		if (i % perRow)
			ImGui::SameLine(0, spacing);
		ImGui::PushID(i);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		if (ImGui::InvisibleButton("##tile", ImVec2(tileW, tileH)))
			view.category = view.category == i ? -1 : i;
		const bool hovered = ImGui::IsItemHovered();
		if (hovered && !c.help.empty())
			ImGui::SetTooltip("%s", (c.help + "\n" + L("Click to show only this category.")).c_str());
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool selected = view.category == i;
		const float rounding = 7.0f * LabUi::Em();
		draw->AddRectFilled(p, ImVec2(p.x + tileW, p.y + tileH), selected ? LabUi::Accent(0.22f) : hovered ? LabUi::RowHover() : LabUi::Row(), rounding);
		if (selected)
			draw->AddRect(p, ImVec2(p.x + tileW, p.y + tileH), ImGui::GetColorU32(Accent()), rounding, 0, 1.5f * LabUi::Em());
		const float pad = 10;
		draw->AddText(ImVec2(p.x + pad, p.y + pad * 0.7f), ImGui::GetColorU32(ImGuiCol_Text), L(c.title).c_str());
		char score[16];
		_snprintf_s(score, _TRUNCATE, c.score >= 0 ? "%.0f" : "-", c.score);
		const float big = ImGui::GetFontSize() * 1.5f;
		ImFont* font = ImGui::GetFont();
		const ImVec2 ss = font->CalcTextSizeA(big, FLT_MAX, 0, score);
		draw->AddText(font, big, ImVec2(p.x + tileW - pad - ss.x, p.y + pad * 0.4f), ImGui::GetColorU32(c.score >= 0 ? ScoreColour(c.score) : Muted()), score);
		const float barY = p.y + tileH - pad - 6;
		draw->AddRectFilled(ImVec2(p.x + pad, barY), ImVec2(p.x + tileW - pad, barY + 6), LabUi::Field(), 3.0f);
		if (c.score > 0)
			draw->AddRectFilled(ImVec2(p.x + pad, barY), ImVec2(p.x + pad + (tileW - 2 * pad) * (float)(std::min)(100.0, c.score) / 100.0f, barY + 6),
				ImGui::GetColorU32(ScoreColour(c.score)), 3.0f);
		ImGui::PopID();
	}
	ImGui::Dummy(ImVec2(0, 4));
	if (view.category >= 0 && view.category < (int)card.categories.size())
	{
		ImGui::TextColored(Muted(), (L("Showing %s only.") + " ").c_str(), L(card.categories[view.category].title).c_str());
		ImGui::SameLine();
		if (LabUi::Button(L("Show all").c_str()))
			view.category = -1;
	}
	else
		ImGui::TextColored(Muted(), "%s", L("Click a metric for its breakdown, right-click it to copy it.").c_str());

	// ---- Metrics
	const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
	const float tableH = (std::max)(120.0f, ImGui::GetContentRegionAvail().y - bottomReserve);
	ImGui::PushStyleColor(ImGuiCol_TableRowBg, ImVec4(0, 0, 0, 0));
	ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImGui::ColorConvertU32ToFloat4(LabUi::Row(0.55f)));
	ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, DbTheme::P().panel);
	ImGui::PushStyleColor(ImGuiCol_TableBorderLight, DbTheme::P().line);
	struct PopTable { ~PopTable() { ImGui::PopStyleColor(4); } } popTable;
	if (!ImGui::BeginTable("##scorecard", 5, flags, ImVec2(0, tableH)))
		return;
	const float em = ImGui::GetFontSize();
	ImGui::TableSetupScrollFreeze(0, 1);
	ImGui::TableSetupColumn(L("Metric").c_str(), ImGuiTableColumnFlags_WidthStretch);
	ImGui::TableSetupColumn(L("Player").c_str(), ImGuiTableColumnFlags_WidthFixed, em * 5.5f);
	ImGui::TableSetupColumn(L("Bot").c_str(), ImGuiTableColumnFlags_WidthFixed, em * 5.5f);
	ImGui::TableSetupColumn(L("Score").c_str(), ImGuiTableColumnFlags_WidthFixed, em * 8.0f);
	ImGui::TableSetupColumn(L("Tested").c_str(), ImGuiTableColumnFlags_WidthFixed, em * 4.0f);
	ImGui::TableHeadersRow();
	auto rightAligned = [](const std::string& text, const ImVec4* colour = nullptr) {
		const float w = ImGui::CalcTextSize(text.c_str()).x;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, ImGui::GetContentRegionAvail().x - w));
		if (colour)
			ImGui::TextColored(*colour, "%s", text.c_str());
		else
			ImGui::TextUnformatted(text.c_str());
	};
	for (int ci = 0; ci < (int)card.categories.size(); ++ci)
	{
		if (view.category >= 0 && view.category != ci)
			continue;
		const Category& c = card.categories[ci];
		if (view.category < 0)
		{
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0);
			ImGui::Dummy(ImVec2(0, 2));
			ImGui::TextColored(Accent(), "%s", L(c.title).c_str());
		}
		for (int mi = 0; mi < (int)card.metrics.size(); ++mi)
		{
			const Metric& m = card.metrics[mi];
			if (m.category != c.id)
				continue;
			ImGui::PushID(mi);
			ImGui::TableNextRow();
			ImGui::TableSetColumnIndex(0);
			const bool hasRows = !m.rows.empty();
			const auto it = std::find(view.open.begin(), view.open.end(), m.id);
			const bool isOpen = it != view.open.end();
			ImGuiTreeNodeFlags tf = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen;
			if (!hasRows)
				tf |= ImGuiTreeNodeFlags_Leaf;
			ImGui::SetNextItemOpen(isOpen);
			ImGui::TreeNodeEx("##metric", tf, "%s", m.title.c_str());
			if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && hasRows)
			{
				if (isOpen)
					view.open.erase(it);
				else
					view.open.push_back(m.id);
			}
			if (ImGui::IsItemHovered() && !m.help.empty())
			{
				ImGui::BeginTooltip();
				ImGui::PushTextWrapPos(em * 30);
				ImGui::TextUnformatted(m.help.c_str());
				if (hasRows)
					ImGui::TextColored(Muted(), "%s", (isOpen ? L("Click to hide the breakdown.") : L("Click for the breakdown.")).c_str());
				ImGui::PopTextWrapPos();
				ImGui::EndTooltip();
			}
			if (ImGui::BeginPopupContextItem("##metricmenu"))
			{
				if (hasRows && ImGui::MenuItem(isOpen ? L("Hide the breakdown").c_str() : L("Show the breakdown").c_str()))
				{
					if (isOpen)
						view.open.erase(std::find(view.open.begin(), view.open.end(), m.id));
					else
						view.open.push_back(m.id);
				}
				if (ImGui::MenuItem(L("Copy this metric").c_str()))
					ImGui::SetClipboardText(MetricText(m).c_str());
				if (ImGui::MenuItem(L("Copy the whole scorecard").c_str()))
					ImGui::SetClipboardText(AsText(card, playerName).c_str());
				ImGui::EndPopup();
			}
			ImGui::TableSetColumnIndex(1);
			rightAligned(FormatValue(m, true));
			ImGui::TableSetColumnIndex(2);
			rightAligned(FormatValue(m, false));
			ImGui::TableSetColumnIndex(3);
			ScoreBar(m.score, ImGui::GetContentRegionAvail().x);
			ImGui::TableSetColumnIndex(4);
			{
				const ImVec4 muted = Muted();
				rightAligned(Commas(m.n), &muted);
			}
			if (isOpen)
			{
				for (const Row& r : m.rows)
				{
					ImGui::TableNextRow();
					ImGui::TableSetColumnIndex(0);
					ImGui::Indent(em * 1.6f);
					ImGui::TextColored(Muted(), "%s", r.label.c_str());
					ImGui::Unindent(em * 1.6f);
					ImGui::TableSetColumnIndex(1);
					rightAligned(FormatRowValue(m, r.player));
					ImGui::TableSetColumnIndex(2);
					rightAligned(FormatRowValue(m, r.bot));
					ImGui::TableSetColumnIndex(3);
					// How far apart the two are, when there are two.
					if (!r.player.empty() && !r.bot.empty())
					{
						const double d = atof(r.bot.c_str()) - atof(r.player.c_str());
						char diff[32];
						if (m.rowFormat == "pct")
							_snprintf_s(diff, _TRUNCATE, "%+.1f %s", d * 100.0, L("pts").c_str());
						else
							_snprintf_s(diff, _TRUNCATE, "%+.1f", d);
						const ImVec4 muted = Muted();
						rightAligned(diff, &muted);
					}
					else if (r.player.empty() && m.rowFormat == "num" && !r.bot.empty() && m.kind == "score")
						ScoreBar(atof(r.bot.c_str()), ImGui::GetContentRegionAvail().x);
					ImGui::TableSetColumnIndex(4);
					const ImVec4 muted = Muted();
					rightAligned(Commas(r.n), &muted);
				}
			}
			ImGui::PopID();
		}
	}
	ImGui::EndTable();
}
}
