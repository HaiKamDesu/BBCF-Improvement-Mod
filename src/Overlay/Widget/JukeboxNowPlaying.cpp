#include "JukeboxNowPlaying.h"

#include "Audio/JukeboxPlayer.h"
#include "Audio/MusicCatalog.h"
#include "Audio/MusicManager.h"
#include "Audio/MusicShare.h"
#include "Audio/RebellionIII.h"
#include "Core/HotkeyManager.h"
#include "Overlay/Window/PartyLeavePrompt.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/PictureTiming.h"
#include "Overlay/Window/JukeboxWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/WindowContainer/WindowType.h"
#include "Overlay/WindowManager.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace JukeboxUi
{
using namespace JukeboxLibrary;

int PanelOf(const Cd* cd)
{
	if (cd && cd->catalogIndex >= 0)
		return cd->catalogIndex;
	static int autoPanel = -2;
	if (autoPanel == -2)
		autoPanel = MusicCatalog::FindById(0x200);
	return autoPanel;
}

bool DrawCdArt(ImDrawList* draw, const Cd* cd, const ImVec2& min, const ImVec2& max)
{
	if (cd && cd->shared && MusicShare::DrawArt(draw, cd->key.substr(7), min, max))
	{
		if (!cd->exists) draw->AddRectFilled(min, max, IM_COL32(0, 0, 0, 150), 4.0f * LabUi::Em());
		return true;
	}
	const int panel = PanelOf(cd);
	bool drawn = false;
	if (cd && DrawArt(draw, cd->key, min, max))
		drawn = true;   // the CD's own picture (Audio/CdArt)
	else if (panel >= 0)
		drawn = MusicCatalog::DrawArt(draw, panel, min, max);
	else
		draw->AddRectFilled(min, max, LabUi::Field(), 4.0f * LabUi::Em());
	if (cd && !cd->exists)
		draw->AddRectFilled(min, max, IM_COL32(0, 0, 0, 150), 4.0f * LabUi::Em());
	return drawn;
}

bool DrawCdArtAsShared(ImDrawList* draw, const Cd* cd, const ImVec2& min, const ImVec2& max)
{
	// A game CD while this side listens along: the party owner's picture, or the game's own when
	// the owner has none (or it is still on its way) - never this side's own, which nobody else
	// sees. CssCdArt's rule. Every game CD, not only the battle songs: the menu, lobby and
	// character select songs have no music panel (catalogIndex -1), and they fell through to
	// this side's own picture (an owner's Online Lobby picture showed as the listener's own).
	if (cd && !cd->mine && !cd->shared && cd->key.rfind("ost:", 0) == 0)
	{
		const int state = MusicShare::PartyArtState(cd->key);
		if (state == 2 && MusicShare::DrawPartyArt(draw, cd->key, min, max))
			return true;
		if (state != 0)
		{
			// The game's: what DrawCdArt draws for a CD with no picture of its own.
			const int panel = PanelOf(cd);
			if (panel >= 0)
				return MusicCatalog::DrawArt(draw, panel, min, max);
			draw->AddRectFilled(min, max, LabUi::Field(), 4.0f * LabUi::Em());
			return false;
		}
	}
	return DrawCdArt(draw, cd, min, max);
}

namespace
{
	// `s.key` is a game song: what was in its place when the game loaded it (not what has been
	// asked for since), with that CD's own length. `s.played` comes in unwrapped.
	void StandIn(NowState& s)
	{
		const std::string held = LoadedInsteadOf(s.key);
		if (!held.empty())
		{
			int via = -1;
			const std::string asked = PlaysInsteadOf(s.key, &via);
			s.random = asked == kRandomKey || (via >= 0 && Playlists()[via].order == Order::Shuffle);
			s.inPlaceOf = s.key;
			s.key = held;
			const double length = JukeboxPlayer::PacLength(PacPathOf(held));
			if (length > 0.0)
				s.length = length;
		}
	}

	// Rebellion III plays from Rebellion II's entry under Rebellion II's cue, so the game's own
	// song reads as Rebellion II. While III is this match's song (this side's pick, or the
	// deciding side's online, or a III replay) that song is III (Kam 12-18: the other player
	// picked III and this side said "now playing Rebellion II"). True when it was.
	bool AsRebellionIII(NowState& s)
	{
		if (s.key != "ost:000_btl_rg" || !RebellionIII::Effective())
			return false;
		s.key = "ost:RebellionIII";
		return true;
	}

	void Wrap(NowState& s)
	{
		if (s.length > 0.0)
			s.played = std::fmod(s.played, s.length);
	}
}

NowState NowPlayingState()
{
	NowState s;
	MusicManager& mm = GetMusicManager();
	if (PlayerActive())
	{
		s.player = true;
		s.key = JukeboxPlayer::CurrentKey();
		s.played = JukeboxPlayer::PositionSeconds();
		s.length = JukeboxPlayer::DurationSeconds();
		return s;
	}
	if (!mm.IsInMatch())
	{
		// The menus: the song the game's own player has on (its cue name is the song's file
		// name, which a replacement keeps).
		std::string cue;
		if (JukeboxPlayer::CurrentGameSong(cue, s.played, s.length))
		{
			s.key = "ost:" + cue;
			if (!AsRebellionIII(s))
				StandIn(s);
			Wrap(s);
		}
		return s;
	}
	// An astral finish or Bang's short theme plays over the match's song in a slot of its own:
	// that is what is heard (Kam 2026-12-15: astrals never showed as playing).
	{
		std::string cue;
		// Played per player online: the performer's song, written into the buffer the cue plays
		// from. Its cue name says only which theme it is; resolving that here named this side's
		// own replacement while the opponent's Bang performed (Kam 2026-12-20).
		MusicShare::OverlayNow ov;
		if (MusicShare::OverlayPlaying(ov) && JukeboxPlayer::OverlayGameSong(cue, s.played, s.length))
		{
			s.overlay = true;
			s.key = ov.key;
			s.title = ov.title;
			s.by = ov.fromName;
			if (ov.length > 0.0) s.length = ov.length;
			if (s.length > 0.0) s.played = (std::min)(s.played, s.length);   // an overlay song does not loop
			return s;
		}
		if (!mm.IsControllingBgm() && JukeboxPlayer::OverlayGameSong(cue, s.played, s.length))
		{
			s.key = "ost:" + cue;
			StandIn(s);
			Wrap(s);
			return s;
		}
	}
	const int id = mm.GetCurrentTrackId();
	s.key = id >= 0 ? CdOfTrackId(id) : std::string();
	// The game's own pick: its clock, from its player (the mod's numbers are for the songs it
	// plays itself), and whatever stands in its place.
	std::string cue;
	if (!mm.IsControllingBgm() && JukeboxPlayer::CurrentGameSong(cue, s.played, s.length))
	{
		if (!s.key.empty() && s.key.rfind("ost:", 0) == 0 && !AsRebellionIII(s))
			StandIn(s);
		Wrap(s);
		return s;
	}
	if (!s.key.empty() && s.key.rfind("ost:", 0) == 0 && !mm.IsControllingBgm() && !AsRebellionIII(s))
		StandIn(s);
	const int length = mm.GetCurrentTrackDurationFrames();
	const int played = mm.GetSongPlaybackFrames();
	s.length = length / 60.0;
	s.played = (length > 0 ? played % length : played) / 60.0;
	return s;
}

std::string Time(double seconds)
{
	const int s = (std::max)(0, (int)seconds);
	char text[16];
	sprintf_s(text, "%d:%02d", s / 60, s % 60);
	return text;
}

void ProgressBar(const NowState& s, bool active, float width, float height)
{
	const float em = LabUi::Em();
	const std::string time = active && s.length > 0.0 ? Time(s.played) + " / " + Time(s.length) : std::string();
	const float timeW = ImGui::CalcTextSize("00:00 / 00:00").x;
	const ImVec2 b = ImGui::GetCursorScreenPos();
	const float barW = (std::max)(20.0f * em, width - timeW - 8.0f * em), bh = 5.0f * em;
	const float by = b.y + (height - bh) * 0.5f;
	ImDrawList* draw = ImGui::GetWindowDrawList();
	draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + barW, by + bh), LabUi::Field(), bh);
	if (active && s.length > 0.0)
		draw->AddRectFilled(ImVec2(b.x, by), ImVec2(b.x + barW * (float)((std::min)(s.played, s.length) / s.length), by + bh), LabUi::Accent(), bh);
	if (!time.empty())
	{
		const ImVec2 ts = ImGui::CalcTextSize(time.c_str());
		draw->AddText(ImVec2(b.x + width - ts.x, b.y + (height - ts.y) * 0.5f), LabUi::Faint(), time.c_str());
	}
	ImGui::Dummy(ImVec2(width, height));
}

namespace
{
	std::string Key(HotkeyManager::Action h)
	{
		return HotkeyManager::DisplayString(HotkeyManager::GetBinding(h));
	}

	std::string TitleOf(const std::string& key)
	{
		const Cd* cd = FindCd(key);
		return cd ? cd->title : key;
	}
}

void NowPlaying(const char* id, bool openJukebox, float height, bool pin)
{
	const float em = LabUi::Em();
	MusicManager& mm = GetMusicManager();
	const NowState now = NowPlayingState();
	const Cd* cd = now.key.empty() ? nullptr : FindCd(now.key);
	const bool inMatch = mm.IsInMatch();
	const int playlist = PlayingPlaylist();
	ImGui::PushID(id);

	const float lineH0 = ImGui::GetTextLineHeight();
	const float total = ImGui::GetContentRegionAvail().x;
	// Narrow (the in-game window): a smaller picture, no "NOW PLAYING" label.
	const bool compact = total < 430.0f * em;
	const int lines = compact ? 2 : 3;
	const float h = (std::max)(height > 0.0f ? height : (compact ? 40.0f : 56.0f) * em, 2.0f * em + (lineH0 + 2.0f * em) * lines + lineH0 + 4.0f * em);
	const float artW = h * 2.0f, gap = (compact ? 8.0f : 12.0f) * em;
	const float openW = openJukebox ? h : 0.0f;
	const ImVec2 p = ImGui::GetCursorScreenPos();
	ImDrawList* draw = ImGui::GetWindowDrawList();
	const bool artShown = DrawCdArtAsShared(draw, cd, p, ImVec2(p.x + artW, p.y + h));
	// Nothing to wait for when no CD is playing (the plain panel is the picture then).
	static PictureTiming::Slot s_artTiming;
	if (cd)
		PictureTiming::Drawn(s_artTiming, "Now playing CD", artShown);

	// The buttons, right-aligned on the title's band.
	const float side = ImGui::GetFrameHeight();
	struct Btn { const char* id; LabUi::Icon icon; ImU32 colour; std::string tip; int action; };
	std::vector<Btn> buttons;
	if (playlist >= 0)
	{
		buttons.push_back({ "##np_next", LabUi::Icon_Step, LabUi::Text(), FormatText(L("Next song (%s)").c_str(), Key(HotkeyManager::Hotkey_JukeboxNextTrack).c_str()), 1 });
		const bool shuffled = Playlists()[playlist].order == Order::Shuffle;
		buttons.push_back({ "##np_shuffle", LabUi::Icon_Swap, shuffled ? LabUi::Accent() : LabUi::Soft(),
			FormatText(shuffled ? L("\"%s\" plays shuffled. Click for in order.").c_str() : L("\"%s\" plays in order. Click to shuffle.").c_str(),
				Playlists()[playlist].name.c_str()), 2 });
	}
	const bool repeat = mm.IsRepeatSingle();
	if (inMatch)
		buttons.push_back({ "##np_repeat", LabUi::Icon_Refresh, repeat ? LabUi::Accent() : LabUi::Soft(),
			repeat ? L("Repeating the song that plays. Click to stop repeating.") : L("Repeat the song that plays instead of moving on."), 3 });
	const bool paused = JukeboxPlayer::IsPaused();
	if (!now.key.empty())
		buttons.insert(buttons.begin(), Btn{ "##np_pause", paused ? LabUi::Icon_Play : LabUi::Icon_Pause, LabUi::Good(), paused ? L("Resume") : L("Pause"), 5 });
	if (now.player)
		buttons.push_back({ "##np_stop", LabUi::Icon_Stop, LabUi::Text(), L("Stop: the game's own music comes back."), 4 });
	if (pin)
		buttons.push_back({ "##np_pin", LabUi::Icon_Pin, Ui().pinned ? LabUi::Accent() : LabUi::Soft(),
			Ui().pinned ? L("Pinned to the bottom of the menu. Click to unpin.") : L("Pin to the bottom of the menu: Now playing stays there on every page."), 6 });
	const float buttonsW = buttons.empty() ? 0.0f : buttons.size() * side + (buttons.size() - 1) * 6.0f * em;

	const float x0 = p.x + artW + gap;
	const float right = p.x + total - (openJukebox ? openW + gap : 0.0f);
	const float textW = (std::max)(40.0f * em, right - x0 - buttonsW - 8.0f * em);
	const float lineH = ImGui::GetTextLineHeight();
	// Title and what it is.
	std::string title, sub;
	if (now.key.empty() && now.overlay)
	{
		// The other player's song, fetched for this match only: not a CD here.
		title = now.title;
		if (!now.by.empty()) sub = FormatText(L("shared by %s").c_str(), now.by.c_str());
	}
	else if (now.key.empty())
	{
		title = L("Nothing playing.");
		sub = inMatch ? std::string() : L("Double-click a CD in the Jukebox to play it here.");
	}
	else
	{
		title = cd ? cd->title : now.key;
		sub = cd && cd->mine ? L("your song") : L("from the soundtrack");
		if (cd && cd->shared)
		{
			std::string from;
			for (const MusicShare::Song& song : MusicShare::Songs())
				if ("shared:" + song.hash == cd->key) from = song.fromName;
			sub = FormatText(L("shared by %s").c_str(), from.c_str());
		}
		if (!now.inPlaceOf.empty())
			sub += " - " + FormatText((now.random ? L("random pick in place of %s") : L("in place of %s")).c_str(), TitleOf(now.inPlaceOf).c_str());
		if (playlist >= 0)
			sub += " - " + FormatText(L("playlist \"%s\"").c_str(), Playlists()[playlist].name.c_str());
		// Its own volume, when it is not the original's (set in its options in the Jukebox).
		if (cd && HasVolume(cd->key))
		{
			const float db = CdVolumeDb(*cd);
			if (std::fabs(db) >= 0.05f)
			{
				char text[32];
				_snprintf_s(text, _TRUNCATE, "%+.1f dB", db);
				sub += " - " + FormatText(L("volume %s").c_str(), text);
			}
		}
		// Online, the other side picking: whether this is what they hear.
		const MusicShare::Status share = MusicShare::GetStatus();
		if (share.online && !share.deciding && share.deciderId && share.deciderPlaying && MusicShare::ListenAlongOn())
			sub += " - " + (share.synced ? FormatText(L("with %s").c_str(), share.deciderName.c_str())
				: share.leftByChoice ? FormatText(L("you left %s's listening party").c_str(), share.deciderName.c_str()) : L("not synced"));
		else if (now.player && JukeboxPlayer::IsLoading())
			sub += " - " + L("loading...");
	}
	const float textTop = p.y + 2.0f * em;
	// Lines too long for the room end in "..."; hovering one shows all of it. Nothing here
	// takes more room than it is given, so a narrow window never grows to fit a long name.
	float ty = textTop;
	if (!compact)
	{
		LabUi::TextEllipsis(draw, ImVec2(x0, ty), x0 + textW, L("NOW PLAYING").c_str(), LabUi::Faint());
		ty += lineH + 2.0f * em;
	}
	auto line = [&](const std::string& text, float y, ImU32 colour) {
		LabUi::TextEllipsis(draw, ImVec2(x0, y), x0 + textW, text.c_str(), colour);
		if (ImGui::CalcTextSize(text.c_str()).x > textW && ImGui::IsMouseHoveringRect(ImVec2(x0, y), ImVec2(x0 + textW, y + lineH))
				&& ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
			ImGui::SetTooltip("%s", text.c_str());
	};
	line(title, ty, LabUi::Text());
	if (!sub.empty())
		line(sub, ty + lineH + 2.0f * em, LabUi::Faint());
	float bx = right - buttonsW;
	for (const Btn& b : buttons)
	{
		ImGui::SetCursorScreenPos(ImVec2(bx, textTop));
		if (LabUi::IconButton(b.id, b.icon, side, b.colour, b.tip.c_str()))
		{
			switch (b.action)
			{
			case 1: PartyLeavePrompt::Next(); break;   // in someone's party: asks first (leaving it)
			case 2: SetOrder(playlist, Playlists()[playlist].order == Order::Shuffle ? Order::InOrder : Order::Shuffle); break;
			case 3: mm.SetRepeatSingle(!repeat); mm.SavePreferences(); break;
			case 4: PartyLeavePrompt::Stop(); break;
			case 5: JukeboxPlayer::SetPaused(!paused); break;
			case 6: Ui().pinned = !Ui().pinned; SaveSoon(); break;
			}
		}
		bx += side + 6.0f * em;
	}
	// The progress bar, under the text and the buttons, to the right edge.
	const float barH = lineH + 4.0f * em;
	ImGui::SetCursorScreenPos(ImVec2(x0, (std::max)(p.y + h - barH, textTop + (lineH + 2.0f * em) * lines)));
	ProgressBar(now, !now.key.empty(), right - x0, barH);

	if (openJukebox)
	{
		ImGui::SetCursorScreenPos(ImVec2(p.x + total - openW, p.y));
		IWindow* jukebox = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Jukebox);
		if (LabUi::IconButton("##np_open", LabUi::Icon_Note, openW, LabUi::Accent(),
				FormatText(L("Open the Jukebox (%s): every song, playlist and replacement.").c_str(), Key(HotkeyManager::Hotkey_ToggleJukebox).c_str()).c_str())
			&& jukebox)
			OpenJukebox(false);
	}
	ImGui::SetCursorScreenPos(p);
	ImGui::Dummy(ImVec2(total, h));
	ImGui::PopID();
}

void OpenJukebox(bool pickForCss)
{
	IWindow* jukebox = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Jukebox);
	if (!jukebox)
		return;
	JukeboxWindow::SetPickMode(pickForCss);
	jukebox->Open();
}
}
