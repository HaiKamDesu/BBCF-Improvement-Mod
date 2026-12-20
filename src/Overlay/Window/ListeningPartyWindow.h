#pragma once
#include "IWindow.h"

// The listening party (2026-12-15): who is in the room with the mod, who owns the party (the
// player who picks the music), who listens along, and what each one may do when this side owns
// it (roles: DJ plays for everyone without asking). Also the roles given to players who are not
// here and the blocked players, each with their Steam picture. Opened from the Jukebox's sharing
// bar; the same panel sits on the Jukebox's "Shared with you" shelf (DrawPanel).
class ListeningPartyWindow : public IWindow
{
public:
	ListeningPartyWindow(const std::string& windowTitle, bool windowClosable, ImGuiWindowFlags windowFlags = 0);
	~ListeningPartyWindow() override = default;

	// The whole panel. `compact`: inside the Jukebox (no outer card for the switches).
	static void DrawPanel(bool compact);

protected:
	void BeforeDraw() override;
	void Draw() override;
};
