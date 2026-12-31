#pragma once

// Where the overlay's frame goes. WindowManager::Render (the "overlay" part of a [FrameStall]
// line) is cut into named pieces with Mark(); when one frame's overlay takes longer than
// kSlowMs, its biggest pieces are logged as one [OverlaySlow] line. Added 2026-12-28 for Kam's
// spectator lag: the overlay took 30-50 ms about once a second, more the longer he spectated,
// and the [FrameStall] line could only say "overlay".
//
// Cheap: one QueryPerformanceCounter per mark, a fixed array, no allocation, logging at most
// once a second. Game thread only.
namespace OverlayProfile
{
	void Begin();
	// The time since the previous mark (or Begin) is booked under this name. `name` must be a
	// string literal; `index` (>= 0) tells apart several of one kind, e.g. each window.
	void Mark(const char* name, int index = -1);
	void End();

	// Begin on construction, End on destruction (Render has several early returns).
	struct Frame { Frame() { Begin(); } ~Frame() { End(); } };
}
