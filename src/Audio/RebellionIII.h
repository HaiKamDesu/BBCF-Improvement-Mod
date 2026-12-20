#pragma once

#include <string>
#include <vector>

// Rebellion III (2026-12-13, Kam): Ragna's theme from Guilty Gear Strive, offered by the mod as
// a third version of his song next to Rebellion and Rebellion II, as if the game had it.
//
// To the game, the network and replays it IS Rebellion II (track 0): the menu cursor sits on
// Rebellion II and that id is what is confirmed and sent. The mod keeps "it is III" as a flag
// of its own, and for that match points Rebellion II's file entry at the III file (a drop-in
// .pac with Rebellion II's cue, made once from the Ogg embedded in the DLL). So an opponent
// without the mod hears Rebellion II; one with it is told (packet) and hears III too.
namespace RebellionIII
{
	// The id the mod uses for it in its own lists (the pickers, the Jukebox, the default song).
	// Never sent to the game. Past the Jukebox's custom (10000..99999) and replacement
	// (100000 + table index) ranges.
	constexpr int kTrackId = 101000;
	// Its .pac, relative to data/Sound/BGM, without the extension; its cue is Rebellion II's.
	constexpr const char* kRelPathNoExt = "BBCFIM_Music/RebellionIII/000_btl_rg";
	constexpr const char* kCue = "000_btl_rg";
	// The track it stands in for, and its file.
	constexpr int kBaseTrackId = 0;
	constexpr const char* kBaseFile = "000_btl_rg.pac";

	// What plays for Rebellion III, relative to data/Sound/BGM without .pac: the user's own
	// replacement of it when there is one, else the file made from the embedded Ogg.
	std::string PlayRelPathNoExt();

	// Makes the .pac the first time it is needed (background); true once it is there.
	bool Ready();
	void Prepare();

	// Chosen in character select (by this player).
	bool Chosen();
	void SetChosen(bool chosen);
	// The other player chose it (their mod told us). Cleared with the match.
	void SetChosenByOpponent(bool chosen);
	// True while the song the game is loading or playing for this match is Rebellion III (this
	// side's choice, or the deciding side's online), as of the last Tick.
	bool Effective();
	// Online: whether the game lets this side pick the stage and song (the other side's picks
	// are overwritten). The game's own answer (0x60B450). Offline (OnlineNow false) always true.
	bool ThisSideDecides();
	// In an online room AND not in one of the game's local modes. A room stays functional while a
	// ranked entry waits for an opponent, also through an offline Versus or Training played
	// meanwhile (Kam 12-18: "the other player picks it" in his own Versus match): those are
	// local, both sides on this PC.
	bool OnlineNow();

	// Once per frame: drops the choice when the cursor leaves Rebellion II, and keeps the
	// file entry pointing at III exactly while III is the choice.
	void Tick();

	// The game's own music menu (character select), from the first Tick: Up/Down on Ragna's row
	// cycle Rebellion -> Rebellion II -> Rebellion III, and the title and panel follow (the
	// game draws III's portrait itself). Only if that could not be set up is the panel drawn
	// over the game's instead; call once per ImGui frame.
	void DrawOverGamePanel();

	// III's portrait as a game HIP (2048x2048, laid out like cmn_ch_a_rg.hip), built once from
	// the PNG embedded in the DLL; null if that failed. Any thread. Lives for the process.
	const std::vector<unsigned char>* PortraitHip();
}
