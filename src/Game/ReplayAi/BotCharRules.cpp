#include "BotCharRules.h"

#include <cstring>

namespace BotData
{
namespace
{
	// Character numbers as the game counts them (Game/characters.h).
	const CharRule kRules[] = {
		{ 9 /* Carl */, { "Nirvana" }, true, true, 1.0f, 25.0f, -1, 0.0f,
			"measured 2026-11-18 against a Ragna bot: mean combo 1106 -> 1308 in versus (1011 -> 1377 in training)" },
		// Ignis keeps slot 0; neither her place nor her meter (gauge 0) in combos changed his combos in
		// versus (1125 / 1143 / 1138 mean against the player's 1430): both off until something does.
		{ 18 /* Relius */, { "IGAct_" }, true, false, 1.0f, 25.0f, -1, 0.0f,
			"measured 2026-11-18 in versus: Ignis's place and meter in combos made no difference" },
		{ 24 /* Kokonoe */, { nullptr }, false, false, 0.0f, 0.0f, -1, 0.0f,
			"measured 2026-11-18: the place of her first object in combos lowered her (1267 -> 1135); none" },
		{ 6 /* Litchi */, { "Rod" }, false, false, 1.0f, 25.0f, -1, 0.0f, "puppet slot only; combo place not measured yet" },
		{ 26 /* Celica */, { "Minerva" }, true, false, 1.0f, 25.0f, -1, 0.0f, "puppet slot only; combo place not measured yet" },
	};
}

const CharRule* RuleFor(int character)
{
	for (const CharRule& r : kRules)
		if (r.character == character)
			return &r;
	return nullptr;
}

bool IsPuppetName(const CharRule* rule, const char* name)
{
	if (!rule || !name)
		return false;
	for (const char* prefix : rule->puppet)
	{
		if (!prefix)
			break;
		if (strncmp(name, prefix, strlen(prefix)) == 0)
			return true;
	}
	return false;
}
}
