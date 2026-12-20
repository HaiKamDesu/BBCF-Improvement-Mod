#pragma once

#include <string>

// The Jukebox's CD picture editor (2026-12-17; a layer editor since 2026-12-18). Two modes:
//   Vanilla CD - the CD looks like one of the game's CDs (a searchable grid of all of them);
//   Custom     - layers in any number (solid colour, gradient, crest, VS mark, custom image,
//                game CD picture, disc), reordered by dragging or with arrows, each placed on
//                the canvas with a transform box (move, scale, turn, slant), with its own
//                options on the side; the game's frame always on top.
// Undo / redo, canvas zoom, a live preview at the sizes the Jukebox draws it; nothing changes
// until Save (which asks first).
namespace JukeboxCdComposer
{
	void Open(const std::string& cdKey);
	// "Use the game's picture" from the CD's menu: asks first, then takes the CD's own picture
	// away.
	void AskUseGamePicture(const std::string& cdKey);
	// "Export the CD's current image": a file dialog, then the picture as it is drawn now
	// (512x256; a shared song's 256x128) saved as a PNG.
	void ExportImage(const std::string& cdKey);
	// Inside the Jukebox window, every frame. `message` gets a line for the user (saving or
	// exporting failed, an export is done).
	void Draw(std::string& message);
}
