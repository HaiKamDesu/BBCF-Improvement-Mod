#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

// Records the fight-phase frames of one replay into a bot's folder (BotData.h format).
// Driven by ReplaySim, which calls OnTick after every battle tick of a replay.
namespace BotRecorder
{
	struct Target
	{
		uint64_t steamId = 0;
		int character = -1;
		std::string playerName;     // UTF-8, for bot.ini
		int selfSide = 0;           // 0 = P1 in this replay, 1 = P2
		int oppChar = -1;
		int selfChar = -1;          // the recorded side's character (pool recordings; a bot's is its own)
		int winner = -1;            // 0 self won, 1 opp won, -1 unknown
		std::string filename;       // database id
	};

	// Starts collecting for the replay that is about to play.
	void Begin(const Target& target);

	// After every replay battle tick (game thread).
	void OnTick();

	// The replay finished: compress and append the segment, update bot.ini, replays.txt and
	// actions.txt. Returns the number of frames written (0 = nothing usable, nothing written).
	int Finish();

	// Drop what was collected (replay aborted or failed).
	void Abort();

	// A test window played several times from one save state (BotEval "set repeat N"): Mark
	// remembers what is collected so far (the lead-in), Restart writes the segment as Finish
	// does and goes on collecting from the marked frames, under a new name.
	void Mark();
	int Restart(const std::string& filename);

	bool Active();
	int FramesCollected();
	// Drops the frames of this round and every round after it (a desync there).
	void DropFromRound(int round);

	// Whether a build already used this replay (replays.txt) or found it unusable
	// (rejected.txt), so a rebuild does not spend time on it again.
	bool AlreadyTried(uint64_t steamId, int character, const std::string& filename);
	// Remembers a replay that does not play back correctly (it drifts from the recorded match
	// even in the game's own theater), or that is not a usable replay file.
	void MarkRejected(uint64_t steamId, int character, const std::string& filename, const char* reason);

	// ---- a bot's training data (the Ghost Bots page's "Training replays") --------------------
	struct Recorded
	{
		std::string id;          // the replay (database id, or "L<hash>.dat" for a file of this PC)
		int side = 0;            // the side the bot learned (0 P1, 1 P2)
		int selfChar = -1;       // the character it learned (-1 = the bot's own)
		int oppChar = -1;
		int winner = -1;         // 0 the learned side won, 1 lost, -1 unknown
		uint32_t frames = 0;
		bool foreign = false;    // another player's recording added to a small bot (BotData::kForeignMark)
	};
	// Every replay recorded into the bot, in order (only the segment headers are read).
	bool ReadRecorded(uint64_t steamId, int character, std::vector<Recorded>& out);
	// Takes these replays out of the bot: their recordings leave frames.bin, they leave
	// replays.txt (and list.txt), and they are remembered as removed (rejected.txt) so no later
	// build records them again. Its trained network stays until it is trained again.
	bool RemoveRecorded(uint64_t steamId, int character, const std::set<std::string>& ids, std::string& error);
	// The user asked for these again: forget that they were removed.
	void Unremove(uint64_t steamId, int character, const std::set<std::string>& ids);
}
