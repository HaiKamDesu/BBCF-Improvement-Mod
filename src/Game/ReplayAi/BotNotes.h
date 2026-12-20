#pragma once

// Notes typed during a bot fight (dev and tester builds only, BBCF_DEV_TOOLS / BBCF_TESTER_BUILD): Ctrl+C while a bot plays
// freezes the game and opens a box to write what looked wrong; the note goes into the bot's
// fight log at that exact frame (BotRuntime::MarkFightLog) and into
// BBCF_IM\ReplayAI\Logs\notes.txt, so replayai_fightlog.py --notes can show each note
// with what the bot saw and which recording it was copying.
namespace BotNotes
{
	// Every overlay frame, between ImGui::NewFrame and ImGui::Render.
	void Draw();
	// The note box is open: the game gets no input (WindowManager mutes it), and the keys held
	// when it closes (the Enter that saved it) stay away from the game until released.
	bool IsOpen();
	// Automation "note <text>" (headless tests): saves the note Ctrl+C, typing and Enter would, with no box.
	// False when no bot is playing.
	bool SaveNoteNow(const char* text);
}
