#include "StageSelectWidget.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/StageCatalog.h"
#include "Game/stages.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/PictureTiming.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

// The stage you are on, by its picture and name, and a picker with every stage the game's own
// stage select offers, searchable by name (2026-12-13; it used to be a 0-78 number slider).
// Names and pictures: Game/StageCatalog.h.
//
// The picker (2026-12-16): "Frequently used" on top (the stages you decided most), then the
// game's stage select in its own order, either one tile per row with its versions in a menu
// ("Grouped") or every version ("Ungrouped"), then the stages only the mod can pick. Esc
// closes it. Outside character select it opens to look only: no picking, but the star still
// sets the default stage.
namespace
{
	int g_pickerFrame = -1;   // the last frame the picker was drawn (StagePickerOpen)

	bool Ready()
	{
		return g_gameVals.stageSelect_X != nullptr && g_gameVals.stageSelect_Y != nullptr;
	}

	int CurrentStage()
	{
		return StageCatalog::Find(*g_gameVals.stageSelect_X, *g_gameVals.stageSelect_Y);
	}

	void PickStage(int catalogueIndex)
	{
		StageCatalog::Pick(catalogueIndex);
	}

	bool Matches(const char* name, const char* filter)
	{
		if (!filter[0])
			return true;
		std::string a = name, b = filter;
		std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		return a.find(b) != std::string::npos;
	}

	// A row of the game's stage select matches when any of its versions does.
	bool RowMatches(int first, const char* filter)
	{
		const StageCatalog::Stage& s = StageCatalog::Get(first);
		for (int j = 0; j < StageCatalog::Count(); ++j)
			if (!StageCatalog::IsHidden(j) && StageCatalog::Get(j).x == s.x && Matches(StageCatalog::Get(j).name, filter))
				return true;
		return false;
	}

	// The stage's picture fitted into [pos, pos + size], or a plain panel while it loads.
	bool DrawPicture(ImDrawList* draw, int stage, const ImVec2& pos, const ImVec2& size)
	{
		int w = 0, h = 0;
		const ImTextureID tex = stage >= 0 ? StageCatalog::Picture(stage, &w, &h) : 0;
		if (tex && w > 0 && h > 0)
		{
			const float scale = (std::min)(size.x / w, size.y / h);
			const ImVec2 d(w * scale, h * scale);
			const ImVec2 a(pos.x + (size.x - d.x) * 0.5f, pos.y + (size.y - d.y) * 0.5f);
			draw->AddImage(ImTextureRef(tex), a, ImVec2(a.x + d.x, a.y + d.y));
			return true;
		}
		else
		{
			draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), LabUi::Field(), 4.0f * LabUi::Em());
		}
		return false;
	}

	// A small label on a dark pill, its bottom-left corner at `corner`.
	void Pill(ImDrawList* draw, const ImVec2& corner, const char* text, ImU32 colour)
	{
		const float em = LabUi::Em();
		const ImVec2 size = ImGui::CalcTextSize(text);
		const ImVec2 a(corner.x, corner.y - size.y - 4.0f * em);
		draw->AddRectFilled(a, ImVec2(a.x + size.x + 10.0f * em, corner.y), LabUi::Panel(0.88f), 4.0f * em);
		draw->AddText(ImVec2(a.x + 5.0f * em, a.y + 2.0f * em), colour, text);
	}

	// A section of the picker: its title, a faint line saying what is in it, and a rule.
	// rightWidth: room kept at the right of the title line (for a button drawn after it).
	void SectionTitle(const char* title, const char* desc, const char* tooltip, float rightWidth = 0.0f)
	{
		const float em = LabUi::Em();
		ImGui::Dummy(ImVec2(1.0f, 4.0f * em));
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(title);
		if (tooltip)
			LabUi::ItemTip(tooltip);
		if (desc && desc[0])
		{
			ImGui::SameLine(0.0f, 10.0f * em);
			ImGui::AlignTextToFramePadding();
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			const float maxX = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x - rightWidth - 8.0f * em;
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImVec2(pos.x, pos.y + ImGui::GetStyle().FramePadding.y), maxX, desc, LabUi::Faint());
			ImGui::Dummy(ImVec2(1.0f, ImGui::GetFrameHeight()));
		}
	}

	void SectionRule()
	{
		const ImVec2 a = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddLine(a, ImVec2(a.x + ImGui::GetContentRegionAvail().x, a.y), LabUi::Line());
		ImGui::Dummy(ImVec2(1.0f, 4.0f * LabUi::Em()));
	}

	// What each hidden stage is (Kam 2026-12-16): from comparing their files and pictures in game
	// (docs/Decompilation/StageSelect.md) and what the community has documented.
	std::string AboutHidden(int i)
	{
		const char* code = StageCatalog::Get(i).code;
		if (!code) return std::string();
		const std::string c = code;
		if (c == "h_take") return L("The battle against Takemikazuchi from Chrono Phantasma's story, where it is the final boss fight. Its files still ship with Central Fiction, but no mode uses it.");
		if (c == "h_ama2") return L("An unused version of Sight of Gods with different side pillars and clouds. The game also has a placeholder icon for another version of this stage.");
		if (c == "h_ama4") return L("Almost the same as Sight of Gods (2): the same textures with its own model files. Unused.");
		if (c == "h_blug") return L("An unused version of Forbidden Gate -Altar- (Es's stage) where the lines on the monolith are dark instead of glowing.");
		if (c == "h_embo") return L("The Sight of Gods scene under a different sky. Unused.");
		if (c == "h_trn2") return L("An older Lessons room: a blue grid instead of today's orange one. Unused.");
		if (c == "h_downbb") return L("Downtown with different lantern and neon animation. Unused.");
		if (c == "h_test1") return L("An early build of Hidden Field, in daylight with candles, from the game's test stages.");
		if (c == "h_test2") return L("An unfinished globe-shaped arena from the game's test stages. Never used.");
		if (c == "h_base") return L("The game's developer stage: a plain grid with old placeholder art (data/BG/cmn/bg_base.pac). Reskins of that file show up here.");
		return std::string();
	}

	enum TileKind { Tile_Stage, Tile_Row, Tile_Frequent };
	enum TileAction { Action_None, Action_Pick, Action_ToggleDefault, Action_Forget, Action_OpenVersions };

	struct Grid
	{
		int columns = 1;
		float cellW = 0, cellH = 0, picH = 0, textW = 0, gap = 0;
		int drawn = 0;
	};

	// One tile: picture, name, the default star in the top right corner (always on the default,
	// on hover elsewhere), and for a row "N versions", for a frequent stage how many times it
	// was used and a button that takes it off the list. The corner buttons are hit-tested by
	// hand, so the grid's layout is only ever the cells.
	TileAction DrawTile(Grid& g, int i, TileKind kind, int current, int defaultStage, bool browse)
	{
		const float em = LabUi::Em();
		const StageCatalog::Stage& s = StageCatalog::Get(i);
		if (g.drawn % g.columns != 0)
			ImGui::SameLine(0.0f, g.gap);
		++g.drawn;
		ImGui::PushID(kind * 1000 + i);
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		const bool clicked = ImGui::InvisibleButton("##stage", ImVec2(g.cellW, g.cellH));
		const bool hovered = ImGui::IsItemHovered();
		const bool visible = ImGui::IsItemVisible();
		ImGui::PopID();

		const int versions = kind == Tile_Row ? StageCatalog::RowSize(i) : 1;
		const bool rowHasDefault = kind == Tile_Row && defaultStage >= 0 && !StageCatalog::IsHidden(defaultStage)
			&& StageCatalog::Get(defaultStage).x == s.x;
		const bool isDefault = kind == Tile_Row ? rowHasDefault : i == defaultStage;
		const bool selected = kind == Tile_Row
			? current >= 0 && !StageCatalog::IsHidden(current) && StageCatalog::Get(current).x == s.x
			: i == current;

		const float corner = 20.0f * em;
		const ImVec2 starMin(pos.x + g.cellW - corner - 6.0f * em, pos.y + 6.0f * em);
		const ImVec2 starMax(starMin.x + corner, starMin.y + corner);
		const bool onStar = hovered && ImGui::IsMouseHoveringRect(starMin, starMax);
		const ImVec2 xMin(pos.x + 6.0f * em, pos.y + 6.0f * em);
		const ImVec2 xMax(xMin.x + corner, xMin.y + corner);
		const bool onForget = kind == Tile_Frequent && hovered && ImGui::IsMouseHoveringRect(xMin, xMax);

		TileAction action = Action_None;
		if (clicked && onStar)
			action = Action_ToggleDefault;
		else if (clicked && onForget)
			action = Action_Forget;
		else if (clicked && versions > 1)
			action = Action_OpenVersions;
		else if (clicked && !browse)
			action = Action_Pick;
		if (!visible)
			return action;

		ImDrawList* draw = ImGui::GetWindowDrawList();
		const bool clickable = versions > 1 || !browse;
		draw->AddRectFilled(pos, ImVec2(pos.x + g.cellW, pos.y + g.cellH),
			selected ? LabUi::Accent(0.30f) : hovered && clickable ? LabUi::RowHover() : LabUi::Row(), 6.0f * em);
		if (selected)
			draw->AddRect(pos, ImVec2(pos.x + g.cellW, pos.y + g.cellH), LabUi::Accent(), 6.0f * em, 0, 1.5f * em);
		const ImVec2 picPos(pos.x + 4.0f * em, pos.y + 4.0f * em);
		static PictureTiming::Slot s_pickerTiming;
		PictureTiming::Drawn(s_pickerTiming, "stage picker", DrawPicture(draw, i, picPos, ImVec2(g.cellW - 8.0f * em, g.picH)));
		const ImVec2 pillCorner(pos.x + 8.0f * em, picPos.y + g.picH - 4.0f * em);
		if (versions > 1)
			Pill(draw, pillCorner, FormatText(L("%d versions").c_str(), versions).c_str(), LabUi::Text());
		else if (kind == Tile_Frequent)
		{
			const int used = StageCatalog::UsageCount(i);
			Pill(draw, pillCorner, (used == 1 ? L("used once") : FormatText(L("used %d times").c_str(), used)).c_str(), LabUi::Soft());
		}
		const float textY = pos.y + 4.0f * em + g.picH + 3.0f * em;
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(selected || hovered ? LabUi::Text() : LabUi::Soft()));
		draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(pos.x + 6.0f * em, textY), ImGui::GetColorU32(ImGuiCol_Text), s.name, nullptr, g.textW);
		ImGui::PopStyleColor();

		if (hovered || isDefault)
		{
			draw->AddRectFilled(starMin, starMax, onStar ? LabUi::FieldHover() : LabUi::Field(0.85f), 5.0f * em);
			LabUi::DrawIcon(draw, isDefault ? LabUi::Icon_StarFilled : LabUi::Icon_Star,
				ImVec2((starMin.x + starMax.x) * 0.5f, (starMin.y + starMax.y) * 0.5f), corner * 0.7f,
				isDefault ? LabUi::Gold() : LabUi::Text());
		}
		if (kind == Tile_Frequent && hovered)
		{
			draw->AddRectFilled(xMin, xMax, onForget ? LabUi::FieldHover() : LabUi::Field(0.85f), 5.0f * em);
			LabUi::DrawIcon(draw, LabUi::Icon_Close, ImVec2((xMin.x + xMax.x) * 0.5f, (xMin.y + xMax.y) * 0.5f), corner * 0.55f, LabUi::Text());
		}

		if (onStar)
		{
			if (kind == Tile_Row && rowHasDefault && defaultStage != i)
				ImGui::SetTooltip("%s", FormatText(L("Your default stage is a version of this one: %s. Click to stop it being the default.").c_str(),
					StageCatalog::Get(defaultStage).name).c_str());
			else
				ImGui::SetTooltip("%s", isDefault
					? L("The default stage: character select starts on it. Click to stop.").c_str()
					: L("Make this the default stage: character select starts on it, so pressing confirm takes it.").c_str());
		}
		else if (onForget)
			ImGui::SetTooltip("%s", L("Take it off this list. It comes back if you decide it again.").c_str());
		else if (hovered && StageCatalog::IsHidden(i) && !AboutHidden(i).empty())
		{
			ImGui::BeginTooltip();
			ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
			ImGui::TextUnformatted(s.name);
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
			ImGui::TextUnformatted(AboutHidden(i).c_str());
			ImGui::TextUnformatted(L("Not on the game's stage select: only the mod can pick it.").c_str());
			ImGui::PopStyleColor();
			ImGui::PopTextWrapPos();
			ImGui::EndTooltip();
		}
		else if (hovered && versions > 1)
			ImGui::SetTooltip("%s", FormatText(L("%s has %d versions (up and down on the game's stage select). Click to see them.").c_str(), s.name, versions).c_str());
		else if (hovered && browse)
			ImGui::SetTooltip("%s", L("Stages are picked at character select. The star makes this one the default.").c_str());
		return action;
	}

	// The versions of one row of the game's stage select, as a menu: a small picture and the
	// name of each, its default star, and a click picks it (not while only looking).
	// Returns the version picked, or -1.
	// The versions of one row of the game's stage select, as tiles the size of the grid's (Kam
	// 2026-12-16: the small thumbnails were too small to tell the versions apart).
	int DrawVersionsMenu(const char* id, int row, const Grid& grid, int current, int defaultStage, bool browse, bool esc, bool* escUsed)
	{
		if (!ImGui::BeginPopup(id))
			return -1;
		int picked = -1;
		int versions = 0;
		for (int j = 0; j < StageCatalog::Count(); ++j)
			if (!StageCatalog::IsHidden(j) && StageCatalog::Get(j).x == row)
				++versions;
		Grid g = grid;
		g.drawn = 0;
		g.columns = (std::max)(1, (std::min)(versions, 3));
		ImGui::TextDisabled("%s", L("Versions (up and down on the game's stage select)").c_str());
		for (int j = 0; j < StageCatalog::Count(); ++j)
		{
			if (StageCatalog::IsHidden(j) || StageCatalog::Get(j).x != row)
				continue;
			const TileAction action = DrawTile(g, j, Tile_Stage, current, defaultStage, browse);
			if (action == Action_Pick)
				picked = j;
			else if (action == Action_ToggleDefault)
				StageCatalog::SetDefaultStage(j == defaultStage ? -1 : j);
		}
		if (esc)
		{
			*escUsed = true;
			ImGui::CloseCurrentPopup();
		}
		if (picked >= 0)
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return picked;
	}

	void DrawPicker(const char* popupId, bool browse)
	{
		const float em = LabUi::Em();
		static ImVec2 s_size(0.0f, 0.0f);
		if (!LabUi::BeginPicker(popupId, &s_size))
			return;
		g_pickerFrame = ImGui::GetFrameCount();
		const bool esc = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		bool escUsed = false;

		static char filter[64] = "";
		if (ImGui::IsWindowAppearing())
		{
			filter[0] = 0;
			ImGui::SetKeyboardFocusHere();
		}
		// The search, then the view at the right of the same line.
		const std::string grouped = L("Grouped"), ungrouped = L("Ungrouped");
		const char* views[2] = { grouped.c_str(), ungrouped.c_str() };
		const float segW = ImGui::CalcTextSize(views[0]).x + ImGui::CalcTextSize(views[1]).x + 42.0f * em;
		ImGui::SetNextItemWidth((std::max)(120.0f * em, ImGui::GetContentRegionAvail().x - segW - 8.0f * em));
		ImGui::InputTextWithHint("##stage_search", L("Search stages by name...").c_str(), filter, sizeof(filter));
		ImGui::SameLine(0.0f, 8.0f * em);
		int view = StageCatalog::GroupedView() ? 0 : 1;
		if (LabUi::Segment("##stage_view", views, 2, &view))
			StageCatalog::SetGroupedView(view == 0);
		LabUi::ItemTip(L("Grouped: one tile per stage of the game's stage select, its versions (up and down there) in a menu. Ungrouped: every version.").c_str());
		if (browse)
			LabUi::Hint(L("Only looking: the stage is picked at character select. The star sets your default stage, the one character select starts on.").c_str());

		const int current = !browse && Ready() ? CurrentStage() : -1;
		const int defaultStage = StageCatalog::DefaultStage();
		const bool groupedView = view == 0;

		// What each section shows.
		std::vector<int> frequent, main, hidden;
		for (int i : StageCatalog::FrequentStages())
			if (Matches(StageCatalog::Get(i).name, filter))
				frequent.push_back(i);
		for (int i = 0; i < StageCatalog::Count(); ++i)
		{
			if (StageCatalog::IsHidden(i))
			{
				if (Matches(StageCatalog::Get(i).name, filter))
					hidden.push_back(i);
			}
			else if (groupedView ? StageCatalog::RowFirst(i) == i && RowMatches(i, filter) : Matches(StageCatalog::Get(i).name, filter))
				main.push_back(i);
		}

		ImGui::BeginChild("##stage_grid", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
		Grid g;
		g.gap = 6.0f * em;
		const float avail = ImGui::GetContentRegionAvail().x;
		g.columns = (std::max)(1, (int)((avail + g.gap) / (260.0f * em + g.gap)));
		g.cellW = (avail - g.gap * (g.columns - 1)) / g.columns;
		g.picH = g.cellW * 0.37f;   // the game's art is about 686 x 256
		// Names wrap rather than being cut: every cell is as tall as the longest name needs.
		g.textW = g.cellW - 12.0f * em;
		float nameH = ImGui::GetTextLineHeight();
		for (const std::vector<int>* list : { &frequent, &main, &hidden })
			for (int i : *list)
				nameH = (std::max)(nameH, ImGui::CalcTextSize(StageCatalog::Get(i).name, nullptr, false, g.textW).y);
		g.cellH = g.picH + nameH + 10.0f * em;

		bool picked = false;
		static int s_versionsRow = -1;
		auto apply = [&](TileAction action, int i, TileKind kind) {
			switch (action)
			{
			case Action_Pick: PickStage(i); picked = true; break;
			case Action_ToggleDefault:
			{
				// A row tile's star is on while any version of the row is the default; clicking
				// it then stops that one being the default.
				const int dflt = StageCatalog::DefaultStage();
				const bool rowDefault = kind == Tile_Row && dflt >= 0 && !StageCatalog::IsHidden(dflt)
					&& StageCatalog::Get(dflt).x == StageCatalog::Get(i).x;
				StageCatalog::SetDefaultStage(dflt == i || rowDefault ? -1 : i);
				break;
			}
			case Action_Forget: StageCatalog::ForgetUsage(i); break;
			case Action_OpenVersions:
				s_versionsRow = StageCatalog::Get(i).x;
				ImGui::OpenPopup("##stage_versions");
				break;
			default: break;
			}
		};

		// Frequently used: only once there is something in it.
		if (!frequent.empty())
		{
			const std::string clear = L("Clear list");
			const float clearW = ImGui::CalcTextSize(clear.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.0f;
			SectionTitle(L("Frequently used").c_str(), L("the stages you decided most, most used first").c_str(),
				L("Counted when you are the one deciding the stage and character select ends with it, whether you picked it here or on the game's own stage select. Online only the side the game takes the stage from counts.").c_str(),
				clearW);
			LabUi::SameLineRight(clearW);
			if (LabUi::Button(clear.c_str()))
				ImGui::OpenPopup("##stage_clear_usage");
			LabUi::ItemTip(L("Empty the list and start counting again.").c_str());
			if (ImGui::BeginPopup("##stage_clear_usage"))
			{
				ImGui::TextUnformatted(L("Clear the frequently used stages?").c_str());
				if (LabUi::Button(L("Clear").c_str(), true))
				{
					StageCatalog::ClearUsage();
					ImGui::CloseCurrentPopup();
				}
				ImGui::SameLine();
				if (LabUi::Button(L("Cancel").c_str()) || esc)
				{
					escUsed = escUsed || esc;
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
			SectionRule();
			g.drawn = 0;
			for (int i : frequent)
			{
				apply(DrawTile(g, i, Tile_Frequent, current, defaultStage, browse), i, Tile_Frequent);
				if (picked)
					break;
			}
		}

		if (!picked && !main.empty())
		{
			SectionTitle(L("Stage select").c_str(), groupedView
				? L("in the game's order, one tile per stage; the ones with versions open a menu of them").c_str()
				: L("in the game's order, every version").c_str(),
				L("The game's own stage select, left to right: AUTO, RANDOM, then the stages. Several of them have versions you go through with up and down there.").c_str());
			SectionRule();
			g.drawn = 0;
			for (int i : main)
			{
				apply(DrawTile(g, i, groupedView ? Tile_Row : Tile_Stage, current, defaultStage, browse), i, groupedView ? Tile_Row : Tile_Stage);
				if (picked)
					break;
			}
		}

		if (!picked && !hidden.empty())
		{
			SectionTitle(L("Hidden stages").c_str(), L("not on the game's stage select; only the mod can pick them").c_str(),
				L("Story and boss stages, and variants the game only rolls by chance. Their files ship with the game and each one loads in a match. Online the stage is sent to the other player as its id; against a player without the mod this has not been tried yet.").c_str());
			SectionRule();
			g.drawn = 0;
			for (int i : hidden)
			{
				apply(DrawTile(g, i, Tile_Stage, current, defaultStage, browse), i, Tile_Stage);
				if (picked)
					break;
			}
		}
		if (frequent.empty() && main.empty() && hidden.empty())
			ImGui::TextDisabled("%s", L("No stage has that in its name.").c_str());

		if (!picked && s_versionsRow >= 0)
		{
			const int version = DrawVersionsMenu("##stage_versions", s_versionsRow, g, current, defaultStage, browse, esc, &escUsed);
			if (version >= 0)
			{
				PickStage(version);
				picked = true;
			}
		}
		ImGui::EndChild();
		if (picked || (esc && !escUsed))
			ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
	}
}

bool StagePickerOpen()
{
	return g_pickerFrame >= 0 && ImGui::GetFrameCount() - g_pickerFrame <= 1;
}

void StageSelectWidget()
{
	if (!Ready())
		return;

	const float em = LabUi::Em();
	const int current = CurrentStage();
	const char* popupId = "##stage_picker";

	// The picture and the name, then the two buttons.
	const float picH = 44.0f * em;
	const float picW = picH / 0.37f;
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (ImGui::InvisibleButton("##stage_current", ImVec2(picW, picH)))
		ImGui::OpenPopup(popupId);
	static PictureTiming::Slot s_cardTiming;
	PictureTiming::Drawn(s_cardTiming, "stage card", DrawPicture(ImGui::GetWindowDrawList(), current, pos, ImVec2(picW, picH)));
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Click to pick another stage.").c_str());

	ImGui::SameLine(0.0f, 10.0f * em);
	ImGui::BeginGroup();
	ImGui::TextUnformatted(current >= 0 ? StageCatalog::Get(current).name : L("Unknown stage").c_str());
	if (ImGui::Button(L("Change stage...").c_str()))
		ImGui::OpenPopup(popupId);
	ImGui::SameLine();
	if (ImGui::Button(L("Random").c_str()))
	{
		// Rows 0 and 1 are the game's own AUTO and RANDOM; pick a real stage.
		int pick = 2;
		do { pick = 2 + std::rand() % (StageCatalog::Count() - 2); } while (StageCatalog::IsHidden(pick));
		PickStage(pick);
	}
	ImGui::HoverTooltip(L("Pick a random stage.").c_str());
	// The default stage: the star makes the one shown the default, or stops it being one.
	const int defaultStage = StageCatalog::DefaultStage();
	const bool currentIsDefault = current >= 0 && current == defaultStage;
	ImGui::SameLine();
	if (LabUi::IconButton("##stage_default", currentIsDefault ? LabUi::Icon_StarFilled : LabUi::Icon_Star,
			ImGui::GetFrameHeight(), currentIsDefault ? LabUi::Gold() : LabUi::Soft(), currentIsDefault
				? L("This is your default stage: character select starts on it. Click to stop.").c_str()
				: L("Make this stage the default: character select starts on it, so pressing confirm takes it.").c_str(),
			true, current < 0))
		StageCatalog::SetDefaultStage(currentIsDefault ? -1 : current);
	if (defaultStage >= 0 && !currentIsDefault)
	{
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", FormatText(L("default: %s").c_str(), StageCatalog::Get(defaultStage).name).c_str());
	}
	ImGui::EndGroup();

	DrawPicker(popupId, false);
}

void StageBrowseWidget()
{
	const float em = LabUi::Em();
	const int defaultStage = StageCatalog::DefaultStage();
	const char* popupId = "##stage_browser";

	// The default stage's picture and name, and the button that opens the stages to look at.
	const float picH = 44.0f * em;
	const float picW = picH / 0.37f;
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (ImGui::InvisibleButton("##stage_default_pic", ImVec2(picW, picH)))
		ImGui::OpenPopup(popupId);
	// No default: character select starts on AUTO, so that is the picture (it was a blank box).
	static PictureTiming::Slot s_cardTiming;
	PictureTiming::Drawn(s_cardTiming, "stage card", DrawPicture(ImGui::GetWindowDrawList(), defaultStage >= 0 ? defaultStage : 0, pos, ImVec2(picW, picH)));
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Click to look through the stages.").c_str());

	ImGui::SameLine(0.0f, 10.0f * em);
	ImGui::BeginGroup();
	if (defaultStage >= 0)
		ImGui::TextUnformatted(FormatText(L("Default stage: %s").c_str(), StageCatalog::Get(defaultStage).name).c_str());
	else
	{
		ImGui::TextUnformatted(FormatText(L("Default stage: %s").c_str(), StageCatalog::Get(0).name).c_str());
		LabUi::ItemTip(L("No default stage: character select starts where the game puts it.").c_str());
	}
	if (ImGui::Button(L("Browse stages...").c_str()))
		ImGui::OpenPopup(popupId);
	ImGui::HoverTooltip(L("Look through every stage and set your default. The stage itself is picked at character select.").c_str());
	if (defaultStage >= 0)
	{
		ImGui::SameLine();
		if (LabUi::IconButton("##stage_default_clear", LabUi::Icon_StarFilled, ImGui::GetFrameHeight(), LabUi::Gold(),
				L("This is your default stage: character select starts on it. Click to stop.").c_str()))
			StageCatalog::SetDefaultStage(-1);
	}
	ImGui::EndGroup();

	DrawPicker(popupId, true);
}

void StageShownWidget(bool match, const char* note)
{
	const float em = LabUi::Em();
	int current = match ? StageCatalog::MatchStage() : -1;
	if (current < 0 && Ready())
		current = CurrentStage();
	const float picH = 44.0f * em;
	const float picW = picH / 0.37f;
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	ImGui::Dummy(ImVec2(picW, picH));
	static PictureTiming::Slot s_cardTiming;
	PictureTiming::Drawn(s_cardTiming, "stage card", DrawPicture(ImGui::GetWindowDrawList(), current, pos, ImVec2(picW, picH)));
	ImGui::SameLine(0.0f, 10.0f * em);
	ImGui::BeginGroup();
	ImGui::TextUnformatted(current >= 0 ? StageCatalog::Get(current).name : L("Unknown stage").c_str());
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
	if (note && note[0])
		ImGui::TextUnformatted(note);
	ImGui::PopStyleColor();
	// Every stage can still be looked at (and the default set), like on the main menu (Kam 2026-12-16).
	const char* popupId = "##stage_browser_shown";
	if (ImGui::Button(L("Browse stages...").c_str()))
		ImGui::OpenPopup(popupId);
	ImGui::HoverTooltip(L("Look through every stage and set your default. The stage itself is picked at character select.").c_str());
	ImGui::EndGroup();
	DrawPicker(popupId, true);
}
