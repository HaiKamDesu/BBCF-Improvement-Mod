#include "ComboDataWindow.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Core/info.h"
#include "Overlay/Widget/LabUi.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

// Combo data (restyled 2026-12-15 for labbing combos): the combo the chosen attacker is doing
// right now, read from the defender's character data - how long it has run and how close that
// is to the next hitstun decay step, the hitstun left, the proration, the heat it made, and the
// moves already used (same-move proration).
//
// For the Ghost Bots (not done, a note): the bots' recorder already keeps combo time and
// proration for both sides (BotRecorder: selfTime/oppTime, selfProration/oppProration). The
// rest of what this window reads - the starter rating, the decay step the combo is in, the
// hitstun left and the same-move proration stack - is not tracked for them yet and could help
// them judge how much of a combo is left (when to stop extending, when a route will drop).

namespace
{
	struct HeatControl {
		HeatControl(CharData* playerObj, CharData* opponentObj)
			: player(playerObj),
			opponent(opponentObj),
			previous_heat(playerObj->heatMeter),
			heat_gained(0) {}
		CharData* player = nullptr;
		CharData* opponent = nullptr;
		int previous_heat = 0;
		int heat_gained = 0;
		void set_char_objs(CharData* playerObj, CharData* opponentObj) {
			player = playerObj;
			opponent = opponentObj;
		}
		void calculate_heat_gain() {
			int currentHeat = player->heatMeter;
			int delta = currentHeat - previous_heat;
			if (delta > 0 && opponent->heatGeneratedForCombo > 0) {
				heat_gained += delta;
			}
			if (delta < 0 && opponent->heatGeneratedForCombo > 0) {
				previous_heat = currentHeat;
			}
			if (opponent->hitCount == 1) {
				// necessary when the combo starts with a move that spends and generates heat, like
				// jin's ex moves; heatGeneratedForCombo does not take into account heat cd
				float heat_cd_mult = 1;
				if (player->heatGainCooldown > 0) {
					heat_cd_mult = 0.25f;
				}
				heat_gained = (int)floor(opponent->heatGeneratedForCombo * heat_cd_mult);
			}
			if (*g_gameVals.pFrameCount == 1) {
				// resets all values when training mode is reset while the window is open
				currentHeat = 0;
				previous_heat = 0;
				heat_gained = 0;
			}
			previous_heat = currentHeat;
		}
	};

	// The combo time steps at which hitstun decays (frames of combo time -> hitstun lost).
	struct DecayStep { int from; int frames; };
	const DecayStep kDecay[] = { { 120, 2 }, { 300, 5 }, { 480, 10 }, { 660, 0 } };   // 660: the combo is over
	constexpr int kComboTimeShown = 720;

	int DecayFor(int comboTime)
	{
		if (comboTime > 660) return -1;   // hitstun gone
		if (comboTime > 480) return 10;
		if (comboTime > 300) return 5;
		if (comboTime > 120) return 2;
		return 0;
	}

	// A small stat: a faint label over a big value, the explanation on hover.
	void Stat(const char* id, const char* label, const std::string& value, ImU32 colour, float width, const char* tip)
	{
		const float em = LabUi::Em();
		ImGui::PushID(id);
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float h = ImGui::GetTextLineHeight() * 2.0f + 14.0f * em;
		ImGui::InvisibleButton("##stat", ImVec2(width, h));
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + width, p.y + h), ImGui::IsItemHovered() ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
		draw->AddText(ImVec2(p.x + 8.0f * em, p.y + 5.0f * em), LabUi::Faint(), label);
		draw->AddText(ImVec2(p.x + 8.0f * em, p.y + 7.0f * em + ImGui::GetTextLineHeight()), colour, value.c_str());
		if (ImGui::IsItemHovered() && tip && *tip) ImGui::SetTooltip("%s", tip);
		ImGui::PopID();
	}
}

void ComboDataWindow::BeforeDraw()
{
	// A fixed width (the bar and the grid fill it), the height of what it shows.
	const float w = 400.0f * LabUi::Em();
	ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0.0f), ImVec2(w, 4000.0f));
	ImGui::SetNextWindowBgAlpha(0.97f);
}

void ComboDataWindow::Draw() {
	LabUi::Scope look;
	DrawMainSection();
}

void ComboDataWindow::DrawMainSection() {
	if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr()) {
		ImGui::TextDisabled("%s", L("Shows the combo being done, in a match.").c_str());
		return;
	}
	const float em = LabUi::Em();
	CharData* c1 = g_interfaces.player1.GetData();
	CharData* c2 = g_interfaces.player2.GetData();

	static HeatControl heat_control_p1 = HeatControl(c1, c2);
	static HeatControl heat_control_p2 = HeatControl(c2, c1);
	static int attacker = 0;
	// Heat gain for both players, whichever is shown.
	heat_control_p1.set_char_objs(c1, c2);
	heat_control_p1.calculate_heat_gain();
	heat_control_p2.set_char_objs(c2, c1);
	heat_control_p2.calculate_heat_gain();

	// Whose combo: the attacker; everything else is read from the one being hit.
	ImGui::AlignTextToFramePadding();
	ImGui::TextDisabled("%s", L("Combo by").c_str());
	ImGui::SameLine(0.0f, 8.0f * em);
	const char* sides[] = { "P1", "P2" };
	LabUi::Segment("##combo_side", sides, 2, &attacker);
	CharData* atk = attacker == 0 ? c1 : c2;
	CharData* def = attacker == 0 ? c2 : c1;
	HeatControl& hc = attacker == 0 ? heat_control_p1 : heat_control_p2;
	const bool live = def->hitCount > 0 || def->comboTime > 0;
	ImGui::SameLine(0.0f, 12.0f * em);
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(live ? LabUi::Good() : LabUi::Faint()), "%s",
		live ? FormatText(L("%d hits").c_str(), def->hitCount).c_str() : L("no combo").c_str());

	// Combo time, against the decay steps: the bar fills as the combo goes on, and each mark is
	// where hitstun gets shorter (the last one ends the combo).
	{
		ImGui::Spacing();
		const int t = def->comboTime;
		const int decay = DecayFor(t);
		ImGui::TextUnformatted(L("Combo time").c_str());
		ImGui::SameLine();
		ImGui::TextDisabled("%s", FormatText("%d f  (%.2f s)", t, t / 60.0).c_str());
		const std::string step = decay < 0 ? L("hitstun gone") : decay == 0 ? L("no decay yet") : FormatText(L("hitstun -%d f").c_str(), decay);
		LabUi::SameLineRight(ImGui::CalcTextSize(step.c_str()).x);
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(decay < 0 ? LabUi::Bad() : decay == 0 ? LabUi::Good() : LabUi::Gold()), "%s", step.c_str());

		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x, h = 12.0f * em;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), LabUi::Field(), 4.0f * em);
		const float fill = (std::min)(1.0f, (float)t / kComboTimeShown);
		draw->AddRectFilled(p, ImVec2(p.x + w * fill, p.y + h), decay < 0 ? LabUi::Bad() : decay == 0 ? LabUi::Good(0.85f) : LabUi::Gold(0.9f), 4.0f * em);
		for (const DecayStep& d : kDecay)
		{
			const float x = p.x + w * d.from / kComboTimeShown;
			draw->AddLine(ImVec2(x, p.y - 2.0f * em), ImVec2(x, p.y + h + 2.0f * em), LabUi::Text(0.7f), 1.5f * em);
			const std::string tag = d.frames ? FormatText("-%d", d.frames) : std::string("end");
			draw->AddText(ImVec2(x - ImGui::CalcTextSize(tag.c_str()).x * 0.5f, p.y + h + 3.0f * em), LabUi::Faint(), tag.c_str());
		}
		ImGui::Dummy(ImVec2(w, h + ImGui::GetTextLineHeight() + 6.0f * em));
		if (ImGui::IsMouseHoveringRect(p, ImVec2(p.x + w, p.y + h + ImGui::GetTextLineHeight() + 6.0f * em)))
			ImGui::SetTooltip("%s", L("How long the combo has gone on. Past each mark every hit's hitstun is shorter (2, 5, then 10 frames); at the last one the combo can no longer continue.").c_str());
	}

	// The numbers, in a grid of three.
	{
		ImGui::Spacing();
		const float gap = 6.0f * em;
		const float cw = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
		const char* starter = def->starterRating == 1 ? "Short" : def->starterRating == 2 ? "Normal" : def->starterRating == 3 ? "Long" : "-";
		Stat("starter", L("Starter").c_str(), L(starter), LabUi::Text(), cw,
			L("The game's rating of the hit that started the combo (short, normal or long).").c_str());
		ImGui::SameLine(0.0f, gap);
		Stat("hitstun", L("Hitstun left").c_str(), FormatText("%d f", def->hitstun), def->hitstun > 0 ? LabUi::Good() : LabUi::Text(), cw,
			L("Frames before the one being hit can act again, if nothing else hits them.").c_str());
		ImGui::SameLine(0.0f, gap);
		// Kept in hundredths of a percent (10000 = 100%).
		Stat("proration", L("Proration").c_str(), FormatText("%.0f%%", def->comboProration / 100.0), def->comboProration < 10000 ? LabUi::Gold() : LabUi::Text(), cw,
			L("How much damage each further hit of the combo keeps: it starts at 100% and drops with every hit.").c_str());
		Stat("heat", L("Heat gained").c_str(), FormatText("%d", hc.heat_gained), LabUi::Accent(), cw,
			L("Heat the attacker has gained during this combo.").c_str());
		ImGui::SameLine(0.0f, gap);
		Stat("heatcd", L("Heat cooldown").c_str(), FormatText("%d f", atk->heatGainCooldown), atk->heatGainCooldown > 0 ? LabUi::Gold() : LabUi::Text(), cw,
			L("While this runs, the attacker gains heat at a quarter of the rate (after spending heat).").c_str());
		ImGui::SameLine(0.0f, gap);
		const int decay = DecayFor(def->comboTime);
		Stat("decay", L("Hitstun decay").c_str(), decay < 0 ? L("over") : decay == 0 ? L("none") : FormatText("-%d f", decay), decay > 0 ? LabUi::Gold() : decay < 0 ? LabUi::Bad() : LabUi::Text(), cw,
			L("How many frames shorter each hit's hitstun is now, from the combo time.").c_str());
	}

	// Moves already used: each one prorates more the next time it hits (same-move proration).
	{
		ImGui::Spacing();
		ImGui::TextUnformatted(L("Moves used").c_str());
		LabUi::ItemTip(L("Moves already in this combo. Using one again prorates it more (same-move proration).").c_str());
		std::vector<std::string> moves;
		const char* at = def->sameMoveProrationStack;
		for (int i = 0; i < 5; ++i, at += 32)
		{
			const std::string m(at, strnlen(at, 32));
			if (!m.empty()) moves.push_back(m);
		}
		if (moves.empty())
			ImGui::TextDisabled("%s", L("none yet").c_str());
		else
		{
			LabUi::BeginChips();
			for (const std::string& m : moves)
				LabUi::Chip(m.c_str(), true);
		}
	}
	ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
}
