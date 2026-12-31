#pragma once

#include <Windows.h>

// Importing the mod's files from outside the game, osu!-style: drop them on the game window.
//
// The game window accepts dropped files (DragAcceptFiles). The WndProc only copies the dropped
// paths into a queue (OnWindowMessage, nothing else happens there); a worker reads and checks
// them (a folder is searched for the files the mod knows), and one question lists everything
// that arrived: "Import 3 files?" with a tick per file. Each kind then goes through the import
// the mod already has behind its own button:
// - palettes (.cfpl, .hpl, the mod's PNG palette pictures): the character's palettes folder,
//   loaded at once. A file that does not name its character gets a character picker in the list;
// - Ghost Bots (.bbcfbot): installed on a worker thread (a big bot is ~100 MB). One that would
//   replace a bot already installed starts unticked;
// - Jukebox files (.bbcfim-jukebox, .bbcfim-music, .bbcfim-playlist): the Jukebox opens on its
//   own import preview, one file at a time; audio files are added to the Jukebox's songs;
// - training files (.bbcflab) and playback libraries (.upl) replace what is there, so they start
//   unticked and the current one is saved first (training_files / the library folder,
//   "before import <time>"); a playback (.playback) goes into the Unlimited Playback library,
//   never into a slot; one made by another version is asked about, as its window asks;
// - dropped only, never searched for in folders nor registered: a TAS movie (.txt with the TAS
//   header, only while the TAS window is open in training) and a replay (.dat, into
//   Save\Replay\archive).
// Nothing is asked or imported during an online match or a Ghost Bot build: it waits.
//
// Double-click / Open with (Windows): the mod's own extensions are registered per user
// (FileAssociations.h) to BBCF_IM\BBCFIM_Link.exe --import, which copies the file into
// BBCF_IM\Imports\pending\<id>\ and wakes the game (Local\BBCFIM_FileImport) or starts it. The
// game takes those files at start or when woken and asks about them the same way.
// Linux (Proton): the same, through a freedesktop mime package + desktop handler written into the
// player's home, whose script fills the same pending folder (FileImport.cpp, SyncLinux).
//
// Off with ImportDroppedFiles=0: the window refuses drops and the file types are unregistered.
namespace FileImport
{
	// The game window's messages (HandleControllerWndProcMessage, game thread). WM_DROPFILES only.
	void OnWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);

	// On the game thread, every frame.
	void Tick();

	// Inside the overlay's ImGui frame: the question, when there is one.
	void DrawPrompt();
	// The question is up: game input is muted while it is (WindowManager).
	bool PromptOpen();

	// Uninstall: removes the file types (the link program and Imports go with the BBCF_IM folder).
	void Unregister();
}
