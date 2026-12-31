#pragma once

#include <algorithm>

// The arithmetic of a dummy action's delay, kept free of game state so the rules can be read
// (and checked) in one place.
//
// A trigger has one delay, which every action on it uses unless the action turns on
// "Override action delay" and sets its own. The delay is measured from the trigger's delay-0
// moment: the frame a reversal has to start on to come out on the dummy's first actionable
// frame. Negative means that many frames earlier, which only a trigger the game counts toward
// can do (CanFireEarly in DummyActionManager): the condition is caught early and the action
// waits out the difference.
//
// Before overrides existed an action's delay was ADDED to the trigger's, and could not be
// negative. MigrateLegacy turns such an action into an override with the same timing, and
// LegacyAdded writes the older form back so an older build keeps as much of it as it can.
namespace ActionDelay
{
	constexpr int kMinEarly = -60;
	constexpr int kMax = 999;

	inline int Clamp(int frames, bool canFireEarly)
	{
		return (std::max)(canFireEarly ? kMinEarly : 0, (std::min)(kMax, frames));
	}

	// The delay an action plays with: its own when it overrides, the trigger's otherwise.
	inline int Configured(int triggerDelay, bool overrideOn, int ownDelay, bool canFireEarly)
	{
		return Clamp(overrideOn ? ownDelay : triggerDelay, canFireEarly);
	}

	// What the timing can honour. A forced animation is not inputs - nothing buffers it - so it
	// waits for the delay-0 moment instead of going early (ExecuteResolvedAction's hold).
	inline int ForTiming(int configured, bool heldForActionable)
	{
		return heldForActionable ? (std::max)(0, configured) : configured;
	}

	// How many frames before its delay-0 moment the trigger's condition has to be caught for
	// its earliest action to be on time.
	inline int Lead(int earliestTimingDelay)
	{
		return (std::max)(0, -earliestTimingDelay);
	}

	// Frames from the moment the condition was caught to the moment the picked action starts.
	// framesToActionable is the countdown at that moment (delay 0 starts at 1), or <= 0 when
	// it is not known, in which case the catch is taken to be exactly `lead` early. A state
	// shorter than the lead is caught on its first frame, with less time left than the lead.
	inline int Wait(int lead, int framesToActionable, int timingDelay)
	{
		int remaining = lead;
		if (framesToActionable >= 1)
		{
			remaining = (std::min)(lead, framesToActionable - 1);
		}
		return (std::max)(0, remaining + timingDelay);
	}

	// The trigger delay as the old firing code acted on it: below zero meant nothing on a
	// trigger that cannot fire early.
	inline int LegacyTriggerStart(int triggerDelay, bool canFireEarly, bool heldForActionable)
	{
		const int base = canFireEarly ? triggerDelay : (std::max)(0, triggerDelay);
		return heldForActionable ? (std::max)(0, base) : base;
	}

	// An action from before overrides, with `legacyAdded` frames on top of the trigger's delay,
	// as the own delay that keeps it on the same frame.
	inline int MigrateLegacy(int triggerDelay, int legacyAdded, bool canFireEarly, bool heldForActionable)
	{
		return Clamp(LegacyTriggerStart(triggerDelay, canFireEarly, heldForActionable)
			+ (std::max)(0, legacyAdded), canFireEarly);
	}

	// The reverse, for the "actiondelay" an older build reads: frames on top of the trigger's
	// delay. An override earlier than the trigger cannot be said that way, so it comes out as 0
	// (plays with the trigger) there.
	inline int LegacyAdded(int triggerDelay, bool overrideOn, int ownDelay, bool canFireEarly, bool heldForActionable)
	{
		if (!overrideOn)
		{
			return 0;
		}
		const int own = ForTiming(Clamp(ownDelay, canFireEarly), heldForActionable);
		return (std::max)(0, own - LegacyTriggerStart(triggerDelay, canFireEarly, heldForActionable));
	}
}
