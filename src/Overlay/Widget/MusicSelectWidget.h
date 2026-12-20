#pragma once

// Character select's song, like the stage one next to it (back 2026-12-17, after a day merged
// into the Now playing control): its picture and title as the Jukebox's CD shows them, "Change
// music..." (the Jukebox in character select's pick mode) and the default star. What is heard
// stays the Now playing control's job.

// True at character select itself with its music menu built (the menu stays in memory after
// it, into training, so that alone is not enough).
bool MusicPickReady();

// The song character select will play, with the button to change it and the default star.
// Draws nothing unless MusicPickReady().
void MusicSelectWidget();

// The same picture and title without the buttons, and a faint note under the title: for the
// side that does not decide online, and spectators. Draws nothing until the music menu is built.
void MusicShownWidget(const char* note);
