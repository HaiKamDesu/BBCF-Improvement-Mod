#pragma once

// Asks "are you sure?" before the main menu's NETWORK > ONLINE LOBBY connects.
//
// ONLINE LOBBY sits between PLAYER MATCH and RANKING, and a misclick drops the player into a
// connecting screen that can take minutes and cannot be cancelled. With the setting
// ConfirmOnlineLobby on, choosing it opens the game's own Yes/No message window (the one the
// pause menus use for "Return to the main menu?", No selected first). Yes runs the game's own
// item-decide code unchanged; No (or Back) leaves the menu as it was.
//
// Game side (docs/Decompilation/Menus.md, "Online Lobby confirmation"):
// - MainMenu_ItemDecide 0x0071A5A0 (thiscall(mm, viaId11), ret 4): item 0x12 = ONLINE LOBBY.
// - MainMenu_ListTick 0x0071A0D0 (fastcall(mm), ret): runs every frame while the item list is
//   active; it is paused while the window is up and polls the answer instead.
// - The window's text is the mod's own id "BBCFIM_OnlineLobbyConfirm", answered in the mod's
//   language by ModGameText (a hook on the game's Localize_Helper 0x006B2070).
// Local menu only: nothing here touches the netcode, Ranked or Player Match.
void InstallOnlineLobbyConfirm();
