#pragma once
// Folds repeated [Section] headers of an ini back into the first one.
//
// Windows' profile API (GetPrivateProfileString / WritePrivateProfileString) only ever looks
// at the FIRST section with a given name. Older updaters appended "\n[Settings]\nKey=value"
// for every key a new version added, so long-lived installs carry ~20 [Settings] headers and
// every key below the second one is dead: never read, and a hand edit there does nothing.
//
// Pure text in, text out (no Windows calls) so it can be tested offline.

#include <functional>
#include <string>
#include <vector>

namespace IniDuplicateRepair
{
struct KeyInfo
{
	bool known = false;              // a key the reader knows (settings.def)
	char type = 's';                 // 'b' bool, 'i' int, 'f' float, 's' string
	std::string defaultValue;        // what the reader uses when the key is absent
	bool absenceMeaningful = false;  // "absent" is read differently from "present = default"
};

using KeyLookup = std::function<KeyInfo(const std::string& key)>;

struct Result
{
	bool changed = false;
	int duplicateHeaders = 0;        // headers removed
	int promoted = 0;                // later-only keys moved into the first section
	int commentedOut = 0;            // later-only keys kept as comments (moving them would change a value)
	int droppedDuplicates = 0;       // keys the first section already had (its value was the one in use)
	std::vector<std::string> notes;  // one line per decision, for the log
	std::string text;                // the repaired file (== input when !changed)
};

// section: the section name to fold (case-insensitive, like the profile API).
Result MergeDuplicateSections(const std::string& text, const std::string& section, const KeyLookup& lookup);
}
