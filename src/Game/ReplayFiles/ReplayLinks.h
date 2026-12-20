#pragma once

// Replay links: "Watch in-game" on the replay database website (bbcfim://replay/<file>).
//
// The mod registers the bbcfim:// link type for the Windows user (HKCU\Software\Classes, no
// administrator rights) pointing at BBCF_IM\BBCFIM_Link.exe, a copy of the updater embedded in
// this DLL, so the program a link starts always matches the mod that registered it. The browser
// asks to open it; the updater (--open) writes BBCF_IM\link_request.txt and starts the game through
// Steam if it is not running, or brings it to the front.
//
// The link program then signals the named event Local\BBCFIM_ReplayLink: a thread here sleeps on
// it (no polling), and the game thread only reads a flag each frame. A request written while the
// game was closed is read once at start. The replay is downloaded straight away (its players and
// characters shown), and:
// - at the main menu or in the replay theater, it plays (ReplayLibrary::Watch);
// - in a battle, a window asks: Play now (leaves an offline Training / Versus / replay battle,
//   BotBuilder::LeaveBattleForReplay), Queue (plays once back at the main menu) or Cancel;
// - in an online match, nothing covers the screen: the question waits until the match is over.
// Hidden worker copies of the game (BotFarm) neither register nor take requests.
namespace ReplayLinks
{
	// On the game thread, every frame. Registers once (on a worker thread), then watches for requests.
	void Tick();

	// Inside the overlay's ImGui frame: the question window, when there is one.
	void DrawPrompt();
	// The question window is up: game input is muted while it is (WindowManager).
	bool PromptOpen();

	// Uninstall: removes the link registration (the exe goes with the BBCF_IM folder).
	void Unregister();
}
