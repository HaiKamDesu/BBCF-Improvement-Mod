#include "DisplayConfirm.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/SettingsIniWindow.h"
#include "Game/GameDisplayOptions.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace DisplayConfirm
{
namespace
{
	const ULONGLONG kAnswerMs = 15000;
	const ULONGLONG kStaleMs = 10ull * 60 * 1000;

	bool g_loaded = false;
	bool g_open = false;
	bool g_needsRestartOnRevert = true;   // false: only live game options changed
	bool g_restartWhenSaved = false;
	ULONGLONG g_shownAt = 0;
	std::vector<std::pair<std::string, std::string>> g_previous;
	// Test copies only ("displayconfirm.test [restart] [hold]"): the prompt with nothing behind
	// it, so it can be looked at. Both answers only close it; "hold" stops the countdown.
	bool g_devPreview = false;
	bool g_devHold = false;

	void RegisterDevCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
			return;
		s_done = true;
		TestLink::RegisterCommand("displayconfirm.test", [](const std::string& args) {
			g_previous.clear();
			g_needsRestartOnRevert = args.find("restart") != std::string::npos;
			g_devHold = args.find("hold") != std::string::npos;
			g_devPreview = true;
			g_loaded = true;
			g_shownAt = 0;
			g_open = true;
		});
	}

	std::wstring FilePath() { return GamePathW(L"BBCF_IM\\display_confirm.txt"); }

	void Load()
	{
		g_loaded = true;
		const std::wstring path = FilePath();
		WIN32_FILE_ATTRIBUTE_DATA attr = {};
		if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr))
			return;
		FILETIME now;
		GetSystemTimeAsFileTime(&now);
		const ULONGLONG age = ((((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime) -
			(((ULONGLONG)attr.ftLastWriteTime.dwHighDateTime << 32) | attr.ftLastWriteTime.dwLowDateTime)) / 10000;
		std::ifstream in(path);
		std::string line;
		while (std::getline(in, line))
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			const size_t eq = line.find('=');
			if (eq != std::string::npos && eq > 0)
				g_previous.emplace_back(line.substr(0, eq), line.substr(eq + 1));
		}
		in.close();
		if (age > kStaleMs || g_previous.empty())
		{
			LOG(1, "[DisplayConfirm] old confirmation file dropped (%llu s old, %zu values)\n", age / 1000, g_previous.size());
			DeleteFileW(path.c_str());
			g_previous.clear();
			return;
		}
		g_open = true;
		LOG(1, "[DisplayConfirm] asking to keep %zu changed display settings\n", g_previous.size());
	}

	void Keep()
	{
		if (g_devPreview)
		{
			g_devPreview = false;
			g_open = false;
			return;
		}
		DeleteFileW(FilePath().c_str());
		g_open = false;
		LOG(1, "[DisplayConfirm] kept\n");
	}

	void Revert(const char* why)
	{
		if (g_devPreview)
		{
			g_devPreview = false;
			g_open = false;
			return;
		}
		LOG(1, "[DisplayConfirm] reverting (%s)\n", why);
		// "Game.*" are the game's own Screen Option values: put back the way its menu would.
		GameDisplayOptions::Values game;
		bool haveGame = GameDisplayOptions::Read(game), gameChanged = false, fitChanged = false;
		for (const auto& kv : g_previous)
		{
			const std::string& k = kv.first;
			const int v = atoi(kv.second.c_str());
			if (k.rfind("Game.", 0) == 0)
			{
				gameChanged = true;
				if (k == "Game.ResolutionIndex") { game.resolutionIndex = v; GameDisplayOptions::Mode(v, game.width, game.height); }
				else if (k == "Game.RenderingMode") game.renderingMode = v;
				else if (k == "Game.ScreenMode") game.screenMode = v;
				else if (k == "Game.KeepAspect") game.keepAspect = v;
				else if (k == "Game.Vsync") game.vsync = v;
				else if (k == "Game.AntiAlias") game.antiAlias = v;
				else if (k == "Game.DisplayFps") game.displayFps = v;
				else if (k == "Game.Bloom") game.bloom = v;
				else if (k == "Game.Blur") game.blur = v;
				continue;
			}
			Settings::changeSetting(k, kv.second);
			// The picture's fit and filter apply live, at the device reset the re-apply causes.
			if (k == "GameFit") { Settings::settingsIni.gameFit = v; fitChanged = true; }
			else if (k == "GameScaleFilter") { Settings::settingsIni.gameScaleFilter = v; fitChanged = true; }
		}
		DeleteFileW(FilePath().c_str());
		g_open = false;
		if ((gameChanged || fitChanged) && haveGame)
			GameDisplayOptions::RequestApply(game, fitChanged);
		if (g_needsRestartOnRevert)
			g_restartWhenSaved = true;   // after the game has saved what was put back
	}
}

void StartLive(const std::vector<std::pair<std::string, std::string>>& previous)
{
	if (previous.empty())
		return;
	g_previous = previous;
	g_needsRestartOnRevert = false;
	g_loaded = true;
	g_shownAt = 0;
	g_open = true;
	LOG(1, "[DisplayConfirm] %zu game display options applied; asking now\n", previous.size());
}

void RestartWhenSaved()
{
	g_restartWhenSaved = true;
}

void SavePending(const std::vector<std::pair<std::string, std::string>>& previous)
{
	if (previous.empty())
		return;
	std::ofstream out(FilePath(), std::ios::trunc);
	for (const auto& kv : previous)
		out << kv.first << "=" << kv.second << "\n";
	LOG(1, "[DisplayConfirm] %zu display settings changed; asking after the restart\n", previous.size());
}

bool PromptOpen()
{
	return g_open;
}

void Draw()
{
	RegisterDevCommands();
	// A restart waits for the game's own save of its display options (the background save).
	if (g_restartWhenSaved && !GameDisplayOptions::ApplyPending())
	{
		g_restartWhenSaved = false;
		SettingsIniWindow::RestartGameNow();
		return;
	}
	if (!g_loaded)
		Load();
	if (!g_open)
		return;
	if (!g_shownAt)
		g_shownAt = GetTickCount64();
	const ULONGLONG elapsed = (g_devPreview && g_devHold) ? 4200 : GetTickCount64() - g_shownAt;
	if (elapsed >= kAnswerMs)
	{
		Revert("no answer");
		return;
	}


	ImGuiIO& io = ImGui::GetIO();
	io.MouseDrawCursor = true;   // the question needs a pointer even with every other window closed
	LabUi::Scope look;
	const float em = LabUi::Em();
	const char* id = "##displayconfirm";
	// Any level: it opens over the Settings modal, and a plain IsPopupOpen(id) looks only at the
	// current level, so it reopened every frame and never drew (the website replay prompt had this).
	if (!ImGui::IsPopupOpen(ImGui::GetID(id), ImGuiPopupFlags_AnyPopupLevel))
		ImGui::OpenPopup(id);
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	bg.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.35f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * em, 16.0f * em));
	const bool open = ImGui::BeginPopupModal(id, nullptr,
		ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar);
	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor(2);
	if (!open)
		return;

	const int left = (int)((kAnswerMs - elapsed + 999) / 1000);
	const float remaining = (float)(kAnswerMs - elapsed) / kAnswerMs;

	// The head: the countdown as a ring that empties, the seconds left inside it, and the
	// question beside it.
	{
		const float side = 40.0f * em;
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const ImVec2 c(p.x + side * 0.5f, p.y + side * 0.5f);
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const float r = side * 0.5f - 2.0f * em;
		draw->AddCircleFilled(c, side * 0.5f, LabUi::Gold(0.12f), 40);
		draw->AddCircle(c, r, LabUi::Gold(0.25f), 40, 3.0f * em);
		const float a0 = -3.14159265f * 0.5f;
		draw->PathArcTo(c, r, a0, a0 + 3.14159265f * 2.0f * remaining, 40);
		draw->PathStroke(LabUi::Gold(), ImDrawFlags_None, 3.0f * em);
		char seconds[8];
		snprintf(seconds, sizeof(seconds), "%d", left);
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
		const ImVec2 ts = ImGui::CalcTextSize(seconds);
		draw->AddText(ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), LabUi::Gold(), seconds);
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 12.0f * em);
		ImGui::BeginGroup();
		ImGui::PushFont(NULL, ImGui::GetStyle().FontSizeBase * 1.2f);
		ImGui::TextUnformatted(L("Keep these display settings?").c_str());
		ImGui::PopFont();
		ImGui::TextDisabled("%s", (left == 1 ? L("Going back to the previous settings in 1 second.")
			: FormatText(L("Going back to the previous settings in %d seconds.").c_str(), left)).c_str());
		ImGui::EndGroup();
		ImGui::SetCursorScreenPos(ImVec2(p.x, (std::max)(p.y + side, ImGui::GetItemRectMax().y)));
		ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
	}

	ImGui::TextUnformatted(L("The display settings changed. Are the picture and the mod's menu OK?").c_str());
	ImGui::Dummy(ImVec2(1.0f, 6.0f * em));
	if (LabUi::Button(L("Keep these settings").c_str(), true))
	{
		Keep();
		ImGui::CloseCurrentPopup();
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(g_needsRestartOnRevert ? L("Go back now (restarts)").c_str() : L("Go back now").c_str()))
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		Revert("asked");
		return;
	}
	ImGui::EndPopup();
}
}
