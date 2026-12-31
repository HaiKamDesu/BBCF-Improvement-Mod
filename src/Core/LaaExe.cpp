#include "LaaExe.h"

#include "LaaExeFlag.h"
#include "LargeAddressAware.h"
#include "NvidiaProfileMirror.h"
#include "RuntimePlatform.h"
#include "Settings.h"
#include "Hooks/hooks_detours.h"
#include "logger.h"
#include "utils.h"

#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

// See LaaExe.h for why 4 GB mode sets the flag in BBCF.exe instead of keeping a copy.

namespace
{
	constexpr const wchar_t* kOldCopyName = L"BBCF_IM_4GB.exe";        // 4 GB mode before 9.0
	constexpr const wchar_t* kAsideName = L"BBCF.exe.bbcfim-old";      // the running exe, moved aside
	constexpr uintptr_t kWinMainCallRva = 0x003A5670;   // 0x007A5670: call WinMain, the CRT's only call
	constexpr uintptr_t kWinMainRva = 0x0004EB10;       // 0x0044EB10
	// A 4 GB start counts as a boot failure when it ends before showing a window within this long.
	// A start that hangs longer and is then killed is not blamed on 4 GB mode.
	constexpr DWORD kBootWindowMs = 60000;
	// No second restart within this long of the last one, whatever happens: a restart loop
	// (BBCF.exe put back by something between restarts) must end in a playable game.
	constexpr unsigned long long kRestartGuardSeconds = 60;

	bool g_restarting = false;
	std::wstring g_updater;   // started by OnProcessAttach for the restart

	std::wstring GameFile(const wchar_t* name)
	{
		return GetGameDirectoryW() + L"\\" + name;
	}

	// The stock process may never open DEBUG.txt (it restarts before the mod's init), so the
	// decisions go here. Small, appended, deleted when it grows past 64 KB.
	void LaaLog(const char* format, ...)
	{
		const std::wstring dir = GameFile(L"BBCF_IM");
		CreateDirectoryW(dir.c_str(), nullptr);
		const std::wstring path = dir + L"\\LargeAddressSpace.log";
		WIN32_FILE_ATTRIBUTE_DATA info = {};
		if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) && info.nFileSizeLow > 64 * 1024)
			DeleteFileW(path.c_str());
		FILE* file = nullptr;
		if (_wfopen_s(&file, path.c_str(), L"ab") != 0 || !file)
			return;
		SYSTEMTIME now = {};
		GetLocalTime(&now);
		fprintf(file, "[%04d-%02d-%02d %02d:%02d:%02d] [pid %lu] ", now.wYear, now.wMonth, now.wDay,
			now.wHour, now.wMinute, now.wSecond, GetCurrentProcessId());
		va_list args;
		va_start(args, format);
		vfprintf(file, format, args);
		va_end(args);
		fputs("\r\n", file);
		fclose(file);
	}

	// LargeAddressSpace from settings.ini, read directly: in DllMain the mod's settings are not
	// loaded yet. enum: -1 = not chosen (on by default, see ApplyDefault), 0 = off, 1 = on (same
	// order as SettingsIniWindow's options).
	int ReadSettingDirect()
	{
		return static_cast<int>(GetPrivateProfileIntW(L"Settings", L"LargeAddressSpace", -1, GameFile(L"settings.ini").c_str()));
	}

	void WriteSettingDirect(int value)
	{
		WritePrivateProfileStringW(L"Settings", L"LargeAddressSpace", std::to_wstring(value).c_str(), GameFile(L"settings.ini").c_str());
	}

	bool Is64BitWindows()
	{
		BOOL wow64 = FALSE;
		return IsWow64Process(GetCurrentProcess(), &wow64) && wow64;
	}

	// 4 GB mode is on by default since 9.0.1: the mod grew past what the game's 2 GB holds
	// comfortably. A player who never chose (LargeAddressSpace missing or -1: a new install, or
	// 9.0 with the question left unanswered) gets 1 here, so the start that reads it flags
	// BBCF.exe and restarts once, exactly like a player who said yes. A choice already made (0 or
	// 1, including the 0 a failed 4 GB start leaves behind) is never touched.
	//
	// Under Wine/Proton nothing changes: Proton already gives the game 4 GB without the flag, and
	// on plain Wine 4 GB mode keeps asking in-game (with its untested-there warning) as before.
	int ApplyDefault(int setting)
	{
		if (setting != -1 || IsWineOrProton())
			return setting;
		// A new install has no settings.ini yet: lay down the full template first, or the one key
		// written below would become the whole file and the template would never be written.
		if (GetFileAttributesW(GameFile(L"settings.ini").c_str()) == INVALID_FILE_ATTRIBUTES)
			Settings::writeEmbeddedConfigFiles();
		WriteSettingDirect(1);
		if (ReadSettingDirect() != 1)
		{
			LaaLog("4 GB mode is on by default, but settings.ini could not be written; staying as it is.");
			return setting;
		}
		LaaLog("4 GB mode was never chosen: on by default, LargeAddressSpace set to 1.");
		return 1;
	}

	bool IsWorker()
	{
		// A Replay AI worker copy of the game (dev tooling) runs whatever BBCF.exe is; it never
		// switches it or restarts.
		return GetEnvironmentVariableW(L"BBCF_IM_WORKER", nullptr, 0) > 0;
	}

	std::wstring RunningExePath()
	{
		wchar_t path[MAX_PATH + 1] = {};
		const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
		return (length == 0 || length > MAX_PATH) ? std::wstring() : std::wstring(path, length);
	}

	// The exe on disk is the build that is running (a game update in between would make it
	// another build; that one is GameBuildGuard's business at its own start).
	bool DiskExeIsRunningBuild()
	{
		const BYTE* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const auto* running = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		std::vector<BYTE> head;
		if (!LaaExeFlag::ReadFileBytes(RunningExePath(), head, 4096, true))
			return false;
		const IMAGE_NT_HEADERS32* disk = LaaExeFlag::Headers(head);
		return disk && disk->FileHeader.TimeDateStamp == running->FileHeader.TimeDateStamp &&
			disk->OptionalHeader.SizeOfImage == running->OptionalHeader.SizeOfImage;
	}

	bool SetExeFlag(bool flagged)
	{
		if (!DiskExeIsRunningBuild())
		{
			LaaLog("BBCF.exe on disk is not the build that is running; not changing it.");
			return false;
		}
		std::string error;
		if (!LaaExeFlag::Set(RunningExePath(), flagged, kAsideName, error))
		{
			LaaLog("Could not %s the 4 GB flag in BBCF.exe: %s.", flagged ? "set" : "clear", error.c_str());
			return false;
		}
		LaaLog("BBCF.exe: 4 GB flag %s.", flagged ? "set" : "cleared");
		return true;
	}

	// ---- moving on from the copy (versions before 9.0) ----

	void DeleteRegistryValue(const wchar_t* subkey, const std::wstring& name)
	{
		HKEY key = nullptr;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
			return;
		if (RegDeleteValueW(key, name.c_str()) == ERROR_SUCCESS)
			LaaLog("Removed the registry value the old 4 GB copy had in HKCU\\%ls.", subkey);
		RegCloseKey(key);
	}

	std::wstring NvidiaCleanupMarker()
	{
		return GameFile(L"BBCF_IM\\LaaNvidiaCleanup.txt");
	}

	// Leftovers of earlier starts: the exe moved aside last time (running then, free now), and
	// BBCF_IM_4GB.exe with what 4 GB mode copied for it. Every start, so a file that was still
	// in use goes the next time.
	void RemoveLeftovers()
	{
		WIN32_FIND_DATAW data;
		const std::wstring pattern = GameFile(kAsideName) + L"*";
		HANDLE find = FindFirstFileW(pattern.c_str(), &data);
		if (find != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					DeleteFileW(GameFile(data.cFileName).c_str());
			} while (FindNextFileW(find, &data));
			FindClose(find);
		}
		DeleteFileW(GameFile(L"BBCF.exe.bbcfim-tmp").c_str());

		const std::wstring copy = GameFile(kOldCopyName);
		if (GetFileAttributesW(copy.c_str()) == INVALID_FILE_ATTRIBUTES)
			return;
		if (DeleteFileW(copy.c_str()))
			LaaLog("Deleted %ls: 4 GB mode now sets the flag in BBCF.exe itself.", kOldCopyName);
		else
			LaaLog("Could not delete %ls yet (Windows error %lu); trying again next start.", kOldCopyName, GetLastError());
		DeleteFileW((copy + L".tmp").c_str());
		// The GPU preference and compatibility settings mirrored onto the copy, named after its path.
		DeleteRegistryValue(L"Software\\Microsoft\\DirectX\\UserGpuPreferences", copy);
		DeleteRegistryValue(L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers", copy);
		// Its NVIDIA profile entry goes in LogSummary, which a start that restarts never reaches:
		// a marker carries it to the next start that runs the game.
		HANDLE marker = CreateFileW(NvidiaCleanupMarker().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (marker != INVALID_HANDLE_VALUE)
			CloseHandle(marker);
	}

	// ---- boot check ----
	//
	// A 4 GB start that dies before its window shows would die again every start. A marker file
	// is written when a 4 GB start begins and deleted once its window shows (or after a minute
	// without one: a hang is not blamed). Found at the next 4 GB start: that one died early.

	std::wstring BootMarker()
	{
		return GameFile(L"BBCF_IM\\LaaBoot.txt");
	}

	BOOL CALLBACK FindOwnVisibleWindow(HWND hwnd, LPARAM param)
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd))
		{
			*reinterpret_cast<bool*>(param) = true;
			return FALSE;
		}
		return TRUE;
	}

	DWORD WINAPI WatchBootWindow(LPVOID)
	{
		const DWORD start = GetTickCount();
		bool shown = false;
		while (!shown && GetTickCount() - start < kBootWindowMs)
		{
			Sleep(250);
			EnumWindows(&FindOwnVisibleWindow, reinterpret_cast<LPARAM>(&shown));
		}
		DeleteFileW(BootMarker().c_str());
		return 0;
	}

	// A test copy (dev builds: a TestLink copy that runs hidden, or a headless run asked for in
	// automation.flag) never shows a window, and test scripts kill it at any moment, before the
	// minute is up as often as not: the boot check would read that as 4 GB mode failing and turn
	// it off in the copy (LargeAddressSpace=0, the stock BBCF.exe written back), and every run
	// after it would load a cut-down bot. Test copies skip the check.
	bool IsTestCopy()
	{
		if (TestCopyHidden())
			return true;
#ifdef BBCF_DEV_TOOLS
		FILE* f = nullptr;
		if (_wfopen_s(&f, GameFile(L"BBCF_IM\\automation.flag").c_str(), L"rb") == 0 && f)
		{
			char text[256] = {};
			fread(text, 1, sizeof(text) - 1, f);
			fclose(f);
			if (_atoi64(text) > (long long)time(nullptr) && strstr(text, "headless=1") != nullptr)
				return true;
		}
#endif
		return false;
	}

	void StartBootCheck()
	{
		CreateDirectoryW(GameFile(L"BBCF_IM").c_str(), nullptr);
		HANDLE file = CreateFileW(BootMarker().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file != INVALID_HANDLE_VALUE)
			CloseHandle(file);
		if (HANDLE thread = CreateThread(nullptr, 0, &WatchBootWindow, nullptr, 0, nullptr))
			CloseHandle(thread);
	}

	// ---- restart ----

	std::wstring NewestUpdater()
	{
		const std::wstring candidates[] = { GameFile(L"BBCF_IM\\Updater\\BBCFIMUpdater.exe"), GameFile(L"BBCFIMUpdater.exe") };
		std::wstring best;
		ULARGE_INTEGER bestTime = {};
		for (const std::wstring& path : candidates)
		{
			WIN32_FILE_ATTRIBUTE_DATA info = {};
			if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info))
				continue;
			ULARGE_INTEGER t;
			t.LowPart = info.ftLastWriteTime.dwLowDateTime;
			t.HighPart = info.ftLastWriteTime.dwHighDateTime;
			if (best.empty() || t.QuadPart > bestTime.QuadPart)
			{
				best = path;
				bestTime = t;
			}
		}
		return best;
	}

	unsigned long long NowSeconds()
	{
		FILETIME ft = {};
		GetSystemTimeAsFileTime(&ft);
		return ((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000ull;
	}

	std::wstring RestartStamp()
	{
		return GameFile(L"BBCF_IM\\LaaRestart.txt");
	}

	bool RestartedRecently()
	{
		FILE* file = nullptr;
		if (_wfopen_s(&file, RestartStamp().c_str(), L"rb") != 0 || !file)
			return false;
		unsigned long long last = 0;
		const bool read = fscanf_s(file, "%llu", &last) == 1;
		fclose(file);
		const unsigned long long now = NowSeconds();
		return read && last <= now && now - last < kRestartGuardSeconds;
	}

	void StampRestart()
	{
		FILE* file = nullptr;
		if (_wfopen_s(&file, RestartStamp().c_str(), L"wb") != 0 || !file)
			return;
		fprintf(file, "%llu", NowSeconds());
		fclose(file);
	}

	// The game's WinMain in a restarting process: nothing to do, the updater starts the game
	// again through Steam once this process has exited.
	int __stdcall RestartWinMain(HINSTANCE, HINSTANCE, LPSTR, int)
	{
		return 0;
	}

	bool WinMainCallSiteMatches()
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		const uintptr_t site = base + kWinMainCallRva;
		return *reinterpret_cast<const BYTE*>(site) == 0xE8 &&
			site + 5 + *reinterpret_cast<const int32_t*>(site + 1) == base + kWinMainRva;
	}

	bool RetargetWinMainCall()
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		const uintptr_t site = base + kWinMainCallRva;
		DWORD oldProtect = 0;
		if (!VirtualProtect(reinterpret_cast<void*>(site), 5, PAGE_EXECUTE_READWRITE, &oldProtect))
			return false;
		*reinterpret_cast<volatile int32_t*>(site + 1) =
			static_cast<int32_t>(reinterpret_cast<uintptr_t>(&RestartWinMain) - (site + 5));
		VirtualProtect(reinterpret_cast<void*>(site), 5, oldProtect, &oldProtect);
		FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), 5);
		return true;
	}

	// Starts the updater, which waits for this process and starts the game again through Steam
	// (so Steam's overlay, playtime and recording follow the new process as usual).
	bool StartRelaunch(std::wstring& error)
	{
		const std::wstring updater = NewestUpdater();
		if (updater.empty())
		{
			error = L"BBCFIMUpdater.exe was not found";
			return false;
		}
		std::wstring command = L"\"" + updater + L"\" --relaunch-after " + std::to_wstring(GetCurrentProcessId()) +
			L" --exe \"" + RunningExePath() + L"\"";
		STARTUPINFOW si = {};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi = {};
		if (!CreateProcessW(updater.c_str(), &command[0], nullptr, nullptr, FALSE, 0, nullptr,
				GetGameDirectoryW().c_str(), &si, &pi))
		{
			error = L"the updater could not be started (Windows error " + std::to_wstring(GetLastError()) + L")";
			return false;
		}
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return true;
	}

	// From DllMain: this start ends at once and the game starts again, now reading BBCF.exe's new
	// header. False (and this process plays on as it is) when a restart cannot be arranged.
	bool RestartFromDllMain(const char* why)
	{
		if (RestartedRecently())
		{
			LaaLog("Not restarting (%s): the game already restarted for 4 GB mode within %llu s. Playing this start as it is.",
				why, kRestartGuardSeconds);
			return false;
		}
		if (!WinMainCallSiteMatches())
		{
			LaaLog("Not restarting (%s): WinMain's call site did not match. Playing this start as it is.", why);
			return false;
		}
		std::wstring error;
		if (!StartRelaunch(error))
		{
			LaaLog("Not restarting (%s): %ls. Playing this start as it is; the next start uses the new BBCF.exe.", why, error.c_str());
			return false;
		}
		StampRestart();
		RetargetWinMainCall();   // the site matched above
		LaaLog("Restarting the game through Steam: %s.", why);
		return true;
	}
}

namespace LaaExe
{
	bool OnProcessAttach()
	{
		if (IsWorker())
			return false;
		RemoveLeftovers();
		if (!Is64BitWindows())
			return false;

		int setting = ApplyDefault(ReadSettingDirect());
		if (LargeAddressAware::IsProcessLargeAddressAware())
		{
			const bool testCopy = IsTestCopy();
			if (setting == 1 && !testCopy && GetFileAttributesW(BootMarker().c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				// The last 4 GB start ended before its window showed. Back to the stock exe; the
				// setting tells the player why.
				WriteSettingDirect(0);
				setting = 0;
				LaaLog("The last 4 GB start ended before showing a window: LargeAddressSpace set to 0.");
			}
			DeleteFileW(BootMarker().c_str());
			if (setting == 0)
			{
				// Turned off in the Settings (or by the check above). -1 with a flagged exe (only
				// under Wine, see ApplyDefault) means it was flagged outside the mod: left alone.
				if (SetExeFlag(false) && RestartFromDllMain("4 GB mode turned off"))
				{
					g_restarting = true;
					return true;
				}
				return false;
			}
			if (testCopy)
				LaaLog("Test copy (hidden or headless): no boot check, 4 GB mode stays as it is.");
			else
				StartBootCheck();
			return false;
		}

		// The stock exe is running.
		if (setting != 1)
			return false;
		if (LargeAddressAware::IsLargeAddressSpaceFromPlatform())
		{
			// Proton already runs it with 4 GB (WINE_LARGE_ADDRESS_AWARE): flagging BBCF.exe and
			// restarting would change nothing but the file Steam verifies.
			LaaLog("4 GB mode is on and Wine/Proton already gives the game 4 GB: BBCF.exe left as it is.");
			return false;
		}
		// 4 GB mode is on but BBCF.exe has no flag: the first start after updating from the
		// version with the copy, after Steam's "Verify integrity of game files", or after a
		// failed write.
		if (!SetExeFlag(true))
		{
			LaaLog("Running the stock 2 GB game this time.");
			return false;
		}
		if (RestartFromDllMain("4 GB flag set in BBCF.exe"))
		{
			g_restarting = true;
			return true;
		}
		return false;
	}

	bool IsRestartingProcess()
	{
		return g_restarting;
	}

	void LogSummary()
	{
		if (GetFileAttributesW(NvidiaCleanupMarker().c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			ForceLog("[LAA] Old 4 GB copy removed; NVIDIA: %s.\n", NvidiaProfileMirror::Remove());
			DeleteFileW(NvidiaCleanupMarker().c_str());
		}

		if (LargeAddressAware::IsProcessLargeAddressAware())
		{
			ForceLog("[LAA] Running BBCF.exe with the 4 GB flag (LargeAddressSpace=%d).\n", Settings::settingsIni.largeAddressSpace);
			return;
		}
		if (LargeAddressAware::IsLargeAddressSpaceFromPlatform())
		{
			ForceLog("[LAA] Running with 4 GB given by Wine/Proton; BBCF.exe is not flagged and does not need to be "
				"(LargeAddressSpace=%d has no effect here).\n", Settings::settingsIni.largeAddressSpace);
			return;
		}
		ForceLog("[LAA] Running the stock 2 GB BBCF.exe (LargeAddressSpace=%d, 64-bit Windows=%d). "
			"See BBCF_IM\\LargeAddressSpace.log for 4 GB mode decisions.\n",
			Settings::settingsIni.largeAddressSpace, Is64BitWindows() ? 1 : 0);
	}

	bool IsPossible()
	{
		return Is64BitWindows();
	}

	bool ShouldAsk()
	{
		// Only under plain Wine: everywhere else a missing choice became 1 in OnProcessAttach
		// (ApplyDefault), and Proton already gives the game 4 GB.
		return Settings::settingsIni.largeAddressSpace == -1 && !LargeAddressAware::HasLargeAddressSpace() && Is64BitWindows() &&
			IsWineOrProton();
	}

	bool AcceptAndRestart(std::string& error)
	{
		if (!DiskExeIsRunningBuild())
		{
			error = "BBCF.exe on disk is not the build that is running";
			return false;
		}
		if (!LaaExeFlag::Set(RunningExePath(), true, kAsideName, error))
			return false;
		Settings::changeSetting("LargeAddressSpace", "1");
		Settings::settingsIni.largeAddressSpace = 1;
		LaaLog("Player accepted; 4 GB flag set in BBCF.exe.");

		std::wstring relaunchError;
		if (!StartRelaunch(relaunchError))
		{
			error = "4 GB mode is ready, but " + std::string(relaunchError.begin(), relaunchError.end()) +
				" to restart the game. Restart it yourself and it will start in 4 GB mode.";
			return false;
		}
		StampRestart();
		ForceLog("[LAA] Accepted 4 GB mode; closing so the updater can restart the game.\n");
		ExitProcess(0);
		return true;
	}
}
