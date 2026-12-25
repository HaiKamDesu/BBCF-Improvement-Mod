#pragma once
#include "Game/CharData.h"
#include "PlayerExtendedData.h"

struct PlayersInteractionState
{
	// World Time
	int prevFrameCount = 0;

	// Frame advantage
	int timer = 0;
	int frameAdvantageToDisplay = 0;
	bool started = false;
	// Per player, once it is free to act again in the exchange being measured: idle, or
	// gone straight from a reaction into a move of its own (a reversal on its first
	// actionable frame, as the dummy-action triggers do). The exchange ends when both are.
	bool p1Free = false;
	bool p2Free = false;

	// Gap
	bool inBlockstring = false;
	int p1Gap = -1;
	int p2Gap = -1;
	int p1GapDisplay = -1;
	int p2GapDisplay = -1;
};

extern PlayersInteractionState playersInteraction;

void getFrameAdvantage(const PlayerExtendedData& player1, const PlayerExtendedData& player2);
void computeGaps(const PlayerExtendedData& player, int& gapCounter, int& gapResult);
bool hasWorldTimeMoved();
void computeFramedataInteractions();

// The three parts of the F1 "Frame data" section (frame bar, advantage, gaps). Writes all
// three keys, so an ini from before 9.0.1 - where advantage was only derived - keeps the
// state the player saw once they change anything.
void SetFrameDataShown(bool bar, bool advantage, bool gaps);