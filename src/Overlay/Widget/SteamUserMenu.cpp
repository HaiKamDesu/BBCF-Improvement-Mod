#include "SteamUserMenu.h"

#include "Core/Localization.h"
#include "Core/interfaces.h"
#include "Core/utils.h"   // FormatText
#include "Game/ReplayAi/ReplayDb.h"
#include "Game/characters.h"
#include "Network/RankedListConnectionFilter.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/ReplayBrowserWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"
#include "Overlay/WindowManager.h"
#include "Palette/PaletteBlockList.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <vector>

namespace
{
	// Who the open menu is about. One menu at a time, so one target.
	struct Target
	{
		uint64_t steam = 0;
		std::string name;
		int character = -1;
		int flags = 0;
	};
	Target g_target;
	int g_drawnFrame = -1;

	// The same ID wherever the menu is opened from, so any Attach at the popup level it was
	// opened at can draw it (not only the item that opened it, which may have scrolled away).
	ImGuiID PopupId()
	{
		static const ImGuiID id = ImHashStr("##steam_user_menu");
		return id;
	}

	ReplayBrowserWindow* Browser()
	{
		WindowContainer* container = WindowManager::GetInstance().GetWindowContainer();
		return container ? container->GetWindow<ReplayBrowserWindow>(WindowType_ReplayBrowser) : nullptr;
	}

	bool ValidCharacter(int c) { return c >= 0 && c < getCharactersCount(); }

	// A menu item, greyed out with the reason on hover when it cannot be done now.
	bool Item(const std::string& label, bool enabled = true, const std::string& why = std::string())
	{
		const bool hit = ImGui::MenuItem(label.c_str(), nullptr, false, enabled);
		if (!enabled && !why.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
			ImGui::SetTooltip("%s", why.c_str());
		return hit;
	}

	// The name to show and to copy: the one the caller has, else Steam's (from its cache only).
	std::string NameOf(uint64_t steam, const std::string& given)
	{
		if (!given.empty())
			return given;
		if (g_interfaces.pSteamFriendsWrapper && steam)
		{
			const char* persona = g_interfaces.pSteamFriendsWrapper->GetFriendPersonaName(CSteamID(steam));
			if (persona && persona[0] && strcmp(persona, "[unknown]") != 0)
				return persona;
		}
		return std::string();
	}

	bool HiddenFromList(uint64_t steam)
	{
		std::vector<RankedListConnectionFilter::HiddenPeerInfo> hidden;
		RankedListConnectionFilter::GetInstance().GetHiddenPeers(&hidden);
		for (const RankedListConnectionFilter::HiddenPeerInfo& p : hidden)
			if (p.steamId == steam)
				return true;
		return false;
	}
}

namespace SteamUserMenu
{
	uint64_t SelfId()
	{
		return g_interfaces.pSteamUserWrapper ? g_interfaces.pSteamUserWrapper->GetSteamID().ConvertToUint64() : 0;
	}

	void Open(uint64_t steamId, const std::string& name, int character, int flags)
	{
		if (!steamId)
			return;
		g_target.steam = steamId;
		g_target.name = name;
		g_target.character = character;
		g_target.flags = flags;
		ImGui::OpenPopupEx(PopupId(), ImGuiPopupFlags_None);
		Draw();
	}

	void AttachWhen(bool hovered, uint64_t steamId, const std::string& name, int character, int flags)
	{
		if (steamId && hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
			Open(steamId, name, character, flags);
		else
			Draw();
	}

	void Attach(uint64_t steamId, const std::string& name, int character, int flags)
	{
		AttachWhen(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem), steamId, name, character, flags);
	}

	bool MoreButton(const char* id, uint64_t steamId, const std::string& name, int character, float side)
	{
		if (side <= 0.0f)
			side = ImGui::GetFrameHeight();
		const bool clicked = LabUi::IconButton(id, LabUi::Icon_More, side, LabUi::Soft(), L("Steam, replays, Ghost Bot...").c_str(), false);
		if (clicked)
			Open(steamId, name, character);
		else
			Draw();
		return clicked;
	}

	void Draw()
	{
		if (g_drawnFrame == ImGui::GetFrameCount() || !ImGui::IsPopupOpen(PopupId(), ImGuiPopupFlags_None))
			return;
		g_drawnFrame = ImGui::GetFrameCount();
		ImGui::SetNextWindowBgAlpha(1.0f);   // solid, not see-through
		// Its own spacing: some windows it opens from draw their rows with none.
		const float font = ImGui::GetFontSize();
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(font * 0.6f, font * 0.5f));
		ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(font * 0.5f, font * 0.3f));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(font * 0.3f, font * 0.15f));
		const bool open = ImGui::BeginPopupEx(PopupId(), ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
		if (!open)
			ImGui::PopStyleVar(3);
		else
		{
			const Target t = g_target;   // an item may open another menu
			const std::string name = NameOf(t.steam, t.name);
			const bool self = t.steam == SelfId();
			std::string head = name.empty() ? std::to_string(t.steam) : name;
			if (self)
				head += "  (" + L("you") + ")";
			ImGui::TextDisabled("%s", head.c_str());
			ImGui::Separator();
			Items(t.steam, t.name, t.character, t.flags);
			ImGui::EndPopup();
			ImGui::PopStyleVar(3);
		}
	}

	void Items(uint64_t steamId, const std::string& givenName, int character, int flags)
	{
		if (!steamId)
			return;
		const std::string name = NameOf(steamId, givenName);
		const uint64_t me = SelfId();
		const bool self = me != 0 && steamId == me;
		SteamFriendsWrapper* steam = g_interfaces.pSteamFriendsWrapper;
		const std::string noSteam = L("Steam is not available.");

		// Steam
		if (Item(self ? L("My Steam profile") : L("Steam profile"), steam != nullptr, noSteam))
			steam->ActivateGameOverlayToUser("steamid", CSteamID(steamId));
		if (!self)
		{
			const bool friendAlready = steam && steam->GetFriendRelationship(CSteamID(steamId)) == k_EFriendRelationshipFriend;
			if (Item(L("Add as a Steam friend"), steam != nullptr && !friendAlready, friendAlready ? L("Already your Steam friend.") : noSteam))
				steam->ActivateGameOverlayToUser("friendadd", CSteamID(steamId));
		}
		if (Item(L("Copy Steam ID")))
			ImGui::SetClipboardText(std::to_string(steamId).c_str());
		if (Item(L("Copy name"), !name.empty(), L("Their name is not known yet.")))
			ImGui::SetClipboardText(name.c_str());

		// Replay database: the window answers the rest (loading, nothing found).
		ImGui::Separator();
		ReplayBrowserWindow* browser = Browser();
		const bool database = browser && ReplayDb::V2State() != 0;
		const std::string noDatabase = L("The replay database is not available.");
		if (!(flags & Flags_NoProfile) && Item(self ? L("My replay database profile") : L("Replay database profile"), database, noDatabase))
			browser->OpenProfileOf(steamId, character);
		if (Item(self ? L("My replays") : L("Their replays"), database, noDatabase))
		{
			ReplayStatsView::ReplayQuery q;
			q.steam = steamId;
			q.name = name;
			if (flags & Flags_CharacterReplays)
				q.character = character;
			browser->OpenReplaysOf(q);
		}
		if (!self && Item(L("Replays against me"), database && me != 0, me == 0 ? noSteam : noDatabase))
		{
			ReplayStatsView::ReplayQuery q;
			q.steam = steamId;
			q.name = name;
			q.opponentSteam = me;
			if (steam)
				if (const char* mine = steam->GetFriendPersonaName(CSteamID(me)))
					q.opponentName = mine;
			browser->OpenReplaysOf(q);
		}

		// Ghost Bots
		ImGui::Separator();
		const std::string bot = ValidCharacter(character)
			? FormatText((self ? L("Make a Ghost Bot of me (%s)") : L("Make a Ghost Bot of this player (%s)")).c_str(), getCharacterNameByIndexA(character).c_str())
			: (self ? L("Make a Ghost Bot of me") : L("Make a Ghost Bot of this player"));
		if (Item(bot, browser != nullptr, noDatabase))
			browser->OpenMakeBot(steamId, name.empty() ? std::to_string(steamId) : name, character);

		if (self)
			return;

		// Palettes, and the lists' filters.
		ImGui::Separator();
		const bool blocked = PaletteBlockList::IsUserBlocked(steamId);
		if (Item(blocked ? L("Unblock their palettes") : L("Block their palettes")))
		{
			if (blocked)
				PaletteBlockList::UnblockUser(steamId);
			else
				PaletteBlockList::BlockUser(steamId, name);
		}
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%s", (blocked ? L("Their custom palettes show again online.")
				: L("Their custom palettes are never shown to you online. The list is in Palettes, Blocked.")).c_str());
		if (HiddenFromList(steamId))
		{
			const bool rooms = RankedListConnectionFilter::GetInstance().GetCurrentListKind() == RoomListKind::PlayerRooms;
			if (Item(rooms ? L("Show their room in the list again") : L("Show them in the ranked list again")))
				RankedListConnectionFilter::GetInstance().RestorePeer(steamId);
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", L("The list's filters hid them. They may be hidden again when the reason comes back.").c_str());
		}
	}
}
