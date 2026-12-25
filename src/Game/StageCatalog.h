#pragma once

#include "imgui.h"

#include <string>
#include <vector>

// The stages the character select can pick, by the names and pictures the game's own stage
// select shows (2026-12-13; the mod used to offer a bare 0-78 number).
//
// Where they come from (worked out from the exe and the archives, not guessed):
// - The CSS stage table is rows of { used, stageId, column } cells; the mod writes the cursor
//   (stageSelect_X = row, stageSelect_Y = column), and Game/stages.cpp lists the 78 real cells
//   once every stage is unlocked (rows 0-46; row 0 is AUTO, row 1 RANDOM). Its 79th entry,
//   {47, 0}, is past the table's last row and is not offered here.
// - Names: BBCF.exe's stage definition table (0x8A6940) holds the text the stage select draws;
//   it is English in every language, so there is nothing to translate. Two exe strings use
//   '|' and '^' for an apostrophe and a colon; they are written out here.
// - Pictures: data/ETC/char_select_stage.pac > fhd_hds.pac > chsele_stg_<code>.hip, 1024x256
//   BGRA run-length images with the art in the middle. Read from the game's own files, in the
//   background, the first time the picker needs them; only small copies are kept.
namespace StageCatalog
{
	struct Stage
	{
		int index;          // into stages[] (Game/stages.h)
		int x, y;           // the CSS cursor that selects it
		const char* name;
		const char* image;  // file inside fhd_hds.pac
		// Stages the game's stage select never offers (story/boss stages, variants): their
		// stage id, picked by writing it into an unused row of the stage table (row 47, past
		// the last real one) and putting the cursor there. -1 for every normal stage: 0 is a real
		// stage id (Base), and the hidden row tells "empty" by its cells' used flags, not by id 0.
		int hiddenStageId = -1;
		const char* code = nullptr;   // settings key when the picture file is shared
		// A picture shipped in the DLL (resource/stages/, an RCDATA name) for a stage the game
		// has no picture of: taken in game with the characters and the HUD hidden.
		const wchar_t* embedded = nullptr;
	};

	int Count();
	const Stage& Get(int i);

	// The game's stage select is a list of rows you move through with left/right, several of
	// which hold versions of one stage you move through with up/down. The catalogue is in that
	// order (AUTO, RANDOM, then row 2 = Kagutsuchi PORT AM 10:30, ...), the hidden stages last.
	// RowFirst: the version the game shows first on the stage's row (its y = 0); RowSize: how
	// many versions the row has (1 for a hidden stage).
	int RowFirst(int i);
	int RowSize(int i);
	// The catalogue entry for a cursor position, or -1.
	int Find(int x, int y);
	// The stage of the match being played (from the stage id the game loads), -1 if unknown.
	int MatchStage();
	// The catalogue entry of a stage id (what the game loads, and what a replay's header keeps at
	// 0x3A0), -1 if unknown.
	int FindByStageId(int id);
	// Puts the stage select cursor on the stage (writing a hidden stage's row first).
	void Pick(int i);
	bool IsHidden(int i);

	// The short code a stage is remembered by in settings.ini ("mnl2" for chsele_stg_mnl2.hip):
	// stable across builds, unlike its position in the list.
	std::string Code(int i);
	int FindByCode(const std::string& code);

	// The default stage (setting DefaultStage), -1 when there is none.
	int DefaultStage();
	void SetDefaultStage(int i);   // -1 clears it

	// "Frequently used": how many times this player decided each stage, kept in
	// BBCF_IM\stage_select.ini. Counted when character select ends in a match with the cursor
	// on it, whether it was put there with the game's own stage select or the mod's picker, and
	// only when this side decides the stage (always offline; online the side the game takes
	// the stage from, never a spectator).
	int UsageCount(int i);
	std::vector<int> FrequentStages();   // most used first; only stages used at least once
	void ForgetUsage(int i);
	void ClearUsage();
	// Once per rendered frame: notices character select ending in a match.
	void TickDecisions();

	// The picker's view: one tile per row of the game's stage select (true), or every version.
	bool GroupedView();
	void SetGroupedView(bool grouped);

	// The stage's picture (0 until loaded; the first call starts the load). Call only while
	// drawing. outW/outH: its size in pixels.
	ImTextureID Picture(int i, int* outW, int* outH);
	// Starts reading the pictures now (background), so they are there when a picker opens.
	void Preload();
	// True once the pictures have been read (or could not be), so callers can stop waiting.
	bool PicturesSettled();
}
