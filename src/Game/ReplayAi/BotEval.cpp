#include "BotEval.h"
#include "BotData.h"
#include "BotRuntime.h"
#include "BotRecorder.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/CharData.h"
#include "Game/GhidraDefs.h"
#include "Game/SnapshotApparatus/SnapshotApparatus.h"
#include "Game/gamestates.h"

#include <Windows.h>
#include <cstring>
#include <cstdio>
#include <sstream>

namespace BotEval
{
namespace
{
	// The replay manager's unpacked inputs (Battle_CopyInputBuffer 0x0069C930, read by
	// 0x0069DA80): u16 words at manager + 0x8D4, [round][side][0x3840 frames]; the round index
	// in use is at +0x64EDC.
	constexpr uintptr_t kInputTable = 0x8D4;
	constexpr int kFramesPerRound = 0x3840;
	constexpr uintptr_t kRoundIndex = 0x64EDC;
	constexpr int kLeadIn = 10;   // ticks logged before the takeover (state check against the recording)
	constexpr int kRecordLead = 40;   // "set record 1": his frames recorded before the takeover
	constexpr int kRecordMin = 130;   // ... and the least a recorded window runs after it (comboend)

	Plan g_plan;
	FILE* g_out = nullptr;
	// <plan>.done: how many of the plan's replays are done, rewritten after each one, so the
	// copy that split a test over several copies sees how far each share is (BotBuilder).
	std::wstring g_donePath;
	int g_replaysDone = 0;
	void WriteDone(bool closed = false)
	{
		FILE* f = nullptr;
		if (!g_donePath.empty() && _wfopen_s(&f, g_donePath.c_str(), L"wb") == 0 && f)
		{
			// "<done> <of> pid <pid>", then " end" once the log is closed (the share is over, however it ended)
			fprintf(f, "%d %d pid %lu%s\n", g_replaysDone, (int)g_plan.jobs.size(), GetCurrentProcessId(), closed ? " end" : "");
			fclose(f);
		}
	}
	bool g_active = false;
	// The replay's seed is set again on its first tick: the runtime mixes the clock into its random
	// state when it takes a side at the battle's start, after BeginReplay, and the bot draws (Burst
	// timing) while it only watches, so the lead-in has to be seeded too, not only the windows.
	uint32_t g_replaySeed = 0;
	bool g_reseed = false;
	int g_job = -1;
	int g_side = 0;
	size_t g_next = 0;      // window being waited for or run
	int g_odRound = 0;
	int g_windowsRun = 0;
	bool g_inWindow = false;
	// Rewinding plans: the state saved at the takeover, and the recording's inputs the bot overwrote.
	SnapshotApparatus* g_snap = nullptr;
	bool g_saved = false;
	std::vector<std::pair<uint16_t*, uint16_t>> g_overwritten;
	// Augment windows: the player's recorded inputs from the takeover on (copied before any are
	// rewritten), how late they are pressed, and whether a segment is being recorded.
	std::vector<uint16_t> g_augInputs;
	int g_augDelay = 0, g_augStart = 0;
	bool g_augRecording = false;
	int g_rewinds = 0, g_saveFailures = 0;
	// comboend: frames since the opponent was last in hitstun in this window
	int g_comboGap = 0;
	int g_extendGap = 0;   // extend: frames since the opponent was last in hitstun
	// "defend" windows: once the bot lands a hit, the opponent stops replaying his recording and
	// defends as a person would (DefenderInput). A recorded opponent never techs or blocks on cue,
	// so a late link still connected and the test could not see the drops live fights show
	// (replayai_combo_audit.py: Heythan's Ragna 19% in the test, 36% live, 2026-11-22).
	bool g_defending = false;
	int g_prevOppHitstun = 0;

	// The defender's input for this frame, as the replay input table holds it (screen directions,
	// A 0x10): in the air or knocked down, a button every other frame (it techs the first frame it
	// may); hit on the ground, hold block for the frame hitstun ends; free, block (low, or high
	// against an attacker in the air).
	uint16_t DefenderInput(const CharData* me, const CharData* attacker, int frame)
	{
		const bool attackerRight = attacker->position_x > me->position_x;
		const uint16_t back = attackerRight ? 4 : 6, downBack = attackerRight ? 1 : 3;
		const bool knockedDown = strncmp(me->currentAction, "CmnAct", 6) == 0 && strstr(me->currentAction, "Down") &&
			!strstr(me->currentAction, "Ukemi");
		if (me->position_y > 0 || knockedDown)
			return (frame & 1) ? (uint16_t)(5 | 0x10) : (uint16_t)5;
		if (me->hitstun > 0)
			return downBack;
		return attacker->position_y > 0 ? back : downBack;
	}
	// warm: the bot is watching (stepped) now; it starts fresh when it comes back to watching
	bool g_watching = true;
	bool g_selfRecording = false;
	// repeat: runs of the current window left after this one, this run's number, and the
	// recorder's mark taken at the end of the takeover tick
	int g_repeatLeft = 0, g_repeatIndex = 0;
	uint32_t g_windowSeed = 1;
	// "set explain 1" (dev): each decision's [BotExplain] line follows a [BotTick] line with its round and frame,
	// so the log can be read next to the out.csv rows
	bool g_tickLog = false;

	// The window's last CSV row and whether the bot was acting on it. A KO ends the fight state on the next tick,
	// before that tick's row, so the window's rows stopped short of the kill (the opponent at 1-766 life) and the
	// scorer left the whole moment out (under 120 rows) - both sides, so which moments counted moved with the bot's
	// kills (2026-12-11: Monarch 50 -> 45 combo moments between two runs). WriteKoRow repeats it, one frame on, with
	// the life the round ended on.
	char g_lastRow[1024] = {};
	bool g_lastRowAct = false;
	void WriteKoRow(int selfHp, int oppHp)
	{
		if (!g_out || !g_lastRow[0] || !g_lastRowAct)
			return;
		std::vector<std::string> f;
		std::string cur;
		for (const char* c = g_lastRow; *c && *c != '\n'; ++c)
		{
			if (*c == ',') { f.push_back(cur); cur.clear(); }
			else cur += *c;
		}
		f.push_back(cur);
		if (f.size() < 11)
			return;
		f[5] = std::to_string(atoi(f[5].c_str()) + 1);   // frame
		f[9] = std::to_string(selfHp);
		f[10] = std::to_string(oppHp);
		std::string row;
		for (size_t i = 0; i < f.size(); ++i)
			row += (i ? "," : "") + f[i];
		fprintf(g_out, "%s\n", row.c_str());
		g_lastRow[0] = 0;
	}

	std::vector<uint16_t> g_lateInputs;   // set botlate: the bot's decisions of this run, in order   // the current window's random state at its start (set sameseed)
	bool g_markPending = false;
	// branch: rollouts of every option of one combo decision, from save state 1
	constexpr int kBranchMax = 6;        // branch points per run (6 since 2026-11-25: every commit point of a combo)
	constexpr int kBranchFrames = 360;   // longest rollout (360 since 2026-11-25: a route plays to its end; 120 cut long combos)
	struct BranchLog                     // one branch point in <plan>.picks.bin
	{
		int32_t job, window, run, round, frame, chosen, n, mismatches;
		// the extra rollout: the own choice again, played as the bot plays without routeCommit (frame by frame;
		// 2026-11-25 - before, with its later random draws changed); its strict damage (to the opponent's first
		// frame out of hitstun)
		int32_t noiseDamage, noiseLastHit, noiseFrames, noiseStrict;
		int32_t damage[BotRuntime::kPickOptions];   // what the combo dealt from the branch point on
		int32_t lastHit[BotRuntime::kPickOptions];  // frames to the last frame of hitstun (gap rule)
		int32_t frames[BotRuntime::kPickOptions];   // frames played out
		int32_t strict[BotRuntime::kPickOptions];   // damage to the opponent's first frame out of hitstun (a true combo)
		BotRuntime::PickRecord rec;
	};
	struct Branch
	{
		bool active = false;
		int k = 0, ticks = 0, gap = 0, last = 0, startHp = 0, minHp = 0, round = 0, strictMin = 0;
		bool strictDone = false;
		std::vector<uint16_t> lateSaved;   // botlate's queue at the branch point (every rollout starts from it)
		BranchLog log{};
	} g_br;
	int g_branchesThisRun = 0;
	long long g_branchPoints = 0, g_branchMismatch = 0;
	uint32_t g_branchRng = 1;
	FILE* g_picks = nullptr;
	// Where a test's time goes (logged at the end): bot steps while playing and while only
	// watching, and the whole tick observer.
	LARGE_INTEGER g_qpf = {};
	double g_msAct = 0, g_msWatch = 0, g_msAll = 0;
	long long g_nAct = 0, g_nWatch = 0, g_nTicks = 0, g_nSkipped = 0;
	double g_msNet = 0, g_msSearch = 0, g_msScan = 0;
	long long g_nSearch = 0, g_nCandidates = 0;
	int g_endedEarly = 0;
	double Ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b) { return (double)(b.QuadPart - a.QuadPart) * 1000.0 / g_qpf.QuadPart; }

	// Back to the takeover frame: the replay goes on as recorded from there.
	void Rewind()
	{
		if (g_augRecording || g_selfRecording)
		{
			g_augRecording = false;
			g_selfRecording = false;
			BotRecorder::Finish();
		}
		if (!g_saved)
			return;
		g_saved = false;
		if (g_snap && g_snap->load_snapshot_index(0))
			++g_rewinds;
		else
			LOG(1, "[BotEval] rewind failed\n");
		for (auto o = g_overwritten.rbegin(); o != g_overwritten.rend(); ++o)
			*o->first = o->second;   // backwards: a frame written twice gets its original back
		g_overwritten.clear();
		BotRuntime::EvalRestoreMemory();
		if (g_plan.oppSteamId)
			BotRuntime::EvalRestoreMemory(1);
	}

	int FramesOf(const BotEval::Window& w) { return w.frames > 0 ? w.frames : g_plan.windowFrames; }


	char* Base() { return GetBbcfBaseAdress(); }
	char* Manager() { return Base() + ADDR_ReplayManagerSingleton; }

	constexpr int kStageWall = 1865000;   // characters stop at x = +-this on every stage

	// The first of the player's own objects (not the player): Carl's doll, Kokonoe's trap... and
	// how many he has.
	const CharData* OwnObject(const CharData* self, const CharData* opp, int* count = nullptr)
	{
		const CharData* first = nullptr;
		int n = 0;
		if (g_gameVals.pEntityList)
			for (int i = 2; i < g_gameVals.entityCount; ++i)
			{
				const CharData* e = (const CharData*)g_gameVals.pEntityList[i];
				if (!e || e == self || e->unknownStatus1 != 1 || !e->pJonbEntryBegin)
					continue;
				const CharData* r = e;
				for (int hops = 0; r && hops < 8 && r != self && r != opp && r->ownerEntity != r; ++hops)
					r = r->ownerEntity;
				if (r != self)
					continue;
				if (!first)
					first = e;
				++n;
			}
		if (count)
			*count = n;
		return first;
	}

	// Combo envelopes: the situation of run `run` of an "env" window (Plan::EnvVariant).
	void ApplyEnvVariant(int run, CharData* self, CharData* opp)
	{
		if (run < 0 || run >= (int)g_plan.envVariants.size())
			return;
		const Plan::EnvVariant& v = g_plan.envVariants[run];
		g_augDelay = (std::max)(0, (std::min)(v.delay, 8));
		const int toOpp = opp->position_x >= self->position_x ? 1 : -1;
		if (v.dx)
			self->position_x -= toOpp * v.dx * 1000;   // + = farther from the opponent
		if (v.wall)
		{
			// both toward the wall behind the opponent (+) or away from it (-), never past a wall
			int shift = toOpp * v.wall * 1000;
			const int lo = -kStageWall - (std::min)(self->position_x, opp->position_x);
			const int hi = kStageWall - (std::max)(self->position_x, opp->position_x);
			shift = (std::max)(lo, (std::min)(hi, shift));
			self->position_x += shift;
			opp->position_x += shift;
		}
		if (v.objDx && g_gameVals.pEntityList)
			for (int i = 2; i < g_gameVals.entityCount; ++i)
			{
				CharData* e = (CharData*)g_gameVals.pEntityList[i];
				if (!e || e == self || e->unknownStatus1 != 1)
					continue;
				const CharData* r = e;
				for (int hops = 0; r && hops < 8 && r != self && r != opp && r->ownerEntity != r; ++hops)
					r = r->ownerEntity;
				if (r == self)
					e->position_x += toOpp * v.objDx * 1000;   // + = toward the opponent
			}
	}

	// ---- combo envelopes: the edge search (Plan::envAxes) -------------------------------------
	enum EnvDim { Env_Dx, Env_Wall, Env_Delay, Env_ObjX, Env_ObjY, Env_SelfY, Env_OppY, Env_Dims };
	constexpr int kEnvMaxRuns = 95;   // the log's window column is window * 100 + run
	struct EnvState
	{
		int cur[Env_Dims] = {};      // this run's changes
		int phase = 0;               // 0 the reference run, 1 edge search, 2 mixed runs
		size_t axis = 0;             // Plan::envAxes being searched
		bool extremeTried = false;
		int lo = 0, hi = 0;          // the value that works / the one that fails
		int found[32] = {};          // per axis: the farthest value found to work
		int mixLeft = 0;
		int baseDamage = 0;
		bool selfAir = false, oppAir = false, hasObj = false, objAir = false;   // from the reference run
		int baseLastHit = 0;         // frames from the takeover to the reference run's last hit
		bool baseKnock = false;      // the reference run ended in a knockdown
		// this run
		int startHp = 0, minHp = 0;
		int ticks = 0, lastHit = 0;  // ticks since the takeover; the tick of the combo's last damage
		bool hit = false, over = false;
		bool endKnock = false;       // knocked down since the combo's last hit (it ends in a knockdown)
		uint32_t opener = 0;
		int startFrame = 0, dist = 0, wallPx = 0, selfY = 0, oppY = 0, objRel = 0, objY = 0, objCount = 0;
		uint32_t rng = 1;
	};
	EnvState g_env;

	bool EnvSearching() { return g_plan.envelope && !g_plan.envAxes.empty(); }

	bool KnockedDown(const CharData* c)
	{
		const char* a = c->currentAction;
		return strncmp(a, "CmnAct", 6) == 0 && strstr(a, "Down") && !strstr(a, "Ukemi") && !strstr(a, "Jump");
	}

	// A hit or knockdown reaction (not a tech, a guard or anything he can act out of): in his recordings people block,
	// jump, dash and attack out of every other state with the hitstun counter still running (UkemiLandNLanding: 3420
	// times with 4+ frames on it; Jin's 2A beat play_guy's dash > MidAssault from there)
	bool HitReaction(const char* a)
	{
		if (strncmp(a, "CmnAct", 6) != 0 || strstr(a, "Ukemi") || strstr(a, "Guard"))
			return false;
		return strncmp(a, "CmnActHit", 9) == 0 || strstr(a, "Down") || strstr(a, "Blowoff") || strstr(a, "Bound") || strstr(a, "Aomuke") ||
			strstr(a, "Utsubuse") || strstr(a, "Slide") || strstr(a, "Crash") || strstr(a, "Fumi") || strstr(a, "Stagger") || strstr(a, "Kirimomi");
	}
	// still in the combo: hitstun left, and with truelock also in a hit reaction
	bool OppLocked(const CharData* opp)
	{
		return opp->hitstun > 0 && (g_plan.trueLock <= 0 || HitReaction(opp->currentAction));
	}

	// The changes of g_env.cur, then this run's start situation and damage tracking.
	void EnvApply(CharData* self, CharData* opp)
	{
		const int* v = g_env.cur;
		g_augDelay = (std::max)(0, (std::min)(v[Env_Delay], 15));
		const int toOpp = opp->position_x >= self->position_x ? 1 : -1;
		if (v[Env_Dx])
			self->position_x -= toOpp * v[Env_Dx] * 1000;   // + = farther from the opponent
		if (v[Env_Wall])
		{
			int shift = toOpp * v[Env_Wall] * 1000;   // + = both toward the wall behind the opponent
			const int lo = -kStageWall - (std::min)(self->position_x, opp->position_x);
			const int hi = kStageWall - (std::max)(self->position_x, opp->position_x);
			shift = (std::max)(lo, (std::min)(hi, shift));
			self->position_x += shift;
			opp->position_x += shift;
		}
		if (v[Env_SelfY])
			self->position_y = (std::max)(0, self->position_y + v[Env_SelfY] * 1000);
		if (v[Env_OppY])
			opp->position_y = (std::max)(0, opp->position_y + v[Env_OppY] * 1000);
		if ((v[Env_ObjX] || v[Env_ObjY]) && g_gameVals.pEntityList)
			for (int i = 2; i < g_gameVals.entityCount; ++i)
			{
				CharData* e = (CharData*)g_gameVals.pEntityList[i];
				if (!e || e == self || e->unknownStatus1 != 1)
					continue;
				const CharData* r = e;
				for (int hops = 0; r && hops < 8 && r != self && r != opp && r->ownerEntity != r; ++hops)
					r = r->ownerEntity;
				if (r != self)
					continue;
				// (inside the walls; up or down only for an object already in the air: Carl's doll and a
				// ground trap never leave the floor, and a state the game cannot produce teaches nothing)
				e->position_x = (std::max)(-kStageWall, (std::min)(kStageWall, e->position_x + toOpp * v[Env_ObjX] * 1000));
				if (e->position_y > 0)
					e->position_y = (std::max)(0, e->position_y + v[Env_ObjY] * 1000);
			}
		EnvState& s = g_env;
		s.startHp = s.minHp = opp->currentHP;
		s.ticks = s.lastHit = 0;
		s.hit = s.over = s.endKnock = false;
		s.opener = 0;
		s.dist = abs(self->position_x - opp->position_x) / 1000;
		s.wallPx = (toOpp > 0 ? kStageWall - opp->position_x : kStageWall + opp->position_x) / 1000;
		s.selfY = self->position_y / 1000;
		s.oppY = opp->position_y / 1000;
		const CharData* obj = OwnObject(self, opp, &s.objCount);
		s.objRel = obj ? (obj->position_x - self->position_x) * toOpp / 1000 : 0;
		s.objY = obj ? (obj->position_y - self->position_y) / 1000 : 0;
	}

	// Every tick of an envelope run: the combo's damage under the strict rule (it ends the first
	// frame the opponent can act: out of hitstun and not knocked down, or when he is hit).
	void EnvTick(const CharData* self, const CharData* opp)
	{
		EnvState& s = g_env;
		++s.ticks;
		if (s.over)
			return;
		if (!s.hit && opp->hitstun > 0)
		{
			s.hit = true;
			s.opener = BotData::HashAction(self->currentAction);
		}
		if (!s.hit)
			return;
		if (self->hitstun > 0 || (!OppLocked(opp) && !KnockedDown(opp)))
		{
			s.over = true;
			return;
		}
		if (opp->currentHP < s.minHp)
		{
			s.minHp = opp->currentHP;
			s.lastHit = s.ticks;
			s.endKnock = false;
		}
		if (KnockedDown(opp))
			s.endKnock = true;
	}

	bool EnvApplies(const Plan::EnvAxis& a)
	{
		if (a.dim == Env_ObjX)
			return g_env.hasObj;
		if (a.dim == Env_ObjY)
			return g_env.objAir;
		if (a.dim == Env_SelfY)
			return g_env.selfAir;
		if (a.dim == Env_OppY)
			return g_env.oppAir;
		return true;
	}

	// The run just ended: its row, then the next run's changes. False: the window is done.
	bool EnvNext()
	{
		EnvState& s = g_env;
		const PlanJob& job = g_plan.jobs[g_job];
		const int damage = s.hit ? s.startHp - s.minHp : 0;
		// Works: 80% of the reference's damage, and when the reference ended in a knockdown (his oki)
		// so does this run. (A "still a combo at the reference's last hit" rule was measured on the
		// grid runs, 2026-11-23: 92-97% of what it rejected ended the same way, mostly at 95%+ of
		// the damage - the last hit only came a few frames sooner; the knockdown rule catches the
		// lost-oki routes, 0-0.2% of runs.)
		const bool works = s.phase > 0 && damage * 10 >= s.baseDamage * 8 && (s.endKnock || !s.baseKnock);
		if (g_out)
			fprintf(g_out, "%d,%s,%d,envrun,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%08X,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
				job.index >= 0 ? job.index : g_job, job.filename.c_str(), (int)g_next * 100 + g_repeatIndex, s.phase,
				s.phase == 1 ? g_plan.envAxes[s.axis].dim : -1,
				s.cur[0], s.cur[1], s.cur[2], s.cur[3], s.cur[4], s.cur[5], s.cur[6],
				damage, s.phase == 0 ? damage : s.baseDamage, s.phase == 0 ? 1 : works ? 1 : 0, s.opener,
				s.dist, s.wallPx, s.selfY, s.oppY, s.objRel, s.objY, s.objCount, s.startFrame, s.lastHit, s.endKnock ? 1 : 0);
		if (g_repeatIndex + 1 >= kEnvMaxRuns)
			return false;
		const std::vector<Plan::EnvAxis>& axes = g_plan.envAxes;
		auto startAxis = [&](size_t from) {
			s.axis = from;
			while (s.axis < axes.size() && !EnvApplies(axes[s.axis]))
				++s.axis;
			memset(s.cur, 0, sizeof(s.cur));
			if (s.axis < axes.size())
			{
				s.extremeTried = false;
				s.cur[axes[s.axis].dim] = axes[s.axis].extreme;
				return true;
			}
			return false;
		};
		auto startMix = [&]() {
			if (s.mixLeft <= 0)
				return false;
			--s.mixLeft;
			memset(s.cur, 0, sizeof(s.cur));
			// every axis at once: per dimension one side (one axis), a random share of how far it worked
			bool any = false;
			for (int d = 0; d < Env_Dims; ++d)
			{
				int sides[4], n = 0;
				for (size_t a = 0; a < axes.size() && a < 32; ++a)
					if (axes[a].dim == d && EnvApplies(axes[a]) && s.found[a] != 0 && n < 4)
						sides[n++] = (int)a;
				if (!n)
					continue;
				s.rng = s.rng * 1664525u + 1013904223u;
				const int a = sides[(s.rng >> 8) % n];
				s.rng = s.rng * 1664525u + 1013904223u;
				s.cur[d] = (int)((long long)s.found[a] * (int)((s.rng >> 8) % 101) / 100);
				any = true;
			}
			return any;
		};
		if (s.phase == 0)
		{
			if (damage <= 0)
				return false;   // his own combo does not survive the defender: nothing to measure against
			s.baseDamage = damage;
			s.selfAir = s.selfY > 0;
			s.oppAir = s.oppY > 0;
			s.hasObj = s.objCount > 0;
			s.objAir = s.hasObj && s.objY + s.selfY > 0;   // (objY is from him: the object's own height above the floor)
			s.baseLastHit = s.lastHit;
			s.baseKnock = s.endKnock;
			memset(s.found, 0, sizeof(s.found));
			s.mixLeft = g_plan.envMix;
			s.rng = 0x9E3779B9u ^ ((uint32_t)g_next * 2654435761u) ^ (uint32_t)g_job;
			s.phase = 1;
			if (startAxis(0))
				return true;
			s.phase = 2;
			return startMix();
		}
		if (s.phase == 1)
		{
			const Plan::EnvAxis& a = axes[s.axis];
			const int v = s.cur[a.dim];
			bool next = false;
			if (!s.extremeTried)
			{
				s.extremeTried = true;
				if (works)
				{
					if (s.axis < 32) s.found[s.axis] = v;   // works all the way out
					next = true;
				}
				else
				{
					s.lo = 0;
					s.hi = v;
				}
			}
			else if (works)
				s.lo = v;
			else
				s.hi = v;
			if (!next && abs(s.hi - s.lo) <= a.precision)
			{
				if (s.axis < 32) s.found[s.axis] = s.lo;
				next = true;
			}
			if (!next)
			{
				memset(s.cur, 0, sizeof(s.cur));
				s.cur[a.dim] = (s.lo + s.hi) / 2;
				return true;
			}
			if (startAxis(s.axis + 1))
				return true;
			s.phase = 2;
			return startMix();
		}
		return startMix();
	}

	// "set repeat N": the window just ended is played again from its save state (the save state
	// stays). Returns false when it is not to be repeated (the caller rewinds and moves on).
	bool RepeatWindow()
	{
		if (EnvSearching())
		{
			// the edge search decides whether there is another run, and its changes
			if (!g_saved || g_next >= g_plan.jobs[g_job].windows.size() || !EnvNext())
				return false;
			g_repeatLeft = 1;
		}
		if (!g_saved || g_repeatLeft <= 0 || g_plan.augment ||
			(g_plan.sameSeed && !BotRuntime::EvalTeacherUsed()) || g_next >= g_plan.jobs[g_job].windows.size())
			return false;
		if (!(g_snap && g_snap->load_snapshot_index(0)))
		{
			LOG(1, "[BotEval] rewind for a repeat failed\n");
			g_repeatLeft = 0;
			return false;
		}
		--g_repeatLeft;
		++g_repeatIndex;
		g_branchesThisRun = 0;
		++g_rewinds;
		++g_windowsRun;
		for (auto o = g_overwritten.rbegin(); o != g_overwritten.rend(); ++o)
			*o->first = o->second;
		g_overwritten.clear();
		BotRuntime::EvalRestoreMemory();
		BotRuntime::EvalTeacher(g_repeatIndex);   // `set teacher 1`: each run the next of his combos
		if (g_plan.sameSeed)
			BotRuntime::EvalSeed(g_windowSeed);
		if (g_plan.oppSteamId)
			BotRuntime::EvalRestoreMemory(1);
		const PlanJob& job = g_plan.jobs[g_job];
		const Window& w = job.windows[g_next];
		if (g_selfRecording)
		{
			char name[40];
			sprintf_s(name, "%.12s@%d.%d_s%ur%d", job.filename.c_str(), w.round, w.start, g_plan.seed, g_repeatIndex);
			BotRecorder::Restart(name);
		}
		// the takeover tick again: its shift, the bot's decision for that frame
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		CharData* self = sides[g_side];
		CharData* opp = sides[1 - g_side];
		if (w.kind.compare(0, 5, "shift") == 0)
		{
			int px = 0;
			sscanf_s(w.kind.c_str(), "shift%d", &px);
			self->position_x += (self->facingLeft ? 1 : -1) * px * 1000;
		}
		if (g_plan.envelope)
		{
			if (EnvSearching())
			{
				EnvApply(self, opp);
				g_env.startFrame = *(const int*)(Manager() + OFFSET_ReplayManager_PlaybackFrame);
			}
			else
				ApplyEnvVariant(g_repeatIndex, self, opp);
			g_defending = false;
			g_prevOppHitstun = opp->hitstun;
			char* m = Manager();
			const int ri = *(const int*)(m + kRoundIndex);
			const int fr = *(const int*)(m + OFFSET_ReplayManager_PlaybackFrame);
			if (ri >= 0 && ri < 6 && fr >= 0 && fr < kFramesPerRound && !g_augInputs.empty())
			{
				uint16_t* table = (uint16_t*)(m + kInputTable) + (g_side + ri * 2) * kFramesPerRound;
				g_overwritten.emplace_back(&table[fr], table[fr]);
				table[fr] = g_augInputs[0];
			}
			g_inWindow = true;
			g_lateInputs.clear();
			g_comboGap = 0;
			return true;
		}
		char* manager = Manager();
		const int roundIndex = *(const int*)(manager + kRoundIndex);
		const int frame = *(const int*)(manager + OFFSET_ReplayManager_PlaybackFrame);
		if (roundIndex >= 0 && roundIndex < 6 && frame >= 0 && frame < kFramesPerRound)
		{
			uint16_t* table = (uint16_t*)(manager + kInputTable) + (g_side + roundIndex * 2) * kFramesPerRound;
			if (g_tickLog)
				LOG(1, "[BotTick] r%d f%d\n", roundIndex + 1, frame);
			const int input = BotRuntime::EvalStep(self, opp, true);
			g_overwritten.emplace_back(&table[frame], table[frame]);
			table[frame] = (uint16_t)(input >= 0 ? input : 5);
			if (g_plan.oppSteamId)
			{
				const int oppInput = BotRuntime::EvalStep(opp, self, true, 1);
				uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
				if (oppInput >= 0)
				{
					g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
					oppTable[frame] = (uint16_t)oppInput;
				}
			}
		}
		g_inWindow = true;
		g_lateInputs.clear();
		g_comboGap = 0;
		return true;
	}

	uint32_t BranchRand()
	{
		g_branchRng = g_branchRng * 1664525u + 1013904223u;
		return g_branchRng >> 8;
	}

	// The bot's decision for the frame the game is on, written into the replay's input table
	// (the next tick reads it), as on any tick the bot plays.
	// A rollout tick, played as the exam's own tick plays it (2026-11-25: rollouts ran without these two,
	// so every branch rollout had an opponent who never techs or blocks and no input delay - and none of
	// their numbers carried over to the exam): the bot's input late by botlate, and the defender.
	void StepInto()
	{
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		char* manager = Manager();
		const int roundIndex = *(const int*)(manager + kRoundIndex);
		const int frame = *(const int*)(manager + OFFSET_ReplayManager_PlaybackFrame);
		if (roundIndex < 0 || roundIndex >= 6 || frame < 0 || frame >= kFramesPerRound)
			return;
		uint16_t* table = (uint16_t*)(manager + kInputTable) + (g_side + roundIndex * 2) * kFramesPerRound;
		if (g_tickLog)
			LOG(1, "[BotTick] r%d f%d\n", roundIndex + 1, frame);
		const int input = BotRuntime::EvalStep(sides[g_side], sides[1 - g_side], true);
		g_overwritten.emplace_back(&table[frame], table[frame]);
		uint16_t played = (uint16_t)(input >= 0 ? input : 5);
		if (g_plan.botLate > 0)
		{
			g_lateInputs.push_back(played);
			played = g_lateInputs.size() > (size_t)g_plan.botLate ? g_lateInputs[g_lateInputs.size() - 1 - g_plan.botLate] : (uint16_t)5;
		}
		table[frame] = played;
		if (g_defending && !g_plan.oppSteamId)
		{
			uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
			g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
			oppTable[frame] = DefenderInput(sides[1 - g_side], sides[g_side], frame);
		}
		if (g_plan.oppSteamId)
		{
			// the opponent bot, as the exam's own tick plays it
			const int oppInput = BotRuntime::EvalStep(sides[1 - g_side], sides[g_side], true, 1);
			if (oppInput >= 0)
			{
				uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
				g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
				oppTable[frame] = (uint16_t)oppInput;
			}
		}
	}

	// The decision just replayed at the branch point must be the one first logged (same
	// memory, same random state): counted when it is not.
	void CheckBranchDecision()
	{
		BotRuntime::PickRecord r;
		BotRuntime::EvalLastPick(r);
		if (!r.valid || r.n != g_br.log.rec.n || r.opt[0].caseIndex != g_br.log.rec.opt[0].caseIndex)
		{
			++g_br.log.mismatches;
			// dev (2026-12-05): what differs in a replayed decision
			const BotRuntime::PickRecord& a = g_br.log.rec;
			int liveDiff = -1;
			for (int k = 0; k < BotRuntime::kPickLive && liveDiff < 0; ++k)
				if (a.live[k] != r.live[k])
					liveDiff = k;
			LOG(1, "[BotEval] branch mismatch: valid %d n %d/%d case0 %d/%d cost0 %.2f/%.2f chosen %d/%d first live diff %d (%.1f/%.1f)\n",
				r.valid, a.n, r.n, a.opt[0].caseIndex, r.opt[0].caseIndex, a.opt[0].cost, r.opt[0].cost, a.chosen, r.chosen,
				liveDiff, liveDiff >= 0 ? a.live[liveDiff] : 0.f, liveDiff >= 0 ? r.live[liveDiff] : 0.f);
		}
	}

	// A rollout is over: its result, then back to the branch point for the next option, or,
	// once every option is done, the run's own choice there and the run goes on.
	void BranchNext()
	{
		Branch& b = g_br;
		if (b.k < b.log.n)
		{
			b.log.damage[b.k] = b.startHp - b.minHp;
			b.log.lastHit[b.k] = b.last;
			b.log.frames[b.k] = b.ticks;
			b.log.strict[b.k] = b.startHp - b.strictMin;
		}
		else
		{
			b.log.noiseDamage = b.startHp - b.minHp;
			b.log.noiseLastHit = b.last;
			b.log.noiseFrames = b.ticks;
			b.log.noiseStrict = b.startHp - b.strictMin;
		}
		++b.k;
		if (!(g_snap && g_snap->load_snapshot_index(1)))
		{
			LOG(1, "[BotEval] branch: save state 1 did not load\n");
			b.active = false;
			return;
		}
		BotRuntime::EvalRestoreMemory(0, 1);
		if (g_plan.oppSteamId)
			BotRuntime::EvalRestoreMemory(1, 1);
		g_lateInputs = b.lateSaved;
		b.ticks = b.gap = b.last = 0;
		b.minHp = b.strictMin = b.startHp;
		b.strictDone = false;
		BotRuntime::EvalSuspendRouteCommit(false);
		if (b.k < b.log.n)
		{
			BotRuntime::EvalForcePick(b.k);
			StepInto();
			CheckBranchDecision();
			return;
		}
		if (b.k == b.log.n)
		{
			// one more rollout: the own choice, with the bot's later random draws changed (how
			// much of the spread between options is the pick, how much the draws after it)
			// (no forced pick: an index of the commit point's options means another option in a plain search -
			// 2026-11-25, it made this baseline a random first pick)
			BotRuntime::EvalForcePick(-1);
			BotRuntime::EvalSuspendRouteCommit(true);
			StepInto();
			return;
		}
		BotRuntime::EvalSuspendRouteCommit(false);
		// branch 300: an oracle - the run goes on with whichever played best (strict damage), the bot's own
		// play without routeCommit included (an upper bound of choosing routes at the commit point)
		if (g_plan.branch >= 300)
		{
			int best = -1;
			int bestDamage = b.log.noiseStrict;
			for (int k = 0; k < b.log.n; ++k)
				if (b.log.strict[k] > bestDamage)
					bestDamage = b.log.strict[k], best = k;
			if (best >= 0)
				BotRuntime::EvalForcePick(best);
			else
			{
				BotRuntime::EvalForcePick(-1);
				BotRuntime::EvalSuspendRouteCommit(true);   // until this combo ends (BotRuntime)
			}
		}
		StepInto();
		if (g_picks)
			fwrite(&b.log, sizeof(b.log), 1, g_picks);
		++g_branchPoints;
		if (b.log.mismatches)
			++g_branchMismatch;
		b.active = false;
	}

	// A tick of a rollout: the combo is followed by the exam's rule (hitstun, gaps of up to 12).
	void BranchTick()
	{
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		CharData* self = sides[g_side];
		CharData* opp = sides[1 - g_side];
		const bool fight = *g_gameVals.pMatchState == MatchState_Fight;
		const int round = *(const int*)(Base() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
		Branch& b = g_br;
		if (fight && round == b.round)
		{
			++b.ticks;
			if (opp->hitstun > 0)
			{
				b.last = b.ticks;
				b.gap = 0;
			}
			else
				++b.gap;
			if (b.gap <= 12)
				b.minHp = (std::min)(b.minHp, (int)opp->currentHP);
			if (!OppLocked(opp))
				b.strictDone = true;
			if (!b.strictDone)
				b.strictMin = (std::min)(b.strictMin, (int)opp->currentHP);
		}
		if (!fight || round != b.round || b.gap > 12 || b.ticks >= kBranchFrames || self->currentHP <= 0 || opp->currentHP <= 0)
			BranchNext();
		else
			StepInto();
	}
}

namespace
{
	// tryall: every recorded combo from the takeover (Plan::tryAll)
	struct TryAllState
	{
		bool pending = false, active = false;
		std::vector<BotRuntime::TryCombo> list;
		size_t k = 0;                 // the combo being played
		int ticks = 0, gap = 0, firstHit = -1, lastHit = 0, round = 0, startHp = 0, minHp = 0, strictMin = 0, liveDx = 0;
		bool strictDone = false;
		std::vector<uint16_t> lateSaved;
	} g_try;
	FILE* g_tryLog = nullptr;

	// this tick's input of the combo being played, and the defender's
	void TryInto()
	{
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		char* manager = Manager();
		const int roundIndex = *(const int*)(manager + kRoundIndex);
		const int frame = *(const int*)(manager + OFFSET_ReplayManager_PlaybackFrame);
		if (roundIndex < 0 || roundIndex >= 6 || frame < 0 || frame >= kFramesPerRound)
			return;
		const BotRuntime::TryCombo& t = g_try.list[g_try.k];
		uint16_t* table = (uint16_t*)(manager + kInputTable) + (g_side + roundIndex * 2) * kFramesPerRound;
		g_overwritten.emplace_back(&table[frame], table[frame]);
		table[frame] = (size_t)g_try.ticks < t.inputs.size() ? (uint16_t)t.inputs[g_try.ticks] : (uint16_t)5;
		uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
		g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
		oppTable[frame] = DefenderInput(sides[1 - g_side], sides[g_side], frame);
	}

	void TryRestart()
	{
		g_try.ticks = g_try.gap = g_try.lastHit = 0;
		g_try.firstHit = -1;
		g_try.minHp = g_try.strictMin = g_try.startHp;
		g_try.strictDone = false;
	}

	// a combo is over: its row, then the next one from the saved moment, or back to the moment and the window goes on
	void TryNext(bool killed)
	{
		TryAllState& t = g_try;
		const BotRuntime::TryCombo& c = t.list[t.k];
		if (g_tryLog)
		{
			fprintf(g_tryLog, "%d\t%zu\t%u\t%d\t%d\t%d\t%zu\t%d\t%d\t%d\t%d\t%d\t%d\t%08X\t%d\t%d\t%d\t%d\t%d\t",
				(int)g_next, t.k, c.startCase, t.liveDx, c.recDx, c.recOppStun, c.inputs.size(), t.firstHit, t.lastHit,
				t.startHp - t.strictMin, t.startHp - t.minHp, killed ? 1 : 0, c.recDamage, c.starter,
				c.recStartStun, c.recCounter, c.recComboTime4, c.recOppAir, c.recSelfTime);
			for (int r = 0; r < 8 && c.route[r]; ++r)
				fprintf(g_tryLog, "%s%08X", r ? "," : "", c.route[r]);
			fprintf(g_tryLog, "\n");
		}
		do
			++t.k;
		while (t.k < t.list.size() && (int)(t.k % g_plan.tryCopies) != g_plan.trySlice);
		if (!(g_snap && g_snap->load_snapshot_index(1)))
		{
			LOG(1, "[BotEval] tryall: save state 1 did not load\n");
			t.active = false;
			return;
		}
		BotRuntime::EvalRestoreMemory(0, 1);
		g_lateInputs = t.lateSaved;
		TryRestart();
		if (t.k < t.list.size())
		{
			TryInto();
			return;
		}
		t.active = false;
		if (g_tryLog)
			fflush(g_tryLog);
		LOG(1, "[BotEval] tryall: window %d done (%zu combos)\n", (int)g_next, t.list.size());
		StepInto();
	}

	void TryTick()
	{
		CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
		CharData* self = sides[g_side];
		CharData* opp = sides[1 - g_side];
		const bool fight = *g_gameVals.pMatchState == MatchState_Fight;
		const int round = *(const int*)(Base() + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
		TryAllState& t = g_try;
		const int len = (int)t.list[t.k].inputs.size();
		if (fight && round == t.round)
		{
			++t.ticks;
			if (opp->hitstun > 0)
			{
				if (t.firstHit < 0)
					t.firstHit = t.ticks;
				t.lastHit = t.ticks;
				t.gap = 0;
			}
			else if (t.firstHit >= 0)
				++t.gap;
			if (t.firstHit >= 0)
			{
				if (t.gap <= 12)
					t.minHp = (std::min)(t.minHp, (int)opp->currentHP);
				if (!OppLocked(opp))
					t.strictDone = true;
				if (!t.strictDone)
					t.strictMin = (std::min)(t.strictMin, (int)opp->currentHP);
			}
		}
		const bool killed = opp->currentHP <= 0;
		const bool over = !fight || round != t.round || self->currentHP <= 0 || killed || t.ticks >= len + 120 ||
			(t.firstHit < 0 && t.ticks > len + 20) || (t.firstHit >= 0 && t.gap > 12 && t.ticks >= len);
		if (over)
			TryNext(killed);
		else
			TryInto();
	}
}

bool LoadPlan(const std::wstring& path, Plan& plan, std::string& error)
{
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
	{
		error = "plan file missing";
		return false;
	}
	plan = Plan();
	static char line[16384];
	bool header = false;
	while (fgets(line, sizeof(line), f))
	{
		std::istringstream in(line);
		std::string first;
		if (!(in >> first))
			continue;
		if (!header)
		{
			unsigned long long steam = 0;
			if (first != "eval" || !(in >> steam >> plan.character >> plan.holdoutMod >> plan.holdoutRem >> plan.windowFrames))
				break;
			plan.steamId = steam;
			header = true;
			continue;
		}
		if (first == "seatside")
		{
			int s = -1;
			if (in >> s && (s == 0 || s == 1))
				plan.seatSide = s;
			continue;
		}
		if (first == "seat")
		{
			unsigned long long steam = 0;
			if (in >> steam)
				plan.seatSteamId = steam;
			continue;
		}
		if (first == "opp")
		{
			unsigned long long steam = 0;
			if (in >> steam >> plan.oppCharacter)
				plan.oppSteamId = steam;
			continue;
		}
		if (first == "envaxis")
		{
			static const char* const dims[] = { "dx", "wall", "delay", "objx", "objy", "selfy", "oppy" };
			std::string dim;
			Plan::EnvAxis a;
			if (in >> dim >> a.extreme >> a.precision)
				for (int d = 0; d < 7; ++d)
					if (dim == dims[d])
					{
						a.dim = d;
						a.precision = (std::max)(1, a.precision);
						plan.envAxes.push_back(a);
					}
			continue;
		}
		if (first == "envvar")
		{
			Plan::EnvVariant v;
			if (in >> v.dx >> v.wall >> v.delay >> v.objDx)
				plan.envVariants.push_back(v);
			continue;
		}
		if (first == "set")
		{
			std::string name;
			float value = 0;
			if (in >> name >> value)
			{
				if (name == "rewind")
					plan.rewind = value != 0;
				else if (name == "augment")
					plan.augment = value != 0;
				else if (name == "skipintro")
					plan.skipIntros = value != 0;
				else if (name == "comboend")
					plan.comboEnd = (int)value;
				else if (name == "extend")
					plan.extend = value != 0;
				else if (name == "warm")
					plan.warm = (int)value;
				else if (name == "realbot")
					plan.realBot = value != 0;
				else if (name == "seed")
					plan.seed = (uint32_t)value;
				else if (name == "record")
					plan.record = value != 0;
				else if (name == "repeat")
					plan.repeat = (std::max)(1, (int)value);
				else if (name == "sameseed")
					plan.sameSeed = value != 0;
				else if (name == "envelope")
					plan.envelope = value != 0;
				else if (name == "botlate")
					plan.botLate = (std::max)(0, (std::min)(8, (int)value));
				else if (name == "envmix")
					plan.envMix = (std::max)(0, (int)value);
				else if (name == "branch")
					plan.branch = (std::max)(0, (std::min)(300, (int)value));
				else if (name == "tryall")
					plan.tryAll = (int)value;
				else if (name == "truelock")
					plan.trueLock = (int)value;
				else if (name == "trylead")
					plan.tryLead = (std::max)(0, (std::min)(120, (int)value));
				else if (name == "trycopies")
					plan.tryCopies = (std::max)(1, (int)value);
				else if (name == "tryslice")
					plan.trySlice = (std::max)(0, (int)value);
				else
					plan.tunables.emplace_back(name, value);
			}
			continue;
		}
		PlanJob job;
		if (first.size() > 1 && first[0] == '@')
		{
			job.index = atoi(first.c_str() + 1);
			if (!(in >> first))
				continue;
		}
		job.filename = first;
		std::string token;
		while (in >> token)
		{
			Window w;
			char kind[32] = {};
			if (sscanf_s(token.c_str(), "%d:%d:%31s", &w.round, &w.start, kind, (unsigned)sizeof(kind)) >= 2)
			{
				w.kind = kind;
				const size_t colon = w.kind.find(':');
				if (colon != std::string::npos)
				{
					w.frames = atoi(w.kind.c_str() + colon + 1);
					w.kind.resize(colon);
				}
				job.windows.push_back(w);
			}
		}
		if (!job.windows.empty())
			plan.jobs.push_back(job);
	}
	fclose(f);
	if (!header || plan.jobs.empty() || plan.holdoutMod <= 0 || plan.windowFrames <= 0)
	{
		error = "plan file has no header or no replays";
		return false;
	}
	return true;
}

bool Open(const std::wstring& planPath, const Plan& plan, std::string& error)
{
	Close();
	if (_wfopen_s(&g_out, (planPath + L".out.csv").c_str(), L"wb") != 0 || !g_out)
	{
		error = "cannot write the evaluation log";
		return false;
	}
	g_plan = plan;
	g_donePath = planPath + L".done";
	g_replaysDone = 0;
	WriteDone();
	g_windowsRun = 0;
	g_rewinds = 0;
	g_saveFailures = 0;
	QueryPerformanceFrequency(&g_qpf);
	g_msAct = g_msWatch = g_msAll = 0;
	g_nAct = g_nWatch = g_nTicks = g_nSkipped = 0;
	g_msNet = g_msSearch = g_msScan = 0;
	g_nSearch = g_nCandidates = 0;
	g_endedEarly = 0;
	g_br = Branch();
	g_branchPoints = g_branchMismatch = 0;
	g_branchRng = plan.seed * 2654435761u + 12345u;
	if (plan.branch > 0 && (_wfopen_s(&g_picks, (planPath + L".picks.bin").c_str(), L"wb") != 0 || !g_picks))
	{
		g_picks = nullptr;
		error = "cannot write the branch log";
		return false;
	}
	g_try = TryAllState();
	if (plan.tryAll > 0 && (_wfopen_s(&g_tryLog, (planPath + L".tryall.tsv").c_str(), L"w") != 0 || !g_tryLog))
	{
		g_tryLog = nullptr;
		error = "cannot write the tryall log";
		return false;
	}
	if (g_tryLog)
		fprintf(g_tryLog, "window\tidx\tcase\tlive_dx\trec_dx\trec_oppstun\tlen\tfirst_hit\tlast_hit\tstrict\tdamage\tkilled\trec_damage\tstarter\trec_startstun\trec_counter\trec_combotime4\trec_oppair\trec_selftime\troute\n");
	if (plan.comboEnd || plan.warm || plan.seed || plan.record)
		LOG(1, "[BotEval] comboend %d, warm %d, seed %u, record %d\n", plan.comboEnd, plan.warm, plan.seed, plan.record ? 1 : 0);
	BotRuntime::ResetTunables();
	g_tickLog = false;
	for (const auto& t : plan.tunables)
		if (t.first == "explain" && t.second > 0)
			g_tickLog = true;
	for (const auto& t : plan.tunables)
	{
		const bool known = BotRuntime::SetTunable(t.first, t.second);   // outside LOG: it skips its arguments with logs off
		LOG(1, "[BotEval] set %s = %g%s\n", t.first.c_str(), t.second, known ? "" : " (no such setting)");
	}
	if (plan.branch > 0)
		BotRuntime::SetTunable("pickLog", 1);   // the options of every combo decision (the branch log)
	fprintf(g_out, "job,file,window,kind,round,frame,bot,self_action,opp_action,self_hp,opp_hp,self_x,opp_x,self_y,opp_y,"
		"self_hitstun,opp_hitstun,self_blockstun,opp_blockstun,used_input,table_prev,bot_input,self_od,opp_od,cost,switched,"
		"self_heat,opp_heat,own_obj,own_obj_flags,plan,pick_next,obj_x,obj_y,obj_count,self_facing_left,src_file,src_frame,src_case,route_left,opp_atime,opp_hitstop,own_obj_dx,own_obj_hp,own_helper_dx,own_helper_dy,gauge0,gauge1,self_atime\n");
	return true;
}

void Close()
{
	if (g_out)
	{
		fclose(g_out);
		g_out = nullptr;
		WriteDone(true);
		LOG(1, "[BotEval] closed: %d windows run, %d rewinds, %d takeovers skipped (no save state)\n", g_windowsRun, g_rewinds, g_saveFailures);
		LOG(1, "[BotEval] timing: %lld ticks in %.0f ms (%.3f ms each); bot playing %lld ticks %.0f ms (%.3f each), watching %lld ticks %.0f ms (%.3f each), %lld not watched; %d windows ended with the combo\n",
			g_nTicks, g_msAll, g_nTicks ? g_msAll / g_nTicks : 0.0, g_nAct, g_msAct, g_nAct ? g_msAct / g_nAct : 0.0,
			g_nWatch, g_msWatch, g_nWatch ? g_msWatch / g_nWatch : 0.0, g_nSkipped, g_endedEarly);
		LOG(1, "[BotEval] timing while playing: network %.0f ms, searches %lld (%.0f ms, of which ranking %.0f ms; %.2f ms and %lld cases each)\n",
			g_msNet, g_nSearch, g_msSearch, g_msScan, g_nSearch ? g_msSearch / g_nSearch : 0.0, g_nSearch ? g_nCandidates / g_nSearch : 0);
		BotRuntime::LogEnvelopeGuard();
		if (g_tryLog)
		{
			fclose(g_tryLog);
			g_tryLog = nullptr;
		}
		if (g_picks)
		{
			fclose(g_picks);
			g_picks = nullptr;
			LOG(1, "[BotEval] branch points: %lld (%lld replayed differently)\n", g_branchPoints, g_branchMismatch);
		}
		delete g_snap;
		g_snap = nullptr;
		BotRuntime::ResetTunables();
	}
	g_active = false;
}

bool RealBot()
{
	return g_out && g_plan.realBot;
}

uint64_t SeatSteam()
{
	return g_out ? g_plan.seatSteamId : 0;
}

int SeatSide()
{
	return g_out ? g_plan.seatSide : -1;
}

bool Testing()
{
	return g_out != nullptr;
}

void BeginReplay(int jobIndex, int side)
{
	g_active = g_out && jobIndex >= 0 && jobIndex < (int)g_plan.jobs.size();
	g_job = jobIndex;
	g_side = side;
	if (g_active && g_plan.jobs[jobIndex].index >= 0)
		jobIndex = g_plan.jobs[jobIndex].index;   // its place in the whole plan (a copy's share)
	g_next = 0;
	g_odRound = 0;
	g_inWindow = false;
	g_saved = false;
	g_overwritten.clear();
	const uint32_t seedMix = g_plan.seed ? g_plan.seed * 0x27D4EB2Du : 0u;
	BotRuntime::EvalReset((0x9E3779B9u ^ (uint32_t)(jobIndex * 2654435761u)) ^ seedMix);
	g_replaySeed = (0x9E3779B9u ^ (uint32_t)(jobIndex * 2654435761u)) ^ seedMix;
	g_reseed = true;
	if (g_plan.oppSteamId)
		BotRuntime::EvalReset((0x85EBCA6Bu ^ (uint32_t)(jobIndex * 2654435761u)) ^ seedMix, 1);
	g_watching = true;
}

void EndReplay()
{
	if (g_active && g_out)
		fflush(g_out);
	if (g_active)
	{
		++g_replaysDone;
		WriteDone();
	}
	g_active = false;
}

bool Rewinds() { return g_plan.rewind; }
bool SkipIntros() { return g_plan.skipIntros; }

bool ReplayDone()
{
	return !g_active || g_next >= g_plan.jobs[g_job].windows.size();
}

namespace
{
	void OnTickBody();
}

void OnTick()
{
	LARGE_INTEGER a, b;
	QueryPerformanceCounter(&a);
	OnTickBody();
	QueryPerformanceCounter(&b);
	if (g_active)
	{
		g_msAll += Ms(a, b);
		++g_nTicks;
	}
}

namespace
{
void OnTickBody()
{
	if (!g_active || !g_gameVals.pMatchState)
		return;
	if (g_interfaces.player1.IsCharDataNullPtr() || g_interfaces.player2.IsCharDataNullPtr())
		return;
	if (g_reseed)
	{
		g_reseed = false;
		BotRuntime::EvalSeed(g_replaySeed);
	}
	if (g_br.active)
	{
		BranchTick();   // nothing else runs until every option of the branch point is played out
		return;
	}
	if (g_try.active)
	{
		TryTick();   // nothing else runs until every combo is played from the saved moment
		return;
	}
	if (*g_gameVals.pMatchState != MatchState_Fight)
	{
		// The bot ended the round inside a window: back to the recording before anything else runs.
		// (2026-12-10: logged - the CSV has no row for the KO, so a kill looked like a combo cut short)
		if (g_inWindow && g_saved)
		{
			CharData* p1 = g_interfaces.player1.GetData();
			CharData* p2 = g_interfaces.player2.GetData();
			if (p1 && p2)
			{
				LOG(1, "[BotEval] window %d ended the round: bot hp %d, opponent hp %d\n", (int)g_next,
					(g_side ? p2 : p1)->currentHP, (g_side ? p1 : p2)->currentHP);
				WriteKoRow((g_side ? p2 : p1)->currentHP, (g_side ? p1 : p2)->currentHP);
			}
		}
		if (g_saved && RepeatWindow())
			return;
		if (g_saved)
		{
			Rewind();
			if (g_inWindow)
				++g_windowsRun;
			g_inWindow = false;
			++g_next;
		}
		return;
	}
	CharData* sides[2] = { g_interfaces.player1.GetData(), g_interfaces.player2.GetData() };
	CharData* self = sides[g_side];
	CharData* opp = sides[1 - g_side];
	char* base = Base();
	char* manager = Manager();
	const int round = *(const int*)(base + ADDR_BattleSceneSingleton + OFFSET_BattleScene_RoundNumber);
	const int frame = *(const int*)(manager + OFFSET_ReplayManager_PlaybackFrame);
	const int roundIndex = *(const int*)(manager + kRoundIndex);

	// The Overdrive meter is the one thing a round inherits from the round before, and a
	// round the bot played in went differently: start every later round from the recorded
	// meters (the round record, as ReplaySim's desync check reads it).
	if (round != g_odRound)
	{
		g_odRound = round;
		if (!g_plan.rewind && round >= 2 && round <= 6)
		{
			const int* rec = (const int*)(manager + 8 + OFFSET_ReplayData_RoundLength - 8 + (round - 1) * REPLAY_ROUND_RECORD_SIZE);
			if (rec[8] >= 0 && rec[8] <= 1000000 && rec[9] >= 0 && rec[9] <= 1000000)
			{
				sides[0]->overdriveMeter = rec[8];
				sides[1]->overdriveMeter = rec[9];
			}
		}
		BotRuntime::EvalReset();
		if (g_plan.oppSteamId)
			BotRuntime::EvalReset(0, 1);
	}

	const PlanJob& job = g_plan.jobs[g_job];
	// Windows the replay has gone past (the match went another way after an earlier window).
	// (extend: not while the bot's combo runs on past the window's length)
	auto extending = [&](const BotEval::Window& wn) {
		return g_plan.extend && g_inWindow && g_defending && g_extendGap <= 12 && round == wn.round &&
			frame < wn.start + FramesOf(wn) + 360;
	};
	while (g_next < job.windows.size() &&
		(round > job.windows[g_next].round ||
			(round == job.windows[g_next].round && frame > job.windows[g_next].start + FramesOf(job.windows[g_next]) &&
				!extending(job.windows[g_next]))))
	{
		if (g_saved && RepeatWindow())
			return;
		if (g_inWindow)
			++g_windowsRun;
		g_inWindow = false;
		++g_next;
		if (g_saved)
		{
			Rewind();
			return;   // the state is the takeover frame again; the next tick plays the recording on
		}
		if (g_selfRecording)
		{
			BotRecorder::Abort();   // a lead-in whose window never started
			g_selfRecording = false;
		}
	}
	const Window* w = g_next < job.windows.size() ? &job.windows[g_next] : nullptr;
	const bool sameRound = w && round == w->round && roundIndex >= 0 && roundIndex < 6;
	// record: his own frames just before the takeover first (a trained sequence's first frames
	// only feed the network's memory), then the bot's play, as one segment of variant 58
	if (g_plan.record && g_plan.rewind && !g_selfRecording && !g_inWindow && sameRound && frame >= w->start - kRecordLead && frame <= w->start)
	{
		BotRecorder::Target t;
		t.steamId = BotData::BotKey(BotData::RealSteam(g_plan.steamId), BotData::kSelfVariant);
		t.character = g_plan.character;
		t.playerName = "selfplay";
		t.selfSide = g_side;
		t.oppChar = opp->charIndex;
		t.selfChar = g_plan.character;
		char name[40];
		sprintf_s(name, "%.12s@%d.%d_s%u", job.filename.c_str(), round, w->start, g_plan.seed);
		t.filename = name;
		BotRecorder::Begin(t);
		g_selfRecording = true;
	}
	// extend (2026-11-25): a defend window runs on while the bot's combo does (the opponent in hitstun, or
	// out of it for 12 frames at most), up to 360 frames past its length - 62% of first combos were still
	// going when their 240 frames ran out, and 39% of the measured "drops" were combos cut off there.
	int windowEnd = sameRound && w ? w->start + FramesOf(*w) : 0;
	if (sameRound && w && g_plan.extend && g_inWindow && g_defending && g_extendGap <= 12 && frame >= windowEnd && frame < windowEnd + 360)
		windowEnd = frame + 1;
	bool act = sameRound && frame >= w->start && frame < windowEnd && frame < kFramesPerRound;
	if (act && !g_inWindow)
	{
		// Each window's random draws from its own place in the plan (2026-11-20): the per-replay seed
		// alone was not enough, because the runtime mixes the clock into its random state when it takes
		// a side (live fights should differ), so two runs of one test never played alike (94 of 109
		// windows differed, from the first decision).
		{
			const uint32_t place = (uint32_t)(job.index >= 0 ? job.index : g_job);
			const uint32_t seed = (place * 2654435761u) ^ ((uint32_t)g_next * 0x85EBCA6Bu) ^ (g_plan.seed * 0x27D4EB2Du) ^ 0x9E3779B9u;
			g_windowSeed = seed ? seed : 1u;
			BotRuntime::EvalSeed(g_windowSeed);   // one random state for both bots (BotRuntime g_rng)
			BotRuntime::EvalTeacher(0);   // `set teacher 1`: the first run takes the closest of his combos
		}
		if (g_plan.rewind)
		{
			if (!g_snap || !g_snap->check_if_valid(sides[0], sides[1]))
			{
				delete g_snap;
				g_snap = new SnapshotApparatus();
			}
			g_saved = frame == w->start && g_snap->save_snapshot_index(0);
			if (!g_saved)
			{
				// No way back: leave this one to the recording.
				if (g_selfRecording)
				{
					BotRecorder::Abort();
					g_selfRecording = false;
				}
				++g_saveFailures;
				++g_next;
				act = false;
			}
			else
			{
				g_repeatLeft = g_plan.repeat - 1;
				g_repeatIndex = 0;
				g_branchesThisRun = 0;
				g_markPending = g_selfRecording && g_plan.repeat > 1;
				BotRuntime::EvalSaveMemory();
				if (g_plan.oppSteamId)
					BotRuntime::EvalSaveMemory(1);
				if (g_plan.augment)
				{
					// "aug<px>_<delay>": shift him, keep his own inputs, record what happens.
					int px = 0, delay = 0;
					sscanf_s(w->kind.c_str(), "aug%d_%d", &px, &delay);
					const uint16_t* table0 = (const uint16_t*)(Manager() + kInputTable) + (g_side + *(const int*)(Manager() + kRoundIndex) * 2) * kFramesPerRound;
					const int len = (std::min)(FramesOf(*w) + 1, kFramesPerRound - frame);
					g_augInputs.assign(table0 + frame, table0 + frame + (std::max)(len, 0));
					g_augDelay = (std::max)(0, (std::min)(delay, 8));
					g_augStart = frame;
					self->position_x += (self->facingLeft ? 1 : -1) * px * 1000;   // + = farther from the opponent
					BotRecorder::Target t;
					t.steamId = BotData::BotKey(BotData::RealSteam(g_plan.steamId), BotData::kAugmentVariant);
					t.character = g_plan.character;
					t.playerName = "augment";
					t.selfSide = g_side;
					t.oppChar = opp->charIndex;
					t.selfChar = g_plan.character;
					char name[40];
					sprintf_s(name, "%.12s@%d.%d_%d_%d", job.filename.c_str(), round, frame, px, g_augDelay);
					t.filename = name;
					BotRecorder::Begin(t);
					g_augRecording = true;
				}
				if (g_plan.envelope)
				{
					// his own recorded inputs from here, then run 0's situation
					const uint16_t* table0 = (const uint16_t*)(Manager() + kInputTable) + (g_side + *(const int*)(Manager() + kRoundIndex) * 2) * kFramesPerRound;
					const int len = (std::min)(FramesOf(*w) + 1, kFramesPerRound - frame);
					g_augInputs.assign(table0 + frame, table0 + frame + (std::max)(len, 0));
					g_augStart = frame;
					if (EnvSearching())
					{
						g_env = EnvState();
						EnvApply(self, opp);
						g_env.startFrame = frame;
					}
					else
						ApplyEnvVariant(0, self, opp);
				}
				if (w->kind.compare(0, 5, "shift") == 0)
				{
					// "shift<px>": he is moved as for an augmented window, and the bot plays from
					// there: a combo start that matches no recording exactly, as live ones do.
					int px = 0;
					sscanf_s(w->kind.c_str(), "shift%d", &px);
					self->position_x += (self->facingLeft ? 1 : -1) * px * 1000;
				}
			}
		}
		if (act)
		{
			g_inWindow = true;
			g_lateInputs.clear();
			g_comboGap = 0;
			g_defending = false;
			g_prevOppHitstun = opp->hitstun;
			g_try.pending = g_plan.tryAll > 0 && g_saved && g_repeatIndex == 0;
		}
	}

	uint16_t* table = (uint16_t*)(manager + kInputTable) + (g_side + roundIndex * 2) * kFramesPerRound;
	const uint16_t tablePrev = sameRound && frame > 0 && frame <= kFramesPerRound ? table[frame - 1] : 0;
	// warm: away from the windows the bot does not watch; it starts fresh N frames before one
	const bool watch = !g_plan.envelope && (act || g_plan.warm <= 0 || (w && sameRound && frame >= w->start - g_plan.warm));
	if (watch && !g_watching)
	{
		BotRuntime::EvalReset();
		if (g_plan.oppSteamId)
			BotRuntime::EvalReset(0, 1);
	}
	g_watching = watch;
	int input = -1;
	if (watch)
	{
		LARGE_INTEGER a, b;
		QueryPerformanceCounter(&a);
		if (g_try.pending && act && g_snap && !g_br.active)
		{
			g_try.pending = false;
			if (g_snap->save_snapshot_index(1))
			{
				BotRuntime::EvalSaveMemory(0, 1);
				BotRuntime::EvalTryCombos(g_plan.tryLead, 360, self->facingLeft != 0, g_try.list, 0, g_plan.tryAll, (int)opp->hitstun);
				g_try.k = 0;
				while (g_try.k < g_try.list.size() && (int)(g_try.k % g_plan.tryCopies) != g_plan.trySlice)
					++g_try.k;
				if (g_try.k < g_try.list.size())
				{
					g_try.active = true;
					g_try.round = round;
					g_try.startHp = opp->currentHP;
					g_try.liveDx = abs(opp->position_x - self->position_x) / 1000;
					g_try.lateSaved = g_lateInputs;
					TryRestart();
					LOG(1, "[BotEval] tryall: window %d, %zu combos from here (copy %d of %d), live dx %d\n", (int)g_next,
						g_try.list.size(), g_plan.trySlice, g_plan.tryCopies, g_try.liveDx);
					TryInto();
					QueryPerformanceCounter(&b);
					return;
				}
			}
			else
				LOG(1, "[BotEval] tryall: save state 1 failed\n");
		}
		// branch: save state 1 first, then the decision; when it is a combo decision with options,
		// option 0 is played out from here (the others follow, BranchNext)
		const bool tryBranch = act && g_plan.branch > 0 && g_saved && g_snap && !g_plan.augment && !g_plan.record &&
			g_branchesThisRun < kBranchMax && opp->hitstun > 0 && (g_plan.branch < 200 || BotRuntime::EvalCommitPending()) &&
			(int)(BranchRand() % 100) < g_plan.branch && g_snap->save_snapshot_index(1);
		const std::vector<uint16_t> lateBefore = tryBranch ? g_lateInputs : std::vector<uint16_t>();
		if (tryBranch)
		{
			BotRuntime::EvalSaveMemory(0, 1);
			if (g_plan.oppSteamId)
				BotRuntime::EvalSaveMemory(1, 1);   // the opponent bot plays every rollout from the same memory
		}
		if (g_tickLog && act)
			LOG(1, "[BotTick] r%d f%d\n", round, frame);
		input = BotRuntime::EvalStep(self, opp, act);
		if (tryBranch)
		{
			BotRuntime::PickRecord r;
			BotRuntime::EvalLastPick(r);
			// branch 200+: only the combo's commit point (routeCommit 2), every option played as a committed route
			if (r.valid && r.n >= 2 && (g_plan.branch < 200 || BotRuntime::EvalLastWasCommitPoint()))
			{
				g_br = Branch();
				g_br.lateSaved = lateBefore;
				g_br.active = true;
				g_br.round = round;
				g_br.startHp = g_br.minHp = g_br.strictMin = opp->currentHP;
				BranchLog& l = g_br.log;
				l.job = job.index >= 0 ? job.index : g_job;
				l.window = (int)g_next;
				l.run = g_repeatIndex;
				l.round = round;
				l.frame = frame;
				l.chosen = r.chosen;
				l.n = r.n;
				l.rec = r;
				++g_branchesThisRun;
				BotRuntime::EvalRestoreMemory(0, 1);
				if (g_plan.oppSteamId)
					BotRuntime::EvalRestoreMemory(1, 1);
				BotRuntime::EvalForcePick(0);
				input = BotRuntime::EvalStep(self, opp, act);
				CheckBranchDecision();
			}
		}
		QueryPerformanceCounter(&b);
		(act ? g_msAct : g_msWatch) += Ms(a, b);
		++(act ? g_nAct : g_nWatch);
		if (act)
		{
			double netMs = 0, searchMs = 0, scanMs = 0;
			int candidates = 0;
			BotRuntime::EvalLastPerf(netMs, searchMs, scanMs, candidates);
			g_msScan += scanMs;
			g_msNet += netMs;
			g_msSearch += searchMs;
			if (searchMs > 0)
			{
				++g_nSearch;
				g_nCandidates += candidates;
			}
		}
	}
	else
		++g_nSkipped;
	float cost = 0;
	bool switched = false;
	BotRuntime::EvalLast(cost, switched);
	if (act && EnvSearching())
		EnvTick(self, opp);
	if (act && (g_plan.augment || g_plan.envelope))
	{
		// his own input of `delay` frames ago (the takeover frame's for the first ones)
		const int k = frame - g_augStart - g_augDelay;
		if (!g_augInputs.empty())
		{
			g_overwritten.emplace_back(&table[frame], table[frame]);
			table[frame] = g_augInputs[(size_t)(std::max)(0, (std::min)(k, (int)g_augInputs.size() - 1))];
		}
		if (g_augRecording)
			BotRecorder::OnTick();
	}
	else if (act)
	{
		if (g_plan.rewind)
			g_overwritten.emplace_back(&table[frame], table[frame]);
		uint16_t played = (uint16_t)(input >= 0 ? input : 5);
		if (g_plan.botLate > 0)
		{
			// late: what it decided botLate ticks ago (the recording's own input before the window)
			g_lateInputs.push_back(played);
			played = g_lateInputs.size() > (size_t)g_plan.botLate ? g_lateInputs[g_lateInputs.size() - 1 - g_plan.botLate] : tablePrev;
		}
		table[frame] = played;   // the next tick reads this frame
	}
	else if (!act)
		g_lateInputs.clear();
	if (g_selfRecording)
		BotRecorder::OnTick();
	if (g_markPending)
	{
		BotRecorder::Mark();   // through the takeover frame: what every run of this window starts with
		g_markPending = false;
	}
	if (act)
		g_extendGap = opp->hitstun > 0 ? 0 : g_extendGap + 1;
	if (act && g_plan.oppSteamId)
	{
		// against an opponent bot there is no defender; the bot's first hit still starts the combo the window
		// may run on for (extend)
		if (!g_defending && opp->hitstun > 0 && g_prevOppHitstun == 0 && self->hitstun == 0)
			g_defending = true;
		g_prevOppHitstun = opp->hitstun;
	}
	if (act && w && (w->kind == "defend" || g_plan.envelope) && !g_plan.oppSteamId)
	{
		// The bot's first hit: the opponent defends from here to the end of the window.
		if (!g_defending && opp->hitstun > 0 && g_prevOppHitstun == 0 && self->hitstun == 0)
			g_defending = true;
		g_prevOppHitstun = opp->hitstun;
		if (g_defending)
		{
			uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
			if (g_plan.rewind)
				g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
			oppTable[frame] = DefenderInput(opp, self, frame);
		}
	}
	if (g_plan.oppSteamId)
	{
		// The opponent's bot watches every tick (its history) and, in a window, plays the other side.
		const int oppInput = watch ? BotRuntime::EvalStep(opp, self, act, 1) : -1;
		if (act && oppInput >= 0)
		{
			uint16_t* oppTable = (uint16_t*)(manager + kInputTable) + ((1 - g_side) + roundIndex * 2) * kFramesPerRound;
			if (g_plan.rewind)
				g_overwritten.emplace_back(&oppTable[frame], oppTable[frame]);
			oppTable[frame] = (uint16_t)oppInput;
		}
	}

	if (sameRound && frame >= w->start - kLeadIn && g_out && !EnvSearching())
	{
		const uint16_t used = *(const uint16_t*)(base + ADDR_BattleSceneSingleton + OFFSET_BattleScene_InputSides + g_side * BATTLE_INPUT_SIDE_STRIDE);
		uint32_t objAction = 0;
		int objFlags = 0;
		BotRuntime::EvalLastObject(objAction, objFlags);
		uint32_t plan = 0, pickNext = 0;
		BotRuntime::EvalLastPlan(plan, pickNext);
		int objCount = 0;
		const CharData* obj = g_plan.envelope ? OwnObject(self, opp, &objCount) : nullptr;
		std::string srcFile;
		int srcFrame = -1, srcCase = -1, routeLeft = -1;
		BotRuntime::EvalLastSource(srcFile, srcFrame, srcCase, routeLeft);
		int objDx = 0, objHp = 0, helperDx = 0, helperDy = 0;
		BotRuntime::EvalLastObjectPlace(objDx, objHp, helperDx, helperDy);
		int gauge0 = 0, gauge1 = 0;
		BotRuntime::EvalLastGauges(gauge0, gauge1);
		const int rowLen = snprintf(g_lastRow, sizeof(g_lastRow), "%d,%s,%d,%s,%d,%d,%d,%08X,%08X,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,%d,%d,%d,%.1f,%d,%d,%d,%08X,%d,%08X,%08X,%d,%d,%d,%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n",
			job.index >= 0 ? job.index : g_job, job.filename.c_str(), g_plan.repeat > 1 ? (int)g_next * 100 + (act ? g_repeatIndex : 0) : (int)g_next, w->kind.c_str(), round, frame, act ? 1 : 0,
			BotData::HashAction(self->currentAction), BotData::HashAction(opp->currentAction),
			self->currentHP, opp->currentHP, self->position_x, opp->position_x, self->position_y, opp->position_y,
			(int)self->hitstun, (int)opp->hitstun, (int)self->blockstun, (int)opp->blockstun,
			(unsigned)used, (unsigned)tablePrev, input, self->overdriveMeter, opp->overdriveMeter, cost, switched ? 1 : 0,
			self->heatMeter, opp->heatMeter, objAction, objFlags, plan, pickNext,
			obj ? obj->position_x : 0, obj ? obj->position_y : 0, objCount, self->facingLeft ? 1 : 0,
			srcFile.c_str(), srcFrame, srcCase, routeLeft, (int)opp->actionTimeNoHitstop, (int)opp->hitstop, objDx, objHp, helperDx, helperDy, gauge0, gauge1, (int)self->actionTimeNoHitstop);
		if (rowLen > 0 && rowLen < (int)sizeof(g_lastRow))
		{
			fputs(g_lastRow, g_out);
			g_lastRowAct = act;
		}
		else
			g_lastRow[0] = 0;
	}
	// The bot ended the round inside its window: back to the takeover now, before the game
	// leaves the fight (the save state belongs to it).
	// comboend: the combo is over (scored up to here), back to the takeover now
	bool comboOver = false;
	if (act && g_saved && g_plan.comboEnd > 0 && !g_plan.augment &&
		(w->kind.compare(0, 5, "combo") == 0 || w->kind.compare(0, 5, "shift") == 0 || g_plan.envelope))
	{
		g_comboGap = opp->hitstun > 0 ? 0 : g_comboGap + 1;
		// a recorded window keeps at least kRecordMin frames: the trainer's sequences are 128 long
		comboOver = g_comboGap > g_plan.comboEnd && (!g_plan.record || frame >= w->start + kRecordMin);
		if (comboOver)
			++g_endedEarly;
	}
	if (act && g_saved && !comboOver && (self->currentHP <= 0 || opp->currentHP <= 0))
		LOG(1, "[BotEval] window %d ended on a KO at frame %d: bot hp %d, opponent hp %d\n", (int)g_next, frame, self->currentHP, opp->currentHP);
	if (act && g_saved && (comboOver || self->currentHP <= 0 || opp->currentHP <= 0) && RepeatWindow())
		return;
	if (act && g_saved && (comboOver || self->currentHP <= 0 || opp->currentHP <= 0))
	{
		++g_windowsRun;
		g_inWindow = false;
		++g_next;
		Rewind();
	}
}
}
}
