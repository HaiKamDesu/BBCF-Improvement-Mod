#pragma once

void GameModeSelectWidget();

#include <string>

// The game mode the match plays (online: the mode both sides settled on).
std::string ActiveGameModeName();
// The Game page's game mode controls: a chip per mode where it can be changed (online the pick
// is sent to the other player), else a hint; online at character select, what the other side picked.
void GameModeChipsWidget();
