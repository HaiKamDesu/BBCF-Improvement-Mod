#pragma once

#include <cstdint>
#include <string>

// A Replay AI bot as one file (feature/replay-ai), to hand to someone else: everything in the
// bot's folder (BotData.h) packed together, so importing it needs no replays, no database and
// no training.
//
// File (.bbcfbot), little endian:
//   "BBCFBOT\x01", u32 version (1), u64 steamId, i32 character, u32 fileCount
//   fileCount x { u8 nameLength, name, u64 size, bytes }
//   u64 FNV-1a of everything before it
// Only the bot folder's known files are written and accepted (bot.ini, frames.bin,
// actions.txt, replays.txt, rejected.txt). frames.bin is already deflated per replay.
namespace BotPackage
{
	struct Info
	{
		uint64_t steamId = 0;
		int character = -1;
		std::string name;       // from the packed bot.ini
		int replays = 0;
		bool exists = false;    // a bot for the same player and character is already installed
	};

	// Paths are UTF-8. Everything here reads or writes whole bots: call it off the game thread
	// for big ones, or accept a short hitch (a 600-replay bot is ~100 MB).
	bool Export(uint64_t steamId, int character, const std::string& path, std::string& error);
	// Reads and checks the file without installing anything.
	bool Inspect(const std::string& path, Info& info, std::string& error);
	// Installs the bot, replacing an installed one for the same player and character.
	bool Import(const std::string& path, Info& info, std::string& error);
}
