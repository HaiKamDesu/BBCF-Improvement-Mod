#include "BotRuntime.h"
#include "Palette/PaletteSlots.h"

#include "Core/crashdump.h"
#include "Core/HighMemoryReserve.h"
#include "BotData.h"
#include "BotCharRules.h"
#include "BotNet.h"
#include "BotEval.h"
#include "BotPipeline.h"
#include "Game/GhidraDefs.h"
#include "Core/Settings.h"
#include "Game/PerformanceMonitor.h"
#include "Core/BuildInfo.autogen.h"

#include "Core/Localization.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/CharData.h"
#include "Game/Playbacks/PlaybackManager.h"
#include "Game/TrainingSide.h"
#include "Game/characters.h"
#include "Game/gamestates.h"
#include "Hooks/hooks_battle_input.h"
#include "Input/LocalInputManager.h"
#include "Network/RoomManager.h"

#include <miniz.h>

#include <Windows.h>
#include <share.h>
#include <io.h>
#include <algorithm>
#include <map>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <thread>
#include <unordered_map>
#include <malloc.h>
#include <new>
#include <xmmintrin.h>
#include <intrin.h>
#include <unordered_set>
#include <set>
#include <tuple>
#include <vector>
#include <numeric>
#include <functional>
#include <Windows.h>
#include <detours.h>

namespace BotRuntime
{
namespace
{
	// One recorded situation, from the player's side, and what they pressed next. Positions
	// are mirrored so that "forward" is always +x, and the input is stored the same way.
	// 50 bytes: a big bot holds millions of these in a 32-bit process, so actions are ids into
	// the model's dictionary, positions are 1/10 px, and the input is the battle word's low
	// byte (direction digit | A 0x10 | B 0x20 | C 0x40 | D 0x80).
	constexpr int kPos = 100;   // game units (1/1000 px) per stored unit
	constexpr uint16_t kNoAction = 0xFFFF;
	constexpr int kCaseMech = 8;   // mechanics columns a case keeps
	struct Case
	{
		uint16_t selfAction, oppAction;
		int16_t dx;          // opponent x - own x, + = in front
		int16_t selfX;       // own x, + = towards the wall in front
		int16_t selfY, oppY;
		int16_t selfTime, oppTime;
		int16_t hpLead;      // own life - opponent's life
		uint16_t run : 15;   // frames the recording has run without a break before this one:
		                     // cases[i - k] is k frames earlier when run >= k
		uint16_t facingLeft : 1;   // while loading only: the input still needs mirroring
		uint16_t helper;     // the opponent's nearest helper (projectile, trap, puppet), kNoAction = none
		int16_t helperDx, helperDy;   // where it is from the player, + = in front / above
		uint16_t ownHelper;  // the player's own nearest helper, kNoAction = none
		uint8_t nextInput;   // input on the following frame, forward = 6
		uint8_t heat : 7;    // heat / 100
		uint8_t helperLive : 1;   // its hitbox is out
		uint8_t oppChar : 6;
		uint8_t helperCount : 2;  // opponent helpers on screen, 3 = three or more
		uint8_t selfStun : 2, oppStun : 2;   // 0 none, 1 hitstun, 2 blockstun
		uint8_t selfAir : 1, oppAir : 1;
		uint8_t last : 1;    // 1 = the recording does not continue after this frame
		uint8_t odFull : 1;  // Overdrive available
		// The combo the frame is part of (ComboTrack): the own move that landed the first hit
		// (kNoAction outside a combo) and the hitstun that hit gave. A counter hit, a crouching
		// or an airborne opponent all show in that number, and decide which combo is possible.
		uint16_t starter;
		uint8_t startStun;
		uint8_t startCounter;    // that first hit: bit 0 counter hit, bit 1 Fatal counter
		uint8_t selfHp, oppHp;   // life / 64: what a combo is worth depends on who dies to it
		uint16_t next;           // the own action the recording goes on to (kNoAction: it ends first)
		uint8_t selfMatchPoint : 1, oppMatchPoint : 1;   // one round from taking the match
		uint8_t astral : 1;      // his Astral Heat is available (the game's own test)
		uint8_t finisher : 1;    // within the last 5 seconds of a round he then won by knockout
		uint8_t odOn : 1, oppOdOn : 1;   // in Overdrive (OdTrack): the routes are different ones
		uint8_t ownHelperCount : 2;      // the player's helpers on screen, 3 = three or more
		// The characters' own mechanics (BotData::FrameMech): the columns in use in this bot's
		// recordings (Model::mechColumn), each scaled to 0..255 over the range it had there.
		uint8_t mech[kCaseMech];
		// Where the player's own nearest helper is from the opponent (10 px, + = beyond them as
		// the player faces): a graviton, a trap or a summon acts on the opponent, so its place
		// relative to them decides what a combo can do.
		int8_t ownHelperOx, ownHelperOy;
		// Vertical speed (2 stored units per frame, + = up): a jump-in that hits on the way
		// down lands into a ground combo, one at the top of the jump goes on in the air.
		int8_t selfVy, oppVy;
		// Recording version 5 (BotData::FrameObj): the opponent's first object when it is one with
		// a body (a puppet, a summon, a set trap: it stays in that slot while it lives), where it
		// is from the player (10 px, + = in front / above), and how long each side's first object
		// has been out (4 frames per unit, up to 60: a trap about to go off, a fresh summon).
		uint16_t oppObj;         // kNoAction = none
		int8_t oppObjDx, oppObjDy;
		uint8_t ownAge, oppObjAge;
		// Frames the own first object (the puppet) has been in its current action (up to 255),
		// counted like selfTime: a puppet's attack connects at one frame of its move, so a combo
		// with it is timed against this. 0 when it has none.
		uint8_t ownObjTime;
		// Recording version 6 (BotData::FrameComboPacked): the combo the opponent is taking, as the
		// game counts it - frames into it / 4 (up to 255: the game shortens hitstun at 120, 300,
		// 480 and 660) and the damage scaling left (percent). 0 / 100 outside a combo.
		uint8_t oppComboTime4;
		uint8_t oppProration;
		// Recording version 7 (BotData::FrameVictim): what other characters' moves have left on
		// each player, VictimBits: cursed, pulled, slowed, magnetised (own, then the opponent's;
		// the opponent's bit 2 is slowed or frozen). 0 before version 7.
		uint8_t victim;
	};
	static_assert(sizeof(Case) == 64, "BotRuntime::Case layout");

	// Characters stop at x = +-kWall (game units / kPos) on every stage: measured on recordings.
	constexpr int kWall = 18650;

	// Whether a side is in Overdrive, counted the same way over a recording and the live fight
	// (CharData::overdriveTimeleft reads 0 in fights): from the start of an Overdrive until its
	// meter moves again. Activation drops the meter to what is left and it stays there while
	// the Overdrive runs; afterwards it fills again.
	// The Overdrive time left (CharData +0x1C0; the header's overdriveTimeleft is not at that offset).
	int32_t OdTimeLeft(const void* charData)
	{
		__try { return *(const int32_t*)((const char*)charData + 0x1C0); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}

	struct OdTrack
	{
		bool on = false, inBegin = false;
		int32_t meter = 0;
		int age = 0;   // frames since it began (the game's time left is not recorded: 2026-11-24)
		bool Tick(uint32_t actionHash, int32_t od)
		{
			static const uint32_t ground = BotData::HashAction("CmnActOverDriveBegin");
			static const uint32_t air = BotData::HashAction("CmnActAirOverDriveBegin");
			const bool begin = actionHash == ground || actionHash == air;
			if (begin)
			{
				if (!on)
					age = 0;
				on = true;
			}
			else if (on && !inBegin && od != meter)
				on = false;
			if (on)
				age = (std::min)(age + 1, 1020);
			inBegin = begin;
			meter = od;
			return on;
		}
	};

	// Which combo a frame belongs to, counted the same way over a recording and over the live
	// fight: it starts when the opponent goes into hitstun and ends kComboGap frames after
	// they leave it (hitstun lapses for a frame or two between some hits of one combo).
	constexpr int kComboGap = 12;
	struct ComboTrack
	{
		uint16_t starter = kNoAction;
		uint8_t stun = 0, counter = 0;
		int out = kComboGap;   // frames the opponent has been out of hitstun
		int age = 0;           // frames since the first hit
		void Tick(uint16_t selfAction, int oppHitstun, uint8_t oppFlags)
		{
			if (oppHitstun > 0)
			{
				if (starter == kNoAction)
				{
					starter = selfAction;
					stun = (uint8_t)(std::min)(oppHitstun, 255);
					counter = (uint8_t)((BotData::CounterHit(oppFlags) ? 1 : 0) | (BotData::FatalCounter(oppFlags) ? 2 : 0));
					age = 0;
				}
				else
					++age;
				out = 0;
			}
			else
			{
				if (starter != kNoAction)
					++age;
				if (++out >= kComboGap)
				{
					starter = kNoAction;
					stun = 0;
					counter = 0;
					out = kComboGap;
				}
			}
		}
	};

	int16_t Clamp16(int v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
	int8_t Vy(int y, int before) { const int v = (y - before) / 2; return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v); }

	// Cases in 64k chunks: no single huge allocation, which a fragmented 32-bit address space
	// may not have (a 600-replay bot is ~5 million cases).
	class CaseStore
	{
	public:
		Case& operator[](size_t i) { return m_chunks[i >> kShift].get()[i & kMask]; }
		const Case& operator[](size_t i) const { return m_chunks[i >> kShift].get()[i & kMask]; }
		size_t size() const { return m_count; }
		bool empty() const { return m_count == 0; }
		Case& push()
		{
			if ((m_count & kMask) == 0)
			{
				// on a cache line each: a case is one line (64 bytes), not two
				Case* chunk = static_cast<Case*>(_aligned_malloc(sizeof(Case) * (kMask + 1), 64));
				if (!chunk)
					throw std::bad_alloc();
				m_chunks.emplace_back(chunk);
			}
			return (*this)[m_count++];
		}
		// The search reads cases scattered over hundreds of megabytes: asking for the next ones
		// early hides most of the memory wait.
		void Prefetch(size_t i) const { _mm_prefetch((const char*)&(*this)[i], _MM_HINT_T0); }
	private:
		static constexpr size_t kShift = 16, kMask = (1u << kShift) - 1;
		struct AlignedFree { void operator()(Case* p) const { _aligned_free(p); } };
		std::vector<std::unique_ptr<Case, AlignedFree>> m_chunks;
		size_t m_count = 0;
	};

	// What the live fight looked like a few frames back, for the history part of the cost.
	struct Snap
	{
		uint16_t selfAction, oppAction;
		int16_t dx;
	};
	constexpr int kHistory = 64;
	constexpr int kLagCount = 5;
	constexpr int kLags[kLagCount] = { 4, 8, 16, 30, 60 };

	// The weights of the match cost. Found by a coordinate search on held-out replays
	// (replayai_bench.py, numbers in the Ghost Bots development notes): how often the best match's next
	// move is the move the player really made next.
	struct Weights
	{
		// stage 1: the situation now
		float selfAction = 60, selfTime = 1.0f;      // different own action / per frame into it (<= 40)
		float oppAction = 30, oppTime = 1.0f;
		float dx = 1.0f / 120, selfX = 1.0f / 500, selfY = 1.0f / 100, oppY = 1.0f / 100;   // per stored unit
		float selfStun = 25, oppStun = 25, selfAir = 15, oppAir = 15;
		float heatLack = 10;     // the player had 1000+ more heat than the bot has
		// Another matchup. A bot built on several matchups (thin data for each) measured on its
		// mixed held-out replays: 12 / 30 / 60 -> neutral next move his 43% / 48% / 52%, all
		// situations 67 / 68 / 69%, no loss elsewhere. Still a cost, not a filter: a matchup with
		// no close precedent of its own falls back on the others.
		float oppChar = 60;
		// stage 2: how it got here and what is at stake
		float history[kLagCount] = { 24, 12, 12, 24, 12 };   // per mismatch (own, opponent) at each of kLags
		float dxHistory[kLagCount] = { 0, 1.0f / 120, 1.0f / 120, 0, 0 };
		float hpLead = 3.0f / 1000, odFull = 8, heat = 6.0f / 25;
		// in a combo: another starter, per frame of difference in the hitstun the first hit gave
		// (<= 20), and per 64 life of difference for each side (<= 60)
		float starter = 40, startStun = 1.5f, oppHp = 0.2f, selfHp = 0.1f;
		float counter = 30;      // the first hit was a counter hit (or a Fatal) in one and not the other
		// What he can spend decides what he does: a recording made with Overdrive / Burst ready
		// when the bot has none (or the other way round), or with meter in another band
		// (under 50, 50 to 99, 100: a super costs 50), is a different situation.
		float odGate = 30, heatGate = 30;
		// ... and so does whether the opponent is about to die: under about 1000 life (anything
		// kills), under about 2500 (a combo kills), or neither.
		float killGate = 30;
		// ... and whether he is: under about 1000 / 2500 life himself (a last Overdrive, a
		// Burst, a gamble: what he does there he does not do at full life).
		float dieGate = 0;
		// The score: an Astral Heat is on offer in one and not the other; either side is one
		// round from the match in one and not the other.
		float astralGate = 40, matchPoint = 10;
		// With the opponent about to die (under ~1500 life), what he did when he finished a
		// round is the precedent; anything else costs this.
		float finish = 25;
		// A character mechanic (a gauge, a stock, a mode) a third of its range away or more.
		float mech = 6;
		// Per state another character's move left on either player (Case::victim: cursed, pulled,
		// slowed / frozen, magnetised) that differs. Recording version 7+; 0 = not compared.
		float victim = 0;
		// What the recording had pressed on this frame is not what is pressed now (held back,
		// held a button...): taking it over would change the input for no reason of his.
		// 96 (was 24): scorecards +1.0 / +1.7 on Kam's and Heythan's bots, +0.2..+1.9 on the
		// 25..100-replay cuts (the Ghost Bots development notes, 2026-11-16); the bot changes inputs less often.
		float inputCont = 96;
		// the opponent's nearest helper
		// (there or not; which one; where it is from the player, capped; these lifted the
		// held-out agreement on frames with a helper on screen from 25.9% to 28.9%)
		float helper = 25, helperAction = 20, helperDx = 2.0f / 120, helperDy = 1.0f / 100;
		float helperLive = 0, helperCount = 0;       // measured: no gain
		float ownHelper = 8;                         // the player's own helper is a different one
		// Overdrive running on the player's side in one and not the other: its routes are other
		// routes. Measured on hits landed in Overdrive (Heythan Ragna, 141 held-out windows):
		// 67% -> 75% of combos reach 80% of his damage, 16% -> 11% under half; no change for
		// a Kokonoe whose Overdrive routes were already right (93%). The opponent's: no gain.
		float odOn = 40, oppOdOn = 0;
		// The corner: how far the opponent is from the wall behind them and the player from the
		// wall behind them, per stored unit (0.1 px) up to cornerCap; times cornerCombo in a combo.
		float corner = 0, selfCorner = 0, cornerCap = 6000, cornerCombo = 1;
		// The player's own helper: per 10 px of its place from the opponent (both have one), and
		// per helper of difference in how many are out. A Kokonoe graviton pulls the opponent
		// while it is out: corner combos of two Kokonoe players, 59% -> 74% and 72% -> 74..81%
		// (repeat runs) reaching 80% of the player's damage; Ragna unchanged.
		float ownHelperPos = 1, ownHelperCount = 10;
		// Recording version 5: the opponent's puppet / summon / trap there or not, which one, per
		// 10 px of its place from the player; and per 4 frames of difference in how long each
		// side's first object has been out (both capped at 240 frames).
		float oppObj = 20, oppObjAction = 10, oppObjPos = 1, objAge = 0.5f;
		// Per year the recording is older than the bot's newest one of the same matchup (up to
		// three years, Model::Age): players change, the newest games are the best precedent.
		// Measured 0 / 10 / 30 on each bot's newest held-out replays: no loss anywhere,
		// tell-apart 0.619 -> 0.601 at 30 on one bot, flat on another; 20 keeps an old-heavy
		// bot from leaning only on its few new games.
		float recency = 20;
		float foreign = 30;          // a moment from another player's recording (BotData::kForeignMark)
		float foreignNew = 100;      // ... in or going into a move the player himself never used
		float dxCombo = 1;   // the distance and both heights count this many times more in a combo
		// In a combo, the history from before its first hit (the neutral that led to it) counts
		// this many times: the starter already says how the combo began.
		float historyPre = 1;
		float vy = 0;        // per unit of difference in either side's vertical speed (2 stored units / frame)
		// ... in a combo only. The same air normal hits from an air dash (flat) or from a jump on
		// its way down (Carl's j.B: 0 vs ~100 units, 20 px a frame); his recorded follow-up (j.C)
		// comes out only from the first, the second lands before it (replayai_drop_cases, Xcal's
		// Carl, 2026-11-23: j.B > j.C landed 345 of 359 by him, dropped by the bot from a fall).
		float vyCombo = 0;
		// An opponent's projectile / trap with its hitbox out, close (helperClose px or less)
		// in one and not the other: ranked in the first stage, so the moments with a live
		// threat next to him reach the shortlist at all (the helper terms are second stage).
		// (helperClose is in stored units, 0.1 px: 2600 = 260 px. It was 260 - 26 px, a projectile
		// already touching him - until 2026-11-23.)
		float threat = 0, helperClose = 2600;
	};
	Weights g_weights;   // fixed in normal use; the evaluation (BotEval plans) may set them
	// Choosing: how flat the pick among the options is, how far the followed recording may
	// drift before the bot looks for another, and how much better another must be to switch.
	float g_temperature = 6.0f;
	float g_followMax = 60.0f;
	float g_switchMargin = 45.0f;
	// (Outside combos the bot stays on a recording longer: the recorded opponent and the live one
	// part ways almost at once, and at 30 / 20 it changed recording ten times a second, pressing
	// more than he does. In combos the stricter values reproduce more of his combos.)
	// In a combo (the opponent is being hit) the same two, and whether the recording being
	// followed is kept even when the network's plan has moved to another move: one of his own
	// combos played through, not a new decision every move.
	float g_followMaxCombo = 30.0f;
	float g_switchMarginCombo = 20.0f;
	// Outside combos, a recording is not followed into a move of his (not walking, guarding...)
	// that answered another opponent move than the live one: see reactsElsewhere. 0 = off.
	float g_reactGuard = 1.0f;
	// guardHold (2026-12-02, goal phase 2): a followed recording whose player LEAVES GUARD (walks, jumps, dashes) on the
	// next frames while its opponent was doing another move than the live one, and the live opponent is attacking, is
	// not kept: search. reactsElsewhere only caught a button press. Heythan's real fights: releases copied from a
	// recording whose opponent was idle while the live one attacked were hit 13.7% of the time, same move 3.4%.
	// 1 = any other move in the recording, 2 = only a recording whose opponent was idle. 0 = off.
	float g_guardHold = 0;
	// In a combo, the follow limit while the recording is consistent with the fight (same own
	// move within 2 frames, the opponent in the same stun): 0 = off (followMaxCombo only).
	float g_comboChunk = 0.0f;
	// A puppet character's combo begun by the puppet while he himself stands, walks or guards
	// (Nirvana hits while Carl walks): its starter is the puppet's action, not his common one
	// (which made every such combo one kind, and alike to a walk-in). Read when a bot loads.
	float g_puppetStarter = 0.0f;
	// The frame a combo of the bot's begins (its first hit landed) and the recording it follows
	// is not in a combo from the same move: the candidates are his own combos from that move
	// (Model::comboStarts), as a punish chance is matched against his punishes. 0 = off.
	float g_confirmPool = 0.0f;
	// Combo envelopes (V3, the Ghost Bots development notes): in the confirm pool, a combo of his whose measured
	// envelope does not reach the situation now costs this much more (times 1 - its chance of
	// working), the chance falling off over envelopeScale px past each edge. 0 = off.
	float g_envelopeW = 0.0f;
	float g_envelopeScale = 15.0f;
	// Combo envelopes, as a guard (V3b): when his combo begins and the recording the bot follows goes
	// into a measured combo of his whose chance from here is under this, the bot takes the best of his
	// combos from the same move that is over it instead. Every other combo plays as before. 0 = off.
	// (V3a, the whole confirm pool re-ranked with the envelopes, dropped 2.5 points more: re-picking
	// every combo loses what following the recording into the hit gets right.)
	float g_envelopeGuard = 0.0f;
	// Combo envelopes, late inputs: when his combo begins and the route the bot follows was measured to
	// survive fewer than this many frames of late inputs, the best of his combos from the same move
	// that survives at least this many instead (with input delay the bot's presses arrive a frame or
	// more late). 0 = off.
	float g_lateGuard = 0.0f;
	int g_envelopeSwaps[3] = {};   // guard: no measured alternative, swapped, his own was fine
	// Test plans (BotEval "set holdoutAlso <mask>"): more replays left out besides the holdout's own remainder,
	// one bit per remainder (bit r = every replay with index % mod == r): a fold the bot never saw.
	float g_holdoutAlso = 0.0f;
	float g_comboCommit = 0.0f;
	// The network's plan wavers from frame to frame. 1 = it can pull the bot off the recording
	// it is following on any frame (which made it jump recordings ten times a second outside
	// combos and press far more than he does); 0 = only as a new own move starts.
	float g_planFollow = 0.0f;
	float g_planIndex = 1.0f;   // look up the recordings that lead to the planned move directly
	// A punish chance he takes (Model::punishable: his blockstun just ended, the opponent is
	// still in a move he punishes) is matched against his recorded punishes (punishStarts)
	// instead of the usual candidates, where such moments are too rare to reach the top.
	float g_punishPool = 1;   // on by default since 2026-12-07 (mark 20, six-bot ladder)
	// punishHold (2026-12-07, Kam's marks 5 and 20: blocked DP not punished): a punishPool pick is kept this many frames
	// (as a search switch keeps g_commitFrames); without it the next frame's search went back to the recording he crouched in.
	float g_punishHold = 30;
	// punishReach (2026-12-07, mark 5): a punish candidate recorded more than this many px from the live spacing is not
	// taken (a back throw picked 34 px from Jin's DP whiffed). 0 = off.
	float g_punishReach = 40;
	float g_punishEdge = 1, g_breakReach = 0, g_searchReach = 0, g_superKeep = 0, g_superHold = 0, g_gateReach = 0, g_wallCommit = 0, g_stepEdges = 129;   // stepEdges 129 by default since 2026-12-10 (1 since 12-09 for mark 13; 128 for mark 11, six-bot ladder; 3 cost _24 Combos -5.5). Bits: 1 spacing (routeBreak, killRelax 2), 2 timing (reqSinceHit), 4 whole-route fit at the commit, 8 unmeasured steps do not fit, 16 the combo gate spacing, 32 the combo gate heights, 64 a more recent live hit passes the timing check, 128 steps measured to need the wall nearer: whole-route fit at the commit, 256 the same in routeBreak, 512 the same in the combo gate (tests; 128|256|512 cost _24 Combos -6.2 on 12-09)   // punishEdge on by default since 2026-12-09 (mark 5, six-bot ladder)   // 2026-12-09 (mark 5): see punishReaches
	// An opponent's projectile coming in range (Threatened: hitbox out, within helperClose) is
	// answered from his own answers to that same projectile (Model::threatStarts: any pair of moves,
	// close to where it is now), not from the usual candidates, which match the pair of moves and
	// almost never have the projectile (Jaogetsu's Nine followed recordings with nothing coming 65%
	// of the time and was hit by twice his share of Platinum's items, 2026-11-23). An answer that got
	// him hit within 40 frames costs threatHitCost more. 0 = off. On (2026-11-23): bot against bot,
	// Jaogetsu's Nine vs Clamp's Platinum, three off/on pairs of 216k frames each: hit by the other's
	// projectiles 34.6% -> 30.3% (Platinum 36.8 -> 30.3%, lower in every pair; Nine 31.9 -> 30.1%),
	// damage dealt / taken unchanged.
	float g_threatPool = 1;
	// In a combo, a recorded frame whose combo dealt little more from there costs this much per 1000
	// of damage short of 3000 (Context). Half of a Nine bot's dropped combos followed a recording
	// where the player's own combo ended at that very point (his drop, an unconfirmed poke, an early
	// ender), 2026-11-23: the bot played the route right, the route was a short one. 0 = off.
	// 60 (paired defend exams, same hits): Jaogetsu's Nine dropped 4.6 points less [-8.4, -0.4] for
	// 21% more damage, Heythan's Ragna 3.7 less [-6.5, -0.9] for 9% more; 120 and 200 gained less.
	float g_comboLeftW = 60;
	// In Overdrive, per 4 frames of difference in how long it has been running, live against the
	// recorded frame: an Overdrive route needs the time it had left (the time itself is not in the
	// recordings: the field is 0 in every frame). 0 = off.
	float g_odAgeW = 0;
	int g_liveOdAge[2] = {};
	// In Overdrive, per 2 frames of difference in the time it has left (CharData +0x1C0), live
	// against the recorded frame - recordings made from 2026-11-24 on only (older ones hold 0 and
	// are left alone). An Overdrive route is only a route with the time it needs. 0 = off.
	float g_odLeftW = 0;
	// In a combo, per px the live spacing is outside the reach of the recorded next move (Model::reach),
	// beyond reachTol px: the recording would go on with a move he never continued into from here.
	float g_reachW = 0, g_reachTol = 15;
	int g_reachChecks[2] = {}, g_reachOut[2] = {};
	int g_liveOdLeft[2] = {};
	// comboLeft counts a recorded combo only while the opponent could not act (2026-11-24): the
	// first frame out of hitstun in the air (he can tech), blocking, or on his feet ends it - a
	// gap the recorded opponent did not take is not a combo a live one cannot escape. 0 = the
	// old rule (a gap of up to 20 frames out of hitstun is still the combo); 2 = only while he is in
	// hitstun (a knockdown out of hitstun can be teched on landing as well).
	// 2 since 2026-11-24: paired defend exams Betadood -4.8 points dropped [-8.1, -1.4] and +9.8%
	// of his damage, Heythan -2.6 [-4.4, -0.8] and +8.6%; live bot against bot, Kam's Kokonoe's
	// missed hits 35% -> 25% and Betadood's damage 79% -> 93% of his median (the Ghost Bots development notes).
	float g_trueCombo = 2;
	// In a combo, a recording whose spacing or heights are more than comboGateTol px from the
	// live ones costs comboDxGate per px beyond that (stage one): 45% of the noted drops of the
	// 11-24 session were hits that missed because the bot took, at its first hit, the player's
	// combo from a recording 50-250 px off (replayai_drop_pinpoint). 0 = off.
	// On since 2026-11-24 with comboGateHard and entryResync: live in a matchup both bots had recorded,
	// Heythan's Ragna 28.1% -> 25.0% dropped and Kam's Kokonoe 29.9% -> 25.7%, damage up on both.
	float g_comboDxGate = 2, g_comboGateTol = 30;
	// ... and as a filter on the final options: in a combo, only recordings within comboGateTol px
	// of the live spacing and heights are options when the shortlist has any (2026-11-24: at the
	// noted drops' first hits his recordings had the same moment at the bot's spacing 104 times
	// out of 105, but the full cost and the weighted pick still took ones 50-250 px off). 0 = off.
	float g_comboGateHard = 1;
	// Within entryWindow frames of a combo's first hit: do not keep following a recording that is off
	// from the live spacing or heights by more than comboGateTol (search instead). 0 = off.
	float g_entryResync = 1, g_entryWindow = 6;
	// Switch timing in a combo (see the search): 1 = on. And the cost of a recorded continuation that
	// goes on only through a techable gap.
	float g_switchTiming = 1, g_gapRouteW = 150;
	uint16_t g_switchedIn[2] = { 0xFFFF, 0xFFFF };
	// moveResync: in a combo, the last frames before the followed move ends where a switch still
	// reaches the next move on time (lead+1 .. lead+moveResync): a recording off the live spacing or
	// heights by more than comboGateTol is searched past once per move. 0 = off.
	float g_moveResync = 0;
	// pressGate (2026-12-01, Kam's mark 22): the switch-timing hold keeps a recording switched to during a long move
	// without any spacing check; when that recording presses a button within the input lead from a spacing (or a
	// height) more than this many px off the live one, search instead. Carl's AirJumpAssault slide: the held
	// recording was in the corner (opponent stopped at 163 px), live midscreen at 720 px - 6C whiffed, he teched. 0 = off.
	float g_pressGate = 150;
	// throwGate (2026-12-07, Kam's 12-03 mark 19): out of a combo, the followed recording starts a throw within the lookahead
	// while the live spacing differs from the recorded one by more than this (x10, like pressGate): search instead. The
	// run-up throw kept the recording's timing after barrier pushback widened the gap (151 recorded, 211-262 live): whiffed.
	float g_throwGate = 0;
	// throwReach (2026-12-07, mark 19): out of a combo, a throw about to start from farther than the player's own throws grab
	// from (90% of his grabbing throws started closer; play_guy: <180 px 87% grabbed, 180-219 7%, 220+ none) walks forward
	// instead of pressing it, as a player keeps running until in range. Value = margin in px over that reach (0 = off).
	float g_throwReach = 1;   // on by default since 2026-12-07 (mark 19, six-bot ladder)
	// comboStick: in a combo, a followed recording that still matches the live fight (both moves and
	// their frames, the opponent's state, spacing and heights within comboGateTol) is kept without a
	// search - also on the frame its next move starts - unless his own combo ends there. 0 = off.
	float g_comboStick = 0;
	// gapExit: in a combo, a followed recording whose true combo is over (its last hit within hitstun
	// has landed) but which goes on through a gap the recorded opponent did not take is not followed
	// blindly: search (gapRouteW then weighs every route alike). 0 = off.
	float g_gapExit = 0;
	// entryHitKind: within entryWindow of a combo's first hit, a followed recording whose opponent was
	// hit another way (another hit reaction: standing / crouching / air, counter) is searched past -
	// the same opener on a crouching or counter-hit opponent pushes back and lasts differently, and
	// the recorded route for the other kind of hit misses (bot-vs-bot 11-24: 5B on a crouching 2C
	// followed a standing-hit recording; distance 110 live vs 221 recorded by its 3C). 0 = off.
	float g_entryHitKind = 0;
	// gapAheadW: in a combo, the cost of a candidate whose recorded combo from there deals part of its
	// damage after a gap the opponent could have teched (comboLeft > comboLeftHit): priced when the
	// route is chosen, not once the gap is next (gapRouteW, where every route left has it). 0 = off.
	float g_gapAheadW = 0;
	// entryFresh: within entryWindow of a combo's first hit, a followed recording whose own combo is
	// further along (combo time off by more than entryFresh x 4 frames) is searched past: the game's
	// hitstun decay and proration are another combo's there (2026-11-25, bot-vs-bot: entering on a
	// recorded first hit dropped 27%, on a recording 2-30 frames into a combo 37%, 31+ 46%). 0 = off.
	float g_entryFresh = 0;
	// Why the same hit gives another hitstun live (2026-11-25, 3,419 hits the bot landed with the move
	// the recording landed on the same frame: 13% off by more than 2 frames, all but 6 of them explained):
	// the game's hitstun decay (the opponent's combo time differs: 74% of those against 43% of the hits
	// that matched) and counter hits (24% against 0%). A route only fails when the live hit gives LESS:
	// the live combo is further along than the recorded one, or the recorded hit was a counter hit and
	// the live one is not.
	// decayGate N: in a combo, a recording whose combo time is more than 4N frames behind the live one is
	// not followed (searched past) and not picked while one that is not exists. 0 = off.
	// counterGate: the same for a recording whose combo started on a counter hit when the live one did not.
	float g_decayGate = 0, g_counterGate = 0;
	// routeCommit: once a combo's entry is settled (past entryWindow), the recording followed is played to
	// the end of its true combo without re-deciding - a player picks the whole route at the confirm and
	// plays it. It breaks off only when the bot is hit, the opponent blocks or the recording ends; the rest
	// of that combo is decided as usual. 0 = off.
	// On by default (2026-11-25), for bots with a route model only (routescore*.bin; the others play as before):
	// routeCommit 5 + routeOptions 15 + routeScore 2 + routeBreak 1. Live bot vs bot (delay 2, ~950 combos an
	// arm): dropped 30.7% against 31.9 / 30.7%, missed hits 14.8 against 15.6%, damage 110 against 95% of his
	// median; the defend exam on held-out moments: dropped 23.4 -> 18.3%, damage +29%.
	float g_routeCommit = 5;
	bool g_routeCommitSuspended = false;   // EvalSuspendRouteCommit
	float g_routeRecommit = 0;   // 1: a combo whose committed route played out gets another commit point
	float g_routeOptions = 15;   // routeCommit 5: how many of his same-opener routes are the options (up to kPickOptions - 1)
	// routePick 1 (with routeCommit 5): the same-opener route whose recorded hitstun at this frame is closest
	// to the live one - the route recorded under the same hit (decay, counter, standing / crouching / air).
	// 892 commit points, every option played out (2026-11-25): strict damage 1051 against 934 playing as usual.
	float g_routePick = 0;
	float g_airLead = 0;
	float g_routeMinFrac = 0;   // see routeCommit 5
	bool g_selfVyCarried[2] = {};
	float g_vyCarry = 0;   // vertical speeds carried through frames frozen in place (hitstop): airGate compared 0 with 0 there (2026-12-02)
	float g_airGate = 999, g_airGateVy = 3;   // the spacing filter's relative-height (px) and vertical-speed tolerances in the air
	float g_routeBreak = 1;   // 1: a committed route that parted from the live combo is left (see routeCommit)
	int g_routeDrift[2] = {};
	int g_routeLeft[2] = { -1, -1 };
	bool g_routeRelaxed[2] = {};   // the committed route came in through killRelax: routeBreak waives reqSinceHit too
	int g_routeHolds[2] = {}, g_routeBreaks[2] = {};
	bool g_lastCommitPoint[2] = {};
	// routeScore: at the commit point, the route among the options whose recording dealt the most, of those
	// the route scorer gives at least routeScoreMin of doing what the recording did (else the likeliest).
	float g_routeScore = 2, g_routeScoreMin = 0.5f;
	// routeWiden (2026-11-27): when none of his routes from this opener sits within the spacing gate, the gate
	// widens x2, x4 .. up to this factor and keeps the nearest band - it used to drop the filter and commit routes
	// recorded at another height (Rachel 6A on a high opponent: his 4B, the bot his low 5B that whiffs). 1 = off.
	// Measured 11-27 on Rachel (8 seeds, held-out): 27.2% vs 27.0% off, her high-6A 5B count unchanged - the 5B
	// routes pass the gate on their own (his own high 6A > 5B, which drops for him too). Off.
	float g_routeWiden = 1;
	// followRate (2026-11-27): his combos from this opener near the live spacing, grouped by what he did next; a
	// route whose next move went on less often than the best next move's by more than this margin is dropped
	// (Rachel 6A on a high opponent: his 4B went on 7 of 7, his 5B 1 of 4; the bot took the 5B). 0 = off.
	// Measured 11-27 (held-out half, followRate 0.25 vs 0): Rachel 26.2 vs 27.0-27.2 (8 seeds), Xcaliburbladez
	// 27.4 vs 28.3, Division 21.0 vs 21.9, Heythan 13.2 vs 13.4 (3 seeds each). On.
	float g_followRate = 0.25f;
	// followHit (2026-11-29, Kam's mark 37: Litchi's one whiffed 3C after 2B counted as a route that "went on" - his
	// whole combo, the 2B's own damage, passed half the median): a route went on only if damage still landed from
	// the frame its next move started (the looser combo measure: an OTG after a knockdown counts). 0 = the old test.
	float g_followHit = 0;
	// Route requirements (2026-11-28, Kam's 46 noted drops): what a recording's combo from here needs, read off the
	// recording itself, against the live fight - a candidate route / combo frame that fails one is not taken.
	//  reqGauge: the heat it spends ahead (its own dip below the heat it had) and an Overdrive it starts
	//  reqWall: the opponent's distance to the wall behind him, within this many px (both capped at reqWallCap px)
	//  reqHitstun: the live opponent has no more than this many frames less hitstun left than the recorded one
	//  reqReaction: the opponent is in the same hit reaction
	//  reqObject: the own object (Litchi's staff, a puppet...) in the same state
	//  reqReentry: no frame of a recording stretch the combo already played (it looped back into it)
	//  reqBreak: a held route that stops meeting them is left
	// hitAlign (2026-11-28): a live hit in a combo lines the followed recording up on its own nearest hit (within
	// +- this many frames), so its next presses come as timed from the real hit, not from where the copy drifted.
	float g_hitAlign = 0;
	float g_stunAlign = 3;   // max frames a held combo recording is advanced to the live opponent's hitstun (mark 12)
	int g_prevOppHp[2] = {}, g_hitAligns[2] = {};
	float g_reqContinue = 0;   // in a combo, only frames whose own combo goes on (true-combo damage left > 0)
	// Measured 11-28 (five noted bots, 4 seeds, half B): gauge + hitstun 4 + reaction + reentry + break cut drops on
	// Betadood 17.1 -> 14.4%, Zubreska 25.8 -> 24.1, Guaripolo 18.4 -> 16.1, Relius and Litchi unchanged: on. Wall and
	// object: as common in combos that worked as in drops (the audit, D:\Temp\tc\drop_audit.py): off.
	// reqSinceHit (2026-11-28): in a combo, a frame whose recording is more than this many frames further from (or
	// nearer to) his last hit than the live combo is from the live last hit is not switched to - the audit's timing
	// drops were moves started early, nearly all right after a switch. 0 = off.
	// reqObjectState (2026-11-28): the own object in the same state - none / on the character (within ~60 px) / out
	// on the field (Litchi's staff in hand or placed: her moves change with it; its exact action changes every frame,
	// so reqObject's equality was as common in combos that worked). 0 = off.
	// Measured 11-28 (five noted bots, 4 seeds, half B, with reqSinceHit 2): Litchi 24.1 -> 21.9%, the rest unchanged: on.
	float g_reqObjectState = 1;
	// reqFollow (2026-11-28, Kam's mark 1 played again): the requirements also on the recording the bot simply follows
	// in a combo (no route held, no search) - a next frame that fails one (the opponent has less hitstun left than
	// in that recording) makes it search, instead of riding the recording past the end of the live hitstun.
	// On (2 = reaction only) since 2026-11-29 with gateWiden 1, reqMotion and burstCut: Kam's marks 1, 47 and 5 replayed
	// went 4/4, 4/4 and 1/4 bad -> 0/4; five noted bots, 4 seeds: 876/4231 -> 875/4229 dropped (the Ghost Bots development notes).
	float g_reqFollow = 2;
	float g_followMargin = 0;
	float g_hitstopPhase = 0, g_killRelax = 0;
	// killTrue (2026-12-09, Kam's 12-03 mark 2): a route kills only on the damage it deals while the opponent stays in a hit
	// reaction (Model::comboLeftLock) - his recorded damage counted hits the opponent could have blocked (461 "kills" from
	// mark 2's moment, 12 true: DP > 2nd > 3rdTate > DP). 0 = off
	float g_killTrue = 0;   // hitMarginFail counts the frames still frozen in hitstop on both sides (2026-12-09, mark 13)
	float g_decayHold = 0;
	float g_reqPhase = 0;
	bool g_comboHold[2] = {};   // decayHold fired: no buttons until this combo is over
	float g_pressEdge = 3;   // (3 by default since 2026-12-07: mark 1, six-bot ladder with on-screen Feel) let go of a button held over from another recording when the followed one presses it fresh
	float g_pressEdgeWin = 8;   // pressEdge 3: frames after the switch in which the press must start an attack
	int g_pressEdges[2] = {};
	int g_throwWalks[2] = {};
	float g_decayBracket = 0;   // frames ahead checked for a harsher live hitstun-decay step than the recording's (0 = use decayGate)
	float g_decayStep = 0;   // frames of the recording ahead checked against the live hitstun decay step (0 = off)
	// gateWiden (2026-11-28, Kam's mark 1: Carl 6A CH at 217 px, opponent 146 px up): when no option in a combo
	// sits within comboGateTol, the gate is retried at x2 then x4 before it is dropped - with no filter at all
	// the pick took the 2-hit 5D > Shot branch recorded 80-110 px closer, whose second hit whiffed here,
	// while his own 5D from 190+ px goes 1 hit > MidAssault. Routes are then filtered at the same width. 0 = off.
	float g_gateWiden = 1;   // N: up to x2^N (1 = x2, 2 = x2 then x4)
	// reqDxRate (2026-11-28, Kam's mark 5: Carl j.C > j.C > j.D, the recording closing in 15 px over 3 frames while
	// live the opponent flew away 24 px - the j.D whiffed at 450 px): a route whose distance changed over its
	// last 3 frames by more than this many px apart from the live change is not one the fight can meet. 0 = off.
	float g_reqDxRate = 0;
	// reqMotion (2026-11-28, Kam's mark 34: Relius switched into a recording mid 41236C, sent only its tail and got j.C
	// instead of Strike_Air, which whiffed): in a combo, a recording whose coming press follows a motion it began
	// before this frame is not taken unless the bot sent those directions (this many differing frames fail it). 0 = off.
	float g_reqMotion = 1, g_reqMotionStray = 0;   // reqMotionStray: see motionFail (measured 12-12, off: the Ghost Bots development notes)
	int g_motionStrays[2] = {};
	// burstCut (2026-11-28, Kam): his combos the opponent Burst out of, hitting him, are neither his route nor his drop -
	// not taken (reqFail) and left out of the route statistics. reqOppBurst: in a combo, only recordings where the
	// opponent could Burst or not as the live one can (he cuts a combo short to bait a Burst only when it is there). 0 = off.
	float g_burstCut = 1, g_reqOppBurst = 0;
	// reqWallUse (2026-11-29, Kam's mark 31: Relius's Strike_Air slide was recorded 465 px from the wall it bounced
	// off for the Ignis follow-up, live taken 1900 px from it): a route whose recorded opponent reaches the wall in
	// front later in the combo is not taken when the live opponent is more than this many px further from it. 0 = off.
	float g_reqWallUse = 0;
	// wallUseW (2026-11-29, mark 31 again: Relius has no route models, so every pick is the plain search, whose 256
	// nearest options were nearly all wall routes - the hard filter left nothing): cost per px over the wall tolerance. 0 = off.
	float g_wallUseW = 2;   // default since 11-30 (bots without route models only)
	// dropTryW (2026-11-30, Kam's mark 37): a recorded moment whose opponent is in ground hitstun, after which he starts
	// another attack inside that hitstun and the combo deals nothing more, is his own drop (mark 17: Carl's j.A after landing, air-teched) (Litchi's staff 2B normal hit
	// > 3C: 0/4 in his recordings). Ranked up by this cost in a combo's search, and a followed recording is left there.
	// Knockdowns (lying down) and attacks that land are not marked. 0 = off. Default 300 since 12-01 (with holdReact 3,
	// dropSpare, rateKeepNear, commitGate: marks 37, 17, 48, 46 fixed; five bots 892 -> 881 of ~4260 combos dropped).
	float g_dropTryW = 300;
	// dropTryCont (2026-12-02, goal phase 1's last gap): dropTry leaves his dropping routes out only while another option
	// GOES ON (his recorded combo still deals damage from there). Before, any other option was enough - mostly his
	// recordings where he let the combo go - so where he whiffed the bot stopped (stopped / he dropped 54 moments over the
	// 38 bots, the reverse 21; Mast's 7 moments: "N of M options drop in his recording - left out", then nothing pressed).
	// Marks 37 / 17 (a route he never lands, 0 of 4) had going-on alternatives: still left out. 0 = off.
	float g_dropTryCont = 1;   // default 1 since 2026-12-03 (goal phase 1)
	// gateStun (2026-11-30, Kam's mark 12): when every option of a combo's shortlist fails the gate and the filter falls
	// back to none, the options whose recorded opponent was not in hitstun are still left out (if any option's was): Carl
	// pressed a neutral 5B (an air-blocking opponent landing, a guard crush) from 527 px at a sliding opponent with 36
	// frames of hitstun, where his own route is dash 5C. 0 = off.
	float g_gateStun = 0;
	// followSince (2026-11-30, Kam's mark 17): in a combo, a followed recording whose last hit on the opponent is more than
	// this many frames apart from the live one's is searched past - Carl followed a recording whose j.D whiffed while the
	// live j.D hit (opponent launched higher), landed and re-jumped into an air tech. 0 = off.
	float g_followSince = 0;
	// holdReact (2026-11-30, Kam's mark 37 again): the switchTiming hold (same move as the recording, keep it so his next press
	// comes out on time) also leaves a recording whose opponent reacts otherwise, as reqFollow 2 does for the plain follow -
	// Litchi's 6D launched and wall-bounced in the recording, live it was a crouching hit in the corner, and the held
	// recording's walk 6C came at 5 frames of hitstun. 0 = off. 3 (default 12-01): reactions compared by reactClass (hit level
	// ignored), two juggle states count as one.
	float g_holdReact = 3;
	// dropKeep: a dropTry resync with nothing inside the gate keeps following (mark 48). Kept junk recordings: off.
	float g_dropKeep = 0;
	// dropSpare: the commit's dropTry waits for followRate - a flagged route into the best next move stays while most of
	// his routes into that move go on (mark 15); default 1 since 12-01.
	float g_dropSpare = 1;
	// rateKeepNear (2026-11-30, Kam's mark 17): followRate does not remove a route recorded at the live spacing and heights
	// (within comboGateTol): his j.C > j.D > air MidAssault route matched the live combo to 4 px and was cut on a 1-of-2
	// "went on" sample of other spacings, leaving a land-and-dash route the live j.C height could not play. 0 = off.
	// Default 1 since 12-01, only for a next move he went on with at least half the time near here.
	float g_rateKeepNear = 1;
	// commitGate (2026-11-30, Kam's mark 17): at a route commit, the recording being followed is not kept (nor offered to the
	// route scorer) when it is off the live spacing / heights by more than comboGateTol - routeBreak leaves such a route on
	// the next frame (Carl kept a route 302/373 off, it broke at once and every search after came up gate-empty). 0 = off.
	// Default 1 since 12-01, only when the picked route fits the live spacing.
	float g_commitGate = 1;
	// gateRelax (2026-11-29, Kam's mark 37: after Litchi's 2B, 181 of 256 options missed the 2-frame timing match and
	// the rest hitstun or motion, so the whole filter was dropped and a 6D route recorded on a knocked-down opponent
	// won - reaction ignored): when no option meets every requirement, leave out first the timing match (reqSinceHit),
	// then hitstun, motion and distance rate, keeping spacing, reaction, gauge, object state and burst cuts. 0 = off.
	float g_gateRelax = 0;
	// reactClass (2026-11-29, Kam's mark 37: a counter-hit 2B left CmnActHitCrouchLv4, his 2B recordings Lv3 - every one
	// of them failed reqReaction and a route on a knocked-down opponent was taken instead): reqReaction compares
	// the reaction, not its hit level. 0 = exact action.
	float g_reactClass = 0;
	// killRoute (2026-11-29, Kam's mark 33: Relius's combo from 3790 life ended with the opponent at 8 and 80 heat
	// unspent - killGate only matches life bands, never asks whether a route finishes): at a route choice in a combo,
	// if any of his routes from here deals the opponent's remaining life, only those. 0 = off.
	float g_killRoute = 0, g_killMargin = 0;   // killMargin: life units (/64) a killing route must deal beyond the life left (the estimate is rough)
	float g_superEnd = 0, g_superBonus = 300;   // 8 by default 2026-12-08 (mark 2), off again 12-10: it moved mark 2 seed 19 off the killing AirAssault2nd onto an RC that never came out (six-bot ladder within noise)
	// superEnd: the opponent's life (/64) at or under which a super ender is preferred; 0 = off
	// gateStrict (2026-11-29, Kam's mark 14 "wrong distance for the combo it tried to do": 6C pushed the opponent to
	// 490 px and, with no recording of his continuing from there, the dropped spacing filter let a JumpAssault from
	// 557 px through): when the in-combo spacing filter finds nothing even widened and relaxed, take no option that
	// presses a button (he never continued from here). 0 = off.
	float g_gateStrict = 0;
	float g_gateBest = 0;
	float g_timeResync = 13, g_timeResyncFollow = 0;   // timeResync: on a switch (13 = forward dash inside a combo only, default since 11-30); timeResyncFollow: while following (mark 47 got worse with it)
	float g_reqHitMargin = 1;   // on since 2026-11-29: five bots 875/4229 -> 881/4246 (even); removes picks whose recorded hit cannot land in the live hitstun
	float g_reachGuard = 1;
	float g_reqMoveStart = 0;
	float g_motionHard = 3;   // reqMotion also when the in-combo spacing filter falls back (mark 34: j.C from a half-input Strike_Air); 2 = only into a special, 3 = also a special that comes out later (on 2026-12-01: marks 14 and 31, five bots 850 -> 854, even)   // see reqFail: another attack only joined at its start; N = frames in allowed   // on since 2026-11-29: five bots 881/4246 -> 880/4232 (even); marks 11 and 5 damage up   // see the search: no option landing a hit from an unreachable spacing when nothing is near   // see reqFail: the recorded next hit must still land in the live hitstun; 1 = on   // see the follow: align the followed frame to the live move's frame (up to N apart)
	int g_timeResyncs[2] = {};   // see the search: options failing the fewest checks when none passes them all
	// Measured 11-28 (five noted bots, 4 seeds, half B): Relius 29.4 -> 27.3%, Zubreska 24.1 -> 22.6, Litchi 25.9 -> 24.1,
	// Betadood 14.4 -> 14.1, Guaripolo 16.1 -> 16.2; early-start drops about halved: on (2 frames).
	float g_reqSinceHit = 2;
	int g_sinceHit[2] = { 255, 255 }, g_prevOppHs[2] = {};
	// sinceFresh (2026-12-02): the frames since the last hit counted on every tick, watching too, from its own copy of the
	// opponent's HP / hitstun, and kept with the test memory: they were only counted while the bot acted, so at a
	// takeover (a test window, a replay takeover) they came from wherever it last acted - every recording then failed
	// reqSinceHit (Rachel's 2B: 256 of 256) and the search fell back to the loosest pick. On by default 2026-12-11: the
	// stale count decided whether a test combo got a route commit at all (Izanami 249 frames "since" the hit that had just
	// landed; 5 of 188 commits lost half or more of their routes to it); a live fight counts the same either way. Izanami and
	// Carl over 3 seeds: bot-only drops 15 -> 16 and 28 -> 28, combo damage up on all 6; 7 more bots within noise (35 -> 35).
	float g_sinceFresh = 1;
	int g_seenOppHp[2] = { -1, -1 }, g_seenOppHs[2] = {};
	float g_reqGauge = 1, g_reqWall = 0, g_reqWallCap = 800, g_reqHitstun = 4, g_reqReaction = 1, g_reqObject = 0, g_reqReentry = 1, g_reqBreak = 1;
	int g_reqFails[2][14] = {};
	// reqChain (2026-12-01, Kam's mark 22): a ground normal can be used once per gatling chain - Carl's live 5B (blocked) >
	// 2B (hit) followed his 2A > 2B > 5B recording, the 5B press came to nothing and the 2B's hitstun ran out. Recordings
	// whose next move is a ground normal the live chain has already used are left out (5A / 2A repeat: exempt). 0 = off.
	float g_reqChain = 1;
	std::vector<uint16_t> g_chainUsed[2];
	std::map<int, std::pair<int, int>> g_comboSegs[2];
	bool g_threatSeen[2] = {}, g_poolSeen[2] = {};   // a projectile was already in range at the last decision (threatBreak, threatPool)   // reqReentry: per recording, the first and last frame this combo played
	float g_routeResync = 0, g_routeResyncAny = 0;   // see the route hold: realign a committed route to the live move's frame (+- this many)
	int g_routeResyncs[2] = {};
	float g_nextPress = 0;   // followRate's next move needs a new press first (see nextOf)
	// motionLead (2026-11-27): a switch to another recording during hitstop, with a button press of that recording
	// coming within a few frames, replays the directions that recording had just before the switch (up to this many
	// frames, back to its last neutral) - a lag the hitstop absorbs - and catches up once the press is out. Switched at
	// the commit point, Rachel's routes sent only the 4C / 5C tail of a 214C after j.C and nothing came out. 0 = off.
	// Measured 11-27 on Rachel (8 seeds, held-out, motionLead 6): j.C > 214C cancels came out 16 times against 4,
	// her j.C drops did not move (58.5%) and 5B combos dropped 36.2 against 26.7% (the lag delays gatlings). Off.
	float g_motionLead = 0, g_motionLeadAir = 0;   // motionLeadAir 1: only while in the air
	int g_motionLag[2] = {}, g_motionPressAt[2] = { -1, -1 };
	float g_debugFollow = 0;
	int g_routeScored[2] = {}, g_routeScoreChanged[2] = {};
	bool g_routeNoCommit[2] = {};   // routeCommit 4: this commit point found no route sure enough
	int g_decayResyncs[2] = {};
	int g_gapExits[2] = {};
	int g_sticks[2] = {};
	uint16_t g_resyncedIn[2] = { 0xFFFF, 0xFFFF };
	int g_timingHolds[2] = {};
	int g_resyncs[2] = {};
	// In a combo, per frame (up to 20) that the opponent's hitstun left differs from the recorded frame's
	// (Context, both in hitstun): whether his next hit links depends on it, and the case only knew "in
	// hitstun or not". The Nine bot's combos dropped 47% where it differed by more than 3 frames in the
	// first 20 frames of following, 28% where it did not (replayai_drop_diagnosis.py). 0 = off.
	float g_hitstunW = 0;
	float g_stunAhead = 0, g_stunAheadTol = 3;   // measured 12-12, off: see the Ghost Bots development notes "stunAhead"
	float g_unmeasuredW = 0, g_unmeasuredStop = 0;   // item 3, measured 12-12, off: see the Ghost Bots development notes "unmeasuredW"
	uint16_t g_lastAttack[2] = { 0xFFFF, 0xFFFF };
	// pressWin: in a combo, a candidate's next press (the step from the LIVE last attack into the recording's next attack) costs
	// pressWinW x the miss rate measured for where it would land against his window for that step: the spacing then (the live
	// spacing moved as the recording moves) and the hitstun left then (the live hitstun counted down to the press, or the
	// recording's own after a hit it lands on the way). pressWinStop: a recording that ends the combo while the opponent is in
	// hitstun is charged that miss rate (1 = as a certain miss; 0 = free). 0 = off.
	float g_pressWinW = 0, g_pressWinStop = 0, g_pressWinLog = 0, g_pressWinFollow = 0;
	float g_counterAny = 0;   // counter-hit opener weighed also when the recording's opener is another move (x counter)
	float g_threatHitCost = 150;
	float g_threatPoolSeen = 1;   // skip the pool when the followed recording has the same projectile coming
	int g_threatAnswers[2] = {};   // times the threat pool answered (logged with the envelope guard)
	// Burst decided once per combo taken with Burst ready, at his rate for his life then and
	// his timing (Model::burstRate / burstDelay), instead of frame by frame; Bursts the
	// recordings would press are left out while it is on.
	float g_burstGate = 0;
	// Top-up instead of a gate: the recordings' own Bursts stay; in a combo taken under ~3000
	// life with Burst ready, it also Bursts with probability (his rate at that life) * this,
	// early in the combo (0 = off). 0.3 since 2026-12-02 (goal phase 2): the nearest-recording pick under-produces a rare
	// choice like a low-life Burst; 0.3 of his rate on top moved all five bots with low-life moments toward their player
	// (seeded 'hit' windows: Kam 11->12 of 22 / his 55%, Xcal 8->9 of 26 / 38%, Betadood 6->7 of 18 / 38%, LordMacoT
	// 2->3 of 28 / 21%, Heythan 0->1 of 24 / 20%), none worse; burstLow (a replacement) took Kam to 4 of 20.
	float g_burstTopUp = 0.3f;
	float g_caTopUp = 0;   // caTopUp: as burstTopUp, for Counter Assaults out of block sequences started with 50 heat
	// Burst frame by frame at his hazard (Model::burstHazard: of his combos taken with Burst
	// ready and still going this many frames in, the share he Bursts out of right then), times
	// this; the recordings' own Bursts are left out while it is on (0 = off). A once-per-combo
	// decision with a sampled delay (the gate) Bursts far less than he does: most combos end
	// before the delay comes.
	float g_burstHazard = 0;
	// The same hazard only for combos taken under ~3000 life (band 0), in place of the recordings'
	// Bursts there; at mid and high life the recordings' own Bursts stay (following them Bursts
	// about as often as he does there, the full hazard less) (0 = off).
	float g_burstLow = 0;
	// Burst frame by frame at his hazard for his life now x the damage taken so far in this combo
	// (Model::burstState, 4 x 4 bands, from his recordings), times this; the recordings' own Bursts
	// are left out while it is on (0 = off). Keyed on what he can see, not on the opponent's exact
	// move, so it works where his few Bursts have no close precedent (2026-11-20).
	float g_burstState = 0;
	// Tests (`set teacher 1`, step 4 of 2026-11-20): at a combo the bot starts while playing, one of his
	// recorded combos with the same opener (the k-th closest, k = BotEval's run of the window) is
	// followed frame by frame to its end, nothing else considered: a known route from a spot the bot
	// itself reached. The runs are recorded (`set record 1`) and the ones that connect become training.
	float g_teacherOn = 0;
	struct Teacher { int pick = 0; bool used = false; bool following = false; uint16_t starter = 0xFFFF; uint16_t prevStarter = 0xFFFF; };
	// Lost (the best recorded match costs this much or more), standing there with nothing pressed
	// while the opponent is in a move of theirs: hold down-back instead (0 = off).
	float g_lostBlock = 0;
	// What one search may cost (Step): candidates scored in the first stage, over all the lists
	// it reads, and in a live fight the time (ms) after which it stops reading and picks from
	// what it has. Until 2026-11-18 each list had its own allowance (20k + 40k + 40k and 64 per
	// pair), which in a matchup the player never played came to 80k candidates and 25 ms.
	// After switching to another recording, keep to it for this many decisions (outside combos,
	// while neither side's hit/block state changes). Lost (no recording close to the fight),
	// the best match changed every frame and each one pressed something else: the bot stood
	// there toggling down-back / back or barrier every frame, which no player does (the
	// players' own recordings: 7-8 such stretches per 10,000 frames, all of them motion
	// inputs; the bots: 18-77, nearly all toggles; 2026-11-18). A player sticks to what he
	// started for at least his reaction time.
	float g_commitFrames = 8;
	// An opponent's projectile with its hitbox out coming within helperClose of him, while the
	// recording he follows has none: the recording no longer describes the fight, so he stops
	// following it (and the commit above ends). Following only broke at cost 60 and a helper
	// adds 25, so the bot walked, jumped and air-dashed into Platinum's items following
	// recordings with nothing on screen (65% of the frames around a hit; Jaogetsu's Nine was
	// hit by 31% of them, Jaogetsu himself by 15%; 2026-11-23).
	float g_threatBreak = 0;   // live A/B 2026-11-23: no gain (the Ghost Bots development notes)
	// In a combo, per 10 px (each axis, up to 60) that the player's own first object (Carl's
	// Nirvana, a graviton) is away from where it was in a recording (Cost, first stage): before
	// 2026-11-18 it only counted in the second stage, so the 256 recordings shortlisted were
	// picked without it, and the follow test never looked at it.
	float g_followObj = 1;
	float g_comboGauge = 1;   // multiplies every rule's gaugeWeight (0 = off, for A/B tests)
	float g_objTime = 1;      // per frame of difference in how far the puppet is into its move (combos, puppet rule)
	// Per 4 frames of difference in combo time and per 5 points of damage scaling (recording
	// version 6, combos). Measured live on Carl (versus, 3 sessions each): no gain, so off.
	float g_comboTimeW = 0;
	float g_prorationW = 0;
	float g_searchBudget = 16000;
	float g_searchBudgetCombo = 16000;   // the same while the opponent is in a combo of the bot's
	float g_searchDeadlineMs = 3;
	// Tests (`set searchCap N`): stop ranking after N candidates, as a live search cut short by the
	// deadline would on a slower PC (0 = off). The exam has no deadline, so this is how it plays one.
	float g_searchCap = 0;
	// Tests (`set obslog 1`): per decision, a fingerprint of everything the bot was given and its own
	// memory, into ReplayAI\obs_<pid>.txt, to find where two runs of one test start to differ.
	float g_obsLog = 0;
	bool g_liveDecision = false;   // the decision is for a live fight (AfterTickBot), not a test
	// What the last decision was made of, for the fight log: the recording it followed and the
	// situation as the bot saw it (things the log's plain columns do not show).
	struct Trace
	{
		int pick = -1;                  // the case followed, -1 = none (net only, or no match)
		uint32_t plan = 0;              // the network's planned move (hash), 0 = none
		uint32_t pickNext = 0;          // the move the case followed goes on to (hash), 0 = none
		uint32_t starter = 0;           // the move that started the combo he is in (hash), 0 = none
		int counter = 0;                // that first hit: 1 counter hit, 2 Fatal
		int odOn = 0, astral = 0;
		uint32_t oppHelper = 0; int oppHelperDx = 0, oppHelperDy = 0, oppHelperLive = 0, oppHelpers = 0;
		uint32_t ownHelper = 0; int ownHelperDx = 0, ownHelperDy = 0, ownHelpers = 0;
		int gauge[BotData::kMechGauges] = {};   // his character's gauges (FrameMech), per mille
		// The tracked first object (ObjectTracker slot 0: the puppet while it is out): its action,
		// place from the opponent (as the player faces, 0.1 px), flags (BotData::ObjFlags), life.
		uint32_t ownObj = 0; int ownObjDx = 0, ownObjFlags = 0, ownObjHp = 0;
	};
	struct Reflex
	{
		int prevSelfStun = 0;
		int sinceBlock = 1000;     // ticks since his blockstun ended
		uint16_t punishing = 0xFFFF;   // the opponent action a punish was picked for
		int sinceHit = 1000;       // ticks since he was last in hitstun
		int comboFrames = 0;       // ticks into the combo he is taking
		bool armed = false;
		int delay = 0, presses = 0;
		int band = 2;              // his life band when the combo started (Model::burstRate)
		int lowStart = -1;         // comboFrames when his life first went under ~3000 in this combo
		int startHp64 = 0;         // his life / 64 on the combo's first frame (burstState: damage taken since)
		bool caArmed = false, caDecided = true;   // caTopUp: a Counter Assault decided for this block sequence
		int caDelay = 0, caPresses = 0, blockFrames = 0;
	};
	// How the bot decides: 0 = the case search alone, 1 = the network alone (BotNet), 2 = the
	// hybrid (the network names the move, the recordings play it), -1 = the best the bot has:
	// the hybrid when it has a plan-first model, the case search otherwise. The whole-exchange
	// test (the Ghost Bots development notes) puts the hybrid first; evaluation plans choose ("set neural N").
	float g_useNet = -1.0f;
	// The plan is drawn more decisively while a combo is on (0.5): measured best.
	float g_netTempDir = 1.0f, g_netTempBtn = 1.0f, g_netTempPlan = 1.0f, g_netTempPlanCombo = 0.5f, g_netTempInputCombo = 1.0f;
	// "neural 2": the network names the move, the recordings play it. A recording that does not
	// lead to the planned move costs this much more (0 = the plan is ignored).
	float g_planPenalty = 40.0f;
	// Two bots can be loaded: bot 0 is the one you fight, bot 1 a second one for a bot against bot
	// match. Everything a bot remembers while playing is kept per bot, and g_b is the bot the
	// code is working on (game thread only; the loader thread names its bot itself).
	constexpr int kBots = 2;
	Trace g_trace[kBots];   // per bot: what its last decision was made of (the fight log)
	int g_b = 0;
	struct BotScope
	{
		int before;
		explicit BotScope(int b) : before(g_b) { g_b = b; }
		~BotScope() { g_b = before; }
	};
	BotNet::State g_netState[kBots];
	ComboTrack g_combo[kBots];
	Reflex g_reflex[kBots];
	Teacher g_teacherState[kBots];
	float g_teacherRoutes = 8;   // how many of his closest combos from the opener the teacher's runs go through
	OdTrack g_odSelf[kBots], g_odOpp[kBots];
	// Both heights on the tick before (for the vertical speeds), valid = there was one.
	// And the distance on this tick and the three before (dx[0] = now), n of them filled: reqDxRate.
	// And the directions the bot sent on the ticks before (sent[0] = the last one, recording convention), sentN filled: reqMotion.
	struct PrevY { bool valid = false; int16_t self = 0, opp = 0; int8_t selfVy = 0, oppVy = 0; int16_t dx[4] = {}; uint8_t n = 0; uint8_t sent[8] = {}; uint8_t sentN = 0; };
	PrevY g_prevY[kBots];
	// What the bot costs the frame ("[BotPerf]" in DEBUG.txt): the time of each decision, split
	// into the network and the search over the recordings. A summary every 10 seconds per bot,
	// and a line for any decision over 4 ms (a 60 FPS frame is 16.7 ms for the whole game).
	struct Perf
	{
		double netMs = 0, searchMs = 0;   // the decision being made
		double scanMs = 0;                // ... of which ranking the candidates by the situation (stage 1)
		int candidates = 0;
		int ticks = 0, searches = 0, slow = 0;   // the 10 second window
		int cutByTime = 0;            // ... searches the deadline stopped before their budget
		double sumCandidates = 0;     // ... candidates ranked over all searches
		int minCandidates = 0;        // ... the fewest one search ranked
		double sumMs = 0, maxMs = 0, sumNetMs = 0, sumSearchMs = 0, maxSearchMs = 0;
		ULONGLONG windowStart = 0, lastSlowLog = 0;
		// Which decision the game used: on ticks where the bot's input changed, the input the
		// game applied was the last decision (on time), the one before (a tick late) or neither.
		int timed = 0, onTime = 0, late = 0;
		int gateStrict = 0; int gateFiltered = 0;   // combo searches where comboGateHard kept only the well-spaced options
		// Why following the recording stopped (a search followed): nothing to follow, the
		// recording ended, the bot's own character left it (another move), its own character
		// is in the recorded move but at another frame of it (selfLag: recorded minus live,
		// -4..4, outside counted at the ends), or only the opponent left it; or it still
		// matched but was about to answer another opponent move (reactsElsewhere).
		int notFollowing = 0, ended = 0, selfMove = 0, oppOff = 0, otherCost = 0, reactElsewhere = 0;
		int selfLag[9] = {};
		// How many decisions late each change of the input the game applied came: 0 = the
		// last decision (on time), 2 = two ticks of input delay, 8 = later or unknown.
		int pressDelay[9] = {};
		// The same, against the input the character used (the battle scene's input word for its
		// side, what replays record).
		int usedDelay[9] = {};
	};
	Perf g_perf[kBots];
	// The last three full 10 s windows of each bot's live searches, for the health status: 30 s so a
	// rate of 1-2% rests on a few hundred searches, not one window's (overlay thread reads the sums;
	// -1: none since it started driving). The ring is the game thread's.
	constexpr int kHealthWindows = 3;
	std::atomic<int> g_healthSearches[kBots] = { -1, -1 };
	std::atomic<int> g_healthCut[kBots] = { 0, 0 };
	std::atomic<int> g_healthWindows[kBots] = { 0, 0 };
	int g_windowSearches[kBots][kHealthWindows] = {}, g_windowCut[kBots][kHealthWindows] = {}, g_windowsKept[kBots] = {};
	int g_lastInput[kBots][2] = { { -1, -1 }, { -1, -1 } };   // the bot's last two decisions
	// The press-to-game delay, measured: the bot's last decisions (newest first), the input the
	// game applied last tick, and per delay how often a change of the applied input was the
	// decision that many ticks back (halved now and then, so it follows changes).
	int g_decisions[kBots][9] = { { -1, -1, -1, -1, -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1, -1, -1, -1, -1 } };
	int g_prevApplied[kBots] = { -1, -1 };
	int g_prevUsed[kBots] = { -1, -1 };
	int g_usedSeen[kBots][8] = {};
	int g_usedEvents[kBots] = {};
	// The delay most changes of the used input came with (-1: not enough seen yet).
	int MeasuredUsedDelay(int b)
	{
		int best = -1, most = 0, total = 0;
		for (int k = 0; k < 8; ++k)
		{
			total += g_usedSeen[b][k];
			if (g_usedSeen[b][k] > most)
				most = g_usedSeen[b][k], best = k;
		}
		return total >= 16 ? best : -1;
	}
	int g_delaySeen[kBots][8] = {};
	int g_delayEvents[kBots] = {};
	// The delay most changes came with (-1: not enough seen yet).
	int MeasuredDelay(int b)
	{
		int best = -1, most = 0, total = 0;
		for (int k = 0; k < 8; ++k)
		{
			total += g_delaySeen[b][k];
			if (g_delaySeen[b][k] > most)
				most = g_delaySeen[b][k], best = k;
		}
		return total >= 16 ? best : -1;
	}
	double NowMs()
	{
		static LARGE_INTEGER freq = {};
		if (!freq.QuadPart)
			QueryPerformanceFrequency(&freq);
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart * 1000.0 / freq.QuadPart;
	}
	float g_evalCost = 0;       // last decision, for the evaluation log
	bool g_evalSwitched = false;

	// The pick scorer (replayai_pickscore.py, pickscore.bin): from an option's cost terms
	// and how the live fight differs from its recorded frame, how much more than the decision's
	// average option the combo deals when it is taken. Trained on rollouts of every option of
	// the bot's own combo decisions (BotEval "set branch").
	struct PickScorer
	{
		// the mechanics block last: a model trained before it (kFeatures - kPickMech inputs) still loads and reads
		// the inputs it knows
		static constexpr int kFeatures = BotRuntime::kPickTerms + 2 * BotRuntime::kPickDeltas + 5 + BotRuntime::kPickExtras + BotRuntime::kPickLive + BotRuntime::kPickMech;
		int nf = kFeatures;
		int hidden = 0;
		std::vector<float> mu, sd, w1, b1, w2, b2, w3;
		float b3 = 0;

		bool Load(const std::wstring& path)
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
				return false;
			uint32_t head[4] = {};
			bool ok = fread(head, sizeof(head), 1, f) == 1 && head[0] == 0x43534B50 && head[1] == 2 && (head[2] == (uint32_t)kFeatures || head[2] == (uint32_t)(kFeatures - BotRuntime::kPickMech)) && head[3] > 0 && head[3] <= 512;
			if (ok)
			{
				hidden = (int)head[3];
				auto read = [&](std::vector<float>& v, size_t n) { v.resize(n); return fread(v.data(), sizeof(float), n, f) == n; };
				nf = (int)head[2];
				ok = read(mu, nf) && read(sd, nf) && read(w1, (size_t)hidden * nf) && read(b1, hidden) &&
					read(w2, (size_t)hidden * hidden) && read(b2, hidden) && read(w3, hidden) && fread(&b3, sizeof(float), 1, f) == 1;
			}
			fclose(f);
			return ok;
		}

		// The features of option j among n, as replayai_pickscore.py features() builds them.
		static void Features(const BotRuntime::PickRecord& r, int j, float* x)
		{
			const BotRuntime::PickOption* o = r.opt;
			const int n = r.n;
			int at = 0;
			for (int t = 0; t < BotRuntime::kPickTerms; ++t)
				x[at++] = o[j].terms[t];
			for (int d = 0; d < BotRuntime::kPickDeltas; ++d)
				x[at++] = o[j].delta[d];
			for (int d = 0; d < BotRuntime::kPickDeltas; ++d)
				x[at++] = fabsf(o[j].delta[d]);
			float lowest = o[0].cost;
			int rank = 0;
			for (int i = 0; i < n; ++i)
			{
				lowest = (std::min)(lowest, o[i].cost);
				if (o[i].cost < o[j].cost || (o[i].cost == o[j].cost && i < j))
					++rank;
			}
			x[at++] = o[j].off;
			x[at++] = o[j].cost - lowest;
			x[at++] = (float)rank;
			x[at++] = (float)o[j].follow;
			x[at++] = (float)(std::min)(o[j].hisLeft, 120);
			for (int e = 0; e < BotRuntime::kPickExtras; ++e)
				x[at++] = o[j].extra[e];
			for (int e = 0; e < BotRuntime::kPickLive; ++e)
				x[at++] = r.live[e];
			for (int e = 0; e < BotRuntime::kPickMech; ++e)
				x[at++] = o[j].mech[e];
		}

		float Score(const float* raw) const
		{
			float x[kFeatures], h1[512], h2[512];
			for (int i = 0; i < nf; ++i)
				x[i] = (raw[i] - mu[i]) / sd[i];
			for (int h = 0; h < hidden; ++h)
			{
				float a = b1[h];
				const float* w = &w1[(size_t)h * nf];
				for (int i = 0; i < nf; ++i)
					a += w[i] * x[i];
				h1[h] = a > 0 ? a : 0;
			}
			for (int h = 0; h < hidden; ++h)
			{
				float a = b2[h];
				const float* w = &w2[(size_t)h * hidden];
				for (int i = 0; i < hidden; ++i)
					a += w[i] * h1[i];
				h2[h] = a > 0 ? a : 0;
			}
			float out = b3;
			for (int h = 0; h < hidden; ++h)
				out += w3[h] * h2[h];
			return out;
		}
	};

	struct Model
	{
		CaseStore cases;
		// Candidates by (own action, opponent action), and the pairs each own action occurs in.
		// byPair and byPlan hold list entries (ListEntry): the case index with its opponent
		// character, so a matchup-only search passes over other matchups without reading them.
		std::unordered_map<uint32_t, std::vector<uint32_t>> byPair;
		std::unordered_map<uint16_t, std::vector<uint32_t>> pairsOfSelf;
		// (own action << 16 | the move the recording goes on to) -> its frames, for the rarer
		// continuations only. With a plan (hybrid) the search looks here as well: the sampled
		// scan of byPair can step over the few recordings of an Overdrive or a super, and then
		// the plan has nothing to pick.
		std::unordered_map<uint32_t, std::vector<uint32_t>> byPlan;
		// His punishes (PunishTable): by the opponent's action id, whether a blocked use of it is
		// a punish chance he takes (he hit back before it ended at least half the time), and the
		// frames where he did, which a live chance is matched against.
		std::vector<uint8_t> punishable;   // 0 = not a chance he takes, else his punish rate in percent
		std::vector<uint32_t> punishStarts;
		// The first frame of each of his combos, by the move that started it (Case::starter).
		std::unordered_map<uint16_t, std::vector<uint32_t>> comboStarts;
		// His answers to an opponent's projectile (g_threatPool): by the projectile's action, the first
		// frame it was in range with him free, and whether he was hit within 40 frames.
		std::unordered_map<uint16_t, std::vector<std::pair<uint32_t, bool>>> threatStarts;
		// Combo envelopes (envelope.tsv, replayai_envelope.py): for his measured combos, by the
		// case of their first hit, where each was played and how far each change still works (px;
		// 32767 = all the way, -1 = not measured).
		struct RouteEnvelope { int16_t dist, wall, selfY, oppY, farther, nearer, intoCorner, outOfCorner, selfUp, selfDown, oppUp, oppDown, late = -1; };
		std::unordered_map<uint32_t, RouteEnvelope> envelopes;
		bool Punishable(uint16_t oppAction) const { return oppAction < punishable.size() && punishable[oppAction]; }
		// His Bursts (BurstTable): of the combos he took with Burst ready, the share he Burst
		// out of, by his own life (under ~3000, under ~6000, more), and how many frames into
		// the combo he did.
		float burstRate[3] = {};
		int burstChances[3] = {};
		// Counter Assaults (caTopUp): of his block sequences started with 50 heat (no blockstun in the 20 frames
		// before), the share he Counter Assaulted out of, and when (frames from the sequence's first block).
		uint16_t caAction = 0xFFFF;
		float caRate = 0;
		int caChances = 0;
		std::vector<int16_t> caDelay;
		std::vector<int16_t> burstDelay;
		static const int kHazardFrames = 300;
		std::vector<float> burstHazard[3];   // [band][frames into the combo]
		std::vector<float> burstLowHazard;   // [frames since his life first went under ~3000 in this combo]
		float burstState[4][4] = {};         // [life band now][damage taken in this combo band]: Burst per frame
		static int LifeBand(int hp64) { return hp64 < 31 ? 0 : hp64 < 62 ? 1 : hp64 < 109 ? 2 : 3; }   // ~2000, ~4000, ~7000
		static int DamageBand(int dmg64) { return dmg64 < 8 ? 0 : dmg64 < 23 ? 1 : dmg64 < 47 ? 2 : 3; } // ~500, ~1500, ~3000
		uint16_t burstAction[2] = { kNoAction, kNoAction };
		int colourCount[PaletteSlots::kMaxCount] = {};   // matches the player played in each colour
		std::unordered_map<uint32_t, uint16_t> actionIds;   // action hash -> id
		int casesPerOpponent[40] = {};
		int replaysPerOpponent[40] = {};   // replays loaded against each opponent character
		// Each loaded replay's first case, its date (year*10000 + month*100 + day, 0 unknown) and
		// opponent character, and from those each replay's age in years against his newest replay
		// in the same matchup (Age): within a matchup, not across, so that preferring his recent
		// games never pulls the bot toward whoever he happened to play lately.
		std::vector<uint32_t> segStart;
		std::vector<int> segDate;
		std::vector<uint8_t> segOpp;
		// More recorded than fits (kMaxCases): which matchup it was loaded for first (-1: none,
		// newest replays only), and whether the address space cut it short of its own choice.
		bool capped = false;
		int preferOpp = -1;
		bool cutByMemory = false;
		size_t maxCases = 0;   // the cap it was read under (kMaxCases or kMaxCasesPair)
		uint64_t framesRecorded = 0;   // frames of the replays it could take (all but the held-out ones)
		// The replays this load meant to take (all of them, or the cap's choice): what a memory cut is measured against.
		int replaysPlanned = 0;
		int datesKnown = 0;   // loaded replays with a known date (the health status)
		std::vector<float> segAge;
		// Per case: the damage his combo still dealt from this frame of the recording to its end
		// (life / 64, capped at 255), 0 outside combos. g_comboLeftW.
		std::vector<uint8_t> comboLeft;
		std::vector<uint8_t> comboLeftTrue;   // the same, ended by any frame the opponent could act (g_trueCombo 1)
		std::vector<uint8_t> comboLeftHit;    // the same, ended by the first frame out of hitstun (g_trueCombo 2)
		// the same, ended by the first frame he is out of a hit reaction (killTrue, 2026-12-09): the hitstun counter runs on
		// after a tech and into the bounce's landing, where people block and attack (play_guy's dash > MidAssault lost to 2A)
		std::vector<uint8_t> comboLeftLock;
		std::vector<uint8_t> lockAction;      // by action id: a hit or knockdown reaction (not Ukemi / Guard)
		// the damage left that the kill decisions read (killTrue: comboLeftLock)
		const std::vector<uint8_t>& KillLeft() const;
		std::vector<uint8_t> downAction;      // by action id: a knockdown (CmnAct*Down*, not a tech or a jump)
		bool IsDown(uint16_t id) const { return id < downAction.size() && downAction[id]; }
		// by action id: the same reaction whatever its hit level (CmnActHitCrouchLv3 and Lv4 -> one id): reactClass
		std::vector<uint16_t> reactClass;
		// by action id: a special (neither NmlAtk* nor CmnAct* nor _NEUTRAL) - its motion matters (motionHard 2)
		std::vector<uint8_t> specialAction;
		// by action id: a forward dash (CmnAct*FDash*): its attacks depend on how long it has run (timeResync)
		std::vector<std::string> actionName;   // by action id, for debug logs
		const char* NameOf(uint16_t id) const { return id < actionName.size() ? actionName[id].c_str() : "?"; }
		std::vector<uint8_t> juggleAction;    // by action id: a juggle / knockdown reaction (Down, Blowoff, Bound, slides, air hits)
		bool IsJuggle(uint16_t id) const { return id < juggleAction.size() && juggleAction[id]; }
		std::vector<uint8_t> chainNormal;     // by action id: a ground normal (NmlAtk, not AIR): 1 once per chain, 2 repeats (5A / 2A)
		bool ChainOnce(uint16_t id) const { return id < chainNormal.size() && chainNormal[id] == 1; }
		bool IsGroundNormal(uint16_t id) const { return id < chainNormal.size() && chainNormal[id] != 0; }
		std::vector<uint8_t> guardAction;     // by action id: a guard (CmnAct...Guard..., not GuardBreak/GuardCrush)
		bool IsGuard(uint16_t id) const { return id < guardAction.size() && guardAction[id]; }
		std::vector<uint8_t> throwAction;     // by action id: a throw (name has "Throw"): the throw places both players
		bool IsThrow(uint16_t id) const { return id < throwAction.size() && throwAction[id]; }
		std::vector<uint8_t> dashAction;
		// reactClass 2 (2026-12-09, Kam's 12-03 mark 21): a standing hit and a standing-low hit are one reaction too - the
		// same 5B gave Jin either from the same state (his 5B hits: 1870 low / 271 high after a low, 1605 / 147 after a high)
		std::vector<uint16_t> reactClass2;
		uint16_t ReactOf(uint16_t id) const { return g_reactClass >= 2 && id < reactClass2.size() ? reactClass2[id] : id < reactClass.size() ? reactClass[id] : id; }
		// Per case: the opponent's hitstun left on that frame (frames, capped at 255). g_hitstunW.
		std::vector<uint8_t> oppHitstun;
		// frames since his last hit landed in this recording (255 = none in this stretch): reqSinceHit
		std::vector<uint8_t> sinceHit;
		// Per case: the opponent could Burst (his Overdrive gauge full - a Burst spends it): reqOppBurst
		std::vector<uint8_t> oppBurst;
		// Per case: part of a combo the opponent Burst out of while in hitstun, the Burst hitting the player (burstCut):
		// his normal combo cut off by force - neither his route nor his drop. A Burst blocked or whiffed (he stopped in
		// time, baiting it) is not marked: that was his choice.
		std::vector<uint8_t> burstCut;
		// Per case: 1 = later in this combo (90 frames, opponent in hitstun) the recorded opponent is at the wall in front:
		// a wall bounce or slide the route needs (reqWallUse)
		std::vector<uint8_t> wallUse;
		std::vector<uint8_t> dropTry;   // dropTryW: his combo ends here on an attack started inside the hitstun
		// Cases in a combo with his super coming within 10 frames (heat down 45+): superEnd's candidate pool
		std::vector<uint32_t> superEnders;
		// His true combo ahead of each frame (2026-11-25): the hitstun the opponent still had when each
		// later hit landed - the tightest of them, the next one - and how many hits are left (255 / 0
		// when none). A route with one frame to spare breaks with any drift; one with six does not.
		std::vector<uint8_t> routeMinMargin, routeNextMargin, routeHits;
		// frames until he / the opponent lands in the recording from each frame (0 on the ground, 120 = not
		// within the recording or later): an air route works only when both land when they did (2026-11-25:
		// committed routes from the air dropped 43-56% against 19% from the ground)
		std::vector<uint8_t> selfLand, oppLand;
		std::vector<uint8_t> odAge;   // by case: 4-frame steps since his Overdrive began (0 outside it)
		// by case: his Overdrive time left, in 2-frame steps (0 outside it, and in every recording
		// made before 2026-11-24: the recorder read the wrong field)
		std::vector<uint8_t> odLeft;
		// Reach (2026-11-24): for each "from this move he went on to that one" in his true combos,
		// the spacing (5th-95th percentile, stored units) it went on from. A recording whose next
		// move he never continued into from near the live spacing is not going to connect.
		struct Reach { int16_t lo, hi; };
		std::unordered_map<uint32_t, Reach> reach;
		// pressWin (2026-12-12, item 4): per step of his (his last attack > the attack he pressed next, from (a << 16) | b),
		// the spacing (|dx|) and the opponent's hitstun left on the frame before his press, over his presses that connected
		// (5th-95th percentile, steps with 8+). The bot's presses inside both missed 8% (Carl 6497, Izanami 7912 presses),
		// outside 19-49%, on a step without one 61-70% (tools: tc/pd/stepwin.py).
		struct PressWin { int16_t dxLo, dxHi; uint8_t hsLo, hsHi; };
		std::unordered_map<uint32_t, PressWin> pressWin;
		// hitReach (2026-12-09, Kam's 12-03 mark 5): by his move, the spacing (95th percentile, stored units) it hit from
		// in his recordings - how far it is known to connect, whatever the situation was (8+ hits)
		std::unordered_map<uint16_t, int16_t> hitReach;
		// stepEdges (2026-12-09, Kam: "find the edge of distance + hitstun each hit of the combo works at"): per step of his
		// combos (this move's hit, then his next move), measured in the game (stepedges.tsv, replayai_envelope.py steps):
		// the spacing (stored units, |dx|) the rest of his combo still worked from and how many frames late the next
		// input could come. [0] opponent on the ground, [1] in the air.
		// selfUp..oppDown (12-09, mark 2: the bot's DP went 82 px higher than his and its 3rdTate > 5B was turned away on
		// height): how far his own / the opponent's height at the hit may be above / below his and the rest still works
		// (stored units; 32767 = all the way, -1 = not measured)
		// wallFar (12-09, mark 11: Shot > ShortDash > 2C was recorded with Jin carried into the wall, live 485 px out it
		// whiffed): the farthest the opponent was from the wall behind him at this hit and the rest still worked
		// (stored units; 32767 = all the way, -1 = not measured)
		struct StepEdge { int16_t lo, hi, late; int16_t selfUp = -1, selfDown = -1, oppUp = -1, oppDown = -1, wallFar = -1; };
		std::unordered_map<uint32_t, StepEdge> stepEdge[2];
		// the measured spacing of step a > b holds |dx| (either air entry when the opponent's height is unknown: air -1)
		// the frames late his next input can come after step a > b's hit and the rest still works (-1: not measured)
		int StepLate(uint16_t a, uint16_t b, int air) const
		{
			const auto it = stepEdge[air ? 1 : 0].find(((uint32_t)a << 16) | b);
			return it == stepEdge[air ? 1 : 0].end() ? -1 : (std::min)(12, (int)it->second.late);
		}
		// stepEdges 32: the live height off his by d (live - his, stored units) is inside the measured height edge of step a > b
		bool InStepHeight(uint16_t a, uint16_t b, int air, bool self, int d) const
		{
			const auto it = stepEdge[air ? 1 : 0].find(((uint32_t)a << 16) | b);
			if (it == stepEdge[air ? 1 : 0].end())
				return false;
			const int16_t edge = self ? (d >= 0 ? it->second.selfUp : it->second.selfDown) : (d >= 0 ? it->second.oppUp : it->second.oppDown);
			return edge >= 0 && (edge == 32767 || abs(d) <= edge);
		}
		// stepEdges 128: step a > b was measured to need the opponent nearer the wall behind him than wall (stored units)
		bool PastStepWall(uint16_t a, uint16_t b, int air, int wall) const
		{
			const auto it = stepEdge[air ? 1 : 0].find(((uint32_t)a << 16) | b);
			return it != stepEdge[air ? 1 : 0].end() && it->second.wallFar >= 0 && it->second.wallFar != 32767 && wall > it->second.wallFar;
		}
		bool InStepEdge(uint16_t a, uint16_t b, int dx, int air) const
		{
			for (int k = 0; k < 2; ++k)
			{
				if (air >= 0 && k != air)
					continue;
				const auto it = stepEdge[k].find(((uint32_t)a << 16) | b);
				if (it != stepEdge[k].end() && abs(dx) >= it->second.lo && abs(dx) <= it->second.hi)
					return true;
			}
			return false;
		}
		std::vector<uint8_t> segForeign;   // another player's recording (BotData::kForeignMark)
		std::vector<uint8_t> ownMove;      // by action id: the player used it in his own recordings
		bool OwnMove(uint16_t id) const { return id < ownMove.size() && ownMove[id]; }
		bool Foreign(int i) const
		{
			const auto it = std::upper_bound(segStart.begin(), segStart.end(), (uint32_t)i);
			const size_t k = (size_t)(it - segStart.begin());
			return k > 0 && k - 1 < segForeign.size() && segForeign[k - 1];
		}
		float Age(int i) const
		{
			const auto it = std::upper_bound(segStart.begin(), segStart.end(), (uint32_t)i);
			const size_t k = (size_t)(it - segStart.begin());
			return k > 0 && k - 1 < segAge.size() ? segAge[k - 1] : 0.0f;
		}
		bool rawDirections = true;   // inputs are screen directions (mirror when facing left)
		bool hasObjects = false;     // recordings of version 5 (BotData::FrameObj): the live fight tracks objects too
		bool hasCombo = false;       // recordings of version 6 (BotData::FrameComboPacked)
		bool perCharObjects = false; // recordings of version 8: each side kept BotData::ObjectSlots objects (before: 2)
		// The character's rule (BotCharRules): a puppet whose place counts in combos (Carl's
		// Nirvana, Relius's Ignis), and which action ids are the puppet's (from actions.txt).
		const BotData::CharRule* rule = nullptr;
		bool puppet = false;                 // rule->comboPlace
		std::vector<uint8_t> puppetAction;   // by action id
		int gaugeSlot = -1;                  // the case mech slot of rule->comboGauge (-1: not recorded as changing)
		bool IsPuppet(uint16_t id) const { return id < puppetAction.size() && puppetAction[id]; }
		// Which action ids are the game's common ones (CmnAct*, _NEUTRAL: standing, walking,
		// jumping, guarding, being hit) rather than a character's own moves (actions.txt).
		std::vector<uint8_t> commonAction;   // by action id
		mutable int throwReachDx = -1;   // throwReach: |dx| under which 90% of his throws that grabbed started (-1 = not yet counted, 0 = none)
		bool IsCommon(uint16_t id) const { return id < commonAction.size() && commonAction[id]; }
		bool puppetStarter = false;   // g_puppetStarter, for a puppet (comboPlace) character
		// The move that starts a combo as the cases count it (ComboTrack).
		uint16_t StarterAction(uint16_t selfAction, uint16_t ownHelper) const
		{
			return puppetStarter && IsCommon(selfAction) && IsPuppet(ownHelper) ? ownHelper : selfAction;
		}
		int replaysTotal = 0;        // replays in the bot's file (some may not fit in memory)
		int replaysAway = 0;         // left out: the player was away from the controls
		// Whether every file a finished bot plays from was there and readable (the health status,
		// 2026-12-23): BotRuntime::File_* bits. A hand-copied or half-copied folder loads without
		// them and plays weaker without a word. Filled by LoadModel.
		int filesMissing = 0, filesDamaged = 0;
		int filesOld = 0;             // ... there, but made by an older version of the mod (the build makes them again)
		int filesStale = 0;           // ... there, but older than frames.bin: learned from other recordings (BotPipeline::FirstMissing)
		int routeModels = 0;          // route models read (routescore*.bin)
		int replaysListed = 0;        // the segments bot.ini says frames.bin holds (Replays=: augmented windows included)
		int augmentedSegments = 0;    // augmented windows read in frames.bin (BotData::kAugmentMark): not replays
		// bot.ini's count of real replays, to compare with replaysTotal (which skips the augmented windows)
		int ReplaysListedReal() const { return replaysListed > 0 ? (std::max)(0, replaysListed - augmentedSegments) : 0; }
		int recordingsBad = 0;        // replays of frames.bin that did not unpack (damaged data)
		bool framesCut = false;       // frames.bin ended inside a replay, or something else follows its last one
		int oldestRecording = 0;      // the oldest recording version among its replays
		std::shared_ptr<BotNet::Model> net;   // the bot's trained network (model.bin), when it has one
		std::shared_ptr<PickScorer> pickScorer;   // pickscore.bin (pickscore_test.bin in a test), when it has one
		// routescore.bin: the chance a committed route does what his recording did from there (a logit;
		// tools: D:\Temp\tc\cv_works2.py, 2026-11-25), read at the combo's commit point (routeCommit 2)
		std::shared_ptr<PickScorer> routeScorer;
		std::vector<std::shared_ptr<PickScorer>> routeScorers;   // routescore.bin, routescore_1..7.bin: averaged
		// tunables.txt in the bot's folder ("name value" lines): this bot's own settings, applied around its own
		// decisions only (the other bot keeps the global ones) - per-bot tuning, 2026-11-26
		std::vector<std::pair<float*, float>> ownTunables;
		// The mechanics columns the cases keep (those that changed in the recordings: the
		// player's own first, then the opponent's), and the range of each.
		int mechCount = 0;
		int mechColumn[kCaseMech] = {};
		int mechLow[kCaseMech] = {}, mechHigh[kCaseMech] = {};
		float mechHold[kCaseMech] = {};   // combo frames per on/off change of each column in his recordings (mechFlip: modes, not passing flags)
		// mechFlip 2: per own action id, the mechanics column whose rarer state it is only ever started in (-1 none) -
		// Izanami's Barrier_Off starts with the ribcage on, which is on in 6% of her combo frames
		std::vector<int8_t> modeCol;
		bool modeRareOn[kCaseMech] = {};   // which state of each column is its rarer one (the state the bound moves need)
		void FillMech(Case& c, const BotData::FrameMech& m) const
		{
			for (int k = 0; k < mechCount; ++k)
			{
				const int v = (m.value[mechColumn[k]] - mechLow[k]) * 255 / (mechHigh[k] - mechLow[k]);
				c.mech[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			}
		}

		uint16_t IdOf(uint32_t hash) const
		{
			auto it = actionIds.find(hash);
			return it == actionIds.end() ? (uint16_t)(kNoAction - 1) : it->second;   // unseen: matches nothing
		}
		uint16_t AddId(uint32_t hash)
		{
			auto it = actionIds.find(hash);
			if (it != actionIds.end())
				return it->second;
			const uint16_t id = (uint16_t)actionIds.size();
			actionIds.emplace(hash, id);
			hashOfId.push_back(hash);
			return id;
		}
		std::vector<uint32_t> hashOfId;   // id -> action hash (the fight log names actions)
		uint32_t HashOfId(uint16_t id) const { return id < hashOfId.size() ? hashOfId[id] : 0; }
		std::vector<std::string> segFile;  // each loaded replay's database id (the fight log)
		// The loaded replay case i belongs to (index into segStart), -1 = none.
		int SegmentOf(int i) const
		{
			const auto it = std::upper_bound(segStart.begin(), segStart.end(), (uint32_t)i);
			return it == segStart.begin() ? -1 : (int)(it - segStart.begin()) - 1;
		}
	};

	const std::vector<uint8_t>& Model::KillLeft() const
	{
		return g_killTrue > 0 && comboLeftLock.size() == comboLeftHit.size() ? comboLeftLock : comboLeftHit;
	}

	const Model* g_ageModel = nullptr;   // the model being searched (Context's recency term)

	// Caps: cases per bot, and the address space that must stay free while loading one (the
	// game needs room to load a match on top). Fixed numbers, the same on every PC in 4 GB mode.
	// kMaxCasesPair: each of two different bots loaded together (bot against bot).
	constexpr size_t kMaxCases = 8000000;
	constexpr size_t kMaxCasesPair = 8000000;
	// A byPair / byPlan entry: the case index in the low 24 bits, the case's opponent character
	// (Case::oppChar, 6 bits) above it. A search for this matchup only (matchupOnly) checks the
	// character in the entry, so a recording against someone else costs no read of its case: a
	// shared move (the same action id for every character) mixes the matchups in one list, and
	// each case read is a wait on memory counted against the live search's deadline.
	constexpr uint32_t kEntryIndexBits = 24;
	constexpr uint32_t kEntryIndexMask = (1u << kEntryIndexBits) - 1;
	static_assert(kMaxCases <= kEntryIndexMask + 1 && kMaxCasesPair <= kMaxCases, "a case index must fit in a list entry");
	inline uint32_t ListEntry(uint32_t index, const Case& c) { return ((uint32_t)c.oppChar << kEntryIndexBits) | index; }
	inline uint32_t EntryIndex(uint32_t entry) { return entry & kEntryIndexMask; }
	inline uint32_t EntryOppChar(uint32_t entry) { return entry >> kEntryIndexBits; }
	constexpr size_t kAwayFrames = 900;   // see LoadModel
	constexpr unsigned long long kMinFreeAddressSpace = 420ull << 20;

	std::mutex g_mutex;              // guards g_status[g_b] strings and the model handoff
	Status g_status[kBots];
	std::shared_ptr<Model> g_model[kBots];  // set once loading finishes
	std::atomic<int> g_loadGeneration[kBots];
	int g_reloadingFor[kBots] = { -1, -1 };   // the matchup a reload is reading (-1: none)
	// A reload's recordings, waiting for a moment outside the fight to be swapped in: the bot's
	// state holds case positions and action ids of the recordings it plays (OnFrameBot).
	std::shared_ptr<Model> g_pendingModel[kBots];
	int g_pendingReplays[kBots] = {};

	// Game-thread state while playing.
	int g_dummySide[kBots] = { -1, -1 };
	int g_previousControl[kBots] = {};
	bool g_playerSeat[kBots] = {};   // the side being driven is the player's own (bot 1, bot against bot)
	bool g_dummyIsTraining[kBots] = { true, true };   // the side being driven is the training dummy (else: versus)
	// Each bot's view of the objects on screen, tracked from the frame they appeared (recording
	// version 5), and its copy for a rewind (EvalSaveMemory).
	BotData::ObjectTracker g_objects[kBots];
	int g_follow[kBots] = { -1, -1 };     // case being followed, -1 none
	// Frames the bot still keeps to the recording it last switched to (g_commitFrames).
	int g_commitLeft[kBots] = {};
	bool g_matchupOnly = true;       // use only the current matchup's replays when there are enough
	// "Enough" of a matchup to play from it alone. It was 15,000 situations (about two
	// replays), so a 900-replay bot with 30 replays of a matchup played only those 30. The
	// one learning curve measured (one matchup) kept improving up to about 400 replays; 100
	// is a judgement, to be tested once the full database is here (the Ghost Bots development notes).
	float g_matchupOnlyMin = 100;
	// When the recording being followed drifts from the live fight by a few frames (a hit
	// landed a frame later, a longer hitstop), look this many frames back and ahead in the
	// same recording for the frame that matches, instead of leaving it. 0 = off.
	float g_resync = 0;
	float g_explain = 0;   // test plans: log the cost of each pick term by term
	uint32_t g_rng = 0x9E3779B9u;

	uint32_t Rand()
	{
		g_rng ^= g_rng << 13;
		g_rng ^= g_rng >> 17;
		g_rng ^= g_rng << 5;
		return g_rng;
	}

	uint8_t MirrorDirection(uint8_t word)
	{
		static const uint8_t mirror[10] = { 5, 3, 2, 1, 6, 5, 4, 9, 8, 7 };
		const uint8_t digit = word & 0x0F;
		return (uint8_t)((word & 0xF0) | (digit <= 9 ? mirror[digit] : 5));
	}

	uint8_t CleanInput(uint16_t word)
	{
		uint8_t digit = word & 0x0F;
		if (digit == 0 || digit > 9)
			digit = 5;
		return (uint8_t)((word & 0xF0) | digit);   // direction and A/B/C/D only
	}

	uint8_t Stun(int hitstun, int blockstun)
	{
		return hitstun > 0 ? 1 : (blockstun > 0 ? 2 : 0);
	}

	// A case from one frame's state. `ids` turns action hashes into the model's ids: AddId
	// while loading, IdOf for the live query.
	template <typename IdFn>
	void FillCase(Case& c, const BotData::SideState& self, const BotData::SideState& opp, int oppChar,
		const BotData::FrameExt* ext, IdFn ids, const BotData::FrameObj* obj = nullptr, const BotData::FrameComboPacked* cb = nullptr)
	{
		memset(&c, 0, sizeof(c));
		const int sign = self.facingLeft ? -1 : 1;
		c.selfAction = ids(self.action);
		c.oppAction = ids(opp.action);
		c.dx = Clamp16((opp.x - self.x) * sign / kPos);
		c.selfX = Clamp16(self.x * sign / kPos);
		c.selfY = Clamp16(self.y / kPos);
		c.oppY = Clamp16(opp.y / kPos);
		c.selfTime = 0;   // set by the caller: frames since the action started (ActionClock)
		c.oppTime = 0;
		c.hpLead = Clamp16(self.hp - opp.hp);
		c.selfHp = (uint8_t)(std::min)((std::max)(self.hp, 0) / 64, 255);
		// rounded up (2026-12-08, Kam's mark 2: Jin at 34 life read 0, so killRoute / superEnd took him for dead and stayed off)
		c.oppHp = (uint8_t)(std::min)(((std::max)(opp.hp, 0) + 63) / 64, 255);
		c.starter = kNoAction;   // set by the caller (ComboTrack)
		c.selfMatchPoint = BotData::MatchPoint(self.flags);
		c.oppMatchPoint = BotData::MatchPoint(opp.flags);
		c.astral = BotData::AstralReady(self.flags);
		c.facingLeft = self.facingLeft ? 1 : 0;
		const int heat = self.heat / 100;
		c.heat = (uint8_t)(heat < 0 ? 0 : heat > 127 ? 127 : heat);
		c.oppChar = (uint8_t)(oppChar & 0x3F);
		c.selfStun = Stun(self.hitstun, self.blockstun);
		c.oppStun = Stun(opp.hitstun, opp.blockstun);
		c.selfAir = self.y > 0;
		c.oppAir = opp.y > 0;
		c.odFull = self.overdrive >= 100000;
		c.nextInput = 5;
		c.last = 1;
		c.helper = kNoAction;
		c.ownHelper = kNoAction;
		if (ext)
		{
			if (ext->opp[0].action)
			{
				c.helper = ids(ext->opp[0].action);
				c.helperDx = Clamp16((ext->opp[0].x - self.x / kPos) * sign);
				c.helperDy = Clamp16(ext->opp[0].y - self.y / kPos);
				c.helperLive = ext->opp[0].flags & 1;
			}
			c.helperCount = ext->oppHelperCount > 3 ? 3 : ext->oppHelperCount;
			if (ext->self[0].action)
			{
				c.ownHelper = ids(ext->self[0].action);
				const int ox = (ext->self[0].x - opp.x / kPos) * sign / 100, oy = (ext->self[0].y - opp.y / kPos) / 100;
				c.ownHelperOx = (int8_t)(ox > 127 ? 127 : ox < -127 ? -127 : ox);
				c.ownHelperOy = (int8_t)(oy > 127 ? 127 : oy < -127 ? -127 : oy);
			}
			c.ownHelperCount = ext->selfHelperCount > 3 ? 3 : ext->selfHelperCount;
		}
		c.oppObj = kNoAction;
		c.oppProration = 100;
		if (cb && cb->oppHits > 0)
		{
			c.oppComboTime4 = (uint8_t)(std::min)((std::max)((int)cb->oppTime, 0) / 4, 255);
			c.oppProration = (uint8_t)(std::min)((std::max)((int)cb->oppProration, 0), 255);
		}
		if (obj)
		{
			// Version 5: the player's own first object is the tracked one (a puppet keeps it), and
			// the count is of objects, not of every spark on screen.
			auto clamp8 = [](int v) { return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v); };
			auto ageOf = [](const BotData::Obj& o) { return (uint8_t)((std::min)((int)o.age, 240) / 4); };
			c.ownHelper = kNoAction;
			c.ownHelperOx = c.ownHelperOy = 0;
			if (obj->self[0].action)
			{
				c.ownHelper = ids(obj->self[0].action);
				c.ownHelperOx = clamp8((obj->self[0].x - opp.x / kPos) * sign / 100);
				c.ownHelperOy = clamp8((obj->self[0].y - opp.y / kPos) / 100);
				c.ownAge = ageOf(obj->self[0]);
			}
			int count = 0;
			for (int k = 0; k < BotData::kObjects; ++k)
				count += obj->self[k].action != 0;
			c.ownHelperCount = (uint8_t)(count > 3 ? 3 : count);
			const BotData::Obj& o = obj->opp[0];
			if (o.action && ((o.flags & BotData::Obj_Hurtbox) || o.age > BotData::kLastingObject))
			{
				c.oppObj = ids(o.action);
				c.oppObjDx = clamp8((o.x - self.x / kPos) * sign / 100);
				c.oppObjDy = clamp8((o.y - self.y / kPos) / 100);
				c.oppObjAge = ageOf(o);
			}
		}
	}

	uint8_t VictimBits(const BotData::FrameVictim& v)
	{
		uint8_t bits = 0;
		for (int side = 0; side < 2; ++side)
		{
			const int16_t* w = v.value + side * BotData::kVictimPerSide;
			const int flags = w[6];
			const uint8_t b = (uint8_t)(((flags & 1) ? 1 : 0) | (w[1] > 0 ? 2 : 0) |
				((flags & 2) || (side == 1 && (flags & 4)) ? 4 : 0) | (w[0] > 0 ? 8 : 0));
			bits |= (uint8_t)(b << (side * 4));
		}
		return bits;
	}

	uint32_t Fnv(const void* data, size_t bytes, uint32_t h = 2166136261u)
	{
		const unsigned char* p = (const unsigned char*)data;
		for (size_t i = 0; i < bytes; ++i)
		{
			h ^= p[i];
			h *= 16777619u;
		}
		return h;
	}

	void ObsLog(const BotNet::Frame& f, bool act, const Case& q);
	void ObsLogAfter(int input, float cost, bool switched);

	void FillLiveSide(BotData::SideState& s, const CharData* ch)
	{
		memset(&s, 0, sizeof(s));
		s.x = ch->position_x;
		s.y = ch->position_y;
		s.action = BotData::HashAction(ch->currentAction);
		s.actionTime = (int16_t)ch->actionTimeNoHitstop;
		s.hitstun = (int16_t)ch->hitstun;
		s.blockstun = (int16_t)ch->blockstun;
		s.heat = ch->heatMeter;
		s.hp = ch->currentHP;
		s.overdrive = ch->overdriveMeter;
		s.barrier = ch->barrier;
		s.facingLeft = ch->facingLeft ? 1 : 0;
		s.flags = BotData::SideFlags(ch);
	}

	// How far into its action each side is. The recorded field (CharData::actionTimeNoHitstop)
	// is always 0 during a fight, so the time is counted instead: frames since the action
	// changed, the same way for the recordings (LoadModel) and for the live fight.
	struct ActionClock
	{
		uint32_t action = 0xFFFFFFFF;
		int16_t time = 0;
		int16_t Tick(uint32_t now)
		{
			time = now == action ? (int16_t)(std::min)(30000, time + 1) : 0;
			action = now;
			return time;
		}
	};
	ActionClock g_selfClock[kBots], g_oppClock[kBots], g_objClock[kBots];
	// The same clocks for the network, on the action itself (its hash) rather than on the case
	// search's ids: those ids only exist when recordings are loaded, and a network-only load
	// (evaluation workers) has none - every action then looked the same and the clock never
	// restarted (four-copy tests scored 45% where the visible game scored 62%, 2026-11-13).
	ActionClock g_selfHashClock[kBots], g_oppHashClock[kBots];

	// Live history: LiveBack(k) is the fight k ticks ago.
	Snap g_snaps[kBots][kHistory];
	int g_snapCount[kBots] = {};
	const Snap* LiveBack(int k) { return k >= 1 && g_snapCount[g_b] >= k ? &g_snaps[g_b][(g_snapCount[g_b] - k) % kHistory] : nullptr; }

	// The input the driven side has on this frame, as the cases store it (forward = 6 when the
	// recordings are in screen directions), -1 unknown. Set by Step.
	int g_liveInput[kBots] = { -1, -1 };
	// contAhead (2026-12-02, goal phase 2, neutral "input changes per second": every bot 8.9/s against its player's
	// 7.4/s): with a lookahead the bot decides the input of `ahead` frames later, but inputCont compared a candidate's
	// input BEFORE its own frame with the input the game applies now (decided `ahead` frames ago). Switching then
	// spliced a different input for a frame or two: one-frame A-B-A blips 0.34/s against the players' 0.03/s, 85% of
	// them at a recording switch. With contAhead the term compares the candidate's input on the frame before the one
	// it will send with the last input the bot decided. 0 = off (as before).
	float g_contAhead = 0;
	// spliceGuard (2026-12-02): the output-side cure for the same splices - right after a switch, an input that the new
	// recording holds for one frame only and then goes back to what the bot was sending is not sent (the bot keeps its
	// input one more frame). Only when it presses no new button: a one-frame tap is a real press. 1 = after a switch,
	// 2 = on any frame. 0 = off.
	float g_spliceGuard = 0;
	int g_spliceGuards[kBots] = {};
	int g_lastDecided[kBots] = { -1, -1 }, g_lastAhead[kBots] = {};
	int g_liveOppHitstun[kBots] = { -1, -1 };   // the live opponent's hitstun left at this decision (g_hitstunW)

	// "explain 1" in a test plan: each term of the cost of a pick, by name (BotEval logs them).
	enum Term { T_selfAction, T_selfTime, T_oppAction, T_oppTime, T_dx, T_selfX, T_y, T_stun, T_air, T_heat, T_odGate, T_heatGate, T_killGate, T_astral, T_finish, T_mech, T_matchPoint, T_oppChar, T_odOn, T_corner, T_starter, T_startStun, T_counter, T_hp, T_inputCont, T_history, T_dxHistory, T_hpLead, T_recency, T_odFull, T_helper, T_ownHelper, T_foreign, T_victim, kTerms };
	const char* const kTermNames[kTerms] = { "selfAction", "selfTime", "oppAction", "oppTime", "dx", "selfX", "y", "stun", "air", "heat", "odGate", "heatGate", "killGate", "astral", "finish", "mech", "matchPoint", "oppChar", "odOn", "corner", "starter", "startStun", "counter", "hp", "inputCont", "history", "dxHistory", "hpLead", "recency", "odFull", "helper", "ownHelper", "foreign", "victim" };
	float* g_explainTerms = nullptr;   // set: Cost and Context add every term into it
	static_assert(kTerms == BotRuntime::kPickTerms, "PickOption::terms holds every cost term");
	// The pick scorer's data (BotEval "set branch"): "pickLog 1" fills g_pickRec for every
	// combo decision of bot 0; g_forcePick makes the next one take a given option.
	float g_pickLogOn = 0.0f;
	float g_comboPickLog = 0;   // dev: [ComboPick] lines (see the search)
	int g_comboPickWhy[2][5] = {}, g_comboPickSeen[2] = {};
	BotRuntime::PickRecord g_pickRec;
	// "pickScore 1": combo decisions take the option the pick scorer rates best (when the bot has one)
	float g_pickScoreOn = 0.0f;
	BotRuntime::PickRecord g_pickWork[kBots];
	int g_forcePick[kBots] = { -1, -1 };
	Case g_lastLive[kBots] = {};   // the last live situation each bot saw (tests: tryall 2)
	bool g_lastLiveValid[kBots] = {};
#define ADD(t, v) do { const float add_ = (v); cost += add_; if (g_explainTerms) g_explainTerms[t] += add_; } while (0)

	// stepEdges: his next move after the one of case f, in the same recording (kNoAction: none within 90 frames)
	// (common actions - standing, landing, dashes - skipped: the step is to his next attack)
	template <class Cases>
	uint16_t NextMoveOf(const Cases& cases, size_t f, const Model& m)
	{
		const uint16_t a = cases[f].selfAction;
		for (size_t k = f + 1; k < cases.size() && k < f + 90; ++k)
		{
			if (cases[k].run == 0)
				return kNoAction;   // the recording ended
			if (cases[k].selfAction != a && !m.IsCommon(cases[k].selfAction))
				return cases[k].selfAction;
		}
		return kNoAction;
	}

	// Stage 1: how far a case is from the situation now.
	// The chance a measured combo of his works from situation q (Model::RouteEnvelope): 1 inside
	// every edge, falling off past one.
	float EnvelopeChance(const Model::RouteEnvelope& e, const Case& q)
	{
		const float scale = (std::max)(1.0f, g_envelopeScale);
		float excess = 0;
		auto side = [&](float delta, int16_t plus, int16_t minus) {
			const int16_t edge = delta >= 0 ? plus : minus;
			if (edge < 0 || edge == 32767)
				return;   // not measured / works all the way
			excess += (std::max)(0.0f, fabsf(delta) - edge);
		};
		const float dist = abs(q.dx) / 10.0f;
		const float wall = (kWall - (q.selfX + q.dx)) / 10.0f;   // the wall behind the opponent
		side(dist - e.dist, e.farther, e.nearer);
		side(e.wall - wall, e.intoCorner, e.outOfCorner);   // + = nearer the corner than he was
		if (e.selfY > 0)
			side(q.selfY / 10.0f - e.selfY, e.selfUp, e.selfDown);
		if (e.oppY > 0)
			side(q.oppY / 10.0f - e.oppY, e.oppUp, e.oppDown);
		return expf(-excess / scale);
	}

	// An opponent's projectile / trap with its hitbox out within helperClose of the player.
	inline bool Threatened(const Case& k)
	{
		const int close = (int)g_weights.helperClose;
		return k.helper != kNoAction && k.helperLive && abs(k.helperDx) <= close && abs(k.helperDy) <= close;
	}

	int g_mechFlipStops[2] = {};
	float g_oppCharCombo = 1;   // measured 12-11, off (1): see the Ghost Bots development notes "oppCharCombo"
	// mechFlip 1000 / mode 2 on by default 2026-12-11 (Kam: Izanami's ribcage): a move only ever started in a stable
	// mechanics mode (column held 1000+ combo frames, its rarer state) is not pressed into from the other state - cost,
	// committed-route break, and at the press the buttons are dropped. Izanami 3 seeds: Barrier_On instead of Barrier_Off
	// 18 -> 0, bot-only drops 17 -> 14, Combos up on all 3; the 17 other bots with such moves within noise (53 -> 53).
	float g_mechFlip = 1000, g_mechStableMin = 1000, g_mechFlipMode = 2;

	float Cost(const Case& c, const Case& q)
	{
		const Weights& w = g_weights;
		float cost = 0;
		if (c.selfAction != q.selfAction) ADD(T_selfAction, w.selfAction);
		else ADD(T_selfTime, w.selfTime * (std::min)(abs(c.selfTime - q.selfTime), 40));
		if (c.oppAction != q.oppAction) ADD(T_oppAction, w.oppAction);
		else ADD(T_oppTime, w.oppTime * (std::min)(abs(c.oppTime - q.oppTime), 40));
		// In a combo the spacing and the opponent's height decide whether the next hit connects.
		const float spacing = q.starter != kNoAction ? w.dxCombo : 1.0f;
		ADD(T_dx, spacing * w.dx * abs(c.dx - q.dx));
		ADD(T_selfX, w.selfX * abs(c.selfX - q.selfX));
		ADD(T_y, spacing * w.selfY * abs(c.selfY - q.selfY));
		ADD(T_y, spacing * w.oppY * abs(c.oppY - q.oppY));
		if (g_comboDxGate > 0 && q.starter != kNoAction)
		{
			// stored units are 0.1 px
			const int tol = (int)(g_comboGateTol * 10);
			const int over = (std::max)(0, abs(c.dx - q.dx) - tol) + (std::max)(0, abs(c.selfY - q.selfY) - tol) +
				(std::max)(0, abs(c.oppY - q.oppY) - tol);
			if (over > 0)
				ADD(T_dx, g_comboDxGate * over / 10.0f);
		}
		if (w.vy > 0)
			ADD(T_y, w.vy * (abs(c.selfVy - q.selfVy) + abs(c.oppVy - q.oppVy)));
		if (w.vyCombo > 0 && q.starter != kNoAction)
			ADD(T_y, w.vyCombo * (abs(c.selfVy - q.selfVy) + abs(c.oppVy - q.oppVy)));
		if (c.selfStun != q.selfStun) ADD(T_stun, w.selfStun);
		if (c.oppStun != q.oppStun) ADD(T_stun, w.oppStun);
		if (c.selfAir != q.selfAir) ADD(T_air, w.selfAir);
		if (c.oppAir != q.oppAir) ADD(T_air, w.oppAir);
		if (q.heat + 10 < c.heat) ADD(T_heat, w.heatLack);
		if (c.odFull != q.odFull) ADD(T_odGate, w.odGate);
		if ((c.heat >= 50) != (q.heat >= 50) || (c.heat >= 100) != (q.heat >= 100)) ADD(T_heatGate, w.heatGate);
		if ((c.oppHp < 16) != (q.oppHp < 16) || (c.oppHp < 40) != (q.oppHp < 40)) ADD(T_killGate, w.killGate);
		if ((c.selfHp < 16) != (q.selfHp < 16) || (c.selfHp < 40) != (q.selfHp < 40)) ADD(T_killGate, w.dieGate);
		if (c.astral != q.astral) ADD(T_astral, w.astralGate);
		if (q.oppHp < 24 && !c.finisher) ADD(T_finish, w.finish);
		if (w.mech > 0)
			for (int k = 0; k < kCaseMech; ++k)
			{
				const int d = abs((int)c.mech[k] - (int)q.mech[k]);
				if (d)
					ADD(T_mech, w.mech * (d >= 85 ? 1.0f : d / 85.0f));
			}
		// mechFlip (2026-12-11, being measured): in a combo, one of the character's own mechanics off in the recording and on
		// live (or the reverse) - the same input does something else then: Izanami's ribcage on in his recording made his
		// press a Barrier_Off, live it was off and the same press was a Barrier_On (combo over). The mech term above caps a
		// whole flip at w.mech (6). Only the player's own columns whose recorded range starts at 0 (0 = off).
		// mechFlip 2: only when the recording goes on to a move bound to a column's rarer state and the live column is not in it
		// (in or out of a combo: Barrier_Off pressed with the ribcage already off is a Barrier_On anywhere)
		// The live state against the one the move needs (not the recording's frame: Barrier_Off turns the ribcage off on its
		// first frame, so a recording inside it reads "off" like the live one while its button is still held - followed with
		// the ribcage off, that press is a Barrier_On). Both a recording about to start such a move and one inside it that the
		// live character is not in yet.
		if (g_mechFlipMode >= 2 && g_mechFlip > 0 && g_ageModel)
		{
			auto needs = [&](uint16_t act) -> int { return act < g_ageModel->modeCol.size() ? g_ageModel->modeCol[act] : -1; };
			int k = needs(c.next);
			if (k < 0 && c.selfAction != q.selfAction)
				k = needs(c.selfAction);
			if (k >= 0 && (q.mech[k] != 0) != g_ageModel->modeRareOn[k])
				ADD(T_mech, g_mechFlip);
		}
		if (g_mechFlipMode < 2 && g_mechFlip > 0 && q.starter != kNoAction && g_ageModel)
			for (int k = 0; k < g_ageModel->mechCount; ++k)
				if (g_ageModel->mechColumn[k] < BotData::kMechPerSide && g_ageModel->mechLow[k] == 0 && g_ageModel->mechHold[k] >= g_mechStableMin &&
					((c.mech[k] == 0) != (q.mech[k] == 0)))
					ADD(T_mech, g_mechFlip);
		if (w.victim > 0 && c.victim != q.victim)
			ADD(T_victim, w.victim * (float)__popcnt((unsigned)(c.victim ^ q.victim)));
		if (c.selfMatchPoint != q.selfMatchPoint) ADD(T_matchPoint, w.matchPoint);
		if (c.oppMatchPoint != q.oppMatchPoint) ADD(T_matchPoint, w.matchPoint);
		// oppCharCombo (2026-12-11, being measured): in a combo the opponent's body decides what connects - Carl's Rolling_A
		// from 288 px whiffs a crouching Carl where his Mai recording hit at 56 px; j.2C whiffs Izayoi off a Susanoo recording
		if (c.oppChar != q.oppChar) ADD(T_oppChar, w.oppChar * (q.starter != kNoAction ? g_oppCharCombo : 1.0f));
		if (w.threat > 0)
		{
			const int close = (int)w.helperClose;
			auto threat = [close](const Case& k) { return k.helper != kNoAction && k.helperLive && abs(k.helperDx) <= close && abs(k.helperDy) <= close; };
			if (threat(c) != threat(q)) ADD(T_helper, w.threat);
		}
		if (c.odOn != q.odOn) ADD(T_odOn, w.odOn);
		if (c.oppOdOn != q.oppOdOn) ADD(T_odOn, w.oppOdOn);
		if (w.corner > 0 || w.selfCorner > 0)
		{
			const float scale = q.starter != kNoAction ? w.cornerCombo : 1.0f;
			const int cap = (int)w.cornerCap;
			auto wallAhead = [cap](const Case& k) { const int d = kWall - (k.selfX + k.dx); return d < 0 ? 0 : d > cap ? cap : d; };
			auto wallBehind = [cap](const Case& k) { const int d = kWall + k.selfX; return d < 0 ? 0 : d > cap ? cap : d; };
			ADD(T_corner, scale * (w.corner * abs(wallAhead(c) - wallAhead(q)) + w.selfCorner * abs(wallBehind(c) - wallBehind(q))));
		}
		if (q.starter != kNoAction && g_followObj > 0 && g_ageModel && g_ageModel->puppet &&
			g_ageModel->IsPuppet(c.ownHelper) && g_ageModel->IsPuppet(q.ownHelper))
		{
			// In a combo, where the own object is (Nirvana, a graviton) decides whether the next
			// hit connects: ranked in the first stage, so the recordings with it in the same place
			// reach the shortlist at all, and counted in the follow test (Cost), so a recording
			// whose object was elsewhere is left.
			const int d = (std::min)(abs(c.ownHelperOx - q.ownHelperOx), 60) + (std::min)(abs(c.ownHelperOy - q.ownHelperOy), 60);
			const BotData::CharRule& r = *g_ageModel->rule;
			if (d > r.tolerance) ADD(T_ownHelper, g_followObj * r.weight * (d - r.tolerance));
			// ... and how far into its move it is (its hit connects at one frame of it)
			if (c.ownHelper == q.ownHelper && g_objTime > 0)
				ADD(T_ownHelper, g_objTime * (std::min)(abs((int)c.ownObjTime - (int)q.ownObjTime), 30));
		}
		if (q.starter != kNoAction && g_comboGauge > 0 && g_ageModel && g_ageModel->gaugeSlot >= 0)
		{
			// The character's combo gauge (Relius's Ignis meter): a route made with it elsewhere.
			const int k = g_ageModel->gaugeSlot;
			ADD(T_mech, g_comboGauge * g_ageModel->rule->gaugeWeight * abs((int)c.mech[k] - (int)q.mech[k]) / 25.5f);
		}
		if (q.starter != kNoAction && g_ageModel && g_ageModel->hasCombo)
		{
			// How far into the combo it is (the game's hitstun decay) and how much damage is left.
			ADD(T_startStun, g_comboTimeW * (std::min)(abs((int)c.oppComboTime4 - (int)q.oppComboTime4), 30));
			ADD(T_startStun, g_prorationW * (std::min)(abs((int)c.oppProration - (int)q.oppProration), 50) / 5.0f);
		}
		if (q.starter != kNoAction)
		{
			if (c.starter != q.starter)
			{
				ADD(T_starter, w.starter);
				// counterAny (2026-12-04, Kam's 12-03 mark 10): a Fatal / counter-hit opener against a recording whose
				// combo began without one is another situation even when the openers differ - after his 5D anti-air
				// Fatal (22 in his replays) he never MidAssaults, after a normal one he does 7 of 32
				if (g_counterAny > 0 && c.startCounter != q.startCounter) ADD(T_counter, w.counter * g_counterAny);
			}
			else
			{
				ADD(T_startStun, w.startStun * (std::min)(abs(c.startStun - q.startStun), 20));
				if (c.startCounter != q.startCounter) ADD(T_counter, w.counter);
			}
			ADD(T_hp, w.oppHp * (std::min)(abs(c.oppHp - q.oppHp), 60));
			ADD(T_hp, w.selfHp * (std::min)(abs(c.selfHp - q.selfHp), 60));
		}
		return cost;
	}

	// Stage 2, added to stage 1 for the shortlist: how the fight got here, what is at stake,
	// and what else is on screen.
	// pressWin: the measured miss rate of case i's next press from the live situation q (-1 = not in a combo / no data);
	// a recording that ends the combo first gives pressWinStop
	float g_pwTickMin[kBots] = { 9, 9 }; int g_pwTickN[kBots] = {}; int g_pwPath[kBots] = {};   // 1 route hold, 2 follow kept, 3 searched, 4 switchTiming, 0 other   // the lowest seen this decision (pressWinLog)
	// pressWinLog: the last pick's prediction, and the live press being watched for a hit
	struct PwTrack { int tick = 0; int predBucket = -1, predTick = 0; bool predSwitch = false; float predMin = 9;
		int prevDx = 0, prevHs = -1, prevHp = 0; uint16_t prevAction = 0xFFFF;
		int pendTick = -1, pendBucket = 0, pendPred = -1, pendAge = 0, pendHs = 0, predN = 0, pendN = 0, predPath = 0, pendPath = 0; bool pendSwitch = false; float pendMin = 9; };
	PwTrack g_pw[kBots];
	int g_pwRouteBreaks[kBots] = {};
	float PressMiss(const CaseStore& cases, int i, const Case& q, int* bucket = nullptr)
	{
		if (q.starter == kNoAction || q.oppStun != 1 || !g_ageModel || g_lastAttack[g_b] == kNoAction ||
			g_liveOppHitstun[g_b] < 0 || g_ageModel->oppHitstun.size() != cases.size())
			return -1;
		const Model& m = *g_ageModel;
		const Case& c = cases[i];
		size_t press = 0;
		bool rose = false;
		for (size_t k = (size_t)i + 1; k < cases.size() && k < (size_t)i + 90 && cases[k].run >= 1; ++k)
		{
			if (cases[k].selfAction != cases[k - 1].selfAction && !m.IsCommon(cases[k].selfAction)) { press = k; break; }
			if (m.oppHitstun[k] > m.oppHitstun[k - 1] + 1) rose = true;
		}
		if (bucket) *bucket = 5;
		if (press == 0)
			return g_pressWinStop;
		const uint16_t from = !m.IsCommon(c.selfAction) && c.selfAction == q.selfAction ? c.selfAction : g_lastAttack[g_b];
		const uint16_t nx = cases[press].selfAction;
		if (from == nx)
		{
			if (bucket) *bucket = 0;
			return 0.08f;   // the same move again (a rekka, a multi-part special): not a step
		}
		const auto it = m.pressWin.find(((uint32_t)from << 16) | nx);
		if (bucket) *bucket = 4;
		if (it == m.pressWin.end())
			return 0.65f;
		const int f = (int)(press - 1 - (size_t)i);
		const int hs = rose ? (int)m.oppHitstun[press - 1] : g_liveOppHitstun[g_b] - f;
		const int dx = abs((int)q.dx + (int)cases[press - 1].dx - (int)c.dx);
		const bool dxIn = dx >= it->second.dxLo && dx <= it->second.dxHi;
		const bool hsIn = hs > 0 && hs >= it->second.hsLo && hs <= it->second.hsHi;
		if (bucket) *bucket = dxIn && hsIn ? 0 : hsIn ? 1 : dxIn ? 2 : 3;
		return dxIn && hsIn ? 0.08f : hsIn ? 0.22f : dxIn ? 0.36f : 0.47f;
	}

	float Context(const CaseStore& cases, int i, const Case& q)
	{
		const Weights& w = g_weights;
		const Case& c = cases[i];
		float cost = 0;
		// unmeasuredW (2026-12-12, item 3): in a combo, a recording whose next attack (jumps, landings, walks skipped) makes a step
		// (this attack > that one) that is not among the steps of his true combos (no measured step edge, either height):
		// Carl's presses into such steps missed 44% (12-18% into his own), Izanami's 28% (10%)
		// (the step from the LIVE last attack: 844 of Carl's 1175 such presses came within 24 frames of a switch, onto a recording
		// whose own step was his but which the live character reached through another attack)
		if (g_unmeasuredW > 0 && q.starter != kNoAction && g_ageModel && g_lastAttack[g_b] != kNoAction)
		{
			const uint16_t from = !g_ageModel->IsCommon(c.selfAction) && c.selfAction == q.selfAction ? c.selfAction : g_lastAttack[g_b];
			const uint16_t nx = NextMoveOf(cases, (size_t)i, *g_ageModel);
			// unmeasuredStop: a recording that ends the combo here (no next attack) costs the same, so the term only sorts his
			// own steps ahead of unknown ones and never makes stopping cheaper than trying (Izanami at 1000 without it: stops 3 -> 6)
			if (nx == kNoAction && g_unmeasuredStop > 0 && q.oppStun == 1)
				ADD(T_finish, g_unmeasuredW);
			if (nx != kNoAction)
			{
				const uint32_t key = ((uint32_t)from << 16) | nx;
				if (g_ageModel->stepEdge[0].find(key) == g_ageModel->stepEdge[0].end() && g_ageModel->stepEdge[1].find(key) == g_ageModel->stepEdge[1].end())
					ADD(T_finish, g_unmeasuredW);   // (booked with "finish": the term list is fixed by the pick scorer files)
			}
		}
		if ((g_pressWinW > 0 || g_pressWinLog > 0) && q.starter != kNoAction && q.oppStun == 1)
		{
			const float miss = PressMiss(cases, i, q);
			if (miss >= 0)
			{
				if (g_pressWinW > 0)
					ADD(T_finish, g_pressWinW * miss);
				if (miss < g_pwTickMin[g_b]) g_pwTickMin[g_b] = miss;
				++g_pwTickN[g_b];
			}
		}
		// contAhead 2: in neutral only (no combo either way, nobody in hitstun or blockstun) - at 1 everywhere it cost
		// Xcal's combos (78.0 -> 72.3) and Kam's Kokonoe's defence (95.3 -> 88.2): there the exact recording matters more
		if (g_contAhead > 0 && (g_contAhead < 2 || (q.starter == kNoAction && q.selfStun == 0 && q.oppStun == 0)) &&
			g_lastAhead[g_b] > 0 && w.inputCont > 0 && g_lastDecided[g_b] >= 0 && c.run >= 1)
		{
			// the candidate's input on the frame before the one it would send (i - 1 + ahead), against the last one sent
			int j = i - 1;
			for (int k = 0; k < g_lastAhead[g_b] && j + 1 < (int)cases.size() && !cases[j].last; ++k)
				++j;
			if (cases[j].nextInput != (uint8_t)g_lastDecided[g_b])
				ADD(T_inputCont, w.inputCont);
		}
		else if (w.inputCont > 0 && g_liveInput[g_b] >= 0 && c.run >= 1 && cases[i - 1].nextInput != (uint8_t)g_liveInput[g_b])
			ADD(T_inputCont, w.inputCont);
		const int comboAge = q.starter != kNoAction ? g_combo[g_b].age : 1 << 30;
		for (int k = 0; k < kLagCount; ++k)
		{
			const int lag = kLags[k];
			const float scale = lag > comboAge ? w.historyPre : 1.0f;
			const float hw = w.history[k] * scale, dw = w.dxHistory[k] * scale;
			const Snap* live = LiveBack(lag);
			const Case* past = c.run >= lag ? &cases[i - lag] : nullptr;
			if (hw > 0 && (live || past))
			{
				if (!live || !past)
					ADD(T_history, 2 * hw);
				else
				{
					if (past->selfAction != live->selfAction) ADD(T_history, hw);
					if (past->oppAction != live->oppAction) ADD(T_history, hw);
				}
			}
			if (dw > 0)
				ADD(T_dxHistory, dw * abs((past ? past->dx : c.dx) - (live ? live->dx : q.dx)));
		}
		ADD(T_hpLead, w.hpLead * abs(c.hpLead - q.hpLead));
		if (w.recency > 0)
			ADD(T_recency, w.recency * g_ageModel->Age(i));
		if (w.foreign > 0 && g_ageModel->Foreign(i))
		{
			ADD(T_foreign, w.foreign);
			// Others' recordings fill gaps; they must not bring in habits he does not have.
			if (!g_ageModel->OwnMove(c.selfAction) || (c.next != kNoAction && !g_ageModel->OwnMove(c.next)))
				ADD(T_foreign, w.foreignNew);
		}
		if (c.odFull != q.odFull) ADD(T_odFull, w.odFull);
		ADD(T_heat, w.heat * abs(c.heat - q.heat));
		const bool ch = c.helper != kNoAction, qh = q.helper != kNoAction;
		if (ch != qh)
			ADD(T_helper, w.helper);
		else if (ch)
		{
			if (c.helper != q.helper) ADD(T_helper, w.helperAction);
			ADD(T_helper, w.helperDx * (std::min)(abs(c.helperDx - q.helperDx), 4000));
			ADD(T_helper, w.helperDy * (std::min)(abs(c.helperDy - q.helperDy), 4000));
			if (c.helperLive != q.helperLive) ADD(T_helper, w.helperLive);
		}
		ADD(T_helper, w.helperCount * abs(c.helperCount - q.helperCount));
		if (c.ownHelper != q.ownHelper) ADD(T_ownHelper, w.ownHelper);
		else if (c.ownHelper != kNoAction)
			ADD(T_ownHelper, w.ownHelperPos * ((std::min)(abs(c.ownHelperOx - q.ownHelperOx), 60) + (std::min)(abs(c.ownHelperOy - q.ownHelperOy), 60)));
		ADD(T_ownHelper, w.ownHelperCount * abs(c.ownHelperCount - q.ownHelperCount));
		if (c.ownHelper != kNoAction && c.ownHelper == q.ownHelper)
			ADD(T_ownHelper, w.objAge * abs(c.ownAge - q.ownAge));
		const bool co = c.oppObj != kNoAction, qo = q.oppObj != kNoAction;
		if (co != qo)
			ADD(T_helper, w.oppObj);
		else if (co)
		{
			if (c.oppObj != q.oppObj) ADD(T_helper, w.oppObjAction);
			ADD(T_helper, w.oppObjPos * ((std::min)(abs(c.oppObjDx - q.oppObjDx), 60) + (std::min)(abs(c.oppObjDy - q.oppObjDy), 60)));
			ADD(T_helper, w.objAge * abs(c.oppObjAge - q.oppObjAge));
		}
		// stunAhead (2026-12-12, being measured): a recording whose opponent has more hitstun left than the live one presses
		// late against the live stun: Carl's presses with 6+ frames less live hitstun than recorded missed 28-50% (7.8% when it
		// matched), 77% of them right after a switch to that recording. One-sided: per frame past stunAheadTol.
		if (g_stunAhead > 0 && q.starter != kNoAction && q.oppStun == 1 && c.oppStun == 1 && g_ageModel &&
			(size_t)i < g_ageModel->oppHitstun.size() && g_liveOppHitstun[g_b] >= 0)
		{
			const int ahead = (int)g_ageModel->oppHitstun[i] - g_liveOppHitstun[g_b] - (int)g_stunAheadTol;
			if (ahead > 0)
				ADD(T_stun, g_stunAhead * (std::min)(20, ahead));
		}
		if (g_hitstunW > 0 && q.starter != kNoAction && q.oppStun == 1 && c.oppStun == 1 && g_ageModel &&
			(size_t)i < g_ageModel->oppHitstun.size() && g_liveOppHitstun[g_b] >= 0)
			ADD(T_stun, g_hitstunW * (std::min)(20, abs((int)g_ageModel->oppHitstun[i] - g_liveOppHitstun[g_b])));
		if (g_reachW > 0 && q.starter != kNoAction && g_ageModel && cases[i].next != kNoAction && cases[i].next != cases[i].selfAction)
		{
			const auto r = g_ageModel->reach.find(((uint32_t)cases[i].selfAction << 16) | cases[i].next);
			if (r != g_ageModel->reach.end())
			{
				const int tol = (int)(g_reachTol * 10);
				const int out = (std::max)(0, r->second.lo - tol - q.dx) + (std::max)(0, q.dx - r->second.hi - tol);
				++g_reachChecks[g_b];
				if (out > 0)
				{
					++g_reachOut[g_b];
					ADD(T_dx, g_reachW * out / 10.0f);
				}
				if (g_reachChecks[g_b] % 200000 == 0)
					LOG(1, "[BotRuntime] bot %d reach: %d of %d candidates in combos priced as out of reach\n", g_b, g_reachOut[g_b], g_reachChecks[g_b]);
			}
		}
		// A recorded continuation whose combo "goes on" only through a gap the opponent could have
		// teched (counted on the old rule, ended on the hitstun-only one): the live opponent may take it.
		if (g_gapRouteW > 0 && q.starter != kNoAction && g_ageModel && (size_t)i < g_ageModel->comboLeftHit.size() &&
			g_ageModel->comboLeft[i] > 0 && g_ageModel->comboLeftHit[i] == 0)
			ADD(T_starter, g_gapRouteW);
		if (g_gapAheadW > 0 && q.starter != kNoAction && g_ageModel && (size_t)i < g_ageModel->comboLeftHit.size() &&
			g_ageModel->comboLeft[i] > g_ageModel->comboLeftHit[i])
			ADD(T_starter, g_gapAheadW);
		if (g_odLeftW > 0 && q.odOn && g_ageModel && (size_t)i < g_ageModel->odLeft.size() && g_ageModel->odLeft[i] > 0)
			ADD(T_odOn, g_odLeftW * abs((int)g_ageModel->odLeft[i] - g_liveOdLeft[g_b]));
		if (g_odAgeW > 0 && q.odOn && g_ageModel && (size_t)i < g_ageModel->odAge.size() && g_ageModel->odAge[i] > 0)
			ADD(T_odOn, g_odAgeW * abs((int)g_ageModel->odAge[i] - g_liveOdAge[g_b]));
		if (g_comboLeftW > 0 && q.starter != kNoAction && g_ageModel && (size_t)i < g_ageModel->comboLeft.size())
		{
			const std::vector<uint8_t>& leftOf =
				g_trueCombo >= 2 && g_ageModel->comboLeftHit.size() == g_ageModel->comboLeft.size() ? g_ageModel->comboLeftHit
				: g_trueCombo > 0 && g_ageModel->comboLeftTrue.size() == g_ageModel->comboLeft.size() ? g_ageModel->comboLeftTrue
				: g_ageModel->comboLeft;
			const int left = leftOf[i] * 64;
			ADD(T_starter, g_comboLeftW * (3000 - (std::min)(3000, left)) / 1000.0f);
		}
		return cost;
	}

#undef ADD

	void SetMessage(const std::string& msg)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status[g_b].message = msg;
	}

	// ---- loading (worker thread) ----------------------------------------------------------

	// One replay of frames.bin, inflated and its arrays unpacked (LoadModel's decoder threads).
	struct DecodedSegment
	{
		BotData::SegmentHeader h = {};
		std::vector<unsigned char> packed, raw;
		size_t frameBytes = 0, extBytes = 0, mechBytes = 0, objBytes = 0, comboBytes = 0, victimBytes = 0;
		bool ok = false;
		bool outOfMemory = false;   // not ok because memory ran out, not because the data is damaged
		bool done = false;   // SegmentDecoder::m_mutex
	};

	void DecodeSegment(DecodedSegment& d)
	{
		const BotData::SegmentHeader& h = d.h;
		// Version 1: Frame[]. Version 2: Frame[] then FrameExt[]. Version 3: ... then FrameMech[].
		// Version 4: the same, each array by columns.
		d.frameBytes = h.frameCount * sizeof(BotData::Frame);
		d.extBytes = h.version >= 2 ? h.frameCount * sizeof(BotData::FrameExt) : 0;
		d.mechBytes = h.version >= 3 ? h.frameCount * sizeof(BotData::FrameMech) : 0;
		d.objBytes = h.version >= 5 ? h.frameCount * sizeof(BotData::FrameObj) : 0;
		d.comboBytes = h.version >= 6 ? h.frameCount * sizeof(BotData::FrameComboPacked) : 0;
		// Version 7's FrameVictim follows (the network reads it live; the cases keep a summary, Case::victim).
		d.victimBytes = h.version >= 7 ? h.frameCount * sizeof(BotData::FrameVictim) : 0;
		const size_t objMoreBytes = h.version >= 8 ? h.frameCount * sizeof(BotData::FrameObjMore) : 0;   // the network reads slots 5-8 live
		const size_t frameBytes = d.frameBytes, extBytes = d.extBytes, mechBytes = d.mechBytes, objBytes = d.objBytes,
			comboBytes = d.comboBytes, victimBytes = d.victimBytes;
		const size_t wantBytes = frameBytes + extBytes + mechBytes + objBytes + comboBytes + victimBytes + objMoreBytes;
		std::vector<unsigned char> columns(wantBytes);
		mz_ulong rawSize = (mz_ulong)wantBytes;
		const bool inflated = mz_uncompress(columns.data(), &rawSize, d.packed.data(), h.compressedSize) == MZ_OK && rawSize == wantBytes;
		std::vector<unsigned char>().swap(d.packed);
		if (!inflated)
			return;
		if (h.version < 4)
		{
			d.raw.swap(columns);
			d.ok = true;
			return;
		}
		d.raw.resize(wantBytes);
		unsigned char* raw = d.raw.data();
		BotData::UnpackColumns(columns.data(), h.frameCount, sizeof(BotData::Frame), raw);
		BotData::UnpackColumns(columns.data() + frameBytes, h.frameCount, sizeof(BotData::FrameExt), raw + frameBytes);
		BotData::UnpackColumns(columns.data() + frameBytes + extBytes, h.frameCount, sizeof(BotData::FrameMech), raw + frameBytes + extBytes);
		if (objBytes)
			BotData::UnpackColumns(columns.data() + frameBytes + extBytes + mechBytes, h.frameCount, sizeof(BotData::FrameObj),
				raw + frameBytes + extBytes + mechBytes);
		if (comboBytes)
			BotData::UnpackColumns(columns.data() + frameBytes + extBytes + mechBytes + objBytes, h.frameCount,
				sizeof(BotData::FrameComboPacked), raw + frameBytes + extBytes + mechBytes + objBytes);
		if (victimBytes)
			BotData::UnpackColumns(columns.data() + frameBytes + extBytes + mechBytes + objBytes + comboBytes, h.frameCount,
				sizeof(BotData::FrameVictim), raw + frameBytes + extBytes + mechBytes + objBytes + comboBytes);
		d.ok = true;
	}

	// A few threads that decode the replays LoadModel reads, while it makes cases of the ones
	// before. Below normal priority: the game's own threads go first. Joined when it goes.
	class SegmentDecoder
	{
	public:
		SegmentDecoder()
		{
			const unsigned cores = std::thread::hardware_concurrency();
			const unsigned threads = cores > 3 ? (std::min)(4u, cores - 2) : 0;   // 0: decoded on the loading thread
			for (unsigned i = 0; i < threads; ++i)
				m_threads.emplace_back([this]() { Run(); });
		}
		~SegmentDecoder()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_stop = true;
			}
			m_wake.notify_all();
			for (std::thread& t : m_threads)
				t.join();
		}
		// How many replays to keep in flight.
		size_t Ahead() const { return m_threads.empty() ? 1 : m_threads.size() * 2; }
		void Add(const std::shared_ptr<DecodedSegment>& d)
		{
			if (m_threads.empty())
			{
				DecodeSegment(*d);
				d->done = true;
				return;
			}
			std::lock_guard<std::mutex> lock(m_mutex);
			m_jobs.push_back(d);
			m_wake.notify_one();
		}
		void Wait(DecodedSegment& d)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_doneWake.wait(lock, [&d]() { return d.done; });
		}

	private:
		void Run()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			for (;;)
			{
				std::shared_ptr<DecodedSegment> d;
				{
					std::unique_lock<std::mutex> lock(m_mutex);
					m_wake.wait(lock, [this]() { return m_stop || !m_jobs.empty(); });
					if (m_jobs.empty())
						return;
					d = m_jobs.front();
					m_jobs.pop_front();
				}
				try
				{
					DecodeSegment(*d);
				}
				catch (...)
				{
					d->ok = false;   // (out of memory: the replay is left out, as a bad one is)
					d->outOfMemory = true;
				}
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					d->done = true;
				}
				m_doneWake.notify_all();
			}
		}
		std::vector<std::thread> m_threads;
		std::mutex m_mutex;
		std::condition_variable m_wake, m_doneWake;
		std::deque<std::shared_ptr<DecodedSegment>> m_jobs;
		bool m_stop = false;
	};

	bool LoadModel(uint64_t steamId, int character, int holdoutMod, int holdoutRem, bool netOnly, Model& model, int& replays, std::string& name, std::string& error,
		int preferOpp = -1, size_t maxCases = kMaxCases, const std::function<bool()>& stopped = nullptr)
	{
		model.maxCases = maxCases;
		const std::wstring folder = BotData::BotFolder(steamId, character);
		{
			// Which mechanics columns this bot's recordings use.
			BotData::MechRange range;
			const bool mechRead = BotData::LoadMechRange(folder, range);
			if (!mechRead)
				(GetFileAttributesW((folder + L"\\mech.bin").c_str()) == INVALID_FILE_ATTRIBUTES ? model.filesMissing : model.filesDamaged) |= File_Mechanics;
			if (mechRead)
				for (int c = 0; c < BotData::kMechColumns && model.mechCount < kCaseMech; ++c)
					if (range.high[c] > range.low[c])
					{
						model.mechColumn[model.mechCount] = c;
						model.mechLow[model.mechCount] = range.low[c];
						model.mechHigh[model.mechCount] = range.high[c];
						++model.mechCount;
					}
			LOG(1, "[BotRuntime] character mechanics in the recordings: %d column(s)\n", model.mechCount);
		}
		name = BotData::BotIniName(folder);

		FILE* f = nullptr;
		if (_wfopen_s(&f, (folder + L"\\frames.bin").c_str(), L"rb") != 0 || !f)
		{
			error = "this bot has no recorded replays yet";
			return false;
		}
		std::unique_ptr<FILE, int (*)(FILE*)> closeFile(f, fclose);   // also on an exception
		// One replay at a time: decompressed, turned into cases, dropped. Holding them all at
		// once (an earlier version) ran a 300-replay bot out of address space.
		const uint32_t fwalk = BotData::HashAction("CmnActFWalk");
		int walkLeft4 = 0, walkLeft6 = 0;
		replays = 0;
		bool full = false;
		auto addId = [&model](uint32_t hash) { return model.AddId(hash); };
		BotData::SegmentHeader h;
		std::unordered_set<std::string> heldPrefixes;
		// More recorded frames than the cap (maxCases): which replays are taken. Every replay against the
		// opponent the bot is about to fight first, then the newest. Taking them in file order
		// until full kept a different part of each matchup (Celica with 2,214 replays: 58 of
		// her 234 Ragna replays, all 12 of Lambda's, 2026-11-21) and never the newest ones.
		// The chosen replays are then read in file order as before (the held-out rule counts
		// replays in that order, so exams keep the same split).
		// Replay dates (each a read of the replay file's header: a hard-drive seek per replay),
		// kept in the bot's dates.tsv once known.
		// Combo envelopes of his combos, by replay: (round, frame before the first hit, envelope).
		std::unordered_map<std::string, std::vector<std::tuple<int, int, Model::RouteEnvelope>>> envelopeOf;
		{
			FILE* e = nullptr;
			if (_wfopen_s(&e, (folder + L"\\envelope.tsv").c_str(), L"rb") == 0 && e)
			{
				char line[256];
				while (fgets(line, sizeof(line), e))
				{
					if (line[0] == '#')
						continue;
					char file[40] = {};
					int r = 0, f = 0, v[13] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1 };
					if (sscanf_s(line, "%39s %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", file, (unsigned)sizeof(file), &r, &f,
						&v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12]) >= 15)
					{
						Model::RouteEnvelope env;
						int16_t* out = &env.dist;
						for (int k = 0; k < 13; ++k)
							out[k] = (int16_t)(std::max)(-32768, (std::min)(32767, v[k]));
						envelopeOf[file].emplace_back(r, f, env);
					}
				}
				fclose(e);
			}
		}
		std::unordered_map<std::string, int> dates;
		size_t datesRead = 0;
		{
			FILE* d = nullptr;
			if (_wfopen_s(&d, (folder + L"\\dates.tsv").c_str(), L"rb") == 0 && d)
			{
				char line[96];
				while (fgets(line, sizeof(line), d))
				{
					char name[40] = {};
					int ymd = 0;
					// (an unknown date, 0, an older mod kept: asked again, its replay file may be here now)
					if (sscanf_s(line, "%39s %d", name, (unsigned)sizeof(name), &ymd) == 2 && ymd > 0)
						dates[name] = ymd;
				}
				fclose(d);
			}
			datesRead = dates.size();
		}
		// An unknown date is not kept in dates.tsv: a replay file missing at one load (the cache
		// cleared) is dated at a later one once it is back.
		std::unordered_set<std::string> undated;
		auto dateOf = [&dates, &undated](const char* filename) {
			const std::string name(filename, strnlen(filename, 31));
			const auto it = dates.find(name);
			if (it != dates.end())
				return it->second;
			if (undated.count(name))
				return 0;
			const int ymd = BotData::ReplayDate(filename);
			if (ymd > 0)
				dates[name] = ymd;
			else
				undated.insert(name);
			return ymd;
		};
		// The colour each replay was played in (a read of the replay file each, as the dates),
		// kept in the bot's colours.tsv once known.
		std::unordered_map<std::string, int> colours;
		size_t coloursRead = 0;
		{
			FILE* d = nullptr;
			if (_wfopen_s(&d, (folder + L"\\colours.tsv").c_str(), L"rb") == 0 && d)
			{
				char line[96];
				while (fgets(line, sizeof(line), d))
				{
					char key[48] = {};
					int colour = -1;
					if (sscanf_s(line, "%47s %d", key, (unsigned)sizeof(key), &colour) == 2)
						colours[key] = colour;
				}
				fclose(d);
			}
			coloursRead = colours.size();
		}
		auto colourOf = [&colours](const char* filename, int side) {
			const std::string key = std::string(filename, strnlen(filename, 31)) + (side ? "/2" : "/1");
			const auto it = colours.find(key);
			if (it != colours.end())
				return it->second;
			const int colour = BotData::ReplayColour(filename, side);
			if (colour >= 0)
				colours[key] = colour;   // (not in the replay cache: asked again next time, it may be by then)
			return colour;
		};
		std::vector<char> chosen;
		{
			struct Seg { uint32_t frames; int opp; int date; int index; std::string name; };
			std::vector<Seg> segs;
			uint64_t total = 0;
			int counted = 0;
			std::unordered_set<std::string> held;
			BotData::ForEachSegment(folder + L"\\frames.bin", [&](const BotData::SegmentHeader& sh) {
				const bool augmented = sh.filename[31] == BotData::kAugmentMark;
				bool out = netOnly || augmented;
				if (!augmented)
				{
					++counted;
					const int also = (int)g_holdoutAlso;
					const bool heldOut = holdoutMod > 0 && ((counted - 1) % holdoutMod == holdoutRem ||
						(also & (1 << ((counted - 1) % holdoutMod))) != 0 || sh.filename[31] == BotData::kTestOnlyMark);
					out = out || heldOut;
				}
				segs.push_back({ sh.frameCount, out ? -2 : (int)sh.oppChar, 0, (int)segs.size(), std::string(sh.filename, strnlen(sh.filename, 31)) });
				if (!out)
					total += sh.frameCount;
				return true;
			});
			model.framesRecorded = total;
			const uint64_t room = maxCases * 97 / 100;   // the player-away frames dropped make a little more fit
			if (total > room)
			{
				// the dates: the replay files' own (the cache or the archive), or dates.tsv
				for (Seg& g : segs)
					if (g.opp != -2)
						g.date = dateOf(g.name.c_str());
				std::vector<Seg> order;
				for (const Seg& g : segs)
					if (g.opp != -2)
						order.push_back(g);
				std::stable_sort(order.begin(), order.end(), [preferOpp](const Seg& x, const Seg& y) {
					const bool xm = preferOpp >= 0 && x.opp == preferOpp, ym = preferOpp >= 0 && y.opp == preferOpp;
					if (xm != ym)
						return xm;
					if (x.date != y.date)
						return x.date > y.date;   // newest first (unknown dates last)
					return x.index > y.index;     // then the ones recorded last
				});
				chosen.assign(segs.size(), 0);
				uint64_t taken = 0;
				int matchup = 0, picked = 0;
				for (const Seg& g : order)
				{
					if (taken + g.frames > room)
						continue;   // a shorter one further down may still fit
					taken += g.frames;
					chosen[g.index] = 1;
					++picked;
					if (preferOpp >= 0 && g.opp == preferOpp)
						++matchup;
				}
				model.capped = true;
				model.preferOpp = preferOpp;
				int matchupAll = 0;
				for (const Seg& g : order)
					matchupAll += preferOpp >= 0 && g.opp == preferOpp;
				LOG(1, "[BotRuntime] %llu recorded frames, room for %llu: taking %d of %zu replays (against character %d: %d of %d, then the newest)\n",
					(unsigned long long)total, (unsigned long long)room, picked, order.size(), preferOpp, matchup, matchupAll);
			}
			for (const Seg& g : segs)
				if (g.opp != -2 && (chosen.empty() || chosen[g.index]))
					++model.replaysPlanned;
		}
		// Inflating and unpacking a replay is most of a load (4 GB for a 1,000-replay bot, ~9 s on
		// one core): worker threads do it a few replays ahead, and the cases are made here, one
		// replay at a time in file order, as before.
		SegmentDecoder decoder;
		std::deque<std::shared_ptr<DecodedSegment>> ahead;
		const ULONGLONG loopStarted = GetTickCount64();
		ULONGLONG waitedMs = 0;
		const auto useSegment = [&](DecodedSegment& d) {
			const BotData::SegmentHeader& h = d.h;
			if (!full && stopped && stopped())
				full = true;   // the bot was stopped or replaced: the rest is skipped, and the load fails below
			if (full)
				return;
			// Stop taking replays in while the game still has room to load a match: what is
			// loaded so far is the bot.
			MEMORYSTATUSEX mem = { sizeof(mem) };
			bool low = GlobalMemoryStatusEx(&mem) && mem.ullAvailVirtual < kMinFreeAddressSpace;
			// The 4 GB build keeps its upper half in reserve until something needs it: this does
			// (two bots loaded for a bot against bot match do not fit in the lower half).
			if (low && HighMemoryReserve::IsHeld() && HighMemoryReserve::Release("a bot's recordings need the room"))
				low = GlobalMemoryStatusEx(&mem) && mem.ullAvailVirtual < kMinFreeAddressSpace;
			// ReplayAI\simulatememcut.txt holding N: the memory runs out after N replays (to test what the page says)
			static const int simulatedCut = [] {
				int n = 0;
				FILE* sim = nullptr;
				if (_wfopen_s(&sim, GamePathW(L"BBCF_IM\\ReplayAI\\simulatememcut.txt").c_str(), L"r") == 0 && sim)
				{
					if (fscanf_s(sim, "%d", &n) != 1)
						n = 0;
					fclose(sim);
				}
				return n;
			}();
			if (simulatedCut > 0 && replays >= simulatedCut)
				low = true;
			if (model.cases.size() + h.frameCount > maxCases || low)
			{
				full = true;
				model.cutByMemory = low;
				LOG(1, "[BotRuntime] memory limit: stopping at %d replays, %zu cases (%llu MB of address space free)\n",
					replays, model.cases.size(), (unsigned long long)(mem.ullAvailVirtual >> 20));
				return;
			}
			const ULONGLONG waitFrom = GetTickCount64();
			decoder.Wait(d);
			waitedMs += GetTickCount64() - waitFrom;
			if (!d.ok)
			{
				if (!d.outOfMemory)
					++model.recordingsBad;   // its data does not unpack: a damaged file (the health status)
				else if (!model.cutByMemory)
				{
					// memory ran out unpacking it: the bot loaded short of memory, its files are fine
					model.cutByMemory = true;
					LOG(1, "[BotRuntime] memory ran out unpacking a replay at %d replays: the load counts as cut by memory\n", replays);
				}
				return;
			}
			const std::vector<unsigned char>& raw = d.raw;
			const size_t frameBytes = d.frameBytes, extBytes = d.extBytes, mechBytes = d.mechBytes, objBytes = d.objBytes,
				comboBytes = d.comboBytes, victimBytes = d.victimBytes;
			const BotData::Frame* frames = (const BotData::Frame*)raw.data();
			const BotData::FrameExt* ext = h.version >= 2 ? (const BotData::FrameExt*)(raw.data() + frameBytes) : nullptr;
			const BotData::FrameMech* mech = h.version >= 3 ? (const BotData::FrameMech*)(raw.data() + frameBytes + extBytes) : nullptr;
			const BotData::FrameObj* objs = h.version >= 5 ? (const BotData::FrameObj*)(raw.data() + frameBytes + extBytes + mechBytes) : nullptr;
			if (objs)
				model.hasObjects = true;
			const BotData::FrameComboPacked* combos = h.version >= 6 ?
				(const BotData::FrameComboPacked*)(raw.data() + frameBytes + extBytes + mechBytes + objBytes) : nullptr;
			if (combos)
				model.hasCombo = true;
			const BotData::FrameVictim* victims = victimBytes ?
				(const BotData::FrameVictim*)(raw.data() + frameBytes + extBytes + mechBytes + objBytes + comboBytes) : nullptr;
			if (h.version >= 8)
				model.perCharObjects = true;
			const size_t frameCount = h.frameCount;
			// A match the player was not at the controls for (standing with nothing pressed for
			// 15 seconds on end) teaches nothing and answers every quiet moment with "stand".
			size_t idleRun = 0, longestIdle = 0;
			for (size_t i = 1; i < frameCount; ++i)
			{
				const bool idle = frames[i].self.action == frames[i - 1].self.action && (frames[i].selfInput & 0xFF) == 5 &&
					frames[i].round == frames[i - 1].round;
				idleRun = idle ? idleRun + 1 : 0;
				longestIdle = (std::max)(longestIdle, idleRun);
			}
			if (longestIdle > kAwayFrames)
			{
				++model.replaysAway;
				return;
			}
			++replays;
			if (h.oppChar < 40)
				model.replaysPerOpponent[h.oppChar]++;
			ComboTrack combo;
			OdTrack odSelf, odOpp;
			const size_t firstCase = model.cases.size();
			model.segStart.push_back((uint32_t)firstCase);
			model.segDate.push_back(dateOf(h.filename));
			model.segOpp.push_back((uint8_t)(h.oppChar < 40 ? h.oppChar : 40));
			model.segForeign.push_back(h.filename[31] == BotData::kForeignMark ? 1 : 0);
			model.segFile.push_back(std::string(h.filename, strnlen(h.filename, 31)));
			{
				const auto env = envelopeOf.find(model.segFile.back());
				if (env != envelopeOf.end())
					for (const auto& e : env->second)
						for (size_t i = 0; i < frameCount; ++i)
							if (frames[i].round == std::get<0>(e) && frames[i].frame == std::get<1>(e) + 1)
							{
								model.envelopes[(uint32_t)(firstCase + i)] = std::get<2>(e);
								break;
							}
			}
			for (size_t i = 0; i < frameCount; ++i)
			{
				const BotData::Frame& fr = frames[i];
				if (fr.self.action == fwalk && fr.self.facingLeft)
				{
					const int d = fr.selfInput & 0x0F;
					walkLeft4 += d == 4 || d == 1 || d == 7;
					walkLeft6 += d == 6 || d == 3 || d == 9;
				}
				const uint32_t index = (uint32_t)model.cases.size();
				const int prevRun = index > 0 ? model.cases[index - 1].run : 0;
				Case& c = model.cases.push();
				FillCase(c, fr.self, fr.opp, h.oppChar, ext ? &ext[i] : nullptr, addId, objs ? &objs[i] : nullptr, combos ? &combos[i] : nullptr);
				if (victims)
					c.victim = VictimBits(victims[i]);
				model.oppHitstun.push_back((uint8_t)(std::min)(255, (std::max)(0, (int)fr.opp.hitstun)));
				model.oppBurst.push_back(fr.opp.overdrive >= 100000 ? 1 : 0);
				if (!(i > 0 && fr.round == frames[i - 1].round && fr.frame == frames[i - 1].frame + 1))
				{
					combo = ComboTrack();
					odSelf = OdTrack();
					odOpp = OdTrack();
				}
				c.odOn = odSelf.Tick(fr.self.action, fr.self.overdrive);
				model.odAge.push_back(c.odOn ? (uint8_t)(std::min)(255, odSelf.age / 4) : 0);
				model.odLeft.push_back(c.odOn ? (uint8_t)(std::min)(255, (std::max)(0, (int)fr.self.overdriveTime) / 2) : 0);
				c.oppOdOn = odOpp.Tick(fr.opp.action, fr.opp.overdrive);
				if (mech)
					model.FillMech(c, mech[i]);
				combo.Tick(c.selfAction, fr.opp.hitstun, fr.opp.flags);
				c.starter = combo.starter;
				c.startStun = combo.stun;
				c.startCounter = combo.counter;
				if (i > 0 && fr.round == frames[i - 1].round && fr.frame == frames[i - 1].frame + 1)
				{
					c.run = (uint16_t)(std::min)(32767, prevRun + 1);
					// Frames into the action, counted from the recording (see ActionClock).
					const Case& before = model.cases[index - 1];
					c.selfTime = c.selfAction == before.selfAction ? (int16_t)(std::min)(30000, before.selfTime + 1) : 0;
					c.oppTime = c.oppAction == before.oppAction ? (int16_t)(std::min)(30000, before.oppTime + 1) : 0;
					c.selfVy = Vy(c.selfY, before.selfY);
					c.oppVy = Vy(c.oppY, before.oppY);
					c.ownObjTime = c.ownHelper != kNoAction && c.ownHelper == before.ownHelper ? (uint8_t)(std::min)(255, before.ownObjTime + 1) : 0;
				}
				if (i + 1 < frameCount && frames[i + 1].round == fr.round && frames[i + 1].frame == fr.frame + 1)
				{
					c.nextInput = CleanInput(frames[i + 1].selfInput);   // mirrored below once known
					c.last = 0;
				}
				const uint32_t pair = ((uint32_t)c.selfAction << 16) | c.oppAction;
				std::vector<uint32_t>& list = model.byPair[pair];
				if (list.empty())
					model.pairsOfSelf[c.selfAction].push_back(pair);
				list.push_back(ListEntry((uint32_t)index, c));
				if (c.oppChar < 40)
					model.casesPerOpponent[c.oppChar]++;
			}
			// The move each frame's recording goes on to, and whether it is the end of a round he
			// won (a recording stops just before the last hit: the opponent nearly dead and
			// behind), both filled from the end of the replay back.
			uint16_t next = kNoAction;
			int roundOf = -1;
			size_t roundEnd = 0;
			bool won = false;
			for (size_t i = model.cases.size(); i-- > firstCase;)
			{
				Case& c = model.cases[i];
				const BotData::Frame& fr = frames[i - firstCase];
				if (fr.round != roundOf)
				{
					roundOf = fr.round;
					roundEnd = i;
					won = fr.opp.hp < 1500 && fr.opp.hp < fr.self.hp;
				}
				c.finisher = won && roundEnd - i < 300;
				if (c.last)
					next = kNoAction;
				else if (model.cases[i + 1].selfAction != c.selfAction)
					next = model.cases[i + 1].selfAction;
				c.next = next;
			}
		};
		int segIndex = -1;
		for (;;)
		{
			// The end of the file must come right after a replay: a file that ends inside one, or
			// goes on with something that is not one, was cut short or damaged (the health status).
			const size_t got = fread(&h, 1, sizeof(h), f);
			if (got != sizeof(h) || h.magic != BotData::kSegmentMagic)
			{
				if (got != 0 || !feof(f))
					model.framesCut = true;
				break;
			}
			++segIndex;
			// An augmented window (BotData::kAugmentMark) is not a replay: never counted, never held out.
			const bool augmented = h.filename[31] == BotData::kAugmentMark;
			if (augmented)
				++model.augmentedSegments;
			if (!augmented)
			{
				++model.replaysTotal;
				model.oldestRecording = model.oldestRecording ? (std::min)(model.oldestRecording, (int)h.version) : (int)h.version;
			}
			if (!augmented)
			{
				// The replay file knows the colour; recordings made before 2026-11-14 all say
				// the first one (they read it from the replay theater, which ignores it).
				const int fromFile = h.filename[31] == BotData::kForeignMark ? -2 : colourOf(h.filename, h.selfSide);
				if (fromFile >= 0 && fromFile < PaletteSlots::kMaxCount)
					++model.colourCount[fromFile];
				else if (fromFile == -1 && h.pad[0] == 1 && h.colour >= 1 && h.colour <= PaletteSlots::kMaxCount)
					++model.colourCount[h.colour - 1];
			}
			// Evaluation (BotEval): every holdoutMod-th replay is left out, to be played back
			// with the bot in the player's seat.
			const int also = (int)g_holdoutAlso;
			bool heldOut = !augmented && holdoutMod > 0 && ((model.replaysTotal - 1) % holdoutMod == holdoutRem ||
				(also & (1 << ((model.replaysTotal - 1) % holdoutMod))) != 0 || h.filename[31] == BotData::kTestOnlyMark);
			// An augmented window ("<first 12 of its replay>@<round>.<frame>_<shift>") made from a
			// held-out replay goes too: it is a copy of the very combo the test plays (the windows
			// come after the replays in the file, so their replays are known by then).
			if (holdoutMod > 0)
			{
				const std::string prefix(h.filename, strnlen(h.filename, 12));
				if (heldOut)
					heldPrefixes.insert(prefix);
				else if (augmented && heldPrefixes.count(prefix))
					heldOut = true;
			}
			// Over the room: only the replays chosen above.
			const bool skipped = !chosen.empty() && !augmented && !heldOut && !chosen[segIndex];
			if (full || heldOut || netOnly || skipped)
			{
				if (fseek(f, h.compressedSize, SEEK_CUR) != 0)
				{
					model.framesCut = true;
					break;
				}
				continue;
			}
			auto d = std::make_shared<DecodedSegment>();
			d->h = h;
			d->packed.resize(h.compressedSize);
			if (fread(d->packed.data(), 1, h.compressedSize, f) != h.compressedSize)
			{
				model.framesCut = true;
				break;
			}
			decoder.Add(d);
			ahead.push_back(d);
			if (ahead.size() >= decoder.Ahead())
			{
				const std::shared_ptr<DecodedSegment> first = ahead.front();
				ahead.pop_front();
				useSegment(*first);
			}
		}
		// (a replay skipped with a seek past the end reads as a clean end: the position says)
		if (!model.framesCut && _ftelli64(f) > _filelengthi64(_fileno(f)))
			model.framesCut = true;
		while (!ahead.empty())
		{
			const std::shared_ptr<DecodedSegment> first = ahead.front();
			ahead.pop_front();
			useSegment(*first);
		}
		LOG(1, "[BotRuntime] recordings read in %llu ms (%llu ms of it waiting for the decoders)\n",
			GetTickCount64() - loopStarted, waitedMs);
		if (stopped && stopped())
		{
			error = "stopped";
			return false;
		}
		{
			// The moves of his own recordings (others' recordings, when a bot has some, are
			// kept to these).
			model.ownMove.assign(model.actionIds.size() + 1, 0);
			for (size_t k = 0; k < model.segStart.size(); ++k)
			{
				if (k < model.segForeign.size() && model.segForeign[k])
					continue;
				const size_t end = k + 1 < model.segStart.size() ? model.segStart[k + 1] : model.cases.size();
				for (size_t i = model.segStart[k]; i < end; ++i)
					if (model.cases[i].selfAction < model.ownMove.size())
						model.ownMove[model.cases[i].selfAction] = 1;
			}
		}
		{
			// Ages against the newest replay of the same matchup; a replay without a known date
			// counts as new.
			auto days = [](int ymd) { return (ymd / 10000) * 365.25f + ((ymd / 100) % 100) * 30.44f + ymd % 100; };
			int newestOf[41] = {}, newest = 0, dated = 0;
			for (size_t k = 0; k < model.segDate.size(); ++k)
				if (const int d = model.segDate[k])
				{
					newestOf[model.segOpp[k]] = (std::max)(newestOf[model.segOpp[k]], d);
					newest = (std::max)(newest, d);
					++dated;
				}
			model.segAge.resize(model.segDate.size());
			for (size_t k = 0; k < model.segDate.size(); ++k)
				model.segAge[k] = model.segDate[k] ? (std::min)(3.0f, (std::max)(0.0f, (days(newestOf[model.segOpp[k]]) - days(model.segDate[k])) / 365.25f)) : 0.0f;
			model.datesKnown = dated;
			LOG(1, "[BotRuntime] replay dates: %d of %zu known, newest %d\n", dated, model.segDate.size(), newest);
			if (!envelopeOf.empty())
				LOG(1, "[BotRuntime] combo envelopes: %zu of his combos measured\n", model.envelopes.size());
		}
		if (colours.size() > coloursRead)
		{
			FILE* d = nullptr;
			if (_wfopen_s(&d, (folder + L"\\colours.tsv").c_str(), L"wb") == 0 && d)
			{
				for (const auto& e : colours)
					fprintf(d, "%s\t%d\n", e.first.c_str(), e.second);
				fclose(d);
			}
		}
		if (dates.size() > datesRead)
		{
			// the ones read this time, for the next load (written whole, then put in place: an
			// export packing dates.tsv meanwhile never takes half a file)
			const std::wstring path = folder + L"\\dates.tsv", partial = path + L"." + std::to_wstring(GetCurrentThreadId());
			FILE* d = nullptr;
			bool ok = _wfopen_s(&d, partial.c_str(), L"wb") == 0 && d;
			if (ok)
			{
				for (const auto& e : dates)
					ok = fprintf(d, "%s\t%d\n", e.first.c_str(), e.second) > 0 && ok;
				ok = fclose(d) == 0 && ok;
			}
			if (!ok || !MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
				DeleteFileW(partial.c_str());
		}
		if (model.cases.empty() && !netOnly)
		{
			error = "this bot has no recorded replays yet";
			return false;
		}
		{
			constexpr size_t kRare = 20000;   // frames; commoner continuations the scan finds anyway
			std::unordered_map<uint32_t, uint32_t> count;
			for (size_t i = 0; i < model.cases.size(); ++i)
				if (model.cases[i].next != kNoAction)
					++count[((uint32_t)model.cases[i].selfAction << 16) | model.cases[i].next];
			for (size_t i = 0; i < model.cases.size(); ++i)
			{
				const Case& c = model.cases[i];
				if (c.next == kNoAction)
					continue;
				const uint32_t key = ((uint32_t)c.selfAction << 16) | c.next;
				if (count[key] <= kRare)
					model.byPlan[key].push_back(ListEntry((uint32_t)i, c));
			}
		}
		{
			// PunishTable: every time his blockstun ends with the opponent still in a move of
			// theirs (not stunned), follow the recording until that move ends: did he hit them
			// first (punished), was he put back in stun (the move goes on hitting: no chance), or
			// neither. Up to 60 frames.
			const size_t n = model.cases.size();
			std::unordered_map<uint16_t, int> seen, hit, again;
			std::vector<std::pair<uint16_t, uint32_t>> hits;
			for (size_t i = 1; i + 1 < n; ++i)
			{
				const Case& c = model.cases[i];
				if (!c.run || model.cases[i - 1].selfStun != 2 || c.selfStun != 0 || c.oppStun != 0)
					continue;
				const uint16_t a = c.oppAction;
				bool punished = false, restun = false;
				for (size_t j = i + 1; j < n && j < i + 60 && model.cases[j].run && model.cases[j].oppAction == a; ++j)
				{
					if (model.cases[j].selfStun) { restun = true; break; }
					if (model.cases[j].oppStun == 1 || model.cases[j].oppHp < c.oppHp) { punished = true; break; }
				}
				// (a hit can also show as the move ending in hitstun: the next frame's action is another)
				++seen[a];
				if (restun) ++again[a];
				else if (punished) { ++hit[a]; hits.emplace_back(a, (uint32_t)i); }
				else
				{
					size_t j = i + 1;
					while (j < n && j < i + 60 && model.cases[j].run && model.cases[j].oppAction == a) ++j;
					if (j < n && model.cases[j].run && model.cases[j].oppStun == 1) { ++hit[a]; hits.emplace_back(a, (uint32_t)i); }
				}
			}
			model.punishable.assign(model.actionIds.size() + 2, 0);
			int kinds = 0;
			for (const auto& e : seen)
				if (e.second >= 3 && again[e.first] * 100 < e.second * 15 && hit[e.first] * 2 >= e.second && e.first < model.punishable.size())
				{
					model.punishable[e.first] = (uint8_t)(std::max)(1, hit[e.first] * 100 / e.second);
					++kinds;
				}
			for (const auto& h : hits)
				if (model.Punishable(h.first))
					model.punishStarts.push_back(h.second);
			LOG(1, "[BotRuntime] punishes: %d moves he punishes, %zu recorded punishes\n", kinds, model.punishStarts.size());
		}
		{
			// BurstTable
			model.burstAction[0] = model.IdOf(BotData::HashAction("CmnActBurstBegin"));
			model.burstAction[1] = model.IdOf(BotData::HashAction("CmnActAirBurstBegin"));
			int used[3] = {};
			std::vector<int> alive[3], hits[3], lowAlive(Model::kHazardFrames, 0), lowHits(Model::kHazardFrames, 0);
			int stateAlive[4][4] = {}, stateHits[4][4] = {};
			for (int b = 0; b < 3; ++b) { alive[b].assign(Model::kHazardFrames, 0); hits[b].assign(Model::kHazardFrames, 0); }
			const size_t n = model.cases.size();
			for (size_t i = 1; i < n; ++i)
			{
				const Case& c = model.cases[i];
				if (!c.run || c.selfStun != 1 || model.cases[i - 1].selfStun == 1 || !c.odFull)
					continue;
				const int band = c.selfHp < 47 ? 0 : c.selfHp < 94 ? 1 : 2;
				++model.burstChances[band];
				// the combo: while he stays in hitstun (gaps of a few frames allowed), up to 10 s
				int gap = 0;
				size_t low = SIZE_MAX;   // the first frame of this combo he is under ~3000 life, in hitstun, Burst ready
				for (size_t j = i; j < n && j < i + 600 && model.cases[j].run; ++j)
				{
					const Case& d = model.cases[j];
					const int k = (int)(j - i);
					const bool burst = d.selfAction == model.burstAction[0] || d.selfAction == model.burstAction[1];
					if (low == SIZE_MAX && d.selfStun == 1 && d.selfHp < 47 && d.odFull)
						low = j;
					if (low != SIZE_MAX && j - low < (size_t)Model::kHazardFrames && (d.selfStun == 1 || burst))
					{
						++lowAlive[j - low];
						lowHits[j - low] += burst;
					}
					if (k < Model::kHazardFrames && (d.selfStun == 1 || burst))
					{
						++alive[band][k];
						hits[band][k] += burst;
					}
					if ((d.selfStun == 1 && d.odFull) || burst)
					{
						const int lb = Model::LifeBand(d.selfHp), db = Model::DamageBand((int)c.selfHp - (int)d.selfHp);
						++stateAlive[lb][db];
						stateHits[lb][db] += burst;
					}
					if (burst)
					{
						++used[band];
						model.burstDelay.push_back((int16_t)(j - i));
						break;
					}
					gap = d.selfStun == 1 ? 0 : gap + 1;
					if (gap > 8)
						break;
				}
			}
			for (int b = 0; b < 3; ++b)
				model.burstRate[b] = model.burstChances[b] ? (float)used[b] / model.burstChances[b] : 0.0f;
			// The hazard, smoothed over 6-frame stretches (a Burst shows a frame or two after the
			// press, and one player has only tens of them per band).
			model.burstLowHazard.assign(Model::kHazardFrames, 0.0f);
			for (int k = 0; k < Model::kHazardFrames; ++k)
			{
				int a = 0, h = 0;
				for (int u = (std::max)(0, k - 2); u <= (std::min)(Model::kHazardFrames - 1, k + 3); ++u) { a += lowAlive[u]; h += lowHits[u]; }
				model.burstLowHazard[k] = a >= 6 ? (float)h / a : 0.0f;
			}
			{
				double stay = 1;
				for (int k = 0; k < 120; ++k)
					stay *= 1.0 - model.burstLowHazard[k];
				LOG(1, "[BotRuntime] Burst once under ~3000 life: %d of %d frames, %.0f%% within 2 s of getting there\n",
					(int)std::accumulate(lowHits.begin(), lowHits.end(), 0), (int)std::accumulate(lowAlive.begin(), lowAlive.end(), 0), 100.0 * (1.0 - stay));
			}
			for (int b = 0; b < 3; ++b)
			{
				model.burstHazard[b].assign(Model::kHazardFrames, 0.0f);
				for (int k = 0; k < Model::kHazardFrames; ++k)
				{
					int a = 0, h = 0;
					for (int u = (std::max)(0, k - 2); u <= (std::min)(Model::kHazardFrames - 1, k + 3); ++u) { a += alive[b][u]; h += hits[b][u]; }
					model.burstHazard[b][k] = a >= 6 ? (float)h / a : 0.0f;
				}
			}
			// per cell; a cell with under 60 frames takes its life band's whole row
			for (int lb = 0; lb < 4; ++lb)
			{
				int rowA = 0, rowH = 0;
				for (int db = 0; db < 4; ++db) { rowA += stateAlive[lb][db]; rowH += stateHits[lb][db]; }
				for (int db = 0; db < 4; ++db)
					model.burstState[lb][db] = stateAlive[lb][db] >= 60 ? (float)stateHits[lb][db] / stateAlive[lb][db] :
						rowA > 0 ? (float)rowH / rowA : 0.0f;
				LOG(1, "[BotRuntime] Burst per frame, life band %d: %.4f %.4f %.4f %.4f (frames %d %d %d %d)\n", lb,
					model.burstState[lb][0], model.burstState[lb][1], model.burstState[lb][2], model.burstState[lb][3],
					stateAlive[lb][0], stateAlive[lb][1], stateAlive[lb][2], stateAlive[lb][3]);
			}
			LOG(1, "[BotRuntime] bursts: low life %d/%d, mid %d/%d, high %d/%d\n", used[0], model.burstChances[0],
				used[1], model.burstChances[1], used[2], model.burstChances[2]);
			// CounterAssaultTable (caTopUp)
			model.caAction = model.IdOf(BotData::HashAction("NmlAtkDeadAngle"));
			int caUsed = 0;
			for (size_t i = 21; i < n; ++i)
			{
				const Case& c = model.cases[i];
				if (!c.run || c.selfStun != 2 || model.cases[i - 1].selfStun == 2 || c.heat < 50)
					continue;
				bool fresh = true;
				for (size_t k = 1; k <= 20 && fresh; ++k)
					fresh = model.cases[i - k].selfStun != 2 || !model.cases[i - k + 1].run;
				if (!fresh)
					continue;
				++model.caChances;
				int gap = 0;
				for (size_t j = i; j < n && j < i + 300 && model.cases[j].run; ++j)
				{
					const Case& d = model.cases[j];
					if (d.selfAction == model.caAction)
					{
						++caUsed;
						model.caDelay.push_back((int16_t)(j - i));
						break;
					}
					gap = d.selfStun == 2 ? 0 : gap + 1;
					if (gap > 20)
						break;
				}
			}
			model.caRate = model.caChances ? (float)caUsed / model.caChances : 0.0f;
			LOG(1, "[BotRuntime] Counter Assaults: %d of %d block sequences with 50 heat\n", caUsed, model.caChances);
		}

		// Walking forward while facing left is a 4 in screen directions and a 6 in
		// facing-relative ones; the recordings themselves say which this game uses.
		{
			auto net = std::make_shared<BotNet::Model>();
			std::string netError;
			// A test (held-out replays) plays with the network that never saw them, when there is one.
			const bool testNet = holdoutMod > 0 && !BotEval::RealBot() && GetFileAttributesW((folder + L"\\model_test.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
			if (BotNet::Load(folder, *net, netError, testNet ? L"model_test.bin" : L"model.bin"))
			{
				model.net = net;
				LOG(1, "[BotRuntime] network: %d actions, hidden %d, %s\n", net->actions, net->hidden,
					net->hasPlan ? "plan first (the bot plays as a hybrid)" : "no plan (used only when asked)");
			}
			else
			{
				// Without it the bot plays from its recordings alone (no plan, no network moves).
				(GetFileAttributesW((folder + (testNet ? L"\\model_test.bin" : L"\\model.bin")).c_str()) == INVALID_FILE_ATTRIBUTES ?
					model.filesMissing : model.filesDamaged) |= File_Network;
				LOG(1, "[BotRuntime] network not read: %s\n", netError.c_str());
			}
			auto scorer = std::make_shared<PickScorer>();
			const wchar_t* scorerFile = testNet ? L"\\pickscore_test.bin" : L"\\pickscore.bin";
			if (scorer->Load(folder + scorerFile))
			{
				model.pickScorer = scorer;
				LOG(1, "[BotRuntime] pick scorer: hidden %d\n", scorer->hidden);
			}
			{
				FILE* tf = nullptr;
				if (_wfopen_s(&tf, (folder + L"\\tunables.txt").c_str(), L"rb") == 0 && tf)
				{
					char line[256];
					while (fgets(line, sizeof(line), tf))
					{
						char nm[128] = {};
						float v = 0;
						if (line[0] != '#' && sscanf_s(line, "%127s %f", nm, (unsigned)sizeof(nm), &v) == 2)
						{
							float* at = BotRuntime::TunableAt(nm);
							if (at)
								model.ownTunables.emplace_back(at, v);
							LOG(1, "[BotRuntime] bot's own setting %s = %g%s\n", nm, v, at ? "" : " (no such setting)");
						}
					}
					fclose(tf);
				}
			}
			// In a test (holdout), the route models trained without the test's replays (routescore_test*.bin, the
			// half-A models), as model_test.bin for the network: the installed ones learned from those replays too.
			const bool testRoutes = holdoutMod > 0 && !BotEval::RealBot() && GetFileAttributesW((folder + L"\\routescore_test.bin").c_str()) != INVALID_FILE_ATTRIBUTES;
			for (int k = 0; k < 8; ++k)
			{
				auto router = std::make_shared<PickScorer>();
				const std::wstring stem = testRoutes ? L"\\routescore_test" : L"\\routescore";
				const std::wstring name = k == 0 ? stem + L".bin" : stem + L"_" + std::to_wstring(k) + L".bin";
				if (router->Load(folder + name))
					model.routeScorers.push_back(router);
				else if (k < kRouteModelsMade && GetFileAttributesW((folder + name).c_str()) != INVALID_FILE_ATTRIBUTES)
					model.filesDamaged |= File_Routes;
			}
			// A build makes route models for a bot of kMinRouteReplays replays or more (BotPipeline::LearnsRoutes):
			// one with fewer than kRouteModelsMade of them plays its combos with fewer or none.
			model.routeModels = (int)model.routeScorers.size();
			model.replaysListed = (int)GetPrivateProfileIntW(L"Bot", L"Replays", 0, (folder + L"\\bot.ini").c_str());
			if (model.routeModels < kRouteModelsMade && model.replaysListed >= BotPipeline::kMinRouteReplays && !(model.filesDamaged & File_Routes))
				model.filesMissing |= File_Routes;
			// What a finished bot has newer than its recordings (BotPipeline::FirstMissing): its network, its route
			// models and its step edges. Older = made before replays were added or taken out.
			auto written = [&folder](const wchar_t* file) {
				WIN32_FILE_ATTRIBUTE_DATA a = {};
				if (!GetFileAttributesExW((folder + L"\\" + file).c_str(), GetFileExInfoStandard, &a))
					return 0ull;
				return ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
			};
			const unsigned long long framesWritten = written(L"frames.bin");
			const struct { const wchar_t* file; int bit; } kAfterFrames[] = {
				{ L"model.bin", File_Network }, { L"routescore.bin", File_Routes }, { L"stepedges.tsv", File_StepEdges } };
			for (const auto& k : kAfterFrames)
			{
				const unsigned long long t = written(k.file);
				if (t && t < framesWritten)
					model.filesStale |= k.bit;
			}
			if (!model.routeScorers.empty())
			{
				model.routeScorer = model.routeScorers[0];
				LOG(1, "[BotRuntime] route scorer: %zu model(s), hidden %d%s\n", model.routeScorers.size(), model.routeScorer->hidden,
					testRoutes ? " (the test's: trained without its replays)" : "");
			}
		}
		// Its character's rule, which of the recorded actions are its puppet's, and which are
		// the game's common ones.
		model.rule = BotData::RuleFor(character);
		model.commonAction.assign(model.actionIds.size() + 1, 0);
		model.downAction.assign(model.actionIds.size() + 1, 0);
		model.reactClass.resize(model.actionIds.size() + 1);
		model.reactClass2.resize(model.actionIds.size() + 1);
		model.specialAction.assign(model.actionIds.size() + 1, 0);
		model.dashAction.assign(model.actionIds.size() + 1, 0);
		model.throwAction.assign(model.actionIds.size() + 1, 0);
		model.guardAction.assign(model.actionIds.size() + 1, 0);
		model.chainNormal.assign(model.actionIds.size() + 1, 0);
		model.juggleAction.assign(model.actionIds.size() + 1, 0);
		model.lockAction.assign(model.actionIds.size() + 1, 0);
		model.actionName.assign(model.actionIds.size() + 1, std::string());
		for (size_t k = 0; k < model.reactClass.size(); ++k)
			model.reactClass[k] = model.reactClass2[k] = (uint16_t)k;
		std::map<std::string, uint16_t> reactByName, reactByName2;
		if (model.rule)
		{
			model.puppet = model.rule->comboPlace;
			model.puppetAction.assign(model.actionIds.size() + 1, 0);
		}
		int marked = 0;
		{
			FILE* af = nullptr;
			int named = 0;   // its moves found in the file (the health status: none = it cannot tell its moves apart)
			if (_wfopen_s(&af, (folder + L"\\actions.txt").c_str(), L"rb") != 0 || !af)
				model.filesMissing |= File_Moves;
			if (af)
			{
				char line[256];
				while (fgets(line, sizeof(line), af))
				{
					char* tab = strchr(line, '\t');
					if (!tab)
						continue;
					*tab = '\0';
					char* name = tab + 1;
					name[strcspn(name, "\r\n")] = '\0';
					const auto it = model.actionIds.find((uint32_t)strtoul(line, nullptr, 16));
					if (it == model.actionIds.end() || it->second >= model.commonAction.size())
						continue;
					++named;
					if (strncmp(name, "CmnAct", 6) == 0 || strcmp(name, "_NEUTRAL") == 0)
						model.commonAction[it->second] = 1;
					if (it->second < model.dashAction.size() && strncmp(name, "CmnAct", 6) == 0 && strstr(name, "FDash"))
						model.dashAction[it->second] = 1;
					if (it->second < model.specialAction.size() && strncmp(name, "NmlAtk", 6) != 0 && strncmp(name, "CmnAct", 6) != 0 && strcmp(name, "_NEUTRAL") != 0)
						model.specialAction[it->second] = 1;
					if (strncmp(name, "CmnActHit", 9) == 0 && it->second < model.reactClass.size())
					{
						std::string base(name);
						const size_t lv = base.rfind("Lv");
						if (lv != std::string::npos && lv + 2 < base.size() && isdigit((unsigned char)base[lv + 2]))
							base.erase(lv);
						const auto ins = reactByName.emplace(base, (uint16_t)it->second);
						model.reactClass[it->second] = ins.first->second;
						if (base == "CmnActHitStandLow")
							base = "CmnActHitStand";
						const auto ins2 = reactByName2.emplace(base, (uint16_t)it->second);
						model.reactClass2[it->second] = ins2.first->second;
					}
					if (it->second < model.lockAction.size() && strncmp(name, "CmnAct", 6) == 0 && !strstr(name, "Ukemi") && !strstr(name, "Guard") &&
						(strncmp(name, "CmnActHit", 9) == 0 || strstr(name, "Down") || strstr(name, "Blowoff") || strstr(name, "Bound") || strstr(name, "Aomuke") ||
						 strstr(name, "Utsubuse") || strstr(name, "Slide") || strstr(name, "Crash") || strstr(name, "Fumi") || strstr(name, "Stagger") || strstr(name, "Kirimomi")))
						model.lockAction[it->second] = 1;
					if (it->second < model.juggleAction.size() && strncmp(name, "CmnAct", 6) == 0 && !strstr(name, "Ukemi") && !strstr(name, "Guard") &&
						(strstr(name, "Down") || strstr(name, "Blowoff") || strstr(name, "Bound") || strstr(name, "Aomuke") || strstr(name, "Utsubuse") ||
						 strstr(name, "Slide") || strstr(name, "Crash") || strstr(name, "HitAir") || strstr(name, "Fumi")))
						model.juggleAction[it->second] = 1;
					if (it->second < model.actionName.size())
						model.actionName[it->second] = name;
					if (strncmp(name, "NmlAtk", 6) == 0 && !strstr(name, "AIR") && !strstr(name, "Throw") && it->second < model.chainNormal.size())
						model.chainNormal[it->second] = (strcmp(name, "NmlAtk5A") == 0 || strcmp(name, "NmlAtk2A") == 0) ? 2 : 1;
					if (strncmp(name, "CmnAct", 6) == 0 && strstr(name, "Guard") && !strstr(name, "GuardBreak") && !strstr(name, "GuardCrush") && it->second < model.guardAction.size())
						model.guardAction[it->second] = 1;
					if (strstr(name, "Throw") && it->second < model.throwAction.size())
						model.throwAction[it->second] = 1;
					if (strncmp(name, "CmnAct", 6) == 0 && strstr(name, "Down") && !strstr(name, "Ukemi") && !strstr(name, "Jump"))
						model.downAction[it->second] = 1;
					if (model.rule && BotData::IsPuppetName(model.rule, name))
					{
						model.puppetAction[it->second] = 1;
						++marked;
					}
				}
				fclose(af);
				if (named == 0 && !model.actionIds.empty())
					model.filesDamaged |= File_Moves;
			}
		}
		if (model.rule)
		{
			if (model.rule->comboGauge >= 0)
				for (int k = 0; k < model.mechCount; ++k)
					if (model.mechColumn[k] == model.rule->comboGauge)
						model.gaugeSlot = k;
			LOG(1, "[BotRuntime] character rule: gauge %d %s\n", model.rule->comboGauge,
				model.rule->comboGauge < 0 ? "none" : model.gaugeSlot >= 0 ? "counts in combos" : "never changes in the recordings");
			LOG(1, "[BotRuntime] character rule: %d puppet actions, place in combos %s (%s)\n", marked,
				model.puppet ? "counts" : "does not count", model.rule->tested);
			if (model.puppet && g_puppetStarter > 0)
			{
				// Each combo's starter again, now that the puppet's actions are known: the case
				// that begins it (the opponent just went into hitstun) names it.
				model.puppetStarter = true;
				uint16_t current = kNoAction;
				int renamed = 0;
				for (size_t i = 0; i < model.cases.size(); ++i)
				{
					Case& c = model.cases[i];
					if (c.starter == kNoAction)
					{
						current = kNoAction;
						continue;
					}
					const bool begins = c.run == 0 || model.cases[i - 1].starter == kNoAction;
					if (begins || current == kNoAction)
					{
						current = model.StarterAction(c.selfAction, c.ownHelper);
						renamed += current != c.starter;
					}
					c.starter = current;
				}
				LOG(1, "[BotRuntime] character rule: %d combos start with the puppet's move\n", renamed);
			}
		}
		for (size_t i = 0; i < model.cases.size(); ++i)
		{
			const Case& c = model.cases[i];
			if (c.starter != kNoAction && (c.run == 0 || model.cases[i - 1].starter == kNoAction))
				model.comboStarts[c.starter].push_back((uint32_t)i);
		}
		{
			// How long each mechanics column keeps its on/off state in his combos: Izanami's ribcage (a mode) ~1200 frames,
			// her passing flags 70-650 - mechFlip weighs only the modes
			size_t comboFrames = 0, changes[kCaseMech] = {};
			for (size_t i = 1; i < model.cases.size(); ++i)
			{
				const Case& c = model.cases[i];
				if (c.starter == kNoAction || !c.run)
					continue;
				++comboFrames;
				for (int k = 0; k < model.mechCount; ++k)
					changes[k] += (c.mech[k] == 0) != (model.cases[i - 1].mech[k] == 0);
			}
			for (int k = 0; k < model.mechCount; ++k)
				model.mechHold[k] = changes[k] ? (float)comboFrames / changes[k] : (float)comboFrames;
			// moves bound to a column's rarer state: 10+ starts, 95%+ of them in that state
			size_t onFrames[kCaseMech] = {};
			for (size_t i = 1; i < model.cases.size(); ++i)
				if (model.cases[i].starter != kNoAction && model.cases[i].run)
					for (int k = 0; k < model.mechCount; ++k)
						onFrames[k] += model.cases[i].mech[k] != 0;
			size_t ids = 0;
			for (size_t i = 0; i < model.cases.size(); ++i)
				ids = (std::max)(ids, (size_t)model.cases[i].selfAction + 1);
			std::vector<uint32_t> starts(ids * kCaseMech * 2, 0);
			for (size_t i = 1; i < model.cases.size(); ++i)
			{
				const Case& c = model.cases[i];
				if (!c.run || c.selfAction == model.cases[i - 1].selfAction || c.selfAction >= ids)
					continue;
				// the state the move was pressed in: the frame before it starts (Barrier_Off turns the ribcage off on its first frame)
				for (int k = 0; k < model.mechCount; ++k)
					++starts[((size_t)c.selfAction * kCaseMech + k) * 2 + (model.cases[i - 1].mech[k] != 0)];
			}
			model.modeCol.assign(ids, -1);
			int bound = 0;
			for (size_t a2 = 0; a2 < ids; ++a2)
				for (int k = 0; k < model.mechCount && model.modeCol[a2] < 0; ++k)
				{
					// a mode, not a passing flag: Barrier_Off was first bound to one of Izanami's flags (on/off every 70-650 combo
					// frames, matching live) instead of her ribcage, and the ribcage was never checked (2026-12-11)
					if (model.mechColumn[k] >= BotData::kMechPerSide || model.mechLow[k] != 0 || !comboFrames || model.mechHold[k] < g_mechStableMin)
						continue;
					const bool rareOn = onFrames[k] * 2 < comboFrames;   // the rarer state: on (else off)
					model.modeRareOn[k] = rareOn;
					const uint32_t in = starts[(a2 * kCaseMech + k) * 2 + (rareOn ? 1 : 0)], out = starts[(a2 * kCaseMech + k) * 2 + (rareOn ? 0 : 1)];
					if (in >= 10 && in * 20 >= (in + out) * 19)
					{
						model.modeCol[a2] = (int8_t)k;
						++bound;
					}
				}
			LOG(1, "[BotRuntime] mechanics modes: %d own moves bound to a column's rarer state\n", bound);
			for (int k = 0; k < model.mechCount; ++k)
				LOG(1, "[BotRuntime] mechanics column %d: held %.0f combo frames, on %.1f%% of them\n", model.mechColumn[k], model.mechHold[k],
					comboFrames ? 100.0 * onFrames[k] / comboFrames : 0.0);
			for (size_t a3 = 0, shown = 0; a3 < model.modeCol.size() && shown < 12; ++a3)
				if (model.modeCol[a3] >= 0 && ++shown)
					LOG(1, "[BotRuntime] mechanics mode: %s needs column %d (held %.0f combo frames)\n", model.NameOf((uint16_t)a3),
						model.mechColumn[model.modeCol[a3]], model.mechHold[model.modeCol[a3]]);
		}
		{
			size_t answers = 0;
			for (size_t i = 1; i < model.cases.size(); ++i)
			{
				const Case& c = model.cases[i];
				if (!c.run || c.selfStun != 0 || !Threatened(c) || Threatened(model.cases[i - 1]))
					continue;
				bool hit = false;
				for (size_t j = i + 1; j < model.cases.size() && j < i + 40 && model.cases[j].run; ++j)
					if (model.cases[j].selfStun == 1) { hit = true; break; }
				model.threatStarts[c.helper].emplace_back((uint32_t)i, hit);
				++answers;
			}
			LOG(1, "[BotRuntime] projectile answers: %zu, against %zu kinds of projectile\n", answers, model.threatStarts.size());
		}
		{
			// the damage left in each recorded combo, filled from each recording's end back: a combo goes
			// on while the opponent is in hitstun or was in it within the last 20 frames, he is not hit,
			// and the recording runs unbroken
			const size_t n = model.cases.size();
			model.comboLeft.assign(n, 0);
			int endHp = -1, gap = 0;
			for (size_t i = n; i-- > 0;)
			{
				const Case& c = model.cases[i];
				const bool breaks = c.last || i + 1 >= n || !model.cases[i + 1].run || c.selfStun == 1;
				if (breaks)
				{
					endHp = -1;
					gap = 0;
				}
				if (c.oppStun == 1)
				{
					if (endHp < 0)
						endHp = c.oppHp;
					gap = 0;
				}
				else if (endHp >= 0 && ++gap > 20)
					endHp = -1;
				if (endHp >= 0)
				{
					endHp = (std::min)(endHp, (int)c.oppHp);
					model.comboLeft[i] = (uint8_t)(std::min)(255, (int)c.oppHp - endHp);
				}
			}
			// The same, ended by the first frame the opponent could act: out of hitstun and in the air
			// (he can tech), blocking, or on his feet. A knockdown on the ground still goes on (20 frames).
			model.comboLeftTrue.assign(n, 0);
			endHp = -1; gap = 0;
			for (size_t i = n; i-- > 0;)
			{
				const Case& c = model.cases[i];
				const bool breaks = c.last || i + 1 >= n || !model.cases[i + 1].run || c.selfStun == 1;
				if (breaks)
				{
					endHp = -1;
					gap = 0;
				}
				if (c.oppStun == 1)
				{
					if (endHp < 0)
						endHp = c.oppHp;
					gap = 0;
				}
				else if (c.oppStun == 2 || c.oppY > 0 || !model.IsDown(c.oppAction))
					endHp = -1;   // he could act here: whatever came after was not a combo from before
				else if (endHp >= 0 && ++gap > 20)
					endHp = -1;
				if (endHp >= 0)
				{
					endHp = (std::min)(endHp, (int)c.oppHp);
					model.comboLeftTrue[i] = (uint8_t)(std::min)(255, (int)c.oppHp - endHp);
				}
			}
			// Stricter: only while he is in hitstun. A knockdown whose hitstun ran out can be teched on
			// landing too (the 11-24 notes: the live opponent teched where the recorded one stayed down
			// and was hit on the ground); one that cannot be teched keeps its hitstun.
			model.comboLeftHit.assign(n, 0);
			endHp = -1;
			for (size_t i = n; i-- > 0;)
			{
				const Case& c = model.cases[i];
				if (c.last || i + 1 >= n || !model.cases[i + 1].run || c.selfStun == 1)
					endHp = -1;
				if (c.oppStun == 1)
				{
					if (endHp < 0)
						endHp = c.oppHp;
				}
				else
					endHp = -1;
				if (endHp >= 0)
				{
					endHp = (std::min)(endHp, (int)c.oppHp);
					model.comboLeftHit[i] = (uint8_t)(std::min)(255, (int)c.oppHp - endHp);
				}
			}
			model.comboLeftLock.assign(n, 0);
			endHp = -1;
			for (size_t i = n; i-- > 0;)
			{
				const Case& c = model.cases[i];
				if (c.last || i + 1 >= n || !model.cases[i + 1].run || c.selfStun == 1)
					endHp = -1;
				if (c.oppStun == 1 && c.oppAction < model.lockAction.size() && model.lockAction[c.oppAction])
				{
					if (endHp < 0)
						endHp = c.oppHp;
				}
				else
					endHp = -1;
				if (endHp >= 0)
				{
					endHp = (std::min)(endHp, (int)c.oppHp);
					model.comboLeftLock[i] = (uint8_t)(std::min)(255, (int)c.oppHp - endHp);
				}
			}
			model.burstCut.assign(n, 0);
			for (size_t i = 1; i < n; ++i)
			{
				const Case& c = model.cases[i];
				const Case& b = model.cases[i - 1];
				if (!c.run || (c.oppAction != model.burstAction[0] && c.oppAction != model.burstAction[1]) || b.oppAction == c.oppAction ||
					b.oppStun != 1 || b.starter == kNoAction)
					continue;
				bool hitHim = false;
				for (size_t j = i; j < n && j < i + 40 && (j == i || model.cases[j].run >= 1) && !hitHim; ++j)
					hitHim = model.cases[j].selfStun == 1;
				if (!hitHim)
					continue;
				for (size_t k = i; k-- > 0;)
				{
					if (model.cases[k].starter == kNoAction)
						break;
					model.burstCut[k] = 1;
					if (!model.cases[k].run)
						break;
				}
			}
			model.wallUse.assign(n, 0);
			{
				int lastWall = -1;   // the nearest later case of the same stretch with the opponent at the wall in hitstun
				for (size_t i = n; i-- > 0;)
				{
					const Case& c = model.cases[i];
					if (c.last || i + 1 >= n || !model.cases[i + 1].run)
						lastWall = -1;
					// (wallUseW on these: five bots 20.7 -> 21.3%, 11-29; narrowing to puppet or helper wall contacts lost mark 31's route)
					if (c.oppStun == 1 && kWall - (c.selfX + c.dx) <= 300)
						lastWall = (int)i;
					if (lastWall >= 0 && c.starter != kNoAction && lastWall - (int)i <= 90)
						model.wallUse[i] = 1;
				}
			}
			model.dropTry.assign(n, 0);
			{
				bool tryAhead = false;   // a later case of this hitstun stretch starts a new attack
				for (size_t i = n; i-- > 0;)
				{
					const Case& c = model.cases[i];
					if (c.last || i + 1 >= n || !model.cases[i + 1].run)
						tryAhead = false;
					if (c.oppStun != 1)
					{
						tryAhead = false;
						continue;
					}
					if (tryAhead && model.comboLeftHit[i] == 0 && !(model.IsDown(c.oppAction) && c.oppY <= 0))   // B/FDown* in the air are juggles
						model.dropTry[i] = 1;
					if (i > 0 && c.run && c.selfAction != model.cases[i - 1].selfAction && !model.IsCommon(c.selfAction))
						tryAhead = true;
				}
			}
			model.superEnders.clear();
			for (size_t i = 0; i + 1 < n; ++i)
			{
				if (model.cases[i].starter == kNoAction || model.cases[i].heat < 50)
					continue;
				for (size_t k = 1; k <= 10 && i + k < n && model.cases[i + k].run >= k; ++k)
					if ((int)model.cases[i].heat - (int)model.cases[i + k].heat >= 45)
					{
						model.superEnders.push_back((uint32_t)i);
						break;
					}
			}
			model.sinceHit.assign(n, 255);
			for (size_t i = 1; i < n; ++i)
			{
				if (!model.cases[i].run)
					continue;
				const bool hit = model.cases[i].oppHp < model.cases[i - 1].oppHp ||
					(i < model.oppHitstun.size() && model.oppHitstun[i] > model.oppHitstun[i - 1] + 1);
				model.sinceHit[i] = hit ? 0 : (uint8_t)(std::min)(254, model.sinceHit[i - 1] + 1);
			}
			model.selfLand.assign(n, 120);
			model.oppLand.assign(n, 120);
			for (size_t i = n; i-- > 0;)
			{
				const Case& c = model.cases[i];
				const bool cont = !c.last && i + 1 < n && model.cases[i + 1].run;
				model.selfLand[i] = c.selfY <= 0 ? 0 : (uint8_t)(cont ? (std::min)(120, model.selfLand[i + 1] + 1) : 120);
				model.oppLand[i] = c.oppY <= 0 ? 0 : (uint8_t)(cont ? (std::min)(120, model.oppLand[i + 1] + 1) : 120);
			}
			model.routeMinMargin.assign(n, 255);
			model.routeNextMargin.assign(n, 255);
			model.routeHits.assign(n, 0);
			if (model.oppHitstun.size() == n)
			{
				int mn = 255, nx = 255, hits = 0;
				for (size_t i = n; i-- > 0;)
				{
					const Case& c = model.cases[i];
					const bool cont = !c.last && i + 1 < n && model.cases[i + 1].run && c.oppStun == 1 && c.selfStun != 1;
					if (!cont)
						mn = 255, nx = 255, hits = 0;
					else if (model.oppHitstun[i + 1] > model.oppHitstun[i])
					{
						nx = model.oppHitstun[i];
						mn = (std::min)(mn, nx);
						hits = (std::min)(hits + 1, 255);
					}
					model.routeMinMargin[i] = (uint8_t)mn;
					model.routeNextMargin[i] = (uint8_t)nx;
					model.routeHits[i] = (uint8_t)hits;
				}
			}
			// the reach of each move-to-move step of his true combos
			std::unordered_map<uint32_t, std::vector<int16_t>> seen;
			// at the frame he pressed into the next move only (the last one before it starts): over a
			// whole move the spacing moves with it and the range said nothing
			for (size_t i = 0; i + 1 < n; ++i)
			{
				const Case& c = model.cases[i];
				const Case& d = model.cases[i + 1];
				if (c.oppStun == 1 && c.next != kNoAction && c.next != c.selfAction && model.comboLeftHit[i] > 0 && d.run >= 1 &&
					d.selfAction == c.next)
					seen[((uint32_t)c.selfAction << 16) | c.next].push_back(c.dx);
			}
			model.reach.clear();
			for (auto& e : seen)
			{
				std::vector<int16_t>& v = e.second;
				if (v.size() < 8)
					continue;
				std::sort(v.begin(), v.end());
				model.reach[e.first] = { v[v.size() * 5 / 100], v[v.size() * 95 / 100] };
			}
			LOG(1, "[BotRuntime] reach: %zu move-to-move steps of his combos seen 8+ times\n", model.reach.size());
			{
				std::unordered_map<uint32_t, std::vector<std::pair<int16_t, uint8_t>>> pw;
				uint16_t lastAtk = kNoAction;
				for (size_t i = 1; i < n && model.oppHitstun.size() == n; ++i)
				{
					const Case& c = model.cases[i - 1];
					const Case& d = model.cases[i];
					if (d.run == 0)
					{
						lastAtk = model.IsCommon(d.selfAction) ? kNoAction : d.selfAction;
						continue;
					}
					if (d.selfAction == c.selfAction || model.IsCommon(d.selfAction))
						continue;
					if (c.oppStun == 1 && lastAtk != kNoAction && lastAtk != d.selfAction)
					{
						bool hit = false;
						for (size_t k = i + 1; k < n && k <= i + 30 && model.cases[k].run >= 1 && !hit; ++k)
							hit = model.oppHitstun[k] > model.oppHitstun[k - 1] + 1 || model.cases[k].oppHp < model.cases[k - 1].oppHp;
						if (hit)
							pw[((uint32_t)lastAtk << 16) | d.selfAction].push_back({ (int16_t)abs((int)c.dx), model.oppHitstun[i - 1] });
					}
					lastAtk = d.selfAction;
				}
				model.pressWin.clear();
				for (auto& e : pw)
				{
					auto& v = e.second;
					if (v.size() < 8)
						continue;
					std::vector<int16_t> dx; std::vector<uint8_t> hs;
					for (auto& x : v) { dx.push_back(x.first); hs.push_back(x.second); }
					std::sort(dx.begin(), dx.end()); std::sort(hs.begin(), hs.end());
					model.pressWin[e.first] = { dx[dx.size() * 5 / 100], dx[dx.size() * 95 / 100], hs[hs.size() * 5 / 100], hs[hs.size() * 95 / 100] };
				}
				LOG(1, "[BotRuntime] pressWin: %zu steps of his with 8+ connecting presses\n", model.pressWin.size());
			}
			std::unordered_map<uint16_t, std::vector<int16_t>> hitDx;
			for (size_t i = 0; i + 1 < n; ++i)
				if (model.cases[i + 1].run >= 1 && model.oppHitstun[i + 1] > model.oppHitstun[i] + 1 && !model.IsCommon(model.cases[i + 1].selfAction))
					hitDx[model.cases[i + 1].selfAction].push_back((int16_t)abs((int)model.cases[i].dx));
			model.hitReach.clear();
			for (auto& e : hitDx)
				if (e.second.size() >= 8)
				{
					std::sort(e.second.begin(), e.second.end());
					model.hitReach[e.first] = e.second[e.second.size() * 95 / 100];
				}
			LOG(1, "[BotRuntime] hitReach: %zu moves of his with 8+ recorded hits\n", model.hitReach.size());
			model.stepEdge[0].clear(); model.stepEdge[1].clear();
			FILE* se = nullptr;
			if (_wfopen_s(&se, (folder + L"\\stepedges.tsv").c_str(), L"rb") != 0 || !se)
				model.filesMissing |= File_StepEdges;
			if (se)
			{
				char line[256];
				bool current = false;   // measured with the wall edge (wallFar, 2026-12-09): BotPipeline::EdgesCurrent
				while (fgets(line, sizeof(line), se))
				{
					if (line[0] == '#' && strstr(line, "wallFar"))
						current = true;
					unsigned ha = 0, hb = 0;
					int air = 0, lo = 0, hi = 0, late = -1, measured = 0, rmin = 0, rmax = 0, h[4] = { -1, -1, -1, -1 }, wallFar = -1;
					if (line[0] != '#' && sscanf_s(line, "%x %x %d %d %d %d %d %d %d %d %d %d %d %d", &ha, &hb, &air, &lo, &hi, &late, &measured, &rmin, &rmax, &h[0], &h[1], &h[2], &h[3], &wallFar) >= 6)
					{
						const uint16_t a = model.IdOf(ha), b = model.IdOf(hb);
						if (a >= kNoAction - 1 || b >= kNoAction - 1)
							continue;
						Model::StepEdge e{ (int16_t)(std::min)(32767, lo * 10), (int16_t)(std::min)(32767, hi >= 32767 ? 32767 : hi * 10), (int16_t)late };
						int16_t* hv = &e.selfUp;
						for (int k = 0; k < 4; ++k)
							hv[k] = h[k] < 0 ? -1 : (int16_t)(h[k] >= 32767 ? 32767 : (std::min)(32766, h[k] * 10));
						e.wallFar = wallFar < 0 ? -1 : (int16_t)(wallFar >= 32767 ? 32767 : (std::min)(32766, wallFar * 10));
						model.stepEdge[air ? 1 : 0][((uint32_t)a << 16) | b] = e;
					}
				}
				fclose(se);
				if (!current)
					model.filesOld |= File_StepEdges;
				LOG(1, "[BotRuntime] stepEdges: %zu ground / %zu air steps of his combos measured\n", model.stepEdge[0].size(), model.stepEdge[1].size());
			}
		}
		model.rawDirections = walkLeft4 >= walkLeft6;
		LOG(1, "[BotRuntime] direction check: forward walk facing left = 4 x%d, 6 x%d -> %s\n", walkLeft4, walkLeft6,
			model.rawDirections ? "screen directions" : "facing-relative");
		if (model.rawDirections)
			for (size_t i = 0; i < model.cases.size(); ++i)
				if (model.cases[i].facingLeft)
					model.cases[i].nextInput = MirrorDirection(model.cases[i].nextInput);
		return true;
	}

	// ---- playing (game thread) ------------------------------------------------------------

	// The modes a bot plays in: training (as the dummy) and versus (as the side no player is on).
	// Test plans ("set evalLookahead N", with "set botlate K"): the exam's bot presses N frames ahead
	// of its recording, to measure how pressing ahead pays back being late. -1 = the exam presses on time.
	float g_evalLookahead = -1;
	// How many frames ahead of its recording each bot presses (the side driver's lead; 0 otherwise).
	int g_lead[kBots] = {};

	// The registered side driver (BotRuntime.h), and whether bot 0's current seat came from it.
	SideDriver* g_sideDriver = nullptr;
	bool g_dummyDriven = false;
	SideDriver* ActiveDriver()
	{
		return g_sideDriver && g_sideDriver->Active() ? g_sideDriver : nullptr;
	}

	int MatchMode()
	{
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState || *g_gameVals.pGameState != GameState_InMatch ||
			g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr())
			return -1;
		const int mode = *g_gameVals.pGameMode;
		if (SideDriver* d = ActiveDriver())
			if (d->AllowsMode(mode))
				return mode;
		return mode == GameMode_Training || mode == GameMode_Versus ? mode : -1;
	}

	// Versus: the sides no player is on, as a mask (1 = P1, 2 = P2; 3 = a CPU against CPU match,
	// which is where two bots meet). Those are the sides the game runs as CPU (Engine_HumanSides 0x0047DCC0, docs/Decompilation/Scenes.md: 0 only
	// P1 is a player, 1 only P2, 2 both, -1 none), or, with both sides set as players, the one
	// that has no controller on it.
	int VersusFreeSides()
	{
		typedef int(__fastcall* HumanSidesFn)(void* engine);
		const uintptr_t base = (uintptr_t)GetBbcfBaseAdress();
		int humans = -1;
		__try
		{
			humans = ((HumanSidesFn)(base + 0x0007DCC0))((void*)(base + ADDR_EngineSingleton));
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			humans = -2;
		}
		int free = humans == 0 ? 2 : humans == 1 ? 1 : humans == -1 ? 3 : 0;
		if (humans == 2 && LocalInput::Manager::Get().IsActive())
		{
			const bool p1 = LocalInput::Manager::Get().PlayerHasDevice(LocalInput::Side_P1);
			const bool p2 = LocalInput::Manager::Get().PlayerHasDevice(LocalInput::Side_P2);
			free = p1 && !p2 ? 2 : p2 && !p1 ? 1 : 0;
		}
		static int logged = -100;
		if (logged != humans * 10 + free)
		{
			logged = humans * 10 + free;
			LOG(1, "[BotRuntime] versus: players on sides = %d (0 P1, 1 P2, 2 both, -1 none), free sides mask %d\n", humans, free);
		}
		return free;
	}

	// Versus: the game plays the side without a player itself, and its CPU never reads the
	// battle input word (Input_BuildBuffer 0x005CA700 returns early when FUN_0057E640 says the
	// character is CPU). That test reads the side's slot "human" field live:
	// engine+0x1648 + side*0x20 + 0x10. While the bot drives the side the field is held at 1, so
	// the character takes the input word the bot writes; the player block's own human flag is
	// left alone, so results, win counts and the HUD still see a versus-CPU match.
	int32_t* SlotHumanFlag(int side)
	{
		return (int32_t*)(GetBbcfBaseAdress() + ADDR_EngineSingleton + 0x1648 + side * 0x20 + 0x10);
	}

	void HoldVersusSideAsPlayer(int side, const CharData* data)
	{
		__try
		{
			int32_t* flag = SlotHumanFlag(side);
			if (*flag == 0)
			{
				*flag = 1;
				// What the CPU was in the middle of: no skill chosen, no scripted key sequence.
				if (data)
				{
					*(int32_t*)((char*)data + 0x1E690) = -1;
					*(int32_t*)((char*)data + 0x1E6A8) = 0;
				}
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}

	// The game's own answer to "is this character played by the CPU" (FUN_0057E640), and the
	// skill its AI has chosen (-1 none): logged now and then while the bot plays in versus.
	void LogVersusControl(int side, const CharData* data)
	{
		static int frames = 0;
		if (++frames % 600 != 1 || !data)
			return;
		typedef int(__fastcall* IsCpuFn)(const CharData*);
		int cpu = -1, skill = -2;
		__try
		{
			cpu = ((IsCpuFn)(GetBbcfBaseAdress() + 0x0017E640))(data);
			skill = *(const int32_t*)((const char*)data + 0x1E690);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
		LOG(1, "[BotRuntime] versus P%d: the game says CPU-played = %d, its AI's chosen skill = %d\n", side + 1, cpu & 0xFF, skill);
	}

	// Character select: a loaded bot picks its own character and colour, in versus and in
	// training. Bot 0's panel is the one the player does not play (the CPU's, the dummy's);
	// bot 1's is the player's own. The bot puts the cursor on its character and sets its
	// colour in the character select object (docs/Decompilation/Menus.md), and confirms each
	// step by answering the game's own "was Confirm just pressed on this controller" question
	// (ControllerWrapper_ActionJustPressed 0x004641B0, detoured) with yes, once: the game then
	// runs its normal confirm code, so nothing depends on timing a key press. Every confirm of
	// that screen ends there (the control type step asks it directly, the others through
	// CssInput_Confirm 0x00609600). Stage and music stay the player's.
	typedef uint32_t(__fastcall* JustPressedFn)(void* wrapper, void* edx, uint32_t action);
	JustPressedFn g_origJustPressed = nullptr;
	int g_cssArmedSide = -1;         // controller side whose next Confirm question the bot answers, -1 none
	void* g_cssArmedWrapper = nullptr;
	uint32_t __fastcall JustPressedHook(void* wrapper, void* edx, uint32_t action)
	{
		if (g_cssArmedSide >= 0 && action == 3 && wrapper == g_cssArmedWrapper)
		{
			g_cssArmedSide = -1;
			return 1;
		}
		return g_origJustPressed(wrapper, edx, action);
	}
	void InstallCssHook()
	{
		static bool tried = false;
		if (tried)
			return;
		tried = true;
		PBYTE target = (PBYTE)(GetBbcfBaseAdress() + ADDR_ControllerWrapper_ActionJustPressed);
		// push ebp / mov ebp, esp / push esi / push edi: the function this was mapped as, or
		// leave it alone.
		if (target[0] != 0x55 || target[1] != 0x8B || target[2] != 0xEC || target[3] != 0x56 || target[4] != 0x57)
		{
			LOG(1, "[BotRuntime] character select confirm: unexpected code at the hook site, the bot will not confirm by itself\n");
			return;
		}
		g_origJustPressed = (JustPressedFn)DetourFunction(target, (PBYTE)JustPressedHook);
		LOG(1, "[BotRuntime] character select confirm hook %s\n", g_origJustPressed ? "installed" : "FAILED");
	}
	// The controller wrapper the menus ask about side `c` (GetMenuWrapperForSide 0x0047E7D0).
	void* MenuWrapperOf(int c)
	{
		typedef void* (__cdecl* Fn)(int side);
		__try
		{
			return ((Fn)(GetBbcfBaseAdress() + 0x0007E7D0))(c);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return nullptr;
		}
	}

	// Returns whether the character select is on screen.
	bool CharSelectAssist(int character, int colour, bool own)
	{
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState ||
			(*g_gameVals.pGameMode != GameMode_Versus && *g_gameVals.pGameMode != GameMode_Training &&
				!(own && ActiveDriver() && ActiveDriver()->AllowsMode(*g_gameVals.pGameMode))) ||
			*g_gameVals.pGameState != GameState_CharacterSelectionScreen || character < 0 || character > 40)
			return false;
		__try
		{
			char* const css = GetBbcfBaseAdress() + 0x00E3EF70;
			int c = *(const int32_t*)(GetBbcfBaseAdress() + ADDR_EngineSingleton + 0x1688);
			if (c < 0 || c > 1)
				c = 0;
			const int mode = *(const int32_t*)(css + 0xAA8 + c * 4);
			const int p = *(const int32_t*)(css + 0xAB0 + c * 4);
			// Choosing a character or colour, input open, no dialog up.
			if (*(const int32_t*)(css + 0xB28) != 0 || *(const int32_t*)(css + 0xB2C) != 0 || *(const int32_t*)(css + 0xB64) < 63 ||
				*(const int32_t*)(css + 0xD74) != -1 || mode != 1 || p < 0 || p > 1)
				return true;
			if (own != (p == c))
				return true;   // the other bot's panel, or the player's own choice
			const bool ready = *(const int32_t*)(css + 0xB3C + p * 4) <= 0;
			if (*(const int32_t*)(css + 0x9B0 + p * 4) == 1)
			{
				// Button settings: as they are.
				if (ready)
					g_cssArmedSide = c;
			}
			else if (*(const int32_t*)(css + 0x980 + p * 4) == 1)
			{
				// Colour.
				// Only a colour this session's character select offers (PaletteSlots).
				if (colour >= 0 && colour < PaletteSlots::Count())
					*(int32_t*)(css + 0xA14 + p * 4) = colour;
				if (ready && *(const int32_t*)(css + 0x990 + p * 4) == 0)
					g_cssArmedSide = c;
			}
			else
			{
				// Character: cursor onto the portrait, confirm once the game shows it highlighted.
				if (*(const int32_t*)(css + 0x20C + character * 4) == 0)
					return true;   // not selectable
				const float x = *(const float*)(css + 0xC + character * 8);
				const float y = *(const float*)(css + 0x10 + character * 8);
				*(float*)(css + 0x960 + p * 8) = (x + 16.0f) * 2.0f / 3.0f;
				*(float*)(css + 0x964 + p * 8) = (y + 24.0f) * 2.0f / 3.0f;
				if (ready && *(const int32_t*)(css + 0xA0C + p * 4) == character && *(const int32_t*)(css + 0x9A8 + p * 4) == 0)
					g_cssArmedSide = c;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
		if (g_cssArmedSide >= 0)
		{
			g_cssArmedWrapper = g_origJustPressed ? MenuWrapperOf(g_cssArmedSide) : nullptr;
			if (!g_cssArmedWrapper)
				g_cssArmedSide = -1;
		}
		if (g_cssArmedSide >= 0)
		{
			static ULONGLONG lastLog = 0;
			if (GetTickCount64() - lastLog > 400)
			{
				lastLog = GetTickCount64();
				LOG(1, "[BotRuntime] character select: bot %d confirms for %s (colour %d)\n", g_b, getCharacterNameByIndexA(character).c_str(), colour);
			}
		}
		return true;
	}

	// The colour for this visit to the character select: drawn from the colours the player
	// used, as often as they used each (-1 when the recordings do not say).
	int g_cssColour[kBots] = { -1, -1 };
	// The user's settings for each bot (custom.ini, read when the bot is loaded).
	int g_fixedColour[kBots] = { -1, -1 };   // always this colour; -1 = as the player
	std::string g_paletteName[kBots];        // a custom palette to wear (PaletteManager), empty = none
	float g_variety[kBots] = { 1.0f, 1.0f }; // 1 = as often off the likeliest choice as the player
	int DrawColour(const Model& model)
	{
		int total = 0;
		for (int n : model.colourCount)
			total += n;
		if (total <= 0)
			return -1;
		// Its own random numbers, not the decisions' (g_rng): the colour is drawn on a frame of the
		// live update, so a draw from g_rng put a test's decisions at the mercy of the frame timing.
		static uint32_t colourRng = GetTickCount() | 1u;
		colourRng ^= colourRng << 13;
		colourRng ^= colourRng >> 17;
		colourRng ^= colourRng << 5;
		int roll = (int)(colourRng % (uint32_t)total);
		for (int c = 0; c < PaletteSlots::kMaxCount; ++c)
		{
			roll -= model.colourCount[c];
			if (roll < 0)
				return c;
		}
		return -1;
	}

	void GiveVersusSideBack(int side)
	{
		__try
		{
			*SlotHumanFlag(side) = 0;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
	}

	// The side the bot being worked on would play right now, -1 when there is none; `player`
	// says whether that is the player's own side.
	//  - Bot 0 plays the training dummy, or in versus a side with no player on it.
	//  - Bot 1 (bot against bot) plays the other side: the player's own character, whose
	//    controller it then replaces. (The game has no versus match without a player.)
	// Never the side the other bot is on.
	int BotSeat(int character, bool* player = nullptr)
	{
		const int mode = MatchMode();
		if (g_b == 0)
			if (SideDriver* d = ActiveDriver())
			{
				const int own = d->Side(mode, character, mode == GameMode_Versus ? VersusFreeSides() : 0);
				if (own != 0 && own != 1)
					return -1;
				const CharData* ownData = own == 0 ? g_interfaces.player1.GetData() : g_interfaces.player2.GetData();
				return ownData && ownData->charIndex == character ? own : -1;
			}
		int free = 0;
		if (mode == GameMode_Training)
		{
			const int dummy = TrainingSide::DummyIndex();
			if (dummy != 0 && dummy != 1)
				return -1;
			free = 1 << dummy;
		}
		else if (mode == GameMode_Versus)
			free = VersusFreeSides();
		if (free != 1 && free != 2)
			return -1;
		const int side = g_b == 0 ? free - 1 : 2 - free;
		if (side == g_dummySide[1 - g_b])
			return -1;
		const CharData* data = side == 0 ? g_interfaces.player1.GetData() : g_interfaces.player2.GetData();
		if (!data || data->charIndex != character)
			return -1;
		if (player)
			*player = g_b == 1;
		return side;
	}

	void ReleaseDummy()
	{
		if (g_dummySide[g_b] < 0)
			return;
		const bool driven = g_dummyDriven && g_b == 0;
		if (driven)
		{
			if (g_sideDriver)
				g_sideDriver->Press(-1);
		}
		else
			ClearBattleInputOverride((uint32_t)g_dummySide[g_b]);
		if (!g_dummyIsTraining[g_b] && !g_playerSeat[g_b] && !driven)
		{
			GiveVersusSideBack(g_dummySide[g_b]);   // the game's CPU again
		}
		if (g_dummyIsTraining[g_b] && !g_playerSeat[g_b] && !driven)   // the player's side has nothing to give back
		{
			PlaybackManager pm;
			pm.set_playback_control(g_previousControl[g_b] == 4 ? 0 : g_previousControl[g_b]);
		}
		LOG(1, "[BotRuntime] P%d released (%s)\n", g_dummySide[g_b] + 1, g_dummyIsTraining[g_b] ? "training dummy" : "versus");
		g_dummySide[g_b] = -1;
		g_follow[g_b] = -1;
		g_commitLeft[g_b] = 0;
		g_snapCount[g_b] = 0;
	}

	void WearOwnColours(int side)
	{
		if (!g_interfaces.pPaletteManager)
			return;
		Player& player = side == 0 ? g_interfaces.player1 : g_interfaces.player2;
		const CharData* data = player.GetData();
		if (!data)
			return;
		if (!g_paletteName[g_b].empty())
		{
			const int index = g_interfaces.pPaletteManager->FindCustomPalIndex((CharIndex)data->charIndex, g_paletteName[g_b].c_str());
			if (index > 0)
				g_interfaces.pPaletteManager->SwitchPalette((CharIndex)data->charIndex, player.GetPalHandle(), index);
			LOG(1, "[BotRuntime] custom palette \"%s\": %s\n", g_paletteName[g_b].c_str(), index > 0 ? "applied" : "not installed on this PC");
		}
		else if (g_fixedColour[g_b] >= 0)
		{
			const int picked = player.GetPalHandle().GetOrigPalIndex();
			const bool ok = g_interfaces.pPaletteManager->ApplyNativeColour(player.GetPalHandle(), g_fixedColour[g_b]);
			LOG(1, "[BotRuntime] bot %d wears colour %d (colour %d was picked): %s\n", g_b, g_fixedColour[g_b] + 1, picked + 1,
				ok ? (picked == g_fixedColour[g_b] ? "already on" : "applied") : "palette storage not ready");
		}
	}

	void TakeDummy(int side)
	{
		g_dummySide[g_b] = side;
		g_dummyIsTraining[g_b] = MatchMode() == GameMode_Training;
		if (g_b == 0)
			g_dummyDriven = ActiveDriver() != nullptr;
		g_previousControl[g_b] = 0;
		g_playerSeat[g_b] = g_b == 1;
		// What this bot wears (its Settings: a custom palette, else one of the game's colours), on
		// the character it now plays, whatever colour was picked for that side.
		WearOwnColours(side);
		if (g_dummyIsTraining[g_b] && !g_playerSeat[g_b] && !(g_dummyDriven && g_b == 0))
		{
			PlaybackManager pm;
			g_previousControl[g_b] = pm.playback_control_p ? *(int*)pm.playback_control_p : 0;
			pm.set_playback_control(4);   // the dummy listens to its controller, which we drive
		}
		g_follow[g_b] = -1;
		g_commitLeft[g_b] = 0;
		g_snapCount[g_b] = 0;
		g_selfClock[g_b] = ActionClock();
		g_oppClock[g_b] = ActionClock();
		g_objClock[g_b] = ActionClock();
		g_selfHashClock[g_b] = ActionClock();
		g_oppHashClock[g_b] = ActionClock();
		g_netState[g_b].Reset(0);
		g_combo[g_b] = ComboTrack();
		g_odSelf[g_b] = OdTrack();
		g_prevY[g_b] = PrevY();
		g_odOpp[g_b] = OdTrack();
		if (!BotEval::Testing())   // live fights differ; a test must play the same for the same seed
			g_rng ^= GetTickCount();
		g_healthSearches[g_b] = -1;   // a new fight measures afresh
		g_windowsKept[g_b] = 0;
		g_perf[g_b] = Perf();
		LOG(1, "[BotRuntime] driving the dummy (P%d, %s), previous control %d\n", g_dummySide[g_b] + 1,
			g_dummyIsTraining[g_b] ? "training" : "versus", g_previousControl[g_b]);
	}
}

std::string WhyNotPlaying(int bot)
{
	if (bot < 0 || bot >= kBots)
		return "";
	BotScope scope(bot);
	if (!IsBattleInputHookInstalled())
		return L("the controller hooks are off (EnableControllerHooks in settings.ini)");
	const int mode = MatchMode();
	if (bot == 0)
		if (SideDriver* d = ActiveDriver())
		{
			int ch;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				ch = g_status[g_b].character;
			}
			if (mode < 0 || BotSeat(ch) < 0)
			{
				const std::string why = d->WhyNotPlaying(mode, ch);
				if (!why.empty())
					return why;
			}
		}
	if (mode < 0)
		return bot == 0 ? L("start training mode or a versus match to fight it")
			: L("bot against bot: start training mode or a versus match against the CPU");
	int character;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		character = g_status[g_b].character;
	}
	if (BotSeat(character) >= 0)
		return "";
	if (mode == GameMode_Training)
		return (bot == 0 ? L("put the dummy on ") : L("bot against bot: play as ")) + getCharacterNameByIndexA(character);
	if (VersusFreeSides() != 1 && VersusFreeSides() != 2)
		return L("versus: the bot plays the side with no player (start versus with one controller)");
	if (bot == 1)
		return L("bot against bot: play as ") + getCharacterNameByIndexA(character);
	return L("versus: pick this character for the other side: ") + getCharacterNameByIndexA(character);
}

namespace
{
	// What each bot was last asked to load (Use), for the reads that follow it (ReloadFor, the
	// bot against bot re-read): a test bot keeps its held-out replays out.
	struct LoadArgs
	{
		int holdoutMod = 0, holdoutRem = 0;
		bool netOnly = false;
		size_t maxCases = kMaxCases;
	};
	LoadArgs g_loadArgs[kBots];
	int g_reloadingGen[kBots] = {};   // the load generation g_reloadingFor belongs to (a stopped bot's reload is not this one's)
	bool g_rereading = false;         // StopBot for a bot read again (Use): its side driver goes on
	// A bot against itself picked while the other side's load of the same bot still runs: this side
	// takes that load's recordings when it ends (StartLoad) instead of reading them a second time.
	// The other side's load generation it waits for, and its own (-1: not waiting). Under g_mutex.
	int g_shareWaitFor[kBots] = { -1, -1 }, g_shareWaitOwn[kBots] = { -1, -1 };

	// Under g_mutex: two different bots are loaded or loading at once (bot against bot), so each
	// takes kMaxCasesPair. A bot against itself shares one set.
	bool PairedLocked(int bot)
	{
		const int other = 1 - bot;
		const State s = g_status[other].state;
		if (s != State_Loading && s != State_Ready && s != State_Playing)
			return false;
		return !(g_model[other] && g_model[other] == g_model[bot]);
	}

	// For the logs: the address space left (the memory guard stops a load under kMinFreeAddressSpace).
	unsigned long long FreeAddressMB()
	{
		MEMORYSTATUSEX mem = { sizeof(mem) };
		return GlobalMemoryStatusEx(&mem) ? mem.ullAvailVirtual >> 20 : 0;
	}

	bool ReloadingLocked(int bot)
	{
		return g_reloadingFor[bot] >= 0 && g_reloadingGen[bot] == g_loadGeneration[bot];
	}

	// Reads a bot's recordings in the background (Use, and the bot against bot re-read) and hands
	// them over, unless the bot was stopped or replaced meanwhile.
	void StartLoad(int bot, int generation, uint64_t steamId, int character, int preferOpp)
	{
		const LoadArgs args = g_loadArgs[bot];
		std::thread([steamId, character, generation, args, preferOpp, bot]() {
			// Background I/O priority: reading 150 MB of recordings at normal priority kept a hard
			// drive so busy that the game thread's own file reads and writes waited seconds behind
			// it, and the match stalled (2026-11-22).
			SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
			auto model = std::make_shared<Model>();
			int replays = 0;
			std::string name, error;
			const ULONGLONG t0 = GetTickCount64();
			bool ok = false;
			try
			{
				ok = LoadModel(steamId, character, args.holdoutMod, args.holdoutRem, args.netOnly, *model, replays, name, error, preferOpp, args.maxCases,
					[bot, generation] { return generation != g_loadGeneration[bot]; }) && (!args.netOnly || model->net);
				if (ok == false && error.empty())
					error = "this bot has no trained network";
			}
			catch (const std::bad_alloc&)
			{
				model.reset();
				error = L("not enough memory to load a bot this big");
			}
			catch (...)
			{
				model.reset();
				error = L("the bot's files could not be read");
			}
			std::lock_guard<std::mutex> lock(g_mutex);
			if (generation != g_loadGeneration[bot])
				return;   // replaced or stopped meanwhile
			// the other side picked this same bot while it loaded: it shares this load (Use)
			const int other = 1 - bot;
			const bool waiter = g_shareWaitFor[other] == generation && g_shareWaitOwn[other] == g_loadGeneration[other];
			g_shareWaitFor[other] = g_shareWaitOwn[other] = -1;
			g_status[bot].botName = name;
			if (!ok)
			{
				g_status[bot].state = State_Failed;
				g_status[bot].message = error;
				LOG(1, "[BotRuntime] load failed: %s\n", error.c_str());
				if (waiter)
				{
					g_status[other].botName = name;
					g_status[other].state = State_Failed;
					g_status[other].message = error;
				}
				return;
			}
			g_status[bot].cases = (int)model->cases.size();
			g_status[bot].replays = replays;
			g_status[bot].replaysTotal = model->replaysTotal;
			g_status[bot].replaysPlanned = model->replaysPlanned;
			g_status[bot].cutByMemory = model->cutByMemory;
			g_status[bot].state = State_Ready;
			g_status[bot].message.clear();
			g_model[bot] = model;
			if (waiter)
			{
				const int colour = g_status[other].colour;
				g_status[other] = g_status[bot];
				g_status[other].colour = colour;
				g_model[other] = model;
				g_loadArgs[other] = args;
				LOG(1, "[BotRuntime] bot %d shares the recordings bot %d just loaded\n", other, bot);
			}
			LOG(1, "[BotRuntime] loaded %s (char %d): %d replays, %zu cases, %zu actions, %llu ms (%d replays left out: player away); cap %zu, against %d first, %llu MB of address space free\n",
				name.c_str(), character, replays, model->cases.size(), model->actionIds.size(), (unsigned long long)(GetTickCount64() - t0), model->replaysAway,
				args.maxCases, preferOpp, FreeAddressMB());
			{
				char space[200], heaps[600];
				DescribeAddressSpaceForLog(space, sizeof(space));
				DescribeHeapsForLog(heaps, sizeof(heaps));
				LOG(1, "[BotRuntime] after the load: %s; %s\n", space, heaps);
			}
		}).detach();
	}

	// Reads the bot's recordings again with the opponent's matchup first (LoadModel's preferOpp)
	// and swaps them in, unless the bot was stopped or replaced meanwhile (the read stops then) or
	// the address space cut the new set short (then the old one stays: it was complete).
	void ReloadFor(int bot, int opponent)
	{
		uint64_t steamId;
		int character;
		size_t maxCases;
		const int generation = g_loadGeneration[bot];
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			steamId = g_status[bot].steamId;
			character = g_status[bot].character;
			maxCases = PairedLocked(bot) ? kMaxCasesPair : kMaxCases;
			g_reloadingFor[bot] = opponent;
			g_reloadingGen[bot] = generation;
		}
		LOG(1, "[BotRuntime] bot %d: reading its recordings again for character %d first\n", bot, opponent);
		std::thread([steamId, character, generation, opponent, bot, maxCases]() {
			SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);   // as Use's load
			auto model = std::make_shared<Model>();
			int replays = 0;
			std::string name, error;
			const ULONGLONG t0 = GetTickCount64();
			bool ok = false;
			try
			{
				ok = LoadModel(steamId, character, 0, 0, false, *model, replays, name, error, opponent, maxCases,
					[bot, generation] { return generation != g_loadGeneration[bot]; });
			}
			catch (...)
			{
				model.reset();
				error = "out of memory";
			}
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_reloadingGen[bot] == generation)
				g_reloadingFor[bot] = -1;   // (a newer one of a stopped bot keeps its own mark)
			if (generation != g_loadGeneration[bot])
				return;   // stopped or replaced meanwhile
			if (!ok || !model || model->cutByMemory)
			{
				LOG(1, "[BotRuntime] bot %d: reload for character %d not used (%s); the loaded recordings stay\n", bot, opponent,
					!ok || !model ? error.c_str() : "the address space cut it short");
				if (g_model[bot])
					g_model[bot]->preferOpp = opponent;   // no second try this match
				return;
			}
			g_pendingModel[bot] = model;
			g_pendingReplays[bot] = replays;
			LOG(1, "[BotRuntime] bot %d: recordings for character %d first are ready: %d replays, %zu cases, %llu ms, %llu MB of address space free (in use from the next pause in the fight)\n",
				bot, opponent, replays, model->cases.size(), (unsigned long long)(GetTickCount64() - t0), FreeAddressMB());
		}).detach();
	}
}

void Use(uint64_t steamId, int character, int holdoutMod, int holdoutRem, bool netOnly, int bot)
{
	if (bot < 0 || bot >= kBots)
		return;
#ifdef BBCF_DEV_TOOLS
	// Dev: BBCF_IM\ReplayAI\live_tunables.txt ("<name> <value>" per line) sets matching settings
	// for live fights, as an evaluation plan's "set" lines do for tests (A/B in real fights).
	if (holdoutMod == 0)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(L"BBCF_IM\\ReplayAI\\live_tunables.txt").c_str(), L"rb") == 0 && f)
		{
			char name[64];
			float value = 0;
			while (fscanf_s(f, "%63s %f", name, (unsigned)sizeof(name), &value) == 2)
			{
				const bool known = SetTunable(name, value);
				LOG(1, "[BotRuntime] live setting %s = %g: %s\n", name, value, known ? "set" : "no such setting");
			}
			fclose(f);
		}
	}
#endif
	// A new bot to fight replaces everything; a second bot joins the one loaded.
	if (bot == 0)
		Stop();
	else
		StopBot(bot);
	BotScope scope(bot);
	InstallCssHook();
	{
		const std::wstring colour = BotData::ReadCustom(steamId, character, L"Colour");
		const std::wstring variety = BotData::ReadCustom(steamId, character, L"Variety");
		const int c = colour.empty() ? -1 : _wtoi(colour.c_str());
		const int v = variety.empty() ? 100 : _wtoi(variety.c_str());
		g_fixedColour[g_b] = c >= 0 && c < PaletteSlots::kMaxCount ? c : -1;
		g_paletteName[g_b] = utf16_to_utf8(BotData::ReadCustom(steamId, character, L"Palette"));
		g_variety[g_b] = (std::min)(200, (std::max)(25, v)) / 100.0f;
	}
	const int generation = ++g_loadGeneration[g_b];
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_model[g_b].reset();
		g_status[g_b] = Status();
		g_status[g_b].state = State_Loading;
		g_status[g_b].steamId = steamId;
		g_status[g_b].character = character;
		g_status[g_b].message = L("Loading the bot...");
		g_status[g_b].botName = BotData::BotIniName(BotData::BotFolder(steamId, character));
		g_status[g_b].colour = (int)GetPrivateProfileIntW(L"Bot", L"Colour", -1, (BotData::BotFolder(steamId, character) + L"\\bot.ini").c_str());
	}
	g_loadArgs[g_b] = LoadArgs{ holdoutMod, holdoutRem, netOnly, kMaxCases };
	// A bot against itself: one copy of the recordings serves both.
	std::shared_ptr<Model> shared;
	if (holdoutMod == 0 && !netOnly)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		const int other = 1 - bot;
		if (g_status[other].steamId == steamId && g_status[other].character == character && g_model[other] &&
			(g_status[other].state == State_Ready || g_status[other].state == State_Playing))
		{
			g_status[bot].botName = g_status[other].botName;
			g_status[bot].cases = g_status[other].cases;
			g_status[bot].replays = g_status[other].replays;
			g_status[bot].replaysTotal = g_status[other].replaysTotal;
			g_status[bot].replaysPlanned = g_status[other].replaysPlanned;
			g_status[bot].cutByMemory = g_status[other].cutByMemory;
			g_status[bot].state = State_Ready;
			g_status[bot].message.clear();
			g_model[bot] = g_model[other];
			g_loadArgs[bot] = g_loadArgs[other];
			LOG(1, "[BotRuntime] bot %d shares the loaded recordings of bot %d\n", bot, other);
			return;
		}
		// the same bot still loading there: this side takes those recordings when they are in
		// (reading them again beside it held two copies, and restarted the other side's read
		// under the bot against bot cap)
		if (g_status[other].steamId == steamId && g_status[other].character == character && g_status[other].state == State_Loading &&
			g_loadArgs[other].holdoutMod == 0 && !g_loadArgs[other].netOnly)
		{
			g_shareWaitFor[bot] = g_loadGeneration[other];
			g_shareWaitOwn[bot] = generation;
			LOG(1, "[BotRuntime] bot %d waits for bot %d's load of the same recordings\n", bot, other);
			return;
		}
	}
	// Bot against bot: two different bots share the room, kMaxCasesPair each, each with the other's character first:
	// neither has to read again for its opponent during the match. The bot already loaded is
	// read again under that cap when it holds more (it is not in a match against a person then:
	// the match it is in is waiting for this bot). Tests keep their newest-first order.
	int preferOpp = -1;
	bool rereadOther = false;
	uint64_t otherSteam = 0;
	int otherCharacter = -1, otherPrefer = -1;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		const int other = 1 - bot;
		if (PairedLocked(bot))
		{
			g_loadArgs[bot].maxCases = kMaxCasesPair;
			const bool live = holdoutMod == 0 && !netOnly && g_loadArgs[other].holdoutMod == 0;
			if (live)
				preferOpp = g_status[other].character;
			// read again when what it holds (or is reading) is not what this cap and matchup take: more than
			// the cap, or capped with another matchup first (it re-read for that during the match before,
			// a second full set beside two loaded bots: the memory guard threw those reads away)
			const std::shared_ptr<Model>& m = g_model[other];
			rereadOther = !g_loadArgs[other].netOnly &&
				((g_status[other].state == State_Loading && (g_loadArgs[other].maxCases > kMaxCasesPair || live)) ||
				 (m && m->framesRecorded > kMaxCasesPair * 97 / 100 && (m->maxCases > kMaxCasesPair || (live && m->preferOpp != character))));
			otherSteam = g_status[other].steamId;
			otherCharacter = g_status[other].character;
			otherPrefer = live ? character : -1;
			LOG(1, "[BotRuntime] bot against bot: %zu cases each at most%s\n", kMaxCasesPair, rereadOther ? "; the other bot is read again under that cap" : "");
		}
	}
	if (rereadOther)
	{
		const int other = 1 - bot;
		const LoadArgs args{ g_loadArgs[other].holdoutMod, g_loadArgs[other].holdoutRem, g_loadArgs[other].netOnly, kMaxCasesPair };
		Status keep;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			keep = g_status[other];
		}
		g_rereading = true;
		StopBot(other);   // its dummy, fight log and recordings go; the generation moves on
		g_rereading = false;
		g_loadArgs[other] = args;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status[other] = Status();
			g_status[other].state = State_Loading;
			g_status[other].steamId = otherSteam;
			g_status[other].character = otherCharacter;
			g_status[other].botName = keep.botName;
			g_status[other].colour = keep.colour;
			g_status[other].message = L("Loading the bot...");
		}
		StartLoad(other, g_loadGeneration[other], otherSteam, otherCharacter, otherPrefer);
	}
	StartLoad(bot, generation, steamId, character, preferOpp);
}

namespace { void CloseFightLog(int b); }   // the fight log (below)

void StopBot(int bot)
{
	if (bot < 0 || bot >= kBots)
		return;
	BotScope scope(bot);
	const int stoppedGeneration = g_loadGeneration[g_b]++;
	// the other side waited for this one's load of the same bot (Use): it reads its own now
	int waiter = -1;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		const int other = 1 - g_b;
		if (g_shareWaitFor[other] == stoppedGeneration && g_shareWaitOwn[other] == g_loadGeneration[other] && g_status[other].state == State_Loading)
			waiter = other;
		g_shareWaitFor[other] = g_shareWaitOwn[other] = -1;
		g_shareWaitFor[g_b] = g_shareWaitOwn[g_b] = -1;
	}
	if (waiter >= 0)
	{
		uint64_t steamId;
		int character;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			steamId = g_status[waiter].steamId;
			character = g_status[waiter].character;
		}
		LOG(1, "[BotRuntime] bot %d stopped before its load ended: bot %d reads the recordings itself\n", g_b, waiter);
		StartLoad(waiter, g_loadGeneration[waiter], steamId, character, -1);
	}
	CloseFightLog(g_b);
	ReleaseDummy();
	g_pendingModel[g_b].reset();
	if (g_b == 0 && g_sideDriver && !g_rereading)
		g_sideDriver->Stopped();
	// The next bot measures its own press-to-game delay.
	for (int k = 0; k < 9; ++k)
		g_decisions[g_b][k] = -1;
	for (int k = 0; k < 8; ++k)
		g_delaySeen[g_b][k] = 0;
	g_delayEvents[g_b] = 0;
	g_prevApplied[g_b] = -1;
	std::lock_guard<std::mutex> lock(g_mutex);
	g_model[g_b].reset();
	g_status[g_b] = Status();
}

void Stop()
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		for (int b = 0; b < kBots; ++b)
			g_shareWaitFor[b] = g_shareWaitOwn[b] = -1;   // (no side reads again for one stopping too)
	}
	for (int b = 0; b < kBots; ++b)
		StopBot(b);
}

void SetMatchupOnly(bool on) { g_matchupOnly = on; }
bool MatchupOnly() { return g_matchupOnly; }

int CasesAgainst(int opponentChar)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_model[0] && opponentChar >= 0 && opponentChar < 40 ? g_model[0]->casesPerOpponent[opponentChar] : 0;
}

Status GetStatus(int bot)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return bot >= 0 && bot < kBots ? g_status[bot] : Status();
}

Health GetHealth(int bot)
{
	Health h;
	if (bot < 0 || bot >= kBots)
		return h;
	std::lock_guard<std::mutex> lock(g_mutex);
	const Status& st = g_status[bot];
	const std::shared_ptr<Model>& model = g_model[bot];
	if ((st.state != State_Ready && st.state != State_Playing) || !model)
		return h;
	h.valid = true;
	h.playing = st.state == State_Playing;
	h.replays = st.replays;
	h.replaysAll = (std::max)(model->replaysTotal, model->ReplaysListedReal());
	h.replaysAway = model->replaysAway;
	h.capped = model->capped;
	h.cutByMemory = model->cutByMemory;
	h.datesKnown = (std::min)(model->datesKnown, st.replays);
	if (h.playing && g_dummySide[bot] >= 0)
	{
		const CharData* opp = g_dummySide[bot] == 0 ? g_interfaces.player2.GetData() : g_interfaces.player1.GetData();
		if (opp && opp->charIndex >= 0 && opp->charIndex < 40)
		{
			h.opponent = opp->charIndex;
			h.vsOpponent = model->replaysPerOpponent[h.opponent];
			h.rereading = g_pendingModel[bot] != nullptr || (ReloadingLocked(bot) && g_reloadingFor[bot] == h.opponent) ||
				(model->capped && model->preferOpp != h.opponent && !PairedLocked(bot) && g_loadArgs[bot].holdoutMod == 0);
		}
		h.searches = g_healthSearches[bot];
		h.searchesCut = g_healthCut[bot];
		h.searchSeconds = g_healthWindows[bot] * 10;
	}
	h.filesMissing = model->filesMissing;
	h.filesDamaged = model->filesDamaged;
	h.filesOld = model->filesOld;
	h.filesStale = model->filesStale;
	// The recordings: a replay that did not unpack, a file cut short, or fewer replays in it than
	// its bot.ini lists (a copy that stopped part way; every bot made in the game lists exactly
	// the replays its frames.bin holds).
	if (model->recordingsBad > 0 || model->framesCut || model->replaysTotal < model->ReplaysListedReal())
		h.filesDamaged |= File_Recordings;
	h.routeModels = model->routeModels;
	h.recordingVersion = model->oldestRecording;
	if (const BotNet::Model* net = model->net.get())
		h.networkVersion = net->hasVictim ? 6 : net->hasCombo ? 5 : net->hasObjects ? 4 : net->hasMech ? 3 : net->hasPlan ? 2 : 1;
	h.variety = (int)(g_variety[bot] * 100.0f + 0.5f);
	return h;
}

int DrivenSide(int bot)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (bot < 0 || bot >= kBots || g_status[bot].state != State_Playing)
		return -1;
	return g_dummySide[bot];
}

bool Active(int bot)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (bot < 0 || bot >= kBots)
		return false;
	return g_status[bot].state == State_Loading || g_status[bot].state == State_Ready || g_status[bot].state == State_Playing;
}

namespace
{
	void OnFrameBot();
	void AfterTickBot();
}

void OnFrame()
{
	g_cssArmedSide = -1;   // decided again every frame (CharSelectAssist)
	if (g_sideDriver)
		g_sideDriver->OnFrame();
	for (int b = 0; b < kBots; ++b)
	{
		BotScope scope(b);
		OnFrameBot();
	}
	// A mode whose battle tick never reaches AfterTick (the driver says which): bot 0 decides
	// from here, once per shown frame.
	SideDriver* d = ActiveDriver();
	const int mode = MatchMode();
	if (d && g_dummyDriven && mode >= 0 && d->DecidesPerFrame(mode))
	{
		BotScope scope(0);
		AfterTickBot();
	}
}

void SetSideDriver(SideDriver* driver) { g_sideDriver = driver; }
SideDriver* GetSideDriver() { return g_sideDriver; }

#ifdef BBCF_DEV_TOOLS
namespace
{
	// Dev, 2026-11-24: where the game keeps the Overdrive time left. The recorder's field
	// (overdriveTimeleft, +0x1C0) is 0 in every recorded frame and the meter stays at its cost
	// while Overdrive runs, so the bots never knew how long their Overdrive had left. Over each
	// whole Overdrive (OdTrack: from its start until the meter moves again) every 4-byte field of
	// the character's data is followed: one that only went down (or only up) by 1 a frame, with
	// pauses allowed (super flashes, hitstop), and is at 0 (or at overdriveMaxtime) on the frame
	// the Overdrive ends, is the timer. Logged as [OdScan] at each end.
	constexpr int kOdScanBytes = 0x6000, kOdWords = kOdScanBytes / 4;
	struct OdScan
	{
		OdTrack od;
		bool tracking = false;
		int frames = 0, ends = 0;
		std::vector<int32_t> start, prev, cur;
		std::vector<uint8_t> okDown, okUp;   // still a candidate
		std::vector<uint16_t> stepsDown, stepsUp, decreases;
		std::vector<int32_t> minv;
		// +0x1C0 (what the recorder stores) and +0x1C4 (the game copies overdriveMaxtime into it as
		// the Overdrive starts: FUN_005B9xxx, param_1[0x71] = param_1[0x16be]), followed closely
		int peak[2] = {}, peakAt[2] = {}, downAfter[2] = {}, zeroAt[2] = { -1, -1 };
	};
	OdScan g_odScan[2];

	bool CopyCharData(const void* from, void* to)
	{
		__try { memcpy(to, from, kOdScanBytes); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	void OdScanTick()
	{
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		for (int s = 0; s < 2; ++s)
		{
			OdScan& o = g_odScan[s];
			if (!sides[s] || o.ends >= 8)
				continue;
			const uint32_t act = BotData::HashAction(sides[s]->currentAction);
			const bool wasOn = o.od.on;
			const bool on = o.od.Tick(act, sides[s]->overdriveMeter);
			if (!wasOn && on)
			{
				o.start.assign(kOdWords, 0);
				if (!CopyCharData(sides[s], o.start.data()))
					continue;
				o.prev = o.start;
				o.cur.assign(kOdWords, 0);
				o.okDown.assign(kOdWords, 1);
				o.okUp.assign(kOdWords, 1);
				o.stepsDown.assign(kOdWords, 0);
				o.stepsUp.assign(kOdWords, 0);
				o.decreases.assign(kOdWords, 0);
				o.minv = o.start;
				o.frames = 0;
				for (int k = 0; k < 2; ++k) { o.peak[k] = 0; o.peakAt[k] = 0; o.downAfter[k] = 0; o.zeroAt[k] = -1; }
				o.tracking = true;
				continue;
			}
			if (!o.tracking)
				continue;
			if (!CopyCharData(sides[s], o.cur.data()))
			{
				o.tracking = false;
				continue;
			}
			++o.frames;
			for (int w = 0; w < kOdWords; ++w)
			{
				const int d = o.cur[w] - o.prev[w];
				if (d < 0) ++o.decreases[w];
				if (o.cur[w] < o.minv[w]) o.minv[w] = o.cur[w];
				if (d == -1) ++o.stepsDown[w];
				else if (d != 0) o.okDown[w] = 0;
				if (d == 1) ++o.stepsUp[w];
				else if (d != 0) o.okUp[w] = 0;
			}
			for (int k = 0; k < 2; ++k)
			{
				const int w = (k ? 0x1C4 : 0x1C0) / 4;
				if (o.cur[w] > o.peak[k]) { o.peak[k] = o.cur[w]; o.peakAt[k] = o.frames; o.downAfter[k] = 0; }
				else if (o.cur[w] < o.prev[w]) ++o.downAfter[k];
				if (o.peak[k] > 0 && o.cur[w] == 0 && o.zeroAt[k] < 0) o.zeroAt[k] = o.frames;
			}
			o.prev.swap(o.cur);
			if (wasOn && !on)
			{
				// the Overdrive ended on this frame: the fields that counted it
				const int maxTime = sides[s]->overdriveMaxtime;
				std::string found;
				int shown = 0;
				// the fields that started at overdriveMaxtime: how they went (decreases, smallest, end)
				std::string fromMax;
				for (int w = 0; w < kOdWords && shown < 8; ++w)
					if (maxTime > 0 && abs(o.start[w] - maxTime) <= 3 && w * 4 != 0x5AF8)
					{
						char line[120];
						sprintf_s(line, " +0x%04X %d -> min %d -> end %d (%d decreases)", w * 4, o.start[w], o.minv[w], o.prev[w], o.decreases[w]);
						fromMax += line;
						++shown;
					}
				LOG(1, "[OdScan] side %d: fields that started at overdriveMaxtime %d:%s\n", s, maxTime, fromMax.empty() ? " none" : fromMax.c_str());
				for (int k = 0; k < 2; ++k)
					LOG(1, "[OdScan] side %d: +0x%X peaked at %d on frame %d of %d, went down %d times after, reached 0 on frame %d, is %d at the end\n",
						s, k ? 0x1C4 : 0x1C0, o.peak[k], o.peakAt[k], o.frames, o.downAfter[k], o.zeroAt[k], o.prev[(k ? 0x1C4 : 0x1C0) / 4]);
				shown = 0;
				for (int w = 0; w < kOdWords && shown < 12; ++w)
				{
					const int now = o.prev[w];
					const bool down = o.okDown[w] && o.stepsDown[w] >= o.frames / 2 && now >= 0 && now <= 3 && o.start[w] > 30;
					const bool up = o.okUp[w] && o.stepsUp[w] >= o.frames / 2 && o.start[w] >= 0 && o.start[w] <= 3 && now > 30;
					if (down || up)
					{
						char line[120];
						sprintf_s(line, " +0x%04X %s %d -> %d (%d steps)", w * 4, down ? "down" : "up", o.start[w], now, down ? o.stepsDown[w] : o.stepsUp[w]);
						found += line;
						++shown;
					}
				}
				LOG(1, "[OdScan] side %d, character %d: Overdrive of %d frames (overdriveMaxtime %d); fields that counted it:%s\n", s,
					sides[s]->charIndex, o.frames, maxTime, found.empty() ? " none" : found.c_str());
				++o.ends;
				o.tracking = false;
			}
		}
	}
}
#endif

void AfterTick()
{
#ifdef BBCF_DEV_TOOLS
	OdScanTick();
#endif
	for (int b = 0; b < kBots; ++b)
	{
		BotScope scope(b);
		AfterTickBot();
	}
}

namespace
{
void OnFrameBot()
{
	State state;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		state = g_status[g_b].state;
	}
	if (state != State_Ready && state != State_Playing)
		return;
	// A reload ready (ReloadFor): swapped in outside the fight phase, with everything that
	// points into the old recordings started afresh.
	bool swapped = false, otherSwapped = false;
	// Training never leaves the fight: there, a moment neither side is being hit or blocking.
	bool calm = !g_gameVals.pMatchState || *g_gameVals.pMatchState != MatchState_Fight;
	if (!calm && MatchMode() == GameMode_Training)
	{
		const CharData* p1 = g_interfaces.player1.GetData();
		const CharData* p2 = g_interfaces.player2.GetData();
		calm = p1 && p2 && p1->hitstun == 0 && p2->hitstun == 0 && p1->blockstun == 0 && p2->blockstun == 0;
	}
	if (calm)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_pendingModel[g_b])
		{
			const std::shared_ptr<Model> old = g_model[g_b];
			g_model[g_b] = g_pendingModel[g_b];
			g_pendingModel[g_b].reset();
			const auto take = [](int b, int replays) {
				g_status[b].cases = (int)g_model[b]->cases.size();
				g_status[b].replays = replays;
				g_status[b].replaysPlanned = g_model[b]->replaysPlanned;
				g_status[b].cutByMemory = g_model[b]->cutByMemory;
			};
			take(g_b, g_pendingReplays[g_b]);
			swapped = true;
			// A bot against itself: the other side plays from the new set too (holding the old
			// one, it kept a second full set in memory).
			const int other = 1 - g_b;
			if (old && g_model[other] == old)
			{
				g_model[other] = g_model[g_b];
				take(other, g_pendingReplays[g_b]);
				otherSwapped = true;
			}
		}
	}
	for (int b = 0; b < kBots; ++b)
	{
		if (b == g_b ? !swapped : !otherSwapped)
			continue;
		g_follow[b] = -1;
		g_commitLeft[b] = 0;
		g_snapCount[b] = 0;
		g_forcePick[b] = -1;
		g_netState[b] = BotNet::State();
		g_combo[b] = ComboTrack();
		g_reflex[b] = Reflex();
		g_odSelf[b] = OdTrack();
		g_odOpp[b] = OdTrack();
		g_prevY[b] = PrevY();
		LOG(1, "[BotRuntime] bot %d: playing on the recordings read for its opponent now\n", b);
	}
	{
		int character, colour;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			character = g_status[g_b].character;
			colour = g_status[g_b].colour;
		}
		// A new colour each visit to the character select, as the player would.
		if (g_cssColour[g_b] < 0)
		{
			std::shared_ptr<Model> model;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				model = g_model[g_b];
			}
			g_cssColour[g_b] = g_fixedColour[g_b] >= 0 ? g_fixedColour[g_b] : model ? DrawColour(*model) : -1;
			if (g_cssColour[g_b] < 0)
				g_cssColour[g_b] = colour >= 0 ? colour : 0;
			if (!BotEval::Testing())
				g_rng ^= GetTickCount();
		}
		// Bot 0 fills in the CPU's / the dummy's panel, bot 1 the player's own.
		if (!CharSelectAssist(character, g_cssColour[g_b], g_b == 1 || (g_b == 0 && ActiveDriver())))
			g_cssColour[g_b] = -1;   // left the screen: draw again next time
	}
	const std::string why = WhyNotPlaying(g_b);
	// What it waits for, in the log whenever that changes.
	{
		static std::string lastWhy[kBots];
		if (why != lastWhy[g_b])
		{
			lastWhy[g_b] = why;
			LOG(1, "[BotRuntime] bot %d: %s\n", g_b, why.empty() ? "can play" : why.c_str());
		}
	}
	int seat = -1;
	if (why.empty())
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		seat = BotSeat(g_status[g_b].character);
	}
	if (state == State_Playing && (!why.empty() || seat != g_dummySide[g_b]))
	{
		ReleaseDummy();
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status[g_b].state = State_Ready;
	}
	else if (state == State_Ready && why.empty() && seat >= 0)
	{
		TakeDummy(seat);
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status[g_b].state = State_Playing;
	}
	SetMessage(why);
	// A bot with more recordings than fit loads the matchup it fights first: once the match
	// shows who the opponent is, the recordings are read again for that character in the
	// background (the ones loaded keep playing) and swapped in when ready.
	if (state == State_Playing && g_dummySide[g_b] >= 0)
	{
		const CharData* opp = g_dummySide[g_b] == 0 ? g_interfaces.player2.GetData() : g_interfaces.player1.GetData();
		std::shared_ptr<Model> model;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			model = g_model[g_b];
		}
		bool busy, allowed;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			// not while a reload's recordings wait to be swapped in (the model in use is still the old
			// one): that read them a second time, a third copy in memory (2026-11-22); one reload at a time
			busy = g_pendingModel[g_b] != nullptr || ReloadingLocked(g_b);
			// a bot against itself: one set for both sides, so one re-read for both (the other side's
			// swaps in for this side too)
			const int o = 1 - g_b;
			busy = busy || (g_model[o] && g_model[o] == g_model[g_b] && (g_pendingModel[o] != nullptr || ReloadingLocked(o)));
			// a test bot never reads its held-out replays in; two bots read each other's matchup first (Use)
			allowed = g_loadArgs[g_b].holdoutMod == 0 && !g_loadArgs[g_b].netOnly && !PairedLocked(g_b);
		}
		if (opp && model && !busy && allowed && model->capped && model->preferOpp != opp->charIndex)
			ReloadFor(g_b, opp->charIndex);
	}
}
}

namespace
{
	// One decision for the side `selfData` plays: the input for the next tick (0..255), or -1
	// when there is nothing to press. With act == false the tick only joins the history the
	// later decisions look back on (the bot is watching, not playing).
	int Step(const std::shared_ptr<Model>& model, const CharData* selfData, const CharData* oppData, bool act,
		float& pickCost, bool& switched)
	{
		// the bot's own settings (tunables.txt), for its decisions only
		struct OwnScope
		{
			std::vector<std::pair<float*, float>> saved;
			~OwnScope() { for (auto it = saved.rbegin(); it != saved.rend(); ++it) *it->first = it->second; }
		} ownScope;
		for (const auto& t : model->ownTunables)
		{
			ownScope.saved.emplace_back(t.first, *t.first);
			*t.first = t.second;
		}
		BotData::SideState self, opp;
		FillLiveSide(self, selfData);
		FillLiveSide(opp, oppData);
		BotData::FrameExt ext;
		BotData::CaptureExt(ext, selfData, oppData);
		BotData::FrameObj objs;
		BotData::FrameObjMore objMore = {};
		// the objects this bot's recordings kept (its network learned from them), as the recorder takes them
		g_objects[g_b].Capture(objs, selfData, oppData, nullptr, model->perCharObjects ? &objMore : nullptr,
			model->perCharObjects ? 0 : BotData::kObjectsKeptOld);
		BotData::FrameVictim victim;
		BotData::CaptureVictim(victim, selfData, oppData);
		victim.value[7] = (int16_t)g_objects[g_b].Count(0);
		victim.value[BotData::kVictimPerSide + 7] = (int16_t)g_objects[g_b].Count(1);
		Case q;
		const Model& m = *model;
		BotData::FrameComboPacked comboNow;
		BotData::CaptureCombo(comboNow, selfData, oppData);
		FillCase(q, self, opp, oppData->charIndex, &ext, [&m](uint32_t hash) { return m.IdOf(hash); }, m.hasObjects ? &objs : nullptr,
			m.hasCombo ? &comboNow : nullptr);
		q.victim = VictimBits(victim);
		g_liveOppHitstun[g_b] = opp.hitstun;
		g_lastLive[g_b] = q;   // tryall 2 (EvalTryCombos)
		g_lastLiveValid[g_b] = true;
		g_selfVyCarried[g_b] = false;
		if (g_prevY[g_b].valid)
		{
			q.selfVy = Vy(q.selfY, g_prevY[g_b].self);
			q.oppVy = Vy(q.oppY, g_prevY[g_b].opp);
			// vyCarry: frozen in the air (hitstop) the speed is the one it had going in, not 0
			g_selfVyCarried[g_b] = g_vyCarry > 0 && q.selfY == g_prevY[g_b].self && q.selfY != 0;
			if (g_selfVyCarried[g_b]) q.selfVy = g_prevY[g_b].selfVy;
		}
		{
			PrevY next = { true, q.selfY, q.oppY, q.selfVy, q.oppVy };
			next.dx[0] = q.dx;
			for (int k = 1; k < 4; ++k)
				next.dx[k] = g_prevY[g_b].dx[k - 1];
			next.n = (uint8_t)(std::min)(4, g_prevY[g_b].n + 1);
			for (int k = 0; k < 8; ++k)
				next.sent[k] = g_prevY[g_b].sent[k];
			next.sentN = g_prevY[g_b].sentN;
			g_prevY[g_b] = next;
		}
		{
			const int side = selfData == g_interfaces.player1.GetData() ? 0 : 1;
			uint8_t now = (uint8_t)(*(const uint16_t*)(GetBbcfBaseAdress() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_InputSides +
				side * BATTLE_INPUT_SIDE_STRIDE) & 0xFF);
			if ((now & 0xF) == 0 || (now & 0xF) > 9)
				now = (uint8_t)((now & 0xF0) | 5);
			g_liveInput[g_b] = m.rawDirections && self.facingLeft ? MirrorDirection(now) : now;
		}
		BotData::FrameMech mech;
		BotData::CaptureMech(mech, selfData, oppData);
		m.FillMech(q, mech);
		// the live character's last attack (jumps, landings, walks skipped): unmeasuredW's step is it > the recording's next attack
		if (g_pressWinLog > 0)
		{
			PwTrack& t = g_pw[g_b];
			++t.tick;
			g_pwTickMin[g_b] = 9; g_pwTickN[g_b] = 0; g_pwPath[g_b] = 0;
			if (t.pendTick >= 0)
			{
				const bool hit = (t.prevHs >= 0 && opp.hitstun > t.prevHs + 1) || opp.hp < t.prevHp;
				if (hit || t.tick - t.pendTick > 30)
				{
					LOG(1, "[PressWin] bot %d press bucket %d %s pred %d age %d %s min %.2f hs %d n %d path %d\n", g_b, t.pendBucket, hit ? "HIT" : "MISS",
						t.pendPred, t.pendAge, t.pendSwitch ? "switch" : "follow", t.pendMin, t.pendHs, t.pendN, t.pendPath);
					t.pendTick = -1;
				}
			}
			if (act && q.selfAction != t.prevAction && !m.IsCommon(q.selfAction) && t.prevHs > 0 &&
				g_lastAttack[g_b] != kNoAction && g_lastAttack[g_b] != q.selfAction && t.pendTick < 0)
			{
				int b = 4;
				const auto it = m.pressWin.find(((uint32_t)g_lastAttack[g_b] << 16) | q.selfAction);
				if (it != m.pressWin.end())
				{
					const int dx = abs(t.prevDx);
					const bool dxIn = dx >= it->second.dxLo && dx <= it->second.dxHi, hsIn = t.prevHs >= it->second.hsLo && t.prevHs <= it->second.hsHi;
					b = dxIn && hsIn ? 0 : hsIn ? 1 : dxIn ? 2 : 3;
				}
				t.pendTick = t.tick; t.pendBucket = b; t.pendPred = t.predBucket; t.pendAge = t.tick - t.predTick;
				t.pendSwitch = t.predSwitch; t.pendMin = t.predMin; t.pendHs = t.prevHs; t.pendN = t.predN; t.pendPath = t.predPath;
			}
			t.prevDx = q.dx; t.prevHs = opp.hitstun; t.prevHp = opp.hp; t.prevAction = q.selfAction;
		}
		if (!m.IsCommon(q.selfAction))
			g_lastAttack[g_b] = q.selfAction;
		g_combo[g_b].Tick(m.StarterAction(q.selfAction, q.ownHelper), opp.hitstun, opp.flags);
		Reflex& rx = g_reflex[g_b];
		{
			rx.sinceBlock = rx.prevSelfStun == 2 && q.selfStun != 2 ? 0 : (std::min)(rx.sinceBlock + 1, 1000);
			// caTopUp: a new block sequence with 50 heat - Counter Assault out of it or not, decided now, at his rate
			// times caTopUp, on top of the recordings' own (the nearest pick rarely holds his rare CA: goal phase 2)
			if (q.selfStun == 2 && rx.prevSelfStun != 2 && rx.sinceBlock > 20)
			{
				rx.blockFrames = 0;
				rx.caPresses = 0;
				rx.caDecided = false;
				rx.caArmed = false;
			}
			else if (q.selfStun == 2)
				++rx.blockFrames;
			// decided once per sequence, on the first frame the bot plays in it (a test window starts on the block)
			if (q.selfStun == 2 && act && !rx.caDecided && g_caTopUp > 0)
			{
				rx.caDecided = true;
				rx.caArmed = q.heat >= 50 && model->caChances > 0 && (Rand() % 10000) < model->caRate * g_caTopUp * 10000;
				if (rx.caArmed)
				{
					rx.caDelay = rx.blockFrames + (model->caDelay.empty() ? 4 : (std::max)(1, (std::min)(30, (int)model->caDelay[Rand() % model->caDelay.size()])));
					LOG(1, "[BotCA] bot %d will Counter Assault at frame %d of this block sequence\n", g_b, rx.caDelay);
				}
			}
			else if (rx.sinceBlock > 20)
				rx.caArmed = false;
			if (q.selfStun == 1)
			{
				if (rx.sinceHit > 8)
				{
					// a new combo on him: Burst out of it or not, decided now (BurstGate)
					rx.comboFrames = 0;
					rx.presses = 0;
					rx.lowStart = -1;
					rx.startHp64 = q.selfHp;
					const int band = q.selfHp < 47 ? 0 : q.selfHp < 94 ? 1 : 2;
					rx.band = band;
					const float rate = g_burstTopUp > 0 ? (band == 0 ? model->burstRate[0] * g_burstTopUp : 0.0f) : model->burstRate[band];
					rx.armed = g_burstHazard <= 0 && g_burstLow <= 0 && g_burstState <= 0 && q.odFull && model->burstChances[band] > 0 && (Rand() % 10000) < rate * 10000;
					// his timing (frames into the combo, gaps included), within the first 45 frames:
					// most of his Bursts come there, and a later one often meets a combo that ended
					rx.delay = model->burstDelay.empty() ? 20 : (std::min)(45, (int)model->burstDelay[Rand() % model->burstDelay.size()]);
					if (g_burstTopUp > 0)
						rx.delay = (std::max)(6, (std::min)(20, rx.delay));
					if (rx.armed && (g_burstGate > 0 || g_burstTopUp > 0))
						LOG(1, "[BotBurst] bot %d will Burst %d frames into this combo (life %d)\n", g_b, rx.delay, self.hp);
				}
				rx.sinceHit = 0;
				// burstLow: counted from the frame his life first went under ~3000 in this combo (a combo
				// that started higher counts: that is when players Burst, as the life drops)
				if (q.selfHp < 47 && q.odFull && rx.lowStart < 0)
					rx.lowStart = rx.comboFrames;
				if (act && g_burstState > 0 && q.odFull && !rx.armed)
				{
					const float h = model->burstState[Model::LifeBand(q.selfHp)][Model::DamageBand(rx.startHp64 - (int)q.selfHp)] * g_burstState;
					if ((Rand() % 100000) < h * 100000)
					{
						rx.armed = true;
						rx.delay = rx.comboFrames;
						rx.presses = 0;
						LOG(1, "[BotBurst] bot %d will Burst now (state), %d frames into the combo (life %d)\n", g_b, rx.comboFrames, self.hp);
					}
				}
				const bool lowMode = g_burstHazard <= 0 && g_burstLow > 0;
				const float hazardScale = g_burstHazard > 0 ? g_burstHazard : (lowMode && rx.lowStart >= 0 ? g_burstLow : 0.0f);
				// only while playing: a Burst decided while watching (a test window's lead-in) would be
				// pressed the moment the bot takes over
				if (act && hazardScale > 0 && q.odFull && !rx.armed)
				{
					// his hazard now: Burst on this frame of the combo or not
					const int band = rx.band;
					const int k = lowMode ? rx.comboFrames - rx.lowStart : rx.comboFrames;
					const std::vector<float>& table = lowMode ? model->burstLowHazard : model->burstHazard[band];
					const float h = k < 0 || k >= (int)table.size() ? 0.0f : table[k] * hazardScale;
					if ((Rand() % 100000) < h * 100000)
					{
						rx.armed = true;
						rx.delay = rx.comboFrames;
						rx.presses = 0;
						LOG(1, "[BotBurst] bot %d will Burst now, %d frames into the combo (life %d)\n", g_b, rx.comboFrames, self.hp);
					}
				}
			}
			else
				rx.sinceHit = (std::min)(rx.sinceHit + 1, 1000);
			if (rx.sinceHit <= 8)
				++rx.comboFrames;   // every frame of the combo, gaps included (as burstDelay counts)
			if (q.oppAction != rx.punishing)
				rx.punishing = 0xFFFF;
			rx.prevSelfStun = q.selfStun;
		}
		q.odOn = g_odSelf[g_b].Tick(self.action, self.overdrive);
		g_liveOdAge[g_b] = q.odOn ? (std::min)(255, g_odSelf[g_b].age / 4) : 0;
		g_liveOdLeft[g_b] = q.odOn ? (std::min)(255, (std::max)(0, (int)OdTimeLeft(selfData)) / 2) : 0;
		q.oppOdOn = g_odOpp[g_b].Tick(opp.action, opp.overdrive);
		q.starter = g_combo[g_b].starter;
		q.startStun = g_combo[g_b].stun;
		q.startCounter = g_combo[g_b].counter;
		{
			Trace& tr = g_trace[g_b];
			tr = Trace();
			tr.starter = q.starter == kNoAction ? 0 : m.HashOfId(q.starter);
			tr.counter = (q.startCounter & 2) ? 2 : (q.startCounter & 1);
			tr.odOn = q.odOn;
			tr.astral = q.astral;
			const int sign = self.facingLeft ? -1 : 1;
			tr.oppHelpers = ext.oppHelperCount;
			if (ext.opp[0].action)
			{
				tr.oppHelper = ext.opp[0].action;
				tr.oppHelperDx = (ext.opp[0].x - self.x / 100) * sign;
				tr.oppHelperDy = ext.opp[0].y - self.y / 100;
				tr.oppHelperLive = ext.opp[0].flags & 1;
			}
			tr.ownHelpers = ext.selfHelperCount;
			if (ext.self[0].action)
			{
				tr.ownHelper = ext.self[0].action;
				tr.ownHelperDx = (ext.self[0].x - opp.x / 100) * sign;
				tr.ownHelperDy = ext.self[0].y - opp.y / 100;
			}
			for (int k = 0; k < BotData::kMechGauges; ++k)
				tr.gauge[k] = mech.value[k];
			if (objs.self[0].action)
			{
				tr.ownObj = objs.self[0].action;
				tr.ownObjDx = (objs.self[0].x - opp.x / 100) * sign;
				tr.ownObjFlags = objs.self[0].flags;
				tr.ownObjHp = objs.self[0].hp;
			}
		}
		uint16_t planAction = kNoAction;
		q.selfTime = g_selfClock[g_b].Tick(q.selfAction);
		q.oppTime = g_oppClock[g_b].Tick(q.oppAction);
		q.ownObjTime = (uint8_t)(std::min)(255, (int)g_objClock[g_b].Tick(q.ownHelper));
		const int selfHashTime = g_selfHashClock[g_b].Tick(self.action);
		const int oppHashTime = g_oppHashClock[g_b].Tick(opp.action);

		const float mode = g_useNet >= 0 ? g_useNet : (model->net && model->net->hasPlan && !model->cases.empty() ? 2.0f : 0.0f);
		if (mode > 0 && model->net)
		{
			// The network reads every frame (acting or only watching) and, when acting, gives
			// the next input directly.
			BotNet::Frame frame;
			frame.self = self;
			frame.opp = opp;
			frame.ext = ext;
			frame.mech = mech;
			frame.obj = objs;
			frame.combo = comboNow;
			frame.objMore = objMore;
			frame.victim = victim;
			frame.selfTime = selfHashTime;
			frame.oppTime = oppHashTime;
			const int side = selfData == g_interfaces.player1.GetData() ? 0 : 1;
			frame.input = (uint8_t)(*(const uint16_t*)(GetBbcfBaseAdress() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_InputSides +
				side * BATTLE_INPUT_SIDE_STRIDE) & 0xFF);
			uint8_t next = 5;
			const bool hybrid = mode > 1.5f && !model->cases.empty();
			const double netStart = NowMs();
			BotNet::Step(*model->net, g_netState[g_b], frame, act ? &next : nullptr, g_rng, g_netTempDir, g_netTempBtn, g_netTempPlan * g_variety[g_b], g_netTempPlanCombo, g_netTempInputCombo);
			g_perf[g_b].netMs = NowMs() - netStart;
			if (g_obsLog > 0)
				ObsLog(frame, act, q);
			if (!hybrid)
			{
				pickCost = 0;
				switched = false;
				return act ? next : -1;
			}
			// The network's plan, as an action of the recordings (kNoAction: no plan, or a move
			// the recordings do not have).
			const BotNet::Model& net = *model->net;
			if (act && net.hasPlan && g_netState[g_b].plan > 0 && g_netState[g_b].plan < net.actions - 1 && g_planPenalty > 0)
				planAction = m.IdOf(net.actionHash[g_netState[g_b].plan]);
		}

		const CaseStore& cases = model->cases;
		g_ageModel = model.get();
		int pick = -1;
		pickCost = 0;
		switched = false;
		if (g_sinceFresh > 0 && oppData)
		{
			const bool seenHit = g_seenOppHp[g_b] >= 0 && ((int)oppData->currentHP < g_seenOppHp[g_b] || (int)oppData->hitstun > g_seenOppHs[g_b] + 1);
			g_sinceHit[g_b] = q.starter == kNoAction ? 255 : seenHit ? 0 : (std::min)(254, g_sinceHit[g_b] + 1);
			g_seenOppHp[g_b] = (int)oppData->currentHP;
			g_seenOppHs[g_b] = (int)oppData->hitstun;
		}
		if (!act)
		{
			g_snaps[g_b][g_snapCount[g_b] % kHistory] = { q.selfAction, q.oppAction, q.dx };
			// the directions the seat used while the bot only watches (a test before its window, a takeover): reqMotion
			// then knows a motion already begun (Kam's mark 5: taken over mid 214B, the bot finished it as a back jump)
			{
				PrevY& h = g_prevY[g_b];
				for (int k = 7; k > 0; --k)
					h.sent[k] = h.sent[k - 1];
				h.sent[0] = (uint8_t)(g_liveInput[g_b] & 0x0F);
				h.sentN = (uint8_t)(std::min)(8, h.sentN + 1);
			}
			++g_snapCount[g_b];
			g_follow[g_b] = -1;
			g_commitLeft[g_b] = 0;
			return -1;
		}

		if (g_teacherOn > 0)
		{
			Teacher& t = g_teacherState[g_b];
			const bool fresh = q.starter != kNoAction && q.starter != t.prevStarter;
			t.prevStarter = q.starter;
			if (t.following)
			{
				const int f = g_follow[g_b];
				if (q.starter != kNoAction && f >= 0 && f + 1 < (int)cases.size() && !cases[f].last && cases[f + 1].starter == t.starter)
				{
					g_follow[g_b] = f + 1;
					pickCost = 0;
					switched = false;
					int at = f + 1;
					uint8_t in = cases[at].nextInput;
					if (model->rawDirections && self.facingLeft)
						in = MirrorDirection(in);
					return in;
				}
				t.following = false;
			}
			else if (fresh && !t.used)
			{
				// his combos from this opener, closest first; the run's own one of them
				std::vector<std::pair<float, int>> cand;
				const auto starts = model->comboStarts.find(q.starter);   // his combos by opener (confirmPool's list)
				if (starts != model->comboStarts.end())
					for (uint32_t s : starts->second)
						cand.emplace_back(Cost(cases[s], q) + Context(cases, (int)s, q), (int)s);
				t.used = true;
				if (!cand.empty())
				{
					std::sort(cand.begin(), cand.end());
					const int s = cand[(size_t)t.pick % (std::min)(cand.size(), (size_t)(std::max)(1.0f, g_teacherRoutes))].second;
					t.following = true;
					t.starter = cases[s].starter;
					g_follow[g_b] = s;
					g_commitLeft[g_b] = 0;
					pickCost = cand.front().first;
					switched = true;
					LOG(1, "[BotTeacher] bot %d follows his combo at case %d (%zu with this opener, run %d)\n", g_b, s, cand.size(), t.pick);
					uint8_t in = cases[s].nextInput;
					if (model->rawDirections && self.facingLeft)
						in = MirrorDirection(in);
					return in;
				}
			}
		}

		// Extra cost of a recorded frame whose recording does not go on to the planned move.
		auto offPlan = [&](int i) -> float {
			return planAction == kNoAction || cases[i].next == planAction ? 0.0f : g_planPenalty;
		};

		// Keep following the recording while it still describes what is happening now (the
		// situation alone: the recorded opponent's past cannot match a live one for long).
		float followCost = -1;   // full cost of the next recorded frame, -1 = nothing to follow
		bool dropResync = false;   // the search below is only for dropTry: with no option inside the gate, keep following (mark 48)
		bool resyncEntry = false;   // entryResync: the followed recording is off the live spacing at the combo's start
		Perf& why = g_perf[g_b];
		if (g_follow[g_b] < 0)
			++why.notFollowing;
		else if (g_follow[g_b] + 1 >= (int)cases.size() || cases[g_follow[g_b]].last)
			++why.ended;
		int followAt = g_follow[g_b] + 1;
		// timeResync (2026-11-29, Kam's mark 46: the bot's dash started a frame after the recording's, the 6C was pressed at
		// the recording's index - dash frame 14 instead of 15 - and came out as 6C, not Dash 6C): in the same move as the
		// live one but up to this many frames apart in it, follow the frame of that move the live character is on. 0 = off.
		if (g_timeResyncFollow > 0 && g_follow[g_b] >= 0 && followAt < (int)cases.size() && !cases[followAt - 1].last &&
			cases[followAt].selfAction == q.selfAction)
		{
			const int d = (int)cases[followAt].selfTime - (int)q.selfTime;   // + = the recording is further into the move
			const int to = followAt - d;
			if (d != 0 && abs(d) <= (int)g_timeResyncFollow && to > 0 && to < (int)cases.size() && cases[to].selfAction == q.selfAction &&
				cases[to].selfTime == q.selfTime && (d > 0 ? cases[followAt].run >= d : cases[to].run >= -d))
			{
				followAt = to;
				++g_timeResyncs[g_b];
			}
		}
		// A punish chance he takes: his own punishes of this move are the candidates.
		if (g_punishPool > 0 && q.selfStun == 0 && q.oppStun == 0 && rx.sinceBlock <= 3 && rx.punishing == 0xFFFF && m.Punishable(q.oppAction))
		{
			// punishEdge (2026-12-09, Kam's 12-03 mark 5: his 6 punishes of Jin's blocked DP were from 274-290 px, the live one
			// 342 px - the 40 px reach left out all of them, and the bot jumped): a punish of his recorded nearer still counts
			// when, coming in the same way, its first hit lands within the spacing that move is known to hit from
			// (hitReach). Farther punishes than the live spacing are covered by punishReach alone.
			auto punishReaches = [&](uint32_t start) -> bool {
				if (g_punishEdge <= 0 || abs((int)q.dx) <= abs((int)cases[start].dx))
					return false;
				for (int k = 0; k < 60 && start + k + 1 < cases.size() && cases[start + k + 1].run >= k + 1; ++k)
				{
					const size_t i = start + k;
					if (i + 1 < m.oppHitstun.size() && m.oppHitstun[i + 1] > m.oppHitstun[i] + 1)
					{
						const auto it = m.hitReach.find(cases[i + 1].selfAction);
						const int liveHitDx = abs((int)cases[i].dx) + abs((int)q.dx) - abs((int)cases[start].dx);
						return it != m.hitReach.end() && liveHitDx <= it->second;
					}
				}
				return false;
			};
			float best = 1e30f;
			int nSame = 0, nReach = 0, dxMin = 1 << 30, dxMax = -(1 << 30);
			for (uint32_t start : m.punishStarts)
			{
				if (cases[start].oppAction != q.oppAction)
					continue;
				++nSame; dxMin = (std::min)(dxMin, abs((int)cases[start].dx)); dxMax = (std::max)(dxMax, abs((int)cases[start].dx));
				if (g_punishReach > 0 && abs((int)cases[start].dx - (int)q.dx) > (int)(g_punishReach * 10) && !punishReaches(start))
					continue;
				++nReach;
				for (int d = 0; d <= 3 && start + d < cases.size(); ++d)
				{
					const int i = (int)start + d;
					if (d && !cases[i].run)
						break;
					const float c = Cost(cases[i], q) + Context(cases, i, q);
					if (c < best)
					{
						best = c;
						pick = i;
					}
				}
			}
			// as often as he punishes this move: decided once per chance
			rx.punishing = q.oppAction;
			const int roll = (int)(Rand() % 100);
			if (g_debugFollow > 0)
				LOG(1, "[BotRuntime] punishChance bot %d: %s, rate %d, roll %d, %d recorded punishes (|dx| %d-%d), %d within reach of live %d\n", g_b, m.NameOf(q.oppAction), (int)m.punishable[q.oppAction], roll, nSame, nSame ? dxMin : 0, nSame ? dxMax : 0, nReach, abs((int)q.dx));
			if (pick >= 0 && roll >= m.punishable[q.oppAction])
				pick = -1;
			if (pick >= 0)
			{
				pickCost = best;
				switched = true;
				if (g_punishHold > 0)
					g_commitLeft[g_b] = (int)g_punishHold;
				if (g_debugFollow > 0)
					LOG(1, "[BotRuntime] punishPool bot %d: punish of %s picked (case %d, cost %.1f, hold %d)\n", g_b, m.NameOf(q.oppAction), pick, best, (int)g_punishHold);
			}
		}
		// The recording is about to start a move of his own (not walking, jumping or guarding)
		// while its opponent was doing something else than the live one, and one of the two
		// was a move of the opponent's own: he was answering what the recorded opponent did (a
		// throw tech, an anti-air, a punish), and pressed here it answers nothing. Followed, it
		// gave back throws from 3.5x throw range (the recording: a tech of Ragna's throw; live:
		// Ragna standing still) and anti-airs into nothing (notes on a watched fight, 2026-11-19). Such a
		// frame is searched instead, where the opponent's move counts. Measured live (versus
		// against a Ragna bot, 3 sessions each): mean combo 1034 -> 1175 on one Carl bot, 1372
		// -> 1411 on another; rounds unchanged.
		// A projectile coming at him that the recording does not have (g_threatBreak): once per
		// projectile, the frame it comes in range - searching again on every frame it stays
		// would bring back the toggling the commit is there to stop.
		const bool threatened = g_threatBreak > 0 && q.starter == kNoAction && Threatened(q);
		const bool threatOnset = threatened && !g_threatSeen[g_b];
		g_threatSeen[g_b] = threatened;
		auto threatElsewhere = [&](int at) { return threatOnset && !Threatened(cases[at]); };
		// decayGate / counterGate: the recorded route was timed for more hitstun than the live combo gives
		auto routeUnfit = [&](int at) {
			if (q.starter == kNoAction || at < 0 || at >= (int)cases.size())
				return false;
			const Case& c = cases[at];
			if (g_decayBracket > 0)
			{
				// decayBracket (2026-12-04): the game cuts hitstun in steps by the opponent's combo time (2 frames from 120,
				// 5 from 300, 10 from 480). Unfit only when, within the next decayBracket frames, the live combo is in a
				// harsher step than the recording - a live combo of 700 on a recording of 500 gives the same hitstun.
				auto decayOf = [](int t) { return t >= 480 ? 10 : t >= 300 ? 5 : t >= 120 ? 2 : 0; };
				const int lt = (int)q.oppComboTime4 * 4, rt = (int)c.oppComboTime4 * 4;
				if (lt > rt)
					for (int k = 0; k <= (int)g_decayBracket; k += 4)
						if (decayOf(lt + k) > decayOf(rt + k))
							return true;
			}
			else if (g_decayGate > 0 && (int)q.oppComboTime4 - (int)c.oppComboTime4 > (int)g_decayGate)
				return true;
			if (g_counterGate > 0 && (c.startCounter & 1) && !(q.startCounter & 1))
				return true;
			return false;
		};
		if (oppData)
		{
			const bool liveHit = (int)oppData->currentHP < g_prevOppHp[g_b] || (int)oppData->hitstun > g_prevOppHs[g_b] + 1;
			if (g_sinceFresh <= 0)
				g_sinceHit[g_b] = q.starter == kNoAction ? 255 : liveHit ? 0 : (std::min)(254, g_sinceHit[g_b] + 1);
		}
		// the live gatling chain: ground normals since the last non-normal action
		if (m.IsGroundNormal(q.selfAction))
		{
			if (std::find(g_chainUsed[g_b].begin(), g_chainUsed[g_b].end(), q.selfAction) == g_chainUsed[g_b].end())
				g_chainUsed[g_b].push_back(q.selfAction);
		}
		else
			g_chainUsed[g_b].clear();
		const bool anyReq = g_reqChain > 0 || g_reqObjectState > 0 || g_reqSinceHit > 0 || g_reqGauge > 0 || g_reqWall > 0 || g_reqHitstun > 0 || g_reqReaction > 0 || g_reqObject > 0 || g_reqReentry > 0 || g_reqDxRate > 0 || g_reqMotion > 0 || g_burstCut > 0 || g_reqOppBurst > 0 || g_reqWallUse > 0 || g_reqHitMargin > 0 || g_decayStep > 0 || g_reqPhase > 0 || g_reqMoveStart > 0;
		const int liveOppHitstun = oppData ? (int)oppData->hitstun : 0;
		const int liveOppComboTime = oppData ? (int)oppData->comboTime : 0;
		const uint8_t liveOppBurst = oppData && oppData->overdriveMeter >= 100000 ? 1 : 0;
		// a press coming up whose motion its recording has already begun, the directions before it not the ones the bot
		// sent (reqMotion; motionHard applies it even when the spacing filter of the search falls back)
		// the move the recording goes into within 8 frames is a special (motionHard 2: only then the motion matters)
		auto leadsToSpecial = [&](int at) -> bool {
			for (int k = 1; k < 8 && at + k < (int)cases.size() && cases[at + k].run >= k; ++k)
			{
				const uint16_t a = cases[at + k].selfAction;
				// any special within 8 frames (his Strike_Air shows a frame of j.C before the motion completes it)
				if (a != cases[at].selfAction && a < m.specialAction.size() && m.specialAction[a])
					return true;
			}
			// motionHard 3 (mark 31, 2026-12-01): the move the coming press brings out, however late - Relius's Ignis
			// follow-up is input during Strike_Air and comes out after its hitstop, 18 frames on
			if (g_motionHard >= 3)
			{
				int press = -1;
				for (int j = at; j < at + 8 && j < (int)cases.size() && (j == at || cases[j].run >= 1) && press < 0; ++j)
					if (cases[j].nextInput & 0xF0)
						press = j;
				for (int j = press + 1; press >= 0 && j < press + 24 && j < (int)cases.size() && cases[j].run >= 1; ++j)
					if (cases[j].selfAction != cases[j - 1].selfAction)
						return cases[j].selfAction < m.specialAction.size() && m.specialAction[cases[j].selfAction];
			}
			return false;
		};
		auto motionFail = [&](int at) -> bool {
			if (g_reqMotion <= 0 || g_prevY[g_b].sentN < 6 || at < 0 || at >= (int)cases.size())
				return false;
			// a press coming up whose motion the recording has already begun: the directions before this frame
			// (two different ones at least - holding one is no motion) must be the ones the bot sent
			bool press = false;
			for (int j = at; j < at + 8 && j < (int)cases.size() && (j == at || cases[j].run >= 1) && !press; ++j)
				press = (cases[j].nextInput & 0xF0) != 0;
			if (press)
			{
				uint8_t first = 0;
				bool motion = false;
				int len = 0;
				for (int k = 1; k <= 6 && at - k >= 0 && cases[at - k + 1].run >= 1; ++k, ++len)
				{
					const uint8_t d = cases[at - k].nextInput & 0x0F;
					if (d == 5 || d == 0)
						break;
					if (!first)
						first = d;
					else if (d != first)
						motion = true;
				}
				// the bot presses up to a few frames ahead of the case it is on: the best of shifts 0..3
				int differ = len;
				for (int sh = 0; sh <= 3 && motion; ++sh)
				{
					int dif = 0;
					for (int k = 1; k <= len; ++k)
					{
						const int i = at - k + sh;
						if (i >= (int)cases.size() || (cases[i].nextInput & 0x0F) != g_prevY[g_b].sent[k - 1])
							++dif;
					}
					differ = (std::min)(differ, dif);
				}
				if (motion && differ >= (int)g_reqMotion)
					return true;
				// reqMotionStray (2026-12-12, item 4: 15 of the 142 bot-only drops of the final rescore were a special coming out
				// where the recording pressed a normal - Relius 214 + C -> Act_IG_SpThrow for his 6C, Bullet 2..2+B -> Lightning_Shot_B
				// for 5B): the bot's own last 8 directions hold a motion (two different non-neutral ones with a down among them, or
				// two separate downs) that the recording's do not, and its press brings out a normal - the game would read a special
				if (g_reqMotionStray > 0 && !motion && !leadsToSpecial(at))
				{
					auto hasMotion = [](const uint8_t* d, int n) {
						bool down = false, other = false; int downRuns = 0; bool inDown = false; uint8_t firstDir = 0;
						for (int k = 0; k < n; ++k)
						{
							const uint8_t x = d[k];
							const bool isDown = x == 1 || x == 2 || x == 3;
							if (isDown) { down = true; if (!inDown) ++downRuns; }
							inDown = isDown;
							if (x != 5 && x != 0) { if (!firstDir) firstDir = x; else if (x != firstDir) other = true; }
						}
						return (down && other) || downRuns >= 2;
					};
					const int n = (std::min)(8, (int)g_prevY[g_b].sentN);
					uint8_t rec[8] = {};
					int rn = 0;
					for (int k = 1; k <= n && at - k >= 0 && cases[at - k + 1].run >= 1; ++k)
						rec[rn++] = cases[at - k].nextInput & 0x0F;
					if (rn == n && hasMotion(g_prevY[g_b].sent, n) && !hasMotion(rec, rn))
					{
						++g_motionStrays[g_b];
						return true;
					}
				}
			}
			return false;
		};
		auto hitMarginFail = [&](int at) -> bool {
			// reqHitMargin (2026-11-29, Kam's mark 37 and his rule "never an option that works in the recording but not live"):
			// the recording's next hit lands after its opponent's hitstun ran down by D; live, the opponent has to have more
			// than D left too (Litchi's 3C: recorded 23 -> hit with 3 left, live 19 - blocked).
			// decayStep (2026-12-04, Kam's 12-03 marks 4 and 17): the game cuts the hitstun every hit gives in steps by the
			// opponent's combo time - 2 frames from 120, 5 from 300, 10 from 480 (12-03 fight logs: Ragna's j.D 22/20/17/12,
			// 5C 19/17/14, 5B 17/15/12). A recorded hit given less decay than the live combo will have at that hit gives that
			// much less hitstun live, so the recorded hit after it, landed with M frames left, needs M > that difference.
			// Checked over the recording's next decayStep frames (mark 4: play_guy's j.D at combo time ~470 gave 17, the
			// bot's at 484 gave 12 and its Nightmare Edge, timed for 17, missed).
			if (!(q.oppStun == 1 && at >= 0 && at < (int)m.oppHitstun.size() && at < (int)cases.size()))
				return false;
			auto decayOf = [](int t) { return t >= 480 ? 10 : t >= 300 ? 5 : t >= 120 ? 2 : 0; };
			const int recT0 = (int)cases[at].oppComboTime4 * 4;
			const bool decayOn = g_decayStep > 0 && liveOppComboTime > 0 && recT0 > 0;
			const int horizon = decayOn ? (std::max)(40, (int)g_decayStep) : 40;
			int lastHit = -1;
			if (g_debugFollow >= 3)
				LOG(1, "[BotRuntime] decayEnter bot %d case %d: decayOn %d live time %d rec time %d live hs %d rec hs %d\n", g_b, at, (int)decayOn, liveOppComboTime, recT0, liveOppHitstun, (int)m.oppHitstun[at]);
			for (int k = 1; k < horizon && at + k < (int)cases.size() && cases[at + k].run >= k; ++k)
			{
				const int j = at + k;
				const bool hit = cases[j].oppHp < cases[j - 1].oppHp || m.oppHitstun[j] > m.oppHitstun[j - 1] + 1;
				if (m.oppHitstun[j - 1] == 0 && !hit)
					break;   // the recorded opponent got out first: no combo hit to check
				if (!hit)
					continue;
				if (lastHit < 0)
				{
					const int ranDown = (int)m.oppHitstun[at] - (int)m.oppHitstun[j - 1];
					// hitstopPhase (2026-12-09, Kam's 12-03 mark 13): the hitstun only runs down after the hitstop. The live 5C hit 3
					// frames before the recorded one, so its hitstop ended 3 frames sooner too - with 19 + 9 frozen frames of stun
					// left against the recording's 21 + 12, the recorded 6C (4 frames to spare) was blocked. The frames still frozen
					// (live: the hitstop counter, = the frames ahead that keep the same hitstun; recorded: those frames counted)
					// go into the stun left on both sides.
					int liveStun = liveOppHitstun;
					if (g_hitstopPhase > 0 && oppData)
					{
						int recFrozen = 0;
						for (int f = 1; at + f < (int)cases.size() && at + f < (int)m.oppHitstun.size() && cases[at + f].run >= f && f < 40 &&
							m.oppHitstun[at + f] == m.oppHitstun[at] && cases[at + f].oppHp == cases[at].oppHp; ++f)
							recFrozen = f;
						liveStun += (int)oppData->hitstop - recFrozen;
					}
					if (g_reqHitMargin > 0 && liveStun - ranDown < 1 - (int)g_reqHitMargin + 1 && m.oppHitstun[j - 1] > 0)
						return true;
					if (!decayOn)
						return false;
				}
				else
				{
					const int dk = lastHit - at;
					const int diff = decayOf(liveOppComboTime + dk) - decayOf(recT0 + dk);
					if (g_debugFollow >= 3)
						LOG(1, "[BotRuntime] decayCheck bot %d case %d: live time %d rec time %d, hit +%d, next hit +%d margin %d, decay diff %d\n", g_b, at, liveOppComboTime, recT0, dk, j - at, (int)m.oppHitstun[j - 1], diff);
					if (diff > 0 && (int)m.oppHitstun[j - 1] - diff < 1)
						return true;
				}
				lastHit = j;
			}
			return false;
		};
		auto reqFail = [&](int at, int relax = 0) -> bool {
			if (!anyReq || q.starter == kNoAction || at < 0 || at >= (int)cases.size())
				return false;
			const Case& c = cases[at];
			int* fails = g_reqFails[g_b];
			if (g_reqWall > 0)
			{
				const int cap = (int)(g_reqWallCap * 10);
				auto ahead = [cap](const Case& k) { const int d = kWall - (k.selfX + k.dx); return d < 0 ? 0 : d > cap ? cap : d; };
				if (abs(ahead(c) - ahead(q)) > (int)(g_reqWall * 10))
					return ++fails[0], true;
			}
			if (relax < 2 && g_reqHitstun > 0 && at < (int)m.oppHitstun.size() && liveOppHitstun < (int)m.oppHitstun[at] - (int)g_reqHitstun)
				return ++fails[1], true;
			// reqMoveStart (mark 37 again: a frame 3 frames into his 3C matched the live spacing because Litchi slides forward
			// in it, but the bot was still in its 2B and started the 3C fresh from 191 px - his began from 117): a recorded attack
			// other than the live move is only taken at its start (up to this many frames in)
			if (g_reqMoveStart > 0 && g_reqMoveStart < 2 && c.selfAction != q.selfAction && !m.IsCommon(c.selfAction) && c.selfTime > (int)g_reqMoveStart)
				return ++fails[1], true;
			// reqPhase (2026-12-04, Kam's 12-03 marks 1, 10, 13, 24): in a combo, a frame of the live move's own action is only
			// joined within this many frames of the live move's frame (mark 10: the recording was 3 frames into MidAssault,
			// the bot's own 13 - its follow-up came 10 frames late; mark 24: 2 frames off in 5B, the cancel landed on the
			// contact frame), and another attack only at its start (mark 1: joined 8 frames into a j.D the bot then started
			// fresh). Common actions (walks, landings, dashes' recovery) are not attacks and are left alone.
			if (g_reqPhase > 0 && q.oppStun == 1 && !m.IsCommon(c.selfAction))
			{
				if (c.selfAction == q.selfAction ? abs((int)c.selfTime - (int)q.selfTime) > (int)g_reqPhase : (int)c.selfTime > (int)g_reqPhase)
					return ++fails[1], true;
			}
			// reqMoveStart 2: joined partway through another attack, the spacing that counts is the one its move started from
			// (the bot will start that move from here) - beyond the widened gate it is a hit that cannot reach
			if (g_reqMoveStart >= 2 && c.selfAction != q.selfAction && !m.IsCommon(c.selfAction) && c.selfTime > 0 &&
				at - (int)c.selfTime >= 0 && cases[at].run >= (int)c.selfTime)
			{
				const Case& st = cases[at - (int)c.selfTime];
				const int tolS = (int)(g_comboGateTol * 10) * (1 << (int)g_gateWiden);
				if (abs(st.dx - q.dx) > tolS)
					return ++fails[1], true;
			}
			if ((g_reqHitMargin > 0 || g_decayStep > 0) && hitMarginFail(at))
				return ++fails[1], true;
			if (relax < 1 && g_reqSinceHit > 0 && g_sinceHit[g_b] < 255 && (size_t)at < m.sinceHit.size() && m.sinceHit[at] < 255 &&
				abs((int)m.sinceHit[at] - g_sinceHit[g_b]) > (int)g_reqSinceHit)
			{
				// stepEdges 2: later into the hit than his recording by no more than his next input was measured to
				// come late and still work (the same as a live hit giving less hitstun than his)
				int late = g_sinceHit[g_b] - (int)m.sinceHit[at];
				// the live move hit sooner than his (mark 21: 5C connected at 336 px while his, nearer, was 4 frames from
				// its hit): his inputs from here come that many frames later after the live hit than after his
				// (the move's first hit only: a later hit of the same move comes at its own frame - mark 2's DP, 2 hits apart)
				bool firstHit = true;
				for (int k = 0; k < 60 && at - k >= 0 && cases[at - k].selfAction == c.selfAction && (k == 0 || cases[at - k + 1].run >= 1); ++k)
					if ((size_t)(at - k) < m.sinceHit.size() && m.sinceHit[at - k] == 0)
						firstHit = false;
				if (((int)g_stepEdges & 2) && late < 0 && firstHit)
					for (int k = 1; k < 16 && at + k < (int)cases.size() && cases[at + k].run >= k && cases[at + k].selfAction == c.selfAction; ++k)
						if (m.sinceHit[at + k] == 0)
						{
							late = g_sinceHit[g_b] + k;
							break;
						}
				bool ok = false;
				// stepEdges 64 (2026-12-09, Kam's 12-03 mark 2, "the edge of hitstun each hit works at"): the live hit is more
				// recent than his at this point of the move (the DP's later hits connected: live 2 frames ago, his 13), so
				// the opponent has more hitstun left at each of his next inputs than he had - the safe side of the hitstun edge
				if (((int)g_stepEdges & 64) && late < 0)
					ok = true;
				if (((int)g_stepEdges & 2) && late > 0)
				{
					const uint16_t nx = NextMoveOf(cases, (size_t)at, m);
					const int edge = nx != kNoAction ? m.StepLate(c.selfAction, nx, q.oppY > 0 ? 1 : 0) : -1;
					ok = late <= (edge >= 0 ? edge : (int)g_reqSinceHit);   // a step never measured: the usual tolerance
				}
				if (!ok)
					return ++fails[12], true;
			}
			if (relax < 2 && g_reqDxRate > 0 && g_prevY[g_b].n >= 4 && at >= 3 && c.run >= 3)
			{
				// how fast the two close in or part (the last 3 frames, 0.1 px): the same spacing on the way apart
				// is not the spacing the recorded move connected at
				const int live = q.dx - g_prevY[g_b].dx[3], rec = c.dx - cases[at - 3].dx;
				if (abs(live - rec) > (int)(g_reqDxRate * 10))
					return ++fails[7], true;
			}
			if (g_reqWallUse > 0 && (size_t)at < m.wallUse.size() && m.wallUse[at] &&
				kWall - (q.selfX + q.dx) > kWall - (c.selfX + c.dx) + (int)(g_reqWallUse * 10))
				return ++fails[11], true;   // the route needs a wall the live fight is too far from
			if (g_burstCut > 0 && (size_t)at < m.burstCut.size() && m.burstCut[at])
				return ++fails[9], true;
			if (g_reqOppBurst > 0 && (size_t)at < m.oppBurst.size() && m.oppBurst[at] != liveOppBurst)
				return ++fails[10], true;
			if (relax < 2 && motionFail(at))
				return ++fails[8], true;
			if (g_reqReaction > 0 && q.oppStun == 1 && (g_reactClass > 0 ? m.ReactOf(c.oppAction) != m.ReactOf(q.oppAction) : c.oppAction != q.oppAction))
				return ++fails[2], true;
			if (g_reqObjectState > 0)
			{
				// own helper's x from the character: its x from the opponent (10 px) plus the distance (0.1 px -> 10 px)
				auto state = [](const Case& k) {
					if (k.ownHelper == kNoAction)
						return 0;
					const int fromSelf = abs((int)k.ownHelperOx + k.dx / 100);
					return fromSelf <= 6 ? 1 : 2;
				};
				if (state(c) != state(q))
					return ++fails[3], true;
			}
			if (g_reqObject > 0 && c.ownHelper != q.ownHelper)
				return ++fails[3], true;
			if (g_reqGauge > 0)
			{
				int minHeat = c.heat;
				bool odStart = false;
				for (int k = 1; k < 150 && at + k < (int)cases.size() && cases[at + k].run >= k && cases[at + k].starter != kNoAction; ++k)
				{
					minHeat = (std::min)(minHeat, (int)cases[at + k].heat);
					odStart |= cases[at + k].odOn && !cases[at + k - 1].odOn;
				}
				if ((int)q.heat - (int)c.heat + minHeat < 0)
					return ++fails[4], true;   // it spends heat the live fight does not have
				if (odStart && !q.odOn && !q.odFull)
					return ++fails[5], true;   // it starts an Overdrive the live gauge cannot
			}
			if (g_reqChain > 0 && m.ChainOnce(c.next) && c.next != q.selfAction &&
				std::find(g_chainUsed[g_b].begin(), g_chainUsed[g_b].end(), c.next) != g_chainUsed[g_b].end())
				return ++fails[13], true;   // its next normal was already used in this chain: the game will not cancel into it
			if (g_reqReentry > 0)
			{
				const int seg = m.SegmentOf(at);
				const auto it = g_comboSegs[g_b].find(seg);
				if (it != g_comboSegs[g_b].end() && at >= it->second.first && at <= it->second.second && at != g_follow[g_b] + 1)
					return ++fails[6], true;
			}
			return false;
		};
		auto reactsElsewhere = [&](int at) {
			if (g_reactGuard <= 0 || q.starter != kNoAction || q.oppAction >= (uint16_t)(kNoAction - 1))
				return false;
			const Case& c = cases[at];
			if (c.oppAction == q.oppAction || (m.IsCommon(c.oppAction) && m.IsCommon(q.oppAction)))
				return false;
			// guardHold: he leaves guard here, but his opponent was not doing the live attack
			if (g_guardHold > 0 && m.IsGuard(c.selfAction) && !m.IsCommon(q.oppAction) && (g_guardHold < 2 || m.IsCommon(c.oppAction)))
				for (int d = 1; d <= 2; ++d)
				{
					if (cases[at + d - 1].last || at + d >= (int)cases.size())
						break;
					const uint16_t a = cases[at + d].selfAction;
					if (a != c.selfAction)
					{
						if (!m.IsGuard(a))
							return true;
						break;
					}
				}
			// his input on this frame shows as a new action one or two frames later
			for (int d = 1; d <= 2; ++d)
			{
				if (cases[at + d - 1].last || at + d >= (int)cases.size())
					break;
				const uint16_t a = cases[at + d].selfAction;
				if (a != c.selfAction)
					return !m.IsCommon(a);
			}
			return false;
		};
		// The envelope guard: his combo just began and the recording followed is in one of his measured
		// combos from this move that does not work from here: the best one that does instead.
		if (pick < 0 && (g_envelopeGuard > 0 || g_lateGuard > 0) && q.starter != kNoAction && g_combo[g_b].age <= 1 && !m.envelopes.empty())
		{
			const int f = g_follow[g_b];
			if (f >= 0 && f + 1 < (int)cases.size() && !cases[f].last && cases[f + 1].starter == q.starter)
			{
				int r = f + 1;   // the first frame of that combo
				while (r > 0 && cases[r].run > 0 && cases[r - 1].starter == q.starter)
					--r;
				const auto own = m.envelopes.find((uint32_t)r);
				auto lateOk = [](const Model::RouteEnvelope& e) { return g_lateGuard <= 0 || e.late < 0 || e.late >= (int)g_lateGuard; };
				auto fine = [&](const Model::RouteEnvelope& e) { return (g_envelopeGuard <= 0 || EnvelopeChance(e, q) >= g_envelopeGuard) && lateOk(e); };
				if (own != m.envelopes.end() && !fine(own->second))
				{
					const auto it = m.comboStarts.find(q.starter);
					float best = 1e30f;
					int bestAt = -1;
					if (it != m.comboStarts.end())
						for (uint32_t start : it->second)
						{
							const auto env = m.envelopes.find(start);
							if (env == m.envelopes.end() || !fine(env->second))
								continue;
							const float c = Cost(cases[start], q) + Context(cases, (int)start, q);
							if (c < best)
							{
								best = c;
								bestAt = (int)start;
							}
						}
					++g_envelopeSwaps[bestAt >= 0 ? 1 : 0];
					if (bestAt >= 0)
					{
						pick = bestAt;
						pickCost = best;
						switched = true;
					}
				}
				else
					++g_envelopeSwaps[2];
			}
		}
		// His combo just began: his own combos from the same move are the candidates (unless the
		// recording followed is itself in one from that move).
		if (pick < 0 && g_confirmPool > 0 && q.starter != kNoAction && g_combo[g_b].age <= 1)
		{
			const int f = g_follow[g_b];
			const bool consistent = f >= 0 && f + 1 < (int)cases.size() && !cases[f].last && cases[f + 1].starter == q.starter;
			const auto it = m.comboStarts.find(q.starter);
			if (!consistent && it != m.comboStarts.end())
			{
				const bool only = g_matchupOnly && q.oppChar < 40 && model->replaysPerOpponent[q.oppChar] >= g_matchupOnlyMin;
				const std::vector<uint32_t>& starts = it->second;
				const size_t step = (std::max)((size_t)1, starts.size() / 3000);
				float best = 1e30f;
				for (size_t k = 0; k < starts.size(); k += step)
				{
					const uint32_t start = starts[k];
					if (only && cases[start].oppChar != q.oppChar)
						continue;
					for (int d = 0; d <= 2 && start + d < cases.size(); ++d)
					{
						const int i = (int)start + d;
						if (d && !cases[i].run)
							break;
						float c = Cost(cases[i], q) + Context(cases, i, q);
						if (g_envelopeW > 0)
						{
							const auto env = m.envelopes.find(start);
							if (env != m.envelopes.end())
								c += g_envelopeW * (1.0f - EnvelopeChance(env->second, q));
						}
						if (c < best)
						{
							best = c;
							pick = i;
						}
					}
				}
				if (pick >= 0)
				{
					pickCost = best;
					switched = true;
				}
			}
		}
		// A projectile of the opponent's just came in range: his own answers to it are the candidates.
		{
			const bool threat = g_threatPool > 0 && q.starter == kNoAction && q.selfStun == 0 && Threatened(q);
			const bool onset = threat && !g_poolSeen[g_b];
			g_poolSeen[g_b] = threat;
			// Only when the recording followed does not have it coming too: where it does, he is already
			// answering it as he did (Heythan's Ragna against Kokonoe's objects, followed at his own hit
			// rate, got 3 points worse from being re-pointed every time; 2026-11-23).
			const int f = g_follow[g_b];
			const bool seen = g_threatPoolSeen > 0 && f >= 0 && f + 1 < (int)cases.size() && !cases[f].last &&
				Threatened(cases[f + 1]) && cases[f + 1].helper == q.helper;
			const auto it = onset && !seen ? m.threatStarts.find(q.helper) : m.threatStarts.end();
			if (pick < 0 && it != m.threatStarts.end())
			{
				float best = 1e30f;
				for (const auto& a : it->second)
				{
					const float c = Cost(cases[a.first], q) + Context(cases, (int)a.first, q) + (a.second ? g_threatHitCost : 0.0f);
					if (c < best)
					{
						best = c;
						pick = (int)a.first;
					}
				}
				if (pick >= 0)
				{
					pickCost = best;
					switched = true;
					++g_threatAnswers[g_b];
					LOG(1, "[BotRuntime] bot %d: projectile in range, answered from case %d (%zu answers to it, cost %.0f%s)\n", g_b, pick,
						it->second.size(), best, best >= g_threatHitCost ? "" : "");
				}
			}
		}
		// Just switched recordings: stay with that one while the fight is still the same kind
		// of moment (nobody got hit or started blocking, no combo).
		// When a combo may switch recordings (2026-11-24, Kam): while the character is locked in its
		// move a switch costs nothing - the new recording's inputs land before it can act again. Near
		// the move's end they would come late (with input delay, those frames are already sent), the
		// next move comes out late and the combo drops. So, in a combo, following the recording that is
		// playing the live move goes on without a search (a) when its move ends within the input lead,
		// and (b) once the bot already switched during this move (no thrashing: switching every frame
		// or two dropped 50-78% of the delayed combos of 11-24).
		if (q.starter == kNoAction)
			g_routeLeft[g_b] = -1, g_routeCommitSuspended = false, g_comboSegs[g_b].clear(), g_routeRelaxed[g_b] = false;
		// the frames left in the true combo recorded from case `at` (routeCommit)
		auto routeLength = [&](int at) {
			if (!g_ageModel || g_ageModel->comboLeftHit.size() != cases.size() || at < 0)
				return 0;
			int k = 0;
			while (at + k < (int)cases.size() && k < 600 && (k == 0 || (cases[at + k].run >= 1 && !cases[at + k - 1].last)) &&
				(g_ageModel->comboLeftHit[at + k] > 0 || cases[at + k].oppStun == 1))
				++k;
			return k > 0 ? k + 4 : 0;
		};
		// routeCommit 1: the route followed after entryWindow is committed to; 2: at that decision the bot
		// searches (every candidate route, the one it was on among them) and commits to what it picks.
		bool commitPoint = false;
		// (with routeScore on, only a bot that has its route model: the others play as usual)
		if (pick < 0 && g_routeCommit > 0 && !g_routeCommitSuspended && (g_routeScore <= 0 || model->routeScorer || g_killRoute > 0) &&
			q.starter != kNoAction && g_follow[g_b] >= 0 && g_routeLeft[g_b] != 0)
		{
			const int f = g_follow[g_b] + 1;
			bool valid = f < (int)cases.size() && !cases[f - 1].last && cases[f].run >= 1 && q.selfStun == 0 && q.oppStun != 2;
			// routeBreak: a committed route whose recording parted from the live combo (spacing or heights off by
			// more than comboGateTol, the opponent's hit state another) is left for the usual play (2026-11-25,
			// bot vs bot: committed routes drifted off mid-combo - spacing 45-53% of their drops)
			if (valid && g_routeBreak > 0 && g_routeLeft[g_b] > 0)
			{
				const Case& rc = cases[f];
				const int tol = (int)(g_comboGateTol * 10);
				// breakReach (2026-12-09, Kam's 12-03 mark 2): spacing alone does not break the route while the live spacing is
				// inside the spacings he went on from this move into the route's next one (reach, 5th-95th percentile) - his
				// killing DP > 2nd > 3rdTate > MidAssault was left one frame after the commit, 53 px off, and kills from here
				// (tryall: recorded 177-276 px apart, live 11 px, 4 of 4)
				bool dxOff = abs(rc.dx - q.dx) > tol;
				if (dxOff && g_breakReach > 0 && rc.next != kNoAction && rc.next != rc.selfAction)
				{
					const auto it = m.reach.find(((uint32_t)rc.selfAction << 16) | rc.next);
					if (it != m.reach.end() && q.dx >= it->second.lo && q.dx <= it->second.hi)
						dxOff = false;
				}
				// stepEdges: nor while it is inside the measured spacing of the route's next step (his next move after this one)
				if (dxOff && ((int)g_stepEdges & 1))
				{
					const uint16_t nx = NextMoveOf(cases, f, m);
					if (nx != kNoAction && m.InStepEdge(rc.selfAction, nx, q.dx, q.oppY > 0 ? 1 : 0))
						dxOff = false;
				}
				// stepEdges 256 (2026-12-09, Kam's 12-03 mark 11): the route's next step was measured to need the wall nearer
				// than the live opponent is to it
				bool wallOff = false;
				if ((int)g_stepEdges & 256)
				{
					const uint16_t nx = NextMoveOf(cases, f, m);
					wallOff = nx != kNoAction && m.PastStepWall(rc.selfAction, nx, q.oppY > 0 ? 1 : 0, kWall - (q.selfX + q.dx));
					if (wallOff && g_debugFollow > 0)
						LOG(1, "[BotRuntime] routeBreak bot %d age %d: %s > %s needs the wall nearer (live %d px from it)\n", g_b, g_combo[g_b].age,
							m.NameOf(rc.selfAction), m.NameOf(nx), (kWall - (q.selfX + q.dx)) / 10);
				}
				if (dxOff || wallOff || abs(rc.selfY - q.selfY) > tol || abs(rc.oppY - q.oppY) > tol || rc.oppStun != q.oppStun)
				{
					valid = false;
					++g_routeDrift[g_b];
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] routeBreak bot %d age %d: case %d off by dx %d selfY %d oppY %d stun %d/%d (tol %d)\n", g_b, g_combo[g_b].age, f,
							rc.dx - q.dx, rc.selfY - q.selfY, rc.oppY - q.oppY, (int)rc.oppStun, (int)q.oppStun, tol);
				}
			}
			// pressWinFollow on a committed route too: Carl seed 0, 210 presses predicted outside his window on hitstun or a step
			// without one came on held routes, where only the route's own frame is scored
			if (valid && g_pressWinFollow > 0 && g_routeLeft[g_b] > 0 && q.oppStun == 1 && PressMiss(cases, f, q) >= g_pressWinFollow)
			{
				valid = false;
				++g_pwRouteBreaks[g_b];
				if (g_pressWinLog > 0)
					LOG(1, "[PressWinBreak] bot %d route left at age %d (%d so far)\n", g_b, g_combo[g_b].age, g_pwRouteBreaks[g_b]);
			}
			int reqB[14];
			memcpy(reqB, g_reqFails[g_b], sizeof(reqB));
			if (valid && g_reqBreak > 0 && g_routeLeft[g_b] > 0 && reqFail(f, g_routeRelaxed[g_b] ? 2 : 0))
			{
				valid = false;
				int which = -1;
				for (int r = 0; r < 14; ++r)
					if (g_reqFails[g_b][r] != reqB[r])
						which = r;
				if (g_debugFollow > 0)
					LOG(1, "[BotRuntime] routeBreak bot %d age %d: case %d fails a requirement (req%d)\n", g_b, g_combo[g_b].age, f, which);
				if (g_debugFollow > 0 && which == 12 && (size_t)f < m.sinceHit.size())
				{
					const uint16_t nx = NextMoveOf(cases, (size_t)f, m);
					LOG(1, "[BotRuntime] routeBreak sinceHit: live %d, recorded %d, step %s > %s (opp %s), measured late %d\n", g_sinceHit[g_b], (int)m.sinceHit[f],
						m.NameOf(cases[f].selfAction), nx != kNoAction ? m.NameOf(nx) : "-", q.oppY > 0 ? "air" : "ground", nx != kNoAction ? m.StepLate(cases[f].selfAction, nx, q.oppY > 0 ? 1 : 0) : -2);
					char seq[400]; int len = 0;
					for (int k = -30; k <= 60 && len < 380; k += 1)
					{
						const int j = f + k;
						if (j < 1 || j >= (int)cases.size() || (size_t)j >= m.sinceHit.size())
							continue;
						if (k == -30 || cases[j].selfAction != cases[j - 1].selfAction || m.sinceHit[j] == 0)
						{
							// snprintf answers the length it wanted: a 32-character action name near
							// the end took len past the array, and seq[len] = 0 wrote off the stack.
							len += snprintf(seq + len, sizeof(seq) - len, " %+d:%s%s", k, m.NameOf(cases[j].selfAction), m.sinceHit[j] == 0 ? "*" : "");
							len = (std::min)(len, (int)sizeof(seq) - 1);
						}
					}
					seq[len] = 0;
					LOG(1, "[BotRuntime] routeBreak recording around it (* = his hit):%s\n", seq);
				}
			}
			// mechFlip 2: a committed route about to press a move bound to a mechanics state the live character is not in
			// (Izanami's route goes on to Barrier_Off with the ribcage off live: it comes out as Barrier_On) is left
			if (valid && g_mechFlip > 0 && g_mechFlipMode >= 2 && g_routeLeft[g_b] > 0 && cases[f].next < m.modeCol.size() && m.modeCol[cases[f].next] >= 0)
			{
				const int k = m.modeCol[cases[f].next];
				if ((q.mech[k] != 0) != m.modeRareOn[k])
				{
					valid = false;
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] routeBreak bot %d age %d: next %s needs mechanics column %d %s\n", g_b, g_combo[g_b].age,
							m.NameOf(cases[f].next), m.mechColumn[k], cases[f].mech[k] ? "on" : "off");
				}
			}
			// routeCommit 5: at the combo's first decision, among his combos from the same opener
			if (valid && g_routeLeft[g_b] < 0 && g_combo[g_b].age > (g_routeCommit >= 5 ? 0 : (int)g_entryWindow))
			{
				if (g_routeCommit >= 2)
					commitPoint = true;
				else
					g_routeLeft[g_b] = routeLength(f);
			}
			if (!commitPoint && valid && g_routeLeft[g_b] > 0)
			{
				pick = f;
				// routeResync: in the same move as the live one but at another frame of it, step to the frame of that
				// move that matches (his hit may have landed earlier or later in the move than the live one)
				if (g_routeResync > 0 && (cases[f].selfAction == q.selfAction ? cases[f].selfTime != q.selfTime : g_routeResyncAny > 0))
				{
					// routeResyncAny: also when the recording already went on to another action (the live move is late)
					int best = cases[f].selfAction == q.selfAction ? abs(cases[f].selfTime - q.selfTime) : 30000;
					for (int d = -(int)g_routeResync; d <= (int)g_routeResync; ++d)
					{
						const int j = f + d;
						if (d == 0 || j < 0 || j >= (int)cases.size() || cases[(std::max)(j, f)].run < abs(d) || cases[j].selfAction != q.selfAction)
							continue;
						const int dd = abs(cases[j].selfTime - q.selfTime);
						if (dd < best)
							best = dd, pick = j;
					}
					if (pick != f)
						++g_routeResyncs[g_b];
				}
				pickCost = Cost(cases[f], q) + Context(cases, f, q);
				g_pwPath[g_b] = 1;
				--g_routeLeft[g_b];
				if (g_routeLeft[g_b] == 0 && g_routeRecommit > 0)
					g_routeLeft[g_b] = -1;   // routeRecommit: the route played out; the next decision picks the next one
				++g_routeHolds[g_b];
			}
			else if (!valid && g_routeLeft[g_b] > 0)
			{
				// a bot without route models commits only killing routes: when one breaks, look for another kill next time
				g_routeLeft[g_b] = (g_killRoute > 0 && g_routeScore > 0 && !model->routeScorer) ? -1 : 0;
				++g_routeBreaks[g_b];
			}
		}
		if (pick < 0 && !commitPoint && g_switchTiming > 0 && q.starter != kNoAction && g_follow[g_b] >= 0)
		{
			const int f = g_follow[g_b] + 1;
			if (f < (int)cases.size() && !cases[f - 1].last && cases[f].run >= 1 && cases[f].selfAction == q.selfAction)
			{
				int left = 0;
				while (left < 40 && f + left + 1 < (int)cases.size() && cases[f + left + 1].run >= 1 && cases[f + left + 1].selfAction == q.selfAction)
					++left;
				const int lead = (std::max)(1, g_evalLookahead >= 0 && BotEval::Testing() ? (int)g_evalLookahead : g_lead[g_b]);   // exams: the lookahead they play with
				if (g_moveResync > 0 && left > lead && left <= lead + (int)g_moveResync && g_resyncedIn[g_b] != q.selfAction)
				{
					const int tol = (int)(g_comboGateTol * 10);
					const Case& rc = cases[f];
					if (abs(rc.dx - q.dx) > tol || abs(rc.selfY - q.selfY) > tol || abs(rc.oppY - q.oppY) > tol)
					{
						resyncEntry = true;   // searched below like an entry resync
						g_resyncedIn[g_b] = q.selfAction;
						++g_resyncs[g_b];
					}
				}
				// holdReact 2: the reaction's kind only (grounded hit / in the air / knocked down): a standing hit in the
				// recording against a crouching one live keeps the same follow-up (mark 48), a launch against a
				// grounded hit does not (mark 37)
				auto reactKind = [&](uint16_t act, int oy) { return oy > 0 ? 1 : (m.IsDown(act) ? 2 : 0); };   // IsDown also holds airborne launches
				// holdReact 3: exact ids, but two juggle states (Blowoff / WallBound, BDownUpper / its End) are one situation:
				// the juggle goes on either way (marks 2, 48); a launch against a grounded hit still differs (mark 37)
				// ... and the hit level is not a reaction (CmnActHitCrouchLv3 / Lv4: the same crouching hit, hitstun is checked
				// on its own; Zubreska 2B > 5C, 2026-12-01)
				// holdReact 4 (2026-12-09, Kam's 12-03 mark 21): the held frame is behind the live move (that is the hold), so
				// its opponent can be from before a hit the live move already landed - Assault2nd hits 19 frames in, always
				// (1635 of 1640 of his: knocked down), and the held frame was before it (Jin still in Assault's stand hit).
				// Compare with his frame at the live move's time instead.
				int fr = f;
				if (g_holdReact >= 4 && cases[f].selfAction == q.selfAction && q.selfTime > cases[f].selfTime)
				{
					const int d = (int)q.selfTime - (int)cases[f].selfTime;
					if (d <= 30 && f + d < (int)cases.size() && cases[f + d].run >= d && cases[f + d].selfAction == q.selfAction)
						fr = f + d;
				}
				const bool reactDiffers = g_holdReact >= 3 ? m.ReactOf(cases[fr].oppAction) != m.ReactOf(q.oppAction) && !(m.IsJuggle(cases[fr].oppAction) && m.IsJuggle(q.oppAction))
					: g_holdReact >= 2 ? reactKind(cases[fr].oppAction, cases[fr].oppY) != reactKind(q.oppAction, q.oppY)
					: cases[fr].oppAction != q.oppAction;
				if (!resyncEntry && g_holdReact > 0 && q.oppStun == 1 && (reactDiffers ||
					(g_followSince > 0 && g_sinceHit[g_b] < 255 && (size_t)f < m.sinceHit.size() && m.sinceHit[f] < 255 &&
					 abs((int)m.sinceHit[f] - g_sinceHit[g_b]) > (int)g_followSince)))
				{
					resyncEntry = true;   // searched below like an entry resync
					dropResync = true;   // a soft reason: kept when the search has nothing inside the gate (dropKeep)
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] holdReact bot %d age %d: held recording's opponent reacts otherwise (%s y%d, live %s y%d) - search (recording: %s t%d, last hit %d ago; live: %s t%d, last hit %d ago)\n", g_b, g_combo[g_b].age, m.NameOf(cases[f].oppAction), cases[f].oppY, m.NameOf(q.oppAction), q.oppY,
							m.NameOf(cases[f].selfAction), (int)cases[f].selfTime, (size_t)f < m.sinceHit.size() ? (int)m.sinceHit[f] : -1, m.NameOf(q.selfAction), (int)q.selfTime, g_sinceHit[g_b]);
				}
				if (!resyncEntry && g_pressGate > 0 && !q.selfAir && !q.oppAir)   // ground only: in the air the recorded heights differ (Carl, _22 air openers dropped with it)
				{
					const int gateFar = (int)(g_pressGate * 10);
					for (int k = 0; k <= lead + 1 && f + k < (int)cases.size() && (k == 0 || cases[f + k].run >= 1) && !resyncEntry; ++k)
					{
						const Case& pc = cases[f + k];
						const bool press = (pc.nextInput & 0xF0) && (f + k == 0 || !(cases[f + k - 1].nextInput & 0xF0) || cases[f + k].run < 1);
						if (press && (abs(pc.dx - q.dx) > gateFar || abs(pc.selfY - q.selfY) > gateFar || abs(pc.oppY - q.oppY) > gateFar))
						{
							resyncEntry = true;   // searched below like an entry resync
							if (g_debugFollow > 0)
								LOG(1, "[BotRuntime] pressGate bot %d age %d: held case %d presses %02X off by dx %d - search\n", g_b, g_combo[g_b].age, f + k,
									(int)pc.nextInput, pc.dx - q.dx);
						}
					}
				}
				// superHold (2026-12-09, Kam's 12-03 mark 2): the hold in a move switched into already kept the bot on its recording
				// through the whole 3rdTate - superEnd (checked after this) never searched, and play_guy's rapid after it never came
				bool superLeave = false;
				if (g_superHold > 0 && g_superEnd > 0 && q.heat >= 50 && q.oppHp > 0 && q.oppHp <= (int)g_superEnd)
				{
					int minHeat = cases[f].heat;
					for (int k = 1; k < 30 && f + k < (int)cases.size() && cases[f + k].run >= k; ++k)
						minHeat = (std::min)(minHeat, (int)cases[f + k].heat);
					superLeave = (int)cases[f].heat - minHeat < 45;
				}
				if (!resyncEntry && !superLeave && !routeUnfit(f) && !(g_followMargin > 0 && hitMarginFail(f)) && (left <= lead || g_switchedIn[g_b] == q.selfAction))
				{
					pick = f;
					pickCost = Cost(cases[f], q) + Context(cases, f, q);
					g_pwPath[g_b] = 4;
					++g_timingHolds[g_b];
				}
			}
		}
		// comboStick (2026-11-24): a third of the combo switches (Betadood's bot) left a
		// recording that matched the live fight in every way - most on the frame its next move starts,
		// where "own move differs" sends the bot to a search - and each one costs the presses already
		// in flight.
		if (pick < 0 && !commitPoint && g_comboStick > 0 && q.starter != kNoAction && g_follow[g_b] >= 0)
		{
			const int f = g_follow[g_b] + 1;
			if (f < (int)cases.size() && !cases[f - 1].last && cases[f].run >= 1)
			{
				const Case& rc = cases[f];
				const Case& rp = cases[f - 1];
				const int tol = (int)(g_comboGateTol * 10);
				const bool sameMove = rc.selfAction == q.selfAction && abs(rc.selfTime - q.selfTime) <= 2;
				const bool nextMove = rc.selfAction != rp.selfAction && rp.selfAction == q.selfAction;   // the recording starts its next move now
				const bool sync = (sameMove || nextMove) && rc.oppAction == q.oppAction && rc.oppStun == q.oppStun &&
					abs(rc.oppTime - q.oppTime) <= 2 && abs(rc.dx - q.dx) <= tol && abs(rc.selfY - q.selfY) <= tol && abs(rc.oppY - q.oppY) <= tol;
				const bool goesOn = !g_ageModel || (size_t)f >= g_ageModel->comboLeftHit.size() || g_ageModel->comboLeftHit[f] > 0;
				if (sync && goesOn && !routeUnfit(f) && !(g_followMargin > 0 && hitMarginFail(f)) && !reactsElsewhere(f) && !threatElsewhere(f))
				{
					pick = f;
					pickCost = Cost(cases[f], q) + Context(cases, f, q);
					g_pwPath[g_b] = 5;
					++g_sticks[g_b];
				}
			}
		}
		// throwGate: the recording followed from 'at' starts a throw within the lookahead at a spacing off from the live one
		auto throwOff = [&](int at) -> bool {
			if (g_throwGate <= 0 || q.starter != kNoAction || q.selfAir)
				return false;
			const int lead = (std::max)(1, g_evalLookahead >= 0 && BotEval::Testing() ? (int)g_evalLookahead : g_lead[g_b]);
			for (int k = 0; k <= lead + 1 && at + k < (int)cases.size() && (k == 0 || cases[at + k].run >= k); ++k)
			{
				const Case& tc = cases[at + k];
				const char* an = m.NameOf(tc.selfAction);
				if (at + k > 0 && tc.selfAction != cases[at + k - 1].selfAction && strstr(an, "Throw") && !strstr(an, "Exe") &&
					abs(tc.dx - q.dx) > (int)(g_throwGate * 10))
				{
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] throwGate bot %d: the followed recording starts %s in %d f at dx %d, live dx %d - search\n", g_b, an, k, tc.dx, q.dx);
					return true;
				}
			}
			return false;
		};
		if (pick < 0 && g_commitLeft[g_b] > 0)
		{
			const int f = g_follow[g_b];
			if (f >= 0 && f + 1 < (int)cases.size() && !cases[f].last && q.starter == kNoAction &&
				cases[f + 1].selfStun == q.selfStun && cases[f + 1].oppStun == q.oppStun && !reactsElsewhere(f + 1) &&
				!threatElsewhere(f + 1) && !throwOff(f + 1))
			{
				pick = f + 1;
				pickCost = Cost(cases[pick], q) + Context(cases, pick, q);
				--g_commitLeft[g_b];
			}
			else
				g_commitLeft[g_b] = 0;
		}
		if (pick < 0 && g_follow[g_b] >= 0 && g_follow[g_b] + 1 < (int)cases.size() && !cases[g_follow[g_b]].last)
		{
			// Whether the recording still describes the fight: what every recording of the
			// bot costs alike tells nothing about drift. Another matchup costs the whole
			// recording the same on every frame, and an opponent move no recording has (a
			// matchup the player never played: Heythan's Ragna has no Ragna mirror) costs
			// every candidate the same. Counted, they kept the bot from following anything
			// in such a match: a full search every frame, 5-25 ms each (2026-11-18, a Ragna
			// mirror at under 60 FPS).
			const float unavoidable = (cases[followAt].oppChar != q.oppChar ? g_weights.oppChar : 0.0f) +
				(q.oppAction == (uint16_t)(kNoAction - 1) ? g_weights.oppAction : 0.0f);
			const bool inCombo = q.starter != kNoAction;
			float now = Cost(cases[followAt], q) - unavoidable;
			const bool planCounts = g_planFollow > 0 || q.selfTime == 0;
			float limit = inCombo ? g_followMaxCombo : g_followMax;
			float off = !planCounts || (inCombo && g_comboCommit > 0) ? 0.0f : offPlan(followAt);
			// Drifted by a few frames: the same recording a little earlier or later may match.
			const int reach = (int)g_resync;
			if (reach > 0 && now + off > limit)
			{
				for (int d = -reach; d <= reach; ++d)
				{
					const int j = g_follow[g_b] + 1 + d;
					if (d == 0 || j < 0 || j >= (int)cases.size())
						continue;
					// one unbroken stretch of the recording from the earlier frame to the later one
					if (cases[(std::max)(j, g_follow[g_b] + 1)].run < abs(d))
						continue;
					const float o = !planCounts || (inCombo && g_comboCommit > 0) ? 0.0f : offPlan(j);
					const float cj = Cost(cases[j], q) - unavoidable;
					if (cj + o < now + off)
					{
						now = cj;
						off = o;
						followAt = j;
					}
				}
			}
			followCost = now + unavoidable + Context(cases, followAt, q) + off;
			// A combo is played as one piece (action chunking): while the recording is still in
			// the move he is in and its opponent is still being hit as the live one is, drift in
			// distance, height or the puppet's place does not end it - re-deciding every frame
			// is where the copies of his combos broke (one recording after another, the
			// opponent teching out).
			if (inCombo && g_comboChunk > 0)
			{
				const Case& rc = cases[followAt];
				if (rc.selfAction == q.selfAction && rc.oppStun == q.oppStun && abs(rc.selfTime - q.selfTime) <= 2)
					limit = (std::max)(limit, g_comboChunk);
			}
			// At a combo's first frames, a followed recording whose spacing or heights are off from the
			// live ones by more than comboGateTol is not kept: search instead (2026-11-24, [ComboPick]: over
			// half the combo-entry picks 30+ px off were the bot keeping the recording that led into the
			// hit, never searching - the spacing filter on the options could not see them).
			if (inCombo && g_entryResync > 0 && g_combo[g_b].age <= (int)g_entryWindow)
			{
				const int tol = (int)(g_comboGateTol * 10);
				const Case& rc = cases[followAt];
				resyncEntry = abs(rc.dx - q.dx) > tol || abs(rc.selfY - q.selfY) > tol || abs(rc.oppY - q.oppY) > tol ||
					(g_entryHitKind > 0 && rc.oppAction != q.oppAction) ||
					(g_entryFresh > 0 && abs((int)rc.oppComboTime4 - (int)q.oppComboTime4) > (int)g_entryFresh);
				if (resyncEntry)
					++g_resyncs[g_b];
			}
			// superEnd: a followed recording that spends no super soon is left when one would end it (Kam's mark 33: the bot
			// followed one recording to the combo's end - the search's super-only options were never used)
			if (inCombo && g_superEnd > 0 && !resyncEntry && q.heat >= 50 && q.oppHp > 0 && q.oppHp <= (int)g_superEnd)
			{
				int minHeat = cases[followAt].heat;
				for (int k = 1; k < 30 && followAt + k < (int)cases.size() && cases[followAt + k].run >= k; ++k)
					minHeat = (std::min)(minHeat, (int)cases[followAt + k].heat);
				if ((int)cases[followAt].heat - minHeat < 45)
					resyncEntry = true;
			}
			// reqFollow 2: only the opponent's reaction (Kam's mark 37: Litchi kept the recording whose 6D wall-bounced
			// the opponent, live a crouching hit at the wall - its 6C at 2 frames of hitstun was blocked)
			if (!inCombo && !resyncEntry && throwOff(followAt))
				resyncEntry = true;
			if (inCombo && g_reqFollow >= 2 && !resyncEntry && q.oppStun == 1 && cases[followAt].oppAction != q.oppAction)
				resyncEntry = true;
			else if (inCombo && g_reqFollow > 0 && g_reqFollow < 2 && !resyncEntry && reqFail(followAt))
				resyncEntry = true;   // search, as at a resync
			// followMargin (2026-12-04, Kam's 12-03 marks 4, 17, 25, 29, 32): the hit-margin test on the recording the bot simply
			// follows too. A long live combo has less hitstun left than the short recorded one at the same move (decay), so the
			// recording's next hit - on time against its opponent - comes 1-3 frames after the live hitstun ends and is teched.
			// reqFollow 2 checked only the reaction while following; the margin test ran only when searching.
			if (inCombo && g_followMargin > 0 && !resyncEntry && hitMarginFail(followAt))
			{
				resyncEntry = true;
				if (g_debugFollow > 0)
					LOG(1, "[BotRuntime] followMargin bot %d age %d: the followed recording's next hit lands after the live hitstun (%d) - search\n", g_b, g_combo[g_b].age, liveOppHitstun);
			}
			// pressWinFollow (2026-12-12, item 4): the followed recording's next press predicted outside his window for that step
			// (pressWin) at this miss rate or more - search. Carl seed 0: 310 of the 516 misses outside his windows came while the
			// bot kept following with no search (the press cost never saw an alternative)
			if (inCombo && g_pressWinFollow > 0 && !resyncEntry && q.oppStun == 1 && PressMiss(cases, followAt, q) >= g_pressWinFollow)
				resyncEntry = true;
			if (inCombo && g_followSince > 0 && !resyncEntry && q.oppStun == 1 && g_ageModel && (size_t)followAt < g_ageModel->sinceHit.size() &&
				g_sinceHit[g_b] < 255 && g_ageModel->sinceHit[followAt] < 255 && abs((int)g_ageModel->sinceHit[followAt] - g_sinceHit[g_b]) > (int)g_followSince)
			{
				resyncEntry = true;
				if (g_debugFollow > 0)
					LOG(1, "[BotRuntime] followSince bot %d age %d: recording hit %d frames ago, live %d - search\n", g_b, g_combo[g_b].age, (int)g_ageModel->sinceHit[followAt], g_sinceHit[g_b]);
			}
			if (inCombo && g_dropTryW > 0 && !resyncEntry && q.oppStun == 1 && g_ageModel && (size_t)followAt < g_ageModel->dropTry.size() &&
				g_ageModel->dropTry[followAt])
			{
				resyncEntry = true;   // his recorded combo drops here: search
				dropResync = true;
				if (g_debugFollow > 0)
					LOG(1, "[BotRuntime] dropTry bot %d age %d: followed case %d drops here - search\n", g_b, g_combo[g_b].age, followAt);
			}
			if (inCombo && g_gapExit > 0 && g_ageModel && (size_t)followAt < g_ageModel->comboLeftHit.size() &&
				g_ageModel->comboLeft[followAt] > 0 && g_ageModel->comboLeftHit[followAt] == 0 && !resyncEntry)
			{
				resyncEntry = true;   // search, as at a resync
				++g_gapExits[g_b];
			}
			if (inCombo && !resyncEntry && routeUnfit(followAt))
			{
				resyncEntry = true;
				++g_decayResyncs[g_b];
			}
			const bool elsewhere = now + off <= limit && reactsElsewhere(followAt);
			if (elsewhere)
				++why.reactElsewhere;
			if (!resyncEntry && !commitPoint && now + off <= limit && !elsewhere && !threatElsewhere(followAt))
			{
				pick = followAt;
				pickCost = followCost;
				g_pwPath[g_b] = 2;
			}
			else if (!elsewhere)
			{
				const Case& rec = cases[g_follow[g_b] + 1];
				if (rec.selfAction != q.selfAction)
					++why.selfMove;
				else if (rec.selfTime != q.selfTime)
					++why.selfLag[(std::max)(0, (std::min)(8, rec.selfTime - q.selfTime + 4))];
				else if (rec.oppAction != q.oppAction || rec.oppTime != q.oppTime)
					++why.oppOff;
				else
					++why.otherCost;
			}
		}

		if (pick < 0)
		{
			// Two stages (the Ghost Bots development notes "Benchmark"): rank the candidates by the situation now
			// (cheap, cache friendly), then score the best 256 with the full cost, which also looks
			// at how the fight got here. A random one among those about as good as the best is
			// picked: the same situation should not always get the same answer.
			static std::vector<std::pair<float, int>> ranked;   // (situation cost, case)
			ranked.clear();
			const double searchStart = NowMs();
			struct SearchTimer
			{
				double start;
				~SearchTimer() { g_perf[g_b].searchMs = NowMs() - start; g_perf[g_b].candidates = (int)ranked.size(); }
			} searchTimer{ searchStart };
			// Only this matchup, when asked and there is enough of it: kMatchupOnlyReplays.
			const bool matchupOnly = g_matchupOnly && q.oppChar < 40 && model->replaysPerOpponent[q.oppChar] >= g_matchupOnlyMin;
			// What one search may cost: g_searchBudget candidates over every list together (the
			// matching pair, the planned move's frames, the widened scan) and, in a live fight,
			// g_searchDeadlineMs of time. The decision runs inside the game's frame, so neither may
			// depend on how much the bot has recorded.
			const size_t budget = (size_t)(std::max)(1000.0f, q.starter != kNoAction ? g_searchBudgetCombo : g_searchBudget);
			const bool timed = g_liveDecision && g_searchDeadlineMs > 0;
			bool outOfTime = false;
			size_t sinceClock = 0, considered = 0;
			const size_t cap = g_searchCap > 0 ? (size_t)g_searchCap : 0;
			const bool superWanted = g_superEnd > 0 && g_superBonus > 0 && q.starter != kNoAction && q.heat >= 50 && q.oppHp > 0 && q.oppHp <= (int)g_superEnd;
			// the per-case flags consider() reads besides the case (prefetched with it)
			const bool readWall = g_wallUseW > 0 && !model->routeScorer && q.starter != kNoAction && !model->wallUse.empty();
			const bool readDrop = g_dropTryW > 0 && q.starter != kNoAction && q.oppStun == 1 && !model->dropTry.empty();
			auto consider = [&](uint32_t i) {
				if (matchupOnly && cases[i].oppChar != q.oppChar)
					return;
				float wallCost = 0;
				// wallUseW: a recording whose opponent later needs the wall in front, ranked down by the px the live opponent is
				// further from that wall than tolerated (reqWallUse px, else 150) - so his mid-screen routes reach the shortlist
				if (g_wallUseW > 0 && !model->routeScorer && q.starter != kNoAction && i < model->wallUse.size() && model->wallUse[i])   // only bots without route models (11-30: with them it moved Betadood/Zubreska off their carry routes)
				{
					const int over = (kWall - (q.selfX + q.dx)) - (kWall - (cases[i].selfX + cases[i].dx)) - (int)((g_reqWallUse > 0 ? g_reqWallUse : 150) * 10);
					if (over > 0)
						wallCost = g_wallUseW * over / 10.0f;
				}
				if (g_dropTryW > 0 && q.starter != kNoAction && q.oppStun == 1 && i < model->dropTry.size() && model->dropTry[i])
					wallCost += g_dropTryW;
				// superEnd: his super enders ranked up while a super would end the combo, so the shortlist holds them
				if (superWanted)
				{
					int minHeat = cases[i].heat;
					for (int k = 1; k < 30 && i + k < cases.size() && cases[i + k].run >= k; ++k)
						minHeat = (std::min)(minHeat, (int)cases[i + k].heat);
					if ((int)cases[i].heat - minHeat >= 45)
						wallCost -= g_superBonus;
				}
				ranked.emplace_back(Cost(cases[i], q) + offPlan((int)i) + wallCost, (int)i);
				if (cap && ++considered >= cap)
					outOfTime = true;
				if (timed && ++sinceClock >= 512)
				{
					sinceClock = 0;
					outOfTime = NowMs() - searchStart > g_searchDeadlineMs;
				}
			};
			// Every `stride`-th entry of several lists read as one, from a random start. An entry of
			// another matchup in a matchup-only search is passed over before its case is read (it
			// would be dropped by consider() anyway): the same entries visited, the same candidates.
			const uint32_t onlyChar = q.oppChar;
			auto scanLists = [&](const std::vector<const std::vector<uint32_t>*>& lists, size_t share) {
				size_t total = 0;
				for (const auto* l : lists)
					total += l->size();
				if (!total || outOfTime)
					return;
				const size_t stride = (std::max)((size_t)1, total / (std::max)((size_t)1, share));
				size_t pos = stride > 1 ? Rand() % stride : 0, offset = 0;
				// Prefetched ahead (same picks, less waiting): the list entry twice as far ahead, so
				// reading it for the case's prefetch does not wait on memory itself (with a stride
				// over 16 every entry is on a cache line of its own), and with the case the per-case
				// flags consider() reads in a combo. The ranking is bound by these waits (random
				// reads over hundreds of MB): the faster it goes, the less a slower PC's deadline cuts.
				constexpr size_t kAhead = 8;
				for (const auto* l : lists)
				{
					const size_t end = offset + l->size();
					const uint32_t* entries = l->data();   // entry pos is entries[pos - offset]
					for (; pos < end && !outOfTime; pos += stride)
					{
						if (pos + 2 * kAhead * stride < end)
							_mm_prefetch((const char*)&entries[pos + 2 * kAhead * stride - offset], _MM_HINT_T0);
						if (pos + kAhead * stride < end)
						{
							const uint32_t aheadEntry = entries[pos + kAhead * stride - offset];
							const uint32_t ahead = EntryIndex(aheadEntry);
							if (!matchupOnly || EntryOppChar(aheadEntry) == onlyChar)
							{
								cases.Prefetch(ahead);
								if (readDrop && ahead < model->dropTry.size())
									_mm_prefetch((const char*)&model->dropTry[ahead], _MM_HINT_T0);
								if (readWall && ahead < model->wallUse.size())
									_mm_prefetch((const char*)&model->wallUse[ahead], _MM_HINT_T0);
							}
						}
						const uint32_t entry = entries[pos - offset];
						if (matchupOnly && EntryOppChar(entry) != onlyChar)
							continue;
						consider(EntryIndex(entry));
					}
					offset += l->size();
				}
			};
			// Same own action and same opponent action first; widen to the own action alone when
			// that is thin, then to a sample of everything when even that was never recorded.
			if (planAction != kNoAction && g_planIndex > 0)
			{
				auto planned = model->byPlan.find(((uint32_t)q.selfAction << 16) | planAction);
				if (planned != model->byPlan.end())
					scanLists({ &planned->second }, budget / 2);
			}
			auto pair = model->byPair.find(((uint32_t)q.selfAction << 16) | q.oppAction);
			if (pair != model->byPair.end())
				scanLists({ &pair->second }, budget);
			if (pair == model->byPair.end() || pair->second.size() < 64)
			{
				auto own = model->pairsOfSelf.find(q.selfAction);
				if (own != model->pairsOfSelf.end())
				{
					std::vector<const std::vector<uint32_t>*> lists;
					lists.reserve(own->second.size());
					for (uint32_t key : own->second)
					{
						const std::vector<uint32_t>& list = model->byPair[key];
						if (pair == model->byPair.end() || &list != &pair->second)   // that one is already scanned
							lists.push_back(&list);
					}
					scanLists(lists, budget);
				}
				else
				{
					const size_t stride = (std::max)((size_t)1, cases.size() / budget);
					for (size_t i = Rand() % stride; i < cases.size() && !outOfTime; i += stride)
						consider((uint32_t)i);
				}
			}
			// superEnd: his super enders from the live move only (a switch into another move 1-10 frames before his super gave
			// neither its motion nor its cancel - mark 33 got worse); following one cancels into the super the way he did
			if (superWanted)
				for (uint32_t i : model->superEnders)
					if (cases[i].selfAction == q.selfAction && abs((int)cases[i].selfTime - (int)q.selfTime) <= 3)
						consider(i);
			g_perf[g_b].scanMs = NowMs() - searchStart;
			if (outOfTime && !cap)
				++g_perf[g_b].cutByTime;
			constexpr size_t kShortlist = 256;
			if (ranked.size() > kShortlist)
				std::nth_element(ranked.begin(), ranked.begin() + kShortlist, ranked.end());
			// superKeep (2026-12-09, Kam's 12-03 mark 2: Jin at 34 life after the DP > 2nd > 3rdTate, 100 heat, and play_guy's
			// rapid after that move was in his recordings - but cost put it past the 256 kept, so superEnd found no super
			// option and the bot landed and 2A'd while Jin teched): his super enders of the live move are kept in the shortlist
			if (superWanted && g_superKeep > 0 && ranked.size() > kShortlist)
			{
				size_t put = kShortlist;
				for (size_t r = kShortlist; r < ranked.size() && put > kShortlist / 2; ++r)
				{
					const int i = ranked[r].second;
					if (cases[i].selfAction != q.selfAction || abs((int)cases[i].selfTime - (int)q.selfTime) > 3 ||
						!std::binary_search(model->superEnders.begin(), model->superEnders.end(), (uint32_t)i))
						continue;
					// only the ones that finish: his combo from there deals the life left (scaled to the live damage scaling) -
					// kept at the DP itself (8/64 left) the bot spent its rapid there, before the 3rd hit (worse, 552)
					if (!g_ageModel || (size_t)i >= g_ageModel->comboLeftHit.size())
						continue;
					const int rec = (std::max)(1, (int)cases[i].oppProration), live = q.oppProration ? (int)q.oppProration : 100;
					if ((int)g_ageModel->KillLeft()[i] * (std::min)(rec, live) / rec < (int)q.oppHp)
						continue;
					std::swap(ranked[r], ranked[--put]);
				}
				if (g_debugFollow > 0 && put < kShortlist)
					LOG(1, "[BotRuntime] superKeep bot %d: %d super enders of %s kept in the shortlist\n", g_b, (int)(kShortlist - put), m.NameOf(q.selfAction));
			}
			const size_t shortlist = (std::min)(ranked.size(), kShortlist);
			// Full cost for the shortlist, best first.
			for (size_t r = 0; r < shortlist; ++r)
				ranked[r].first += Context(cases, ranked[r].second, q);
			std::sort(ranked.begin(), ranked.begin() + shortlist);
			// One option per recorded moment: neighbouring frames of one recording are the same
			// answer many times over, and would crowd out everything else the player did in this
			// spot. Measured (the Ghost Bots development notes): the player's real next move is among the first
			// four such options 67% of the time, against 51% for the four closest frames.
			constexpr int kOptions = 6;
			constexpr int kRouteOptions = BotRuntime::kPickOptions - 1;   // routeCommit 5: more of his routes
			constexpr int kSameMoment = 30;      // frames
			int option[kRouteOptions];
			float optionCost[kRouteOptions];
			int n = 0;
			// Never back into the stretch of the recording just played: that replays its inputs
			// again (frames 720, 721, 720, 721... pressing 5, 4, 5, 4 while the bot's own move
			// would not go on the way the recording did).
			const int playedSeg = g_follow[g_b] >= 0 ? model->SegmentOf(g_follow[g_b]) : -1;
			// In a combo with comboGateHard: is there any option within the spacing tolerance?
			int gateTol = (int)(g_comboGateTol * 10);
			int gateRelax = 0;   // gateRelax: requirements left out, the least essential first
			// the gate's spacing and heights at tolerance tol, with the measured step edges (stepEdges 16 / 32)
			auto placeOff = [&](int i, int tol) {
				const Case& c = cases[i];
				bool dxOff = abs(c.dx - q.dx) > tol, selfYOff = abs(c.selfY - q.selfY) > tol, oppYOff = abs(c.oppY - q.oppY) > tol;
				if ((dxOff || selfYOff || oppYOff) && ((int)g_stepEdges & (16 | 32)))
				{
					const uint16_t nx = NextMoveOf(cases, (size_t)i, m);
					const int air = q.oppY > 0 ? 1 : 0;
					if (nx != kNoAction)
					{
						if (dxOff && ((int)g_stepEdges & 16) && m.InStepEdge(c.selfAction, nx, q.dx, air))
							dxOff = false;
						if (selfYOff && ((int)g_stepEdges & 32) && m.InStepHeight(c.selfAction, nx, air, true, q.selfY - c.selfY))
							selfYOff = false;
						if (oppYOff && ((int)g_stepEdges & 32) && m.InStepHeight(c.selfAction, nx, air, false, q.oppY - c.oppY))
							oppYOff = false;
					}
				}
				int wallOff = 0;
				if ((int)g_stepEdges & 512)
				{
					const uint16_t nx = NextMoveOf(cases, (size_t)i, m);
					wallOff = nx != kNoAction && m.PastStepWall(c.selfAction, nx, q.oppY > 0 ? 1 : 0, kWall - (q.selfX + q.dx)) ? 1 : 0;
				}
				return (dxOff || wallOff ? 1 : 0) | (selfYOff ? 2 : 0) | (oppYOff ? 4 : 0);
			};
			auto outsideGate = [&](int i) {
				const Case& c = cases[i];
				// airGate (2026-11-26): in the air, the two characters' height against each other and both vertical
				// speeds too - Rachel's j.B > j.C / j.A whiffed after air hits taken at another point of the arc
				// vyCarry: in hitstop both speeds read 0 (frozen); the recording's speed from the last frame it moved,
				// against the live one carried the same way, at the vyCarry tolerance (coarser: falling vs at the apex)
				int cSelfVy = c.selfVy, cOppVy = c.oppVy, selfTol = (int)g_airGateVy, oppTol = (int)g_airGateVy;
				// own arc only (when it lands), and only while the bot itself is frozen in the air: the opponent's carried
				// speed changed Zubreska's picks after her 6B launcher for the worse (2026-12-02)
				if (g_vyCarry > 0 && g_selfVyCarried[g_b])
				{
					selfTol = (std::max)(selfTol, (int)g_vyCarry);
					for (int k = i, j = 0; j < 40 && k > 0 && cases[k].run > 0 && cases[k].selfY != 0 && cases[k].selfY == cases[k - 1].selfY; --k, ++j)
						cSelfVy = cases[k - 1].selfVy;
				}
				const bool airOff = g_airGate > 0 && (q.selfAir || q.oppAir) &&
					(abs((q.oppY - q.selfY) - (c.oppY - c.selfY)) > (int)(g_airGate * 10) ||
					 abs((int)q.selfVy - cSelfVy) > selfTol || abs((int)q.oppVy - cOppVy) > oppTol);
				const bool ends = g_reqContinue > 0 && g_ageModel && (size_t)i < g_ageModel->comboLeftHit.size() && g_ageModel->comboLeftHit[i] == 0;
				// gateReach (2026-12-09, Kam's 12-03 mark 21: his 5C > UltimateAssault kills were recorded at 198-291 px, live 336, and
				// the 30 px gate left every one out - a rush super reaches far): the spacing also passes inside his reach for this
				// move's next step (the spacings he went on from, 5th-95th percentile)
				// stepEdges 16 / 32 (2026-12-09, Kam's 12-03 mark 2: after DP > 2nd > 3rdTate every option was turned away on
				// the bot's own height - its DP rose 82 px higher than his - while his 3rdTate > 5B was measured to work with
				// him up to 118 px higher): spacing / heights also pass inside the measured edges of this move's next step
				const int off = placeOff(i, gateTol);
				bool dxOff = (off & 1) != 0;
				if (dxOff && g_gateReach > 0 && c.next != kNoAction && c.next != c.selfAction)
				{
					const auto it = m.reach.find(((uint32_t)c.selfAction << 16) | c.next);
					dxOff = !(it != m.reach.end() && q.dx >= it->second.lo && q.dx <= it->second.hi);
				}
				return dxOff || (off & 6) != 0 || airOff || routeUnfit(i) || reqFail(i, gateRelax) || ends;
			};
			bool gateOn = false;
			if (g_comboGateHard > 0 && q.starter != kNoAction)
				for (size_t r = 0; r < shortlist && !gateOn; ++r)
					gateOn = !outsideGate(ranked[r].second);
			if (!gateOn && g_gateWiden > 0 && g_comboGateHard > 0 && q.starter != kNoAction)
				for (int widen = 2; widen <= (1 << (int)g_gateWiden) && !gateOn; widen *= 2)
				{
					gateTol = (int)(g_comboGateTol * 10) * widen;
					for (size_t r = 0; r < shortlist && !gateOn; ++r)
						gateOn = !outsideGate(ranked[r].second);
				}
			for (int relax = 1; relax <= (int)g_gateRelax && relax <= 2 && !gateOn && g_gateRelax > 0 && g_comboGateHard > 0 && q.starter != kNoAction; ++relax)
				for (int widen = 1; widen <= (1 << (int)g_gateWiden) && !gateOn; widen *= 2)
				{
					gateRelax = relax;
					gateTol = (int)(g_comboGateTol * 10) * widen;
					for (size_t r = 0; r < shortlist && !gateOn; ++r)
						gateOn = !outsideGate(ranked[r].second);
				}
			if (!gateOn)
				gateRelax = 0;
			// gateBest (2026-11-29, marks 14 15 34 37: when nothing passes every check, all of them were dropped and the nearest
			// recording by cost - often one whose spacing, height or hitstun was far off - was copied): keep instead the options
			// failing the fewest checks (spacing, each requirement), so the closest fit is copied
			std::vector<uint8_t> failsOf;
			int fewest = 99;
			if (!gateOn && g_gateBest > 0 && g_comboGateHard > 0 && q.starter != kNoAction)
			{
				gateTol = (int)(g_comboGateTol * 10) * (1 << (int)g_gateWiden);
				failsOf.assign(shortlist, 0);
				for (size_t r = 0; r < shortlist; ++r)
				{
					const int i = ranked[r].second;
					const Case& c = cases[i];
					int f = (abs(c.dx - q.dx) > gateTol || abs(c.selfY - q.selfY) > gateTol || abs(c.oppY - q.oppY) > gateTol) ? 1 : 0;
					int before[14];
					memcpy(before, g_reqFails[g_b], sizeof(before));
					for (int relax = 0; relax <= 2; ++relax)
					{
						if (!reqFail(i, relax))
							break;
						++f;   // one more check failed (each relax level leaves out the ones that failed first)
					}
					memcpy(g_reqFails[g_b], before, sizeof(before));
					failsOf[r] = (uint8_t)f;
					fewest = (std::min)(fewest, f);
				}
				gateTol = (int)(g_comboGateTol * 10);
			}
			bool strictEmpty = false;
			const bool reachOn = !gateOn && g_reachGuard > 0 && g_comboGateHard > 0 && q.starter != kNoAction;
			// killRoute in the plain search too (Relius has no route models): when an option of the shortlist that passes the
			// gate goes on to deal the opponent's whole remaining life, only such options (Kam's mark 33)
			// the damage a recording goes on to deal, scaled to the live combo's damage scaling (its own was fresher or staler)
			auto liveLeft = [&](int i) { const int rec = (std::max)(1, (int)cases[i].oppProration), live = q.oppProration ? (int)q.oppProration : 100;
				return (int)g_ageModel->KillLeft()[i] * (std::min)(rec, live) / rec; };
			bool killOnly = false;
			if (g_killRoute > 0 && q.starter != kNoAction && q.oppHp > 0 && g_ageModel && g_ageModel->comboLeftHit.size() == cases.size())
				for (size_t r = 0; r < shortlist && !killOnly; ++r)
				{
					const int i = ranked[r].second;
					killOnly = (!gateOn || !outsideGate(i)) && liveLeft(i) >= (int)q.oppHp;
				}
			// superEnd (Kam's mark 33: 80 heat unspent, the opponent left at 8): with a super's heat and the opponent low, his
			// options that spend it within 30 frames, when the shortlist has any (he does in a third of such moments)
			auto spendsSuper = [&](int i) {
				int minHeat = cases[i].heat;
				for (int k = 1; k < 30 && i + k < (int)cases.size() && cases[i + k].run >= k; ++k)
					minHeat = (std::min)(minHeat, (int)cases[i + k].heat);
				return (int)cases[i].heat - minHeat >= 45; };
			bool superOnly = false;
			if (!killOnly && g_superEnd > 0 && q.starter != kNoAction && q.heat >= 50 && q.oppHp > 0 && q.oppHp <= (int)g_superEnd)
				for (size_t r = 0; r < shortlist && !superOnly; ++r)
				{
					const int i = ranked[r].second;
					superOnly = (!gateOn || !outsideGate(i)) && spendsSuper(i);
				}
			if (superOnly && g_debugFollow > 0)
				LOG(1, "[BotRuntime] superEnd bot %d: life %d/64, heat %d - super options only\n", g_b, (int)q.oppHp, (int)q.heat);
			if (killOnly && g_debugFollow > 0)
				LOG(1, "[BotRuntime] killRoute bot %d: a shortlisted option finishes (life %d/64) - killing options only\n", g_b, (int)q.oppHp);
			if (!gateOn && g_gateStrict > 0 && g_gateStrict < 2 && g_comboGateHard > 0 && q.starter != kNoAction)   // 2 = routes only
			{
				// only when some option of the shortlist does not press: then the bot holds rather than attack from where he never did
				for (size_t r = 0; r < shortlist && !strictEmpty; ++r)
					strictEmpty = (cases[ranked[r].second].nextInput & 0xF0) == 0;
				if (strictEmpty)
					++g_perf[g_b].gateStrict;
			}
			// decayHold (2026-12-04, Kam's 12-03 mark 4): nothing inside the gate, and every shortlisted option that presses a
			// button is a recorded hit that cannot land in the live (decayed) hitstun - none of his continuations works at this
			// combo time. Hold (an option that presses nothing) rather than press one that works in the recording but not live.
			if (!gateOn && !strictEmpty && g_decayHold > 0 && q.starter != kNoAction && q.oppStun == 1)
			{
				bool anyLive = false, anyQuiet = false;
				for (size_t r = 0; r < shortlist && !anyLive; ++r)
				{
					const int i = ranked[r].second;
					if ((cases[i].nextInput & 0xF0) == 0)
						anyQuiet = true;
					else if (!hitMarginFail(i))
						anyLive = true;
				}
				if (!anyLive && anyQuiet)
				{
					strictEmpty = true;
					g_comboHold[g_b] = true;
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] decayHold bot %d age %d: no continuation lands in the live hitstun (%d, combo time %d) - holds\n", g_b, g_combo[g_b].age, liveOppHitstun, liveOppComboTime);
				}
			}
			if (!gateOn && g_debugFollow > 0 && g_comboGateHard > 0 && q.starter != kNoAction)
			{
				// which check turned each shortlisted option away (spacing at x4, air, fitness, requirement 0-11)
				int why[16] = {}, whySp[3] = {}, shown = 0;
				const Case& qq = q;
				for (size_t r = 0; r < shortlist; ++r)
				{
					const int i = ranked[r].second;
					const Case& c = cases[i];
					const int off = placeOff(i, gateTol);
					if (off)
					{
						++why[0];
						if (off & 1) ++whySp[0];
						if (off & 2) ++whySp[1];
						if (off & 4) ++whySp[2];
						if (g_debugFollow >= 3 && shown < 8)
						{
							const uint16_t nx = NextMoveOf(cases, (size_t)i, m);
							++shown;
							LOG(1, "[BotRuntime] gate option %d: %s > %s rec dx %d selfY %d oppY %d, live dx %d selfY %d oppY %d, step edge %s\n", i, m.NameOf(c.selfAction),
								nx != kNoAction ? m.NameOf(nx) : "-", c.dx, c.selfY, c.oppY, qq.dx, qq.selfY, qq.oppY,
								nx != kNoAction && m.InStepEdge(c.selfAction, nx, qq.dx, qq.oppY > 0 ? 1 : 0) ? "holds the live spacing" : "no");
							if (nx != kNoAction)
							{
								const auto it = m.stepEdge[qq.oppY > 0 ? 1 : 0].find(((uint32_t)c.selfAction << 16) | nx);
								if (it != m.stepEdge[qq.oppY > 0 ? 1 : 0].end())
									LOG(1, "[BotRuntime]   measured: dx %d-%d, self height +%d/-%d, opp height +%d/-%d, outside %s%s\n", it->second.lo, it->second.hi,
										it->second.selfUp, it->second.selfDown, it->second.oppUp, it->second.oppDown,
										m.InStepHeight(c.selfAction, nx, qq.oppY > 0 ? 1 : 0, true, qq.selfY - c.selfY) ? "" : "self ",
										m.InStepHeight(c.selfAction, nx, qq.oppY > 0 ? 1 : 0, false, qq.oppY - c.oppY) ? "" : "opp");
							}
						}
						continue;
					}
					if (routeUnfit(i)) { ++why[1]; continue; }
					int before[14];
					memcpy(before, g_reqFails[g_b], sizeof(before));
					if (reqFail(i, g_gateRelax > 0 ? 2 : 0))
						for (int k = 0; k < 14; ++k)
							if (g_reqFails[g_b][k] != before[k]) { ++why[2 + k]; break; }
				}
				LOG(1, "[BotRuntime] gate empty bot %d starter %d age %d: %d options - spacing %d unfit %d req wall %d hitstun %d reaction %d object %d heat %d od %d reentry %d dxRate %d motion %d burstCut %d oppBurst %d wallUse %d sinceHit %d\n",
					g_b, (int)q.starter, g_combo[g_b].age, (int)shortlist, why[0], why[1], why[2], why[3], why[4], why[5], why[6], why[7], why[8], why[9], why[10], why[11], why[12], why[13], why[14]);
				LOG(1, "[BotRuntime] gate empty spacing split: dx %d selfY %d oppY %d (tolerance %d)\n", whySp[0], whySp[1], whySp[2], gateTol);
			}
			if (!gateOn)
				gateTol = (int)(g_comboGateTol * 10);
			// dropTryW: the options his recorded combo drops at are left out of the options while another option is there
			bool noDropTry = false;
			if (g_dropTryW > 0 && q.starter != kNoAction && q.oppStun == 1 && g_ageModel && g_ageModel->dropTry.size() == cases.size())
				for (size_t r = 0; r < shortlist && !noDropTry; ++r)
					noDropTry = !g_ageModel->dropTry[ranked[r].second] && (!gateOn || !outsideGate(ranked[r].second)) &&
						(g_dropTryCont <= 0 || ((size_t)ranked[r].second < g_ageModel->comboLeftHit.size() && g_ageModel->comboLeftHit[ranked[r].second] > 0));
			if (noDropTry && g_debugFollow > 0)
			{
				int flagged = 0;
				for (size_t r = 0; r < shortlist; ++r)
					flagged += g_ageModel->dropTry[ranked[r].second];
				if (flagged)
					LOG(1, "[BotRuntime] dropTry bot %d age %d: %d of %d shortlisted options drop in his recording - left out\n", g_b, g_combo[g_b].age, flagged, (int)shortlist);
			}
			bool stunOnly = false;
			if (!gateOn && g_gateStun > 0 && q.starter != kNoAction && q.oppStun == 1)
				for (size_t r = 0; r < shortlist && !stunOnly; ++r)
					stunOnly = cases[ranked[r].second].oppStun == 1;
			if (gateOn && ++g_perf[g_b].gateFiltered % 200 == 1)
				LOG(1, "[BotRuntime] bot %d: spacing filter on the options in a combo (%d searches so far)\n", g_b, g_perf[g_b].gateFiltered);
			for (size_t r = 0; r < shortlist && n < kOptions; ++r)
			{
				const int i = ranked[r].second;
				if (playedSeg >= 0 && i <= g_follow[g_b] && g_follow[g_b] - i < 120 && model->SegmentOf(i) == playedSeg)
					continue;
				if (gateOn && outsideGate(i))
					continue;
				if (stunOnly && cases[i].oppStun != 1)
					continue;
				if (noDropTry && g_ageModel->dropTry[i])
					continue;
				if (superOnly && !spendsSuper(i))
					continue;
				if (killOnly && (size_t)i < g_ageModel->comboLeftHit.size() && liveLeft(i) < (int)q.oppHp)
					continue;
				// gateStrict: nothing he recorded continues from near here - no button press of his invented into it
				// reachGuard (Kam: never an option that works in the recording but not live): with no option near the live spacing,
				// still none whose recording lands a hit soon from a spacing or height beyond the widened tolerance
				if (g_motionHard > 0 && q.starter != kNoAction && motionFail(i) && (g_motionHard < 2 || leadsToSpecial(i)))
					continue;   // motionHard
				// searchReach (2026-12-09, Kam's 12-03 mark 13): in a combo, an option whose next move he never went on to from
				// near the live spacing (reach of that move-to-move step, widened by reachTol) - after the far 5C the search took
				// 5C > 6A, which he only did from closer (tryall: 0 of 88 land from there)
				if (g_searchReach > 0 && q.oppStun == 1 && q.starter != kNoAction && cases[i].next != kNoAction && cases[i].next != cases[i].selfAction)
				{
					const auto rr = m.reach.find(((uint32_t)cases[i].selfAction << 16) | cases[i].next);
					const int tolR = (int)(g_reachTol * 10);
					const bool out = rr == m.reach.end() ? g_searchReach >= 2 : (q.dx < rr->second.lo - tolR || q.dx > rr->second.hi + tolR);
					if (g_debugFollow >= 2)
						LOG(1, "[BotRuntime] searchReach bot %d: option %d %s > %s, live dx %d, reach %d..%d%s\n", g_b, i, m.NameOf(cases[i].selfAction), m.NameOf(cases[i].next),
							(int)q.dx, rr == m.reach.end() ? 0 : (int)rr->second.lo, rr == m.reach.end() ? 0 : (int)rr->second.hi, out ? " - left out" : "");
					if (out)
						continue;   // 2: a step he went on with in fewer than 8 true combos is not known to reach at all
				}
				if (reachOn)
				{
					const Case& c = cases[i];
					const int tolR = (int)(g_comboGateTol * 10) * (1 << (int)g_gateWiden);
					if (abs(c.dx - q.dx) > tolR || abs(c.selfY - q.selfY) > tolR || abs(c.oppY - q.oppY) > tolR)
					{
						bool hitSoon = false;
						for (int k = 1; k < 40 && i + k < (int)cases.size() && cases[i + k].run >= k && !hitSoon; ++k)
							hitSoon = cases[i + k].oppHp < cases[i + k - 1].oppHp;
						if (hitSoon)
							continue;
					}
				}
				if (!failsOf.empty() && failsOf[r] > fewest)
					continue;
				if (strictEmpty && (cases[i].nextInput & 0xF0) != 0)
					continue;
				bool fresh = true;
				for (int k = 0; k < n && fresh; ++k)
					fresh = abs(i - option[k]) >= kSameMoment;
				if (fresh)
				{
					option[n] = i;
					optionCost[n] = ranked[r].first;
					++n;
				}
			}
			// routeCommit 5 (2026-11-25): at the commit point the options are his combos from the same opener, at
			// the live combo's age, closest first - whole routes that start like this one (the 11-23 coverage
			// oracle: the best of 20 such routes cut Heythan's Ragna's drops 29 -> 12%), not the frames that
			// look most like now.
			if (commitPoint && g_routeCommit >= 5 && q.starter != kNoAction)
			{
				const auto starts = model->comboStarts.find(q.starter);
				if (starts != model->comboStarts.end())
				{
					const int age = (std::max)(0, g_combo[g_b].age);
					std::vector<std::pair<float, int>> cand;
					for (uint32_t s0 : starts->second)
					{
						const int sAt = (int)s0 + age;
						if (sAt >= (int)cases.size() || cases[sAt].run < age || cases[sAt].starter != q.starter)
							continue;
						cand.emplace_back(Cost(cases[sAt], q) + Context(cases, sAt, q), sAt);
					}
					int reqBefore[14];
					memcpy(reqBefore, g_reqFails[g_b], sizeof(reqBefore));
					const size_t candAll = cand.size();
					std::vector<std::pair<float, int>> candTimed;   // left out only by reqSinceHit (killRelax below)
					if (anyReq)
					{
						if (g_killRelax > 0 && g_killRoute > 0 && q.oppHp > 0)
							for (const auto& c2 : cand)
								if (reqFail(c2.second) && !reqFail(c2.second, 1))
									candTimed.push_back(c2);
						cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return reqFail(c2.second); }), cand.end());
					}
					// wallCommit (2026-12-09, Kam's 12-03 mark 11): the wall requirement at the route commit only - the route chosen at
					// the combo's start was recorded near the corner and whiffed midscreen (2C from 485 px). reqWallUse everywhere fixed
					// it but cost _24 Combos -7 (its projectile combos mid-search); here it only chooses among whole routes
					if (g_wallCommit > 0 && g_reqWallUse <= 0)
						cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) {
							const Case& c = cases[c2.second];
							return (size_t)c2.second < m.wallUse.size() && m.wallUse[c2.second] &&
								kWall - (q.selfX + q.dx) > kWall - (c.selfX + c.dx) + (int)(g_wallCommit * 10); }), cand.end());
					if (g_debugFollow > 0)
					{
						char buf[160]; int len = 0;
						for (int r = 0; r < 14; ++r)
							if (g_reqFails[g_b][r] != reqBefore[r])
							{
								len += snprintf(buf + len, sizeof(buf) - len, " req%d:%d", r, g_reqFails[g_b][r] - reqBefore[r]);
								len = (std::min)(len, (int)sizeof(buf) - 1); // the length it wanted can pass the array
							}
						buf[len] = 0;
						LOG(1, "[BotRuntime] commitReq bot %d age %d: %d routes, %d left after requirements -%s\n", g_b, g_combo[g_b].age, (int)candAll, (int)cand.size(), buf);
						if (g_debugFollow >= 2)
							for (const auto& c2 : cand)
								LOG(1, "[BotRuntime] commitCand bot %d case %d cost %.1f\n", g_b, c2.second, c2.first);
					}
					// dropTryW: his routes whose recorded combo drops at this frame (Kam's mark 37), while another route is there
					// dropSpare: one dropped recording does not outweigh his rate for that next move - the erase waits for followRate
					// below, which keeps the flagged routes of the best next-move group (mark 15: 5C went on 22 of 27, its one whiff was left out)
					auto dropTryErase = [&](auto spare) {
						auto goesOn = [&](int i) { return g_dropTryCont <= 0 || ((size_t)i < g_ageModel->comboLeftHit.size() && g_ageModel->comboLeftHit[i] > 0); };
						if (!(g_dropTryW > 0 && q.oppStun == 1 && g_ageModel && g_ageModel->dropTry.size() == cases.size() &&
							std::any_of(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return !g_ageModel->dropTry[c2.second] && goesOn(c2.second); })))
							return;
						const size_t before = cand.size();
						cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return g_ageModel->dropTry[c2.second] != 0 && !spare(c2.second); }), cand.end());
						if (g_debugFollow > 0 && before != cand.size())
							LOG(1, "[BotRuntime] dropTry bot %d age %d: %d of %d routes drop in his recording - left out%s\n", g_b, g_combo[g_b].age, (int)(before - cand.size()), (int)before, g_dropSpare > 0 ? " (after followRate)" : "");
					};
					bool dropPending = g_dropSpare > 0;
					if (!dropPending && g_dropTryW > 0 && q.oppStun == 1 && g_ageModel && g_ageModel->dropTry.size() == cases.size() &&
						std::any_of(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return !g_ageModel->dropTry[c2.second] &&
							(g_dropTryCont <= 0 || ((size_t)c2.second < g_ageModel->comboLeftHit.size() && g_ageModel->comboLeftHit[c2.second] > 0)); }))
					{
						const size_t before = cand.size();
						cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return g_ageModel->dropTry[c2.second] != 0; }), cand.end());
						if (g_debugFollow > 0 && before != cand.size())
							LOG(1, "[BotRuntime] dropTry bot %d age %d: %d of %d routes drop in his recording - left out\n", g_b, g_combo[g_b].age, (int)(before - cand.size()), (int)before);
					}
					// killRoute: when one of his routes from here deals the opponent's whole remaining life (his true combo ahead,
					// life / 64; reqGauge has already left out the ones spending heat the bot lacks), only those
					// Kam (11-29): label each of his combos from here with the damage it still deals (scaled to the live combo's
					// damage scaling), and when one kills, take one of those - his usual pick among them (the weighted choice below).
					// A bot without route models commits a route only for this.
					const bool killOnlyCommit = g_routeScore > 0 && !model->routeScorer;
					// Kam's mark 33 was a time-out: the "killing" route needed ~400 frames with ~370 left on the clock. A kill counts only
					// when it fits the round clock (it stops in hitstop and freezes: ~0.63 of a recorded frame each, 0.65 kept).
					const int clockLeft = g_gameVals.pMatchTimer ? (int)*g_gameVals.pMatchTimer : 1000000;
					auto routeLeftLive = [&](int i) { const int rec = (std::max)(1, (int)cases[i].oppProration), live = q.oppProration ? (int)q.oppProration : 100;
						if (routeLength(i) * 0.65f > (float)clockLeft)
							return 0;   // the clock runs out first
						// an Astral Heat in the route counts only when the game offers it now (mark 21, 12-09: 5B > 5C > AstralHeat
						// was picked as the kill off match point and came out as Assault)
						if (!q.astral)
							for (int k = 0, n = routeLength(i); k < n && i + k < (int)cases.size(); ++k)
								if (cases[i + k].astral && strstr(m.NameOf(cases[i + k].selfAction), "AstralHeat"))
									return 0;
						return (int)g_ageModel->KillLeft()[i] * (std::min)(rec, live) / rec; };
					if (killOnlyCommit && (g_killRoute <= 0 || !g_ageModel || g_ageModel->comboLeftHit.size() != cases.size()))
						cand.clear();
					// killRelax (2026-12-09, Kam's 12-03 mark 2): reqSinceHit left out every route that kills (1006 of 1020 - his DP
					// hit a few frames later into the move than the bot's did), and the 7 kept dealt 7/64 of the 12/64 left. The
					// same inputs from that moment kill (tryall: DP > 2nd > 3rdTate > MidAssault, 4 of 4): when no kept route kills,
					// the killing routes that only the hit timing left out come back - their next hits still pass the margin test.
					if (g_killRelax > 0 && g_killRoute > 0 && q.oppHp > 0 && !candTimed.empty() && g_ageModel && g_ageModel->comboLeftHit.size() == cases.size() &&
						std::none_of(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return routeLeftLive(c2.second) >= (int)q.oppHp + (int)g_killMargin; }))
					{
						// killRelax 2: not waived but aligned - his follow-ups cancel from the hit, so the route is joined at its
						// frame as long after its own hit as the live one is (waiving it, the route's 2nd and 3rd hits came late
						// and Jin teched out of the crash the recording bounced off), and checked again with every requirement
						size_t back = 0;
						for (const auto& c2 : candTimed)
						{
							int at = c2.second;
							if (g_killRelax >= 2)
							{
								if (g_sinceHit[g_b] >= 255 || (size_t)at >= m.sinceHit.size() || m.sinceHit[at] >= 255)
									continue;
								const int d = g_sinceHit[g_b] - (int)m.sinceHit[at];
								const int to = at + d;
								if (to < 0 || to >= (int)cases.size() || (d > 0 ? cases[to].run < d : cases[at].run < -d) ||
									cases[to].selfAction != q.selfAction || cases[to].starter != q.starter || reqFail(to))
									continue;
								// and where routeBreak keeps it: heights within comboGateTol, spacing within it or his reach
								const Case& rc2 = cases[to];
								const int tol2 = (int)(g_comboGateTol * 10);
								bool dxOk = abs(rc2.dx - q.dx) <= tol2;
								if (!dxOk && ((int)g_stepEdges & 1))
								{
									const uint16_t nx = NextMoveOf(cases, (size_t)to, m);
									dxOk = nx != kNoAction && m.InStepEdge(rc2.selfAction, nx, q.dx, q.oppY > 0 ? 1 : 0);
								}
								if (!dxOk && g_breakReach > 0 && rc2.next != kNoAction && rc2.next != rc2.selfAction)
								{
									const auto it = m.reach.find(((uint32_t)rc2.selfAction << 16) | rc2.next);
									dxOk = it != m.reach.end() && q.dx >= it->second.lo && q.dx <= it->second.hi;
								}
								if (!dxOk || abs(rc2.selfY - q.selfY) > tol2 || abs(rc2.oppY - q.oppY) > tol2)
									continue;
								at = to;
							}
							if (routeLeftLive(at) >= (int)q.oppHp + (int)g_killMargin)
								cand.emplace_back(c2.first, at), ++back;
						}
						g_routeRelaxed[g_b] = back > 0 && g_killRelax < 2;
						if (g_debugFollow > 0 && back)
							LOG(1, "[BotRuntime] killRelax bot %d age %d: %d killing routes left out only by the hit timing - back in\n", g_b, g_combo[g_b].age, (int)back);
					}
					// stepEdges 3 (Kam 12-09: "always know if it'll work"): every step left in the route - each of his hits
					// and the attack after it - at his spacing moved by how far the live one is from his now, inside the
					// measured spacing of that step (unmeasured steps pass). When some routes fit all the way, only those.
					if (((int)g_stepEdges & (4 | 128)) && cand.size() > 1)
					{
						auto fits = [&](int at) {
							const int shift = abs((int)q.dx) - abs((int)cases[at].dx);
							// stepEdges 128: the opponent's distance to the wall behind him, his at each hit moved as the live one is from his now
							const int wallShift = (kWall - (q.selfX + q.dx)) - (kWall - (cases[at].selfX + cases[at].dx));
							const int len = routeLength(at);
							for (int k = 0; k < len && at + k < (int)cases.size() && (size_t)(at + k) < m.sinceHit.size(); ++k)
							{
								const int j = at + k;
								if (m.sinceHit[j] != 0 || (k > 0 && m.sinceHit[j - 1] == 0))
									continue;   // his hits only (the first frame of each)
								const uint16_t nx = NextMoveOf(cases, (size_t)j, m);
								if (nx == kNoAction)
									continue;
								const int air = cases[j].oppY > 0 ? 1 : 0;
								if (((int)g_stepEdges & 128) && m.PastStepWall(cases[j].selfAction, nx, air, kWall - (cases[j].selfX + cases[j].dx) + wallShift))
									return false;
								if (!((int)g_stepEdges & 4))
									continue;
								const auto it = m.stepEdge[air].find(((uint32_t)cases[j].selfAction << 16) | nx);
								if (it == m.stepEdge[air].end())
								{
									if ((int)g_stepEdges & 8)
										return false;   // 4: a step never measured is not known to work
									continue;
								}
								const int dx = abs((int)cases[j].dx) + shift;
								if (dx < it->second.lo || dx > it->second.hi)
									return false;
							}
							return true;
						};
						const size_t before = cand.size();
						std::vector<std::pair<float, int>> fit;
						for (const auto& c2 : cand)
							if (fits(c2.second))
								fit.push_back(c2);
						if (!fit.empty() && fit.size() < cand.size())
							cand.swap(fit);
						if (g_debugFollow > 0)
							for (size_t k = 0; k < cand.size() && k < 6; ++k)
							{
								char seq[300]; int len = 0;
								const int at = cand[k].second, n = routeLength(at);
								for (int i = 0; i < n && at + i < (int)cases.size() && len < 280; ++i)
									if (i == 0 || (cases[at + i].selfAction != cases[at + i - 1].selfAction && !m.IsCommon(cases[at + i].selfAction)))
									{
										len += snprintf(seq + len, sizeof(seq) - len, " %s", m.NameOf(cases[at + i].selfAction));
										len = (std::min)(len, (int)sizeof(seq) - 1); // the length it wanted can pass the array
									}
								seq[len] = 0;
								LOG(1, "[BotRuntime] stepEdges route %d (|dx| %d, live %d):%s\n", at, abs((int)cases[at].dx), abs((int)q.dx), seq);
							}
						if (g_debugFollow > 0)
							LOG(1, "[BotRuntime] stepEdges bot %d age %d: %d of %zu routes fit the measured edges all the way%s\n", g_b, g_combo[g_b].age,
								(int)(fit.empty() ? 0 : cand.size()), before, fit.empty() ? " - none, all kept" : "");
					}
					if (g_killRoute > 0 && q.oppHp > 0 && !cand.empty() && g_ageModel && g_ageModel->comboLeftHit.size() == cases.size())
					{
						bool anyKill = false;
						for (const auto& c2 : cand)
							anyKill |= routeLeftLive(c2.second) >= (int)q.oppHp + (int)g_killMargin;
						if (g_debugFollow > 0)
						{
							int best = 0;
							for (const auto& c2 : cand)
								best = (std::max)(best, (int)g_ageModel->comboLeftHit[c2.second]);
							LOG(1, "[BotRuntime] killRoute bot %d: opponent life %d/64, best route deals %d/64 of %d routes%s\n", g_b, (int)q.oppHp, best, (int)cand.size(), anyKill ? " - killing routes only" : "");
						}
						if (anyKill)
							cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return routeLeftLive(c2.second) < (int)q.oppHp + (int)g_killMargin; }), cand.end());
						else if (killOnlyCommit)
							cand.clear();   // no killing route: a bot without route models plays as usual
					}
					// followRate goes before the spacing gate: his other answers from this opener were recorded at other
					// spacings and the gate alone left only the move that whiffs here (Rachel 6A > 5B on a high opponent)
					if (g_followRate > 0 && cand.size() > 1 && g_ageModel && g_ageModel->comboLeftHit.size() == cases.size())
					{
						const int nC = (int)cases.size();
						// what he did next = the next action of his. Keyed on his next button press instead (so that
						// j.C's own AtkAIR5C_Loop does not group every route the same): Rachel 28.3%, Division 22.9 vs
						// 21.9, worse (11-27); the action stays.
						// (nextPress 1: only an action that a new button press led to - j.C's AtkAIR5C_Loop starts with
						// no press and put every j.C route in one group, the dead ones too)
						auto nextOf = [&](int at) -> int {
							bool pressed = g_nextPress <= 0;
							for (int k = 1; k < 45 && at + k < nC && cases[at + k].run >= k; ++k)
							{
								if ((cases[at + k - 1].nextInput & 0xF0) & ~(cases[at + k - 2 >= 0 ? at + k - 2 : 0].nextInput & 0xF0))
									pressed = true;
								if (pressed && cases[at + k].selfAction != cases[at].selfAction)
									return cases[at + k].selfAction;
							}
							return -1;
						};
						// followHit: the frame that next move starts (-1 none) - "went on" = damage still landed from there
						auto nextAtOf = [&](int at) -> int {
							bool pressed = g_nextPress <= 0;
							for (int k = 1; k < 45 && at + k < nC && cases[at + k].run >= k; ++k)
							{
								if ((cases[at + k - 1].nextInput & 0xF0) & ~(cases[at + k - 2 >= 0 ? at + k - 2 : 0].nextInput & 0xF0))
									pressed = true;
								if (pressed && cases[at + k].selfAction != cases[at].selfAction)
									return at + k;
							}
							return -1;
						};
						std::vector<int> dm;
						for (uint32_t s0 : starts->second)
							if (g_burstCut <= 0 || s0 >= model->burstCut.size() || !model->burstCut[s0])
								dm.push_back(g_ageModel->comboLeftHit[s0]);
						if (dm.empty())
							dm.push_back(0);
						std::nth_element(dm.begin(), dm.begin() + dm.size() / 2, dm.end());
						const int med = dm[dm.size() / 2];
						
						std::map<int, std::pair<int, int>> byNext;   // next move -> (went on, seen)
						int on = 0, seen = 0;
						// his starts within 60 px of the live spacing, widened x2 / x4 until 8 are found
						for (int widen = 1; widen <= 4 && seen < 8; widen *= 2)
						{
							const int nearTol = (int)(g_comboGateTol * 20) * widen;
							byNext.clear(); on = seen = 0;
							for (uint32_t s0 : starts->second)
							{
								const int at = (int)s0 + age;
								if (at >= nC || cases[at].run < age || cases[at].starter != q.starter)
									continue;
								if (g_burstCut > 0 && s0 < model->burstCut.size() && model->burstCut[s0])
									continue;
								const Case& c = cases[at];
								if (abs(c.dx - q.dx) > nearTol || abs(c.selfY - q.selfY) > nearTol || abs(c.oppY - q.oppY) > nearTol)
									continue;
								int ok = 2 * (int)g_ageModel->comboLeftHit[s0] >= med;
								if (g_followHit > 0)
								{
									const int nAt = nextAtOf(at);
									ok = nAt >= 0 && ((size_t)nAt < g_ageModel->comboLeft.size() && g_ageModel->comboLeft[nAt] > 0 ||
										g_ageModel->comboLeftHit[nAt] > 0);
								}
								auto& b = byNext[nextOf(at)];
								b.first += ok; ++b.second; on += ok; ++seen;
							}
						}
						if (seen < 8 && g_debugFollow)
							LOG(1, "[BotRuntime] followRate bot %d starter %d age %d oppY %d: only %d near starts\n", g_b, (int)q.starter, age, (int)q.oppY, seen);
						if (seen >= 8)
						{
							const float prior = (float)on / seen;
							auto rate = [&](int at) {
								const auto it = byNext.find(nextOf(at));
								const int a = it == byNext.end() ? 0 : it->second.first, b = it == byNext.end() ? 0 : it->second.second;
								return (a + 2 * prior) / (b + 2);
							};
							float best = 0;
							for (const auto& c2 : cand)
								best = (std::max)(best, rate(c2.second));
							const size_t before = cand.size();
							const int keepTol = (int)(g_comboGateTol * 10);
							// only a next move he went on with at least half the time near here: the cut was a thin sample (mark 17: 1 of 2),
							// not a move that mostly drops at this spacing (Carl 2026-12-01, 5C at 252 px: a crouch > jump > air dash route
							// at 0/1 kept over 6C at 7/7; Zubreska 2C: a jump route at 4/16 kept over 5D)
							auto nearLive = [&](int at) { const Case& c = cases[at];
								const auto it = byNext.find(nextOf(at));
								return g_rateKeepNear > 0 && abs(c.dx - q.dx) <= keepTol && abs(c.selfY - q.selfY) <= keepTol && abs(c.oppY - q.oppY) <= keepTol
									&& it != byNext.end() && it->second.first > 0 && 2 * it->second.first >= it->second.second; };
							if (dropPending)
							{
								dropPending = false;
								// spared: a route into the best next move, while his routes into that move mostly go on (mark 15: a minority
								// drop); when most of them drop here (mark 37: 2B > 3C, 5 of 8), they stay out
								std::map<int, std::pair<int, int>> flagged;   // next move -> (flagged, routes)
								for (const auto& c2 : cand)
								{
									auto& f = flagged[nextOf(c2.second)];
									f.first += g_ageModel->dropTry[c2.second] != 0; ++f.second;
								}
								dropTryErase([&](int at) { const auto& f = flagged[nextOf(at)]; return rate(at) >= best - 1e-4f && 2 * f.first < f.second; });
							}
							cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) {
								return rate(c2.second) < best - g_followRate && !nearLive(c2.second); }), cand.end());
							if (g_debugFollow)
							{
								std::string txt;
								for (const auto& kv : byNext)
									txt += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second.first) + "/" + std::to_string(kv.second.second);
								LOG(1, "[BotRuntime] followRate bot %d starter %d age %d oppY %d: %d near starts, next moves%s; routes %d -> %d\n",
									g_b, (int)q.starter, age, (int)q.oppY, seen, txt.c_str(), (int)before, (int)cand.size());
							}
						}
					}
					if (dropPending)   // no rates here (fewer than 8 near starts, or one route): as without dropSpare
						dropTryErase([](int) { return false; });
					// the spacing / height filter of the plain search (comboGateHard) applies to these routes too: live,
					// routes recorded at another distance were committed and whiffed (2026-11-25, bot vs bot: spacing
					// was 53% of the drops of the committed routes against 20%)
					if (g_comboGateHard > 0)
					{
						const int baseTol = gateTol;
						bool routeNear = false;
						const int maxWiden = (std::max)({ 1, (int)g_routeWiden, 1 << (int)g_gateWiden });
						for (int widen = 1; widen <= maxWiden; widen *= 2)
						{
							gateTol = (int)(g_comboGateTol * 10) * widen;
							bool anyIn = false;
							for (const auto& c2 : cand)
								anyIn |= !outsideGate(c2.second);
							if (anyIn)
							{
								cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) { return outsideGate(c2.second); }), cand.end());
								routeNear = true;
								break;
							}
						}
						gateTol = baseTol;
						if (!routeNear && g_gateStrict > 0)
							cand.clear();   // gateStrict: no route of his near here - commit none, the search decides
					}
					// routeMinFrac: only recordings whose own true combo went on - those dealing less than this share of
					// the best candidate's true-combo damage from here are left out (his own drops are not copied)
					if (g_routeMinFrac > 0 && g_ageModel && g_ageModel->comboLeftHit.size() == cases.size())
					{
						int best = 0;
						for (const auto& c2 : cand)
							best = (std::max)(best, (int)g_ageModel->comboLeftHit[c2.second]);
						const int floor = (int)(best * g_routeMinFrac);
						if (best > 0)
							cand.erase(std::remove_if(cand.begin(), cand.end(), [&](const std::pair<float, int>& c2) {
								return (int)g_ageModel->comboLeftHit[c2.second] < floor; }), cand.end());
					}
					if (!cand.empty())
					{
						std::sort(cand.begin(), cand.end());
						n = 0;
						for (size_t r = 0; r < cand.size() && n < (int)g_routeOptions && n < kRouteOptions; ++r)
						{
							bool fresh = true;
							for (int k = 0; k < n && fresh; ++k)
								fresh = abs(cand[r].second - option[k]) >= kSameMoment;
							if (fresh)
							{
								option[n] = cand[r].second;
								optionCost[n] = cand[r].first;
								++n;
							}
						}
					}
				}
			}
			if (n > 0)
			{
				// Chosen with probability falling off with the distance from the best match: the
				// same situation gets the player's different answers at about the rate he gave
				// them, not one answer every time (same hit rate as always taking the best).
				float weight[kRouteOptions], total = 0;
				for (int k = 0; k < n; ++k)
				{
					weight[k] = expf(-(optionCost[k] - optionCost[0]) / (std::max)(g_temperature * g_variety[g_b], 0.01f));
					total += weight[k];
				}
				float roll = (Rand() % 100000) / 100000.0f * total;
				int k = 0;
				while (k + 1 < n && roll >= weight[k])
					roll -= weight[k++];
				// Switching costs the flow of a motion input or a string: only switch for a
				// clearly better match.
				bool keepFollow = !resyncEntry && followCost >= 0 && followCost <= optionCost[k] + (q.starter != kNoAction ? g_switchMarginCombo : g_switchMargin);
				// left only because his recording drops later, and nothing the search found is inside the spacing gate: the
				// followed recording is still the best fit, the fallback options are not combo moves from here (mark 48)
				// dropTryCont: nothing here goes on, so his own drop is what he did - keep following it (his mistake, not a stop)
				if (((g_dropKeep > 0 && !gateOn) || (g_dropTryCont > 0 && !noDropTry)) && dropResync && followCost >= 0)
				{
					keepFollow = true;
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] dropTry bot %d age %d: no option inside the gate - keeps following case %d\n", g_b, g_combo[g_b].age, followAt);
				}
				// not during a throw: the throw sets both players' places, the live spacing is not the combo's yet (mark 2)
				if (commitPoint && g_commitGate > 0 && followCost >= 0 && followAt >= 0 && followAt < (int)cases.size() && !m.IsThrow(q.selfAction))
				{
					const int tol = (int)(g_comboGateTol * 10);
					const Case& fc = cases[followAt];
					auto offLive = [&](const Case& c) { return abs(c.dx - q.dx) > tol || abs(c.selfY - q.selfY) > tol || abs(c.oppY - q.oppY) > tol; };
					// only for a route that does fit here: when the pick is off the live spacing as well, leaving the followed
					// recording trades it for a worse fit that routeBreak drops on the next frame (Zubreska 2B, 2026-12-01:
					// followed 2B > 5C left for a 2B > 5B route 1511 px off)
					if (offLive(fc) && !offLive(cases[option[k]]))
					{
						keepFollow = false;
						followCost = -1;   // not offered to the route scorer either
						if (g_debugFollow > 0)
							LOG(1, "[BotRuntime] commitGate bot %d age %d: followed case %d is off the live spacing - not kept\n", g_b, g_combo[g_b].age, followAt);
					}
				}
				const bool comboPick = q.starter != kNoAction;
				const int forced = comboPick ? g_forcePick[g_b] : -1;
				const int options = (std::min)(n, BotRuntime::kPickOptions - 1);
				const bool scoring = comboPick && g_pickScoreOn > 0 && model->pickScorer;
				const bool logging = comboPick && g_b == 0 && g_pickLogOn > 0;
				BotRuntime::PickRecord& work = g_pickWork[g_b];
				work.valid = 0;
				const bool routing = commitPoint && g_routeScore > 0 && model->routeScorer;
				if (logging || scoring || routing)
				{
					// every option as the scorer sees it: its cost terms, how the live fight
					// differs from the recorded frame, how long his combo went on from there
					auto fill = [&](BotRuntime::PickOption& o, int i, float cost, float prob, bool follow) {
						o.caseIndex = i;
						o.follow = follow ? 1 : 0;
						o.cost = cost;
						o.prob = prob;
						o.off = offPlan(i);
						memset(o.terms, 0, sizeof(o.terms));
						g_explainTerms = o.terms;
						Cost(cases[i], q);
						Context(cases, i, q);
						g_explainTerms = nullptr;
						const Case& c = cases[i];
						const float d[BotRuntime::kPickDeltas] = { (float)(q.dx - c.dx), (float)(q.selfX - c.selfX), (float)(q.selfY - c.selfY),
							(float)(q.oppY - c.oppY), (float)(q.selfTime - c.selfTime), (float)(q.oppTime - c.oppTime),
							(float)(q.helperDx - c.helperDx), (float)(q.helperDy - c.helperDy) };
						memcpy(o.delta, d, sizeof(d));
						o.next = c.next != kNoAction ? (int32_t)m.HashOfId(c.next) : 0;
						int left = 0, gap = 0;
						for (int dt = 1; dt <= 180 && i + dt < (int)cases.size() && !cases[i + dt - 1].last; ++dt)
						{
							if (cases[i + dt].oppStun == 1)
							{
								left = dt;
								gap = 0;
							}
							else if (++gap > 12)
								break;
						}
						o.hisLeft = left;
						int lowest = c.oppHp;
						for (int dt = 1; dt <= left; ++dt)
							lowest = (std::min)(lowest, (int)cases[i + dt].oppHp);
						const float e[BotRuntime::kPickExtras] = { (float)((c.oppHp - lowest) * 64), (float)(q.ownHelperOx - c.ownHelperOx),
							(float)(q.ownHelperOy - c.ownHelperOy), (float)(q.selfVy - c.selfVy), (float)(q.oppVy - c.oppVy),
							(float)(q.ownObjTime - c.ownObjTime), (float)(q.oppComboTime4 - c.oppComboTime4), (float)(q.oppProration - c.oppProration),
							(float)((size_t)i < model->oppHitstun.size() && g_liveOppHitstun[g_b] >= 0 ? g_liveOppHitstun[g_b] - (int)model->oppHitstun[i] : 0),
							(float)((size_t)i < model->routeMinMargin.size() ? model->routeMinMargin[i] : 255),
							(float)((size_t)i < model->routeNextMargin.size() ? model->routeNextMargin[i] : 255),
							(float)((size_t)i < model->routeHits.size() ? model->routeHits[i] : 0),
							(float)((size_t)i < model->selfLand.size() ? model->selfLand[i] : 120),
							(float)((size_t)i < model->oppLand.size() ? model->oppLand[i] : 120) };
						memcpy(o.extra, e, sizeof(e));
						for (int mk = 0; mk < BotRuntime::kPickMech && mk < kCaseMech; ++mk)
							o.mech[mk] = (float)((int)q.mech[mk] - (int)c.mech[mk]);
					};
					const float live[BotRuntime::kPickLive] = { (float)q.dx, (float)q.selfX, (float)q.selfY, (float)q.oppY, (float)q.selfTime,
						(float)q.oppTime, (float)q.selfVy, (float)q.oppVy, (float)q.ownHelperOx, (float)q.ownHelperOy, (float)q.ownObjTime,
						(float)q.oppComboTime4, (float)q.oppProration, (float)q.oppStun, (float)q.oppAir, (float)q.oppHp };
					memcpy(work.live, live, sizeof(live));
					work.n = 0;
					for (int o = 0; o < options; ++o)
						fill(work.opt[work.n++], option[o], optionCost[o], weight[o] / total, false);
					if (followCost >= 0)
						fill(work.opt[work.n++], followAt, followCost, keepFollow ? 1.0f : 0.0f, true);
					work.valid = 1;
				}
				if (scoring && work.n >= 2)
				{
					// the option the scorer rates best: still one of his own recordings
					float x[PickScorer::kFeatures];
					int best = 0;
					float bestScore = -1e30f;
					for (int j = 0; j < work.n; ++j)
					{
						PickScorer::Features(work, j, x);
						const float sc = model->pickScorer->Score(x);
						if (sc > bestScore)
						{
							bestScore = sc;
							best = j;
						}
					}
					if (work.opt[best].follow)
						keepFollow = true;
					else
					{
						k = best;
						keepFollow = false;
					}
				}
				if (commitPoint && g_routePick > 0 && g_routeCommit >= 5 && n > 0 && g_ageModel &&
					g_ageModel->oppHitstun.size() == cases.size() && g_liveOppHitstun[g_b] >= 0 && forced < 0)
				{
					int best = 0, bestDiff = 1 << 30;
					for (int j = 0; j < n; ++j)
					{
						const int diff = abs((int)g_ageModel->oppHitstun[option[j]] - g_liveOppHitstun[g_b]);
						if (diff < bestDiff)
							bestDiff = diff, best = j;
					}
					k = best;
					keepFollow = false;
				}
				if (routing && work.n >= 2)
				{
					float x[PickScorer::kFeatures];
					int best = -1, likeliest = 0;
					float bestDamage = -1e30f, bestP = -1;
					for (int j = 0; j < work.n; ++j)
					{
						PickScorer::Features(work, j, x);
						// routeScore 2: the scorer is a value (the route's strict damage / 1000): the highest wins
						float raw = 0;
						for (const auto& rs : model->routeScorers)
							raw += rs->Score(x);
						raw /= (float)(std::max)((size_t)1, model->routeScorers.size());
						const float p = g_routeScore >= 2 ? raw : 1.0f / (1.0f + expf(-raw));
						if (g_routeScore >= 2)
						{
							if (raw > bestDamage)
								bestDamage = raw, best = j;
							if (p > bestP)
								bestP = p, likeliest = j;
							continue;
						}
						if (p > bestP)
							bestP = p, likeliest = j;
						if (p >= g_routeScoreMin && work.opt[j].extra[0] > bestDamage)
							bestDamage = work.opt[j].extra[0], best = j;
					}
					// routeCommit 4: no route sure enough -> keep the recording followed and decide frame by frame
					bool noRoute = false;
					if (best < 0 && g_routeCommit >= 4)
					{
						noRoute = true;
						for (int j = 0; j < work.n; ++j)
							if (work.opt[j].follow)
								best = j;
					}
					if (best < 0)
						best = likeliest;
					g_routeNoCommit[g_b] = noRoute;
					++g_routeScored[g_b];
					const int before = keepFollow ? work.n - 1 : k;
					if (work.opt[best].follow)
						keepFollow = true;
					else
					{
						k = best;
						keepFollow = false;
					}
					if ((keepFollow ? work.n - 1 : k) != before)
						++g_routeScoreChanged[g_b];
				}
				if (forced >= 0 && forced < options)
				{
					k = forced;
					keepFollow = false;
				}
				else if (forced == options && followCost >= 0)
					keepFollow = true;
				if (logging && work.valid)
				{
					work.chosen = keepFollow && followCost >= 0 ? options : k;
					g_pickRec = work;
				}
#ifdef BBCF_DEV_TOOLS
				// Dev (2026-11-24): at a combo's first decisions, when the recording taken is more than
				// 30 px off the live spacing, where the well-spaced ones were lost ([ComboPick]).
				if (comboPick && g_comboPickLog > 0 && g_combo[g_b].age <= 6)
				{
					const int tol = 300;   // stored units: 0.1 px
					auto off = [&](int i) { return abs(cases[i].dx - q.dx); };
					const int chosen = keepFollow ? followAt : option[k];
					if (off(chosen) > tol)
					{
						int inRanked = 0, inShort = 0, inOpts = 0, bestShort = -1;
						for (size_t r = 0; r < ranked.size(); ++r)
							if (off(ranked[r].second) <= tol)
							{
								++inRanked;
								if (r < shortlist)
								{
									++inShort;
									if (bestShort < 0 || ranked[r].first < ranked[bestShort].first)
										bestShort = (int)r;
								}
							}
						for (int o2 = 0; o2 < n; ++o2)
							inOpts += off(option[o2]) <= tol;
						const char* why = inRanked == 0 ? "none sampled" : inShort == 0 ? "cut at the shortlist" : inOpts == 0 ? "lost at stage 2"
							: keepFollow ? "kept following" : "lost the roll";
						++g_comboPickWhy[g_b][inRanked == 0 ? 0 : inShort == 0 ? 1 : inOpts == 0 ? 2 : keepFollow ? 3 : 4];
						char line[700];
						int at = sprintf_s(line, "[ComboPick] bot %d: took %d px off (%s); scanned %zu%s, within 30 px: %d scanned, %d in the shortlist, %d options",
							g_b, off(chosen) / 10, why, ranked.size(), outOfTime ? " (deadline)" : "", inRanked, inShort, inOpts);
						if (bestShort >= 0 && at > 0)
						{
							// what made the taken one cheaper than the best well-spaced one: the biggest term differences
							float a2[kTerms] = {}, b2[kTerms] = {};
							g_explainTerms = a2; Cost(cases[chosen], q); Context(cases, chosen, q);
							g_explainTerms = b2; Cost(cases[ranked[bestShort].second], q); Context(cases, ranked[bestShort].second, q);
							g_explainTerms = nullptr;
							int order[kTerms];
							for (int t = 0; t < kTerms; ++t) order[t] = t;
							std::sort(order, order + kTerms, [&](int x, int y) { return (b2[x] - a2[x]) > (b2[y] - a2[y]); });
							at += sprintf_s(line + at, sizeof(line) - at, "; the well-spaced one costs more on:");
							for (int t = 0; t < 4 && at > 0 && at < (int)sizeof(line) - 40; ++t)
								if (b2[order[t]] - a2[order[t]] > 0.5f)
									at += sprintf_s(line + at, sizeof(line) - at, " %s +%.0f", kTermNames[order[t]], b2[order[t]] - a2[order[t]]);
						}
						LOG(1, "%s\n", line);
					}
					if (++g_comboPickSeen[g_b] % 200 == 0)
						LOG(1, "[ComboPick] bot %d: of the combo-entry picks taken 30+ px off: none sampled %d, cut at the shortlist %d, lost at stage 2 %d, kept following %d, lost the roll %d\n",
							g_b, g_comboPickWhy[g_b][0], g_comboPickWhy[g_b][1], g_comboPickWhy[g_b][2], g_comboPickWhy[g_b][3], g_comboPickWhy[g_b][4]);
				}
#endif
				if (keepFollow)
				{
					pick = followAt;
					pickCost = followCost;
				}
				else
				{
					pick = option[k];
					pickCost = optionCost[k];
					switched = true;
					g_commitLeft[g_b] = q.starter == kNoAction ? (int)g_commitFrames : 0;
				}
			}
		}
		if (g_pressWinLog > 0 && pick >= 0 && q.starter != kNoAction && q.oppStun == 1)
		{
			int b = -1;
			if (PressMiss(cases, pick, q, &b) >= 0)
			{
				PwTrack& t = g_pw[g_b];
				t.predBucket = b; t.predTick = t.tick; t.predSwitch = switched; t.predMin = g_pwTickMin[g_b]; t.predN = g_pwTickN[g_b]; t.predPath = g_pwPath[g_b];
			}
		}
		if (g_explain > 0 && pick >= 0)
		{
			float terms[kTerms] = {};
			g_explainTerms = terms;
			const float total = Cost(cases[pick], q) + Context(cases, pick, q);
			g_explainTerms = nullptr;
			auto hashOf = [&m](uint16_t id) -> uint32_t {
				for (const auto& e : m.actionIds)
					if (e.second == id)
						return e.first;
				return 0;
			};
			char line[1024];
			int at = sprintf_s(line, "[BotExplain] case %d %s total %.1f plan %.1f next %08X starter %08X:",
				pick, switched ? "switch" : "follow", total, offPlan(pick), hashOf(cases[pick].next), hashOf(cases[pick].starter));
			for (int t = 0; t < kTerms && at > 0 && at < (int)sizeof(line) - 32; ++t)
				if (terms[t] != 0)
					at += sprintf_s(line + at, sizeof(line) - at, " %s %.1f", kTermNames[t], terms[t]);
			LOG(1, "%s\n", line);
		}
		// This tick joins the live history (for the next ticks' cost).
		g_snaps[g_b][g_snapCount[g_b] % kHistory] = { q.selfAction, q.oppAction, q.dx };
		++g_snapCount[g_b];
		g_trace[g_b].pick = pick;
		g_trace[g_b].plan = planAction == kNoAction ? 0 : m.HashOfId(planAction);
		g_trace[g_b].pickNext = pick >= 0 && cases[pick].next != kNoAction ? m.HashOfId(cases[pick].next) : 0;
		// Being hit, often nothing recorded matches (no one acts in hitstun, so it costs nothing),
		// but a Burst decided for this combo must still be pressed.
		const bool burstDue = (g_burstGate > 0 || g_burstTopUp > 0 || g_burstHazard > 0 || g_burstLow > 0 || g_burstState > 0) && q.selfStun == 1 &&
			rx.armed && rx.comboFrames >= rx.delay && rx.presses < 10;
		const bool caDue = rx.caArmed && q.selfStun == 2 && q.heat >= 50 && rx.blockFrames >= rx.caDelay && rx.caPresses < 8;
		if (pick < 0 && !burstDue && !caDue)
			return -1;

		uint8_t input = 5;
		// the move the bot last switched recordings in, inside this combo (switch timing above)
		if (q.starter == kNoAction)
			g_switchedIn[g_b] = kNoAction, g_resyncedIn[g_b] = kNoAction;
		else if (switched)
			g_switchedIn[g_b] = q.selfAction;
		g_lastCommitPoint[g_b] = commitPoint;
		// the live hit of this frame, read before the previous values are overwritten (2026-12-09: hitAlign tested
		// currentHP < g_prevOppHp after this update - always false, it never fired in any measurement before)
		const bool liveHitNow = oppData && ((int)oppData->currentHP < g_prevOppHp[g_b] || (int)oppData->hitstun > g_prevOppHs[g_b] + 1);
		if (oppData)
			g_prevOppHp[g_b] = (int)oppData->currentHP, g_prevOppHs[g_b] = (int)oppData->hitstun;
		// routeCommit 3: the route is chosen there, and then decided frame by frame as usual; 4: committed
		// only when the route scorer found one sure enough
		if (commitPoint)
			g_routeLeft[g_b] = pick >= 0 && (g_routeCommit < 3 || (g_routeCommit >= 4 && !g_routeNoCommit[g_b])) ? routeLength(pick) : 0;
		g_routeNoCommit[g_b] = false;
		if (g_debugFollow > 0 && q.starter != kNoAction && g_combo[g_b].age <= 3)
			LOG(1, "[BotRuntime] commitDbg bot %d starter %d age %d commit %d pick %d next %d routeLeft %d follow %d oppY %d\n", g_b, (int)q.starter,
				g_combo[g_b].age, (int)commitPoint, pick, pick >= 0 ? (int)cases[pick].next : -1, g_routeLeft[g_b], g_follow[g_b], (int)q.oppY);
		if (pick >= 0)
		{
			// hitAlign: the live hit just landed; the recording's hit nearest to where it is
			if (g_hitAlign > 0 && q.starter != kNoAction && liveHitNow && pick == g_follow[g_b] + 1)
			{
				const int reach = (int)g_hitAlign;
				int best = -1, bestD = reach + 1;
				for (int d = -reach; d <= reach; ++d)
				{
					const int j = pick + d;
					if (j < 1 || j >= (int)cases.size() || cases[(std::max)(j, pick)].run < abs(d) + 1)
						continue;
					const bool hit = cases[j].oppHp < cases[j - 1].oppHp ||
						((size_t)j < m.oppHitstun.size() && m.oppHitstun[j] > m.oppHitstun[j - 1] + 1);
					if (hit && abs(d) < bestD)
						best = j, bestD = abs(d);
				}
				if (best >= 0 && best != pick)
				{
					pick = best;
					++g_hitAligns[g_b];
				}
			}
			// stunAlign (mark 12): held in a combo, the recording's opponent has d more frames of hitstun left than the
			// live one (Carl's Oiuchi throw: 59 recorded, 57 live) and its next press comes after plain dash / stand
			// frames: copying its timeline presses d frames late against the opponent's stun (5C landed on the 0
			// frame, he techs). Skip those d frames so the press comes at the stun it was recorded at.
			// Ground only: skipping jump frames moved Zubreska's j.D 40 px (the 5B after it whiffed).
			if (g_stunAlign > 0 && q.starter != kNoAction && q.oppStun == 1 && !q.selfAir && !q.oppAir && oppData && pick == g_follow[g_b] + 1 && (size_t)pick < m.oppHitstun.size())
			{
				const int d = (int)m.oppHitstun[pick] - (int)oppData->hitstun;
				bool ok = d > 0 && d <= (int)g_stunAlign && pick + d + 3 < (int)cases.size();
				for (int k = 1; ok && k <= d; ++k)
					ok = cases[pick + k].run >= k && m.IsCommon(cases[pick + k - 1].selfAction) && !(cases[pick + k - 1].nextInput & 0xF0) &&
						(size_t)(pick + k) < m.oppHitstun.size() && m.oppHitstun[pick + k] + 1 == m.oppHitstun[pick + k - 1] && cases[pick + k].oppHp == cases[pick].oppHp;
				int press = -1;
				for (int k = d; ok && k <= d + 3 && press < 0; ++k)
					if (cases[pick + k].run >= k && (cases[pick + k].nextInput & 0xF0))
						press = k;
				if (ok && press >= 0)
				{
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] stunAlign bot %d age %d: recorded stun %d live %d - skip %d to the press\n", g_b, g_combo[g_b].age, (int)m.oppHitstun[pick], (int)oppData->hitstun, d);
					pick += d;
					++g_hitAligns[g_b];
				}
			}
			// timeResync on a switch too (mark 46: the search landed 1 frame into his dash while the live dash was on its
			// first frame, so his 6C came on dash frame 14 instead of 15 - plain 6C, not Dash 6C): same move, up to
			// timeResync frames apart in it -> the frame of it the live character is on
			if (g_timeResync > 0 && pick != g_follow[g_b] + 1 && cases[pick].selfAction == q.selfAction &&
				(g_timeResync < 10 || (q.oppStun == 1 && q.selfAction < m.dashAction.size() && m.dashAction[q.selfAction])))   // timeResync 10+N: only in a dash inside a combo (neutral dashes: Carl lost ~7 drops)
			{
				const int d = (int)cases[pick].selfTime - (int)q.selfTime;
				const int to = pick - d;
				if (d != 0 && abs(d) <= (int)g_timeResync % 10 && to > 0 && to < (int)cases.size() && cases[to].selfAction == q.selfAction &&
					cases[to].selfTime == q.selfTime && (d > 0 ? cases[pick].run >= d : cases[to].run >= -d))
				{
					pick = to;
					++g_timeResyncs[g_b];
				}
			}
			const bool jumped = pick != g_follow[g_b] + 1;
			if (g_debugFollow >= 3 && jumped && q.starter != kNoAction)
				LOG(1, "[BotRuntime] switch bot %d age %d: case %d (%s t%d, opp stun %d) live %s t%d stun %d oppStun %d reqFail %d\n", g_b, g_combo[g_b].age, pick,
					m.NameOf(cases[pick].selfAction), (int)cases[pick].selfTime, (size_t)pick < m.oppHitstun.size() ? (int)m.oppHitstun[pick] : -1,
					m.NameOf(q.selfAction), (int)q.selfTime, liveOppHitstun, (int)q.oppStun, (int)reqFail(pick));
			g_follow[g_b] = pick;
			if (q.starter != kNoAction)
			{
				auto& range = g_comboSegs[g_b].try_emplace(m.SegmentOf(pick), pick, pick).first->second;
				range.first = (std::min)(range.first, pick);
				range.second = (std::max)(range.second, pick);
			}
			int at = pick;
			int ahead = g_evalLookahead >= 0 && BotEval::Testing() ? (int)g_evalLookahead : g_lead[g_b];
			// Rachel presses one frame further ahead whenever there is a delay to make up (2026-11-26, defend exams
			// at 2 frames of delay, ~420 first hits an arm: dropped 34.5 / 30.2 / 27.6% pressing 1 / 2 / 3 ahead, 26.5%
			// with no delay; her wind and specials take an input a frame early, not a frame late). The same +1 cost
			// Relius, Nine and Ragna 1.5-2 points.
			if (ahead > 0 && g_status[g_b].character == 3 /* Rachel */)
				++ahead;
			// airLead: while the bot is in the air, press that many frames further ahead (landing links take an early
			// input, not a late one; 2026-11-26, Relius's air openers dropped 9-24 points over his rate); negative =
			// later (2026-11-27: Rachel's air presses after j.C landed before her recovery ended)
			if (ahead > 0 && g_airLead != 0 && q.selfAir)
				ahead = (std::max)(0, ahead + (int)g_airLead);
			for (int k = 0; k < ahead && at + 1 < (int)cases.size() && !cases[at].last; ++k)
				++at;
			if (jumped || q.starter == kNoAction)
				g_motionLag[g_b] = 0, g_motionPressAt[g_b] = -1;
			if (jumped && g_motionLead > 0 && selfData && selfData->hitstop > 2 && (g_motionLeadAir <= 0 || q.selfAir))
			{
				int press = -1;
				for (int j = at; j < at + 8 && j < (int)cases.size() && (j == at || cases[j].run >= 1) && press < 0; ++j)
					if (cases[j].nextInput & 0xF0)
						press = j;
				int back = 0;
				while (press >= 0 && back < (int)g_motionLead && at - back - 1 >= 0 && cases[at - back].run >= 1 &&
					(cases[at - back - 1].nextInput & 0x0F) != 5 && (cases[at - back - 1].nextInput & 0x0F) != 0)
					++back;
				if (back > 0 && (press - at) + back < selfData->hitstop - 1)
					g_motionLag[g_b] = back, g_motionPressAt[g_b] = press;
			}
			if (g_motionLag[g_b] > 0)
			{
				const int lagged = at - g_motionLag[g_b];
				input = cases[(std::max)(0, lagged)].nextInput;
				if (lagged >= g_motionPressAt[g_b])
					g_motionLag[g_b] = 0, g_motionPressAt[g_b] = -1;
			}
			else
				input = cases[at].nextInput;
			// mechFlip 2 at the press: the recording starts, within the next frames, a move that needs a mechanics state the
			// live character is not in (Izanami's Barrier_Off needs the ribcage on; pressed with it off it is a Barrier_On and
			// the combo ends). The cost alone did not stop it: with the spacing gate empty the followed recording is kept
			// whatever it costs. Its buttons are not pressed (the direction is).
			if (g_mechFlip > 0 && g_mechFlipMode >= 2 && (input & 0xF0))
			{
				for (int j = at; j < at + 6 && j + 1 < (int)cases.size() && (j == at || cases[j].run >= 1); ++j)
				{
					const uint16_t nx = cases[j + 1].selfAction;
					if (nx == cases[j].selfAction || nx >= m.modeCol.size() || m.modeCol[nx] < 0)
						continue;
					const int k = m.modeCol[nx];
					if (nx != q.selfAction && (q.mech[k] != 0) != m.modeRareOn[k])
					{
						if (g_debugFollow > 0)
							LOG(1, "[BotRuntime] mechFlip bot %d: %s needs mechanics column %d %s - buttons 0x%02X not pressed\n", g_b, m.NameOf(nx),
								m.mechColumn[k], m.modeRareOn[k] ? "on" : "off", (int)(input & 0xF0));
						input &= 0x0F;
						++g_mechFlipStops[g_b];
					}
					break;
				}
			}
			if (g_spliceGuard > 0 && (jumped || g_spliceGuard >= 2) && g_lastDecided[g_b] >= 0 && input != (uint8_t)g_lastDecided[g_b] &&
				!(input & 0xF0 & ~(uint8_t)g_lastDecided[g_b]) && at + 1 < (int)cases.size() && !cases[at].last &&
				cases[at + 1].nextInput == (uint8_t)g_lastDecided[g_b])
			{
				input = (uint8_t)g_lastDecided[g_b];
				++g_spliceGuards[g_b];
			}
			// pressEdge (2026-12-04, Kam's 12-03 mark 1): the recording presses a button fresh here (not held on its frame
			// before) while the bot still holds it from the recording it left - the game sees no new press. play_guy's j.C
			// after a jump cancel: C pressed in hitstop by one recording, the switch to another whose own C comes right
			// after the jump, C never let go, no j.C, the combo dropped. Let go this frame; the press lands on the next.
			// Only on the frame it switches: following one recording, what it holds came from that recording. A button the
			// new recording does not hold on some frame from where it was joined up to the one sent is a press of its own.
			// 2 = only inside the bot's own combo: on every switch (1) it pressed more than its player, and the clips told
			// the bot apart 3 points more often on 24 of 38 bots (12-04 rescore, button presses 7.75 -> 8.03 against 6.53)
			if (g_pressEdge > 0 && (g_pressEdge < 2 || q.starter != kNoAction) && jumped && g_lastDecided[g_b] >= 0 && pick >= 1 && cases[at].run >= at - pick + 1)
			{
				uint8_t heldAll = 0xF0;
				for (int j = pick - 1; j < at; ++j)
					heldAll &= cases[j].nextInput;
				uint8_t held = (uint8_t)(input & 0xF0 & ~heldAll & (uint8_t)g_lastDecided[g_b]);
				// 3 = and only when that press starts an attack in the recording (an action other than the live one begins
				// within 8 frames): pe2 still re-pressed buttons his recording only kept held into nothing new, 7.75 -> 7.92
				// presses per clip against his 6.53, Feel -3 to -4 on 3 of 6 bots (12-04)
				if (held && g_pressEdge >= 3)
				{
					bool starts = false;
					for (int j = (std::max)(at, 1); j <= at + (int)g_pressEdgeWin && j < (int)cases.size() && cases[j].run >= j - at + 1 && !starts; ++j)
						// A new start in the recording: the same move again counts after the switch frame (j.C, jump cancel,
						// j.C: mark 1, 12-07); on the switch frame itself it must differ from the live move.
						starts = cases[j].selfAction != cases[j - 1].selfAction && (j > at || cases[j].selfAction != q.selfAction) && !m.IsCommon(cases[j].selfAction);
					if (!starts && g_debugFollow > 0)
					{
						std::string seq;
						for (int j = at; j <= at + (int)g_pressEdgeWin && j < (int)cases.size(); ++j)
						{
							char one[96];
							sprintf_s(one, " %d:%s%s(r%d,in%02X)", j - at, m.NameOf(cases[j].selfAction), m.IsCommon(cases[j].selfAction) ? "*" : "", cases[j].run, (int)cases[j].nextInput);
							seq += one;
						}
						LOG(1, "[BotRuntime] pressEdge bot %d: buttons 0x%02X held, no attack starts within %d frames - kept held; live %s; recording:%s\n", g_b, (int)held, (int)g_pressEdgeWin, m.NameOf(q.selfAction), seq.c_str());
					}
					if (!starts)
						held = 0;
				}
				if (held)
				{
					input &= (uint8_t)~held;
					++g_pressEdges[g_b];
					if (g_debugFollow > 0)
						LOG(1, "[BotRuntime] pressEdge bot %d: buttons 0x%02X held from the last recording, let go for the fresh press\n", g_b, (int)held);
				}
			}
			if (g_throwReach > 0 && q.starter == kNoAction && !q.selfAir && (input & 0xF0))
			{
				if (m.throwReachDx < 0)
				{
					// his throws: a throw action starting, grabbed when the opponent is in LockWait within 15 frames
					std::vector<int> ok;
					for (size_t i = 1; i + 15 < cases.size(); ++i)
					{
						if (cases[i].run < 1 || cases[i].selfAction == cases[i - 1].selfAction)
							continue;
						const char* an = m.NameOf(cases[i].selfAction);
						if (!strstr(an, "Throw") || strstr(an, "Exe") || strstr(an, "Air"))
							continue;
						for (int u = 0; u < 15 && cases[i + u].run >= u; ++u)
							if (!strcmp(m.NameOf(cases[i + u].oppAction), "CmnActLockWait")) { ok.push_back(abs((int)cases[i].dx)); break; }
					}
					std::sort(ok.begin(), ok.end());
					m.throwReachDx = ok.size() < 20 ? 0 : ok[ok.size() * 9 / 10];
					LOG(1, "[BotRuntime] throwReach: %d grabbing throws, 90%% from under %d.%d px\n", (int)ok.size(), m.throwReachDx / 10, m.throwReachDx % 10);
				}
				if (m.throwReachDx > 0 && abs((int)q.dx) > m.throwReachDx + (int)(g_throwReach * 10))
				{
					const int lead = (std::max)(1, g_evalLookahead >= 0 && BotEval::Testing() ? (int)g_evalLookahead : g_lead[g_b]);
					for (int k = 0; k <= lead + 2 && pick + k < (int)cases.size() && (k == 0 || cases[pick + k].run >= k); ++k)
					{
						const char* an = m.NameOf(cases[pick + k].selfAction);
						if (pick + k > 0 && cases[pick + k].selfAction != cases[pick + k - 1].selfAction && strstr(an, "Throw") && !strstr(an, "Exe") && !strstr(an, "Air"))
						{
							if (g_debugFollow > 0)
								LOG(1, "[BotRuntime] throwReach bot %d: %s in %d f from %d px, his throws grab from under %d - walk in\n", g_b, an, k, abs((int)q.dx) / 10, m.throwReachDx / 10);
							input = 6;   // facing-relative forward, no buttons
							++g_throwWalks[g_b];
							break;
						}
					}
				}
			}
			if (g_lostBlock > 0 && pickCost >= g_lostBlock && input == 5 && q.selfStun == 0 && !q.selfAir &&
				q.oppAction != cases[pick].oppAction)
				input = 1;   // facing-relative down-back, mirrored below like any recorded input
			{
				PrevY& h = g_prevY[g_b];
				for (int k = 7; k > 0; --k)
					h.sent[k] = h.sent[k - 1];
				h.sent[0] = (uint8_t)(input & 0x0F);
				h.sentN = (uint8_t)(std::min)(8, h.sentN + 1);
			}
			g_lastDecided[g_b] = input;   // contAhead: facing-relative, as the cases hold it
			g_lastAhead[g_b] = ahead;
			if (model->rawDirections && self.facingLeft)
				input = MirrorDirection(input);
		}
		if ((g_burstGate > 0 || g_burstTopUp > 0 || g_burstHazard > 0 || g_burstLow > 0 || g_burstState > 0) && q.selfStun == 1)
		{
			// Burst = A+B+C+D pressed together while being hit: the four buttons must go down on
			// the same frame, so let go of everything for a frame first (and try twice).
			if (rx.armed && rx.comboFrames >= rx.delay && rx.presses < 10)
			{
				const bool release = rx.presses == 0 || rx.presses == 5;
				if (rx.presses == 0)
					LOG(1, "[BotBurst] bot %d Bursts %d frames into the combo (life %d, action %u)\n", g_b, rx.comboFrames, self.hp, self.action);
				input = (uint8_t)(release ? (input & 0x0F) : ((input & 0x0F) | 0xF0));
				++rx.presses;
			}
			else if ((input & 0xF0) == 0xF0 && (g_burstGate > 0 || g_burstHazard > 0 || g_burstState > 0 || (g_burstLow > 0 && q.selfHp < 47)))
				input &= 0x0F;   // his recordings' own Bursts: the gate decides instead
		}
		if (caDue)
		{
			// Counter Assault = 6 + A+B in blockstun: both buttons on the same frame, so a frame with nothing first (twice)
			const bool release = rx.caPresses == 0 || rx.caPresses == 4;
			const uint8_t forward = model->rawDirections && self.facingLeft ? 4 : 6;
			input = (uint8_t)(release ? forward : (forward | 0x30));
			if (rx.caPresses == 0)
				LOG(1, "[BotCA] bot %d Counter Assaults %d frames into the block sequence\n", g_b, rx.blockFrames);
			++rx.caPresses;
		}
		if (q.selfAction == m.caAction)
			rx.caArmed = false;
		if ((q.selfAction == m.burstAction[0] || q.selfAction == m.burstAction[1]) && rx.armed)
		{
			if (rx.presses > 0)
				LOG(1, "[BotBurst] bot %d Burst came out after %d presses\n", g_b, rx.presses);
			rx.armed = false;
		}
		// decayHold: once none of his continuations can land in the live hitstun, the combo is over for the bot - it presses
		// no button until the opponent is out of hitstun (the followed recordings would each press their timed-for-more hit)
		if (g_comboHold[g_b])
		{
			if (q.starter == kNoAction || q.oppStun != 1)
				g_comboHold[g_b] = false;
			else if (input >= 0)
				input &= 0x0F;
		}
		return input;
	}
}

namespace
{
	// Fight log: when BBCF_IM\ReplayAI\Logs exists, every live decision of a bot goes to
	// Logs\fight_<bot>_<time>.csv (the BotEval columns, so the same tools read it), to look up
	// afterwards exactly what it did at a moment that looked wrong. At most an hour per file.
	FILE* g_fightLog[kBots] = {};
	int g_fightLogRows[kBots] = {};
	int g_fightLogChecked[kBots] = {};
	std::wstring g_fightLogName[kBots];   // the open log's file name (BotNotes writes it next to each note)
	uint64_t g_fightLogBot[kBots] = {};
	// The match a fight log is in, to write a "match" line whenever it changes.
	struct LoggedMatch { int mode = -2, round = 0; int selfChar = -1, oppChar = -1; };
	LoggedMatch g_loggedMatch[kBots];
	uint32_t g_loggedRollbacks[kBots] = {}, g_loggedResim[kBots] = {};

	void CloseFightLog(int b)
	{
		if (g_fightLog[b])
			fclose(g_fightLog[b]);
		g_fightLog[b] = nullptr;
		g_fightLogRows[b] = 0;
	}

	void FightLog(const Model* model, const CharData* self, const CharData* opp, int input, float cost, bool switched)
	{
		const Status& st = g_status[g_b];
		if (g_fightLog[g_b] && (g_fightLogBot[g_b] != st.steamId || g_fightLogRows[g_b] >= 216000))
			CloseFightLog(g_b);
		if (!g_fightLog[g_b])
		{
			// check for the folder now and then, not every frame
			if (++g_fightLogChecked[g_b] % 600 != 1)
				return;
			const std::wstring folder = GamePathW(L"BBCF_IM\\ReplayAI\\Logs");
			if (GetFileAttributesW(folder.c_str()) == INVALID_FILE_ATTRIBUTES)
				return;
			SYSTEMTIME t;
			GetLocalTime(&t);
			wchar_t name[160];
			swprintf_s(name, L"\\fight_%llu_%d_%04d%02d%02d-%02d%02d%02d_%d.csv", (unsigned long long)st.steamId, st.character,
				t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, g_b);
			g_fightLogName[g_b] = name + 1;   // without the leading backslash
			// shared for reading: the tools read a fight's log while the bot is still in it
			g_fightLog[g_b] = _wfsopen((folder + name).c_str(), L"wb", _SH_DENYWR);
			if (!g_fightLog[g_b])
			{
				g_fightLog[g_b] = nullptr;
				return;
			}
			g_fightLogBot[g_b] = st.steamId;
			fprintf(g_fightLog[g_b], "job,file,window,kind,round,frame,bot,self_action,opp_action,self_hp,opp_hp,self_x,opp_x,self_y,opp_y,"
				"self_hitstun,opp_hitstun,self_blockstun,opp_blockstun,used_input,table_prev,bot_input,self_od,opp_od,cost,switched,"
				"self_heat,opp_heat,clock,src_replay,src_frame,src_date,plan,starter,counter,od_on,astral,"
				"opp_helper,opp_helper_dx,opp_helper_dy,opp_helper_live,opp_helpers,own_helper,own_helper_dx,own_helper_dy,own_helpers,"
				"gauge0,gauge1,gauge2,gauge3,gauge4,own_obj,own_obj_dx,own_obj_flags,own_obj_hp,"
				// Execution, frame by frame (2026-11-24): the game mode, the training input delay,
				// the input the character actually used this frame and the one the player used on
				// the recorded frame it is matched to (both forward = 6; equal = the recording
				// played exactly), and the rollbacks re-simulated since the row before.
				"mode,delay,char_input,rec_input,rollbacks,resim_frames,"
				// What sets the hitstun a hit gives (2026-11-25): both sides' frames into their
				// action and hitstop, how the last hit landed (BotData::SideFlags: counter, Fatal,
				// airborne), and the opponent's combo as the game keeps it (time, proration, hits) -
				// the recordings hold the same, so a live combo and its recording compare field by field.
				"self_atime,opp_atime,self_hitstop,opp_hitstop,self_flags,opp_flags,opp_combo_time,opp_proration,opp_hits\n");
			g_loggedMatch[g_b] = LoggedMatch();
		}
		const int round = *(const int*)(GetBbcfBaseAdress() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
		// the PC's clock, so a moment noted while watching (game paused or not) can be found
		SYSTEMTIME now;
		GetLocalTime(&now);
		// A "match" line whenever the match changes (a new one starts, other characters): which
		// session a row belongs to, without the DEBUG.txt of that night.
		const int mode = g_gameVals.pGameMode ? *g_gameVals.pGameMode : -1;
		const int delay = GetBattleInputDelayFrames();
		{
			LoggedMatch& lm = g_loggedMatch[g_b];
			const LoggedMatch cur = { mode, round, self->charIndex, opp->charIndex };
			if (cur.mode != lm.mode || cur.selfChar != lm.selfChar || cur.oppChar != lm.oppChar || cur.round < lm.round)
			{
				fprintf(g_fightLog[g_b], "match,%02d:%02d:%02d,%d,mode=%d,self_char=%d,opp_char=%d,delay=%d,build=%s%s\n",
					now.wHour, now.wMinute, now.wSecond, g_fightLogRows[g_b], mode, self->charIndex, opp->charIndex, delay,
					BUILD_GIT_HASH, BUILD_GIT_DIRTY ? "-dirty" : "");
				PerformanceMonitor::RollbackTotals(&g_loggedRollbacks[g_b], &g_loggedResim[g_b]);
			}
			lm = cur;
		}
		fprintf(g_fightLog[g_b], "0,live,0,live,%d,%d,1,%08X,%08X,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,0,%d,%d,%d,%.1f,%d,%d,%d,%02d:%02d:%02d,",
			round, g_fightLogRows[g_b], BotData::HashAction(self->currentAction), BotData::HashAction(opp->currentAction),
			self->currentHP, opp->currentHP, self->position_x, opp->position_x, self->position_y, opp->position_y,
			(int)self->hitstun, (int)opp->hitstun, (int)self->blockstun, (int)opp->blockstun, input, input,
			self->overdriveMeter, opp->overdriveMeter, cost, switched ? 1 : 0, self->heatMeter, opp->heatMeter, now.wHour, now.wMinute, now.wSecond);
		// The recording followed (its database id, the frame in it, its date): the tool opens it
		// to show what the player did in the situation the bot copied.
		const Trace& tr = g_trace[g_b];
		const int seg = model && tr.pick >= 0 ? model->SegmentOf(tr.pick) : -1;
		if (seg >= 0 && seg < (int)model->segFile.size())
			fprintf(g_fightLog[g_b], "%s,%d,%d,", model->segFile[seg].c_str(), tr.pick - (int)model->segStart[seg], model->segDate[seg]);
		else
			fprintf(g_fightLog[g_b], ",-1,0,");
		fprintf(g_fightLog[g_b], "%08X,%08X,%d,%d,%d,%08X,%d,%d,%d,%d,%08X,%d,%d,%d,%d,%d,%d,%d,%d,%08X,%d,%d,%d,",
			tr.plan, tr.starter, tr.counter, tr.odOn, tr.astral, tr.oppHelper, tr.oppHelperDx, tr.oppHelperDy, tr.oppHelperLive, tr.oppHelpers,
			tr.ownHelper, tr.ownHelperDx, tr.ownHelperDy, tr.ownHelpers, tr.gauge[0], tr.gauge[1], tr.gauge[2], tr.gauge[3], tr.gauge[4],
			tr.ownObj, tr.ownObjDx, tr.ownObjFlags, tr.ownObjHp);
		// the player's input on the recorded frame the bot is matched to (the case before it holds it)
		int recInput = -1;
		if (model && tr.pick >= 1 && tr.pick < (int)model->cases.size() && model->cases[tr.pick].run >= 1)
			recInput = model->cases[tr.pick - 1].nextInput;
		uint32_t rollbacks = 0, resim = 0;
		PerformanceMonitor::RollbackTotals(&rollbacks, &resim);
		const int newRollbacks = rollbacks >= g_loggedRollbacks[g_b] ? (int)(rollbacks - g_loggedRollbacks[g_b]) : (int)rollbacks;
		const int newResim = resim >= g_loggedResim[g_b] ? (int)(resim - g_loggedResim[g_b]) : (int)resim;
		g_loggedRollbacks[g_b] = rollbacks;
		g_loggedResim[g_b] = resim;
		fprintf(g_fightLog[g_b], "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", mode, delay, g_liveInput[g_b], recInput,
			newRollbacks, newResim, (int)self->actionTimeNoHitstop, (int)opp->actionTimeNoHitstop, (int)self->hitstop, (int)opp->hitstop,
			(int)BotData::SideFlags(self), (int)BotData::SideFlags(opp), (int)opp->comboTime, (int)opp->comboProration, (int)opp->hitCount);
		++g_fightLogRows[g_b];
		if (g_fightLogRows[g_b] % 600 == 0)
			fflush(g_fightLog[g_b]);
	}

}

Moment TakeMoment()
{
	static int marks = 0;
	Moment m;
	m.mark = ++marks;
	SYSTEMTIME now;
	GetLocalTime(&now);
	m.hour = now.wHour;
	m.minute = now.wMinute;
	m.second = now.wSecond;
	for (int b = 0; b < kBots; ++b)
		if (g_fightLog[b])
		{
			m.rows[b] = g_fightLogRows[b];
			m.log[b] = g_fightLogName[b];
		}
	return m;
}

void MarkFightLog(const Moment& at, const std::string& note)
{
	// one line, no line breaks: the readers split it on the first four commas
	std::string text = note;
	for (char& c : text)
		if (c == '\n' || c == '\r')
			c = ' ';
	// The row is the one logged when the moment was taken: the readers place a mark by that
	// number, not by where its line sits, so a mark written later still points at its moment.
	// A log closed and reopened since then is another file: its rows are not those.
	for (int b = 0; b < kBots; ++b)
		if (g_fightLog[b] && !at.log[b].empty() && at.log[b] == g_fightLogName[b])
		{
			// a line the readers skip as a row: "mark,<n>,<clock>,<rows logged so far>,<note>"
			fprintf(g_fightLog[b], "mark,%d,%02d:%02d:%02d,%d,%s\n", at.mark, at.hour, at.minute, at.second, at.rows[b], text.c_str());
			fflush(g_fightLog[b]);
		}
	LOG(1, "[BotRuntime] mark %d at %02d:%02d:%02d in the fight log%s\n", at.mark, at.hour, at.minute, at.second, text.empty() ? "" : " (a note)");
}

int MarkFightLog(const std::string& note)
{
	const Moment m = TakeMoment();
	MarkFightLog(m, note);
	return m.mark;
}

std::wstring FightLogName(int bot, int* rows)
{
	if (bot < 0 || bot >= kBots || !g_fightLog[bot])
		return std::wstring();
	if (rows)
		*rows = g_fightLogRows[bot];
	return g_fightLogName[bot];
}

namespace
{
void AfterTickBot()
{
	const bool driven = g_dummyDriven && g_b == 0 && g_sideDriver;
	// The lead holds for this decision only (exams and the next tick start from 0).
	struct LeadReset { int b; ~LeadReset() { g_lead[b] = 0; } } leadReset{ g_b };
	if (g_dummySide[g_b] < 0 || MatchMode() < 0)
	{
		if (driven)
			g_sideDriver->Press(-1);
		return;
	}
	if (!g_gameVals.pMatchState || *g_gameVals.pMatchState != MatchState_Fight)
	{
		if (driven)
			g_sideDriver->Press(-1);   // menus, intros and result screens
		return;
	}
	// A frozen game (a note being written, the training frame freeze) still runs this tick, but
	// the battle does not move (GameUpdatePause, hooks_bbcf.cpp, same test). Deciding there
	// moved the bot's place in its recording on for the whole freeze - ~1000 logged frames of
	// one still picture before each note (2026-11-19) - so it came back somewhere else.
	if (g_gameVals.isFrameFrozen && g_gameVals.pFrameCount && isFramePauseEnabledInCurrentState() &&
		g_gameVals.framesToReach <= *g_gameVals.pFrameCount)
		return;
	if (driven)
	{
		if (!g_sideDriver->TakeDecision())
			return;
		g_lead[g_b] = g_sideDriver->Lead(MatchMode(), MeasuredUsedDelay(g_b));
	}
	std::shared_ptr<Model> model;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		model = g_model[g_b];
	}
	if (!model || model->cases.empty())
		return;

	const CharData* selfData = g_dummySide[g_b] == 0 ? g_interfaces.player1.GetData() : g_interfaces.player2.GetData();
	const CharData* oppData = g_dummySide[g_b] == 0 ? g_interfaces.player2.GetData() : g_interfaces.player1.GetData();
	if (!g_dummyIsTraining[g_b] && !g_playerSeat[g_b] && !driven)
	{
		HoldVersusSideAsPlayer(g_dummySide[g_b], selfData);
		LogVersusControl(g_dummySide[g_b], selfData);
	}
	float pickCost = 0;
	bool switched = false;
	Perf& perf = g_perf[g_b];
	perf.netMs = perf.searchMs = 0;
	perf.candidates = 0;
	const double stepStart = NowMs();
	g_liveDecision = true;
	const int input = Step(model, selfData, oppData, true, pickCost, switched);
	g_liveDecision = false;
	FightLog(model.get(), selfData, oppData, input, pickCost, switched);
	{
		const double ms = NowMs() - stepStart;
		const ULONGLONG now = GetTickCount64();
		if (!perf.windowStart)
			perf.windowStart = now;
		++perf.ticks;
		perf.sumMs += ms;
		perf.sumNetMs += perf.netMs;
		perf.maxMs = (std::max)(perf.maxMs, ms);
		if (perf.searchMs > 0)
		{
			++perf.searches;
			perf.sumSearchMs += perf.searchMs;
			perf.sumCandidates += perf.candidates;
			perf.minCandidates = perf.searches == 1 ? perf.candidates : (std::min)(perf.minCandidates, perf.candidates);
			perf.maxSearchMs = (std::max)(perf.maxSearchMs, perf.searchMs);
		}
		if (ms > 4.0)
		{
			++perf.slow;
			if (now - perf.lastSlowLog > 500)
			{
				perf.lastSlowLog = now;
				LOG(1, "[BotPerf] bot %d slow decision: %.1f ms (network %.1f, search %.1f over %d candidates, %zu recorded frames)\n",
					g_b, ms, perf.netMs, perf.searchMs, perf.candidates, model->cases.size());
			}
		}
		if (now - perf.windowStart >= 10000)
		{
			LOG(1, "[BotPerf] bot %d, last 10 s: %d decisions, average %.2f ms (network %.2f), worst %.1f ms, over 4 ms: %d | searches %d, average %.1f ms, worst %.1f ms, cut short by the time limit %d, candidates average %.0f, fewest %d | input changes %d: applied on the next tick %d, a tick late %d\n",
				g_b, perf.ticks, perf.sumMs / perf.ticks, perf.sumNetMs / perf.ticks, perf.maxMs, perf.slow,
				perf.searches, perf.searches ? perf.sumSearchMs / perf.searches : 0.0, perf.maxSearchMs,
				perf.cutByTime, perf.searches ? perf.sumCandidates / perf.searches : 0.0, perf.minCandidates,
				perf.timed, perf.onTime, perf.late);
			LOG(1, "[BotPerf] bot %d searched because: not following %d, recording ended %d, own move differs %d, opponent differs %d, other %d, answering another move %d | own move same but recording ahead by -4..+4 frames: %d %d %d %d [%d] %d %d %d %d\n",
				g_b, perf.notFollowing, perf.ended, perf.selfMove, perf.oppOff, perf.otherCost, perf.reactElsewhere,
				perf.selfLag[0], perf.selfLag[1], perf.selfLag[2], perf.selfLag[3], perf.selfLag[4], perf.selfLag[5], perf.selfLag[6], perf.selfLag[7], perf.selfLag[8]);
			LOG(1, "[BotPerf] bot %d press-to-game delay (decisions): 0:%d 1:%d 2:%d 3:%d 4:%d 5:%d 6:%d 7:%d later:%d | measured %d\n", g_b,
				perf.pressDelay[0], perf.pressDelay[1], perf.pressDelay[2], perf.pressDelay[3], perf.pressDelay[4], perf.pressDelay[5],
				perf.pressDelay[6], perf.pressDelay[7], perf.pressDelay[8], MeasuredDelay(g_b));
			LOG(1, "[BotPerf] bot %d press-to-character delay (decisions, the input it used): 0:%d 1:%d 2:%d 3:%d 4:%d 5:%d 6:%d 7:%d later:%d | measured %d\n", g_b,
				perf.usedDelay[0], perf.usedDelay[1], perf.usedDelay[2], perf.usedDelay[3], perf.usedDelay[4], perf.usedDelay[5],
				perf.usedDelay[6], perf.usedDelay[7], perf.usedDelay[8], MeasuredUsedDelay(g_b));
			{
				int* ws = g_windowSearches[g_b];
				int* wc = g_windowCut[g_b];
				for (int k = kHealthWindows - 1; k > 0; --k)
					ws[k] = ws[k - 1], wc[k] = wc[k - 1];
				ws[0] = perf.searches;
				wc[0] = perf.cutByTime;
				int& kept = g_windowsKept[g_b];
				kept = (std::min)(kHealthWindows, kept + 1);
				int searches = 0, cut = 0;
				for (int k = 0; k < kept; ++k)
					searches += ws[k], cut += wc[k];
				g_healthWindows[g_b] = kept;
				g_healthCut[g_b] = cut;
				g_healthSearches[g_b] = searches;
			}
			perf = Perf();
		}
	}
	{
		// The game has read this tick's input by now: check it against the decisions.
		int* last = g_lastInput[g_b];
		const uint16_t applied = GetLastAppliedBattleInputPacked((uint32_t)g_dummySide[g_b]);
		{
			// When the input the game applied changes, which decision was it: the newest one
			// that changed to it. Its age is the delay between a press and the game using it.
			int* h = g_decisions[g_b];
			if ((int)applied != g_prevApplied[g_b] && g_prevApplied[g_b] >= 0)
			{
				int k = 0;
				while (k < 8 && !(h[k] == (int)applied && h[k + 1] != (int)applied))
					++k;
				++perf.pressDelay[k];
				if (k < 8)
				{
					++g_delaySeen[g_b][k];
					if (++g_delayEvents[g_b] >= 64)
					{
						g_delayEvents[g_b] = 0;
						for (int j = 0; j < 8; ++j)
							g_delaySeen[g_b][j] /= 2;
					}
				}
			}
			g_prevApplied[g_b] = applied;
			if (g_dummySide[g_b] == 0 || g_dummySide[g_b] == 1)
			{
				// the input the character used this tick (low byte: direction digit and buttons)
				const int used = *(const uint16_t*)(GetBbcfBaseAdress() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_InputSides +
					g_dummySide[g_b] * BATTLE_INPUT_SIDE_STRIDE) & 0xFF;
				if (used != g_prevUsed[g_b] && g_prevUsed[g_b] >= 0)
				{
					int k = 0;
					while (k < 8 && !((h[k] & 0xFF) == used && (h[k + 1] & 0xFF) != used))
						++k;
					++perf.usedDelay[k];
					if (k < 8)
					{
						++g_usedSeen[g_b][k];
						if (++g_usedEvents[g_b] >= 64)
						{
							g_usedEvents[g_b] = 0;
							for (int j = 0; j < 8; ++j)
								g_usedSeen[g_b][j] /= 2;
						}
					}
				}
				g_prevUsed[g_b] = used;
			}
			for (int j = 8; j > 0; --j)
				h[j] = h[j - 1];
			h[0] = input;
		}
		if (last[0] >= 0 && last[1] >= 0 && last[0] != last[1])
		{
			++perf.timed;
			if (applied == (uint16_t)last[0])
				++perf.onTime;
			else if (applied == (uint16_t)last[1])
				++perf.late;
		}
		last[1] = last[0];
		last[0] = input;
	}
	if (driven)
		g_sideDriver->Press(input);
	if (input < 0)
		return;
	if (!driven)
		OverrideBattleInputPacked((uint32_t)g_dummySide[g_b], (uint16_t)input, 0);

	std::lock_guard<std::mutex> lock(g_mutex);
	if (switched) ++g_status[g_b].switches;
	else ++g_status[g_b].followed;
	g_status[g_b].lastCost = pickCost;
}
}

int EvalStep(const CharData* selfData, const CharData* oppData, bool act, int bot)
{
	BotScope scope(bot);
	std::shared_ptr<Model> model;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		model = g_model[g_b];
	}
	if (!model || (model->cases.empty() && !model->net) || !selfData || !oppData)
		return -1;
	float pickCost = 0;
	bool switched = false;
	g_perf[g_b].netMs = g_perf[g_b].searchMs = g_perf[g_b].scanMs = 0;
	g_perf[g_b].candidates = 0;
	if (g_b == 0)
		g_pickRec.valid = 0;
	const int input = Step(model, selfData, oppData, act, pickCost, switched);
	if (g_obsLog > 0)
		ObsLogAfter(input, pickCost, switched);
	g_forcePick[g_b] = -1;
	if (bot == 0)
	{
		g_evalCost = pickCost;
		g_evalSwitched = switched;
	}
	return input;
}

void EvalLastPerf(double& netMs, double& searchMs, double& scanMs, int& candidates)
{
	netMs = g_perf[0].netMs;
	scanMs = g_perf[0].scanMs;
	searchMs = g_perf[0].searchMs;
	candidates = g_perf[0].candidates;
}

void EvalLastPick(PickRecord& out)
{
	out = g_pickRec;
}

bool EvalCommitPending()
{
	return g_routeCommit >= 2 && g_routeLeft[0] < 0 && g_combo[0].starter != kNoAction &&
		g_combo[0].age + 1 > (g_routeCommit >= 5 ? 0 : (int)g_entryWindow);
}

bool EvalLastWasCommitPoint()
{
	return g_lastCommitPoint[0];
}

void EvalForcePick(int k)
{
	g_forcePick[0] = k;
}

void EvalTryCombos(int lead, int maxFrames, bool facingLeft, std::vector<TryCombo>& out, int bot, int mode, int liveOppHitstun)
{
	BotScope scope(bot);
	std::shared_ptr<Model> model;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		model = g_model[g_b];
	}
	out.clear();
	if (!model)
		return;
	const auto& cases = model->cases;
	std::vector<std::pair<uint32_t, uint16_t>> firsts;   // every combo's first frame, in recording order
	const Case& live = g_lastLive[g_b];
	if (mode == 2)
	{
		// continuations: every recorded frame in the live move at the same point of it, the opponent in the same stun
		if (!g_lastLiveValid[g_b])
			return;
		for (size_t i = 1; i < cases.size(); ++i)
		{
			const Case& c = cases[i];
			if (c.selfAction == live.selfAction && abs(c.selfTime - (live.selfTime + 1)) <= 2 && c.oppStun == live.oppStun && c.starter != kNoAction)
				firsts.emplace_back((uint32_t)i, c.starter);
		}
	}
	else if (mode == 3)
	{
		// continuations aligned on the opponent's hitstun (2026-12-09, mark 2: the live DP hit later into the move than his
		// recorded ones, and his Rapid Cancels after the DP come at their own time after its hit): every recorded frame in the
		// live move with the opponent's hitstun left within 1 frame of the live one, whatever the point of the move
		if (!g_lastLiveValid[g_b] || liveOppHitstun <= 0)
			return;
		for (size_t i = 1; i < cases.size() && i < model->oppHitstun.size(); ++i)
		{
			const Case& c = cases[i];
			if (c.selfAction == live.selfAction && abs((int)model->oppHitstun[i] - liveOppHitstun) <= 1 && c.oppStun == live.oppStun && c.starter != kNoAction)
				firsts.emplace_back((uint32_t)i, c.starter);
		}
	}
	else
		for (const auto& kv : model->comboStarts)
			for (uint32_t first : kv.second)
				firsts.emplace_back(first, kv.first);
	std::sort(firsts.begin(), firsts.end());
	std::set<std::vector<uint8_t>> seen;
	for (const auto& fs : firsts)
	{
		const int first = (int)fs.first;
		const uint16_t starter = fs.second;
		if (first <= 0 || first >= (int)cases.size())
			continue;
		int s = first;
		if (mode < 2)
		{
			// back to the first frame of the opener move, then one more: that frame's nextInput is the press
			while (s > 0 && cases[s].run >= 1 && cases[s - 1].selfAction == cases[first].selfAction && first - s < 60)
				--s;
			for (int k = 0; k < 1 + lead && s > 0 && cases[s].run >= 1; ++k)
				--s;
		}
		int end = first;
		while (end + 1 < (int)cases.size() && !cases[end].last && cases[end + 1].run >= 1 && cases[end + 1].starter == starter && end + 1 - s < maxFrames)
			++end;
		TryCombo t;
		t.startCase = (uint32_t)s;
		for (int i = s; i <= end; ++i)
		{
			uint8_t in = cases[i].nextInput;
			if (model->rawDirections && facingLeft)
				in = MirrorDirection(in);
			t.inputs.push_back(in);
		}
		if (!seen.insert(t.inputs).second)
			continue;
		t.recDx = cases[first].dx;
		t.recOppStun = cases[s].oppStun;
		t.recDamage = ((int)cases[first].oppHp - (int)cases[end].oppHp) * 64;
		t.recStartStun = cases[first].startStun;
		t.recCounter = cases[first].startCounter;
		t.recComboTime4 = cases[first].oppComboTime4;
		t.recOppAir = cases[first].oppAir;
		t.recSelfTime = cases[first].selfTime;
		t.starter = model->HashOfId(starter);
		int n = 0;
		uint16_t prev = kNoAction;
		for (int i = s; i <= end && n < 8; ++i)
			if (cases[i].selfAction != prev)
			{
				prev = cases[i].selfAction;
				if (!model->IsCommon(prev))
					t.route[n++] = model->HashOfId(prev);
			}
		out.push_back(std::move(t));
	}
	LOG(1, "[BotRuntime] tryall mode %d: %zu starts, %zu distinct input lists (live action %d time %d stun %d startStun %d counter %d comboTime4 %d oppAir %d dx %d)\n",
		mode, firsts.size(), out.size(), (int)live.selfAction, (int)live.selfTime, (int)live.oppStun, (int)live.startStun, (int)live.startCounter,
		(int)live.oppComboTime4, (int)live.oppAir, (int)live.dx);
}

void EvalTeacher(int pick, int bot)
{
	BotScope scope(bot);
	g_teacherState[g_b] = Teacher();
	g_teacherState[g_b].pick = pick;
}

void LogEnvelopeGuard()
{
	if (g_threatPool > 0)
		LOG(1, "[BotRuntime] threat pool answered %d / %d projectiles\n", g_threatAnswers[0], g_threatAnswers[1]);
	g_threatAnswers[0] = g_threatAnswers[1] = 0;
	if (g_envelopeGuard > 0 || g_lateGuard > 0)
		LOG(1, "[BotRuntime] envelope guard: %d combos swapped, %d with no measured alternative, %d left as they were\n",
			g_envelopeSwaps[1], g_envelopeSwaps[0], g_envelopeSwaps[2]);
	memset(g_envelopeSwaps, 0, sizeof(g_envelopeSwaps));
}

bool EvalTeacherUsed(int bot)
{
	BotScope scope(bot);
	return g_teacherState[g_b].used;
}

void EvalSeed(uint32_t seed, int bot)
{
	BotScope scope(bot);
	g_rng = seed ? seed : 1u;
}

void EvalSuspendRouteCommit(bool on)
{
	g_routeCommitSuspended = on;
}

void EvalPerturbRandom(uint32_t x)
{
	g_rng ^= x * 0x9E3779B9u;
	if (!g_rng)
		g_rng = 1;
}

void EvalLast(float& cost, bool& switched)
{
	cost = g_evalCost;
	switched = g_evalSwitched;
}

void EvalLastPlan(uint32_t& plan, uint32_t& next)
{
	plan = g_trace[0].plan;
	next = g_trace[0].pickNext;
}

void EvalLastSource(std::string& file, int& frame, int& caseIndex, int& routeLeft)
{
	// the recording the test's bot is following (as the fight log's src_replay / src_frame), and its route hold
	file.clear();
	frame = -1;
	caseIndex = g_trace[0].pick;
	routeLeft = g_routeLeft[0];
	const Model* model = g_model[0].get();
	const int seg = model && caseIndex >= 0 ? model->SegmentOf(caseIndex) : -1;
	if (seg >= 0 && seg < (int)model->segFile.size())
	{
		file = model->segFile[seg];
		frame = caseIndex - (int)model->segStart[seg];
	}
}

void EvalLastObject(uint32_t& action, int& flags)
{
	action = g_trace[0].ownObj;
	flags = g_trace[0].ownObjFlags;
}

void EvalLastGauges(int& g0, int& g1)
{
	g0 = g_trace[0].gauge[0];
	g1 = BotData::kMechGauges > 1 ? g_trace[0].gauge[1] : 0;
}

void EvalLastObjectPlace(int& objDx, int& objHp, int& helperDx, int& helperDy)
{
	objDx = g_trace[0].ownObjDx;
	objHp = g_trace[0].ownObjHp;
	helperDx = g_trace[0].ownHelperDx;
	helperDy = g_trace[0].ownHelperDy;
}

float* TunableAt(const std::string& name)
{
	static const struct { const char* name; float* at; } table[] = {
		{ "neural", &g_useNet }, { "netTempDir", &g_netTempDir }, { "netTempBtn", &g_netTempBtn },
		{ "netTempPlan", &g_netTempPlan }, { "netTempPlanCombo", &g_netTempPlanCombo }, { "netTempInputCombo", &g_netTempInputCombo }, { "planPenalty", &g_planPenalty },
		{ "temperature", &g_temperature }, { "followMax", &g_followMax }, { "switchMargin", &g_switchMargin },
		{ "followMaxCombo", &g_followMaxCombo }, { "switchMarginCombo", &g_switchMarginCombo }, { "comboCommit", &g_comboCommit }, { "reactGuard", &g_reactGuard }, { "guardHold", &g_guardHold }, { "comboChunk", &g_comboChunk }, { "puppetStarter", &g_puppetStarter }, { "confirmPool", &g_confirmPool }, { "envelopeW", &g_envelopeW }, { "evalLookahead", &g_evalLookahead }, { "envelopeGuard", &g_envelopeGuard }, { "lateGuard", &g_lateGuard }, { "envelopeScale", &g_envelopeScale }, { "holdoutAlso", &g_holdoutAlso }, { "pickLog", &g_pickLogOn }, { "comboPickLog", &g_comboPickLog }, { "pickScore", &g_pickScoreOn }, { "planFollow", &g_planFollow }, { "planIndex", &g_planIndex },
		{ "selfAction", &g_weights.selfAction }, { "selfTime", &g_weights.selfTime },
		{ "oppAction", &g_weights.oppAction }, { "oppTime", &g_weights.oppTime },
		{ "dx", &g_weights.dx }, { "selfX", &g_weights.selfX }, { "selfY", &g_weights.selfY }, { "oppY", &g_weights.oppY },
		{ "selfStun", &g_weights.selfStun }, { "oppStun", &g_weights.oppStun },
		{ "selfAir", &g_weights.selfAir }, { "oppAir", &g_weights.oppAir },
		{ "history0", &g_weights.history[0] }, { "history1", &g_weights.history[1] }, { "history2", &g_weights.history[2] },
		{ "history3", &g_weights.history[3] }, { "history4", &g_weights.history[4] },
		{ "inputCont", &g_weights.inputCont }, { "contAhead", &g_contAhead }, { "spliceGuard", &g_spliceGuard }, { "mech", &g_weights.mech }, { "victim", &g_weights.victim }, { "finish", &g_weights.finish }, { "astralGate", &g_weights.astralGate }, { "matchPoint", &g_weights.matchPoint },
		{ "killGate", &g_weights.killGate }, { "dieGate", &g_weights.dieGate }, { "odGate", &g_weights.odGate }, { "heatGate", &g_weights.heatGate },
		{ "starter", &g_weights.starter }, { "counter", &g_weights.counter }, { "startStun", &g_weights.startStun },
		{ "oppHp", &g_weights.oppHp }, { "selfHp", &g_weights.selfHp },
		{ "hpLead", &g_weights.hpLead }, { "odFull", &g_weights.odFull }, { "heat", &g_weights.heat },
		{ "helper", &g_weights.helper }, { "helperAction", &g_weights.helperAction },
		{ "ownHelper", &g_weights.ownHelper }, { "ownHelperPos", &g_weights.ownHelperPos }, { "ownHelperCount", &g_weights.ownHelperCount },
		{ "odOn", &g_weights.odOn }, { "oppOdOn", &g_weights.oppOdOn }, { "oppChar", &g_weights.oppChar },
		{ "corner", &g_weights.corner }, { "selfCorner", &g_weights.selfCorner }, { "cornerCap", &g_weights.cornerCap }, { "cornerCombo", &g_weights.cornerCombo },
		{ "recency", &g_weights.recency }, { "foreign", &g_weights.foreign }, { "foreignNew", &g_weights.foreignNew }, { "dxCombo", &g_weights.dxCombo }, { "historyPre", &g_weights.historyPre }, { "vy", &g_weights.vy }, { "vyCombo", &g_weights.vyCombo }, { "resync", &g_resync }, { "explain", &g_explain }, { "matchupOnlyMin", &g_matchupOnlyMin }, { "searchBudget", &g_searchBudget }, { "searchBudgetCombo", &g_searchBudgetCombo }, { "commit", &g_commitFrames }, { "threatBreak", &g_threatBreak }, { "teacherRoutes", &g_teacherRoutes }, { "followObj", &g_followObj }, { "comboGauge", &g_comboGauge }, { "objTime", &g_objTime }, { "comboTimeW", &g_comboTimeW }, { "prorationW", &g_prorationW }, { "oppObj", &g_weights.oppObj }, { "oppObjAction", &g_weights.oppObjAction }, { "oppObjPos", &g_weights.oppObjPos }, { "objAge", &g_weights.objAge }, { "searchDeadline", &g_searchDeadlineMs }, { "searchCap", &g_searchCap }, { "obslog", &g_obsLog },
		{ "helperLive", &g_weights.helperLive }, { "helperDx", &g_weights.helperDx }, { "helperDy", &g_weights.helperDy }, { "helperCount", &g_weights.helperCount },
		{ "lostBlock", &g_lostBlock }, { "threat", &g_weights.threat }, { "helperClose", &g_weights.helperClose }, { "punishPool", &g_punishPool }, { "punishHold", &g_punishHold }, { "punishReach", &g_punishReach }, { "punishEdge", &g_punishEdge }, { "breakReach", &g_breakReach }, { "searchReach", &g_searchReach }, { "superKeep", &g_superKeep }, { "superHold", &g_superHold }, { "gateReach", &g_gateReach }, { "wallCommit", &g_wallCommit }, { "stepEdges", &g_stepEdges }, { "threatPool", &g_threatPool }, { "comboLeftW", &g_comboLeftW }, { "trueCombo", &g_trueCombo }, { "odAgeW", &g_odAgeW }, { "odLeftW", &g_odLeftW }, { "reachW", &g_reachW }, { "reachTol", &g_reachTol }, { "comboDxGate", &g_comboDxGate }, { "comboGateTol", &g_comboGateTol }, { "comboGateHard", &g_comboGateHard }, { "entryResync", &g_entryResync }, { "entryWindow", &g_entryWindow }, { "mechFlip", &g_mechFlip }, { "mechStableMin", &g_mechStableMin }, { "mechFlipMode", &g_mechFlipMode }, { "oppCharCombo", &g_oppCharCombo }, { "switchTiming", &g_switchTiming }, { "moveResync", &g_moveResync }, { "pressGate", &g_pressGate }, { "comboStick", &g_comboStick }, { "gapExit", &g_gapExit }, { "entryHitKind", &g_entryHitKind }, { "gapAheadW", &g_gapAheadW }, { "entryFresh", &g_entryFresh }, { "decayGate", &g_decayGate }, { "routeCommit", &g_routeCommit }, { "routeRecommit", &g_routeRecommit }, { "routeOptions", &g_routeOptions }, { "routePick", &g_routePick }, { "routeBreak", &g_routeBreak }, { "airLead", &g_airLead }, { "routeMinFrac", &g_routeMinFrac }, { "airGate", &g_airGate }, { "vyCarry", &g_vyCarry }, { "airGateVy", &g_airGateVy }, { "routeScore", &g_routeScore }, { "routeWiden", &g_routeWiden }, { "followRate", &g_followRate }, { "followHit", &g_followHit }, { "reqGauge", &g_reqGauge }, { "reqSinceHit", &g_reqSinceHit }, { "sinceFresh", &g_sinceFresh }, { "reqFollow", &g_reqFollow }, { "followMargin", &g_followMargin }, { "hitstopPhase", &g_hitstopPhase }, { "killRelax", &g_killRelax }, { "killTrue", &g_killTrue }, { "decayStep", &g_decayStep }, { "decayBracket", &g_decayBracket }, { "pressEdge", &g_pressEdge }, { "pressEdgeWin", &g_pressEdgeWin }, { "throwGate", &g_throwGate }, { "throwReach", &g_throwReach }, { "decayHold", &g_decayHold }, { "reqPhase", &g_reqPhase }, { "gateWiden", &g_gateWiden }, { "reqDxRate", &g_reqDxRate }, { "reqMotion", &g_reqMotion }, { "reqMotionStray", &g_reqMotionStray }, { "burstCut", &g_burstCut }, { "reqOppBurst", &g_reqOppBurst }, { "reqWallUse", &g_reqWallUse }, { "wallUseW", &g_wallUseW }, { "dropTryW", &g_dropTryW }, { "dropTryCont", &g_dropTryCont }, { "gateStun", &g_gateStun }, { "followSince", &g_followSince }, { "holdReact", &g_holdReact }, { "dropKeep", &g_dropKeep }, { "dropSpare", &g_dropSpare }, { "rateKeepNear", &g_rateKeepNear }, { "commitGate", &g_commitGate }, { "reqChain", &g_reqChain }, { "gateRelax", &g_gateRelax }, { "reactClass", &g_reactClass }, { "killRoute", &g_killRoute }, { "killMargin", &g_killMargin }, { "superEnd", &g_superEnd }, { "superBonus", &g_superBonus }, { "gateStrict", &g_gateStrict }, { "gateBest", &g_gateBest }, { "timeResync", &g_timeResync }, { "timeResyncFollow", &g_timeResyncFollow }, { "reqHitMargin", &g_reqHitMargin }, { "reachGuard", &g_reachGuard }, { "reqMoveStart", &g_reqMoveStart }, { "motionHard", &g_motionHard }, { "reqObjectState", &g_reqObjectState }, { "reqContinue", &g_reqContinue }, { "hitAlign", &g_hitAlign }, { "stunAlign", &g_stunAlign }, { "reqWall", &g_reqWall }, { "reqWallCap", &g_reqWallCap }, { "reqHitstun", &g_reqHitstun }, { "reqReaction", &g_reqReaction }, { "reqObject", &g_reqObject }, { "reqReentry", &g_reqReentry }, { "reqBreak", &g_reqBreak }, { "routeResync", &g_routeResync }, { "routeResyncAny", &g_routeResyncAny }, { "nextPress", &g_nextPress }, { "motionLead", &g_motionLead }, { "motionLeadAir", &g_motionLeadAir }, { "debugFollow", &g_debugFollow }, { "routeScoreMin", &g_routeScoreMin }, { "counterGate", &g_counterGate }, { "gapRouteW", &g_gapRouteW }, { "hitstunW", &g_hitstunW }, { "stunAhead", &g_stunAhead }, { "stunAheadTol", &g_stunAheadTol }, { "unmeasuredW", &g_unmeasuredW }, { "unmeasuredStop", &g_unmeasuredStop }, { "pressWinW", &g_pressWinW }, { "pressWinStop", &g_pressWinStop }, { "pressWinLog", &g_pressWinLog }, { "pressWinFollow", &g_pressWinFollow }, { "counterAny", &g_counterAny }, { "threatHitCost", &g_threatHitCost }, { "threatPoolSeen", &g_threatPoolSeen }, { "burstGate", &g_burstGate }, { "burstTopUp", &g_burstTopUp }, { "caTopUp", &g_caTopUp }, { "burstHazard", &g_burstHazard }, { "burstLow", &g_burstLow }, { "burstState", &g_burstState }, { "teacher", &g_teacherOn },
	};
	for (const auto& e : table)
		if (name == e.name)
			return e.at;
	return nullptr;
}

bool SetTunable(const std::string& name, float value)
{
	float* at = TunableAt(name);
	if (!at)
		return false;
	*at = value;
	return true;
}

void ResetTunables()
{
	g_weights = Weights();
	g_useNet = -1.0f;
	g_netTempDir = 1.0f;
	g_netTempBtn = 1.0f;
	g_netTempPlan = 1.0f;
	g_netTempPlanCombo = 0.5f;
	g_netTempInputCombo = 1.0f;
	g_planPenalty = 40.0f;
	g_temperature = 6.0f;
	g_followMax = 60.0f;
	g_switchMargin = 45.0f;
	g_followMaxCombo = 30.0f;
	g_switchMarginCombo = 20.0f;
	g_comboCommit = 0.0f;
	g_reactGuard = 1.0f;
	g_guardHold = 0;
	g_comboChunk = 0.0f;
	g_puppetStarter = 0.0f;
	g_confirmPool = 0.0f;
	g_envelopeW = 0.0f;
	g_envelopeScale = 15.0f;
	g_envelopeGuard = 0.0f;
	g_lateGuard = 0.0f;
	g_evalLookahead = -1;
	g_holdoutAlso = 0.0f;
	g_pickLogOn = 0.0f;
	g_pickScoreOn = 0.0f;
	g_planFollow = 0.0f;
	g_planIndex = 1.0f;
	g_resync = 0;
	g_explain = 0;
	g_matchupOnlyMin = 100;
	g_searchBudget = 16000;
	g_searchBudgetCombo = 16000;
	g_searchDeadlineMs = 3;
	g_searchCap = 0;
	g_commitFrames = 8;
	g_threatBreak = 0;
	g_teacherRoutes = 8;
	g_followObj = 1;
	g_comboGauge = 1;
	g_objTime = 1;
	g_comboTimeW = 0;
	g_prorationW = 0;
	g_punishPool = 1; g_punishHold = 30; g_punishReach = 40; g_punishEdge = 1; g_breakReach = 0; g_searchReach = 0; g_superKeep = 0; g_superHold = 0; g_gateReach = 0; g_wallCommit = 0; g_stepEdges = 129;
	g_threatPool = 1;
	g_comboLeftW = 60;
	g_trueCombo = 2;
	g_odAgeW = 0;
	g_odLeftW = 0;
	g_reachW = 0;
	g_reachTol = 15;
	g_comboDxGate = 2;
	g_comboGateTol = 30;
	g_comboGateHard = 1;
	g_entryResync = 1;
	g_switchTiming = 1;
	g_moveResync = 0;
	g_pressGate = 150;
	g_comboStick = 0;
	g_gapExit = 0;
	g_entryHitKind = 0;
	g_gapAheadW = 0;
	g_entryFresh = 0;
	g_decayGate = 0;
	g_routeCommit = 5;
	g_routeRecommit = 0;
	g_routeOptions = 15;
	g_routeWiden = 1;
	g_followRate = 0.25f; g_followHit = 0;
	g_hitAlign = 0; g_stunAlign = 3;
	g_reqContinue = 0; g_reqFollow = 2; g_followMargin = 0; g_hitstopPhase = 0; g_killRelax = 0; g_killTrue = 0; g_pressEdge = 3; g_pressEdgeWin = 8; g_throwGate = 0; g_throwReach = 1; g_decayBracket = 0; g_decayStep = 0; g_decayHold = 0; g_reqPhase = 0; g_gateWiden = 1; g_reqDxRate = 0; g_reqMotion = 1; g_reqMotionStray = 0; g_burstCut = 1; g_reqOppBurst = 0; g_reqWallUse = 0; g_wallUseW = 2; g_dropTryW = 300; g_dropTryCont = 1; g_gateStun = 0; g_followSince = 0; g_holdReact = 3; g_dropKeep = 0; g_dropSpare = 1; g_rateKeepNear = 1; g_commitGate = 1; g_reqChain = 1; g_gateRelax = 0; g_reactClass = 0; g_killRoute = 0; g_killMargin = 0; g_superEnd = 0; g_superBonus = 300; g_gateStrict = 0; g_gateBest = 0; g_timeResync = 13; g_timeResyncFollow = 0; g_reqHitMargin = 1; g_reachGuard = 1; g_reqMoveStart = 0; g_motionHard = 3; g_reqObjectState = 1; g_reqSinceHit = 2; g_sinceFresh = 1; g_reqGauge = 1; g_reqWall = 0; g_reqWallCap = 800; g_reqHitstun = 4; g_reqReaction = 1; g_reqObject = 0; g_reqReentry = 1; g_reqBreak = 1;
	g_routeResync = 0;
	g_routeResyncAny = 0;
	g_nextPress = 0;
	g_motionLead = 0;
	g_motionLeadAir = 0;
	g_routePick = 0;
	g_routeBreak = 1;
	g_airLead = 0;
	g_routeMinFrac = 0;
	g_airGate = 999; g_vyCarry = 0;
	g_airGateVy = 3;
	g_routeScore = 2;
	g_routeScoreMin = 0.5f;
	g_counterGate = 0;
	g_gapRouteW = 150;
	g_entryWindow = 6;
	g_mechFlip = 1000;
	g_stunAhead = 0; g_stunAheadTol = 3;
	g_unmeasuredW = 0; g_unmeasuredStop = 0; g_pressWinW = 0; g_pressWinStop = 0; g_pressWinLog = 0; g_pressWinFollow = 0;
	g_mechStableMin = 1000;
	g_mechFlipMode = 2;
	g_oppCharCombo = 1;
	g_hitstunW = 0; g_counterAny = 0;
	g_threatHitCost = 150;
	g_threatPoolSeen = 1;
	g_burstGate = 0;
	g_burstTopUp = 0.3f;
	g_caTopUp = 0;
	g_contAhead = 0;
	g_spliceGuard = 0;
	g_burstHazard = 0;
	g_burstLow = 0;
	g_burstState = 0;
	g_teacherOn = 0;
	g_lostBlock = 0;
}

namespace
{
	// The bot's memory of the fight, kept for a rewind: slot 0 = a window's takeover, slot 1 =
	// a branch point inside it (BotEval "set branch"), where the follow and the random state
	// are kept too, so every branch starts from the very same decision.
	struct Memory
	{
		Snap snaps[kHistory];
		int snapCount = 0;
		ActionClock selfClock, oppClock, objClock, selfHashClock, oppHashClock;
		BotNet::State net;
		ComboTrack combo;
		OdTrack odSelf, odOpp;
		PrevY prevY;
		int sinceHit = 255, seenOppHp = -1, seenOppHs = 0;
		Reflex reflex;
		BotData::ObjectTracker objects;
		int follow = -1, commitLeft = 0, routeLeft = -1;
		uint16_t switchedIn = 0xFFFF, resyncedIn = 0xFFFF;
		uint32_t rng = 0;
		// State added after the branch data of 2026-11-26 that its decisions read (reqChain's moves used, the motion
		// and press timing, the hit tracking, the last decision): restored at a branch point only (slot 1), where
		// left out it made 3 of 4 replayed decisions differ (2026-12-05, the build's route step). The exam's
		// windows (slot 0) keep their behaviour of before.
		std::vector<uint16_t> chainUsed;
		bool selfVyCarried = false;
		int motionLag = 0, motionPressAt = -1, prevOppHs = 0, prevOppHp = 0;
		int lastDecided = -1, lastAhead = 0, lastInput[2] = { -1, -1 }, liveInput = -1, liveOppHitstun = -1;
		int decisions[9] = {}, prevApplied = -1, prevUsed = -1;
		std::map<int, std::pair<int, int>> comboSegs;
		bool threatSeen = false, poolSeen = false, lastCommitPoint = false, comboHold = false, routeNoCommit = false;
		int liveOdAge = 0, liveOdLeft = 0, routeDrift = 0;
		Teacher teacher;
	};
	Memory g_memory[2][kBots];
}

void EvalSaveMemory(int bot, int slot)
{
	BotScope scope(bot);
	Memory& m = g_memory[slot & 1][g_b];
	memcpy(m.snaps, g_snaps[g_b], sizeof(g_snaps[g_b]));
	m.snapCount = g_snapCount[g_b];
	m.selfClock = g_selfClock[g_b];
	m.objClock = g_objClock[g_b];
	m.oppClock = g_oppClock[g_b];
	m.selfHashClock = g_selfHashClock[g_b];
	m.oppHashClock = g_oppHashClock[g_b];
	m.net = g_netState[g_b];
	m.combo = g_combo[g_b];
	m.odSelf = g_odSelf[g_b];
	m.odOpp = g_odOpp[g_b];
	m.prevY = g_prevY[g_b];
	m.sinceHit = g_sinceHit[g_b];
	m.seenOppHp = g_seenOppHp[g_b];
	m.seenOppHs = g_seenOppHs[g_b];
	m.reflex = g_reflex[g_b];
	m.objects = g_objects[g_b];
	m.follow = g_follow[g_b];
	m.commitLeft = g_commitLeft[g_b];
	m.routeLeft = g_routeLeft[g_b];
	m.switchedIn = g_switchedIn[g_b];
	m.resyncedIn = g_resyncedIn[g_b];
	m.rng = g_rng;
	m.chainUsed = g_chainUsed[g_b];
	m.selfVyCarried = g_selfVyCarried[g_b];
	m.motionLag = g_motionLag[g_b];
	m.motionPressAt = g_motionPressAt[g_b];
	m.prevOppHs = g_prevOppHs[g_b];
	m.prevOppHp = g_prevOppHp[g_b];
	m.lastDecided = g_lastDecided[g_b];
	m.lastAhead = g_lastAhead[g_b];
	memcpy(m.lastInput, g_lastInput[g_b], sizeof(m.lastInput));
	m.liveInput = g_liveInput[g_b];
	m.liveOppHitstun = g_liveOppHitstun[g_b];
	memcpy(m.decisions, g_decisions[g_b], sizeof(m.decisions));
	m.prevApplied = g_prevApplied[g_b];
	m.prevUsed = g_prevUsed[g_b];
	m.comboSegs = g_comboSegs[g_b];
	m.threatSeen = g_threatSeen[g_b];
	m.poolSeen = g_poolSeen[g_b];
	m.lastCommitPoint = g_lastCommitPoint[g_b];
	m.comboHold = g_comboHold[g_b];
	m.routeNoCommit = g_routeNoCommit[g_b];
	m.liveOdAge = g_liveOdAge[g_b];
	m.liveOdLeft = g_liveOdLeft[g_b];
	m.routeDrift = g_routeDrift[g_b];
	m.teacher = g_teacherState[g_b];
}

void EvalRestoreMemory(int bot, int slot)
{
	BotScope scope(bot);
	const Memory& m = g_memory[slot & 1][g_b];
	memcpy(g_snaps[g_b], m.snaps, sizeof(g_snaps[g_b]));
	g_snapCount[g_b] = m.snapCount;
	g_selfClock[g_b] = m.selfClock;
	g_objClock[g_b] = m.objClock;
	g_oppClock[g_b] = m.oppClock;
	g_selfHashClock[g_b] = m.selfHashClock;
	g_oppHashClock[g_b] = m.oppHashClock;
	g_netState[g_b] = m.net;
	g_combo[g_b] = m.combo;
	g_odSelf[g_b] = m.odSelf;
	g_odOpp[g_b] = m.odOpp;
	g_prevY[g_b] = m.prevY;
	if (g_sinceFresh > 0)
	{
		g_sinceHit[g_b] = m.sinceHit;
		g_seenOppHp[g_b] = m.seenOppHp;
		g_seenOppHs[g_b] = m.seenOppHs;
	}
	g_reflex[g_b] = m.reflex;
	g_objects[g_b] = m.objects;
	if (slot == 0)
	{
		g_follow[g_b] = -1;
		g_commitLeft[g_b] = 0;
		g_routeLeft[g_b] = -1;
		g_switchedIn[g_b] = g_resyncedIn[g_b] = 0xFFFF;
	}
	else
	{
		g_follow[g_b] = m.follow;
		g_commitLeft[g_b] = m.commitLeft;
		g_routeLeft[g_b] = m.routeLeft;
		g_switchedIn[g_b] = m.switchedIn;
		g_resyncedIn[g_b] = m.resyncedIn;
		g_rng = m.rng;
		g_sinceHit[g_b] = m.sinceHit;
		g_seenOppHp[g_b] = m.seenOppHp;
		g_seenOppHs[g_b] = m.seenOppHs;
		g_chainUsed[g_b] = m.chainUsed;
		g_selfVyCarried[g_b] = m.selfVyCarried;
		g_motionLag[g_b] = m.motionLag;
		g_motionPressAt[g_b] = m.motionPressAt;
		g_prevOppHs[g_b] = m.prevOppHs;
		g_prevOppHp[g_b] = m.prevOppHp;
		g_lastDecided[g_b] = m.lastDecided;
		g_lastAhead[g_b] = m.lastAhead;
		memcpy(g_lastInput[g_b], m.lastInput, sizeof(m.lastInput));
		g_liveInput[g_b] = m.liveInput;
		g_liveOppHitstun[g_b] = m.liveOppHitstun;
		memcpy(g_decisions[g_b], m.decisions, sizeof(m.decisions));
		g_prevApplied[g_b] = m.prevApplied;
		g_prevUsed[g_b] = m.prevUsed;
		g_comboSegs[g_b] = m.comboSegs;
		g_threatSeen[g_b] = m.threatSeen;
		g_poolSeen[g_b] = m.poolSeen;
		g_lastCommitPoint[g_b] = m.lastCommitPoint;
		g_comboHold[g_b] = m.comboHold;
		g_routeNoCommit[g_b] = m.routeNoCommit;
		g_liveOdAge[g_b] = m.liveOdAge;
		g_liveOdLeft[g_b] = m.liveOdLeft;
		g_routeDrift[g_b] = m.routeDrift;
		g_teacherState[g_b] = m.teacher;
	}
}

namespace
{
	void ObsLog(const BotNet::Frame& f, bool act, const Case& q)
	{
		static FILE* out = nullptr;
		if (!out)
		{
			wchar_t name[64];
			swprintf_s(name, L"BBCF_IM\\ReplayAI\\obs_%lu.txt", GetCurrentProcessId());
			_wfopen_s(&out, GamePathW(name).c_str(), L"w");
			if (!out)
				return;
		}
		const BotNet::State& st = g_netState[g_b];
		const uint32_t hNet = st.h[1].empty() ? 0 : Fnv(st.h[1].data(), st.h[1].size() * sizeof(float));
		const int round = *(int*)(GetBbcfBaseAdress() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
		fprintf(out, "%d %d %d self %08X opp %08X ext %08X mech %08X obj %08X more %08X vic %08X combo %08X time %d %d in %d rng %08X net %08X plan %d case %08X\n",
			round, (int)f.self.actionTime, act ? 1 : 0, Fnv(&f.self, sizeof(f.self)), Fnv(&f.opp, sizeof(f.opp)), Fnv(&f.ext, sizeof(f.ext)),
			Fnv(&f.mech, sizeof(f.mech)), Fnv(&f.obj, sizeof(f.obj)), Fnv(&f.objMore, sizeof(f.objMore)), Fnv(&f.victim, sizeof(f.victim)),
			Fnv(&f.combo, sizeof(f.combo)), f.selfTime, f.oppTime, (int)f.input, g_rng, hNet, st.plan, Fnv(&q, sizeof(q)));
	}
}

namespace
{
	// After the decision: what it was, and the bot's own memory that the next one starts from.
	void ObsLogAfter(int input, float cost, bool switched)
	{
		FILE* out = nullptr;
		wchar_t name[64];
		swprintf_s(name, L"BBCF_IM\\ReplayAI\\obs_%lu.txt", GetCurrentProcessId());
		static FILE* shared = nullptr;
		if (!shared)
			_wfopen_s(&shared, GamePathW(std::wstring(name) + L".after").c_str(), L"w");
		out = shared;
		if (!out)
			return;
		fprintf(out, "in %d cost %.3f sw %d rng %08X follow %d commit %d reflex %08X combo %08X snaps %d %08X\n",
			input, cost, switched ? 1 : 0, g_rng, g_follow[g_b], g_commitLeft[g_b], Fnv(&g_reflex[g_b], sizeof(Reflex)),
			Fnv(&g_combo[g_b], sizeof(ComboTrack)), g_snapCount[g_b], Fnv(g_snaps[g_b], sizeof(g_snaps[g_b])));
	}
}

void EvalReset(uint32_t seed, int bot)
{
	BotScope scope(bot);
	g_netState[g_b].Reset(0);
	g_combo[g_b] = ComboTrack();
	g_odSelf[g_b] = OdTrack();
	g_prevY[g_b] = PrevY();
	g_odOpp[g_b] = OdTrack();
	g_selfHashClock[g_b] = ActionClock();
	g_oppHashClock[g_b] = ActionClock();
	g_selfClock[g_b] = ActionClock();
	g_oppClock[g_b] = ActionClock();
	g_objClock[g_b] = ActionClock();
	g_reflex[g_b] = Reflex();
	g_objects[g_b].Reset();
	if (seed)
		g_rng = seed;
	g_follow[g_b] = -1;
	g_commitLeft[g_b] = 0;
	g_snapCount[g_b] = 0;
}
}

#ifdef BBCF_DEV_TOOLS
namespace BotRuntime
{
namespace
{
	// FNV-1a over bytes, chained.
	uint64_t Fnv(uint64_t h, const void* data, size_t size)
	{
		const unsigned char* p = static_cast<const unsigned char*>(data);
		for (size_t i = 0; i < size; ++i)
			h = (h ^ p[i]) * 1099511628211ull;
		return h;
	}
	template <class V> uint64_t FnvVec(uint64_t h, const V& v)
	{
		const uint64_t n = v.size();
		h = Fnv(h, &n, sizeof(n));
		return v.empty() ? h : Fnv(h, v.data(), v.size() * sizeof(v[0]));
	}
	// A case-index list map, in key order (an unordered_map iterates in hash order).
	template <class M> uint64_t FnvLists(uint64_t h, const M& m)
	{
		std::vector<typename M::key_type> keys;
		for (const auto& e : m)
			keys.push_back(e.first);
		std::sort(keys.begin(), keys.end());
		for (const auto& k : keys)
		{
			h = Fnv(h, &k, sizeof(k));
			h = FnvVec(h, m.at(k));
		}
		return h;
	}
}
}

// Dev (no game needed): reads bots the way a test does - every key at once, each on its own thread - and
// writes what they hold (a hash of the cases, the per-case columns and the case lists) and the address
// space after, to `out`. spec: "<steamId> <character> <holdoutMod> <holdoutRem> <maxCases>" per bot, ';' between.
extern "C" __declspec(dllexport) int __cdecl BBCF_IM_DevLoadBots(const char* spec, char* out, int outSize)
{
	using namespace BotRuntime;
	struct Job { unsigned long long steam = 0; int character = 0, mod = 0, rem = 0; size_t cap = kMaxCases; };
	std::vector<Job> jobs;
	std::string all(spec ? spec : "");
	size_t at = 0;
	while (at <= all.size())
	{
		const size_t end = (std::min)(all.find(';', at), all.size());
		Job j;
		unsigned cap = 0;
		if (sscanf_s(all.substr(at, end - at).c_str(), "%llu %d %d %d %u", &j.steam, &j.character, &j.mod, &j.rem, &cap) >= 4)
		{
			if (cap)
				j.cap = cap;
			jobs.push_back(j);
		}
		at = end + 1;
	}
	std::vector<std::shared_ptr<Model>> models(jobs.size());
	std::vector<std::string> lines(jobs.size());
	std::vector<std::thread> threads;
	for (size_t i = 0; i < jobs.size(); ++i)
		threads.emplace_back([&, i] {
			auto model = std::make_shared<Model>();
			int replays = 0;
			std::string name, error;
			bool ok = false;
			try
			{
				ok = LoadModel(jobs[i].steam, jobs[i].character, jobs[i].mod, jobs[i].rem, false, *model, replays, name, error, -1, jobs[i].cap);
			}
			catch (...)
			{
				error = "threw";
			}
			const Model& m = *model;
			uint64_t h = 1469598103934665603ull;
			for (size_t c = 0; c < m.cases.size(); ++c)
				h = Fnv(h, &m.cases[c], sizeof(Case));
			uint64_t cols = 1469598103934665603ull;
			for (const auto* v : { &m.comboLeft, &m.comboLeftTrue, &m.comboLeftHit, &m.comboLeftLock, &m.oppHitstun, &m.sinceHit,
				&m.oppBurst, &m.burstCut, &m.wallUse, &m.dropTry, &m.routeMinMargin, &m.routeNextMargin, &m.routeHits, &m.selfLand,
				&m.oppLand, &m.odAge, &m.odLeft })
				cols = FnvVec(cols, *v);
			uint64_t lists = FnvLists(FnvLists(1469598103934665603ull, m.byPair), m.byPlan);
			char line[400];
			sprintf_s(line, "%llu_%d %s: %s, %d replays, %zu cases, cut by memory %d, cases %016llx, columns %016llx, lists %016llx",
				jobs[i].steam, jobs[i].character, name.c_str(), ok ? "ok" : error.c_str(), replays, m.cases.size(), m.cutByMemory ? 1 : 0,
				h, cols, lists);
			lines[i] = line;
			models[i] = model;
		});
	for (auto& t : threads)
		t.join();
	std::string text;
	for (const auto& l : lines)
		text += l + "\n";
	char space[200], heaps[600];
	DescribeAddressSpaceForLog(space, sizeof(space));
	DescribeHeapsForLog(heaps, sizeof(heaps));
	text += std::string(space) + "\n" + heaps + "\n";
	strncpy_s(out, outSize, text.c_str(), _TRUNCATE);
	LOG(1, "[BotRuntime] dev load:\n%s", text.c_str());
	static std::vector<std::shared_ptr<Model>> s_kept;   // loaded until the next call, as a test holds them
	s_kept = models;
	return (int)jobs.size();
}
#endif
