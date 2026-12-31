#include "FileImport.h"

#include "Core/FileAssociations.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Core/utils.h"
#include "Audio/AudioDecode.h"
#include "Audio/JukeboxLibrary.h"
#include "Game/characters.h"
#include "Game/gamestates.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/BotFarm.h"
#include "Game/ReplayAi/BotPackage.h"
#include "Game/ReplayAi/BotRuntime.h"
#include "Game/ReplayFiles/ReplayFileManager.h"
#include "Game/ReplayFiles/ReplayLibrary.h"
#include "Game/ReplayFiles/ReplayLinks.h"
#include "Game/Playbacks/UnlimitedPlaybackManager.h"
#include "Game/ReplayTakeover/ReplayTakeoverFeatureFlags.h"
#include "Game/TasManager.h"
#include "Overlay/Window/MainMenu/MainMenuPages.h"
#include "Overlay/Window/ScrWindow.h"
#include "Network/TestLink.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Overlay/Widget/LabUi.h"
#include "Overlay/Window/MainWindow.h"
#include "Overlay/Window/ReplayAiWindow.h"
#include "Overlay/WindowManager.h"
#include "Palette/impl_format.h"
#include "Palette/PngPalette.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <shellapi.h>
#include <ShlObj.h>   // DROPFILES (the test drop)

#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace FileImport
{
namespace
{
	enum Kind
	{
		Kind_None,       // not a file the mod can import (shown with the reason)
		Kind_Palette,    // .cfpl / .hpl / a palette PNG
		Kind_Bot,        // .bbcfbot
		Kind_Jukebox,    // .bbcfim-jukebox / -music / -playlist
		Kind_Song,       // an audio file the Jukebox plays
		Kind_Lab,        // .bbcflab: replaces the training setup (backed up first)
		Kind_Playback,   // .playback: into the Unlimited Playback library, never a slot
		Kind_Library,    // .upl: replaces the Unlimited Playback library (backed up first)
		Kind_Tas,        // a TAS movie (.txt, dropped only): into the TAS editor, while it is open
		Kind_Replay,     // a replay (.dat, dropped only): into Save\Replay\archive
	};

	struct Item
	{
		std::wstring path;
		std::string name;        // the file name (UTF-8), for the list
		Kind kind = Kind_None;
		std::string detail;      // what it is, or why it cannot be imported
		bool checked = false;
		int character = -1;      // palettes: -1 = the file does not say (a picker in the list)
		bool needsCharacter = false;
		bool replaces = false;   // a bot that replaces one already installed
		bool owned = false;      // our copy of an opened file (Imports\taken): deleted once done with
		bool opened = false;     // came from a double-click / Open with, not a drop
		bool force = false;      // a playback / library made by another version: loaded anyway when ticked
	};

	struct Incoming
	{
		std::wstring path;
		bool owned = false;
	};

	// Size caps: a file far larger than its kind ever is is not read at all.
	constexpr ULONGLONG kMaxPalette = 16ull << 20;      // PNG pictures; .cfpl/.hpl are ~8 KB / 1 KB
	constexpr ULONGLONG kMaxBot = 4ull << 30;
	constexpr ULONGLONG kMaxJukebox = 4ull << 30;
	constexpr ULONGLONG kMaxSong = 1ull << 30;
	constexpr ULONGLONG kMaxLab = 256ull << 20;
	constexpr ULONGLONG kMaxPlayback = 64ull << 20;
	constexpr ULONGLONG kMaxLibrary = 1ull << 30;
	constexpr size_t kMaxFiles = 500;                    // one drop, folders included
	constexpr int kMaxDepth = 4;                         // folders inside a dropped folder

	// The WndProc fills this; the game thread takes it.
	std::mutex g_incomingMutex;
	std::vector<Incoming> g_incoming;

	// One batch at a time: read on a worker, then asked about.
	enum Stage { Stage_Idle, Stage_Reading, Stage_Asking };
	Stage g_stage = Stage_Idle;
	std::mutex g_readMutex;
	bool g_readDone = false;
	std::vector<Item> g_readItems;
	std::vector<Item> g_items;       // the batch on screen (game thread only)
	int g_readingCount = 0;
	bool g_readCancelled = false;   // Cancel while reading: the batch is dropped when the read ends
	bool g_promptUp = false;
	bool g_seenMenus = false;        // the game got past its boot screens once

	// Ghost Bots install one after another on their own worker.
	std::mutex g_botMutex;
	std::deque<Incoming> g_botQueue;
	std::vector<std::string> g_botResults;   // notifications for the game thread
	bool g_botRefresh = false;
	std::atomic<bool> g_botWorker{ false };

	// Jukebox files: its import shows a preview with choices, one file at a time.
	std::deque<std::wstring> g_jukeboxQueue;
	ULONGLONG g_jukeboxSince = 0;

	HWND g_acceptHwnd = nullptr;
	ULONGLONG g_lastAcceptCheck = 0;

	std::string Lower(std::string s)
	{
		for (char& c : s)
			c = (char)tolower((unsigned char)c);
		return s;
	}

	std::string ExtOf(const std::wstring& path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		const size_t dot = path.find_last_of(L'.');
		if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash))
			return "";
		return Lower(utf16_to_utf8(path.substr(dot + 1)));
	}

	std::wstring FileNameW(const std::wstring& path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		return slash == std::wstring::npos ? path : path.substr(slash + 1);
	}

	std::wstring ParentNameW(const std::wstring& path)
	{
		const size_t slash = path.find_last_of(L"\\/");
		if (slash == std::wstring::npos)
			return L"";
		const std::wstring dir = path.substr(0, slash);
		return FileNameW(dir);
	}

	bool IsPaletteExt(const std::string& e) { return e == "cfpl" || e == "hpl" || e == "png"; }
	bool IsJukeboxExt(const std::string& e) { return e == "bbcfim-jukebox" || e == "bbcfim-music" || e == "bbcfim-playlist"; }
	// What a dropped folder is searched for. (TAS movies and replays only count dropped by
	// themselves: a folder holds plenty of .txt and .dat files that are neither.)
	bool IsKnownExt(const std::string& e)
	{
		return IsPaletteExt(e) || e == "bbcfbot" || IsJukeboxExt(e) || AudioDecode::IsSupportedExtension(e) ||
			e == "bbcflab" || e == "playback" || e == "upl";
	}

	bool ReadHead(const std::wstring& path, void* out, DWORD size, ULONGLONG* fileSize)
	{
		HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER s = {};
		GetFileSizeEx(f, &s);
		if (fileSize)
			*fileSize = (ULONGLONG)s.QuadPart;
		DWORD read = 0;
		const bool ok = size == 0 || (ReadFile(f, out, size, &read, nullptr) && read == size);
		CloseHandle(f);
		return ok;
	}

	// A character named by the folder a palette sits in, or by the start of its file name
	// ("Ragna_red.hpl"): palette packs are shared as one folder per character.
	int GuessCharacter(const std::wstring& path)
	{
		const std::string folder = Lower(utf16_to_utf8(ParentNameW(path)));
		const std::string file = Lower(utf16_to_utf8(FileNameW(path)));
		for (int c = 0; c < getCharactersCount(); ++c)
		{
			const std::string name = Lower(getCharacterNameByIndexA(c));
			if (name.empty())
				continue;
			if (folder == name)
				return c;
			if (file.size() > name.size() && file.compare(0, name.size(), name) == 0 &&
				(file[name.size()] == '_' || file[name.size()] == ' ' || file[name.size()] == '-'))
				return c;
		}
		return -1;
	}

	void Reject(Item& item, const std::string& why)
	{
		item.kind = Kind_None;
		item.detail = why;
		item.checked = false;
	}

	// A training file is text in sections ("[loop]", "[0]"...). Its reader takes anything and
	// keeps what it understands, so random bytes "loaded" as an empty setup: the start is checked
	// here instead (no NUL bytes, a section line somewhere in the first 4 KB).
	bool LooksLikeTrainingFile(const std::wstring& path, ULONGLONG size)
	{
		char head[4096] = {};
		const DWORD n = (DWORD)(std::min)((ULONGLONG)sizeof(head), size);
		if (!ReadHead(path, head, n, nullptr) || memchr(head, 0, n))
			return false;
		for (DWORD i = 0; i < n; ++i)
			if (head[i] == '[' && (i == 0 || head[i - 1] == '\n'))
				return true;
		return false;
	}

	// Worker: what one file is, checked by its contents (never by its name alone).
	Item Classify(const std::wstring& path)
	{
		Item item;
		item.path = path;
		item.name = utf16_to_utf8(FileNameW(path));
		const std::string ext = ExtOf(path);
		ULONGLONG size = 0;
		if (!ReadHead(path, nullptr, 0, &size))
		{
			Reject(item, L("The file could not be opened."));
			return item;
		}
		if (ext == "cfpl")
		{
			IMPL_header_t header;
			if (size != sizeof(IMPL_t) || !ReadHead(path, &header, sizeof(header), nullptr) ||
				strncmp(header.fileSig, IMPL_FILESIG, sizeof(header.fileSig)) != 0 || header.dataLen != sizeof(IMPL_data_t))
				Reject(item, L("Not a palette file this version knows."));
			else if (isCharacterIndexOutOfBound(header.charIndex))
				Reject(item, L("The palette is for a character this version does not know."));
			else
			{
				item.kind = Kind_Palette;
				item.character = header.charIndex;
				item.checked = true;
			}
		}
		else if (ext == "hpl")
		{
			char magic[4] = {};
			if (size < 1024 + 32 || size > (64 << 10) || !ReadHead(path, magic, 4, nullptr) || memcmp(magic, "HPAL", 4) != 0)
				Reject(item, L("Not a palette file this version knows."));
			else
			{
				item.kind = Kind_Palette;
				item.needsCharacter = true;
				item.character = GuessCharacter(path);
				item.checked = item.character >= 0;
			}
		}
		else if (ext == "png")
		{
			PngPalette::Imported probe;
			std::string error;
			if (size > kMaxPalette || !PngPalette::ReadPaletteFileEx(utf16_to_utf8(path), probe, error))
				Reject(item, L("This picture is not a palette."));
			else if (probe.paletteFile > 0)
				Reject(item, L("This is one effect page of a palette, not a whole palette: use Import page in the palette editor."));
			else if (probe.charIndex >= 0 && !isCharacterIndexOutOfBound(probe.charIndex))
			{
				item.kind = Kind_Palette;
				item.character = probe.charIndex;
				item.checked = true;
			}
			else
			{
				// an indexed picture from another tool: maybe a palette; the player says for whom
				item.kind = Kind_Palette;
				item.needsCharacter = true;
				item.character = GuessCharacter(path);
				item.checked = item.character >= 0;
			}
		}
		else if (ext == "bbcfbot")
		{
			BotPackage::Info info;
			std::string error;
			if (size > kMaxBot)
				Reject(item, L("The file is too large."));
			else if (!BotPackage::Inspect(utf16_to_utf8(path), info, error))
				Reject(item, error);
			else
			{
				item.kind = Kind_Bot;
				item.character = info.character;
				item.replaces = info.exists;
				item.checked = !info.exists;   // replacing a bot you have is opted into
				item.detail = info.name;
			}
		}
		else if (IsJukeboxExt(ext))
		{
			if (size > kMaxJukebox)
				Reject(item, L("The file is too large."));
			else
			{
				item.kind = Kind_Jukebox;
				item.checked = true;
			}
		}
		else if (ext == "bbcflab" || ext == "playback" || ext == "upl")
		{
			const Kind kind = ext == "bbcflab" ? Kind_Lab : ext == "playback" ? Kind_Playback : Kind_Library;
			const ULONGLONG cap = kind == Kind_Lab ? kMaxLab : kind == Kind_Playback ? kMaxPlayback : kMaxLibrary;
			if (size > cap)
				Reject(item, L("The file is too large."));
			else if (size == 0)
				Reject(item, L("The file is empty."));
			else if (kind == Kind_Lab && !LooksLikeTrainingFile(path, size))
				Reject(item, L("Not a training file."));
			else
			{
				item.kind = kind;
				// the two that replace what you have are opted into; the version check is on the game thread
				item.checked = kind == Kind_Playback;
			}
		}
		else if (ext == "urt")
		{
#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
			Reject(item, L("Load replay takeover profiles from the replay takeover window."));
#else
			Reject(item, L("Replay takeover profiles are not used by this version."));
#endif
		}
		else if (ext == "txt")
		{
			// only a TAS movie: its first line says so
			char head[24] = {};
			const bool read = size >= 18 && ReadHead(path, head, (DWORD)(std::min)((ULONGLONG)sizeof(head) - 1, size), nullptr);
			if (read && (strncmp(head, "BBCF_TAS_MOVIE_V1", 17) == 0 || strncmp(head, "BBCF_TAS_MOVIE_V2", 17) == 0) && size < (64ull << 20))
			{
				item.kind = Kind_Tas;
				item.checked = true;
			}
			else
				Reject(item, L("Not a file the mod can import."));
		}
		else if (ext == "dat")
		{
			ReplayLibrary::Item replay;
			if (size != REPLAY_FILE_SIZE || !ReplayLibrary::ReadFileItem(path, replay))
				Reject(item, L("Not a replay file."));
			else
			{
				item.kind = Kind_Replay;
				item.checked = true;
				auto side = [&](int s) {
					return (replay.name[s].empty() ? std::string("?") : replay.name[s]) + " (" +
						(replay.character[s] >= 0 ? getCharacterNameByIndexA(replay.character[s]) : std::string("?")) + ")";
				};
				item.detail = side(0) + " vs " + side(1);
			}
		}
		else if (AudioDecode::IsSupportedExtension(ext))
		{
			if (size > kMaxSong)
				Reject(item, L("The file is too large."));
			else
			{
				item.kind = Kind_Song;
				item.checked = true;
			}
		}
		else
			Reject(item, L("Not a file the mod can import."));
		return item;
	}

	// Worker: a folder's files the mod knows (others are left out without a word).
	void Expand(const std::wstring& folder, int depth, std::vector<std::wstring>& out)
	{
		if (depth > kMaxDepth || out.size() >= kMaxFiles)
			return;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return;
		std::vector<std::wstring> files, dirs;
		do
		{
			const std::wstring name = fd.cFileName;
			if (name == L"." || name == L"..")
				continue;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
				continue;
			const std::wstring full = folder + L"\\" + name;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				dirs.push_back(full);
			else if (IsKnownExt(ExtOf(full)))
				files.push_back(full);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		std::sort(files.begin(), files.end());
		std::sort(dirs.begin(), dirs.end());
		for (const std::wstring& f : files)
			if (out.size() < kMaxFiles)
				out.push_back(f);
		for (const std::wstring& d : dirs)
			Expand(d, depth + 1, out);
	}

	std::wstring ImportsDir();
	std::wstring TakenDir();
	void DeleteOwned(const std::wstring& path);

	// The training file, playback, library and TAS readers open paths with the ANSI API, so a
	// path with letters outside it (Japanese, accented ones on some systems) read as "could not
	// be read". Such a file is read from a copy in Imports\taken whose name has every non-ASCII
	// letter turned into '_'; the list still shows the real name.
	void StageAsciiCopy(Item& item, int n)
	{
		if (std::all_of(item.path.begin(), item.path.end(), [](wchar_t c) { return c < 0x80; }))
			return;
		std::wstring name = FileNameW(item.path);
		for (wchar_t& c : name)
			if (c >= 0x80)
				c = L'_';
		CreateDirectoryW(ImportsDir().c_str(), nullptr);
		CreateDirectoryW(TakenDir().c_str(), nullptr);
		wchar_t box[64] = {};
		swprintf_s(box, L"\\ascii-%llu-%d", GetTickCount64(), n);
		const std::wstring folder = TakenDir() + box, copy = folder + L"\\" + name;
		if (!CreateDirectoryW(folder.c_str(), nullptr) || !CopyFileW(item.path.c_str(), copy.c_str(), FALSE))
		{
			RemoveDirectoryW(folder.c_str());
			LOG(1, "[FileImport] %s: no ASCII-named copy could be made (%lu)\n", item.name.c_str(), GetLastError());
			return;
		}
		SetFileAttributesW(copy.c_str(), FILE_ATTRIBUTE_NORMAL);
		if (item.owned)
			DeleteOwned(item.path);
		item.path = copy;
		item.owned = true;
	}

	void ReadBatch(std::vector<Incoming> paths)
	{
		std::vector<Incoming> files;
		for (const Incoming& p : paths)
		{
			const DWORD attr = GetFileAttributesW(p.path.c_str());
			if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
			{
				std::vector<std::wstring> found;
				Expand(p.path, 0, found);
				for (const std::wstring& f : found)
					if (files.size() < kMaxFiles)
						files.push_back({ f, false });
			}
			else if (files.size() < kMaxFiles)
				files.push_back(p);
		}
		std::vector<Item> items;
		std::set<std::wstring> seen;
		for (const Incoming& f : files)
		{
			std::wstring key = f.path;
			std::transform(key.begin(), key.end(), key.begin(), ::towlower);
			if (!seen.insert(key).second)
				continue;
			Item item = Classify(f.path);
			item.owned = item.opened = f.owned;
			if (item.kind == Kind_Lab || item.kind == Kind_Playback || item.kind == Kind_Library || item.kind == Kind_Tas)
				StageAsciiCopy(item, (int)items.size());
			items.push_back(std::move(item));
		}
		std::lock_guard<std::mutex> lock(g_readMutex);
		g_readItems = std::move(items);
		g_readDone = true;
	}

	void Notify(const std::string& text)
	{
		if (g_notificationBar)
			g_notificationBar->AddNotification("%s", text.c_str());
	}

	// Online from character select to the victory screen: no question and no heavy work there.
	// Character select counts (its timer runs, and a modal over it eats the input), and so does
	// a room's match flow even if the game mode byte is not Online yet. The room lobby does
	// not: a question already up there just hides the moment character select starts, and
	// comes back after the match.
	bool OnlineMatchFlow(int mode, int state, bool inRoom)
	{
		const bool flow = state == GameState_CharacterSelectionScreen || state == GameState_VersusScreen || state == GameState_InMatch ||
			(state >= GameState_VictoryScreen && state <= GameState_VictoryScreen2);
		return flow && (mode == GameMode_Online || inRoom);
	}

	int g_fakeOnline = 0;        // dev: import.fakeonline 1 = treat the mode as Online (test copies cannot go online)
	bool g_loggedWait = false;   // the wait for an online match was logged

	bool InOnlineMatchFlow()
	{
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState)
			return false;
		const bool inRoom = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
		return OnlineMatchFlow(g_fakeOnline ? (int)GameMode_Online : *g_gameVals.pGameMode, *g_gameVals.pGameState, inRoom);
	}

	bool Enabled()
	{
		return Settings::settingsIni.importDroppedFiles && !BotFarm::IsWorker();
	}

	// Whether the question may come up (and imports run) now.
	bool Ready()
	{
		if (!Enabled() || !WindowManager::GetInstance().IsInitialized() || !g_seenMenus)
			return false;
		return !InOnlineMatchFlow() && !BotBuilder::Busy() && !ReplayLinks::PromptOpen();
	}

	template <class T>
	T* GetWindow(WindowType_ type)
	{
		WindowContainer* c = WindowManager::GetInstance().GetWindowContainer();
		return c ? c->GetWindow<T>(type) : nullptr;
	}

	// Our copy of an opened file (Imports\taken\<id>\<name>): the file and its folder.
	void DeleteOwned(const std::wstring& path)
	{
		DeleteFileW(path.c_str());
		const size_t slash = path.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
			RemoveDirectoryW(path.substr(0, slash).c_str());
	}

	// ---- double-click / Open with ----
	// BBCFIM_Link.exe --import copies an opened file into BBCF_IM\Imports\pending\<id>\<name>
	// (BBCFIMUpdater.cpp) and sets this event, or starts the game. A thread sleeps on it; the game
	// thread reads one flag. Picked-up files move to Imports\taken until they are imported.
	const wchar_t* const kImportEvent = L"Local\\BBCFIM_FileImport";
	constexpr ULONGLONG kPendingLifeMs = 60ull * 60 * 1000;   // an opened file waits an hour at most
	std::atomic<bool> g_pendingReady{ true };   // true once at start: files opened while the game was closed
	std::atomic<bool> g_threadsStarted{ false };
	std::atomic<bool> g_registerBusy{ false };
	int g_registeredFor = -1;                    // the setting value the registration last followed
	bool g_takenCleaned = false;

	std::wstring ImportsDir() { return GamePathW(L"BBCF_IM\\Imports"); }
	std::wstring PendingDir() { return ImportsDir() + L"\\pending"; }
	std::wstring TakenDir() { return ImportsDir() + L"\\taken"; }

	bool IsWine()
	{
		const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		return ntdll && GetProcAddress(ntdll, "wine_get_version");
	}

	// The opened files waiting: one folder each, holding the file (none while it is still copied).
	std::vector<std::wstring> PendingFolders()
	{
		std::vector<std::wstring> out;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((PendingDir() + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return out;
		do
			if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.')
				out.push_back(fd.cFileName);
		while (FindNextFileW(h, &fd));
		FindClose(h);
		std::sort(out.begin(), out.end());   // their names start with the time they came
		return out;
	}

	void WaitForOpened()
	{
		if (IsWine())
		{
			// nothing outside the Wine session can set the event: the folder is looked at instead
			for (;;)
			{
				if (!PendingFolders().empty())
					g_pendingReady = true;
				Sleep(1000);
			}
		}
		HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, kImportEvent);   // auto-reset; the link program opens it
		// The event's name is the same for every install, and an auto-reset event wakes only
		// one waiter: with a second copy of the game running (another install, a test copy)
		// the wake-up can land in that one, and the file would sit in pending until the next
		// start. So the folder is also looked at every 2 s (one FindFirstFile, on this thread).
		for (;;)
		{
			const DWORD r = ev ? WaitForSingleObject(ev, 2000) : (Sleep(2000), WAIT_TIMEOUT);
			if (r == WAIT_OBJECT_0 || (r == WAIT_TIMEOUT && !PendingFolders().empty()))
				g_pendingReady = true;
			else if (r != WAIT_TIMEOUT)
				break;
		}
		if (ev)
			CloseHandle(ev);
	}

	void DeleteTreeSimple(const std::wstring& folder)
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::wstring name = fd.cFileName;
				if (name == L"." || name == L"..")
					continue;
				const std::wstring full = folder + L"\\" + name;
				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
					DeleteTreeSimple(full);
				else
					DeleteFileW(full.c_str());
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		RemoveDirectoryW(folder.c_str());
	}

	// Game thread: the opened files go into the queue, as if dropped. Each folder is moved to
	// Imports\taken first, so it is never picked up twice.
	void TakePending()
	{
		const std::vector<std::wstring> folders = PendingFolders();
		if (folders.empty())
			return;
		CreateDirectoryW(TakenDir().c_str(), nullptr);
		FILETIME nowFt;
		GetSystemTimeAsFileTime(&nowFt);
		const ULONGLONG now = ((ULONGLONG)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
		std::vector<Incoming> taken;
		for (const std::wstring& id : folders)
		{
			const std::wstring from = PendingDir() + L"\\" + id;
			WIN32_FIND_DATAW fd;
			HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
			std::wstring file;
			bool partial = false;
			ULONGLONG written = 0;
			if (h != INVALID_HANDLE_VALUE)
			{
				do
				{
					if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
						continue;
					const std::wstring name = fd.cFileName;
					if (name.size() > 5 && _wcsicmp(name.c_str() + name.size() - 5, L".part") == 0)
						partial = true;
					else
					{
						file = name;
						written = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
					}
				} while (FindNextFileW(h, &fd));
				FindClose(h);
			}
			if (partial)
				continue;   // still being copied: the link program sets the event again when done
			// A file left from long ago (the game did not start then) is dropped, not asked about now.
			// (Its write time is the original's: the age is the folder's, which the copy created.)
			WIN32_FILE_ATTRIBUTE_DATA attr = {};
			ULONGLONG created = written;
			if (GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &attr))
				created = ((ULONGLONG)attr.ftCreationTime.dwHighDateTime << 32) | attr.ftCreationTime.dwLowDateTime;
			const ULONGLONG ageMs = now > created ? (now - created) / 10000 : 0;
			if (file.empty() && ageMs < 60000)
				continue;   // just made by the link program, the copy not started yet (the folder is now looked at every 2 s)
			if (file.empty() || ageMs > kPendingLifeMs)
			{
				LOG(1, "[FileImport] opened file %S %s: removed\n", id.c_str(), file.empty() ? "is empty" : "is too old");
				DeleteTreeSimple(from);
				continue;
			}
			const std::wstring to = TakenDir() + L"\\" + id;
			if (!MoveFileExW(from.c_str(), to.c_str(), 0))
			{
				LOG(1, "[FileImport] opened file %S could not be taken (%lu)\n", id.c_str(), GetLastError());
				continue;
			}
			taken.push_back({ to + L"\\" + file, true });
		}
		if (taken.empty())
			return;
		LOG(1, "[FileImport] %d opened file(s) taken from Imports\\pending\n", (int)taken.size());
		std::lock_guard<std::mutex> lock(g_incomingMutex);
		g_incoming.insert(g_incoming.end(), taken.begin(), taken.end());
	}


	// ---- Linux (Wine/Proton) double-click ----
	// The Windows registration would only land in the Wine prefix, which no Linux file manager
	// reads. So under Wine the mod writes, in the player's Linux home (Wine sees it under \\?\unix):
	// - ~/.local/share/mime/packages/bbcfim.xml: the mime types of the mod's extensions (.hpl is
	//   left alone: other tools use it). Desktops compile that folder with update-mime-database,
	//   which the mod cannot run from inside Wine; until it runs, the same globs are also added to
	//   ~/.local/share/mime/globs2 when there is no compiled mime.cache there to shadow it;
	// - ~/.local/share/applications/bbcfim-import.desktop, the handler, made the default for those
	//   types in ~/.config/mimeapps.list (only where nothing else is the default);
	// - BBCF_IM/bbcfim-import.sh, which the handler runs: it checks each file's extension and size,
	//   copies it into BBCF_IM/Imports/pending/<id>/ (as BBCFIM_Link.exe does on Windows) and starts
	//   the game through Steam when it is not running. The game looks at that folder every second.
	struct LinuxType { const char* mime; const char* comment; const char* glob; };
	const LinuxType kLinuxTypes[] = {
		{ "application/x-bbcfim-palette", "BBCF Improvement Mod palette", "*.cfpl" },
		{ "application/x-bbcfim-ghostbot", "BBCF Improvement Mod Ghost Bot", "*.bbcfbot" },
		{ "application/x-bbcfim-jukebox", "BBCF Improvement Mod Jukebox file", "*.bbcfim-jukebox" },
		{ "application/x-bbcfim-jukebox", "BBCF Improvement Mod Jukebox file", "*.bbcfim-music" },
		{ "application/x-bbcfim-jukebox", "BBCF Improvement Mod Jukebox file", "*.bbcfim-playlist" },
		{ "application/x-bbcfim-training", "BBCF Improvement Mod training file", "*.bbcflab" },
		{ "application/x-bbcfim-playback", "BBCF Improvement Mod playback", "*.playback" },
		{ "application/x-bbcfim-playback-library", "BBCF Improvement Mod playback library", "*.upl" },
	};
	const char* const kGlobsTag = "# bbcfim";   // marks our lines in globs2 (a comment line before them)

	std::string LinuxHome()
	{
		typedef char* (__cdecl* WineUnixName)(LPCWSTR);
		const auto toUnix = reinterpret_cast<WineUnixName>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name"));
		auto unixOf = [&](const std::wstring& dos) -> std::string {
			if (!toUnix)
				return {};
			char* u = toUnix(dos.c_str());
			if (!u)
				return {};
			std::string out = u;
			HeapFree(GetProcessHeap(), 0, u);
			return out;
		};
		char buf[1024] = {};
		if (GetEnvironmentVariableA("HOME", buf, sizeof(buf)) && buf[0] == '/')
			return buf;
		wchar_t wbuf[1024] = {};
		if (!GetEnvironmentVariableW(L"WINEHOMEDIR", wbuf, 1024))
			return {};
		std::wstring w = wbuf;
		if (w.compare(0, 4, L"\\??\\") == 0)
			w = w.substr(4);
		return unixOf(w);
	}

	std::string LinuxModDir()
	{
		typedef char* (__cdecl* WineUnixName)(LPCWSTR);
		const auto toUnix = reinterpret_cast<WineUnixName>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name"));
		if (!toUnix)
			return {};
		char* u = toUnix(GamePathW(L"BBCF_IM").c_str());
		if (!u)
			return {};
		std::string out = u;
		HeapFree(GetProcessHeap(), 0, u);
		return out;
	}

	std::wstring HostPath(const std::string& unixPath)
	{
		std::wstring w = L"\\\\?\\unix" + utf8_to_utf16(unixPath);
		for (wchar_t& c : w)
			if (c == L'/')
				c = L'\\';
		return w;
	}

	bool ReadText(const std::wstring& path, std::string& out)
	{
		out.clear();
		HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER size = {};
		bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (4 << 20);
		if (ok && size.QuadPart > 0)
		{
			out.resize((size_t)size.QuadPart);
			DWORD read = 0;
			ok = ReadFile(f, &out[0], (DWORD)out.size(), &read, nullptr) && read == out.size();
		}
		CloseHandle(f);
		return ok;
	}

	bool WriteText(const std::wstring& path, const std::string& text)
	{
		const std::wstring part = path + L".part";
		HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		DWORD written = 0;
		const bool ok = WriteFile(f, text.data(), (DWORD)text.size(), &written, nullptr) && written == text.size();
		CloseHandle(f);
		if (!ok || !MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(part.c_str());
			return false;
		}
		return true;
	}

	void MakeDirs(const std::string& home, const char* const* parts, int count)
	{
		std::string p = home;
		for (int i = 0; i < count; ++i)
		{
			p += std::string("/") + parts[i];
			CreateDirectoryW(HostPath(p).c_str(), nullptr);
		}
	}

	// The handler script: plain POSIX sh. Its only input is the file paths; the mod's folder is
	// fixed in it (checked below to need no quoting).
	std::string ImportScript(const std::string& modDir)
	{
		return
			"#!/bin/sh\n"
			"# Written by the BBCF Improvement Mod: hands double-clicked mod files to the game.\n"
			"mod=\"" + modDir + "\"\n"
			"for f in \"$@\"; do\n"
			"  [ -f \"$f\" ] || continue\n"
			"  name=$(basename -- \"$f\")\n"
			"  lower=$(printf '%s' \"$name\" | tr 'A-Z' 'a-z')\n"
			"  case \"$lower\" in\n"
			"    *.cfpl) max=1048576 ;;\n"
			"    *.bbcfbot|*.bbcfim-jukebox|*.bbcfim-music|*.bbcfim-playlist) max=4294967296 ;;\n"
			"    *.bbcflab) max=268435456 ;;\n"
			"    *.playback) max=67108864 ;;\n"
			"    *.upl) max=1073741824 ;;\n"
			"    *) continue ;;\n"
			"  esac\n"
			"  size=$(wc -c < \"$f\" | tr -d ' ')\n"
			"  [ \"$size\" -gt 0 ] 2>/dev/null && [ \"$size\" -le \"$max\" ] || continue\n"
			"  box=\"$mod/Imports/pending/$(date +%s%N)-$$\"\n"
			"  mkdir -p \"$box\" && cp -- \"$f\" \"$box/$name.part\" && mv -f -- \"$box/$name.part\" \"$box/$name\" || rm -rf -- \"$box\"\n"
			"done\n"
			"# the game looks at the folder every second; started through Steam when it is not running\n"
			"if ! pgrep -f 'BBCF(_IM_4GB)?\\.exe' >/dev/null 2>&1; then\n"
			"  (steam steam://rungameid/586140 || xdg-open steam://rungameid/586140) >/dev/null 2>&1 &\n"
			"fi\n";
	}

	std::string MimeXml()
	{
		std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			"<!-- Written by the BBCF Improvement Mod: its file types. -->\n"
			"<mime-info xmlns=\"http://www.freedesktop.org/standards/shared-mime-info\">\n";
		std::string open;
		for (const LinuxType& t : kLinuxTypes)
		{
			if (open != t.mime)
			{
				if (!open.empty())
					xml += "  </mime-type>\n";
				xml += std::string("  <mime-type type=\"") + t.mime + "\">\n    <comment>" + t.comment + "</comment>\n";
				open = t.mime;
			}
			xml += std::string("    <glob pattern=\"") + t.glob + "\"/>\n";
		}
		return xml + "  </mime-type>\n</mime-info>\n";
	}

	std::string MimeList()
	{
		std::string list;
		std::set<std::string> seen;
		for (const LinuxType& t : kLinuxTypes)
			if (seen.insert(t.mime).second)
				list += std::string(t.mime) + ";";
		return list;
	}

	// Removes our lines from a text file (mimeapps.list defaults, globs2 entries).
	void RemoveLines(const std::wstring& file, const std::function<bool(const std::string&)>& ours)
	{
		std::string text;
		if (!ReadText(file, text) || text.empty())
			return;
		std::string out, line;
		size_t pos = 0;
		bool changed = false;
		while (pos < text.size())
		{
			size_t eol = text.find('\n', pos);
			if (eol == std::string::npos)
				eol = text.size();
			line = text.substr(pos, eol - pos);
			pos = eol + 1;
			if (ours(line))
				changed = true;
			else
				out += line + "\n";
		}
		if (changed)
			WriteText(file, out);
	}

	bool IsOurDefault(const std::string& line)
	{
		return line.find("=bbcfim-import.desktop") != std::string::npos && line.compare(0, 21, "application/x-bbcfim-") == 0;
	}

	bool IsOurGlob(const std::string& line)
	{
		return line == kGlobsTag || line.find(":application/x-bbcfim-") != std::string::npos;
	}

	void SyncLinux(bool on)
	{
		const std::string home = LinuxHome(), modDir = LinuxModDir();
		if (home.empty() || home[0] != '/' || modDir.empty() || modDir.find_first_of("'\"$`\\\n") != std::string::npos)
		{
			LOG(1, "[FileImport] Linux: no usable home (%s) or game folder (%s): file types not %s\n",
				home.c_str(), modDir.c_str(), on ? "registered" : "removed");
			return;
		}
		const std::string apps = home + "/.local/share/applications", mime = home + "/.local/share/mime";
		const std::wstring desktopFile = HostPath(apps + "/bbcfim-import.desktop");
		const std::wstring xmlFile = HostPath(mime + "/packages/bbcfim.xml");
		const std::wstring globs = HostPath(mime + "/globs2");
		const std::wstring mimeapps = HostPath(home + "/.config/mimeapps.list");
		const std::wstring script = GamePathW(L"BBCF_IM\\bbcfim-import.sh");
		if (!on)
		{
			DeleteFileW(desktopFile.c_str());
			DeleteFileW(xmlFile.c_str());
			DeleteFileW(script.c_str());
			RemoveLines(mimeapps, IsOurDefault);
			RemoveLines(globs, IsOurGlob);
			LOG(1, "[FileImport] Linux: file types removed\n");
			return;
		}
		const char* appParts[] = { ".local", "share", "applications" };
		const char* mimeParts[] = { ".local", "share", "mime", "packages" };
		const char* configParts[] = { ".config" };
		MakeDirs(home, appParts, 3);
		MakeDirs(home, mimeParts, 4);
		MakeDirs(home, configParts, 1);
		bool ok = WriteText(script, ImportScript(modDir));
		ok = ok && WriteText(desktopFile, "[Desktop Entry]\nType=Application\nName=BBCF Improvement Mod\n"
			"Comment=Import into BlazBlue Centralfiction\nNoDisplay=true\nMimeType=" + MimeList() +
			"\nExec=/bin/sh \"" + modDir + "/bbcfim-import.sh\" %F\n");
		ok = ok && WriteText(xmlFile, MimeXml());
		// Until the desktop compiles the packages folder: the globs, where nothing compiled shadows them.
		const bool compiled = GetFileAttributesW(HostPath(mime + "/mime.cache").c_str()) != INVALID_FILE_ATTRIBUTES;
		std::string text;
		ReadText(globs, text);
		if (ok && !compiled && text.find(":application/x-bbcfim-") == std::string::npos)
		{
			if (!text.empty() && text.back() != '\n')
				text += "\n";
			text += std::string(kGlobsTag) + "\n";
			for (const LinuxType& t : kLinuxTypes)
				text += std::string("50:") + t.mime + ":" + t.glob + "\n";
			ok = WriteText(globs, text);
		}
		// The handler as the default for its types, where nothing else is.
		ReadText(mimeapps, text);
		std::string add;
		std::set<std::string> seen;
		for (const LinuxType& t : kLinuxTypes)
			if (seen.insert(t.mime).second && text.find(std::string(t.mime) + "=") == std::string::npos)
				add += std::string(t.mime) + "=bbcfim-import.desktop\n";
		if (ok && !add.empty())
		{
			const size_t section = text.find("[Default Applications]");
			if (section == std::string::npos)
				text += (text.empty() || text.back() == '\n' ? "" : "\n") + std::string("[Default Applications]\n") + add;
			else
			{
				const size_t eol = text.find('\n', section);
				text.insert(eol == std::string::npos ? text.size() : eol + 1, add);
			}
			ok = WriteText(mimeapps, text);
		}
		LOG(1, "[FileImport] Linux: file types %s (%s/bbcfim-import.desktop, mime %s)\n", ok ? "registered" : "could not be registered",
			apps.c_str(), compiled ? "packages only: compiled on the next update-mime-database" : "packages + globs2");
	}

	// Worker: the file types follow the setting (on: registered to the link program; off: removed).
	void SyncRegistration(bool on)
	{
		if (IsWine())
			SyncLinux(on);
		else if (on)
		{
			bool changed = false;
			const std::wstring exe = GamePathW(L"BBCF_IM\\BBCFIM_Link.exe");
			const bool ok = FileAssociations::Register(exe, &changed);
			LOG(1, "[FileImport] file types %s%s (%S)\n", ok ? "registered" : "could not all be registered", changed ? "" : ", unchanged", exe.c_str());
		}
		else
		{
			const int removed = FileAssociations::Unregister();
			LOG(1, "[FileImport] file types unregistered (%d key(s)/value(s) removed)\n", removed);
		}
		g_registerBusy = false;
	}

	// Game thread, when a batch has been read: what needs the game's own state to judge.
	void CheckOnGameThread(std::vector<Item>& items)
	{
		UnlimitedPlaybackManager& upm = UnlimitedPlaybackManager::Instance();
		for (Item& it : items)
		{
			if (it.kind == Kind_Playback || it.kind == Kind_Library)
			{
				const CompatibilityManager::Result r = it.kind == Kind_Playback ? upm.ProbePlaybackCompatibility(utf16_to_utf8(it.path))
					: upm.ProbeProfileCompatibility(utf16_to_utf8(it.path));
				if (r.action == CompatibilityManager::Action_Reject || (r.action != CompatibilityManager::Action_Load && !r.canForce))
					Reject(it, r.reason.empty() ? L("Made by a version of the mod this one cannot read.") : r.reason);
				else if (r.action != CompatibilityManager::Action_Load)
				{
					// made by another version: asked about, like the window's own question
					it.force = true;
					it.checked = false;
					it.detail = FormatText(L("made by mod version %s (this is %s)").c_str(),
						CompatibilityManager::ToString(r.detected).c_str(), CompatibilityManager::ToString(r.current).c_str());
				}
			}
			else if (it.kind == Kind_Tas)
			{
				TasManager& tas = TasManager::Instance();
				if (it.opened || !tas.IsActive() || !tas.IsInTrainingMatch())
					Reject(it, L("TAS movie: open the TAS window in training mode, then drop it again."));
			}
			else if (it.kind == Kind_Replay && it.opened)
				Reject(it, L("Not a file the mod can import."));
		}
	}

	std::string Stamp()
	{
		SYSTEMTIME t;
		GetLocalTime(&t);
		char buf[32];
		sprintf_s(buf, "%04d-%02d-%02d %02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		return buf;
	}

	// ---- the imports themselves ----

	void BotWorker()
	{
		for (;;)
		{
			Incoming job;
			{
				std::lock_guard<std::mutex> lock(g_botMutex);
				if (g_botQueue.empty())
				{
					g_botWorker = false;
					return;
				}
				job = g_botQueue.front();
				g_botQueue.pop_front();
			}
			const std::wstring& path = job.path;
			BotPackage::Info info;
			std::string error;
			const bool ok = BotPackage::Import(utf16_to_utf8(path), info, error);
			if (job.owned)
				DeleteOwned(path);
			std::lock_guard<std::mutex> lock(g_botMutex);
			if (ok)
			{
				g_botResults.push_back(FormatText(L("Ghost Bot imported: %s's %s.").c_str(), info.name.c_str(), getCharacterNameByIndexA(info.character).c_str()));
				g_botRefresh = true;
			}
			else
				g_botResults.push_back(utf16_to_utf8(FileNameW(path)) + ": " + L("Could not import: ") + error);
			LOG(1, "[FileImport] bot %S: %s\n", path.c_str(), ok ? "imported" : error.c_str());
		}
	}

	// The kinds imported one by one, right here (all small, all on the game thread like their buttons).
	void RunOne(const Item& it)
	{
		const std::string path = utf16_to_utf8(it.path);
		switch (it.kind)
		{
		case Kind_Lab:
		{
			const std::string folder = GamePath("BBCF_IM/training_files");
			CreateDirectoryA(folder.c_str(), nullptr);
			const std::string backup = folder + "\\before import " + Stamp() + ".bbcflab";
			std::string message;
			const bool ok = MainMenu::ImportTrainingFileWithBackup(GetWindow<ScrWindow>(WindowType_Scr), path, backup, message);
			Notify(ok ? FormatText(L("Training file loaded: %s. Your previous setup was saved as %s.").c_str(), it.name.c_str(), backup.c_str()) : message);
			break;
		}
		case Kind_Playback:
		{
			const bool ok = UnlimitedPlaybackManager::Instance().AddPlaybackFile(path, "", it.force);
			LOG(1, "[FileImport] playback %s: %s\n", it.name.c_str(), ok ? "added to the library" : "refused");
			Notify(ok ? FormatText(L("Playback added to the Unlimited Playback library: %s.").c_str(), it.name.c_str())
				: it.name + ": " + L("Could not import: ") + L("the playback could not be read."));
			break;
		}
		case Kind_Library:
		{
			UnlimitedPlaybackManager& upm = UnlimitedPlaybackManager::Instance();
			const std::string backup = upm.GetLibraryFolderPublic() + "\\before import " + Stamp() + ".upl";
			if (!upm.SaveProfile(backup))
			{
				Notify(it.name + ": " + L("Could not import: ") + L("your current library could not be saved first."));
				break;
			}
			const bool ok = upm.LoadProfile(path, it.force);
			LOG(1, "[FileImport] playback library %s: %s (backup %s)\n", it.name.c_str(), ok ? "loaded" : "refused", backup.c_str());
			Notify(ok ? FormatText(L("Playback library loaded: %s. Your previous library was saved as %s.").c_str(), it.name.c_str(), backup.c_str())
				: it.name + ": " + L("Could not import: ") + L("the library could not be read."));
			break;
		}
		case Kind_Tas:
		{
			TasManager& tas = TasManager::Instance();
			const bool ok = tas.IsActive() && tas.IsInTrainingMatch() && tas.ImportMovie(path);
			LOG(1, "[FileImport] TAS movie %s: %s\n", it.name.c_str(), ok ? "loaded" : "refused");
			Notify(ok ? FormatText(L("TAS movie loaded: %s.").c_str(), it.name.c_str())
				: it.name + ": " + L("Could not import: ") + L("the TAS window says why."));
			break;
		}
		case Kind_Replay:
		{
			std::string data;
			HANDLE f = CreateFileW(it.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			DWORD read = 0;
			bool ok = false;
			if (f != INVALID_HANDLE_VALUE)
			{
				data.resize(REPLAY_FILE_SIZE);
				ok = ReadFile(f, &data[0], REPLAY_FILE_SIZE, &read, nullptr) && read == REPLAY_FILE_SIZE;
				CloseHandle(f);
			}
			ok = ok && g_rep_manager.archive_replay((ReplayFile*)&data[0]);
			if (ok)
				ReplayLibrary::Rescan(ReplayLibrary::Source_Archive);
			LOG(1, "[FileImport] replay %s: %s\n", it.name.c_str(), ok ? "archived" : "failed");
			Notify(ok ? FormatText(L("Replay saved to the archive: %s.").c_str(), it.detail.c_str())
				: it.name + ": " + L("Could not import: ") + L("the replay could not be saved."));
			break;
		}
		default:
			break;
		}
		if (it.owned)
			DeleteOwned(it.path);
	}

	void RunImports(const std::vector<Item>& items)
	{
		std::vector<std::pair<std::string, int>> palettes;
		std::vector<std::string> songs;
		bool stopBot = false;
		int bots = 0;
		for (const Item& it : items)
		{
			if (!it.checked || it.kind == Kind_None)
			{
				if (it.owned)
					DeleteOwned(it.path);   // left out: our copy goes
				continue;
			}
			switch (it.kind)
			{
			case Kind_Palette:
				if (it.character >= 0)
					palettes.push_back({ utf16_to_utf8(it.path), it.character });
				break;
			case Kind_Bot:
			{
				stopBot |= it.replaces;
				std::lock_guard<std::mutex> lock(g_botMutex);
				g_botQueue.push_back({ it.path, it.owned });
				++bots;
				break;
			}
			case Kind_Jukebox:
				g_jukeboxQueue.push_back(it.path);
				break;
			case Kind_Song:
				songs.push_back(utf16_to_utf8(it.path));
				break;
			default:
				RunOne(it);
				break;
			}
		}
		if (!palettes.empty())
		{
			MainWindow* main = GetWindow<MainWindow>(WindowType_Main);
			std::vector<std::string> failures;
			const int done = main ? main->PalettesConfig().ImportFilesQuietly(palettes, &failures) : 0;
			std::set<std::string> who;
			for (const auto& p : palettes)
				who.insert(getCharacterNameByIndexA(p.second));
			std::string names;
			for (const std::string& n : who)
				names += (names.empty() ? "" : ", ") + n;
			LOG(1, "[FileImport] palettes: %d of %d imported (%s)\n", done, (int)palettes.size(), names.c_str());
			if (done > 0)
				Notify(FormatText(L("%d palette(s) imported (%s).").c_str(), done, names.c_str()));
			for (const std::string& f : failures)
				Notify(f);
		}
		if (!songs.empty())
		{
			const int added = JukeboxLibrary::AddSongs(songs);
			LOG(1, "[FileImport] songs: %d of %d added\n", added, (int)songs.size());
			Notify(added > 0 ? FormatText(L("%d song(s) added to the Jukebox, converting.").c_str(), added)
				: L("No song added: the Jukebox already has those files."));
		}
		// Palettes and songs were copied in just now: our copies of opened files can go. (A Jukebox
		// file is read again when its import is applied: its copy stays in Imports\taken until the
		// next start.)
		for (const Item& it : items)
			if (it.owned && it.checked && (it.kind == Kind_Palette || it.kind == Kind_Song))
				DeleteOwned(it.path);
		if (bots > 0)
		{
			if (stopBot && BotRuntime::Active())
				BotRuntime::Stop();   // its files may be about to be swapped
			Notify(FormatText(L("Importing %d Ghost Bot(s)...").c_str(), bots));
			if (!g_botWorker.exchange(true))
				std::thread(BotWorker).detach();
		}
	}

	// Game thread: bots that finished, the next Jukebox file.
	void PumpImports()
	{
		std::vector<std::string> results;
		bool refresh = false;
		{
			std::lock_guard<std::mutex> lock(g_botMutex);
			results.swap(g_botResults);
			refresh = g_botRefresh;
			g_botRefresh = false;
		}
		for (const std::string& r : results)
			Notify(r);
		if (refresh)
			if (ReplayAiWindow* w = GetWindow<ReplayAiWindow>(WindowType_ReplayAi))
				w->RefreshBots();

		if (!g_jukeboxQueue.empty() && Ready() && JukeboxLibrary::GetImportStatus().stage == JukeboxLibrary::ImportStage::None)
		{
			const ULONGLONG now = GetTickCount64();
			if (!g_jukeboxSince)
				g_jukeboxSince = now;
			if (JukeboxLibrary::ImportAnyFile(utf16_to_utf8(g_jukeboxQueue.front())))
			{
				LOG(1, "[FileImport] Jukebox import started: %S\n", g_jukeboxQueue.front().c_str());
				g_jukeboxQueue.pop_front();
				g_jukeboxSince = 0;
				if (IWindow* w = GetWindow<IWindow>(WindowType_Jukebox))
					w->Open();
			}
			else if (now - g_jukeboxSince > 60000)
			{
				// the Jukebox never became ready (still loading, or busy exporting)
				Notify(utf16_to_utf8(FileNameW(g_jukeboxQueue.front())) + ": " + L("the Jukebox could not start the import."));
				g_jukeboxQueue.pop_front();
				g_jukeboxSince = 0;
			}
		}
	}

	// Test command (TestLink copies only): "import.drop <path>|<path>..." posts a real
	// WM_DROPFILES, built the way the shell builds it, to the game window.
	void RegisterDevCommands()
	{
		static bool s_commands = false;
		if (s_commands || !TestLink::TestCopy())
			return;
		s_commands = true;
		TestLink::RegisterCommand("import.drop", [](const std::string& args) {
			std::wstring list;
			size_t start = 0;
			while (start <= args.size())
			{
				size_t bar = args.find('|', start);
				if (bar == std::string::npos)
					bar = args.size();
				if (bar > start)
					list += utf8_to_utf16(args.substr(start, bar - start)) + L'\0';
				start = bar + 1;
			}
			list += L'\0';
			HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
			if (!mem)
				return;
			DROPFILES* df = (DROPFILES*)GlobalLock(mem);
			df->pFiles = sizeof(DROPFILES);
			df->fWide = TRUE;
			memcpy((char*)df + sizeof(DROPFILES), list.data(), list.size() * sizeof(wchar_t));
			GlobalUnlock(mem);
			if (!PostMessageW(g_gameProc.hWndGameWindow, WM_DROPFILES, (WPARAM)mem, 0))
				GlobalFree(mem);
			LOG(1, "[FileImport] test drop posted: %s\n", args.c_str());
		});
		// A test copy never registers the file types by itself (they would point the PC's
		// double-click at the test copy): "import.register" / "import.unregister" do it on purpose.
		TestLink::RegisterCommand("import.register", [](const std::string&) {
			if (!g_registerBusy.exchange(true))
				std::thread(SyncRegistration, true).detach();
		});
		TestLink::RegisterCommand("import.unregister", [](const std::string&) {
			if (!g_registerBusy.exchange(true))
				std::thread(SyncRegistration, false).detach();
		});
		// Copies cannot go online: "import.fakeonline 1" makes the wait-for-the-match check read
		// the mode as Online (the real screen still decides), "import.fakeonline 0" ends it.
		// "import.onlinecheck" logs the check for each screen, offline and online.
		TestLink::RegisterCommand("import.fakeonline", [](const std::string& args) {
			g_fakeOnline = atoi(args.c_str()) != 0;
			LOG(1, "[FileImport] fake online %s (screen %d): %s\n", g_fakeOnline ? "on" : "off",
				g_gameVals.pGameState ? *g_gameVals.pGameState : -1, InOnlineMatchFlow() ? "waits" : "goes ahead");
		});
		TestLink::RegisterCommand("import.onlinecheck", [](const std::string&) {
			const struct { int state; const char* name; } screens[] = {
				{ GameState_TitleScreen, "title" }, { GameState_MainMenu, "main menu" }, { GameState_Lobby, "lobby" },
				{ GameState_CharacterSelectionScreen, "character select" }, { GameState_VersusScreen, "versus" },
				{ GameState_InMatch, "match" }, { GameState_VictoryScreen, "victory" }, { GameState_VictoryScreen2, "victory 3" },
				{ GameState_ReplayMenu, "replay menu" } };
			for (const auto& sc : screens)
				LOG(1, "[FileImport] onlinecheck %-16s offline %s, online %s, in a room %s\n", sc.name,
					OnlineMatchFlow(GameMode_Versus, sc.state, false) ? "WAITS" : "-",
					OnlineMatchFlow(GameMode_Online, sc.state, false) ? "WAITS" : "-",
					OnlineMatchFlow(GameMode_Versus, sc.state, true) ? "WAITS" : "-");
		});
	}

	// The window takes drops while the setting is on. Checked once a second: the game can
	// re-create or re-style its window (borderless, display changes).
	void KeepAcceptingDrops()
	{
		const ULONGLONG now = GetTickCount64();
		if (now - g_lastAcceptCheck < 1000)
			return;
		g_lastAcceptCheck = now;
		HWND hwnd = g_gameProc.hWndGameWindow;
		if (!hwnd || !IsWindow(hwnd))
			return;
		const bool want = Enabled();
		const bool has = (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) != 0;
		if (want != has)
		{
			DragAcceptFiles(hwnd, want ? TRUE : FALSE);
			LOG(1, "[FileImport] game window %p %s dropped files\n", hwnd, want ? "accepts" : "no longer accepts");
		}
		if (want && hwnd != g_acceptHwnd)
		{
			g_acceptHwnd = hwnd;
			// A game started as administrator would refuse drops from Explorer (UIPI): let the
			// drop messages through. Optional (Windows 7+; Wine has it too, guarded anyway).
			typedef BOOL(WINAPI* FilterEx)(HWND, UINT, DWORD, void*);
			if (FilterEx filter = (FilterEx)GetProcAddress(GetModuleHandleW(L"user32.dll"), "ChangeWindowMessageFilterEx"))
			{
				const DWORD kAllow = 1;   // MSGFLT_ALLOW
				filter(hwnd, WM_DROPFILES, kAllow, nullptr);
				filter(hwnd, WM_COPYDATA, kAllow, nullptr);
				filter(hwnd, 0x0049, kAllow, nullptr);   // WM_COPYGLOBALDATA
			}
		}
	}
}

void OnWindowMessage(UINT msg, WPARAM wParam, LPARAM)
{
	if (msg != WM_DROPFILES)
		return;
	// Only the paths are taken here: everything else happens on the frame, or on a worker.
	HDROP drop = (HDROP)wParam;
	std::vector<Incoming> paths;
	if (Enabled())
	{
		const UINT count = (std::min)(DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0), (UINT)kMaxFiles);
		for (UINT i = 0; i < count; ++i)
		{
			const UINT len = DragQueryFileW(drop, i, nullptr, 0);
			if (len == 0 || len > 32767)
				continue;
			std::wstring p(len + 1, L'\0');
			DragQueryFileW(drop, i, &p[0], len + 1);
			p.resize(len);
			paths.push_back({ p, false });
		}
	}
	DragFinish(drop);
	if (paths.empty())
		return;
	std::lock_guard<std::mutex> lock(g_incomingMutex);
	g_incoming.insert(g_incoming.end(), paths.begin(), paths.end());
}

void Tick()
{
	if (BotFarm::IsWorker())
		return;
	RegisterDevCommands();
	KeepAcceptingDrops();
	if (!g_seenMenus && g_gameVals.pGameState && *g_gameVals.pGameState > GameState_TitleScreen)
		g_seenMenus = true;
	PumpImports();

	if (!g_threadsStarted.exchange(true))
	{
		// copies left from the last session (a Jukebox file's, one the game closed on)
		DeleteTreeSimple(TakenDir());
		std::thread(WaitForOpened).detach();
	}
	// The file types follow the setting, on a worker (registry, or the Linux home under Wine). Not
	// in test copies (above).
	const int want = Settings::settingsIni.importDroppedFiles ? 1 : 0;
	if (want != g_registeredFor && !TestLink::TestCopy() && !g_registerBusy.exchange(true))
	{
		g_registeredFor = want;
		std::thread(SyncRegistration, want == 1).detach();
	}
	if (Enabled() && g_pendingReady.exchange(false))
		TakePending();

	if (g_stage == Stage_Idle)
	{
		std::vector<Incoming> paths;
		{
			std::lock_guard<std::mutex> lock(g_incomingMutex);
			if (g_incoming.empty())
				return;
			if (!Ready())
			{
				if (!g_loggedWait && InOnlineMatchFlow())
				{
					LOG(1, "[FileImport] %d path(s) wait: online match flow (screen %d)\n", (int)g_incoming.size(), *g_gameVals.pGameState);
					g_loggedWait = true;
				}
				return;   // waits: the online match, the bot build, the boot screens
			}
			g_loggedWait = false;
			paths.swap(g_incoming);
		}
		LOG(1, "[FileImport] %d path(s) arrived, reading\n", (int)paths.size());
		g_stage = Stage_Reading;
		g_readingCount = (int)paths.size();
		g_readCancelled = false;
		{
			std::lock_guard<std::mutex> lock(g_readMutex);
			g_readDone = false;
		}
		std::thread(ReadBatch, std::move(paths)).detach();
	}
	else if (g_stage == Stage_Reading)
	{
		std::lock_guard<std::mutex> lock(g_readMutex);
		if (!g_readDone)
			return;
		g_items = std::move(g_readItems);
		g_readItems.clear();
		if (g_readCancelled)
		{
			LOG(1, "[FileImport] read finished after Cancel: dropped\n");
			for (const Item& it : g_items)
				if (it.owned)
					DeleteOwned(it.path);
			g_items.clear();
			g_stage = Stage_Idle;
			return;
		}
		CheckOnGameThread(g_items);
		int importable = 0;
		for (const Item& it : g_items)
		{
			importable += it.kind != Kind_None;
			LOG(1, "[FileImport]   %s: kind %d, character %d%s%s %s\n", it.name.c_str(), (int)it.kind, it.character,
				it.needsCharacter ? " (asks)" : "", it.replaces || it.kind == Kind_Lab || it.kind == Kind_Library ? " (replaces)" : "", it.kind == Kind_None ? it.detail.c_str() : "");
		}
		LOG(1, "[FileImport] %d file(s), %d importable: asking\n", (int)g_items.size(), importable);
		if (g_items.empty())
		{
			Notify(L("Nothing to import: the folder has no files the mod knows."));
			g_stage = Stage_Idle;
		}
		else
			g_stage = Stage_Asking;
	}
}

bool PromptOpen()
{
	return g_promptUp;
}

namespace
{
	std::string KindText(const Item& it)
	{
		switch (it.kind)
		{
		case Kind_Palette:
			return it.character >= 0 ? FormatText(L("Palette for %s").c_str(), getCharacterNameByIndexA(it.character).c_str())
				: L("Palette: pick its character");
		case Kind_Bot:
			return FormatText(L("Ghost Bot: %s's %s").c_str(), it.detail.c_str(), getCharacterNameByIndexA(it.character).c_str()) +
				(it.replaces ? "  -  " + L("replaces the one you have") : "");
		case Kind_Jukebox:
			return L("Jukebox file (you choose what to bring in next)");
		case Kind_Song:
			return L("Song for the Jukebox");
		case Kind_Lab:
			return L("Training file: replaces your training setup (a copy is saved first)");
		case Kind_Playback:
			return L("Playback: added to the Unlimited Playback library") + (it.force ? "  -  " + it.detail : "");
		case Kind_Library:
			return L("Playback library: replaces your Unlimited Playback library (a copy is saved first)") + (it.force ? "  -  " + it.detail : "");
		case Kind_Tas:
			return L("TAS movie: loaded into the TAS editor");
		case Kind_Replay:
			return L("Replay: saved to the archive") + "  -  " + it.detail;
		default:
			return it.detail;
		}
	}

	LabUi::Icon KindIcon(Kind k)
	{
		switch (k)
		{
		case Kind_Palette: return LabUi::Icon_Grid;
		case Kind_Bot: return LabUi::Icon_Bot;
		case Kind_Jukebox: case Kind_Song: return LabUi::Icon_Note;
		case Kind_Lab: return LabUi::Icon_Settings;
		case Kind_Playback: case Kind_Library: return LabUi::Icon_Record;
		case Kind_Tas: return LabUi::Icon_List;
		case Kind_Replay: return LabUi::Icon_Film;
		default: return LabUi::Icon_Block;
		}
	}
}

void DrawPrompt()
{
	g_promptUp = false;
	if ((g_stage != Stage_Asking && g_stage != Stage_Reading) || (g_stage == Stage_Reading && g_readCancelled) || !Ready())
		return;
	const char* id = "Import files##fileimport";
	if (!ImGui::IsPopupOpen(ImGui::GetID(id), ImGuiPopupFlags_AnyPopupLevel))
	{
		// Another window's question is up (the Jukebox's import preview, a palette dialog...).
		// Both re-open their popup every frame, and each opening closes the other: neither
		// shows, while the game's input stays muted for ours. It waits for that one to go.
		// (Drawn this frame or the last: a modal nobody submits any more does not count.)
		for (const ImGuiPopupData& popup : GImGui->OpenPopupStack)
			if (popup.Window && (popup.Window->Flags & ImGuiWindowFlags_Modal) && (popup.Window->Active || popup.Window->WasActive))
				return;
		ImGui::OpenPopup(id);
	}
	g_promptUp = true;
	LabUi::Scope look;
	ImGuiIO& io = ImGui::GetIO();
	io.MouseDrawCursor = true;
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.15f);
	const float em = LabUi::Em();
	const float width = 560.0f * em;
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImVec4 solid = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	solid.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.6f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, solid);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * em, 14.0f * em));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * em);
	const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::PopStyleVar(3);
	ImGui::PopStyleColor(2);
	if (!open)
	{
		ImGui::PopFont();
		return;
	}
	ImDrawList* draw = ImGui::GetWindowDrawList();

	int importable = 0, ticked = 0, missingCharacter = 0, labs = 0;
	for (const Item& it : g_items)
	{
		importable += it.kind != Kind_None;
		labs += it.kind == Kind_Lab;
		ticked += it.checked && it.kind != Kind_None;
		missingCharacter += it.checked && it.kind == Kind_Palette && it.character < 0;
	}

	// Title: the import icon, how many files, close.
	const float side = ImGui::GetFrameHeight();
	bool closeClicked = false;
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), LabUi::Accent(0.18f), 6.0f * em);
		LabUi::DrawIcon(draw, LabUi::Icon_Import, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.62f, LabUi::Accent());
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::AlignTextToFramePadding();
		const std::string title = g_stage == Stage_Reading ? L("Reading the files...")
			: FormatText(L("Import %d file(s)?").c_str(), (int)g_items.size());
		ImGui::TextUnformatted(title.c_str());
		ImGui::SameLine(width + ImGui::GetStyle().WindowPadding.x - side);
		closeClicked = LabUi::IconButton("##imp_close", LabUi::Icon_Close, side, LabUi::Soft(), L("Cancel").c_str(), false);
	}

	if (g_stage == Stage_Reading)
	{
		const ImVec2 o = ImGui::GetCursorScreenPos();
		const int lit = (int)(ImGui::GetTime() * 3.0) % 3;
		for (int i = 0; i < 3; ++i)
			draw->AddCircleFilled(ImVec2(o.x + 10.0f * em + i * 10.0f * em, o.y + 12.0f * em), 3.0f * em, i == lit ? LabUi::Accent() : LabUi::Line(), 12);
		ImGui::Dummy(ImVec2(width, 24.0f * em));
		if (closeClicked || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			g_readCancelled = true;   // (the read still finishes; its batch is then dropped)
			ImGui::CloseCurrentPopup();
		}
		ImGui::EndPopup();
		ImGui::PopFont();
		return;
	}

	// One row per file: tick, icon, name, what it is (or why not); a palette that does not
	// name its character gets a picker.
	const float rowH = 46.0f * em;
	const float listH = (std::min)(rowH * (float)g_items.size() + 10.0f * em, 420.0f * em);
	ImGui::BeginChild("##imp_list", ImVec2(width, listH), false);
	const float comboW = 150.0f * em;
	for (size_t i = 0; i < g_items.size(); ++i)
	{
		Item& it = g_items[i];
		ImGui::PushID((int)i);
		ImDrawList* list = ImGui::GetWindowDrawList();
		const ImVec2 o = ImGui::GetCursorScreenPos();
		const float w = ImGui::GetContentRegionAvail().x;
		list->AddRectFilled(o, ImVec2(o.x + w, o.y + rowH - 4.0f * em), LabUi::Row(), 6.0f * em);
		const bool usable = it.kind != Kind_None;
		ImGui::SetCursorScreenPos(ImVec2(o.x + 8.0f * em, o.y + (rowH - 4.0f * em - ImGui::GetFrameHeight()) * 0.5f));
		if (usable && LabUi::Check("##tick", &it.checked, nullptr) && it.checked && it.kind == Kind_Lab)
		{
			// Each training file replaces the whole setup: one per import, so ticking one
			// unticks the others (otherwise the last one would silently win).
			for (Item& other : g_items)
				if (&other != &it && other.kind == Kind_Lab)
					other.checked = false;
		}
		else
			ImGui::Dummy(ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()));
		const float iconX = o.x + 8.0f * em + ImGui::GetFrameHeight() + 18.0f * em;
		LabUi::DrawIcon(list, KindIcon(it.kind), ImVec2(iconX, o.y + (rowH - 4.0f * em) * 0.5f), 18.0f * em, usable ? LabUi::Accent() : LabUi::Faint());
		const float textX = iconX + 18.0f * em;
		const bool picker = it.kind == Kind_Palette && it.needsCharacter;
		const float textEnd = o.x + w - (picker ? comboW + 14.0f * em : 8.0f * em);
		const float lineH = ImGui::GetTextLineHeight();
		LabUi::TextEllipsis(list, ImVec2(textX, o.y + 4.0f * em), textEnd, it.name.c_str(), usable ? LabUi::Text() : LabUi::Soft());
		LabUi::TextEllipsis(list, ImVec2(textX, o.y + 4.0f * em + lineH), textEnd, KindText(it).c_str(),
			!usable ? LabUi::Bad() : (it.replaces || it.force || it.kind == Kind_Lab || it.kind == Kind_Library) ? LabUi::Gold() : LabUi::Soft());
		if (picker)
		{
			ImGui::SetCursorScreenPos(ImVec2(o.x + w - comboW - 8.0f * em, o.y + (rowH - 4.0f * em - ImGui::GetFrameHeight()) * 0.5f));
			ImGui::SetNextItemWidth(comboW);
			const std::string current = it.character >= 0 ? getCharacterNameByIndexA(it.character) : L("Character...");
			if (ImGui::BeginCombo("##char", current.c_str(), ImGuiComboFlags_HeightLarge))
			{
				for (int c = 0; c < getCharactersCount(); ++c)
					if (ImGui::Selectable(getCharacterNameByIndexA(c).c_str(), c == it.character))
					{
						it.character = c;
						it.checked = true;
					}
				ImGui::EndCombo();
			}
		}
		ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + rowH));
		ImGui::Dummy(ImVec2(w, 0.0f));
		ImGui::PopID();
	}
	ImGui::EndChild();
	ImGui::Dummy(ImVec2(0, 6.0f * em));
	if (labs > 1)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
		ImGui::TextWrapped("%s", L("Only one training file at a time: each replaces your whole setup. Tick the one you want.").c_str());
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}

	// Cancel / Import, on the right.
	const std::string importLabel = FormatText(L("Import (%d)").c_str(), ticked), cancelLabel = L("Cancel");
	const float iconBtn = 42.0f * em, padX = ImGui::GetStyle().FramePadding.x * 2, gapB = 6.0f * em;
	const float total = ImGui::CalcTextSize(cancelLabel.c_str()).x + padX + gapB + ImGui::CalcTextSize(importLabel.c_str()).x + iconBtn;
	if (missingCharacter > 0)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Gold()));
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Pick a character for each ticked palette.").c_str());
		ImGui::PopStyleColor();
		ImGui::SameLine();
	}
	ImGui::SetCursorPosX((std::max)(ImGui::GetCursorPosX(), ImGui::GetStyle().WindowPadding.x + width - total));
	const bool cancel = LabUi::Button(cancelLabel.c_str()) || closeClicked || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
	ImGui::SameLine(0, gapB);
	const bool go = LabUi::IconTextButton("##imp_go", LabUi::Icon_Import, importLabel.c_str(), true, ticked == 0 || missingCharacter > 0);
	if (go)
	{
		ImGui::CloseCurrentPopup();
		LOG(1, "[FileImport] importing %d of %d file(s)\n", ticked, (int)g_items.size());
		RunImports(g_items);
		g_items.clear();
		g_stage = Stage_Idle;
	}
	else if (cancel)
	{
		ImGui::CloseCurrentPopup();
		LOG(1, "[FileImport] cancelled (%d file(s))\n", (int)g_items.size());
		for (const Item& it : g_items)
			if (it.owned)
				DeleteOwned(it.path);
		g_items.clear();
		g_stage = Stage_Idle;
	}
	ImGui::EndPopup();
	ImGui::PopFont();
}

void Unregister()
{
	if (IsWine())
		SyncLinux(false);
	const int removed = FileAssociations::Unregister();
	LOG(1, "[FileImport] uninstall: file types unregistered (%d)\n", removed);
}
}
