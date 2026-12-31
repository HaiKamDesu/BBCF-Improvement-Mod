#pragma once
#include "Game/CharData.h"
#include "Core\interfaces.h"

#include <string>

class PlayerExtendedData
{
public:
	/**
	* PlayerExtendedData constructor.
	*/
	PlayerExtendedData();

	/**
	* Updates the information of the current frame.
	*/
	void updateCharData(const Player& player);

	/**
	* Updates the useful information of the previous frame.
	*/
	void updatePreviousState();

	/**
	 * @return true if the character is considered to be in an idle action.
	*/
	bool isIdle() const;
	
	/**
	 * @return true if the character is blocking.
	*/
	bool isBlocking() const;

	/**
	 * @return true if the character is being hit or thrown.
	*/
	bool isInHitstun() const;

	/**
	 * @return true if the character is touching the ground (y = 0).
	 * Note that this doesn't equal to being grounded, as the character at y = 0 one frame before actually landing.
	*/
	bool isAirborne() const;

	/**
	 * @return true if the character is moving on the y axis. Complements isAirborne for checking if a character
	 * is static or not in the air.
	*/
	bool isMovingVertically() const;

	/**
	 * @return true if the character is in blockstun or hitstun.
	*/
	bool isInStun() const { return isBlocking() || isInHitstun(); }

	/**
	 * @return true if the character was in blockstun or hitstun on the previous frame.
	*/
	bool wasInStun() const { return previousInStun; }

	/**
	 * @return true if the action changed since the previous frame.
	*/
	bool actionChanged() const;

	/**
	 * @return true on the frame the character goes from a hit/block reaction (stun, knockdown,
	 * wakeup, tech) straight into a move of its own, with no idle frame in between: a reversal
	 * on the first actionable frame. That frame is when it became free to act.
	*/
	bool leftReactionIntoOwnMove() const;

	/**
	 * @return true if the character's script ran this frame: a new action, or its action
	 * timer moved on. False while it is stopped, by hitstop or by a freeze (superflash).
	*/
	bool advancedThisFrame() const;

	/**
	 * @return true if the character did not move this frame and is not in hitstop of its
	 * own: someone else is holding it in place, as the other player's superflash does
	 * (Overdrive, Distortion Drives, Astral Heat). No time passed for it.
	*/
	bool isHeldByFreeze() const { return !advancedThisFrame() && charData->hitstop <= 0; }

private:
	CharData* charData;
	std::string previousAction;
	int32_t previousPositionY;
	bool previousInStun = false;
	int32_t previousActionTime = -1;
	int32_t previousStateChangedCount = -1;
};