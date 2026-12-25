#include "BotTiming.h"

#include "BotPipeline.h"
#include "BotTrainer.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>

namespace BotTiming
{
namespace
{
	const wchar_t* const kKeys[kPhases] = { L"RecordSecondsPerReplay", L"TrainGpuSecondsPerReplay", L"TrainCpuSecondsPerReplay", L"TestSecondsPerReplay", L"RouteSecondsPerReplay" };
	// Built-in numbers (this PC, 2026-11): a build with its hidden copies, downloads included,
	// about 1.8 s per usable replay; a training about 8 minutes for 900 replays on an RTX 3050
	// and about 2.4 hours on the processor alone; a test about 5 minutes for its 60 replays;
	// the combo routes about 6.4 s per replay play (2026-12-06: 335 plays in 36 minutes).
	const double kDefault[kPhases] = { 1.8, 0.5, 9.6, 4.0, 6.4 };
	// What each step costs whatever its size: starting the trainer and loading the data, the
	// theater starting up for the test.
	const double kFixed[kPhases] = { 20.0, 45.0, 60.0, 60.0, 30.0 };
	const double kScoreSeconds = 30.0;   // the test plan and the scorecard
	std::mutex g_mutex;

	std::wstring File() { return GamePathW(L"BBCF_IM\\ReplayAI\\timing.ini"); }

	double Read(Phase p, bool* found)
	{
		wchar_t buf[64] = {};
		GetPrivateProfileStringW(L"Timing", kKeys[p], L"", buf, 64, File().c_str());
		if (found)
			*found = buf[0] != 0;
		const double v = buf[0] ? _wtof(buf) : 0;
		return v > 0 ? v : kDefault[p];
	}
}

void Measured(Phase phase, double seconds, int replays)
{
	if (phase < 0 || phase >= kPhases || replays <= 0 || seconds <= 0)
		return;
	std::lock_guard<std::mutex> lock(g_mutex);
	const double perReplay = (std::max)(0.01, (seconds - kFixed[phase]) / replays);
	bool had = false;
	const double before = Read(phase, &had);
	// Half the last one, half everything before it: follows a faster PC or connection within
	// a couple of builds without one odd build swinging it.
	const double now = had ? (before + perReplay) * 0.5 : perReplay;
	wchar_t buf[64];
	_snwprintf_s(buf, _TRUNCATE, L"%.3f", now);
	CreateDirectoryW(GamePathW(L"BBCF_IM\\ReplayAI").c_str(), nullptr);
	WritePrivateProfileStringW(L"Timing", kKeys[phase], buf, File().c_str());
	LOG(1, "[BotTiming] %ls: %.0f s for %d replays = %.2f s each; now %.2f\n", kKeys[phase], seconds, replays, perReplay, now);
}

bool HasMeasured(Phase phase)
{
	bool found = false;
	Read(phase, &found);
	return found;
}

int TestReplays(int botReplays)
{
	return (std::max)(1, (std::min)(60, botReplays / 5));
}

int RouteReplays(int botReplays)
{
	return (int)((std::max)(1, (std::min)(100, botReplays / 5)) * 3.4);
}

Estimate Make(int newReplays, int botReplays)
{
	Estimate e;
	const BotTrainer::Status ts = BotTrainer::GetStatus();
	e.gpu = ts.installed ? ts.gpuBuild : BotTrainer::HasNvidiaCard();
	const Phase train = e.gpu ? Phase_TrainGpu : Phase_TrainCpu;
	bool a = false, b = false, c = false;
	e.record = newReplays > 0 ? kFixed[Phase_Record] + newReplays * Read(Phase_Record, &a) : 0;
	// The test network learns from four fifths of the replays, the final one from all of them.
	const double perTrain = Read(train, &b);
	e.train = 2 * kFixed[train] + (botReplays * 0.8 + botReplays) * perTrain;
	// No route step under BotPipeline::kMinRouteReplays.
	e.routes = botReplays < BotPipeline::kMinRouteReplays ? 0 : kFixed[Phase_Routes] + RouteReplays(botReplays) * Read(Phase_Routes, nullptr);
	e.test = kFixed[Phase_Test] + TestReplays(botReplays) * Read(Phase_Test, &c);
	e.score = kScoreSeconds;
	e.measured = a && b && c;
	return e;
}
}
