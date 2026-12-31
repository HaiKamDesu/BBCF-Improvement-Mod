#pragma once

#include <cctype>
#include <cstdint>
#include <cstring>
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
// The graphics card build is torch 2.6 for CUDA 12.4, except on RTX 50 series cards (Blackwell)
// and newer, which that build has no code for: they get torch 2.7.1 for CUDA 12.8 (about 3.3 GB).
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
		bool outdated = false;       // tools are there, but their graphics-card build cannot drive this PC's
		                             // card (CUDA 12.4 build on an RTX 50): `installed` is false, a download replaces them
		std::string gpuFallback;     // why the running / last training used the processor instead of the graphics card
		std::string processorWhy;    // the running / last training was put on the processor before it started (empty: it was not)
		std::string cardProblem;     // the graphics card build's own check at install time failed on this card (its error
		                             // line; installed.ini CardCheck): trainings run on the processor
		int resumedEpochs = 0;       // the running / last training carried on from its save point with this many passes
		                             // already trained (replayai_train.py, <model>.ckpt); 0 = it started from the beginning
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
	// That card is an RTX 50 series (Blackwell, compute capability 10+/12) or newer: the CUDA 12.4
	// build of torch has no kernels for it, so it needs the CUDA 12.8 build.
	bool NeedsNewGpuBuild();
	// Megabytes free on the drive the tools go to.
	uint64_t FreeDiskMb();

	// Whether this PC's graphics card can train, decided before anything is downloaded. The torch
	// builds the tools install carry compiled code for these NVIDIA generations (their
	// TORCH_CUDA_ARCH_LIST, checked on the installed 2.6.0+cu124 wheel with torch.cuda.get_arch_list()):
	//   torch 2.6.0 + CUDA 12.4: compute capability 5.0-9.x (GTX 750 / 900 series to RTX 40); RTX 50 has
	//                            no code in it (12.0) and the build has no PTX to compile it from
	//   torch 2.7.1 + CUDA 12.8: 5.0-12.0 (installed only on RTX 50 / Blackwell, compute capability 10 and 12)
	// Both need a driver for CUDA 12 (528.33 or newer). Older cards (GTX 600/700 Kepler, 3.x), cards newer
	// than 12.x, and AMD / Intel graphics train on the processor. The card's compute capability and driver
	// come from nvidia-smi (out of the game's process: loading the CUDA driver here would reserve about
	// 100 MB of the game's 32-bit address space); without it, from the PCI device id.
	enum CardVerdict
	{
		Card_Checking,    // being asked (a fraction of a second, on a thread)
		Card_None,        // no NVIDIA graphics card: the processor trains
		Card_Ok,          // trains on the card with the CUDA 12.4 build
		Card_OkNew,       // trains on the card with the CUDA 12.8 build (RTX 50 / Blackwell)
		Card_TooOld,      // compute capability under 5.0 (GTX 600/700 series, Kepler or older)
		Card_TooNew,      // newer than any build knows (compute capability 13+)
		Card_DriverOld,   // a card the tools support, with a driver too old for CUDA 12: update it
		Card_Unknown,     // an NVIDIA card whose details could not be read: the card is tried, the
		                  // training's startup check falls back to the processor if it does not work
	};
	struct CardInfo
	{
		CardVerdict verdict = Card_Checking;
		std::string name;         // "NVIDIA GeForce RTX 3050" (empty: no NVIDIA card)
		int ccMajor = 0, ccMinor = 0;   // compute capability (0: not known)
		std::string driver;       // "610.62" (empty: not known)
	};
	// Starts the check the first time; Card_Checking until it is done. Never blocks.
	CardInfo GetCardInfo();
	// The card trains (Card_Ok / Card_OkNew / Card_Unknown): the graphics card build is worth it.
	// While the check runs: whether an NVIDIA card is there.
	bool CardTrains();
	// The rest of this game session's trainings run on the processor even with the graphics card
	// build ("Train on the processor instead" after a CUDA error).
	void SetUseProcessor(bool on);
	bool UsesProcessor();

	// One line for the UI before training: "Graphics card: <name> - used for training", or why the
	// processor trains instead. good: the card trains.
	std::string CardLine(bool& good);

	// What kind of graphics card failure a training's error is, for advice the player can act on.
	enum CudaFailure
	{
		Cuda_None,          // not a graphics card error
		Cuda_NoKernel,      // the build has no code for this card (too old / too new for it)
		Cuda_OutOfMemory,   // the card's own memory ran out
		Cuda_Driver,        // driver missing or too old
		Cuda_Other,         // any other CUDA / cuDNN / cuBLAS failure
	};
	inline CudaFailure ClassifyCudaError(const std::string& error)
	{
		auto has = [&error](const char* s) {
			const size_t n = strlen(s);
			for (size_t i = 0; i + n <= error.size(); ++i)
			{
				size_t k = 0;
				while (k < n && tolower((unsigned char)error[i + k]) == tolower((unsigned char)s[k]))
					++k;
				if (k == n)
					return true;
			}
			return false;
		};
		if (has("no kernel image") || has("not compatible with the current pytorch") || has("invalid device function") ||
			has("CUDA_ERROR_NO_BINARY_FOR_GPU") || has("no binary for gpu"))
			return Cuda_NoKernel;
		if (has("driver version is insufficient") || has("driver on your system is too old") || has("found no nvidia driver") || has("CUDA driver initialization failed") ||
			has("cudaErrorInsufficientDriver") || has("no CUDA GPUs are available"))
			return Cuda_Driver;
		if (has("CUDA out of memory") || has("OutOfMemoryError") || has("CUBLAS_STATUS_ALLOC_FAILED") || has("CUDNN_STATUS_ALLOC_FAILED") ||
			(has("out of memory") && (has("cuda") || has("cudnn") || has("cublas"))))
			return Cuda_OutOfMemory;
		if (has("CUDA error") || has("CUDA_ERROR") || has("cuDNN") || has("CUDNN_STATUS") || has("CUBLAS_STATUS") ||
			has("TORCH_USE_CUDA_DSA") || has("device-side assert") || has("illegal memory access") || has("unspecified launch failure"))
			return Cuda_Other;
		return Cuda_None;
	}
	// What to do about it, in plain words (localised).
	std::string CudaAdvice(CudaFailure failure);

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
	// Every file of a plan's route data, and of what was left of it after a stop (<plan>.r<n>).
	void DeleteRouteData(const std::wstring& plan);
	// Resuming a route step that stopped (a crash, the game closed): RoutePlan keeps the route data when
	// it writes the same plans from the same inputs (route_resume.ini), each plan played to its end is
	// marked, and a plan stopped half way is played from where it stopped.
	bool RoutePlanFinished(const std::wstring& plan);
	void MarkRoutePlanFinished(const std::wstring& plan);
	// What the game plays of a plan: the plan itself (no route data of it is kept), what is left of it
	// (<plan>.r<n>: the replays not played to their end, under their place in the plan), or nothing
	// (empty: every replay was played). done / total: its replays played to their end / in all.
	std::wstring RoutePlanToPlay(const std::wstring& plan, int& done, int& total);
	// The route models are trained: all route data and the resume state go.
	void FinishRouteData(uint64_t steamId, int character);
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

	// The line of a failed Python run's output that says what went wrong: the last exception line
	// ("RuntimeError: CUDA error: no kernel image is available ...") rather than the last line, which
	// for a CUDA error is the generic "Compile with `TORCH_USE_CUDA_DSA` ..." footer. Falls back to the
	// last line that is not one of those footers.
	inline std::string PythonErrorLine(const std::vector<std::string>& lines)
	{
		auto trimmed = [](const std::string& s) {
			const size_t a = s.find_first_not_of(" \t\r\n");
			return a == std::string::npos ? std::string() : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
		};
		// "RuntimeError: ...", "torch.OutOfMemoryError: ...", "numpy._core._exceptions._ArrayMemoryError: ...", "MemoryError"
		auto isException = [](const std::string& s) {
			size_t i = 0;
			while (i < s.size() && (isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '.'))
				++i;
			if (i == 0 || (i < s.size() && s[i] != ':'))
				return false;
			const std::string name = s.substr(0, i);
			for (const char* end : { "Error", "Exception", "Interrupt", "Exit" })
			{
				const size_t n = strlen(end);
				if (name.size() >= n && name.compare(name.size() - n, n, end) == 0)
					return true;
			}
			return false;
		};
		auto isFooter = [](const std::string& s) {
			return s.find("TORCH_USE_CUDA_DSA") != std::string::npos || s.find("CUDA_LAUNCH_BLOCKING") != std::string::npos ||
				s.find("might be asynchronously reported") != std::string::npos || s.compare(0, 9, "Traceback") == 0 ||
				s.compare(0, 5, "File ") == 0 || s.find_first_not_of("^~ ") == std::string::npos;
		};
		std::string exception, cudaLine, last;
		for (const std::string& raw : lines)
		{
			const std::string s = trimmed(raw);
			if (s.empty())
				continue;
			if (isException(s))
				exception = s;
			else if (s.compare(0, 11, "CUDA error:") == 0)
				cudaLine = s;
			if (!isFooter(s))
				last = s;
		}
		if (!exception.empty())
			return exception;
		if (!cudaLine.empty())
			return cudaLine;
		if (!last.empty())
			return last;
		return lines.empty() ? std::string() : trimmed(lines.back());
	}
}
