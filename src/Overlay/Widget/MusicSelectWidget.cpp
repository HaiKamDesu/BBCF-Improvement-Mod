#include "MusicSelectWidget.h"

#include "Audio/JukeboxLibrary.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicShare.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Overlay/imgui_utils.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"

#include <Windows.h>

#include <string>

namespace
{
	// The Jukebox's CD for a music-menu song (the game's own CD with that panel), null when
	// there is none (the Jukebox not loaded yet).
	const JukeboxLibrary::Cd* CdOf(int i)
	{
		if (i < 0 || !JukeboxLibrary::IsInitialized())
			return nullptr;
		const int id = MusicCatalog::Get(i).id;
		if (id == 0x100) return JukeboxLibrary::FindCd(JukeboxLibrary::kRandomKey);
		if (id == 0x200) return JukeboxLibrary::FindCd(JukeboxLibrary::kAutoKey);
		for (const JukeboxLibrary::Cd& cd : JukeboxLibrary::Cds())
			if (!cd.mine && !cd.shared && cd.catalogIndex == i)
				return &cd;
		return nullptr;
	}

	std::string Title(int i, const JukeboxLibrary::Cd* cd)
	{
		if (cd) return cd->title;   // the user's own name for it, like the Jukebox shows
		return i >= 0 ? MusicCatalog::Get(i).title : L("Unknown song");
	}

	// What plays in its place, and whether the save has it: under the title.
	std::string Tags(int i, const JukeboxLibrary::Cd* cd)
	{
		if (i < 0)
			return std::string();
		std::string tags;
		int via = -1;
		const std::string instead = cd ? JukeboxLibrary::PlaysInsteadOf(cd->key, &via) : std::string();
		if (!instead.empty() && via >= 0 && via < (int)JukeboxLibrary::Playlists().size())
			tags = FormatText(L("playlist \"%s\" plays instead").c_str(), JukeboxLibrary::Playlists()[via].name.c_str());
		else if (!instead.empty())
		{
			const JukeboxLibrary::Cd* with = JukeboxLibrary::FindCd(instead);
			tags = FormatText(L("replaced with %s").c_str(), with ? with->title.c_str() : instead.c_str());
		}
		else
		{
			const std::string replaced = MusicCatalog::ReplacedWith(i);
			if (!replaced.empty())
				tags = FormatText(L("replaced with %s").c_str(), replaced.c_str());
		}
		if (MusicCatalog::IsLocked(i))
			tags += (tags.empty() ? "" : "  -  ") + L("not unlocked on this save");
		return tags;
	}

	// The picture, as the Jukebox draws the CD (or the bare panel without one).
	void Picture(int i, const JukeboxLibrary::Cd* cd, const ImVec2& pos, const ImVec2& size)
	{
		ImDrawList* draw = ImGui::GetWindowDrawList();
		const ImVec2 corner(pos.x + size.x, pos.y + size.y);
		if (cd)
			JukeboxUi::DrawCdArtAsShared(draw, cd, pos, corner);   // the user's own picture (the owner's, listening along)
		else if (i >= 0)
			MusicCatalog::DrawArt(draw, i, pos, corner);
		else
			draw->AddRectFilled(pos, corner, LabUi::Field(), 4.0f * LabUi::Em());
	}

	void FaintWrapped(const std::string& text)
	{
		if (text.empty())
			return;
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Faint()));
		ImGui::PushTextWrapPos(ImGui::GetWindowContentRegionMax().x);
		ImGui::TextWrapped("%s", text.c_str());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
}

bool MusicPickReady()
{
	return MusicCatalog::MenuReady() && g_gameVals.pGameState && *g_gameVals.pGameState == GameState_CharacterSelectionScreen;
}

void MusicSelectWidget()
{
	if (!MusicPickReady())
		return;

	const float em = LabUi::Em();
	const int current = MusicCatalog::FindById(MusicCatalog::SelectedId());
	const JukeboxLibrary::Cd* cd = CdOf(current);

	// The song character select will play: its CD and title. Changing it opens the Jukebox in
	// character select's pick mode (every CD, the stars, double-click to pick).
	const float artH = 44.0f * em;
	const ImVec2 size(artH * 2.0f, artH);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	if (ImGui::InvisibleButton("##music_current", size))
		JukeboxUi::OpenJukebox(true);
	Picture(current, cd, pos, size);
	if (ImGui::IsItemHovered())
		ImGui::SetTooltip("%s", L("Click to pick another song in the Jukebox.").c_str());

	ImGui::SameLine(0.0f, 10.0f * em);
	ImGui::BeginGroup();
	ImGui::TextUnformatted(Title(current, cd).c_str());
	FaintWrapped(Tags(current, cd));
	if (ImGui::Button(L("Change music...").c_str()))
		JukeboxUi::OpenJukebox(true);
	ImGui::HoverTooltip(L("Opens the Jukebox to pick the song character select will play: double-click one to pick it.").c_str());
	const int defaultTrack = MusicCatalog::DefaultTrack();
	const bool currentIsDefault = current >= 0 && MusicCatalog::Get(current).id == defaultTrack;
	ImGui::SameLine();
	if (LabUi::IconButton("##music_default", currentIsDefault ? LabUi::Icon_StarFilled : LabUi::Icon_Star,
			ImGui::GetFrameHeight(), currentIsDefault ? LabUi::Gold() : LabUi::Soft(), currentIsDefault
				? L("This is your default song: character select starts on it. Click to stop.").c_str()
				: L("Make this song the default: character select starts on it, so pressing confirm takes it.").c_str(),
			true, current < 0))
		MusicCatalog::SetDefaultTrack(currentIsDefault ? -1 : MusicCatalog::Get(current).id);
	const int defaultIdx = defaultTrack >= 0 ? MusicCatalog::FindById(defaultTrack) : -1;
	if (defaultIdx >= 0 && !currentIsDefault)
	{
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("%s", FormatText(L("default: %s").c_str(), MusicCatalog::Get(defaultIdx).title).c_str());
	}
	ImGui::EndGroup();
}

void MusicShownWidget(const char* note)
{
	if (!MusicCatalog::MenuReady())
		return;
	const float em = LabUi::Em();
	const int current = MusicCatalog::FindById(MusicCatalog::SelectedId());
	const JukeboxLibrary::Cd* cd = CdOf(current);
	const float artH = 44.0f * em;
	const ImVec2 size(artH * 2.0f, artH);
	const ImVec2 pos = ImGui::GetCursorScreenPos();
	ImGui::Dummy(size);
	Picture(current, cd, pos, size);
	ImGui::SameLine(0.0f, 10.0f * em);
	ImGui::BeginGroup();
	ImGui::TextUnformatted(Title(current, cd).c_str());
	if (note && note[0])
		FaintWrapped(note);
	ImGui::EndGroup();
}
