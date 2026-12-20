#include "MainMenuPages.h"

#include "Core/HotkeyManager.h"
#include "Core/info.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/ReplayBrowserWindow.h"
#include "Overlay/Window/ReplayExtrasWindow.h"
#include "Overlay/Window/ScrWindow.h"

#include "imgui.h"
#include "imgui_internal.h"

// The Replays page in the redesigned look (2026-12-13): the three places you go (the browser,
// Ghost Bots, uploads) as tiles, and the three things you do while watching (rewind, take over,
// capture) as rows of one card. The rows are the same bodies the Replay Extras window draws
// (ReplayExtrasWindow.h), in their one-line form. Whatever is running - a takeover or a capture -
// gets a banner at the top holding its controls, so the way out is never inside a closed section.
namespace MainMenu
{
	namespace
	{
		void DrawTiles(const PageContext& ctx)
		{
			const float em = LabUi::Em();
			const float gap = 6.0f * em;
			const float w = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
			const float h = 56.0f * em;
			ReplayBrowserWindow* browser = ctx.container->GetWindow<ReplayBrowserWindow>(WindowType_ReplayBrowser);
			IWindow* uploads = ctx.container->GetWindow(WindowType_ReplayDBPopup);

			Anchor(Replays_Database);
			if (LabUi::Tile("##replay_browser", LabUi::Icon_Film, L("Replay browser").c_str(), L("all your replays").c_str(),
					L("Every replay you can watch - your own, your archive, your favourites and the community replay database - with filters, and a Watch button that plays it right away.").c_str(),
					false, w, h) && browser)
				browser->Open();
			ImGui::SameLine(0.0f, gap);
			Anchor(Replays_ReplayAi);
			if (LabUi::Tile("##ghost_bots", LabUi::Icon_Bot, L("Ghost Bots").c_str(), L("learned from replays").c_str(),
					L("Bots that play like real players, learned from their replays: make one, organise them in folders, and fight them in training mode.").c_str(),
					false, w, h) && browser)
				browser->OpenGhostBots();
			ImGui::SameLine(0.0f, gap);
			const int upload = Settings::settingsIni.uploadReplayData;
			const std::string state = upload > 0 ? L("your matches: on")
				: upload == 0 ? L("your matches: off") : L("not chosen yet");
			if (LabUi::Tile("##uploads", LabUi::Icon_Upload, L("Uploads").c_str(), state.c_str(),
					L("Choose whether your finished matches are uploaded to the community replay database.").c_str(),
					uploads && uploads->IsOpen(), w, h) && uploads)
				uploads->ToggleOpen();
		}

		// One row: a body from ReplayExtras, then a faint line saying what it does.
		void Describe(const std::string& text)
		{
			ImGui::SameLine(0.0f, 10.0f * LabUi::Em());
			ImGui::AlignTextToFramePadding();
			const ImVec2 pos = ImGui::GetCursorScreenPos();
			const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
			const float lineH = ImGui::GetTextLineHeight();
			ImGui::Dummy(ImVec2((std::max)(1.0f, right - pos.x), lineH));
			ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
			LabUi::TextEllipsis(ImGui::GetWindowDrawList(), pos, right, text.c_str());
			ImGui::PopStyleColor();
		}
	}

	void DrawReplaysPage(const PageContext& ctx)
	{
		LabUi::Scope look;
		const float em = LabUi::Em();
		WindowContainer& container = *ctx.container;
		const ReplayExtras::Mode mode = ReplayExtras::CurrentMode(container);
		const bool inTheater = g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater;

		DrawTiles(ctx);

		if (mode == ReplayExtras::Mode::Takeover)
		{
			Anchor(Replays_Takeover);
			LabUi::BeginBanner("##takeover_banner", LabUi::Accent(0.18f));
			ReplayExtras::DrawTakeoverBody(container, "menu", true);
			LabUi::EndBanner();
		}
		else if (mode == ReplayExtras::Mode::Capture)
		{
			Anchor(Replays_Capture);
			LabUi::BeginBanner("##capture_banner", LabUi::Bad(0.16f));
			ReplayExtras::DrawCaptureBody(container, "menu", true);
			LabUi::EndBanner();
		}

		const std::string reason = mode == ReplayExtras::Mode::Takeover ? L("back in the replay")
			: inTheater ? std::string() : L("while watching a replay");
		LabUi::BeginCard("##while_watching");
		LabUi::CardTitle(L("While you watch").c_str(), reason.c_str());

		// The small window with these same rows, over the replay.
		{
			const std::string also = L("also over the replay");
			LabUi::SameLineRight(ImGui::CalcTextSize(also.c_str()).x + 8.0f * em + 28.0f * em);
			ImGui::AlignTextToFramePadding();
			ImGui::TextDisabled("%s", also.c_str());
			ImGui::SameLine(0.0f, 8.0f * em);
			ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFrameHeight() - 15.0f * em) * 0.5f);
			bool showExtras = ReplayExtras::IsWindowVisible();
			if (LabUi::Switch("##replay_extras", &showExtras, 28.0f / 34.0f))
				ReplayExtras::SetWindowVisible(showExtras);
			LabUi::ItemTip(L("A small window that appears over a replay with these same rewind, takeover and capture controls, so you do not have to open this menu while watching.").c_str());
		}

		ImGui::BeginDisabled(mode == ReplayExtras::Mode::Takeover);
		Anchor(Replays_Rewind);
		ReplayExtras::DrawRewindBody(container, "menu", true);

		if (mode != ReplayExtras::Mode::Takeover && mode != ReplayExtras::Mode::Capture)
		{
			Anchor(Replays_Takeover);
			ReplayExtras::DrawTakeoverBody(container, "menu", true);
			Describe(L("play it out yourself from here"));
		}
		if (mode != ReplayExtras::Mode::Capture)
		{
			Anchor(Replays_Capture);
			ReplayExtras::DrawCaptureBody(container, "menu", true);
			Describe(L("one side's inputs to a playback file"));
		}
		ImGui::EndDisabled();
		LabUi::EndCard();
	}
}
