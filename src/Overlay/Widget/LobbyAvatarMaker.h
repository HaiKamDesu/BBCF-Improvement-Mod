#pragma once

// The "Lobby avatar" card of F1 > Online (2026-12-16): a live picture of your network lobby avatar
// as the game draws it (character, colour, two accessories), and a character-maker picker to
// change each part by its picture and the game's own name. Pictures and names:
// Game/LobbyAvatarCatalog.h. Applying: Network/LobbyAvatarManager.h (Choose).
namespace LobbyAvatarMaker
{
	// The whole card, keep-next-launch switch included. Call inside a LabUi::Scope.
	void DrawCard();

	// True while the picker is open (it takes Esc, which must not reach the game's menus).
	bool PickerOpen();
}
