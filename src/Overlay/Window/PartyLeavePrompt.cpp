#include "PartyLeavePrompt.h"

#include "Audio/JukeboxLibrary.h"
#include "Audio/JukeboxPlayer.h"
#include "Audio/MusicManager.h"
#include "Audio/MusicShare.h"
#include "Core/HotkeyManager.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/LabUi.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

namespace PartyLeavePrompt
{
namespace
{
	enum class What { Next, Stop, Cd, Playlist };
	constexpr ULONGLONG kPressAgainMs = 3000;
	const char* kId = "##party_leave";

	bool g_open = false;          // the question is up (or opens this frame)
	What g_what = What::Next;
	std::string g_key;            // What::Cd
	int g_playlist = -1;          // What::Playlist
	bool g_byHotkey = false;      // opened by the Next hotkey: pressing it again answers
	ULONGLONG g_armedUntil = 0;   // in a match: a second Next press before this leaves

	const char* Name(What w)
	{
		switch (w)
		{
		case What::Next: return "next";
		case What::Stop: return "stop";
		case What::Cd: return "play a CD";
		default: return "play a playlist";
		}
	}

	std::string HotkeyName()
	{
		return HotkeyManager::DisplayString(HotkeyManager::GetBinding(HotkeyManager::Hotkey_JukeboxNextTrack));
	}

	// Whether the action would change the song here (only then is it leaving): Next does nothing
	// out of a match with nothing of the Jukebox's playing (MusicManager::PlayNextTrack).
	bool Changes(What w)
	{
		if (w == What::Next) return GetMusicManager().IsInMatch() || JukeboxLibrary::PlayerActive();
		if (w == What::Stop) return JukeboxLibrary::PlayerActive();
		return true;
	}

	bool NeedsAsking(What w)
	{
		if (w == What::Cd || w == What::Playlist) return MusicShare::ShouldAskBeforePlaying();   // also the way to ask the owner
		return MusicShare::InParty() && Changes(w);
	}

	void Run(What w, bool leave)
	{
		if (leave) MusicShare::LeaveParty(w == What::Next ? "next" : w == What::Stop ? "stop" : "played something just for this side");
		switch (w)
		{
		case What::Next: JukeboxLibrary::Next(); break;
		case What::Stop: JukeboxLibrary::PlayerStop(); break;
		case What::Cd: JukeboxLibrary::PlayCd(g_key); break;
		case What::Playlist: JukeboxLibrary::PlayPlaylist(g_playlist); break;
		}
	}

	void Ask(What w, const std::string& key, int playlist, bool byHotkey)
	{
		g_what = w;
		g_key = key;
		g_playlist = playlist;
		g_byHotkey = byHotkey;
		g_open = true;
		LOG(1, "[PartyLeave] asking before leaving %s's listening party: %s%s%s\n", MusicShare::OwnerName().c_str(), Name(w),
			key.empty() ? "" : " ", key.c_str());
	}

	// 1: do it just for this side (leave), 0: cancel, 2: ask the owner (a CD).
	void Answer(int choice)
	{
		if (!g_open) return;
		g_open = false;
		LOG(1, "[PartyLeave] answer: %s\n", choice == 1 ? "leave and do it" : choice == 2 ? "ask the owner" : "cancel");
		if (choice == 1) Run(g_what, true);
		else if (choice == 2 && g_what == What::Cd) MusicShare::Suggest(g_key);
	}

	void Request(What w, const std::string& key, int playlist)
	{
		if (!NeedsAsking(w))
		{
			g_key = key;
			g_playlist = playlist;
			Run(w, false);
			return;
		}
		Ask(w, key, playlist, false);
	}

	void RegisterDevCommands()
	{
		static bool s_done = false;
		if (s_done || !TestLink::TestCopy())
			return;
		s_done = true;
		// Exactly what the hotkey runs; the buttons' paths; an answer to the question.
		TestLink::RegisterCommand("jukebox.next", [](const std::string&) { NextHotkey(); });
		TestLink::RegisterCommand("jukebox.nextbutton", [](const std::string&) { Next(); });
		TestLink::RegisterCommand("jukebox.stopbutton", [](const std::string&) { Stop(); });
		TestLink::RegisterCommand("jukebox.playbutton", [](const std::string& key) { PlayCd(key); });   // a CD's Play in the Jukebox
		TestLink::RegisterCommand("share.leaveconfirm", [](const std::string& a) {
			if (!g_open) { LOG(1, "[PartyLeave] share.leaveconfirm: no question open\n"); return; }
			Answer(a == "ask" ? 2 : a == "0" ? 0 : 1);
		});
	}
}

void NextHotkey()
{
	if (g_open && g_what == What::Next)
	{
		Answer(1);   // the hotkey again: skip it just for me
		return;
	}
	if (!NeedsAsking(What::Next))
	{
		g_armedUntil = 0;
		JukeboxLibrary::Next();
		return;
	}
	// In a match with nothing of the overlay using the mouse: no modal over the fight.
	if (GetMusicManager().IsInMatch() && !ImGui::GetIO().MouseDrawCursor)
	{
		const ULONGLONG now = GetTickCount64();
		if (g_armedUntil && now < g_armedUntil)
		{
			g_armedUntil = 0;
			LOG(1, "[PartyLeave] next pressed again within %u ms in a match: leaving\n", (unsigned)kPressAgainMs);
			Run(What::Next, true);
			return;
		}
		g_armedUntil = now + kPressAgainMs;
		LOG(1, "[PartyLeave] next in a match while listening along: press again within %u ms to leave\n", (unsigned)kPressAgainMs);
		MusicShare::Notify(FormatText(L("Press %s again to leave %s's listening party and skip this song.").c_str(), HotkeyName().c_str(),
			MusicShare::OwnerName().c_str()), false);
		return;
	}
	Ask(What::Next, std::string(), -1, true);
}

void Next() { Request(What::Next, std::string(), -1); }
void Stop() { Request(What::Stop, std::string(), -1); }
void PlayCd(const std::string& key) { Request(What::Cd, key, -1); }
void PlayPlaylist(int index) { Request(What::Playlist, std::string(), index); }

bool PromptOpen() { return g_open; }
bool MutesGame() { return g_open && !GetMusicManager().IsInMatch(); }

void Draw()
{
	RegisterDevCommands();
	const ImGuiID id = ImGui::GetID(kId);
	const bool shown = ImGui::IsPopupOpen(id, ImGuiPopupFlags_AnyPopupLevel);
	if (!g_open && !shown)
		return;
	// Nothing left to leave (the party ended, or this side decides now): the question goes.
	if (g_open && !NeedsAsking(g_what))
	{
		LOG(1, "[PartyLeave] the question is gone: not in a listening party any more\n");
		g_open = false;
	}
	if (g_open && !shown)
		ImGui::OpenPopup(kId);

	ImGuiIO& io = ImGui::GetIO();
	if (g_open) io.MouseDrawCursor = true;   // the question needs a pointer even with every window closed
	LabUi::Scope look;
	const float em = LabUi::Em();
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	bg.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_PopupBg, bg);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	const bool open = ImGui::BeginPopupModal(kId, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleVar();
	ImGui::PopStyleColor();
	if (!open)
		return;
	if (!g_open)
	{
		ImGui::CloseCurrentPopup();
		ImGui::EndPopup();
		return;
	}

	const std::string owner = MusicShare::OwnerName();
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420.0f * em);
	ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Gold()), "%s", FormatText(L("%s picks the music in this listening party").c_str(), owner.c_str()).c_str());
	ImGui::Spacing();
	const JukeboxLibrary::Cd* cd = g_what == What::Cd ? JukeboxLibrary::FindCd(g_key) : nullptr;
	if (g_what == What::Cd || g_what == What::Playlist)
	{
		const auto& lists = JukeboxLibrary::Playlists();
		const std::string what = cd ? "\"" + cd->title + "\"" : g_playlist >= 0 && g_playlist < (int)lists.size()
			? FormatText(L("the playlist \"%s\"").c_str(), lists[g_playlist].name.c_str()) : std::string("-");
		// Already out of the party (left it, or chose another song): nothing more to leave.
		const std::string text = MusicShare::InParty()
			? L("You are listening along with %s. Playing %s yourself means only you hear it, and you stop listening along.")
			: L("You left %s's listening party. Playing %s yourself means only you hear it, until you press Listen along.");
		ImGui::TextUnformatted(FormatText(text.c_str(), owner.c_str(), what.c_str()).c_str());
	}
	else if (g_what == What::Next)
		ImGui::TextUnformatted(FormatText(L("You are listening along with %s. Skipping this song means you leave the listening party: only you hear what plays next, until you press Listen along.").c_str(),
			owner.c_str()).c_str());
	else
		ImGui::TextUnformatted(FormatText(L("You are listening along with %s. Stopping the music means you leave the listening party: you hear your game's own music, until you press Listen along.").c_str(),
			owner.c_str()).c_str());
	ImGui::PopTextWrapPos();
	ImGui::Spacing();

	int choice = -1;
	if (g_what == What::Cd || g_what == What::Playlist)
	{
		const bool dj = MusicShare::IAmDj();
		const bool canAsk = cd && MusicShare::CanSuggestCd(g_key);
		if (MusicShare::IAmListenOnly())
			ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s",
				FormatText(L("%s set you to listen only in this party, so you cannot ask for songs.").c_str(), owner.c_str()).c_str());
		if (canAsk)
		{
			if (LabUi::Button((dj ? L("Play it for everyone") : FormatText(L("Ask %s to play it").c_str(), owner.c_str())).c_str(), true))
				choice = 2;
			LabUi::ItemTip(dj ? L("You are a DJ in this party: it plays for everyone, sent from here.").c_str()
				: FormatText(L("%s gets a request to play it or not. If they do, everyone hears it in moments: you send it to whoever lacks it.").c_str(), owner.c_str()).c_str());
			ImGui::SameLine(0.0f, 6.0f * em);
		}
		if (LabUi::Button(L("Play it just for me").c_str()))
			choice = 1;
	}
	else
	{
		if (LabUi::Button((g_what == What::Next ? L("Skip it just for me") : L("Stop it just for me")).c_str(), true))
			choice = 1;
		LabUi::ItemTip(L("You leave the listening party. Listen along (in the Jukebox) brings you back.").c_str());
	}
	ImGui::SameLine(0.0f, 6.0f * em);
	if (LabUi::Button(L("Cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape))
		choice = 0;
	if (g_what == What::Next && g_byHotkey)
		ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LabUi::Faint()), "%s", FormatText(L("Or press %s again to skip it just for you.").c_str(), HotkeyName().c_str()).c_str());
	if (choice >= 0)
	{
		Answer(choice);
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
}
}
