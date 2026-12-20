#pragma once

// A game song's own CD picture (the Jukebox's CD composer, or the one the party's owner gave it)
// on character select's music panel, drawn by the game itself (2026-12-20, Kam: "hook into the
// actual char select bgm plate, it's not an overlay, same as with Rebellion III").
namespace CssCdArt
{
	// Once per frame (with RebellionIII::Tick).
	void Tick();
}
