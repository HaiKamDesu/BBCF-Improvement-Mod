#pragma once

#include "Core/logger.h"

#include <Windows.h>

// How long a picture spot of the overlay showed its empty placeholder the first time it was
// drawn in this session (the stage card, the Now playing CD). One DEBUG.txt line per spot, so a
// "the pictures take a while the first time" report carries its own number:
//   [PictureTiming] stage card: picture shown 0 ms (0 frames) after it was first drawn
// Each call site keeps its own static Slot.
namespace PictureTiming
{
	struct Slot
	{
		ULONGLONG first = 0;
		int frames = 0;
		bool done = false;
	};

	inline void Drawn(Slot& slot, const char* what, bool ready)
	{
		if (slot.done)
			return;
		const ULONGLONG now = GetTickCount64();
		if (!slot.first)
			slot.first = now;
		if (ready)
		{
			slot.done = true;
			LOG(1, "[PictureTiming] %s: picture shown %llu ms (%d frames) after it was first drawn\n",
				what, now - slot.first, slot.frames);
			return;
		}
		++slot.frames;
	}
}
