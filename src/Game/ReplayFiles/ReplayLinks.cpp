#include "ReplayLinks.h"

#include "ReplayLibrary.h"

#include "Core/EmbeddedResources.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ReplayAi/BotFarm.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Overlay/CharacterIcon.h"
#include "Overlay/Widget/LabUi.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Game/ReplayAi/ReplayDb.h"
#include "Game/characters.h"
#include "Game/gamestates.h"
#include "Game/ReplayPauseHud.h"
#include "Network/TestLink.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <Windows.h>

#include <atomic>
#include <mutex>
#include <cctype>
#include <string>
#include <thread>

namespace ReplayLinks
{
namespace
{
	const wchar_t* const kClassKey = L"Software\\Classes\\bbcfim";
	constexpr ULONGLONG kCheckEveryMs = 500;
	constexpr ULONGLONG kRequestLifeMs = 10 * 60 * 1000;

	// The link program signals this event after writing a request: a thread waits on it (no polling),
	// the game thread reads one flag per frame.
	const wchar_t* const kEventName = L"Local\\BBCFIM_ReplayLink";
	std::atomic<bool> g_registerStarted{ false };
	std::atomic<bool> g_requestReady{ true };   // true once at start: a request written while the game was closed
	ULONGLONG g_lastCheck = 0;
	ULONGLONG g_watchStarted = 0;   // a link's replay is starting: say so if that fails (the browser is not open)

	// The replay a link asked for, and what is being done with it.
	enum Mode { Mode_None, Mode_Ask, Mode_Deferred, Mode_Queued, Mode_Leaving };
	Mode g_mode = Mode_None;
	std::string g_pending;          // its file
	ULONGLONG g_pendingSince = 0;
	// Downloaded on arrival (its players and characters for the window; and it starts at once later).
	std::mutex g_itemMutex;
	int g_itemState = 0;            // 0 downloading, 1 ready, -1 failed
	std::string g_itemFile, g_itemError;
	ReplayLibrary::Item g_item;
	bool g_promptUp = false;

	std::wstring LinkExe() { return GamePathW(L"BBCF_IM\\BBCFIM_Link.exe"); }
	std::wstring RequestFile() { return GamePathW(L"BBCF_IM\\link_request.txt"); }

	bool ReadFileBytes(const std::wstring& path, std::string& out)
	{
		HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER size = {};
		bool ok = GetFileSizeEx(f, &size) && size.QuadPart >= 0 && size.QuadPart < (16 << 20);
		if (ok)
		{
			out.resize((size_t)size.QuadPart);
			DWORD read = 0;
			ok = out.empty() || (ReadFile(f, &out[0], (DWORD)out.size(), &read, nullptr) && read == out.size());
		}
		CloseHandle(f);
		return ok;
	}

	bool WriteFileBytes(const std::wstring& path, const std::string& data)
	{
		const std::wstring part = path + L".part";
		HANDLE f = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE)
			return false;
		DWORD written = 0;
		const bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &written, nullptr) && written == data.size();
		CloseHandle(f);
		if (!ok || !MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(part.c_str());
			return false;
		}
		return true;
	}

	bool SetValue(HKEY root, const std::wstring& sub, const wchar_t* name, const std::wstring& value)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(root, sub.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return false;
		// only when it differs: no registry write on every start
		wchar_t current[1024] = {};
		DWORD bytes = sizeof(current) - sizeof(wchar_t), type = 0;
		const bool same = RegQueryValueExW(key, name, nullptr, &type, (BYTE*)current, &bytes) == ERROR_SUCCESS && type == REG_SZ && value == current;
		bool ok = same || RegSetValueExW(key, name, 0, REG_SZ, (const BYTE*)value.c_str(), (DWORD)((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
		RegCloseKey(key);
		return ok;
	}

	// Writes the link program (the embedded updater) when missing or different, then the
	// registration. On a worker thread: disk and registry, never on the game's frame.
	void RegisterLinux();
	bool IsWine();

	void Register()
	{
		if (IsWine())
		{
			RegisterLinux();
			return;
		}
		std::string exe;
		if (!LoadEmbeddedResource(L"BBCFIMUpdater.exe", exe) || exe.size() < 2 || exe[0] != 'M' || exe[1] != 'Z')
		{
			LOG(1, "[ReplayLinks] no embedded updater in this build: replay links not registered\n");
			return;
		}
		const std::wstring path = LinkExe();
		std::string have;
		if (!(ReadFileBytes(path, have) && have == exe) && !WriteFileBytes(path, exe))
		{
			LOG(1, "[ReplayLinks] could not write %S\n", path.c_str());
			return;
		}
		const std::wstring quoted = L"\"" + path + L"\"";
		const bool ok = SetValue(HKEY_CURRENT_USER, kClassKey, nullptr, L"URL:BBCF Improvement Mod replay link") &&
			SetValue(HKEY_CURRENT_USER, kClassKey, L"URL Protocol", L"") &&
			SetValue(HKEY_CURRENT_USER, std::wstring(kClassKey) + L"\\DefaultIcon", nullptr, quoted + L",0") &&
			SetValue(HKEY_CURRENT_USER, std::wstring(kClassKey) + L"\\shell\\open\\command", nullptr, quoted + L" --open \"%1\"");
		LOG(1, "[ReplayLinks] bbcfim:// %s (%S)\n", ok ? "registered" : "could not be registered", path.c_str());
	}

	// ---- Linux (Wine/Proton) ----
	// The Windows registration above only lands in the Wine prefix: a Linux browser hands
	// bbcfim:// to xdg-open, which knows nothing of it, and nothing outside the Wine session can
	// signal kEventName. So under Wine the mod also registers a freedesktop URL handler in the
	// player's Linux home (Wine sees it under \\?\unix\), whose command writes the same
	// "replay <file>" request into BBCF_IM\link_request.txt, and the waiting thread polls that
	// file instead of the event. The file name is still validated by ParseRequest.
	using WineUnixName = char* (__cdecl*)(LPCWSTR);

	bool IsWine()
	{
		const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		return ntdll && GetProcAddress(ntdll, "wine_get_version");
	}

	std::string UnixPath(const std::wstring& dosPath)
	{
		const auto toUnix = reinterpret_cast<WineUnixName>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name"));
		if (!toUnix)
			return {};
		char* unix = toUnix(dosPath.c_str());
		if (!unix)
			return {};
		std::string out = unix;
		HeapFree(GetProcessHeap(), 0, unix);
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

	void RegisterLinux()
	{
		// HOME is not passed into the Proton session; Wine always sets WINEHOMEDIR ("\\??\\Z:\\home\\user").
		std::string homeDir;
		char buf[1024] = {};
		if (GetEnvironmentVariableA("HOME", buf, sizeof(buf)) && buf[0] == '/')
			homeDir = buf;
		else
		{
			wchar_t wbuf[1024] = {};
			if (GetEnvironmentVariableW(L"WINEHOMEDIR", wbuf, 1024))
			{
				std::wstring w = wbuf;
				if (w.compare(0, 4, L"\\??\\") == 0)
					w = w.substr(4);
				homeDir = UnixPath(w);
			}
		}
		const std::string modDir = UnixPath(GamePathW(L"BBCF_IM"));
		if (homeDir.empty() || homeDir[0] != '/' || modDir.empty() ||
			modDir.find_first_of("'\"$`\\\n") != std::string::npos)   // the path goes inside double quotes in sh and in Exec=
		{
			LOG(1, "[ReplayLinks] Linux: no usable home (%s) or game folder (%s); bbcfim:// links not registered\n",
				homeDir.c_str(), modDir.c_str());
			return;
		}
		const char* home = homeDir.c_str();
		const std::string request = modDir + "/link_request.txt";
		// The handler is a tiny script next to the mod (the desktop-entry Exec grammar has no single
		// quotes); %u arrives as $1, the replay name is cut out and checked again by the mod.
		const std::string script =
			"#!/bin/sh\n# Written by the BBCF Improvement Mod: hands bbcfim:// replay links to the running game.\n"
			"f=$(printf %s \"$1\" | sed -e 's|^bbcfim://replay/||' -e 's|/$||')\n"
			"printf 'replay %s\\n' \"$f\" > \"" + request + ".part\" && mv -f \"" + request + ".part\" \"" + request + "\"\n";
		const std::string scriptPath = modDir + "/bbcfim-link.sh";
		const std::string desktop =
			"[Desktop Entry]\nType=Application\nName=BBCF Improvement Mod replay link\nNoDisplay=true\n"
			"MimeType=x-scheme-handler/bbcfim;\nExec=/bin/sh \"" + scriptPath + "\" %u\n";
		if (!WriteFileBytes(GamePathW(L"BBCF_IM\\bbcfim-link.sh"), script))
		{
			LOG(1, "[ReplayLinks] Linux: could not write %s\n", scriptPath.c_str());
			return;
		}
		const std::string appsDir = std::string(home) + "/.local/share/applications";
		CreateDirectoryW(HostPath(std::string(home) + "/.local").c_str(), nullptr);
		CreateDirectoryW(HostPath(std::string(home) + "/.local/share").c_str(), nullptr);
		CreateDirectoryW(HostPath(appsDir).c_str(), nullptr);
		bool ok = WriteFileBytes(HostPath(appsDir + "/bbcfim-link.desktop"), desktop);

		// mimeapps.list: add our default for the scheme, leave everything else as it was.
		const std::wstring mime = HostPath(std::string(home) + "/.config/mimeapps.list");
		CreateDirectoryW(HostPath(std::string(home) + "/.config").c_str(), nullptr);
		std::string text;
		ReadFileBytes(mime, text);
		if (ok && text.find("x-scheme-handler/bbcfim=") == std::string::npos)
		{
			const std::string line = "x-scheme-handler/bbcfim=bbcfim-link.desktop\n";
			const size_t section = text.find("[Default Applications]");
			if (section == std::string::npos)
				text += (text.empty() || text.back() == '\n' ? "" : "\n") + std::string("[Default Applications]\n") + line;
			else
			{
				const size_t eol = text.find('\n', section);
				text.insert(eol == std::string::npos ? text.size() : eol + 1, line);
			}
			ok = WriteFileBytes(mime, text);
		}
		LOG(1, "[ReplayLinks] Linux: bbcfim:// %s (xdg handler %s/bbcfim-link.desktop -> %s)\n",
			ok ? "registered" : "could not be registered", appsDir.c_str(), request.c_str());
	}

	// Sleeps until a link is clicked (the event), then raises the flag the game thread reads.
	// Under Wine nothing outside the session can set the event: poll the request file.
	void WaitForLinks()
	{
		if (IsWine())
		{
			const std::wstring request = RequestFile();
			for (;;)
			{
				if (GetFileAttributesW(request.c_str()) != INVALID_FILE_ATTRIBUTES)
					g_requestReady = true;
				Sleep(1000);
			}
		}
		HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, kEventName);   // auto-reset; the link program opens it
		if (!ev)
			return;
		while (WaitForSingleObject(ev, INFINITE) == WAIT_OBJECT_0)
			g_requestReady = true;
		CloseHandle(ev);
	}

	// "replay <file>": a database replay file name (letters, digits, '.', '_', '-')
	bool ParseRequest(const std::string& text, std::string& file)
	{
		const std::string head = "replay ";
		if (text.compare(0, head.size(), head) != 0)
			return false;
		file.clear();
		for (size_t i = head.size(); i < text.size() && text[i] != '\r' && text[i] != '\n'; ++i)
			file += text[i];
		if (file.size() < 5 || file.size() > 64 || file.compare(file.size() - 4, 4, ".dat") != 0)
			return false;
		for (char c : file)
			if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-'))
				return false;
		return true;
	}

	void Notify(const std::string& text)
	{
		if (g_notificationBar)
			g_notificationBar->AddNotification("%s", text.c_str());
	}

	// The replay downloaded as soon as it is asked for, on a worker: who plays whom, for the window.
	void Prefetch(const std::string& file)
	{
		{
			std::lock_guard<std::mutex> lock(g_itemMutex);
			g_itemFile = file;
			g_itemState = 0;
			g_itemError.clear();
			g_item = ReplayLibrary::Item();
		}
		std::thread([file]() {
			std::string error;
			ReplayLibrary::Item item;
			const bool ok = ReplayDb::Download(file, error) && ReplayLibrary::ReadFileItem(ReplayDb::CachePath(file), item);
			std::lock_guard<std::mutex> lock(g_itemMutex);
			if (g_itemFile != file)
				return;   // another link came meanwhile
			g_itemState = ok ? 1 : -1;
			g_item = item;
			g_itemError = ok ? "" : (error.empty() ? std::string("not a replay file") : error);
		}).detach();
	}

	// In a battle (any mode): the versus screen, the fight, the result screens.
	bool InBattle()
	{
		if (!g_gameVals.pGameState)
			return false;
		const int state = *g_gameVals.pGameState;
		return state == GameState_InMatch || state == GameState_VersusScreen || (state >= GameState_VictoryScreen && state <= GameState_VictoryScreen2);
	}

	bool InOnlineBattle()
	{
		if (!g_gameVals.pGameMode || !g_gameVals.pGameState || *g_gameVals.pGameMode != GameMode_Online)
			return false;
		const int state = *g_gameVals.pGameState;
		return state == GameState_InMatch || state == GameState_VersusScreen || (state >= GameState_VictoryScreen && state <= GameState_VictoryScreen2);
	}

	// Starts the pending replay (ReplayLibrary::Watch): true when it started.
	bool StartNow()
	{
		std::string why;
		if (!ReplayLibrary::CanWatch(why))
			return false;
		ReplayLibrary::Item item;
		item.source = ReplayLibrary::Source_Database;
		item.dbFile = g_pending;
		item.fileName = g_pending;
		if (!ReplayLibrary::Watch(item, why))
		{
			LOG(1, "[ReplayLinks] cannot start %s: %s\n", g_pending.c_str(), why.c_str());
			return false;
		}
		LOG(1, "[ReplayLinks] watching %s\n", g_pending.c_str());
		g_pending.clear();
		g_mode = Mode_None;
		g_watchStarted = GetTickCount64();
		return true;
	}

	// Test command (TestLink copies only): the question on screen with a made-up replay, which
	// nothing tries to start; "rs.replaylink 0|1|-1" = downloading / downloaded / failed.
	bool g_devFake = false;

	void Drop(const char* why)
	{
		LOG(1, "[ReplayLinks] %s: %s\n", why, g_pending.c_str());
		g_pending.clear();
		g_mode = Mode_None;
		g_devFake = false;
	}

	void RegisterDevCommands()
	{
		static bool s_commands = false;
		if (s_commands || !TestLink::TestCopy())
			return;
		s_commands = true;
		TestLink::RegisterCommand("rs.replaylink", [](const std::string& args) {
			const int state = args.empty() ? 1 : atoi(args.c_str());
			{
				std::lock_guard<std::mutex> lock(g_itemMutex);
				g_itemState = state;
				g_itemError = state < 0 ? "The server answered 404: no replay has this id." : "";
				g_item = ReplayLibrary::Item();
				g_item.name[0] = "Heythan";
				g_item.name[1] = "Kam";
				g_item.character[0] = 0;
				g_item.character[1] = 9;
				g_item.winner = 0;
			}
			g_pending = "dev-fake-replay";
			g_pendingSince = GetTickCount64();
			g_mode = Mode_Ask;
			g_devFake = true;
		});
	}

	// A request just arrived: play it, ask, or wait for the online match to end.
	void Arrived(const std::string& file)
	{
		g_pending = file;
		g_pendingSince = GetTickCount64();
		Prefetch(file);
		LOG(1, "[ReplayLinks] request: %s\n", file.c_str());
		if (StartNow())
			return;
		// in a battle: ask (online: once the match is over); anywhere else (the game still booting,
		// a menu, a loading screen): it just plays as soon as the main menu or the theater is reached
		g_mode = InOnlineBattle() ? Mode_Deferred : InBattle() ? Mode_Ask : Mode_Queued;
		LOG(1, "[ReplayLinks] %s\n", g_mode == Mode_Ask ? "asking" : g_mode == Mode_Deferred ? "waiting for the online match to end" : "waiting for the main menu");
	}

	std::string WhereText()
	{
		if (!g_gameVals.pGameMode)
			return "";
		switch (*g_gameVals.pGameMode)
		{
		case GameMode_Training: return L("You are in Training mode.");
		case GameMode_Versus: return L("You are in a Versus match.");
		case GameMode_ReplayTheater: return L("You are watching another replay.");
		case GameMode_Online: return L("You are online.");
		default: return L("You are in a match.");
		}
	}
}

void Tick()
{
	if (BotFarm::IsWorker())
		return;
	if (!g_registerStarted.exchange(true))
	{
		// A test copy of the game (TestLink) leaves the PC's bbcfim:// alone: registering it
		// pointed every link click at the test copy until the real game started again.
		if (!TestLink::TestCopy())
			std::thread(Register).detach();
		else
			LOG(1, "[ReplayLinks] test copy: bbcfim:// not registered\n");
		std::thread(WaitForLinks).detach();
	}

	const ULONGLONG now = GetTickCount64();
	if (g_watchStarted)
	{
		bool failed = false;
		const std::string status = ReplayLibrary::Status(failed);
		if (failed)
		{
			LOG(1, "[ReplayLinks] the replay did not start: %s\n", status.c_str());
			Notify(status);
			g_watchStarted = 0;
		}
		else if (status.empty() || now - g_watchStarted > 120000)
			g_watchStarted = 0;   // playing (or long past): nothing more to say
	}
	if (g_requestReady.exchange(false))
	{
		const std::wstring request = RequestFile();
		WIN32_FILE_ATTRIBUTE_DATA attr = {};
		if (GetFileAttributesExW(request.c_str(), GetFileExInfoStandard, &attr))
		{
			std::string text, file;
			const bool read = ReadFileBytes(request, text);
			DeleteFileW(request.c_str());
			// a request left over from long ago (the game was not started by it) is dropped
			FILETIME nowFt;
			GetSystemTimeAsFileTime(&nowFt);
			const ULONGLONG age = ((((ULONGLONG)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime) -
				(((ULONGLONG)attr.ftLastWriteTime.dwHighDateTime << 32) | attr.ftLastWriteTime.dwLowDateTime)) / 10000;
			if (read && ParseRequest(text, file) && age < kRequestLifeMs)
				Arrived(file);
			else
				LOG(1, "[ReplayLinks] request ignored (%s)\n", !read ? "unreadable" : age >= kRequestLifeMs ? "too old" : "not a replay link");
		}
	}
	RegisterDevCommands();
	if (g_pending.empty() || g_devFake)
		return;
	if (g_mode == Mode_Ask)
	{
		// asking: when the battle is gone (the player left it themselves), it just plays
		if (now - g_lastCheck >= kCheckEveryMs)
		{
			g_lastCheck = now;
			if (!InBattle())
				StartNow();
		}
		return;
	}
	// a replay is waiting (queued, leaving a battle, an online match): looked at twice a second
	if (now - g_lastCheck < kCheckEveryMs)
		return;
	g_lastCheck = now;
	if (g_mode == Mode_Deferred)
	{
		if (!InOnlineBattle() && !StartNow())
			g_mode = InBattle() ? Mode_Ask : Mode_Queued;   // the online match is over
		return;
	}
	if (StartNow())
		return;
	if (g_mode == Mode_Leaving && now - g_pendingSince > 60000)
	{
		Notify(L("The replay from the website could not start: the match did not end."));
		Drop("leaving timed out");
	}
	else if (g_mode == Mode_Queued && now - g_pendingSince > 6 * 60 * 60 * 1000)
		Drop("queued replay expired");
}

bool PromptOpen()
{
	return g_promptUp;
}

// A replay being watched holds still while the question is up, so nothing is missed while
// choosing. Only a pause this made is undone - one the player made themselves stays.
static bool g_pausedReplay = false;
static void PauseReplayWhileAsking(bool asking)
{
	// Through the replay's own pause (the playback-state field its pause button sets); the
	// mod's frame freeze does not stop Replay Theater.
	if (asking && !g_pausedReplay && g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater &&
		InBattle() && ReplayPauseHud::SetPaused(true))
	{
		g_pausedReplay = true;
		LOG(1, "[ReplayLinks] replay paused while asking\n");
	}
	else if (!asking && g_pausedReplay)
	{
		g_pausedReplay = false;
		const bool resumed = ReplayPauseHud::SetPaused(false);   // only if still paused
		LOG(1, "[ReplayLinks] replay %s\n", resumed ? "resumed" : "left as it is (no longer paused)");
	}
}

void DrawPrompt()
{
	g_promptUp = false;
	PauseReplayWhileAsking(g_mode == Mode_Ask && !g_pending.empty());
	if (g_mode != Mode_Ask || g_pending.empty())
		return;
	g_promptUp = true;
	// The look of the mod's redesigned windows (LabUi), a little larger: it shows over the game
	// on its own, read from the couch.
	LabUi::Scope look;
	ImGuiIO& io = ImGui::GetIO();
	io.MouseDrawCursor = true;   // the question needs a pointer even with every other window closed
	const char* id = "Watch a replay from the website##replaylink";
	// Open at any level of the popup stack: a plain IsPopupOpen(id) looks only at the level
	// of the popup being begun, so with another popup open under it (or still on the stack)
	// it answered "not open" every frame and OpenPopup opened it again - a popup that is
	// re-opened every frame stays in its hidden first frame: the question held the keyboard
	// and Esc, but nothing showed (2026-12-16).
	if (!ImGui::IsPopupOpen(ImGui::GetID(id), ImGuiPopupFlags_AnyPopupLevel))
		ImGui::OpenPopup(id);
	LabUi::PushFontPx(ImGui::GetFontSize() * 1.25f);
	const float em = LabUi::Em();
	const float width = 440.0f * em;
	ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImVec4 solid = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	solid.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.6f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg, solid);
	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1.0f);   // the overlay's own see-through setting too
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

	// Title: the film icon, the question, close.
	const float side = ImGui::GetFrameHeight();
	bool closeClicked = false;
	{
		const ImVec2 p = ImGui::GetCursorScreenPos();
		draw->AddRectFilled(p, ImVec2(p.x + side, p.y + side), LabUi::Accent(0.18f), 6.0f * em);
		LabUi::DrawIcon(draw, LabUi::Icon_Film, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.62f, LabUi::Accent());
		ImGui::Dummy(ImVec2(side, side));
		ImGui::SameLine(0.0f, 10.0f * em);
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(L("Watch a replay from the website").c_str());
		ImGui::SameLine(width + ImGui::GetStyle().WindowPadding.x - side);
		closeClicked = LabUi::IconButton("##link_close", LabUi::Icon_Close, side, LabUi::Soft(), L("Cancel").c_str(), false);
	}
	ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(LabUi::Soft()));
	ImGui::TextWrapped("%s %s", WhereText().c_str(), L("What should happen with the replay?").c_str());
	ImGui::PopStyleColor();
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(width, 4.0f * em));

	// Who plays whom: portraits and names (once the replay is downloaded), on a row card.
	int state;
	ReplayLibrary::Item item;
	std::string error;
	{
		std::lock_guard<std::mutex> lock(g_itemMutex);
		state = g_itemState;
		item = g_item;
		error = g_itemError;
	}
	const float rowH = 72.0f * em, w = width;
	const ImVec2 o = ImGui::GetCursorScreenPos();
	draw->AddRectFilled(o, ImVec2(o.x + w, o.y + rowH), LabUi::Row(), 8.0f * em);
	if (state == 1)
	{
		const float icon = rowH - 8.0f * em;
		for (int s = 0; s < 2; ++s)
		{
			const bool right = s == 1;
			const float ix = right ? o.x + w - icon - 6.0f * em : o.x + 6.0f * em;
			CharacterIcon::Draw(draw, item.character[s], ImVec2(ix, o.y + 4.0f * em), ImVec2(ix + icon, o.y + 4.0f * em + icon), right);
			const std::string name = item.name[s].empty() ? L("Offline player") : item.name[s];
			const std::string sub = item.character[s] >= 0 ? getCharacterNameByIndexA(item.character[s]) : std::string("?");
			const ImVec2 ns = ImGui::CalcTextSize(name.c_str()), ss = ImGui::CalcTextSize(sub.c_str());
			const float gap = 8.0f * em;
			const float tx = right ? ix - gap - (std::max)(ns.x, ss.x) : ix + icon + gap;
			draw->AddText(ImVec2(right ? ix - gap - ns.x : tx, o.y + rowH * 0.5f - ns.y - 1), LabUi::Text(), name.c_str());
			draw->AddText(ImVec2(right ? ix - gap - ss.x : tx, o.y + rowH * 0.5f + 1), LabUi::Soft(), sub.c_str());
			if (item.winner == s)
			{
				// the same WIN tag as the replay database's rows
				const char* win = "WIN";
				LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
				const ImVec2 ws = ImGui::CalcTextSize(win);
				const float padX = 5.0f * em, padY = 2.0f * em;
				const float wx = right ? ix - gap - (std::max)(ns.x, ss.x) - ws.x - padX * 2 - gap : tx + (std::max)(ns.x, ss.x) + gap;
				const ImVec2 a(wx, o.y + rowH * 0.5f - ws.y * 0.5f - padY), z(wx + ws.x + padX * 2, o.y + rowH * 0.5f + ws.y * 0.5f + padY);
				draw->AddRectFilled(a, z, LabUi::Good(0.18f), 4.0f * em);
				draw->AddText(ImVec2(a.x + padX, a.y + padY), LabUi::Good(), win);
				ImGui::PopFont();
			}
		}
		// VS in a small disc, as in the replay database's rows
		LabUi::PushFontPx(ImGui::GetFontSize() * 0.8f);
		const char* vs = "VS";
		const ImVec2 vsz = ImGui::CalcTextSize(vs);
		const ImVec2 c(o.x + w * 0.5f, o.y + rowH * 0.5f);
		draw->AddCircleFilled(c, 14.0f * em, LabUi::Field(), 24);
		draw->AddText(ImVec2(c.x - vsz.x * 0.5f, c.y - vsz.y * 0.5f), LabUi::Faint(), vs);
		ImGui::PopFont();
	}
	else
	{
		// downloading, or why it could not be (wrapped inside the row: a server message can be long)
		const std::string head = state == 0 ? L("Downloading the replay...") : L("Could not download the replay:");
		const float pad = 14.0f * em, wrap = w - pad * 2;
		const ImVec2 hs = ImGui::CalcTextSize(head.c_str());
		const ImVec2 es = state == 0 ? ImVec2(0, 0) : ImGui::CalcTextSize(error.c_str(), nullptr, false, wrap);
		const float top = o.y + (rowH - hs.y - es.y) * 0.5f;
		if (state == 0)
		{
			// three dots that light in turn
			const int lit = (int)(ImGui::GetTime() * 3.0) % 3;
			for (int i = 0; i < 3; ++i)
				draw->AddCircleFilled(ImVec2(o.x + pad + 4.0f * em + i * 10.0f * em, o.y + rowH * 0.5f), 3.0f * em, i == lit ? LabUi::Accent() : LabUi::Line(), 12);
			draw->AddText(ImVec2(o.x + pad + 34.0f * em, top), LabUi::Soft(), head.c_str());
		}
		else
		{
			draw->AddText(ImVec2(o.x + pad, top), LabUi::Bad(), head.c_str());
			draw->AddText(nullptr, 0.0f, ImVec2(o.x + pad, top + hs.y), LabUi::Soft(), error.c_str(), nullptr, wrap);
		}
	}
	ImGui::Dummy(ImVec2(w, rowH));
	ImGui::Dummy(ImVec2(0, 6.0f * em));

	// Cancel / Queue / Play now, on the right, the main one last.
	std::string whyNot;
	const bool canWatch = ReplayLibrary::CanWatch(whyNot);
	const bool canLeave = canWatch || BotBuilder::CanLeaveBattleForReplay(whyNot);
	const bool playable = state != -1;
	const std::string playLabel = L("Play now"), queueLabel = L("Queue"), cancelLabel = L("Cancel");
	const float iconBtn = 42.0f * em, padX = ImGui::GetStyle().FramePadding.x * 2, gapB = 6.0f * em;
	const float total = ImGui::CalcTextSize(cancelLabel.c_str()).x + padX + gapB
		+ ImGui::CalcTextSize(queueLabel.c_str()).x + iconBtn + gapB + ImGui::CalcTextSize(playLabel.c_str()).x + iconBtn;
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, w - total));
	const bool cancel = LabUi::Button(cancelLabel.c_str()) || closeClicked || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
	ImGui::SameLine(0, gapB);
	const bool queue = LabUi::IconTextButton("##link_queue", LabUi::Icon_Calendar, queueLabel.c_str(), false, !playable);
	LabUi::ItemTip(L("Keeps playing; the replay starts when you are back at the main menu.").c_str());
	ImGui::SameLine(0, gapB);
	const bool play = LabUi::IconTextButton("##link_play", LabUi::Icon_Play, playLabel.c_str(), true, !canLeave || !playable);
	LabUi::ItemTip((!playable ? L("The replay could not be downloaded.")
		: canWatch ? L("Plays the replay now.")
		: canLeave ? L("Leaves this match and plays the replay now.")
		: L("Not from here:") + " " + whyNot + ".").c_str());

	if (g_devFake && (play || queue))
	{
		ImGui::CloseCurrentPopup();
		Drop("test prompt closed");   // a made-up replay: nothing to play
	}
	else if (play)
	{
		ImGui::CloseCurrentPopup();
		std::string why;
		if (StartNow())
			;
		else if (BotBuilder::LeaveBattleForReplay(why))
		{
			g_mode = Mode_Leaving;
			g_pendingSince = GetTickCount64();
		}
		else
		{
			Notify(L("The replay from the website could not start:") + " " + why);
			Drop("play now refused");
		}
	}
	else if (queue)
	{
		ImGui::CloseCurrentPopup();
		g_mode = Mode_Queued;
		g_pendingSince = GetTickCount64();
		Notify(L("Replay queued: it plays when you are back at the main menu."));
		LOG(1, "[ReplayLinks] queued %s\n", g_pending.c_str());
	}
	else if (cancel)
	{
		ImGui::CloseCurrentPopup();
		Drop("cancelled");
	}
	ImGui::EndPopup();
	ImGui::PopFont();   // (pushed before the popup began: popped after it ends)
}

void Unregister()
{
	RegDeleteTreeW(HKEY_CURRENT_USER, kClassKey);
	if (!IsWine())
		return;
	// Linux: the freedesktop handler, its mimeapps.list line and the handler script.
	std::string home;
	wchar_t wbuf[1024] = {};
	if (GetEnvironmentVariableW(L"WINEHOMEDIR", wbuf, 1024))
	{
		std::wstring w = wbuf;
		if (w.compare(0, 4, L"\\??\\") == 0)
			w = w.substr(4);
		home = UnixPath(w);
	}
	if (home.empty() || home[0] != '/')
		return;
	DeleteFileW(HostPath(home + "/.local/share/applications/bbcfim-link.desktop").c_str());
	DeleteFileW(GamePathW(L"BBCF_IM\\bbcfim-link.sh").c_str());
	const std::wstring mime = HostPath(home + "/.config/mimeapps.list");
	std::string text;
	if (ReadFileBytes(mime, text))
	{
		const std::string line = "x-scheme-handler/bbcfim=bbcfim-link.desktop\n";
		const size_t at = text.find(line);
		if (at != std::string::npos)
		{
			text.erase(at, line.size());
			WriteFileBytes(mime, text);
		}
	}
}
}
