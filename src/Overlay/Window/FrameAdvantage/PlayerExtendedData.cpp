#include "PlayerExtendedData.h"

#include <Game/characters.h>

namespace
{
    const std::vector<std::string> idleWords =
    { "_NEUTRAL", "CmnActStand", "CmnActStandTurn", "CmnActStand2Crouch",
    "CmnActCrouch", "CmnActCrouchTurn", "CmnActCrouch2Stand",
    "CmnActFWalk", "CmnActBWalk",
    "CmnActFDash", "CmnActFDashStop",
    "CmnActJumpLanding", "CmnActLandingStiffEnd",
    "CmnActUkemiLandNLanding", "CmnActJumpPre",
        // Proxi block is triggered when an attack is closing in without being actually blocked
        // If the player.blockstun is = 0, then those animations are still considered idle
        "CmnActCrouchGuardPre", "CmnActCrouchGuardLoop", "CmnActCrouchGuardEnd",                 // Crouch
        "CmnActCrouchHeavyGuardPre", "CmnActCrouchHeavyGuardLoop", "CmnActCrouchHeavyGuardEnd",  // Crouch Heavy
        "CmnActMidGuardPre", "CmnActMidGuardLoop", "CmnActMidGuardEnd",                          // Mid
        "CmnActMidHeavyGuardPre", "CmnActMidHeavyGuardLoop", "CmnActMidHeavyGuardEnd",           // Mid Heavy
        "CmnActHighGuardPre", "CmnActHighGuardLoop", "CmnActHighGuardEnd",                       // High
        "CmnActHighHeavyGuardPre", "CmnActHighHeavyGuardLoop", "CmnActHighHeavyGuardEnd",        // High Heavy
        // Character specifics
        "com3_kamae" // Mai 5xB stance
    };

    // Stagger recovery, after mashing out of a stagger hit. Its handler (FUN_005BD6C0, entry
    // only) enables guard (+0x2264 bit 0x10000, 13019), auto-block (0x40000000, 13030: the
    // guard check FUN_005B77D0 guards without the back input) and overdrive, and nothing else:
    // no walk, dash, jump or attack until the script ends. A defender who blocks every attack
    // is free for advantage, as in proximity guard. Seen in game 2026-12-25: a Ragna 5B landing
    // on its frame 2 was blocked by a dummy set to no guard, which a 5B in neutral hits. Until
    // 9.0.1 this was behind a "Stagger hits too" checkbox, off by default. Kept out of
    // idleWords so isInHitstun stays as it was (hitstun is already 0 here).
    const std::string ukemiStaggerIdle = "CmnActUkemiStagger";

    const std::vector<std::string> airIdleWords =
    { "_NEUTRAL",
    "CmnActAirGuardPre", "CmnActAirGuardLoop", "CmnActAirGuardEnd", // Air
    "Flying_Start" }; // Izanami float start

    // --------------------------------------------------------------------------------
    bool isDoingActionInList(const char currentAction[], const std::vector<std::string>& listOfActions)
    {
        const std::string currentActionString = currentAction;

        for (auto word : listOfActions)
        {
            if (currentActionString == word)
            {
                return true;
            }
        }
        return false;
    }
} // namespace


// --------------------------------------------------------------------------------
PlayerExtendedData::PlayerExtendedData()
{
    charData = charData;
    previousAction = "";
}

// --------------------------------------------------------------------------------
void PlayerExtendedData::updateCharData(const Player& player)
{
    charData = player.GetData();
}

// --------------------------------------------------------------------------------
void PlayerExtendedData::updatePreviousState()
{
    previousAction = std::string(charData->currentAction);
    previousPositionY = charData->position_y;
    previousInStun = isInStun();
    previousActionTime = charData->actionTime;
    previousStateChangedCount = charData->stateChangedCount;
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::actionChanged() const
{
    return previousAction != charData->currentAction;
}

namespace
{
    // States the game puts a character in, as opposed to ones it chose: hit and block
    // reactions, throws being received, knockdowns, the getups and techs out of them. Guard
    // states are left out: with blockstun they count as stun already, without it (proximity
    // guard) they are idle.
    bool isReactionAction(const std::string& action)
    {
        if (action.compare(0, 6, "CmnAct") != 0)
            return false;
        return action.compare(0, 9, "CmnActHit") == 0
            || action.compare(0, 10, "CmnActLock") == 0
            || action.compare(0, 11, "CmnActUkemi") == 0
            || action.find("Down") != std::string::npos;
    }
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::leftReactionIntoOwnMove() const
{
    if (!actionChanged() || isInStun())
        return false;
    if (!previousInStun && !isReactionAction(previousAction))
        return false;
    return !isReactionAction(charData->currentAction);
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::advancedThisFrame() const
{
    // stateChangedCount as well as the name: a move can go straight into another state of
    // the same name, and actionTime then restarts at a number it may already have had.
    return actionChanged()
        || charData->stateChangedCount != previousStateChangedCount
        || charData->actionTime != previousActionTime;
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::isAirborne() const
{
    // The character is "glued" to the ground (y = 0) one frame before actually
    // landing, so it isn't sufficient alone.
    return 0 < charData->position_y;
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::isMovingVertically() const
{
    return 0 != charData->offsetY_2;
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::isIdle() const
{
    if (isAirborne() || 0 < previousPositionY)
    {
        // These actions are air idle, but for the sake of computing ground frame
        // advantage, we will count them as non idle.
        if (::isDoingActionInList(charData->currentAction, airIdleWords))
        {
            // Izanami's float must be considered idle.

            bool isIzanamiFloating = charData->SLOT_unknown1;
            if (charData->charIndex == CharIndex::CharIndex_Izanami
                && isIzanamiFloating)
            {
                return true;
            }

            return !isMovingVertically();
        }
    }

    // The landing post neutral tech is not actionable for 1F. It can be considered
    // part of the tech.
    const std::string currentActionString = charData->currentAction;
    if ("CmnActUkemiLandNLanding" == currentActionString
        && currentActionString != previousAction)
    {
        return false;
    }

    if (isBlocking() || isInHitstun())
    {
        return false;
    }

    if (::isDoingActionInList(charData->currentAction, idleWords))
    {
        return true;
    }

    if (ukemiStaggerIdle == charData->currentAction)
    {
        return true;
    }

    return false;
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::isBlocking() const
{
    return (charData->blockstun > 0 || charData->moveSpecialBlockstun > 0);
}

// --------------------------------------------------------------------------------
bool PlayerExtendedData::isInHitstun() const
{
    return (charData->hitstun > 0
        && !::isDoingActionInList(charData->currentAction, idleWords));
}