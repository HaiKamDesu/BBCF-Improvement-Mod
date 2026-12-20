#pragma once

// Character-specific rules for the ghost bots (feature/replay-ai): one entry per character
// whose play needs something the generic matching does not give, each tuned and measured on
// its own. Characters without an entry get the generic behaviour.
//
// A puppet is the object a character fights with (Carl's Nirvana, Relius's Ignis), known by
// the names of its actions. While it is on screen the object tracker always gives it slot 0
// (BotData::ObjectTracker), so recordings and the live fight compare it with itself, not with
// a projectile that happened to be older. `comboPlace`: in a combo, a recording whose puppet
// was elsewhere costs more (BotRuntime's Cost), so the bot does not play a route made for a
// puppet somewhere else. When the puppet is gone (live or in the recording) nothing is counted.
// the Ghost Bots development notes "Character rules" has the measurements behind each entry.
namespace BotData
{
	struct CharRule
	{
		int character;
		const char* puppet[4];      // name prefixes of the puppet's actions (nullptr ends the list)
		bool puppetHasHurtbox;      // only an object with a hurtbox is the puppet (not its claws, shots)
		bool comboPlace;            // its place counts in combos
		float weight;               // per 10 px past the tolerance (both axes together)
		float tolerance;            // in 10 px
		// One of the character's own HUD gauges (BotData::FrameMech: 0..4, -1 none) that decides its
		// combos (Relius's Ignis meter): in a combo, a recording with that gauge elsewhere costs
		// gaugeWeight per tenth of the gauge's recorded range.
		int comboGauge;
		float gaugeWeight;
		const char* tested;         // what was measured, or "not measured yet"
	};

	// The rule of a character, nullptr when it has none.
	const CharRule* RuleFor(int character);
	// Whether an action name is one of the rule's puppet's.
	bool IsPuppetName(const CharRule* rule, const char* name);
}
