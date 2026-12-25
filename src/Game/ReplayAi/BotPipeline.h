#pragma once

#include <cstdint>
#include <string>

// Every ghost bot goes through the same steps, and none can be skipped: a bot is only
// "finished" (and can only be fought) once it has all of them.
//
//   1. Records        its replays played through the game and recorded (BotBuilder)
//   2. Test network   trained without every 5th replay (model_test.bin, BotTrainer)
//   3. Test           the game plays the bot in those held-out replays (BotBuilder::StartEval,
//                     at most 60 of them, a few minutes in the replay theater)
//   4. Scorecard      how close it played to the real thing (scorecard.txt)
//   5. Network        trained on everything (model.bin): the bot you fight
//
// 5 needs nothing from 3 and 4, so it runs on the trainer while the game plays the test (the
// test is the game's, the training a separate process): the scorecard then waits for it.
//
// When a build ends, the rest starts by itself. "Rescore" runs 3-4 again (2 first when the test
// network is missing or older than the recordings). The steps that need the game itself (1, 3)
// wait at the main menu; the others run in the background.
//
// Finished = model.bin and scorecard.txt, both newer than the recordings (frames.bin). So
// changing what a bot learned from (adding or removing replays) unfinishes it until it is
// trained and tested again.
namespace BotPipeline
{
	// A bot learns route models (Step_Routes) only with at least this many replays.
	constexpr int kMinRouteReplays = 100;

	enum Step { Step_None, Step_Record, Step_TrainTest, Step_Routes, Step_Edges, Step_Plan, Step_Test, Step_Score, Step_TrainFull, Step_Done };

	struct Status
	{
		bool active = false;
		uint64_t steamId = 0;
		int character = -1;
		Step step = Step_None;
		bool rescoreOnly = false;     // stops after the scorecard
		bool needsTools = false;      // waiting for the training tools to be installed (the user is asked)
		bool waitingForMenu = false;  // waiting for the main menu to play the test
		std::string message;          // what is going on, for the UI
		std::string error;            // why it stopped (active is false then)
		uint64_t errorSteam = 0;      // the bot that error is about
		int errorCharacter = -1;
		// Times, for the progress card: when the job and the current step began (GetTickCount64),
		// what each step took (seconds, 0 = not done in this job), and its first step.
		unsigned long long startedMs = 0, stepStartedMs = 0;
		double stepSeconds[Step_Done + 1] = {};
		Step firstStep = Step_None;
		int newReplays = 0;           // replays being recorded now (a build it follows), else 0
		// The combo-route step (Step_Routes), for its progress bar: its replay plays done and in all
		// (0 until its plans are written), and how far it is (0..1; 0 = not known yet).
		int routePlaysDone = 0, routePlaysTotal = 0;
		float routeFraction = 0.f;
		std::string playerName;       // whose bot (a build it follows), for before the bot has its bot.ini
		// The final training runs alongside the exam (it does not need it): Step_TrainFull while it
		// does, with when it began; Step_None otherwise.
		Step alongside = Step_None;
		unsigned long long alongsideStartedMs = 0;
		bool finished = false;        // GetLast: the job ran to its end
	};
	Status GetStatus();
	// The last job that ended (finished, stopped or failed), with its step times.
	Status GetLast();

	// Runs every step a bot is missing (from its files), or only its test and scorecard.
	bool Finish(uint64_t steamId, int character, std::string& whyNot);
	bool Rescore(uint64_t steamId, int character, std::string& whyNot);
	// "Try again" on a job that stopped: a recording that stopped short records the replays
	// still missing (with the same request), anything later carries on as Finish does.
	bool Retry(uint64_t steamId, int character, std::string& whyNot);
	// Trains and tests it again from scratch (after its replays changed, or by choice).
	bool Retrain(uint64_t steamId, int character, std::string& whyNot);
	// A build of this bot was just started: carry on with the rest when it ends.
	void FollowBuild(uint64_t steamId, int character);
	void Cancel();

	// What a bot still needs ("" = finished), and whether it is finished.
	bool IsFinished(uint64_t steamId, int character);
	std::string Missing(uint64_t steamId, int character);

	// Every frame (game thread).
	void Tick();
}
