#pragma once

// The default stage and song (settings DefaultStage / DefaultMusic, 2026-12-13): every time
// character select builds its stage and music menus, the cursors are moved to them, so
// pressing confirm takes them and anything else is still one move away.
//
// Timing (docs/Decompilation/StageSelect.md): the game builds both menus in CssUi_Setup and
// then puts each cursor back on the last confirmed choice. The mod's hooks on the two menus
// count the builds (g_cssStageMenuBuilds / g_cssMusicMenuBuilds); this runs on the frame
// after, when the game is done. Online only the side choosing the stage and song matters: the
// other side's cursors are overwritten from the network every frame.
namespace DefaultSelections
{
	// Once per rendered frame.
	void Tick();
}
