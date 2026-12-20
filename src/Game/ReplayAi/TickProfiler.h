#pragma once

// Where a fast-forward battle tick's time goes (feature/replay-ai, measuring tool).
//
// Off unless BBCF_IM\ReplayAI\profile.txt exists. Then a thread samples the game thread about a
// thousand times a second while it runs an extra replay tick (ReplaySim): it suspends the thread,
// copies its stack, resumes it, and only then reads the copy (no read of the live thread while it
// is suspended). Each sample counts the instruction address (exclusive), the frame chain's return
// addresses (inclusive) and every word of the stack that points into Battle_FrameTick (which of its
// calls is running). Written every 15 s to BBCF_IM\ReplayAI\profile_<pid>.txt as original BBCF.exe
// addresses; replayai_profile.py names them from the decompile's function list.
namespace TickProfiler
{
	// From the game thread, at a replay's start: starts the sampler once per process when asked.
	// `busy` is the flag that is non-zero while an extra tick runs.
	void StartIfAsked(volatile long* busy);
}
