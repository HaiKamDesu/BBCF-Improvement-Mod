#include "FrameAdvantage.h"

#include "Game/CharData.h"
#include "Core/interfaces.h"
#include "Game/gamestates.h"
#include "Core/Settings.h"
#include "Core/logger.h"

PlayersInteractionState playersInteraction;
PlayerExtendedData player1;
PlayerExtendedData player2;

// Frame advantage of one exchange: the frames between the moment each player is free to act
// again, + for player 1 acting first.
//
// An exchange starts when both players are busy at once, or when either one is put in
// blockstun/hitstun (a projectile can hit someone whose attacker is already idle). Each player
// is "free" from the first frame it is idle - or, with no idle frame at all, the first frame of
// a move it starts straight out of a reaction: a reversal on the first actionable frame. Until
// 9.0.1 only "both idle on the same frame" ended an exchange, so a dummy-action trigger that
// acts the frame its blockstun ends (panopticon 12-23: Platinum 236C after Susanoo 5B) never
// let one end and the readout kept the previous exchange's number forever.
// Frames in which time stood for either one (frozen by the other's superflash, or hitstop on
// both) are not counted; see the end of the function.
// A player who is free and is hit again, or starts something new while the other is still in
// stun, reopens the exchange (what "both busy again" did before). One that uses its advantage
// (presses a button while the other is still recovering) keeps it.
void getFrameAdvantage(const PlayerExtendedData& player1, const PlayerExtendedData& player2)
{
    PlayersInteractionState& s = playersInteraction;
    const bool isIdle1 = player1.isIdle();
    const bool isIdle2 = player2.isIdle();
    const bool stun1 = player1.isInStun();
    const bool stun2 = player2.isInStun();

    if (!s.started)
    {
        if (!((!isIdle1 && !isIdle2) || stun1 || stun2))
            return;
        s.started = true;
        s.timer = 0;
        s.p1Free = false;
        s.p2Free = false;
    }

    // A free player reopens the exchange by being hit or blocking again, or by starting a move
    // while the other is still in stun (pressure going on: a frame trap starts a new exchange).
    // A move started while the other is still in its own recovery does not: the advantage was
    // already decided the frame this one got free, whatever it does with it.
    const auto busyAgain = [](bool wasFree, bool idle, bool stun, const PlayerExtendedData& p, bool otherStun)
    {
        return wasFree && !idle && ((stun && !p.wasInStun()) || (p.actionChanged() && !stun && otherStun));
    };
    if (busyAgain(s.p1Free, isIdle1, stun1, player1, stun2) || busyAgain(s.p2Free, isIdle2, stun2, player2, stun1)
        || (!s.p1Free && s.p2Free && stun1 && !player1.wasInStun())
        || (!s.p2Free && s.p1Free && stun2 && !player2.wasInStun()))
    {
        s.timer = 0;
        s.p1Free = false;
        s.p2Free = false;
    }

    // How each one got free, for the log line below: 0 not yet, 1 idle, 2 a reversal.
    int how1 = 0, how2 = 0;
    if (!s.p1Free && (isIdle1 || player1.leftReactionIntoOwnMove())) { s.p1Free = true; how1 = isIdle1 ? 1 : 2; }
    if (!s.p2Free && (isIdle2 || player2.leftReactionIntoOwnMove())) { s.p2Free = true; how2 = isIdle2 ? 1 : 2; }

    if (s.p1Free && s.p2Free)
    {
        s.started = false;
        s.frameAdvantageToDisplay = s.timer;
        static const char* kHow[] = { "earlier", "idle", "reversal" };
        LOG(1, "[FrameAdv] exchange ended: P1 %+d (P1 free %s, P2 free %s)\n", s.timer, kHow[how1], kHow[how2]);
        return;
    }
    // Only frames in which time passed for both players count. A player held by the other's
    // superflash (Overdrive, a Distortion) is frozen while the other one's animation plays
    // on, and frames where neither moves (hitstop shared by both) are no one's either. Once
    // a reversal made one of them free, counting those frames against the one still
    // recovering turned an Overdrive out of blockstun into +74 (bananaken 12-25: +84).
    // Hitstop of the busy player alone still counts: a projectile's hitstop on the defender
    // is time the attacker can use.
    const bool timeStood = player1.isHeldByFreeze() || player2.isHeldByFreeze()
        || (!player1.advancedThisFrame() && !player2.advancedThisFrame());
    if (timeStood)
        return;
    if (!s.p1Free) s.timer -= 1;
    if (!s.p2Free) s.timer += 1;
}

void computeGaps(const PlayerExtendedData& player, int& gapCounter, int& gapResult)
{
    playersInteraction.inBlockstring = player.isBlocking() || player.isInHitstun();

    if (playersInteraction.inBlockstring)
    {
        if (gapCounter > 0 && gapCounter <= 30)
        {
            gapResult = gapCounter;
        }
        gapCounter = 0; //resets everytime you are in block or hit stun
    }
    else if (!playersInteraction.inBlockstring)
    {
        ++gapCounter;
        gapResult = -1;
    }
}

bool hasWorldTimeMoved()
{
    if (playersInteraction.prevFrameCount < *g_gameVals.pFrameCount)
    {
        playersInteraction.prevFrameCount = *g_gameVals.pFrameCount;
        return true;
    }

    playersInteraction.prevFrameCount = *g_gameVals.pFrameCount;
    return false;
}

void computeFramedataInteractions()
{
    // isInMatch, not isInMatch: without the call this tested the address of the function,
    // which is never null, so the whole gate was dead and this never returned early.
    if (!isInMatch() && !(*g_gameVals.pGameMode == GameMode_Training || *g_gameVals.pGameMode == GameMode_ReplayTheater))
        return;

    if (!g_interfaces.player1.IsCharDataNullPtr() && !g_interfaces.player2.IsCharDataNullPtr())
    {
        player1.updateCharData(g_interfaces.player1);
        player2.updateCharData(g_interfaces.player2);

        if (hasWorldTimeMoved())
        {
            computeGaps(player1, playersInteraction.p1Gap, playersInteraction.p1GapDisplay);
            computeGaps(player2, playersInteraction.p2Gap, playersInteraction.p2GapDisplay);
            getFrameAdvantage(player1, player2);

            player1.updatePreviousState();
            player2.updatePreviousState();
        }
    }
}
void SetFrameDataShown(bool bar, bool advantage, bool gaps)
{
    Settings::settingsIni.frameHistoryEnabled = bar;
    Settings::settingsIni.frameDataShowAdvantage = advantage;
    Settings::settingsIni.frameDataShowGaps = gaps;
    Settings::changeSetting("FrameHistoryEnabled", bar ? "1" : "0");
    Settings::changeSetting("FrameDataShowAdvantage", advantage ? "1" : "0");
    Settings::changeSetting("FrameDataShowGaps", gaps ? "1" : "0");
}
