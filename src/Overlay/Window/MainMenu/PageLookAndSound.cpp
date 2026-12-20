#include "MainMenuPages.h"

#include "Audio/MusicManager.h"
#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Audio/JukeboxLibrary.h"
#include "Overlay/Window/PaletteEditorWindow.h"
#include "Overlay/Window/PalettesConfigWindow.h"

#include "imgui.h"

// Look & Sound in the redesigned look (2026-12-13): a Palettes card (your palette and theirs as
// two cards, Reload and the palette manager in its header) and a Music card with the two windows
// as tiles.
namespace MainMenu
{
	void DrawLookAndSoundPage(const PageContext& ctx)
	{
		LabUi::Scope look;
		const float em = LabUi::Em();
		PaletteEditorWindow* editor = ctx.container->GetWindow<PaletteEditorWindow>(WindowType_PaletteEditor);

		Anchor(Look_Palettes);
		LabUi::BeginCard("##palettes");
		LabUi::CardTitle(L("Palettes").c_str(), isInMatch() ? nullptr : L("pick one in a match").c_str());
		{
			const std::string reload = L("Reload");
			const std::string manage = L("Manage palettes");
			const float reloadW = 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(reload.c_str()).x + 10.0f * em;
			const float manageW = 10.0f * em + 16.0f * em + 6.0f * em + ImGui::CalcTextSize(manage.c_str()).x + 10.0f * em;
			LabUi::SameLineRight(reloadW + 6.0f * em + manageW);
			if (LabUi::IconTextButton("##reload_palettes", LabUi::Icon_Refresh, reload.c_str()))
			{
				g_interfaces.pPaletteManager->EnsurePalettesReady();
				g_interfaces.pPaletteManager->ReloadAllPalettes();
			}
			LabUi::ItemTip(L("Rescan the palette files on disk.").c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
			if (LabUi::IconTextButton("##manage_palettes", LabUi::Icon_Grid, manage.c_str()) && ctx.palettesConfigWindow)
			{
				ctx.palettesConfigWindow->Open();
			}
			LabUi::ItemTip(L("Manage the palette files on disk: which colour each one replaces, importing, exporting, editing, making new ones, and blocked palettes.").c_str());
		}
		if (isInMatch())
		{
			editor->SetMenuLook(true);
			editor->ShowAllPaletteSelections("Main");
			editor->SetMenuLook(false);
		}
		if (ctx.palettesConfigWindow)
		{
			ctx.palettesConfigWindow->DrawModal();
		}
		LabUi::EndCard();

		// One door: the Jukebox is every music control since 2026-12-14 (it took in Music
		// Replacement): your songs, the soundtrack, playlists and what plays in place of what.
		Anchor(Look_Music);
		LabUi::BeginCard("##music");
		LabUi::CardTitle(L("Music").c_str());
		// The Now playing control's big button opens the Jukebox (the old tile above it went).
		// Pinned, it lives at the bottom of the menu instead (MainWindow), on every page.
		if (JukeboxLibrary::Ui().pinned)
		{
			LabUi::Hint(L("Now playing is pinned to the bottom of the menu.").c_str());
			ImGui::SameLine();
			if (LabUi::Button(L("Unpin").c_str()))
			{
				JukeboxLibrary::Ui().pinned = false;
				JukeboxLibrary::SaveSoon();
			}
		}
		else
			JukeboxUi::NowPlaying("menu_now", true, 0.0f, true);
		LabUi::EndCard();
	}
}
