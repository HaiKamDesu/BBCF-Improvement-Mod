#pragma once

#include "BotPackageFormat.h"

#include <cstdint>
#include <string>

// A Replay AI bot as one file (feature/replay-ai), to hand to someone else: the bot's whole folder
// (BotData.h) packed together, so importing it needs no replays, no database and no training.
//
// Version 2 (2026-12-29, BotPackageFormat.h): every file of the folder but this PC's working files
// (half-written files, test plans, backups: BotPackageFormat::IsPacked), each unpacked byte for byte
// with its last write time and checked against its SHA-256; frames.bin carried inflated and
// LZMA-packed, ~40% smaller than the folder's own. Exports are always version 2.
// Version 1 (still imported): "BBCFBOT\x01", u32 version (1), u64 steamId, i32 character, u32 fileCount,
//   fileCount x { u8 nameLength, name, u64 size, bytes }, u64 FNV-1a of everything before it;
//   only the files it knew (kFiles in the .cpp).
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

	// Paths are UTF-8. Export and Import read and write whole bots (a 3000-replay bot is ~1 minute
	// of work on a few cores): call them off the game thread. `progress` is optional.
	bool Export(uint64_t steamId, int character, const std::string& path, std::string& error,
		BotPackageFormat::Progress* progress = nullptr);
	// Reads the file's header and bot.ini without installing anything (quick).
	bool Inspect(const std::string& path, Info& info, std::string& error);
	// Installs the bot, replacing an installed one for the same player and character.
	bool Import(const std::string& path, Info& info, std::string& error, BotPackageFormat::Progress* progress = nullptr);
}
