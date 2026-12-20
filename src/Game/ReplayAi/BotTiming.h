#pragma once

// How long making a bot takes on this PC, step by step, for the time estimate in "How many
// replays?". Starts from what was measured here during development and then follows this PC:
// every finished recording, training and test writes its own time per replay into
// BBCF_IM\ReplayAI\timing.ini (BotPipeline), averaged with the earlier ones.
namespace BotTiming
{
	enum Phase { Phase_Record, Phase_TrainGpu, Phase_TrainCpu, Phase_Test, Phase_Routes, kPhases };

	// A finished step: how long it took and over how many replays (recorded, trained on, tested).
	void Measured(Phase phase, double seconds, int replays);
	// Whether this PC has measured that step yet (else the estimate uses the built-in numbers).
	bool HasMeasured(Phase phase);

	// The replays a bot's test plays: a fifth of its replays, at most 60 (BotTrainer's plan).
	int TestReplays(int botReplays);
	// The replay plays of its combo-route step: four plans (one smaller) of its held-out replays,
	// at most 100 each (BotTrainer's route plan). Each play tries every route option of every
	// combo moment, so one play costs about five times a test play.
	int RouteReplays(int botReplays);

	struct Estimate
	{
		double record = 0;   // downloading and recording the new replays (they overlap)
		double train = 0;    // both trainings: the test network and the final one
		double routes = 0;   // the combo-route step: its plays in the replay theater, then the route models
		double test = 0;     // playing the test in the replay theater
		double score = 0;    // the test plan and the scorecard
		// The final training (5/9 of `train`: all the replays, against four fifths for the test
		// network) runs while the game plays the test (BotPipeline): only the longer one counts.
		double TrainTest() const { return train * 0.8 / 1.8; }
		double TrainFull() const { return train / 1.8; }
		double Total() const { return record + TrainTest() + routes + (test > TrainFull() ? test : TrainFull()) + score; }
		bool gpu = false;    // trained on the graphics card
		bool measured = false;   // all from this PC's own earlier builds
	};
	// newReplays recorded now; botReplays the bot has once they are in (what it trains on).
	Estimate Make(int newReplays, int botReplays);
}
