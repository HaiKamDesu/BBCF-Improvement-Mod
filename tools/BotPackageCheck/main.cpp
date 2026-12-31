// BotPackageCheck: the mod's own .bbcfbot v2 code (src/Game/ReplayAi/BotPackageFormat.cpp) run
// outside the game, to prove on real bots that an unpacked package is the bot folder byte for byte.
//
//   BotPackageCheck pack   <botFolder> <out.bbcfbot> [options]
//   BotPackageCheck unpack <in.bbcfbot> <emptyFolder> [options]
//   BotPackageCheck check  <botFolder> <workFolder> [options]
//       packs the folder, unpacks it into <workFolder>\unpacked, and compares every file: the
//       unpacked folder must hold exactly the folder's packed files, each with the same SHA-256
//       (hashed here, not taken from the package) and the same last write time. One CSV line.
// Options: --threads N --dict MB --fb N --mc N --block MB --keep (keep the work files)
//          --notest (measuring: leave model_test.bin and routescore_test*.bin out; the check then skips them)
//          --free MB (reserve address space until about MB stays free, in 64 MB pieces: the game's
//                     ~700 MB at the main menu, for the automatic thread and dictionary choice)
//          --cancel MS (pack/unpack: press Cancel after MS milliseconds; the output must not exist after)
// Build: tools/BotPackageCheck/build.bat (32-bit, like the game).
#include "../../src/Game/ReplayAi/BotPackageFormat.h"

#include <Windows.h>
#include <bcrypt.h>
#include <psapi.h>

#include <cstdio>
#include <map>
#include <thread>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "psapi.lib")

using namespace BotPackageFormat;

namespace
{
	const char* ErrorName(Error e)
	{
		switch (e)
		{
		case Error::None: return "none";
		case Error::Open: return "open";
		case Error::NotBot: return "not a bot";
		case Error::Newer: return "newer";
		case Error::Damaged: return "damaged";
		case Error::CutShort: return "cut short";
		case Error::Write: return "write";
		case Error::NoFrames: return "no frames";
		case Error::Memory: return "memory";
		case Error::Mismatch: return "MISMATCH";
		case Error::Cancelled: return "cancelled";
		}
		return "?";
	}

	struct FileInfo { uint64_t size = 0, time = 0; std::string sha; };

	bool HashFile(const std::wstring& path, FileInfo& info)
	{
		HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (h == INVALID_HANDLE_VALUE)
			return false;
		BCRYPT_ALG_HANDLE alg = nullptr;
		BCRYPT_HASH_HANDLE hash = nullptr;
		BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
		BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
		std::vector<unsigned char> buf(1 << 22);
		DWORD got = 0;
		info.size = 0;
		while (ReadFile(h, buf.data(), (DWORD)buf.size(), &got, nullptr) && got)
		{
			BCryptHashData(hash, buf.data(), got, 0);
			info.size += got;
		}
		FILETIME ft;
		GetFileTime(h, nullptr, nullptr, &ft);
		info.time = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
		CloseHandle(h);
		unsigned char out[32];
		BCryptFinishHash(hash, out, 32, 0);
		BCryptDestroyHash(hash);
		BCryptCloseAlgorithmProvider(alg, 0);
		char hex[65];
		for (int i = 0; i < 32; ++i)
			sprintf_s(hex + i * 2, 3, "%02x", out[i]);
		info.sha = hex;
		return true;
	}

	bool g_noTest = false;

	// name -> (size, packed?)
	std::map<std::wstring, std::pair<uint64_t, bool>> List(const std::wstring& folder)
	{
		std::map<std::wstring, std::pair<uint64_t, bool>> out;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return out;
		do
		{
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			{
				const std::wstring n = fd.cFileName;
				const bool test = g_noTest && (n == L"model_test.bin" || n.compare(0, 15, L"routescore_test") == 0);
				out[n] = { ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, IsPacked(n) && !test };
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		return out;
	}

	void DeleteFolder(const std::wstring& folder)
	{
		for (const auto& f : List(folder))
			DeleteFileW((folder + L"\\" + f.first).c_str());
		RemoveDirectoryW(folder.c_str());
	}

	uint64_t FileSize(const std::wstring& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA a = {};
		if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
			return 0;
		return ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
	}

	// The size the version 1 export (BotPackage.cpp before 2026-12-29) gives the same folder.
	uint64_t Version1Size(const std::map<std::wstring, std::pair<uint64_t, bool>>& files)
	{
		const wchar_t* const v1[] = { L"bot.ini", L"frames.bin", L"actions.txt", L"replays.txt", L"rejected.txt", L"model.bin", L"mech.bin",
			L"custom.ini", L"scorecard.txt", L"list.txt", L"routescore.bin", L"routescore_1.bin", L"routescore_2.bin", L"routescore_3.bin",
			L"routescore_4.bin", L"stepedges.tsv", L"dates.tsv", L"colours.tsv" };
		uint64_t size = 8 + 4 + 8 + 4 + 4 + 8;
		for (const wchar_t* n : v1)
		{
			auto it = files.find(n);
			if (it != files.end())
				size += 1 + wcslen(n) + 8 + it->second.first;
		}
		return size;
	}

	bool SplitKey(const std::wstring& folder, uint64_t& steam, int& character)
	{
		const size_t slash = folder.find_last_of(L"\\/");
		const std::wstring leaf = folder.substr(slash == std::wstring::npos ? 0 : slash + 1);
		return swscanf_s(leaf.c_str(), L"%llu_%d", &steam, &character) == 2;
	}
}

int wmain(int argc, wchar_t** argv)
{
	if (argc < 4)
	{
		fprintf(stderr, "usage: BotPackageCheck pack|unpack|check <a> <b> [--threads N --dict MB --fb N --mc N --block MB --keep]\n");
		return 2;
	}
	Options o;
	bool keep = false;
	int freeMb = 0, cancelMs = 0;
	for (int i = 4; i < argc; ++i)
	{
		const std::wstring a = argv[i];
		auto next = [&]() { return i + 1 < argc ? _wtoi(argv[++i]) : 0; };
		if (a == L"--threads") o.threads = next();
		else if (a == L"--dict") o.dictSize = (uint32_t)next() << 20;
		else if (a == L"--fb") o.fb = next();
		else if (a == L"--mc") o.mc = next();
		else if (a == L"--block") o.blockSize = (uint32_t)next() << 20;
		else if (a == L"--keep") keep = true;
		else if (a == L"--notest") o.leaveOutTestModels = true;
		else if (a == L"--free") freeMb = next();
		else if (a == L"--cancel") cancelMs = next();
	}
	if (freeMb > 0)
	{
		int reserved = 0;
		for (;;)
		{
			MEMORYSTATUSEX ms = { sizeof(ms) };
			GlobalMemoryStatusEx(&ms);
			if (ms.ullAvailVirtual <= ((uint64_t)freeMb + 64) << 20)
				break;
			if (!VirtualAlloc(nullptr, 64u << 20, MEM_RESERVE, PAGE_NOACCESS))
				break;
			++reserved;
		}
		MEMORYSTATUSEX ms = { sizeof(ms) };
		GlobalMemoryStatusEx(&ms);
		printf("reserved %d x 64 MB, %.0f MB of address space free\n", reserved, ms.ullAvailVirtual / 1048576.0);
	}
	Progress progress;
	if (cancelMs > 0)
		std::thread([&progress, cancelMs]() { Sleep(cancelMs); progress.cancel = true; printf("cancel pressed\n"); }).detach();
	g_noTest = o.leaveOutTestModels;
	const std::wstring mode = argv[1], a = argv[2], b = argv[3];
	Error error = Error::None;
	Stats st;
	if (mode == L"pack")
	{
		uint64_t steam = 0;
		int ch = -1;
		if (!SplitKey(a, steam, ch))
			return 2;
		const auto t0 = GetTickCount64();
		const bool ok = Write(a, steam, ch, b, o, &progress, &st, error);
		if (!ok)
			printf("stopped after %.1f s; %S %s, %S.part %s\n", (GetTickCount64() - t0) / 1000.0, b.c_str(),
				GetFileAttributesW(b.c_str()) == INVALID_FILE_ATTRIBUTES ? "absent" : "EXISTS",
				b.c_str(), GetFileAttributesW((b + L".part").c_str()) == INVALID_FILE_ATTRIBUTES ? "absent" : "EXISTS");
		PROCESS_MEMORY_COUNTERS pmc = { sizeof(pmc) };
		GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
		printf("pack %s: %.2f MB in %.1f s, %d threads, dict %u MB, %llu replays (%llu stored), raw %.0f MB, peak private %.0f MB\n", ok ? "ok" : ErrorName(error),
			FileSize(b) / 1048576.0, st.seconds, st.threads, st.dictSize >> 20, st.segments, st.segmentsStored, st.rawBytes / 1048576.0, pmc.PeakPagefileUsage / 1048576.0);
		return ok ? 0 : 1;
	}
	if (mode == L"unpack")
	{
		CreateDirectoryW(b.c_str(), nullptr);
		const bool ok = Extract(a, b, o, &progress, &st, error);
		PROCESS_MEMORY_COUNTERS pmc = { sizeof(pmc) };
		GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
		printf("unpack %s: %.1f s, %d threads, %llu replays deflated again, %llu stored, peak private %.0f MB\n", ok ? "ok" : ErrorName(error), st.seconds,
			st.threads, st.segments, st.segmentsStored, pmc.PeakPagefileUsage / 1048576.0);
		return ok ? 0 : 1;
	}
	if (mode == L"check")
	{
		uint64_t steam = 0;
		int ch = -1;
		if (!SplitKey(a, steam, ch))
			return 2;
		CreateDirectoryW(b.c_str(), nullptr);
		const std::wstring pkg = b + L"\\bot.bbcfbot", dir = b + L"\\unpacked";
		DeleteFolder(dir);
		const auto source = List(a);
		uint64_t folderBytes = 0, packedBytes = 0;
		std::wstring excluded;
		for (const auto& f : source)
		{
			folderBytes += f.second.first;
			if (f.second.second)
				packedBytes += f.second.first;
			else
				excluded += (excluded.empty() ? L"" : L" ") + f.first;
		}
		Stats ps, us;
		bool ok = Write(a, steam, ch, pkg, o, nullptr, &ps, error);
		const uint64_t size = FileSize(pkg);
		if (ok)
		{
			CreateDirectoryW(dir.c_str(), nullptr);
			ok = Extract(pkg, dir, o, nullptr, &us, error);
		}
		int same = 0, differ = 0;
		std::wstring bad;
		if (ok)
		{
			const auto unpacked = List(dir);
			for (const auto& f : source)
			{
				if (!f.second.second)
				{
					if (unpacked.count(f.first))
						++differ, bad += L" extra:" + f.first;
					continue;
				}
				FileInfo s, u;
				if (!unpacked.count(f.first) || !HashFile(a + L"\\" + f.first, s) || !HashFile(dir + L"\\" + f.first, u))
				{
					++differ, bad += L" missing:" + f.first;
					continue;
				}
				if (s.sha == u.sha && s.size == u.size && s.time == u.time)
					++same;
				else
					++differ, bad += L" differs:" + f.first + (s.time != u.time ? L"(time)" : L"");
			}
			for (const auto& f : unpacked)
				if (!source.count(f.first))
					++differ, bad += L" unknown:" + f.first;
		}
		// bot,files_same,files_differ,folder_MB,packed_files_MB,v1_MB,v2_MB,pack_s,unpack_s,pack_threads,unpack_threads,replays,stored,raw_MB,result,test_models_MB,excluded,problems
		printf("%S,%d,%d,%.2f,%.2f,%.2f,%.2f,%.1f,%.1f,%d,%d,%llu,%llu,%.0f,%s,%.2f,%S,%S\n", a.substr(a.find_last_of(L"\\/") + 1).c_str(), same, differ,
			folderBytes / 1048576.0, packedBytes / 1048576.0, Version1Size(source) / 1048576.0, size / 1048576.0, ps.seconds, us.seconds,
			ps.threads, us.threads, ps.segments, ps.segmentsStored, ps.rawBytes / 1048576.0,
			ok && !differ ? "IDENTICAL" : (ok ? "DIFFERENT" : ErrorName(error)), ps.testModelBytes / 1048576.0, excluded.c_str(), bad.c_str());
		if (!keep)
		{
			DeleteFolder(dir);
			DeleteFileW(pkg.c_str());
		}
		return ok && !differ ? 0 : 1;
	}
	return 2;
}
