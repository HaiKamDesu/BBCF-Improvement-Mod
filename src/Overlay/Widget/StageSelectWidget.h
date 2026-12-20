#pragma once

// The stage under character select's cursor, the picker to change it, Random and the default
// star. Only at character select (it moves the game's stage cursor).
void StageSelectWidget();

// Anywhere: the default stage, and the same picker opened to look only (no picking; the star
// still sets the default).
void StageBrowseWidget();

// True while one of the pickers is open (it takes Esc, so the game does not get it).
bool StagePickerOpen();

// The same picture and name, without the buttons, and a faint note under the name.
// match: the stage the match loaded; else the one character select's cursor is on.
void StageShownWidget(bool match, const char* note);
