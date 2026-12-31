#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// The .bbcfbot file, version 2 (2026-12-29): a bot's whole folder in one small file, unpacked
// byte for byte. Nothing here knows about the game, so tools/BotPackageCheck builds the same code
// and proves it on real bots outside the game.
//
// frames.bin is a chain of replays, each a 52-byte header and a deflate stream (BotRecorder: miniz
// mz_compress2 level 9 of the replay's columns). Deflate leaves most of the redundancy in: the
// package carries each replay inflated, its runs of zeroes shortened, and LZMA over many replays at
// once. Unpacking deflates each replay again with the same miniz call; a replay that does not come
// out the same (written by another deflater or level) is carried as its original bytes instead, so
// every file comes back exactly. Each file's SHA-256 is in the package and checked after
// unpacking; any difference fails the import.
//
// Layout, little endian:
//   "BBCFBOT\x01", u32 version (2), u64 steamId, i32 character, u32 fileCount, u32 blockCount
//   fileCount x { u8 nameLength, name (UTF-8), u64 size, u64 lastWriteTime (FILETIME), u8 sha256[32] }
//   u32 CRC-32 of everything above
//   blockCount x { u32 file, u8 kind, u64 rawSize, u32 rleSize, u32 packedSize, u8 lzmaProps[5],
//                  u32 crc32(packed), packed }
// A block's bytes are appended to its file, blocks in order. packed = LZMA (LZMA SDK, no end mark)
// of rleSize bytes of zero runs (each run of zeroes = 0 + its length less one, 7 bits a byte, low
// first; other bytes as they are), which give rawSize bytes:
//   kind 0: the file's bytes.
//   kind 2: the file's bytes in 4 planes (byte 0 of every 4, then byte 1...; the last n % 4 bytes as they are).
//   kind 1: frames.bin items: u8 0 = SegmentHeader (52) + u32 rawLength + raw (deflated again here),
//           u8 1 = u32 length + bytes as they are.
// A version 1 reader stops at the version with "made by a newer version of the mod".
namespace BotPackageFormat
{
	constexpr uint32_t kVersion = 2;

	enum class Error
	{
		None,
		Open,          // the package could not be opened / read
		NotBot,        // not a .bbcfbot file
		Newer,         // a version this build does not know
		Damaged,       // checksums, structure
		CutShort,
		Write,         // the output could not be written
		NoFrames,      // the folder has no frames.bin with a replay in it
		Memory,
		Mismatch,      // a file did not come back byte for byte
		Cancelled,
	};

	// What a Write / Extract is doing, for the progress window's line under the bar.
	enum Stage
	{
		Stage_Starting,
		Stage_Files,       // packing / unpacking the networks and small files
		Stage_Replays,     // packing / unpacking frames.bin
		Stage_Finishing,   // the last blocks, the header, the file put in place
		Stage_Installing,  // (BotPackage::Import) swapping the unpacked folder in
	};

	struct Progress
	{
		std::atomic<uint64_t> done{ 0 }, total{ 0 };   // bytes of the bot's files
		std::atomic<int> stage{ Stage_Starting };
		// Set from any thread: Write / Extract stop within about a second (a running LZMA encode
		// included), fail with Error::Cancelled and leave no output behind (Write deletes its .part,
		// BotPackage::Import its .importing folder).
		std::atomic<bool> cancel{ false };
	};

	struct Options
	{
		int threads = 0;                     // 0 = one per core but one, as memory allows
		uint64_t memoryBudget = 1100ull << 20;   // the most the threads take (and see Budget in the .cpp)
		uint32_t dictSize = 16u << 20;       // LZMA dictionary (the largest: see smallerDict)
		// With threads = 0: when the free address space holds fewer than kWantThreads packing threads
		// with dictSize, halve the dictionary (down to 4 MB) while that gives more threads. In the game
		// at the main menu a 16 MB dictionary got one thread (~7 min for a 3000-replay bot).
		bool smallerDict = true;
		int fb = 64;                         // LZMA fast bytes (64 = level 9; 273 = xz -9e: 0.3% smaller, slower)
		int mc = 0;                          // match finder cycles (0 = the SDK's default for fb)
		uint32_t blockSize = 16u << 20;      // zero-run bytes per LZMA block (each one packed on its own)
		// Measuring only (tools/BotPackageCheck --notest): leave out the scorecard test's networks
		// (model_test.bin, routescore_test*.bin), which only a Rescore uses.
		bool leaveOutTestModels = false;
	};

	struct FileEntry
	{
		std::string name;                    // UTF-8, a plain file name
		uint64_t size = 0;
		uint64_t writeTime = 0;
		unsigned char sha256[32] = {};
	};

	struct Header
	{
		uint32_t version = 0;
		uint64_t steamId = 0;
		int32_t character = -1;
		uint32_t blockCount = 0;
		std::vector<FileEntry> files;
	};

	struct Stats
	{
		uint64_t segments = 0, segmentsStored = 0;   // replays in frames.bin, those carried as they are
		uint64_t rawBytes = 0, packedBytes = 0;
		int threads = 0;
		double seconds = 0;
		uint64_t testModelBytes = 0;                 // what model_test.bin and routescore_test*.bin take in the package
		uint64_t freeSpace = 0, budget = 0;          // address space free at the start, what the threads were given
		uint32_t dictSize = 0;                       // the LZMA dictionary Write used
	};

	// Whether a file in a bot folder goes into its package (the rest is this PC's working files:
	// see the .cpp).
	bool IsPacked(const std::wstring& name);
	// Version 1 or 2 from the start of a package (0 = not one).
	uint32_t PeekVersion(const std::wstring& path, Error& error);

	bool Write(const std::wstring& folder, uint64_t steamId, int character, const std::wstring& outPath,
		const Options& options, Progress* progress, Stats* stats, Error& error);
	// Header and file table, checked; with botIni set, bot.ini's contents too (its first block).
	bool ReadHeader(const std::wstring& path, Header& header, std::string* botIni, Error& error);
	// Unpacks every file into `folder` (it must exist and be empty), checks each one's size and
	// SHA-256, and gives it its last write time back.
	bool Extract(const std::wstring& path, const std::wstring& folder, const Options& options, Progress* progress,
		Stats* stats, Error& error);
}
