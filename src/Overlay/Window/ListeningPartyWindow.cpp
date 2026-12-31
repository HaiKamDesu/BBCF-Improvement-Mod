#include "ListeningPartyWindow.h"

#include "Audio/MusicShare.h"
#include "Core/Localization.h"
#include "Core/utils.h"
#include "Network/TestLink.h"
#include "Overlay/SteamAvatars.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Widget/SteamUserMenu.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

// The listening party window, reworked 2026-12-15 (Kam): its own window (the Jukebox's Party
// button), big rows with each player's role as a badge and what they are doing as icons (hover
// them), roles given only by the owner, and the roles given and the blocked players behind two
// buttons that open their lists (with "back to default" / "unblock" and a clear-all each).
namespace
{
	char g_blockSearch[64] = {};
	char g_roleSearch[64] = {};

	// "party.preview 1" (TestLink copies, Debug builds): a made-up party of four (this PC's
	// own Steam ID first), so the rows and their menus can be checked without being online.
	// Nothing is sent anywhere.
	bool g_preview = false;

	std::vector<MusicShare::Member> PreviewParty()
	{
		std::vector<MusicShare::Member> out;
		auto add = [&](uint64_t id, const char* name, int seat, bool me, bool deciding, MusicShare::Role role) {
			MusicShare::Member m;
			m.id = id; m.name = name; m.seat = seat; m.me = me; m.deciding = deciding;
			m.sharing = deciding; m.listening = !deciding; m.effective = role; m.playingNow = deciding;
			out.push_back(m);
		};
		const uint64_t self = SteamUserMenu::SelfId();
		add(self ? self : 76561197960265729ull, "Kam", 1, true, false, MusicShare::Role::Listener);
		add(76561197960265730ull, "Heythan", 0, false, true, MusicShare::Role::Listener);
		add(76561197960265731ull, "Molu", -1, false, false, MusicShare::Role::Dj);
		add(76561197960265732ull, "Tornillo", -1, false, false, MusicShare::Role::ListenOnly);
		return out;
	}

	bool Matches(const std::string& name, const char* filter)
	{
		if (!filter || !*filter) return true;
		std::string a = name, b = filter;
		std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) { return (char)std::tolower(c); });
		return a.find(b) != std::string::npos;
	}

	using MusicShare::Role;

	const char* RoleName(Role r)
	{
		return r == Role::Dj ? "DJ" : r == Role::ListenOnly ? "Listen only" : "Listen + Request";
	}

	ImU32 RoleColour(Role r)
	{
		return r == Role::Dj ? LabUi::Accent() : r == Role::ListenOnly ? LabUi::Faint() : LabUi::Soft();
	}

	const char* RoleTip(Role r)
	{
		return r == Role::Dj ? "DJ: what they play, everyone hears at once (no asking)."
			: r == Role::ListenOnly ? "Listen only: they hear the party's music but cannot ask for songs."
			: "Listen + Request: hears the party's music and can ask the owner for songs.";
	}

	// A pill with a word in it; returns its width. Hover shows `tip`.
	float Badge(ImDrawList* draw, const ImVec2& at, const char* text, ImU32 colour, const char* tip)
	{
		const float em = LabUi::Em();
		const ImVec2 ts = ImGui::CalcTextSize(text);
		const ImVec2 b(at.x + ts.x + 12.0f * em, at.y + ts.y + 4.0f * em);
		draw->AddRectFilled(at, b, LabUi::Field(), 9.0f * em);
		draw->AddRect(at, b, colour, 9.0f * em, 0, 1.2f);
		draw->AddText(ImVec2(at.x + 6.0f * em, at.y + 2.0f * em), colour, text);
		if (tip && ImGui::IsMouseHoveringRect(at, b) && ImGui::IsWindowHovered()) ImGui::SetTooltip("%s", tip);
		return b.x - at.x;
	}

	// An icon that says something about a player; hover for what.
	void StatusIcon(ImDrawList* draw, const ImVec2& center, LabUi::Icon icon, ImU32 colour, const char* tip)
	{
		const float s = 18.0f * LabUi::Em();
		LabUi::DrawIcon(draw, icon, center, s, colour);
		if (ImGui::IsMouseHoveringRect(ImVec2(center.x - s * 0.6f, center.y - s * 0.6f), ImVec2(center.x + s * 0.6f, center.y + s * 0.6f)) && ImGui::IsWindowHovered())
			ImGui::SetTooltip("%s", tip);
	}

	void RoleMenuItems(uint64_t id, const std::string& name, Role current)
	{
		for (Role r : { Role::Dj, Role::Listener, Role::ListenOnly })
			if (ImGui::MenuItem(FormatText(L("Set to: %s").c_str(), L(RoleName(r)).c_str()).c_str(), nullptr, current == r))
				MusicShare::SetRole(id, name, r);
	}

	// The roles this side has given (for when it owns the party), here or not.
	void DrawRolesPopup()
	{
		const float em = LabUi::Em();
		const std::vector<MusicShare::RoleEntry> roles = MusicShare::Roles();
		ImGui::TextUnformatted(L("Roles you give").c_str());
		ImGui::TextDisabled("%s", FormatText(L("Everyone else gets the default: %s.").c_str(), L(RoleName(MusicShare::DefaultRole())).c_str()).c_str());
		ImGui::Separator();
		if (roles.empty())
		{
			ImGui::TextDisabled("%s", L("Nobody yet. Give roles from the room list while you own the party.").c_str());
			return;
		}
		if (roles.size() > 8)
		{
			ImGui::SetNextItemWidth(240.0f * em);
			ImGui::InputTextWithHint("##role_search", L("Search").c_str(), g_roleSearch, sizeof(g_roleSearch));
		}
		ImGui::BeginChild("##roles_list", ImVec2(320.0f * em, (std::min)(300.0f * em, (float)roles.size() * ImGui::GetFrameHeightWithSpacing() + 6.0f)), ImGuiChildFlags_None);
		for (const MusicShare::RoleEntry& r : roles)
		{
			if (!Matches(r.name, g_roleSearch)) continue;
			ImGui::PushID((int)(r.id & 0x7FFFFFFF));
			const std::string label = r.name + "  -  " + L(RoleName(r.role));
			if (ImGui::Selectable(label.c_str()))
				ImGui::OpenPopup("##role_row");
			SteamUserMenu::Attach(r.id, r.name);
			if (ImGui::BeginPopup("##role_row"))
			{
				RoleMenuItems(r.id, r.name, r.role);
				ImGui::Separator();
				if (ImGui::MenuItem(L("Back to the default").c_str()))
					MusicShare::SetRole(r.id, r.name, Role::None);
				ImGui::EndPopup();
			}
			ImGui::PopID();
		}
		ImGui::EndChild();
		ImGui::Separator();
		if (ImGui::MenuItem(L("Clear every role (all back to the default)").c_str()))
			MusicShare::ClearRoles();
	}

	void DrawBlockedPopup()
	{
		const float em = LabUi::Em();
		const std::vector<MusicShare::Player> blocked = MusicShare::Blocked();
		ImGui::TextUnformatted(L("Blocked").c_str());
		ImGui::TextDisabled("%s", L("Their music is never used, they get none of yours, and their requests are ignored.").c_str());
		ImGui::Separator();
		if (blocked.empty())
		{
			ImGui::TextDisabled("%s", L("Nobody. Block someone from the room list or from a request.").c_str());
			return;
		}
		ImGui::SetNextItemWidth(260.0f * em);
		ImGui::InputTextWithHint("##block_search", L("Search blocked players").c_str(), g_blockSearch, sizeof(g_blockSearch));
		std::vector<const MusicShare::Player*> shown;
		for (const MusicShare::Player& p : blocked) if (Matches(p.name, g_blockSearch)) shown.push_back(&p);
		const float rowH = 30.0f * em;
		ImGui::BeginChild("##blocked_list", ImVec2(340.0f * em, (std::min)(320.0f * em, rowH * (float)shown.size() + 6.0f)), ImGuiChildFlags_None);
		ImGuiListClipper clip;   // thousands are fine: only the rows in view are drawn
		clip.Begin((int)shown.size(), rowH);
		while (clip.Step())
			for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i)
			{
				const MusicShare::Player& p = *shown[i];
				ImGui::PushID(i);
				const ImVec2 at = ImGui::GetCursorScreenPos();
				const bool pressed = ImGui::Selectable("##b", false, 0, ImVec2(0.0f, rowH - 4.0f));
				SteamUserMenu::Attach(p.id, p.name);
				ImDrawList* draw = ImGui::GetWindowDrawList();
				const float pic = rowH - 8.0f;
				SteamAvatars::Draw(draw, p.id, ImVec2(at.x + 2.0f, at.y + 2.0f), ImVec2(at.x + 2.0f + pic, at.y + 2.0f + pic));
				draw->AddText(ImVec2(at.x + pic + 10.0f * em, at.y + (rowH - 4.0f - ImGui::GetTextLineHeight()) * 0.5f), LabUi::Text(),
					p.name.empty() ? FormatText("%llu", (unsigned long long)p.id).c_str() : p.name.c_str());
				if (pressed) ImGui::OpenPopup("##block_row");
				if (ImGui::BeginPopup("##block_row"))
				{
					if (ImGui::MenuItem(L("Unblock").c_str())) MusicShare::Unblock(p.id);
					ImGui::EndPopup();
				}
				ImGui::PopID();
			}
		ImGui::EndChild();
		ImGui::Separator();
		if (ImGui::MenuItem(L("Unblock everyone").c_str()))
			MusicShare::UnblockAll();
	}

	void DrawSettingsPopup()
	{
		const float em = LabUi::Em();
		ImGui::TextUnformatted(L("Party settings").c_str());
		ImGui::TextDisabled("%s", L("Also in the mod's Settings, under Online > Listening party.").c_str());
		ImGui::Separator();
		bool share = MusicShare::SharingOn(), listen = MusicShare::ListenAlongOn();
		if (LabUi::OptionSwitch("##party_share", &share, L("Share my music").c_str(), nullptr,
				L("When you own the party, the others hear the CDs you play (your songs are sent to them). Off: they hear their own.").c_str()))
			MusicShare::SetSharingOn(share);
		if (LabUi::OptionSwitch("##party_listen", &listen, L("Listen along").c_str(), nullptr,
				L("When someone else owns the party, hear what they play. Their songs arrive in the background and stay in \"Shared with you\".").c_str()))
			MusicShare::SetListenAlongOn(listen);
		ImGui::Spacing();
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Default role").c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		const std::string a = L("Listen + Request"), b = L("Listen only");
		const char* labels[] = { a.c_str(), b.c_str() };
		int index = MusicShare::DefaultRole() == Role::ListenOnly ? 1 : 0;
		if (LabUi::Segment("##default_role", labels, 2, &index))
			MusicShare::SetDefaultRole(index == 1 ? Role::ListenOnly : Role::Listener);
		LabUi::ItemTip(L("What players can do in a party you own unless you gave them a role: Listen + Request can ask you for songs; Listen only cannot.").c_str());
	}
}

ListeningPartyWindow::ListeningPartyWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags)
	: IWindow(windowTitle, windowClosable, windowFlags)
{
}

void ListeningPartyWindow::BeforeDraw()
{
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const ImVec2 size((std::min)(640.0f, display.x * 0.8f), (std::min)(520.0f, display.y * 0.8f));
	ImGui::SetNextWindowSize(size, ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowPos(ImVec2((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(480, 300), ImVec2(4000, 4000));
	ImGui::SetNextWindowBgAlpha(0.98f);   // over the Jukebox: solid, not a see-through layer on it
}

void ListeningPartyWindow::Draw()
{
	LabUi::Scope look;
	DrawPanel(false);
}

void ListeningPartyWindow::DrawPanel(bool)
{
	const float em = LabUi::Em();
#ifdef _DEBUG
	static bool s_command = false;
	if (!s_command && TestLink::TestCopy())
	{
		s_command = true;
		TestLink::RegisterCommand("party.preview", [](const std::string& a) { g_preview = a != "0"; });
	}
#endif
	MusicShare::Status st = MusicShare::GetStatus();
	std::vector<MusicShare::Member> party = MusicShare::Party();
	if (g_preview)
	{
		party = PreviewParty();
		st.online = true;
		st.deciding = false;
		st.deciderId = party[1].id;
		st.deciderName = party[1].name;
	}
	const bool owner = MusicShare::IsOwner();

	// ---- What the party is, and the buttons: roles given, blocked, settings ----
	LabUi::BeginCard("##party_head", 0.0f, 0.0f, -1.0f, false);
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		const float s = ImGui::GetFrameHeight();
		const bool on = st.online && (st.deciding ? MusicShare::SharingOn() : MusicShare::ListenAlongOn());
		LabUi::DrawIcon(ImGui::GetWindowDrawList(), LabUi::Icon_People, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.75f, on ? LabUi::Good() : LabUi::Faint());
		ImGui::Dummy(ImVec2(s, s));
		ImGui::SameLine(0.0f, 8.0f * em);
		int listening = 0;
		for (const MusicShare::Member& m : party) if (!m.me && m.listening && !m.blocked) ++listening;
		std::string line;
		if (!st.online) line = L("Not in a listening party.");
		else if (st.deciding) line = listening == 1 ? L("You own this party: 1 player listens along.")
			: FormatText(L("You own this party: %d players listen along.").c_str(), listening);
		else if (st.deciderId) line = FormatText(L("%s owns this party.").c_str(), st.deciderName.c_str());
		else line = L("Online: waiting to hear who picks the music.");
		const std::string roles = FormatText(L("Roles (%d)").c_str(), (int)MusicShare::Roles().size());
		const std::string blocked = FormatText(L("Blocked (%d)").c_str(), MusicShare::BlockedCount());
		const float right = ImGui::CalcTextSize(roles.c_str()).x + ImGui::CalcTextSize(blocked.c_str()).x + 2.0f * 24.0f * em + s + 16.0f * em;
		ImGui::AlignTextToFramePadding();
		LabUi::TextEllipsis(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(),
			ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x - right - 8.0f * em, line.c_str(), LabUi::Text());
		LabUi::SameLineRight(right);
		if (LabUi::Button(roles.c_str())) ImGui::OpenPopup("##roles_popup");
		LabUi::ItemTip(L("The roles you give players for when you own the party, here or not.").c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		if (LabUi::Button(blocked.c_str())) ImGui::OpenPopup("##blocked_popup");
		LabUi::ItemTip(L("Players whose music is never used and who get none of yours.").c_str());
		ImGui::SameLine(0.0f, 8.0f * em);
		if (LabUi::IconButton("##party_settings", LabUi::Icon_Gear, s, LabUi::Soft(), L("Party settings").c_str()))
			ImGui::OpenPopup("##settings_popup");
		if (ImGui::BeginPopup("##roles_popup")) { DrawRolesPopup(); ImGui::EndPopup(); }
		if (ImGui::BeginPopup("##blocked_popup")) { DrawBlockedPopup(); ImGui::EndPopup(); }
		if (ImGui::BeginPopup("##settings_popup")) { DrawSettingsPopup(); ImGui::EndPopup(); }
	}
	LabUi::EndCard();

	if (!st.online || party.empty())
	{
		LabUi::Hint(L("Online with other mod players, the one who picks the stage and song owns the listening party: the others hear what they play, ask them for songs, and DJs play for everyone. The players show here then.").c_str());
		return;
	}

	// ---- The room: one big row each ----
	ImGui::BeginChild("##party_rows", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
	const float rowH = 58.0f * em;
	for (const MusicShare::Member& m : party)
	{
		ImGui::PushID((int)(m.id & 0x7FFFFFFF));
		const ImVec2 start = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		ImDrawList* draw = ImGui::GetWindowDrawList();
		ImGui::SetNextItemAllowOverlap();   // the "..." button sits on it and takes its own clicks
		ImGui::InvisibleButton("##row", ImVec2(w, rowH), ImGuiButtonFlags_MouseButtonRight);
		const bool hovered = ImGui::IsItemHovered();
		draw->AddRectFilled(start, ImVec2(start.x + w, start.y + rowH - 4.0f * em), hovered ? LabUi::RowHover() : LabUi::Row(), 8.0f * em);
		if (m.deciding) draw->AddRect(start, ImVec2(start.x + w, start.y + rowH - 4.0f * em), LabUi::Gold(0.6f), 8.0f * em, 0, 1.2f);

		// Picture, name, then the seat and the role as badges.
		const float pic = rowH - 16.0f * em;
		SteamAvatars::Draw(draw, m.id, ImVec2(start.x + 7.0f * em, start.y + 6.0f * em), ImVec2(start.x + 7.0f * em + pic, start.y + 6.0f * em + pic));
		const float tx = start.x + pic + 18.0f * em;
		const std::string name = m.me ? m.name + "  (" + L("you") + ")" : m.name;
		draw->AddText(ImVec2(tx, start.y + 8.0f * em), m.blocked ? LabUi::Faint() : LabUi::Text(), name.c_str());
		float bx = tx;
		const float by = start.y + 10.0f * em + ImGui::GetTextLineHeight() + 4.0f * em;
		const char* seat = m.seat == 0 ? "P1" : m.seat == 1 ? "P2" : m.seat == -1 ? "Spectating" : nullptr;
		if (seat) bx += Badge(draw, ImVec2(bx, by), L(seat).c_str(), LabUi::Soft(), m.seat >= 0 ? L("Playing the match.").c_str() : L("Watching the match.").c_str()) + 6.0f * em;
		if (m.deciding)
			bx += Badge(draw, ImVec2(bx, by), L("Owner").c_str(), LabUi::Gold(), L("Owner: picked the stage and song, so they pick the music for everyone.").c_str()) + 6.0f * em;
		else
			bx += Badge(draw, ImVec2(bx, by), L(RoleName(m.effective)).c_str(), RoleColour(m.effective), L(RoleTip(m.effective)).c_str()) + 6.0f * em;
		if (m.blocked)
			Badge(draw, ImVec2(bx, by), L("Blocked").c_str(), LabUi::Bad(), L("Blocked: their music is not used and they get none of yours.").c_str());

		// What they are doing, as icons on the right (hover them).
		const float iconY = start.y + (rowH - 4.0f * em) * 0.5f;
		float ix = start.x + w - 44.0f * em;   // room for the "..." button
		if (m.playingNow)
		{
			StatusIcon(draw, ImVec2(ix, iconY), LabUi::Icon_Volume, LabUi::Good(),
				m.deciding ? L("Playing now: this song is their pick.").c_str()
				: L("Playing now: their pick, and they send it to whoever lacks it.").c_str());
			ix -= 28.0f * em;
		}
		if (!m.deciding)
		{
			StatusIcon(draw, ImVec2(ix, iconY), LabUi::Icon_Note, m.listening ? LabUi::Accent() : LabUi::Faint(),
				m.listening ? L("Listening along: hears the owner's music.").c_str() : L("Not listening along: hears their own music.").c_str());
			ix -= 28.0f * em;
		}
		if (m.sharing)
			StatusIcon(draw, ImVec2(ix, iconY), LabUi::Icon_Upload, LabUi::Soft(), L("Shares their music when they own the party.").c_str());

		// The row's menu: roles (only the owner gives them) and blocking. Right-click or "...".
		ImGui::SetCursorScreenPos(ImVec2(start.x + w - 32.0f * em, iconY - 12.0f * em));
		// Their Steam, replays, Ghost Bot and palettes too (SteamUserMenu); on your own row only that.
		const bool more = LabUi::IconButton("##more", LabUi::Icon_More, 24.0f * em, LabUi::Soft(),
			m.me ? L("Steam, replays, Ghost Bot...").c_str() : L("Role, block, Steam, replays...").c_str(), false);
		const bool open = more || (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right));
		if (m.me)
		{
			if (open)
				SteamUserMenu::Open(m.id, m.name);
			else
				SteamUserMenu::Draw();
		}
		else if (open)
			ImGui::OpenPopup("##member_menu");
		if (ImGui::BeginPopup("##member_menu"))
		{
			ImGui::TextDisabled("%s", m.name.c_str());
			ImGui::Separator();
			if (owner && !m.deciding)
				RoleMenuItems(m.id, m.name, m.effective);
			else
			{
				ImGui::BeginDisabled();
				ImGui::MenuItem(L("Roles: only the party's owner gives them").c_str());
				ImGui::EndDisabled();
			}
			ImGui::Separator();
			if (ImGui::MenuItem(m.blocked ? L("Unblock their music").c_str() : L("Block their music").c_str()))
			{
				if (m.blocked) MusicShare::Unblock(m.id);
				else MusicShare::Block(m.id, m.name);
			}
			ImGui::Separator();
			SteamUserMenu::Items(m.id, m.name);
			ImGui::EndPopup();
		}
		ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rowH));
		ImGui::Dummy(ImVec2(0.0f, 0.0f));
		ImGui::PopID();
	}
	if (!owner)
		ImGui::TextDisabled("%s", L("Roles are given by the party's owner. In a party you own, give them from a player's menu (... or right-click).").c_str());
	ImGui::EndChild();
}
