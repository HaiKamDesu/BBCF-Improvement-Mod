#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Trains a bot's network from inside the mod (feature/replay-ai).
//
// A bot built from replays plays from its recordings alone; with a trained network
// (model.bin, BotNet) it plays as the hybrid, which is the better bot. Training is the job of
// a numerical library the mod does not carry (PyTorch), so the mod fetches its own private
// copy of Python and that library the first time the user asks, and only after they agree:
//
//   BBCF_IM\ReplayAI\Trainer\python\    Python (the "embeddable" build from python.org: no
//                                       installer, nothing in the registry or the PATH)
//   BBCF_IM\ReplayAI\Trainer\python\Lib\site-packages\   numpy and torch (download.pytorch.org)
//   BBCF_IM\ReplayAI\Trainer\replayai_train.py           the training script, written from the DLL
//
// Nothing is installed anywhere else, the game loads none of it (training is a separate
// hidden process that dies with the game), and removing it is deleting that folder (Remove).
// Playing a bot, trained or not, needs none of this: an exported bot carries its model.bin.
//
// Two builds of the library: for NVIDIA graphics cards (large: about 2.5 GB to download, 5 GB
// on disk; minutes per bot) and for the processor alone (about 250 MB / 1 GB; much slower).
namespace BotTrainer
{
	enum Phase
	{
		Phase_Idle,
		Phase_Installing,
		Phase_Training,
		Phase_Removing,
		Phase_Scoring,       // the scorecard's Python steps (BotPipeline)
	};
	// What a finished job was (Status::lastJob).
	enum Job { Job_None, Job_TrainFull, Job_TrainTest, Job_ScorePlan, Job_ScoreWrite, Job_RoutePlan, Job_RouteTrain, Job_EdgePlan, Job_EdgeExport };

	struct Status
	{
		Phase phase = Phase_Idle;
		bool installed = false;      // the training tools are in place
		bool gpuBuild = false;       // ... and they are the graphics-card build
		float progress = 0.f;        // 0..1 through the current phase
		std::string message;         // what it is doing, for the UI
		std::string error;           // why the last install / training stopped (empty = it did not)
		// The bot being trained, or the last one that was.
		uint64_t steamId = 0;
		int character = -1;
		bool lastTrainingDone = false;   // that last training finished and wrote the model
		Job job = Job_None;              // running now
		Job lastJob = Job_None;          // the last one that ended,
		bool lastOk = false;             // and whether it worked
		unsigned finishedCount = 0;      // changes every time a job ends (for whoever waits on one)
	};

	Status GetStatus();
	bool Busy();                     // installing, training or removing

	// An NVIDIA graphics card is present (the large build is worth it).
	bool HasNvidiaCard();
	// Megabytes free on the drive the tools go to.
	uint64_t FreeDiskMb();

	// Downloads and sets up the training tools (gpu: the NVIDIA build). When `thenSteamId` is
	// given, training that bot starts as soon as the tools are ready.
	void Install(bool gpu, uint64_t thenSteamId = 0, int thenCharacter = -1);
	// Trains the bot and writes its model.bin. The tools must be installed. test: the network
	// its scorecard is measured with instead - every 5th replay left out of it (they are the
	// test), written to model_test.bin.
	void Train(uint64_t steamId, int character, bool test = false);
	// The scorecard's two Python steps (replayai_scorecard.py, written from the DLL): the test
	// plan (scorecard_plan.txt in the bot folder, at most 60 held-out replays), and after the
	// game has played it, the scorecard itself (scorecard.txt).
	void ScorePlan(uint64_t steamId, int character);
	void ScoreWrite(uint64_t steamId, int character);
	// The route models' two Python steps (replayai_routes.py, 2026-12-05: made by hand before, so a bot
	// rebuilt in the game lacked them): the route data plans (route_s.txt, and route_o.txt against another
	// player's bot of the main matchup when one is here), and after the game has played them (each writes
	// <plan>.picks.bin), the models: routescore_test*.bin (the scorecard's test) and routescore*.bin.
	void RoutePlan(uint64_t steamId, int character);
	void RouteTrain(uint64_t steamId, int character);
	// The route data plans RoutePlan wrote that are in the bot folder.
	std::vector<std::wstring> RoutePlans(uint64_t steamId, int character);
	// A route data plan's results: <plan>.picks.bin, or one per hidden copy of the game (<plan>.copy<n>.picks.bin).
	bool RouteDataWritten(const std::wstring& plan);
	void DeleteRouteData(const std::wstring& plan);
	// The step edges' two Python steps (replayai_stepedges.py, Kam 12-09): the plan (stepedges_plan.txt: hits of
	// his combos, each replayed with the spacing / his lateness / the opponent's height pushed to where the rest
	// of the combo stops working), and after the game has played it, the bot's stepedges.tsv (BotRuntime stepEdges).
	void EdgePlan(uint64_t steamId, int character);
	void EdgeExport(uint64_t steamId, int character);
	std::wstring EdgePlanPath(uint64_t steamId, int character);
	// The plan file of a bot's test (what BotBuilder::StartEval plays).
	std::wstring PlanPath(uint64_t steamId, int character);
	// Stops an install or a training (nothing half-written is kept).
	void Cancel();
	// Deletes the training tools. Trained bots keep working.
	void Remove();

	// The bot has a trained network.
	bool HasModel(uint64_t steamId, int character);
}
