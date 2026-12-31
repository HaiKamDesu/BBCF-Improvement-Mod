#include "BotPipeline.h"

#include "BotBuilder.h"
#include "BotData.h"
#include "BotEval.h"
#include "BotRuntime.h"
#include "BotTiming.h"
#include "BotTrainer.h"

#include "Core/Automation.h"
#include "Core/Localization.h"
#include "Core/logger.h"

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace BotPipeline
{
namespace
{
	std::mutex g_mutex;
	Status g_status;
	Status g_last;   // GetLast
	unsigned g_waitJob = 0;        // BotTrainer finishedCount when the job we wait for started
	bool g_jobStarted = false;
	bool g_testStarted = false;    // the game is playing our test
	// Step_Routes: 0 = writing the route data plans, 1 = the game plays them (g_routePlan: which), 2 = training.
	int g_routePhase = 0;
	size_t g_routePlan = 0;
	std::vector<std::wstring> g_routePlans;
	std::vector<int> g_routePlanPlays;   // the replay plays of each plan (its replay lines)
	int g_routePlanDone = 0;     // of the plan playing: its replays played before the step stopped (BotTrainer::RoutePlanToPlay)
	int g_routePlaysKept = 0;    // every replay play kept from before the step stopped (not timed)

	// A route plan's replay plays: one line per replay (name.dat, then its moments).
	int PlanReplays(const std::wstring& path)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"r") != 0 || !f)
			return 0;
		int n = 0;
		char line[4096];
		while (fgets(line, sizeof(line), f))
			if (strstr(line, ".dat"))
				n++;
		fclose(f);
		return n;
	}

	// Step_Routes' progress from the plans played and the one playing. The plays are nearly all of
	// the step (about 6 s each); choosing the moments and training the models take seconds.
	void UpdateRouteProgress(float playing)
	{
		int done = 0;
		for (size_t i = 0; i < g_routePlan && i < g_routePlanPlays.size(); i++)
			done += g_routePlanPlays[i];
		const int current = g_routePlan < g_routePlanPlays.size() ? g_routePlanPlays[g_routePlan] : 0;
		const int total = g_status.routePlaysTotal;
		g_status.routePlaysDone = (std::min)(total, done + (int)(current * playing));
		g_status.routeFraction = total > 0 ? 0.02f + 0.95f * (std::min)(1.0f, (done + current * playing) / total) : 0.f;
	}
	// Step_Edges: 0 = writing the plan, 1 = the game plays it, 2 = writing stepedges.tsv.
	int g_edgePhase = 0;
	// Combo edges' / the Exam's plan was looked at for a test that was cut short (BotEval::ResumeMatches, once a job)
	bool g_edgeResumeChecked = false, g_examResumeChecked = false;
	bool g_buildWasBusy = false;
	unsigned g_alongsideWaitJob = 0;   // BotTrainer finishedCount when the final training began alongside the test
	bool g_alongsideDone = false;      // ... and it ended well
	// For BotTiming: when the current step began (the test: when it started playing).
	Step g_timedStep = Step_None;
	unsigned long long g_stepStartMs = 0, g_testStartMs = 0;

	int BotReplays(uint64_t steam, int character)
	{
		return (int)GetPrivateProfileIntW(L"Bot", L"Replays", 0, (BotData::BotFolder(steam, character) + L"\\bot.ini").c_str());
	}
	// Route models need enough combo moments: under kMinRouteReplays replays they learn from a handful of combos, and
	// having them scores the bot on half of its held-out replays only (2026-12-07: _25 with 9 replays had none left,
	// _33 with 67 fell 10 points on a card of 108 moments). Those bots play with the plain route search.
	bool LearnsRoutes(int replays) { return replays >= kMinRouteReplays; }
	double StepSeconds() { return (GetTickCount64() - g_stepStartMs) / 1000.0; }
	BotTiming::Phase TrainPhase() { return BotTrainer::GetStatus().gpuBuild ? BotTiming::Phase_TrainGpu : BotTiming::Phase_TrainCpu; }
	// A finished training's time for the estimates; not one that carried on from its save point
	// (replayai_train.py): it trained only the passes left, so its time is not a whole training's.
	void MeasuredTraining(double seconds, int replays)
	{
		const int resumed = BotTrainer::GetStatus().resumedEpochs;
		if (!resumed)
		{
			BotTiming::Measured(TrainPhase(), seconds, replays);
			return;
		}
		LOG(1, "[BotPipeline] training resumed after %d passes: its %.0f s not kept for the estimates\n", resumed, seconds);
	}

	// Last write time of a file in the bot's folder (0 = none).
	unsigned long long Written(uint64_t steam, int character, const wchar_t* file)
	{
		WIN32_FILE_ATTRIBUTE_DATA a = {};
		if (!GetFileAttributesExW((BotData::BotFolder(steam, character) + L"\\" + file).c_str(), GetFileExInfoStandard, &a))
			return 0;
		return ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
	}

	// A plan with at least one replay line (not only its eval / set / envaxis header).
	bool HasWindows(const std::wstring& plan)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, plan.c_str(), L"rb") != 0 || !f)
			return false;
		char line[512];
		bool any = false;
		while (!any && fgets(line, sizeof(line), f))
			any = line[0] > ' ' && strncmp(line, "eval ", 5) != 0 && strncmp(line, "set ", 4) != 0 && strncmp(line, "envaxis ", 8) != 0;
		fclose(f);
		return any;
	}

	// A test the game plays for a step (Combo edges, Exam): it goes on where it stopped when the game crashed or was
	// closed in it, the same plan with the same bot and build (BotEval::PrepareResume); anything else starts it clean.
	bool StartStepTest(const std::wstring& plan, const char* step, std::string& why)
	{
		int played = -1;
		if (!BotBuilder::StartEval(plan, why, true, &played))
			return false;
		if (played >= 0)
		{
			int jobs = 0;
			BotEval::Plan p;
			std::string error;
			if (BotEval::LoadPlan(plan, p, error))
				jobs = (int)p.jobs.size();
			LOG(1, "[BotPipeline] %llu_%d: resuming %s at replay %d of %d (%d played before it stopped)\n",
				(unsigned long long)g_status.steamId, g_status.character, step, (std::min)(played + 1, jobs), jobs, played);
		}
		return true;
	}

	void Fail(const std::string& why)
	{
		LOG(1, "[BotPipeline] %llu_%d stopped: %s\n", (unsigned long long)g_status.steamId, g_status.character, why.c_str());
		if (g_status.alongside != Step_None)
			BotTrainer::Cancel();   // the final training that ran alongside the test
		g_status.alongside = Step_None;
		g_status.error = why;
		g_status.errorSteam = g_status.steamId;
		g_status.errorCharacter = g_status.character;
		g_status.active = false;
		g_last = g_status;
		g_status.step = Step_None;
	}

	// stepedges.tsv measured with the current axes (2026-12-09: the wall edge, column wallFar; an older file is measured again)
	bool EdgesCurrent(uint64_t steam, int character)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, (BotData::BotFolder(steam, character) + L"\\stepedges.tsv").c_str(), L"rb") != 0 || !f)
			return false;
		char line[256] = {};
		const bool ok = fgets(line, sizeof(line), f) && strstr(line, "wallFar");
		fclose(f);
		return ok;
	}

	// The first step this bot is missing.
	Step FirstMissing(uint64_t steam, int character, bool rescore)
	{
		const unsigned long long frames = Written(steam, character, L"frames.bin");
		if (!frames)
			return Step_Record;
		const unsigned long long card0 = Written(steam, character, L"scorecard.txt"), model0 = Written(steam, character, L"model.bin");
		// Finished: its scorecard and its network are newer than its recordings. (Bots scored
		// before the test network was kept have no model_test.bin: still finished.)
		if (!rescore && card0 >= frames && model0 >= frames)
			return Step_Done;
		const unsigned long long test = Written(steam, character, L"model_test.bin");
		if (!test || test < frames)
			return Step_TrainTest;
		// Its route models (2026-12-05: every build makes them; a rescore makes them where they are missing),
		// newer than the test network they were measured with.
		const unsigned long long routes = Written(steam, character, L"routescore_test.bin");
		// halfb.txt (a dev measuring marker, replayai_scorecard.plan): scored on half B without route models
		if ((!routes || routes < test) && !Written(steam, character, L"halfb.txt") && LearnsRoutes(BotReplays(steam, character)))
			return Step_Routes;
		// Its step edges (Kam 12-09: where each step of its combos still works), newer than its recordings.
		const unsigned long long edges = Written(steam, character, L"stepedges.tsv");
		if (!edges || edges < frames || !EdgesCurrent(steam, character))
			return Step_Edges;
		const unsigned long long card = Written(steam, character, L"scorecard.txt");
		if (rescore || !card || card < test)
			return Step_Plan;
		const unsigned long long model = Written(steam, character, L"model.bin");
		if (!model || model < frames)
			return Step_TrainFull;
		return Step_Done;
	}

	bool Begin(uint64_t steam, int character, Step from, bool rescoreOnly, std::string& whyNot)
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_status.active && !(g_status.steamId == steam && g_status.character == character))
		{
			whyNot = L("another bot is being finished: wait for it first");
			return false;
		}
		g_status = Status();
		g_status.active = from != Step_Done;
		g_status.steamId = steam;
		g_status.character = character;
		g_status.step = from;
		g_status.rescoreOnly = rescoreOnly;
		g_status.firstStep = from;
		g_status.startedMs = g_status.stepStartedMs = GetTickCount64();
		g_timedStep = from;
		g_stepStartMs = g_status.startedMs;
		g_jobStarted = g_testStarted = false;
		g_alongsideDone = false;
		g_routePhase = 0;
		g_routePlan = 0;
		g_routePlans.clear();
		g_routePlanPlays.clear();
		g_routePlanDone = g_routePlaysKept = 0;
		g_edgePhase = 0;
		g_edgeResumeChecked = g_examResumeChecked = false;
		LOG(1, "[BotPipeline] %llu_%d from step %d%s\n", (unsigned long long)steam, character, (int)from, rescoreOnly ? " (rescore)" : "");
		return true;
	}

	// Starts (or waits on) a BotTrainer job. Returns true when it ended well.
	bool TrainerStep(BotTrainer::Job job, bool& failed)
	{
		failed = false;
		const BotTrainer::Status t = BotTrainer::GetStatus();
		if (!g_jobStarted)
		{
			if (!t.installed)
			{
				g_status.needsTools = true;
				g_status.message = L("Needs the training tools (a one-time download).");
				return false;
			}
			g_status.needsTools = false;
			if (BotTrainer::Busy())
			{
				g_status.message = L("Waiting for the training tools to be free...");
				return false;
			}
			g_waitJob = t.finishedCount;
			switch (job)
			{
			case BotTrainer::Job_TrainTest: BotTrainer::Train(g_status.steamId, g_status.character, true); break;
			case BotTrainer::Job_TrainFull: BotTrainer::Train(g_status.steamId, g_status.character, false); break;
			case BotTrainer::Job_ScorePlan: BotTrainer::ScorePlan(g_status.steamId, g_status.character); break;
			case BotTrainer::Job_RoutePlan: BotTrainer::RoutePlan(g_status.steamId, g_status.character); break;
			case BotTrainer::Job_RouteTrain: BotTrainer::RouteTrain(g_status.steamId, g_status.character); break;
			case BotTrainer::Job_EdgePlan: BotTrainer::EdgePlan(g_status.steamId, g_status.character); break;
			case BotTrainer::Job_EdgeExport: BotTrainer::EdgeExport(g_status.steamId, g_status.character); break;
			default: BotTrainer::ScoreWrite(g_status.steamId, g_status.character); break;
			}
			g_jobStarted = true;
			return false;
		}
		if (t.finishedCount == g_waitJob)
		{
			g_status.message = t.message;
			return false;
		}
		g_jobStarted = false;
		if (t.lastJob != job || !t.lastOk)
		{
			failed = true;
			Fail(t.error.empty() ? L("a step did not finish") : t.error);
		}
		return !failed;
	}
}

Status GetStatus()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status;
}

Status GetLast()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_last;
}

bool IsFinished(uint64_t steamId, int character)
{
	return FirstMissing(steamId, character, false) == Step_Done;
}

std::string Missing(uint64_t steamId, int character)
{
	switch (FirstMissing(steamId, character, false))
	{
	case Step_Record: return L("its replays are not recorded yet");
	case Step_TrainTest: return L("it is not trained and tested yet");
	case Step_Routes: return L("its combo routes are not learned yet");
	case Step_Edges: return L("where its combos work is not measured yet");
	case Step_Plan: return L("it has no scorecard yet");
	case Step_TrainFull: return L("its final training is missing");
	default: return std::string();
	}
}

bool Finish(uint64_t steamId, int character, std::string& whyNot)
{
	const Step from = FirstMissing(steamId, character, false);
	if (from == Step_Record)
	{
		whyNot = L("it has no recordings: make it again");
		return false;
	}
	if (from == Step_Done)
		return true;
	return Begin(steamId, character, from, false, whyNot);
}

bool Retry(uint64_t steamId, int character, std::string& whyNot)
{
	Status last;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		last = g_last;
	}
	const BotBuilder::Status b = BotBuilder::GetStatus();
	// The recording stopped short. Finish alone carried on with what it had recorded, and with
	// nothing recorded refused ("it has no recordings: make it again") in a notice the build
	// window does not show: "Try again" did nothing (Vega, 2026-12-24). The same request
	// again records what is missing: replays already recorded or rejected are skipped
	// (BotRecorder::AlreadyTried).
	if (!last.finished && last.step == Step_Record && (last.errorSteam ? last.errorSteam : last.steamId) == steamId &&
		(last.errorSteam ? last.errorCharacter : last.character) == character &&
		b.request.steamId == steamId && b.request.character == character && b.request.replayCount > 0)
	{
		const bool nothing = FirstMissing(steamId, character, false) == Step_Record;
		const int asked = last.newReplays > 0 ? last.newReplays : b.request.replayCount;
		const int left = asked - (std::max)(0, b.recorded);
		// Every matchup at once counts per opponent, not in all: only from scratch.
		if (left > 0 && (nothing || b.request.perOpponent.empty()))
		{
			BotBuilder::Request request = b.request;
			if (request.perOpponent.empty())
				request.replayCount = nothing ? asked : left;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				if (g_status.active)
				{
					whyNot = L("a bot is being made right now");
					return false;
				}
			}
			if (!BotBuilder::Start(request, whyNot))
				return false;
			FollowBuild(steamId, character);
			LOG(1, "[BotPipeline] %llu_%d: try again records %d replays (%d of %d recorded before it stopped)\n",
				(unsigned long long)steamId, character, request.replayCount, (std::max)(0, b.recorded), asked);
			return true;
		}
	}
	return Finish(steamId, character, whyNot);
}

bool Rescore(uint64_t steamId, int character, std::string& whyNot)
{
	const Step from = FirstMissing(steamId, character, true);
	if (from == Step_Record)
	{
		whyNot = L("it has no recordings");
		return false;
	}
	return Begin(steamId, character, from == Step_TrainTest || from == Step_Routes || from == Step_Edges ? from : Step_Plan, true, whyNot);
}

bool Retrain(uint64_t steamId, int character, std::string& whyNot)
{
	if (FirstMissing(steamId, character, false) == Step_Record)
	{
		whyNot = L("it has no recordings");
		return false;
	}
	// Recordings from before the current version lack what the network now reads (objects,
	// combo state, what other characters' moves left): trained as they are, those inputs are
	// zeros. The bot is made again from its own replays first ("Record again"), then trained,
	// tested and scored as always (2026-11-21: Kakuy's, LordMacoT's, Guu's bots were version 4-5).
	// bot.ini's (written with the recordings): reading frames.bin here froze the game.
	const int oldest = BotData::RecordingVersion(BotData::BotFolder(steamId, character));
	if (oldest > 0 && oldest < BotData::kSegmentVersion)
	{
		// One job at a time (Begin refuses too, but this path starts a recording before it):
		// started while another bot was training, it took the job over (2026-11-21).
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_status.active)
			{
				whyNot = L("a bot is being made right now");
				return false;
			}
		}
		if (!BotBuilder::StartRerecord(steamId, character, whyNot))
			return false;
		FollowBuild(steamId, character);
		LOG(1, "[BotPipeline] %llu_%d: recordings are version %d (now %d): recording them again before training\n",
			(unsigned long long)steamId, character, oldest, (int)BotData::kSegmentVersion);
		return true;
	}
	return Begin(steamId, character, Step_TrainTest, false, whyNot);
}

void FollowBuild(uint64_t steamId, int character)
{
	std::string ignored;
	Begin(steamId, character, Step_Record, false, ignored);
	g_status.newReplays = BotBuilder::GetStatus().request.replayCount;
	g_status.playerName = BotBuilder::GetStatus().request.playerName;
	g_buildWasBusy = BotBuilder::Busy();
}

void Cancel()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_status.active)
		return;
	if (g_jobStarted || g_status.alongside != Step_None)
		BotTrainer::Cancel();
	g_alongsideDone = false;
	// The recording (the build this job follows) and the exam both run in BotBuilder: Stop ends
	// whichever is up. Missing the recording left it playing on, under the card for a test
	// started by hand ("Recording replays", 2026-11-21).
	if (g_testStarted || g_status.step == Step_Record)
		BotBuilder::Cancel();
	g_status.active = false;
	g_status.error = L("stopped");
	g_status.errorSteam = g_status.steamId;
	g_status.errorCharacter = g_status.character;
	g_last = g_status;
	g_status = Status();
	g_jobStarted = g_testStarted = false;
}

namespace
{
	// The final training started alongside the exam ends on its own, whatever step the job is
	// at: it was only looked at once the exam was over (the scorecard step), so a training that
	// ended mid-exam still showed as running, its time included the wait, and a failure there
	// stopped the whole job. A failed one runs again by itself after the scorecard instead.
	void PollAlongside()
	{
		if (g_status.alongside != Step_TrainFull)
			return;
		const BotTrainer::Status t = BotTrainer::GetStatus();
		if (t.finishedCount == g_alongsideWaitJob)
			return;
		g_status.alongside = Step_None;
		const double seconds = (GetTickCount64() - g_status.alongsideStartedMs) / 1000.0;
		if (t.lastJob != BotTrainer::Job_TrainFull || !t.lastOk)
		{
			g_alongsideDone = false;
			LOG(1, "[BotPipeline] final training alongside the test did not finish (%s): it runs again on its own after the scorecard\n",
				t.error.c_str());
			return;
		}
		MeasuredTraining(seconds, BotReplays(g_status.steamId, g_status.character));
		g_status.stepSeconds[Step_TrainFull] = seconds;
		g_alongsideDone = true;
		LOG(1, "[BotPipeline] final training done alongside the test (%.0f s)\n", seconds);
	}

	// Every step done: the bot is ready.
	void Done(const char* how)
	{
		LOG(1, "[BotPipeline] %llu_%d %s\n", (unsigned long long)g_status.steamId, g_status.character, how);
		// "Record again" (BotBuilder::StartRerecord) moved the old recordings aside as
		// *.before_rerecord; they were only ever put back when the recording could not start, and
		// otherwise stayed for good (Kam's install, 2026-12-28: 74 files, 815 MB). Kept through a
		// recording that failed or was stopped (this job then ends in Fail, never here) and while the
		// new ones are trained, tested and scored; gone once a job that recorded its replays made
		// the bot from them. A job that only rescored or retrained leaves them alone: the recording
		// it follows may be one that was stopped half way.
		if (g_status.firstStep == Step_Record)
		{
			const std::wstring folder = BotData::BotFolder(g_status.steamId, g_status.character);
			int deleted = 0;
			for (const wchar_t* name : { L"frames.bin", L"replays.txt", L"mech.bin", L"list.txt" })
				deleted += DeleteFileW((folder + L"\\" + name + L".before_rerecord").c_str()) ? 1 : 0;
			if (deleted)
				LOG(1, "[BotPipeline] %llu_%d: %d recordings from before \"Record again\" deleted\n",
					(unsigned long long)g_status.steamId, g_status.character, deleted);
		}
		g_alongsideDone = false;
		g_status.finished = true;
		g_status.active = false;
		g_status.step = Step_Done;
		g_last = g_status;
		g_status = Status();
	}
}

void Tick()
{
	const bool buildBusy = BotBuilder::Busy();
	const bool buildEnded = g_buildWasBusy && !buildBusy;
	g_buildWasBusy = buildBusy;

	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_status.active)
		return;
	if (g_status.step != g_timedStep)
	{
		if (g_timedStep > Step_None && g_timedStep < Step_Done)
			g_status.stepSeconds[g_timedStep] = (GetTickCount64() - g_status.stepStartedMs) / 1000.0;
		g_timedStep = g_status.step;
		g_stepStartMs = g_status.stepStartedMs = GetTickCount64();
	}
	if (g_status.needsTools)
		g_stepStartMs = GetTickCount64();   // the tools being installed is not training time
	PollAlongside();
	bool failed = false;
	switch (g_status.step)
	{
	case Step_Record:
		// The build this follows: when it ends, the rest begins.
		if (buildBusy)
		{
			g_status.message = L("Recording its replays...");
			return;
		}
		if (buildEnded)
		{
			const BotBuilder::Status b = BotBuilder::GetStatus();
			if (b.stage != BotBuilder::Stage_Done || b.recorded <= 0)
			{
				if (b.stage == BotBuilder::Stage_Done && FirstMissing(g_status.steamId, g_status.character, false) != Step_Record)
					g_status.step = Step_TrainTest;   // nothing new, but it has recordings: carry on
				else
					Fail(b.stage == BotBuilder::Stage_Cancelled ? L("the recording was stopped") : b.message.empty() ? L("the recording failed") : b.message);
				return;
			}
			BotTiming::Measured(BotTiming::Phase_Record, StepSeconds(), b.recorded);
			g_status.step = Step_TrainTest;
		}
		return;
	case Step_TrainTest:
		if (TrainerStep(BotTrainer::Job_TrainTest, failed))
		{
			MeasuredTraining(StepSeconds(), (int)(BotReplays(g_status.steamId, g_status.character) * 0.8));
			g_status.step = LearnsRoutes(BotReplays(g_status.steamId, g_status.character)) ? Step_Routes : Step_Edges;
		}
		return;
	case Step_Routes:
		// The route models (replayai_routes.py): its held-out combo moments played again with every route
		// option tried from one save state, then a model of which routes work from where.
		if (g_routePhase == 0)
		{
			if (TrainerStep(BotTrainer::Job_RoutePlan, failed))
			{
				g_routePlans = BotTrainer::RoutePlans(g_status.steamId, g_status.character);
				g_routePlan = 0;
				if (g_routePlans.empty())
				{
					Fail(L("its combo moments could not be chosen"));
					return;
				}
				g_routePlanPlays.clear();
				g_routePlanDone = g_routePlaysKept = 0;
				g_status.routePlaysTotal = 0;
				for (const std::wstring& p : g_routePlans)
				{
					g_routePlanPlays.push_back(PlanReplays(p));
					g_status.routePlaysTotal += g_routePlanPlays.back();
				}
				UpdateRouteProgress(0.f);
				g_routePhase = 1;
			}
			return;
		}
		if (g_routePhase == 1)
		{
			if (!g_testStarted)
			{
				// Plans played to their end before the step stopped (a crash, the game closed) keep
				// their route data (BotTrainer::RoutePlan kept it: same plans, same inputs).
				while (g_routePlan < g_routePlans.size() && BotTrainer::RoutePlanFinished(g_routePlans[g_routePlan]))
				{
					LOG(1, "[BotPipeline] %llu_%d combo routes: %ls was played to its end before the step stopped: kept\n",
						(unsigned long long)g_status.steamId, g_status.character, g_routePlans[g_routePlan].c_str());
					g_routePlaysKept += g_routePlan < g_routePlanPlays.size() ? g_routePlanPlays[g_routePlan] : 0;
					++g_routePlan;
					UpdateRouteProgress(0.f);
				}
				if (g_routePlan >= g_routePlans.size())
				{
					g_routePhase = 2;
					return;
				}
				std::string why;
				if (buildBusy || !BotBuilder::CanStartHere(why))
				{
					g_status.waitingForMenu = true;
					g_status.message = L("Its test plays in the replay theater: go to the main menu to start it.");
					return;
				}
				g_status.waitingForMenu = false;
				if (BotRuntime::Active())
					BotRuntime::Stop();
				int done = 0, total = 0;
				const std::wstring play = BotTrainer::RoutePlanToPlay(g_routePlans[g_routePlan], done, total);
				g_routePlanDone = done;
				g_routePlaysKept += done;
				if (play.empty())
				{
					LOG(1, "[BotPipeline] %llu_%d combo routes: every replay of %ls was played before the step stopped: kept\n",
						(unsigned long long)g_status.steamId, g_status.character, g_routePlans[g_routePlan].c_str());
					BotTrainer::MarkRoutePlanFinished(g_routePlans[g_routePlan]);
					g_routePlanDone = 0;
					++g_routePlan;
					UpdateRouteProgress(0.f);
					return;
				}
				if (done > 0)
					LOG(1, "[BotPipeline] %llu_%d combo routes resume: plan %d of %d (%ls), %d of its %d replays already played, the rest from %ls\n",
						(unsigned long long)g_status.steamId, g_status.character, (int)g_routePlan + 1, (int)g_routePlans.size(),
						g_routePlans[g_routePlan].c_str(), done, total, play.c_str());
				if (!BotBuilder::StartEval(play, why))
				{
					Fail(L("its test could not start:") + " " + why);
					return;
				}
				g_testStarted = true;
				g_status.message = L("Trying the combo routes it had...");
				return;
			}
			if (buildBusy)
			{
				// what was left of the plan after a stop: its replays played before count as played
				const int plays = g_routePlan < g_routePlanPlays.size() ? g_routePlanPlays[g_routePlan] : 0;
				const float rest = (std::min)(1.0f, (std::max)(0.0f, BotBuilder::GetStatus().progress));
				UpdateRouteProgress(plays > 0 ? (g_routePlanDone + rest * (plays - g_routePlanDone)) / plays : rest);
				return;
			}
			g_testStarted = false;
			g_routePlanDone = 0;
			const bool wrote = BotTrainer::RouteDataWritten(g_routePlans[g_routePlan]);
			// The first plan (a scripted defender) must give data; the one against another bot may not.
			if (!wrote && g_routePlan == 0)
			{
				const BotBuilder::Status b = BotBuilder::GetStatus();
				Fail(b.stage == BotBuilder::Stage_Cancelled ? L("the exam was stopped")
					: b.stage == BotBuilder::Stage_Failed && !b.message.empty() ? b.message : L("the exam did not play to its end"));
				return;
			}
			BotTrainer::MarkRoutePlanFinished(g_routePlans[g_routePlan]);
			if (++g_routePlan >= g_routePlans.size())
				g_routePhase = 2;
			UpdateRouteProgress(0.f);
			return;
		}
		if (TrainerStep(BotTrainer::Job_RouteTrain, failed))
		{
			BotTiming::Measured(BotTiming::Phase_Routes, StepSeconds(), g_status.routePlaysTotal - g_routePlaysKept);
			BotTrainer::FinishRouteData(g_status.steamId, g_status.character);   // the data: large, and only for this training
			g_status.step = Step_Edges;
		}
		return;
	case Step_Edges:
		// The step edges (replayai_stepedges.py): hits of its combos replayed from a save state with the spacing,
		// its lateness and the opponent's height pushed until the rest of the combo stops working; BotRuntime keeps
		// a route while the live spacing is inside them (stepEdges).
		if (g_edgePhase == 0)
		{
			// Its test was cut short (the game crashed or was closed): the plan it played, not a new one (writing it
			// again deletes the test's results), when it and the bot are still what the test played.
			if (!g_edgeResumeChecked)
			{
				g_edgeResumeChecked = true;
				if (BotEval::ResumeMatches(BotTrainer::EdgePlanPath(g_status.steamId, g_status.character)))
				{
					LOG(1, "[BotPipeline] %llu_%d: Combo edges' test was cut short: its plan is kept\n",
						(unsigned long long)g_status.steamId, g_status.character);
					g_edgePhase = 1;
					return;
				}
			}
			if (TrainerStep(BotTrainer::Job_EdgePlan, failed))
				g_edgePhase = HasWindows(BotTrainer::EdgePlanPath(g_status.steamId, g_status.character)) ? 1 : 2;
			return;
		}
		if (g_edgePhase == 1)
		{
			const std::wstring plan = BotTrainer::EdgePlanPath(g_status.steamId, g_status.character);
			if (!g_testStarted)
			{
				std::string why;
				if (buildBusy || !BotBuilder::CanStartHere(why))
				{
					g_status.waitingForMenu = true;
					g_status.message = L("Its test plays in the replay theater: go to the main menu to start it.");
					return;
				}
				g_status.waitingForMenu = false;
				if (BotRuntime::Active())
					BotRuntime::Stop();
				DeleteFileW((plan + L".out.csv").c_str());
				if (!StartStepTest(plan, "Combo edges", why))
				{
					Fail(L("its test could not start:") + " " + why);
					return;
				}
				g_testStarted = true;
				g_status.message = L("Measuring where its combos still work...");
				return;
			}
			if (buildBusy)
				return;
			g_testStarted = false;
			if (GetFileAttributesW((plan + L".out.csv").c_str()) == INVALID_FILE_ATTRIBUTES)
			{
				const BotBuilder::Status b = BotBuilder::GetStatus();
				Fail(b.stage == BotBuilder::Stage_Cancelled ? L("the exam was stopped")
					: b.stage == BotBuilder::Stage_Failed && !b.message.empty() ? b.message : L("the exam did not play to its end"));
				return;
			}
			g_edgePhase = 2;
			return;
		}
		if (TrainerStep(BotTrainer::Job_EdgeExport, failed))
		{
			const std::wstring plan = BotTrainer::EdgePlanPath(g_status.steamId, g_status.character);
			DeleteFileW((plan + L".out.csv").c_str());   // large, and only for this
			BotEval::ForgetResume(plan);   // used: a test of this plan from now on starts clean
			g_status.step = Step_Plan;
		}
		return;
	case Step_Plan:
		// The exam was cut short: the moments it was playing, as for Combo edges.
		if (!g_examResumeChecked)
		{
			g_examResumeChecked = true;
			if (BotEval::ResumeMatches(BotTrainer::PlanPath(g_status.steamId, g_status.character)))
			{
				LOG(1, "[BotPipeline] %llu_%d: the Exam was cut short: its moments are kept\n",
					(unsigned long long)g_status.steamId, g_status.character);
				g_status.step = Step_Test;
				return;
			}
		}
		if (TrainerStep(BotTrainer::Job_ScorePlan, failed))
			g_status.step = Step_Test;
		return;
	case Step_Test:
		if (!g_testStarted)
		{
			std::string why;
			if (buildBusy || !BotBuilder::CanStartHere(why))
			{
				g_status.waitingForMenu = true;
				g_status.message = L("Its test plays in the replay theater: go to the main menu to start it.");
				return;
			}
			g_status.waitingForMenu = false;
			// Not while it is loaded to fight: the test loads it its own way.
			if (BotRuntime::Active())
				BotRuntime::Stop();
			DeleteFileW((BotTrainer::PlanPath(g_status.steamId, g_status.character) + L".out.csv").c_str());
			if (!StartStepTest(BotTrainer::PlanPath(g_status.steamId, g_status.character), "the Exam", why))
			{
				Fail(L("its test could not start:") + " " + why);
				return;
			}
			g_testStarted = true;
			g_testStartMs = GetTickCount64();
			// The final training meanwhile, on the trainer (idle now: the plan step just ended).
			if (!g_status.rescoreOnly && g_status.alongside == Step_None && !g_alongsideDone && BotTrainer::GetStatus().installed && !BotTrainer::Busy())
			{
				g_alongsideWaitJob = BotTrainer::GetStatus().finishedCount;
				BotTrainer::Train(g_status.steamId, g_status.character, false);
				g_status.alongside = Step_TrainFull;
				g_status.alongsideStartedMs = GetTickCount64();
				LOG(1, "[BotPipeline] final training started alongside the test\n");
			}
			g_status.message = L("Testing it in replays it never learned from...");
			return;
		}
		if (buildBusy)
			return;
		g_testStarted = false;
		{
			WIN32_FILE_ATTRIBUTE_DATA a = {};
			const std::wstring out = BotTrainer::PlanPath(g_status.steamId, g_status.character) + L".out.csv";
			if (!GetFileAttributesExW(out.c_str(), GetFileExInfoStandard, &a) || a.nFileSizeLow < 1000)
			{
				// what the test itself says went wrong, when it says
				const BotBuilder::Status b = BotBuilder::GetStatus();
				Fail(b.stage == BotBuilder::Stage_Cancelled ? L("the exam was stopped")
					: b.stage == BotBuilder::Stage_Failed && !b.message.empty() ? b.message : L("the exam did not play to its end"));
				return;
			}
		}
		BotTiming::Measured(BotTiming::Phase_Test, (GetTickCount64() - g_testStartMs) / 1000.0,
			BotTiming::TestReplays(BotReplays(g_status.steamId, g_status.character)));
		g_status.step = Step_Score;
		return;
	case Step_Score:
		// The scorecard needs only the exam's results, but runs on the training tools: while
		// the final training still has them, it waits, and its own time starts when it can run.
		if (g_status.alongside == Step_TrainFull)
		{
			g_status.stepStartedMs = g_stepStartMs = GetTickCount64();
			g_status.message = BotTrainer::GetStatus().message;
			return;
		}
		if (TrainerStep(BotTrainer::Job_ScoreWrite, failed))
		{
			g_status.stepSeconds[Step_Score] = (GetTickCount64() - g_status.stepStartedMs) / 1000.0;
			// The exam's raw rows (large) only feed the scorecard just written; a rescore plays the
			// exam again and writes them anew. Kept under automation: the bench tools re-read them.
			if (!Automation::Enabled())
				DeleteFileW((BotTrainer::PlanPath(g_status.steamId, g_status.character) + L".out.csv").c_str());
			BotEval::ForgetResume(BotTrainer::PlanPath(g_status.steamId, g_status.character));
			if (g_status.rescoreOnly)
				Done("rescored");
			else if (g_alongsideDone)
				Done("finished");   // the final training ended already
			else
				g_status.step = Step_TrainFull;   // it never ran alongside, or failed there: now, on its own
		}
		return;
	case Step_TrainFull:
		if (TrainerStep(BotTrainer::Job_TrainFull, failed))
		{
			MeasuredTraining(StepSeconds(), BotReplays(g_status.steamId, g_status.character));
			g_status.stepSeconds[Step_TrainFull] = (GetTickCount64() - g_status.stepStartedMs) / 1000.0;
			Done("finished");
		}
		return;
	default:
		g_status = Status();
		return;
	}
}
}
