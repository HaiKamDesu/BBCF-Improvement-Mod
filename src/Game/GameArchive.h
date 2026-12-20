#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

// Reading pictures out of the game's own archives at runtime (the stage and music pickers).
//
// Formats (docs/Decompilation/StageSelect.md): a .pac is "DFASFPAC" + one zlib stream over an
// FPAC directory; FPACs nest. HIP images: "HIP\0", width @0x10, height @0x14, encoding @0x18,
// pixels from 0x20; encoding 0x10 is { B, G, R, A, run } records.
namespace GameArchive
{
	// Streams data\<relPath>, finds the FPAC named innerPac inside it, and hands every entry
	// named in `wanted` to onEntry(wanted[name], bytes) as it goes by. Inflates through a 32 KB
	// window and keeps only the wanted entries, so a 65 MB archive never sits in memory.
	// Blocking: run it on BackgroundIo. False when the archive could not be read.
	bool ReadNested(const std::wstring& relPath, const char* innerPac, const std::map<std::string, int>& wanted,
		const std::function<void(int index, std::vector<unsigned char>& bytes)>& onEntry);

	struct Image
	{
		std::vector<unsigned int> pixels;   // 0xAARRGGBB
		int width = 0, height = 0;
	};

	// A HIP with encoding 0x10, cropped to its opaque part and shrunk by `shrink` (box filter).
	bool DecodeHip(const std::vector<unsigned char>& hip, Image& out, int shrink);

	// A HIP with encoding 0x10 as it is, or only the window (x0, y0, w, h) of it (pixels
	// outside the image are transparent). For drawing with the game's own coordinates.
	bool DecodeHipRaw(const std::vector<unsigned char>& hip, Image& out, int x0 = 0, int y0 = 0, int w = -1, int h = -1);

	// A cache of finished pictures in BBCF_IM\cache (the stage and song pickers), so they are
	// there at once instead of being rebuilt from the archives every session. `key` says what
	// the pictures were made from (FilesKey); a cache made from anything else is not used.
	unsigned long long FilesKey(const std::vector<std::wstring>& relPaths, unsigned int formatVersion);
	bool LoadImageCache(const wchar_t* name, unsigned long long key, std::vector<std::pair<std::string, Image>>& out);
	void SaveImageCache(const wchar_t* name, unsigned long long key, const std::vector<std::pair<std::string, Image>>& images);

	// One file from a small archive, wherever it sits in its nested FPACs. Inflates the whole
	// archive in memory, so only for archives of a few MB. False when it is not there.
	bool ReadFile(const std::wstring& relPath, const std::string& name, std::vector<unsigned char>& out);

	// Every file in a small archive, through every nested FPAC: onFile(name, bytes, size) for
	// each one that is not itself an FPAC. Inflates the whole archive in memory once, so only
	// for archives of a few MB. Blocking: run it on BackgroundIo. False when it could not be read.
	bool ForEachFile(const std::wstring& relPath,
		const std::function<void(const std::string& name, const unsigned char* data, size_t size)>& onFile);
}
