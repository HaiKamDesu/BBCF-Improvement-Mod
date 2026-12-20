#pragma once

#include <string>

// The Jukebox's import window (2026-12-18): a Jukebox file is read first and shown - what is in
// it, which songs the user has already (by content, the way music sharing tells), what meets a
// playlist, replacement or folder of theirs - with a choice per item or for all of them, "add to
// mine" or "replace mine", and a preview of the Jukebox after it. Then a progress view (each file
// being unpacked, how many, how much) and a summary of what happened, with an undo. The work
// itself is JukeboxLibrary's (BeginImport ... ApplyImport); backups can be restored from here too.
namespace JukeboxImportDialog
{
	// Inside the Jukebox window, every frame: shows itself while an import is under way.
	// `message` gets the Jukebox's footer line (an undo, a restore).
	void Draw(std::string& message);
	// The list of backups to restore one from.
	void OpenBackups();
	// While the import's progress window is hidden and still working: the line and fraction for
	// the Jukebox's small bar (clicking it calls Show).
	bool MiniStatus(std::string& text, float& fraction);
	void Show();
}
