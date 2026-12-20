#pragma once

// "Your network profile looks wiped or rolled back": the question ProfileSync asks when a
// download has lower match counts than the local backup. It lists what went down and lets the
// player restore one of the good backups or keep what the server sent; OK answers. The network
// entry waits on its connecting screen until then. See ProfileSync.h.
namespace ProfileRollbackPrompt
{
	// Inside the overlay's ImGui frame, every frame.
	void Draw();
	bool PromptOpen();
}
