#include "FrameHistoryWindow.h"
#include "Overlay/Window/FrameAdvantage/FrameAdvantage.h"
#include "Game/gamestates.h"

#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Game/gamestates.h"
#include "imgui_internal.h"
#include "Core/utils.h"
#include "Game/Playbacks/DummyActionManager.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/TrainingSide.h"

#include <array>
#include <vector>
#include <algorithm>
#include <cmath>

#define FH_MAX(a,b) (((a) > (b)) ? (a) : (b))
#define FH_MIN(a,b) (((a) > (b)) ? (b) : (a))


static void DrawBox(ImDrawList* dl, ImVec2 pos, float w, float h, ImColor col) {
	dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), (ImU32)col);
}

static bool IsHovering(ImVec2 pos, float w, float h) {
	return ImGui::IsMouseHoveringRect(pos, ImVec2(pos.x + w, pos.y + h));
}

bool FrameHistoryWindow::hasWorldTimeMoved() {
	bool res = *g_gameVals.pFrameCount > last_frame;
	last_frame = *g_gameVals.pFrameCount;
	return res;
}

bool FrameHistoryWindow::WantsMouseCursor() const
{
	return m_windowOpen && isFrameHistoryEnabledInCurrentState();
}

void FrameHistoryWindow::Update()
{
	// Shown while "Show frame bar" is on, read every frame: the F1 page, the Settings window
	// and the close button below all write the setting, and none has to reach this window.
	// A forced state (SetForced, the TAS editor) wins over the setting while it lasts.
	m_windowOpen = m_forced >= 0 ? m_forced == 1 : Settings::settingsIni.frameHistoryEnabled;

	// The trigger markers need the timing model running whether or not anything is armed,
	// which it only does while someone asks.
	UnlimitedPlaybackManager::Instance().SetTimingEventsWanted(m_windowOpen && isFrameHistoryEnabledInCurrentState());

	if (!m_windowOpen || !isFrameHistoryEnabledInCurrentState())
	{
		history.clear();
		return;
	}

	// Frame advantage and gaps, shown at the bar's right end while the bar is on (the Frame
	// advantage window takes them otherwise). Safe to run twice a frame: it acts once per game frame.
	if (Settings::settingsIni.frameDataShowAdvantage || Settings::settingsIni.frameDataShowGaps)
		computeFramedataInteractions();

	// Read straight from the saved settings every frame: the F1 page and the Settings window
	// both write them, and a copy kept here used to need a restart to follow the latter.
	if (!g_interfaces.player1.IsCharDataNullPtr() &&
		!g_interfaces.player2.IsCharDataNullPtr() && hasWorldTimeMoved()) {
		history.updateHistory(Settings::settingsIni.frameHistoryAutoReset,
			Settings::settingsIni.frameHistoryIdleFramesToStop,
			Settings::settingsIni.frameHistoryCountEmptyFrames, maxHistoryFrames);
	}

	BeforeDraw();

	// Enforce minimum window size: padding + P1 block + padding + P2 block + padding
	// padding = height * 0.5, each player block = 2*height + spacing
	{
		ImGuiStyle& style = ImGui::GetStyle();
		float pad = height * 0.5f;
		float block_h = 2.f * height + spacing;
		float min_inner_h = 3.f * pad + 2.f * block_h;
		// label col ~22px, at least 1 frame col, X button ~20px
		float min_inner_w = 22.f + (width + spacing) + 20.f;
		const ImVec2 minSize(min_inner_w + style.WindowPadding.x * 2.f, min_inner_h + style.WindowPadding.y * 2.f);
		ImGui::SetNextWindowSizeConstraints(minSize, ImVec2(FLT_MAX, FLT_MAX));

		// Where it opens the first time (menus.ini keeps wherever it is moved to after that),
		// so nobody has to arrange it (Karren 12-23): Kam's own placement, a wide strip along
		// the bottom of a 1920x1080 window at 155,1009 1620x74, as fractions of the game window
		// so it lands in the same spot at any resolution. Taller box sizes than his need more
		// height: the strip then grows upwards from the bottom edge instead of off screen.
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		const float w = (std::max)(minSize.x, display.x * (1620.0f / 1920.0f));
		const float h = (std::max)(minSize.y, display.y * (74.0f / 1080.0f));
		const float x = display.x * (155.0f / 1920.0f);
		const float y = (std::min)(display.y * (1009.0f / 1080.0f), display.y - h);
		ImGui::SetNextWindowPos(ImVec2(x, (std::max)(0.0f, y)), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_FirstUseEver);
	}

	ImGui::Begin("##FrameHistory", nullptr, m_windowFlags);
	Draw();
	ImGui::End();

	// Close requested via the in-window X button: the whole readout goes, advantage and gaps
	// with the bar (as the bar's close always did), rather than leaving them to pop up in the
	// small Frame advantage window.
	// While forced shown, the X only hides it for as long as the force lasts; the setting stays.
	if (!m_windowOpen)
	{
		if (m_forced >= 0)
			m_forced = 0;
		else
			SetFrameDataShown(false, false, false);
	}

	AfterDraw();
}

void FrameHistoryWindow::BeforeDraw() {}
void FrameHistoryWindow::AfterDraw() {}

void FrameHistoryWindow::Draw()
{
	ImDrawList* dl = ImGui::GetWindowDrawList();

	// --- Layout constants ---
	const float pad        = height * 0.5f;   // half box height, used as top/bottom/mid padding
	const float block_h    = 2.f * height + spacing;  // one player's two-row block height
	const float label_w    = ImGui::CalcTextSize("P1").x + 8.f;
	const float btn_size   = 12.f;
	const float btn_margin = 4.f;

	// Available content area
	const ImVec2 content_start = ImGui::GetCursorScreenPos();
	const float avail_w = ImGui::GetContentRegionAvail().x;
	const float avail_h = ImGui::GetContentRegionAvail().y;

	// Advantage and gaps: a narrow column at the right end (one short line per player, in the
	// player's own two-row block), so the bar never gets taller (Kam 2026-12-15). Each is its
	// own checkbox in the Frame data section; the column is only as wide as what is shown.
	const bool showAdv = Settings::settingsIni.frameDataShowAdvantage;
	const bool showGap = Settings::settingsIni.frameDataShowGaps;
	const float stats_w = !(showAdv || showGap) ? 0.f
		: ImGui::CalcTextSize(showAdv && showGap ? "Adv -88  Gap 88" : showAdv ? "Adv -88" : "Gap 88").x + 16.f;

	// Bars area: content minus label column, the advantage column and X button column
	const float bars_w = avail_w - label_w - stats_w - btn_size - btn_margin * 2.f;

	// Update max frames dynamically from window width (used next Update tick)
	{
		int newMax = (int)(bars_w / (width + spacing));
		if (newMax < 1) newMax = 1;
		if (newMax > HISTORY_DEPTH_DEFAULT) newMax = HISTORY_DEPTH_DEFAULT;
		maxHistoryFrames = newMax;
	}

	// --- Anchor positions ---
	// P1: top-anchored with half-box padding
	const float p1_y = content_start.y + pad;
	// P2: bottom-anchored with half-box padding
	float p2_y = content_start.y + avail_h - pad - block_h;
	// Guard against overlap when window is too small
	p2_y = FH_MAX(p2_y, p1_y + block_h + pad);

	const float bars_x = content_start.x + label_w;

	// Divider line extents: slightly beyond P1 top and P2 bottom
	const float div_top    = p1_y - height * 0.25f;
	const float div_bottom = p2_y + block_h + height * 0.25f;

	// --- Reserve content area for ImGui layout ---
	ImGui::Dummy(ImVec2(avail_w, avail_h));

	// --- Draw P1 / P2 labels (vertically centered in their respective blocks) ---
	{
		ImVec2 sz = ImGui::CalcTextSize("P1");
		dl->AddText(ImVec2(content_start.x + (label_w - sz.x) * 0.5f,
		                   p1_y + (block_h - sz.y) * 0.5f),
		            IM_COL32(255, 255, 255, 255), "P1");
	}
	{
		ImVec2 sz = ImGui::CalcTextSize("P2");
		dl->AddText(ImVec2(content_start.x + (label_w - sz.x) * 0.5f,
		                   p2_y + (block_h - sz.y) * 0.5f),
		            IM_COL32(255, 255, 255, 255), "P2");
	}

	// --- Advantage and gaps column ---
	if (showAdv || showGap)
	{
		const float sx = content_start.x + avail_w - btn_size - btn_margin * 2.f - stats_w + 6.f;
		const float lh = ImGui::GetTextLineHeight();
		const int adv = playersInteraction.frameAdvantageToDisplay;
		// One line per player, in the middle of its block: "Adv +3", "Gap 2", or both.
		auto part = [&](float x, float y, const char* tag, const std::string& value, ImU32 col, const char* tip) {
			const float tagW = ImGui::CalcTextSize(tag).x + 4.f;
			const float w = tagW + ImGui::CalcTextSize("-88").x;
			dl->AddText(ImVec2(x, y), IM_COL32(160, 160, 170, 255), tag);
			dl->AddText(ImVec2(x + tagW, y), col, value.c_str());
			if (ImGui::IsMouseHoveringRect(ImVec2(x, y), ImVec2(x + w, y + lh)))
				ImGui::SetTooltip("%s", tip);
			return w;
		};
		const char* advTip = "Adv: frame advantage after the last exchange - how many frames sooner (+) or later (-) this player could act than the other once both were free.";
		const char* gapTip = "Gap: the frames between two blocked or hit moves of the last string (30 at most). Small gaps are frame traps; a gap lets the defender act.";
		for (int pl = 0; pl < 2; ++pl)
		{
			const float by = pl == 0 ? p1_y : p2_y;
			const float y = by + (block_h - lh) * 0.5f;
			float x = sx;
			if (showAdv)
			{
				const int a = pl == 0 ? adv : -adv;
				const std::string av = a > 0 ? "+" + std::to_string(a) : std::to_string(a);
				x += part(x, y, "Adv", av, a > 0 ? IM_COL32(110, 220, 120, 255) : a < 0 ? IM_COL32(235, 95, 95, 255) : IM_COL32(230, 230, 230, 255), advTip) + 8.f;
			}
			if (!showGap)
				continue;
			const int gap = pl == 0 ? playersInteraction.p1GapDisplay : playersInteraction.p2GapDisplay;
			part(x, y, "Gap", gap >= 0 ? std::to_string(gap) : std::string("-"), IM_COL32(230, 230, 230, 255), gapTip);
		}
	}

	// --- X (close) button, right-aligned, vertically centered ---
	{
		ImVec2 btn_min = ImVec2(content_start.x + avail_w - btn_margin - btn_size,
		                        content_start.y + (avail_h - btn_size) * 0.5f);
		ImVec2 btn_max = ImVec2(btn_min.x + btn_size, btn_min.y + btn_size);

		bool hovered = ImGui::IsMouseHoveringRect(btn_min, btn_max);
		ImU32 bg_col = hovered ? IM_COL32(180, 50, 50, 220) : IM_COL32(120, 120, 120, 150);
		dl->AddRectFilled(btn_min, btn_max, bg_col, 2.f);

		float xm = 2.5f;
		dl->AddLine(ImVec2(btn_min.x + xm, btn_min.y + xm),
		            ImVec2(btn_max.x - xm, btn_max.y - xm),
		            IM_COL32(255, 255, 255, 255), 1.5f);
		dl->AddLine(ImVec2(btn_max.x - xm, btn_min.y + xm),
		            ImVec2(btn_min.x + xm, btn_max.y - xm),
		            IM_COL32(255, 255, 255, 255), 1.5f);

		if (hovered && ImGui::IsMouseClicked(0)) {
			m_windowOpen = false;
		}
	}

	// --- Frame columns ---
	StatePairQueue& queue = history.read();

	const ImColor color_inv(255, 255, 255);
	const ImColor color_gp(122, 85, 61);

	// Which way time runs. The queue's newest entry is at its back and the walk below is in
	// reverse, so the first column drawn is the newest frame. Default (0): it goes at the
	// left edge and older frames walk right, so the bar fills from the left as a match
	// starts - how it has always looked. Option (1): the newest frame is pinned to the right
	// edge and older ones walk left, so the bar reads like a timeline, oldest first.
	// enum: 0 = newest on the left, 1 = newest on the right (settings.def).
	const bool newestOnRight = Settings::settingsIni.frameHistoryTimeDirection == 1;
	const float col_step = width + spacing;
	float col_x = newestOnRight
		? bars_x + col_step * static_cast<float>((std::max)(0, static_cast<int>(queue.size()) - 1))
		: bars_x;
	int frame_idx = 0;

	for (StatePairQueue::reverse_iterator elem = queue.rbegin(); elem != queue.rend(); ++elem) {
		const PlayerFrameState& p1s = elem->front();
		const PlayerFrameState& p2s = elem->back();

		// Colors for main state row
		std::array<float, 3> c1 = kindtoColor(p1s.kind);
		std::array<float, 3> c2 = kindtoColor(p2s.kind);

		ImColor inv_p1 = bool(p1s.invul & Attribute::GP) ? color_gp : color_inv;
		ImColor inv_p2 = bool(p2s.invul & Attribute::GP) ? color_gp : color_inv;

		// --- P1 row 1: main state ---
		{
			ImVec2 pos = ImVec2(col_x, p1_y);
			DrawBox(dl, pos, width, height, ImColor(c1[0], c1[1], c1[2]));
			if (IsHovering(pos, width, height))
				ImGui::SetTooltip("P1: %s (actionTime %d)", kindToString(p1s.kind), p1s.actionTime);
		}

		// --- P1 row 2: invul ---
		{
			ImVec2 pos = ImVec2(col_x, p1_y + height + spacing);
			DrawBox(dl, pos, width, height, ImColor(0, 0, 0));
			if (IsHovering(pos, width, height)) {
				std::string s = attributeToString(p1s.invul);
				ImGui::SetTooltip("P1 invul: %s", s.c_str());
			}
			if (bool(p1s.invul & Attribute::T))
				DrawBox(dl, ImVec2(pos.x + width - width/5.f, pos.y), width/5.f, height, inv_p1);
			if (bool(p1s.invul & Attribute::P))
				DrawBox(dl, pos, width/5.f, height, inv_p1);
			if (bool(p1s.invul & Attribute::H))
				DrawBox(dl, pos, width, height/5.f, inv_p1);
			if (bool(p1s.invul & Attribute::B))
				DrawBox(dl, ImVec2(pos.x, pos.y + height/2.f - height/10.f), width, height/5.f, inv_p1);
			if (bool(p1s.invul & Attribute::F))
				DrawBox(dl, ImVec2(pos.x, pos.y + height - height/5.f), width, height/5.f, inv_p1);
		}

		// --- P2 row 1: main state ---
		{
			ImVec2 pos = ImVec2(col_x, p2_y);
			DrawBox(dl, pos, width, height, ImColor(c2[0], c2[1], c2[2]));
			if (IsHovering(pos, width, height))
				ImGui::SetTooltip("P2: %s (actionTime %d)", kindToString(p2s.kind), p2s.actionTime);
		}

		// --- P2 row 2: invul ---
		{
			ImVec2 pos = ImVec2(col_x, p2_y + height + spacing);
			DrawBox(dl, pos, width, height, ImColor(0, 0, 0));
			if (IsHovering(pos, width, height)) {
				std::string s = attributeToString(p2s.invul);
				ImGui::SetTooltip("P2 invul: %s", s.c_str());
			}
			if (bool(p2s.invul & Attribute::T))
				DrawBox(dl, ImVec2(pos.x + width - width/5.f, pos.y), width/5.f, height, inv_p2);
			if (bool(p2s.invul & Attribute::P))
				DrawBox(dl, pos, width/5.f, height, inv_p2);
			if (bool(p2s.invul & Attribute::H))
				DrawBox(dl, pos, width, height/5.f, inv_p2);
			if (bool(p2s.invul & Attribute::B))
				DrawBox(dl, ImVec2(pos.x, pos.y + height/2.f - height/10.f), width, height/5.f, inv_p2);
			if (bool(p2s.invul & Attribute::F))
				DrawBox(dl, ImVec2(pos.x, pos.y + height - height/5.f), width, height/5.f, inv_p2);
		}

		// --- Trigger markers: small triangles above the dummy's block, centred on the
		// square of the frame they belong to:
		//   window began  - the frame the watched state / countdown began;
		//   actionable    - the first frame a move can START;
		//   detected      - the frame the trigger's code ran and decided to go;
		//   fired         - the first frame the action's inputs are applied on, which is
		//                   the frame after the code ran (FrameHistory::updateHistory).
		// So with a -N delay the fired marker sits on a square N steps earlier in time than
		// the actionable one (to its left or right per the time-direction setting), and the
		// move starts on the actionable square when it comes out as early as the game allows. Edge placement was tried first and read as off-by-one
		// either way; a marker on the square itself is what people count.
		{
			const int dummyIndex = TrainingSide::DummyIndex();
			const PlayerFrameState& ds = dummyIndex == 0 ? p1s : p2s;
			if (ds.HasTriggerMarks()) {
				const float block_top = dummyIndex == 0 ? p1_y : p2_y;
				const float tri_h = FH_MAX(4.f, height * 0.28f);
				const float tri_w = FH_MAX(4.f, tri_h);
				const float centre_x = col_x + width * 0.5f;
				const float tip_y = block_top - 1.f;
				int drawn = 0;
				std::string tip;
				for (int t = 0; t < UnlimitedPlaybackManager::Trigger_Count; ++t) {
					const unsigned char mark = ds.triggerMarks[t];
					if (!mark) continue;
					const char* triggerName = L(DummyActionManager::TriggerLabel(
						static_cast<UnlimitedPlaybackManager::TriggerType>(t))).c_str();
					struct MarkStyle { unsigned char bit; ImU32 color; const char* what; };
					const MarkStyle styles[] = {
						{ PlayerFrameState::Mark_WindowStart, IM_COL32(235, 235, 235, 230), "window began" },
						{ PlayerFrameState::Mark_Actionable,  IM_COL32(255, 210,  60, 240), "first actionable frame" },
						{ PlayerFrameState::Mark_Detected,    IM_COL32( 90, 220,  90, 240), "condition detected" },
						{ PlayerFrameState::Mark_Fired,       IM_COL32( 80, 200, 255, 240), "inputs start (action fired)" },
					};
					for (const MarkStyle& st : styles) {
						if (!(mark & st.bit)) continue;
						// Several on one frame walk right from the edge, so they never overlap.
						const float cx = centre_x + drawn * (tri_w * 0.6f);
						const ImVec2 a(cx - tri_w * 0.5f, tip_y - tri_h);
						const ImVec2 b(cx + tri_w * 0.5f, tip_y - tri_h);
						const ImVec2 c(cx, tip_y);
						dl->AddTriangleFilled(a, b, c, st.color);
						if (ImGui::IsMouseHoveringRect(ImVec2(a.x, a.y - 1.f), ImVec2(b.x, c.y + 1.f))) {
							if (!tip.empty()) tip += "\n";
							tip += triggerName;
							tip += ": ";
							tip += L(st.what);
							if (st.bit == PlayerFrameState::Mark_WindowStart && ds.triggerState) {
								tip += " (";
								tip += ds.triggerState;
								tip += ")";
							}
						}
						++drawn;
					}
				}
				if (!tip.empty()) {
					tip += "\n";
					tip += FormatText(L(newestOnRight
						? "On this frame: actionTime %d. Time runs left to right and each marker sits on its own frame's square. Fired is the first frame the inputs are applied; with a -N delay the first actionable square is N squares to its right."
						: "On this frame: actionTime %d. Newest frame on the left, and each marker sits on its own frame's square. Fired is the first frame the inputs are applied; with a -N delay the first actionable square is N squares to its left.").c_str(),
						ds.actionTime);
					ImGui::SetTooltip("%s", tip.c_str());
				}
			}
		}

		// --- Dividers every 5 frames (major every 25) ---
		if ((frame_idx + 1) % 5 == 0) {
			float div_x = newestOnRight ? col_x - spacing * 0.5f : col_x + width + spacing * 0.5f;
			bool major = (frame_idx + 1) % 25 == 0;
			ImU32 div_col  = major ? IM_COL32(255, 255, 255, 210) : IM_COL32(255, 255, 255, 90);
			float div_thick = major ? 1.5f : 1.0f;
			dl->AddLine(ImVec2(div_x, div_top), ImVec2(div_x, div_bottom), div_col, div_thick);
		}

		col_x += newestOnRight ? -col_step : col_step;
		++frame_idx;
	}
}
