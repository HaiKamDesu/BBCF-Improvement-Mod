#include "InterfaceSettingsPage.h"
#include "Overlay/Seasonal.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/interfaces.h"
#include "D3D9EXWrapper/ScreenScaling.h"
#include "Game/GameDisplayOptions.h"
#include "Overlay/Branding.h"
#include "Overlay/imgui_utils.h"

#include "imgui.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace InterfaceSettingsPage
{
const char* const kRestartKeys[] = {
	"MenuSize", "Viewport", "RenderingWidth", "RenderingHeight", "D3D9IatFallbackHook",
	nullptr
};

namespace
{
	const ImVec4 kWarn(1.0f, 0.72f, 0.25f, 1.0f);
	// Where every control starts: wide enough for the widest label drawn last frame (with its (?)),
	// so long names fit at any GUI scale. g_labelNeed collects this frame's widest.
	float g_labelColumn = 170.0f;
	float g_labelNeed = 0.0f;

	void SetLabelColumnFor(const char* label, bool help)
	{
		const ImGuiStyle& st = ImGui::GetStyle();
		float w = ImGui::CalcTextSize(label).x + st.ItemSpacing.x * 2.0f;
		if (help)
			w += ImGui::CalcTextSize("(?)").x + st.ItemSpacing.x;
		g_labelNeed = (std::max)(g_labelNeed, ImGui::GetCursorPosX() + w);
	}
	const float kComboWidth = 260.0f;

	// Every text on this page is a key in resource/localization/Localization.csv; the helpers
	// below look up what they are given, so call them with the English text.
	void Blurb(const char* text)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("%s", L(text).c_str());
		ImGui::PopStyleColor();
	}

	template <typename... Args>
	void WarnText(const char* fmt, Args... args)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
		ImGui::TextWrapped(L(fmt).c_str(), args...);
		ImGui::PopStyleColor();
	}

	void RowLabel(const char* englishLabel, const char* help)
	{
		const char* label = L(englishLabel).c_str();
		SetLabelColumnFor(label, help != nullptr);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label);
		if (help)
		{
			ImGui::SameLine();
			ImGui::ShowHelpMarker(L(help).c_str());
		}
		ImGui::SameLine(g_labelColumn);
	}

	// One setting: its name (with a (?) when there is more to say) and a dropdown. Each option's
	// own explanation shows when hovering it in the open list. Returns the index picked, or -1.
	// The options are looked up too, unless the caller built them already translated
	// (translateOptions false: a label with a number formatted into it is not a key).
	int Dropdown(const char* englishLabel, const char* help, const char* const* options, int count, int selected,
		const char* const* optionTips = nullptr, bool translateOptions = true, float comboWidth = kComboWidth)
	{
		const auto option = [&](int i) { return translateOptions ? L(options[i]).c_str() : options[i]; };
		ImGui::PushID(englishLabel);
		const char* label = L(englishLabel).c_str();
		SetLabelColumnFor(label, help != nullptr);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label);
		if (help)
		{
			ImGui::SameLine();
			ImGui::ShowHelpMarker(L(help).c_str());
		}
		ImGui::SameLine(g_labelColumn);
		ImGui::SetNextItemWidth(comboWidth);
		int picked = -1;
		const char* preview = (selected >= 0 && selected < count) ? option(selected) : L("Custom").c_str();
		if (ImGui::BeginCombo("##combo", preview))
		{
			for (int i = 0; i < count; ++i)
			{
				ImGui::PushID(i);
				if (ImGui::Selectable(option(i), i == selected))
					picked = i;
				ImGui::PopID();
				if (optionTips && optionTips[i] && ImGui::IsItemHovered())
					ImGui::SetTooltip("%s", L(optionTips[i]).c_str());
				if (i == selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		ImGui::PopID();
		return picked != selected ? picked : -1;
	}

	// What "Automatic" menu size picks here (Settings::EffectiveMenuSize's rule, for the draft).
	int AutoMenuSize(const settingsIni_t& draft)
	{
		int height = 0;
		if (draft.viewport == 2)
			height = draft.renderheight;
		else if (draft.viewport == 3)
			height = 768;
		else
		{
			const HWND window = g_gameProc.hWndGameWindow;
			MONITORINFO info = { sizeof(info) };
			if (GetMonitorInfoW(MonitorFromWindow(window ? window : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY), &info))
				height = info.rcMonitor.bottom - info.rcMonitor.top;
			else
				height = GetSystemMetrics(SM_CYSCREEN);
		}
		return height < 900 ? 1 : height < 1300 ? 2 : height < 1900 ? 3 : 4;
	}

	// --- state ---------------------------------------------------------------------------------

	GameDisplayOptions::Values g_game;           // the game's options, as drafted here
	GameDisplayOptions::Values g_gameOriginal;   // as the game had them when the window opened
	bool g_gameValid = false;
	float g_previewScale = -1.0f;                // the GUI scale let go of on the slider
	int g_drawnFrame = -100;

	const char* const kScreenModes[] = { "Windowed", "Borderless", "Fullscreen" };   // option +0x34, verified in game

	struct ShapeGroup { const char* name; float ratio; };
	const ShapeGroup kShapes[] = {
		{ "16:9", 16.0f / 9.0f }, { "16:10", 16.0f / 10.0f }, { "5:3", 5.0f / 3.0f }, { "4:3", 4.0f / 3.0f },
		{ "5:4", 5.0f / 4.0f }, { "21:9", 64.0f / 27.0f }, { "3:2", 3.0f / 2.0f },
	};
	int ShapeOf(int w, int h)
	{
		if (w <= 0 || h <= 0)
			return -1;
		const float r = (float)w / h;
		for (int i = 0; i < (int)_countof(kShapes); ++i)
			if (std::fabs(kShapes[i].ratio - r) < 0.025f || (i == 5 && r > 2.2f))
				return i;
		return -1;   // other
	}

	void MonitorSize(int& w, int& h)
	{
		const HWND window = g_gameProc.hWndGameWindow;
		MONITORINFO info = { sizeof(info) };
		if (GetMonitorInfoW(MonitorFromWindow(window ? window : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY), &info))
		{
			w = info.rcMonitor.right - info.rcMonitor.left;
			h = info.rcMonitor.bottom - info.rcMonitor.top;
		}
		else
		{
			w = GetSystemMetrics(SM_CXSCREEN);
			h = GetSystemMetrics(SM_CYSCREEN);
		}
	}

	// --- the three settings --------------------------------------------------------------------

	// The game's resolution list, grouped under its shapes.
	void DrawResolution()
	{
		RowLabel("Resolution", "The game's own Resolution Setting (the same list as its Display Options), grouped by shape. The game lays its whole HUD out for the shape you pick: a 4:3 resolution is a real 4:3 game.");
		char preview[48] = "-";
		int w = 0, h = 0;
		if (GameDisplayOptions::Mode(g_game.resolutionIndex, w, h))
		{
			const int shape = ShapeOf(w, h);
			snprintf(preview, sizeof(preview), "%d x %d   (%s)", w, h, shape >= 0 ? kShapes[shape].name : L("other").c_str());
		}
		ImGui::SetNextItemWidth(kComboWidth);
		if (!ImGui::BeginCombo("##resolution", preview, ImGuiComboFlags_HeightLarge))
			return;
		const int count = (std::min)(64, GameDisplayOptions::ModeCount());
		for (int group = 0; group <= (int)_countof(kShapes); ++group)   // the last pass: "other"
		{
			bool header = false;
			for (int i = 0; i < count; ++i)
			{
				int mw = 0, mh = 0;
				if (!GameDisplayOptions::Mode(i, mw, mh))
					continue;
				const int shape = ShapeOf(mw, mh);
				if ((group < (int)_countof(kShapes) && shape != group) || (group == (int)_countof(kShapes) && shape >= 0))
					continue;
				if (!header)
				{
					header = true;
					ImGui::SeparatorText(group < (int)_countof(kShapes) ? kShapes[group].name : L("Other").c_str());
				}
				char label[32];
				snprintf(label, sizeof(label), "%d x %d##mode%d", mw, mh, i);
				if (ImGui::Selectable(label, i == g_game.resolutionIndex))
				{
					g_game.resolutionIndex = i;
					g_game.width = mw;
					g_game.height = mh;
				}
				if (i == g_game.resolutionIndex)
					ImGui::SetItemDefaultFocus();
			}
		}
		ImGui::EndCombo();
	}

	void DrawFit(settingsIni_t& draft)
	{
		const char* options[] = { "Stretch to fill", "Centered", "Keep aspect ratio" };
		const char* tips[] = {
			"The picture fills the whole screen, whatever its shape (what the game always does).",
			"The picture at its own size in the middle of the screen, black around it.",
			"The picture as large as fits without changing its shape: black bars where the screen is a different shape. Pick a 4:3 resolution and this for 4:3.",
		};
		const int sel = (draft.gameFit >= 0 && draft.gameFit <= 2) ? draft.gameFit : 0;
		const int pick = Dropdown("Fit", "How the game's picture fills your screen when the resolution is not your screen's size (borderless at another resolution).", options, 3, sel, tips);
		if (pick >= 0)
			draft.gameFit = pick;   // enum: ScreenScaling::Fit
	}

	void DrawGuiScale(settingsIni_t& draft)
	{
		RowLabel("Mod GUI scale", "How big the mod's own windows and text are - like a GUI scale. Let go of the slider to see it.");
		float percent = draft.modGuiScale * 100.0f;
		ImGui::SetNextItemWidth(kComboWidth);
		if (ImGui::SliderFloat("##guiscale", &percent, 50.0f, 300.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
			draft.modGuiScale = std::round(percent / 5.0f) * 0.05f;
		if (ImGui::IsItemDeactivatedAfterEdit())
			g_previewScale = draft.modGuiScale;
		ImGui::SameLine();
		if (ImGui::SmallButton("100%"))
			g_previewScale = draft.modGuiScale = 1.0f;
	}

	// --- the preview ---------------------------------------------------------------------------

	void DrawPreview(const settingsIni_t& draft, float width)
	{
		int monW = 0, monH = 0;
		MonitorSize(monW, monH);
		int resW = g_game.width, resH = g_game.height;
		if (monW <= 0 || monH <= 0 || resW <= 0 || resH <= 0)
			return;
		const ScreenScaling::Options o = ScreenScaling::FromSettings(draft);

		// The screen, to scale.
		const float height = width * monH / monW;
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		ImDrawList* dl = ImGui::GetWindowDrawList();
		const float k = width / monW;
		dl->AddRectFilled(ImVec2(origin.x - 8, origin.y - 8), ImVec2(origin.x + width + 8, origin.y + height + 8), IM_COL32(40, 40, 46, 255), 8.0f);
		dl->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height), IM_COL32(0, 0, 0, 255));

		// Where the game's window is, and the picture in it.
		RECT window = { 0, 0, monW, monH };
		RECT picture = window;
		bool fitApplies = false;
		if (g_game.screenMode == 0)          // windowed: a window of the resolution's size
		{
			window.left = (monW - (std::min)(resW, monW)) / 2;
			window.top = (monH - (std::min)(resH, monH)) / 2;
			window.right = window.left + (std::min)(resW, monW);
			window.bottom = window.top + (std::min)(resH, monH);
			picture = window;
		}
		else if (g_game.screenMode == 1)     // borderless: the mod places the picture
		{
			fitApplies = resW != monW || resH != monH;
			picture = ScreenScaling::Place(o.fit, resW, resH, monW, monH);
		}
		// (fullscreen: the monitor switches to the resolution; the picture fills it.)

		const ImVec2 p0(origin.x + picture.left * k, origin.y + picture.top * k), p1(origin.x + picture.right * k, origin.y + picture.bottom * k);
		const Branding::Logo& shot = Branding::MatchBackdropFor((float)resW / resH);
		if (shot.IsValid())
		{
			// The match in the resolution's shape; a picture of another shape stands in by its middle.
			ImVec2 uv0 = shot.uv0, uv1 = shot.uv1;
			const float want = (float)resW / resH, have = shot.Aspect();
			if (want < have - 0.01f)
			{
				const float cut = (1.0f - want / have) * 0.5f * (uv1.x - uv0.x);
				uv0.x += cut;
				uv1.x -= cut;
			}
			else if (want > have + 0.01f)
			{
				const float cut = (1.0f - have / want) * 0.5f * (uv1.y - uv0.y);
				uv0.y += cut;
				uv1.y -= cut;
			}
			dl->AddImage(shot.texture, p0, p1, uv0, uv1);
		}
		else
			dl->AddRectFilled(p0, p1, Seasonal::Accent(IM_COL32(60, 110, 190, 255)));
		dl->AddRect(p0, p1, IM_COL32(255, 255, 255, 110));

		// The mod's main window at the chosen scale, where it opens. Drawn at the window's size
		// when the mod places the picture, else at the game's resolution and stretched with it.
		{
			const bool placed = fitApplies && (o.fit != ScreenScaling::Fit_Stretch || o.sharp);
			const float overlayW = placed || g_game.screenMode != 1 ? (float)(window.right - window.left) : (float)resW;
			const float toScreen = (float)(window.right - window.left) / overlayW;
			const float menuW = 680.0f * draft.modGuiScale * toScreen, menuH = 500.0f * draft.modGuiScale * toScreen;
			const ImVec2 m0(origin.x + (window.left + 12 * toScreen) * k, origin.y + (window.top + 20 * toScreen) * k);
			const ImVec2 m1(m0.x + menuW * k, m0.y + menuH * k);
			dl->PushClipRect(origin, ImVec2(origin.x + width, origin.y + height), true);
			dl->AddRectFilled(m0, m1, IM_COL32(20, 24, 34, 200), 3.0f);
			dl->AddRectFilled(m0, ImVec2(m1.x, m0.y + (std::max)(3.0f, 18.0f * draft.modGuiScale * toScreen * k)), Seasonal::Accent(IM_COL32(60, 90, 150, 230)), 3.0f);
			dl->AddText(ImVec2(m0.x + 4, m0.y + 2), IM_COL32(230, 230, 240, 255), L("Mod menu").c_str());
			dl->PopClipRect();
		}
		ImGui::Dummy(ImVec2(width, height + 10));

		// What it means.
		const LONG shownW = picture.right - picture.left, shownH = picture.bottom - picture.top;
		ImGui::TextDisabled(L("Your screen %dx%d.  Game at %dx%d, shown at %ldx%ld.").c_str(), monW, monH, resW, resH, shownW, shownH);
		if (g_game.screenMode == 2 && (resW != monW || resH != monH))
			Blurb("Fullscreen switches your monitor to the resolution: the monitor decides how it fills the screen. Borderless lets the mod place it.");
		else if (g_game.screenMode == 1 && !fitApplies)
			Blurb("The resolution is your screen's size, so the picture fills it exactly (Fit only matters for other resolutions).");
		else if (fitApplies && o.fit == ScreenScaling::Fit_Stretch && std::fabs((float)resW / resH - (float)monW / monH) > 0.02f)
			WarnText("Stretched: the picture's shape changes to fill your screen. \"Keep aspect ratio\" keeps it.");
	}

	// --- advanced ------------------------------------------------------------------------------

	void DrawAdvanced(settingsIni_t& draft, bool& restart)
	{
		ImGui::Spacing();
		if (!ImGui::CollapsingHeader((L("Advanced") + "###interface_advanced").c_str()))
			return;
		ImGui::Indent();
		{
			const char* options[] = { "Smooth", "Sharp pixels" };
			const char* tips[] = { "The game's own soft filter.", "Nearest neighbour: every game pixel a crisp block, no blur. Best when the picture is a whole multiple of the resolution (720p on a 1440p screen)." };
			const int pick = Dropdown("Scaling", "How the picture is enlarged to your screen.", options, 2, draft.gameScaleFilter == 1 ? 1 : 0, tips);
			if (pick >= 0)
				draft.gameScaleFilter = pick;   // enum: 0 = smooth, 1 = sharp
		}
		if (g_gameValid)
		{
			const int sel = (g_game.screenMode >= 0 && g_game.screenMode <= 2) ? g_game.screenMode : -1;
			const int pick = Dropdown("Screen mode", "The game's Screen Mode. Borderless is what lets Fit place the picture.", kScreenModes, 3, sel);
			if (pick >= 0)
				g_game.screenMode = pick;
			const char* offOn[] = { "Off", "On" };
			int p = Dropdown("V-sync", "The game's V-SYNC. Off: slightly less input lag. On: no screen tearing.", offOn, 2, g_game.vsync ? 1 : 0);
			if (p >= 0)
				g_game.vsync = p;
			const char* aa[] = { "Off", "2x", "4x" };
			p = Dropdown("Anti-alias", "The game's Anti-alias, capped at what your graphics card offers.", aa, 3, (g_game.antiAlias >= 0 && g_game.antiAlias <= 2) ? g_game.antiAlias : -1);
			if (p >= 0)
				g_game.antiAlias = p;
			p = Dropdown("Display FPS", "The game's frame counter in the corner.", offOn, 2, g_game.displayFps ? 1 : 0);
			if (p >= 0)
				g_game.displayFps = p;
			p = Dropdown("Light bloom", "The game's Light Bloom Effect. Off helps a slow PC.", offOn, 2, g_game.bloom ? 1 : 0);
			if (p >= 0)
				g_game.bloom = p;
			p = Dropdown("Blur filter", "The game's Blur Filter.", offOn, 2, g_game.blur ? 1 : 0);
			if (p >= 0)
				g_game.blur = p;
			p = Dropdown("Game's 5:3 box", "The game's own Keep Aspect Ratio: draws a 5:3 picture with bars at the window's size, and then the resolution and Fit above do nothing. Turned off when you pick a resolution or a fit.", offOn, 2, g_game.keepAspect ? 1 : 0);
			if (p >= 0)
				g_game.keepAspect = p;
			const char* rm[] = { "Same as the resolution", "1280x768", "2560x1536", "3840x2304" };
			p = Dropdown("Game's render size", "The game's Rendering Mode: draw at the resolution, or at a fixed 5:3 size (shown stretched to the resolution unless Keep Aspect Ratio is on).", rm, 4, (g_game.renderingMode >= 0 && g_game.renderingMode <= 3) ? g_game.renderingMode : 0);
			if (p >= 0)
				g_game.renderingMode = p;
		}
		{
			static const char* const names[] = { "Small", "Medium", "Large", "Very large" };
			char autoLabel[96];
			snprintf(autoLabel, sizeof(autoLabel), L("Automatic (%s here)").c_str(), L(names[AutoMenuSize(draft) - 1]).c_str());
			const char* options[] = { autoLabel, L(names[0]).c_str(), L(names[1]).c_str(), L(names[2]).c_str(), L(names[3]).c_str() };
			const int cur = (draft.menusize >= 0 && draft.menusize <= 4) ? draft.menusize : 0;
			const int pick = Dropdown("Base menu size", "The size the mod's font is made at, before the GUI scale. Restart to apply.", options, 5, cur, nullptr, false);
			if (pick >= 0)
			{
				draft.menusize = pick;   // enum: 0 = automatic, 1..4
				restart = true;
			}
		}
		{
			const char* options[] = { "Default", "Custom size, stretched", "1280x768, stretched" };
			const int sel = (draft.viewport >= 1 && draft.viewport <= 3) ? draft.viewport - 1 : 0;
			const int pick = Dropdown("Legacy viewport mode", "The mod's older way of changing the render size (settings.ini \"Viewport\"). Stretches the picture; Fit and the resolution replace it. Kept for people who use it. Restart to apply.", options, 3, sel);
			if (pick >= 0)
			{
				draft.viewport = pick + 1;
				restart = true;
			}
			if (draft.viewport == 2)
			{
				ImGui::SetCursorPosX(ImGui::GetCursorPosX() + g_labelColumn);
				ImGui::SetNextItemWidth(100);
				restart |= ImGui::InputInt("##legacyw", &draft.renderwidth, 0, 0);
				ImGui::SameLine();
				ImGui::TextUnformatted("x");
				ImGui::SameLine();
				ImGui::SetNextItemWidth(100);
				restart |= ImGui::InputInt("##legacyh", &draft.renderheight, 0, 0);
			}
		}
		{
			const char* options[] = { "Off", "Automatic (recommended)", "Always" };
			const int sel = (draft.d3d9IatFallbackHook >= 0 && draft.d3d9IatFallbackHook <= 2) ? draft.d3d9IatFallbackHook : 1;
			const int pick = Dropdown("Overlay rescue mode", "For the rare PC where the mod loads but no mod window ever appears (usually a laptop with two graphics chips). Restart to apply.", options, 3, sel);
			if (pick >= 0)
			{
				draft.d3d9IatFallbackHook = pick;
				restart = true;
			}
		}
		ImGui::Unindent();
	}
}

void OnOpen()
{
	g_gameValid = GameDisplayOptions::Read(g_game);
	g_gameOriginal = g_game;
	g_previewScale = -1.0f;
}

float PreviewGuiScale()
{
	// Only while the page is on screen (drawn this frame or the last).
	return ImGui::GetFrameCount() - g_drawnFrame <= 1 ? g_previewScale : -1.0f;
}

bool Draw(settingsIni_t& draft)
{
	g_drawnFrame = ImGui::GetFrameCount();
	if (g_labelNeed > 0.0f)
		g_labelColumn = (std::max)(170.0f * ImGui::GetStyle().FontScaleMain, g_labelNeed);
	g_labelNeed = 0.0f;
	if (!g_gameValid)
		OnOpen();
	bool restart = false;

	if (g_gameValid)
		DrawResolution();
	else
		ImGui::TextDisabled("%s", L("The game's options are not loaded yet.").c_str());
	DrawFit(draft);
	DrawGuiScale(draft);
	ImGui::Spacing();
	ImGui::Spacing();
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 8);
	if (g_gameValid)
		DrawPreview(draft, (std::max)(240.0f, ImGui::GetContentRegionAvail().x - 16.0f));

	DrawAdvanced(draft, restart);

	ImGui::Spacing();
	ImGui::Separator();
	Blurb("Save applies these right away; you are then asked to keep them, and with no answer within 15 seconds they go back as they were.");
	return restart;
}

std::vector<std::pair<std::string, std::string>> CommitGame(const settingsIni_t& draft)
{
	std::vector<std::pair<std::string, std::string>> previous;
	const bool fitChanged = draft.gameFit != Settings::settingsIni.gameFit || draft.gameScaleFilter != Settings::settingsIni.gameScaleFilter;
	// The game's own Keep Aspect Ratio draws its 5:3 box at the window's size and ignores the
	// resolution in borderless - it would override both the resolution and the fit picked here. So
	// picking a resolution or a fit turns it off (unless it was itself changed under Advanced);
	// left alone, a player's old setting stays as it was.
	if (g_gameValid && g_game.keepAspect == g_gameOriginal.keepAspect
		&& (g_game.resolutionIndex != g_gameOriginal.resolutionIndex || draft.gameFit != Settings::settingsIni.gameFit))
		g_game.keepAspect = 0;
	const bool gameChanged = g_gameValid && g_game != g_gameOriginal;
	if (!fitChanged && !gameChanged)
		return previous;
	if (gameChanged)
	{
		const GameDisplayOptions::Values& o = g_gameOriginal;
		previous.emplace_back("Game.ResolutionIndex", std::to_string(o.resolutionIndex));
		previous.emplace_back("Game.RenderingMode", std::to_string(o.renderingMode));
		previous.emplace_back("Game.ScreenMode", std::to_string(o.screenMode));
		previous.emplace_back("Game.KeepAspect", std::to_string(o.keepAspect));
		previous.emplace_back("Game.Vsync", std::to_string(o.vsync));
		previous.emplace_back("Game.AntiAlias", std::to_string(o.antiAlias));
		previous.emplace_back("Game.DisplayFps", std::to_string(o.displayFps));
		previous.emplace_back("Game.Bloom", std::to_string(o.bloom));
		previous.emplace_back("Game.Blur", std::to_string(o.blur));
	}
	if (fitChanged)
	{
		previous.emplace_back("GameFit", std::to_string(Settings::settingsIni.gameFit));
		previous.emplace_back("GameScaleFilter", std::to_string(Settings::settingsIni.gameScaleFilter));
	}
	// Applied at the next tick, after the window has stored the settings: the fit and filter take
	// effect at the device reset the apply causes.
	if (g_gameValid)
		GameDisplayOptions::RequestApply(g_game, fitChanged);
	g_gameOriginal = g_game;
	return previous;
}
}
