#pragma once

// Opt-in audio timing log (LogAudioTiming in settings.ini, Debug category; takes effect at once).
//
// Written for "the sound gets delayed when two Ghost Bots play each other" (Scumplank, 9.0,
// 2026-12-22): his DEBUG.txt proved the game ran 60 ticks a second, but nothing in it said
// anything about the sound, so there was no way to tell whether the sound engine fell behind.
// With the setting on, DEBUG.txt gets one "[AudioTiming]" line every 2 s, and one at once for
// each anomaly, covering:
//   - the game's sound engine (XACT on XAudio2 2.7): output latency, glitches, voices, memory,
//     its processing thread's CPU share (IXAudio2::GetPerformanceData), and how many 10 ms
//     processing passes it really ran against the wall clock (an engine callback we register);
//   - frame pacing over the same window: rendered frames, game ticks, worst frame;
//   - context: game mode/state and which sides Ghost Bots drive.
//
// The engine is found by watching IXAudio2::Initialize in XAudio2_7.dll (the one build that
// exists, 9.29.1962.0) for the call made from xactengine3_7.dll. Those hooks only record
// pointers; all the work happens while the setting is on.
namespace AudioTimingDiag
{
	// Init thread, before the game creates its XACT engine (next to AudioDeviceLossFix::Install).
	void Install();

	// Every rendered frame (EndScene). One settings read when the log is off.
	void OnRenderFrame();

	// Every game tick (the battle frame counter hook; it runs in matches only).
	void OnGameTick();
}
