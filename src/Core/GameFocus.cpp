#include "GameFocus.h"

#include "interfaces.h"
#include "logger.h"
#include "Input/LocalInputManager.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace
{
	std::atomic<bool> g_started{ false };
	HWND g_game = nullptr;
	// Posted by the watch thread to the game window when it is its thread's active window with
	// no keyboard focus; handled on the game thread by OnGameWindowMessage (SetFocus is
	// thread-local, so only the game thread can give the focus back).
	UINT g_repairMessage = 0;
	// Dev test (focus.lose): repair a hidden test copy's window too.
	std::atomic<bool> g_testAllowHidden{ false };
	DWORD g_gameThread = 0;
	ULONGLONG g_startMs = 0;

	// The game's app object (App_Get, 0x0043BAF0) is a static at 0x00A5A500 (image base
	// 0x00400000); +0xD0 is "application active", written only by WM_ACTIVATEAPP and read only
	// by the keyboard poll (docs/Decompilation/Controllers.md A5). Static storage, so it can be
	// read at any time; it is 0 until the object is constructed.
	constexpr uintptr_t kAppObjectRva = 0x0065A500;
	constexpr uintptr_t kAppActiveOffset = 0xD0;

	int AppActiveFlag()
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		return *reinterpret_cast<volatile int*>(base + kAppObjectRva + kAppActiveOffset);
	}

	double Seconds()
	{
		return static_cast<double>(GetTickCount64() - g_startMs) / 1000.0;
	}

	// "game", "null", or "0x... <class> (this process, thread N)" / "(pid N)".
	void Describe(HWND hwnd, char* out, size_t size)
	{
		if (hwnd == nullptr)
		{
			strcpy_s(out, size, "null");
			return;
		}
		if (hwnd == g_game)
		{
			strcpy_s(out, size, "game");
			return;
		}
		char cls[64] = {};
		if (GetClassNameA(hwnd, cls, sizeof(cls)) == 0)
			strcpy_s(cls, "?");
		DWORD pid = 0;
		const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
		if (pid == GetCurrentProcessId())
			_snprintf_s(out, size, _TRUNCATE, "0x%p '%s' (this process, thread %lu)", hwnd, cls, tid);
		else
			_snprintf_s(out, size, _TRUNCATE, "0x%p '%s' (pid %lu)", hwnd, cls, pid);
	}

	struct State
	{
		HWND foreground = nullptr;
		HWND active = nullptr;   // the game thread's active window
		HWND focus = nullptr;    // the game thread's keyboard focus
		bool visible = false;
		bool enabled = false;
		bool iconic = false;
		bool topmost = false;
		int appActive = 0;
		int modKeyboards = -1;

		bool operator==(const State& o) const
		{
			return foreground == o.foreground && active == o.active && focus == o.focus && visible == o.visible &&
				enabled == o.enabled && iconic == o.iconic && topmost == o.topmost && appActive == o.appActive &&
				modKeyboards == o.modKeyboards;
		}
	};

	State Sample()
	{
		State s;
		s.foreground = GetForegroundWindow();
		GUITHREADINFO info = {};
		info.cbSize = sizeof(info);
		if (GetGUIThreadInfo(g_gameThread, &info))
		{
			s.active = info.hwndActive;
			s.focus = info.hwndFocus;
		}
		s.visible = IsWindowVisible(g_game) != FALSE;
		s.enabled = IsWindowEnabled(g_game) != FALSE;
		s.iconic = IsIconic(g_game) != FALSE;
		s.topmost = (GetWindowLongW(g_game, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
		s.appActive = AppActiveFlag();
		s.modKeyboards = LocalInput::Manager::Get().IsActive() ? LocalInput::Manager::Get().KeyboardFocusState() : -2;
		return s;
	}

	void LogState(const State& s)
	{
		char fg[160], active[160], focus[160];
		Describe(s.foreground, fg, sizeof(fg));
		Describe(s.active, active, sizeof(active));
		Describe(s.focus, focus, sizeof(focus));
		LOG(1, "[Focus] +%.3fs foreground=%s | game thread: active=%s focus=%s | game window visible=%d enabled=%d "
			"minimized=%d topmost=%d | game 'app active'=%d | mod keyboards=%s\n",
			Seconds(), fg, active, focus, s.visible, s.enabled, s.iconic, s.topmost, s.appActive,
			s.modKeyboards == -2 ? "n/a" : s.modKeyboards == 0 ? "OFF (focus lost)" : "on");
	}

	// The states in which the keyboard does not reach the game although it is in front.
	const char* Problem(const State& s)
	{
		if (s.foreground != g_game)
			return nullptr;   // another window has the foreground: no keyboard is expected
		if (!s.enabled)
			return "the game window is in front but DISABLED (clicks make the error sound, no keyboard)";
		if (s.focus == nullptr)
			return "the game window is in front but nothing has the keyboard focus (keys arrive as system keys and make the error sound)";
		if (s.focus != g_game)
			return "the game window is in front but another window has the keyboard focus";
		if (s.appActive == 0)
			return "the game window is in front but the game's 'app active' flag is 0 (its keyboard poll is off)";
		if (s.modKeyboards == 0)
			return "the game window is in front but the mod's keyboard gate is off (last focus message was a loss)";
		return nullptr;
	}

	// The game window is its thread's active window but nothing has the keyboard focus: keys go
	// to DefWindowProc as system keys and each one makes the error sound. See the comment above
	// OnGameWindowMessage for how the game gets there.
	bool FocusLost(const State& s)
	{
		return s.active == g_game && s.focus == nullptr && !s.iconic && (s.visible || g_testAllowHidden.load());
	}

	DWORD WINAPI WatchThread(LPVOID)
	{
		State last;
		ULONGLONG lastRepairPostMs = 0;
		bool repairPostLogged = false;
		bool first = true;
		const char* problem = nullptr;
		ULONGLONG problemSinceMs = 0;
		bool problemLogged = false;
		while (IsWindow(g_game))
		{
			const State now = Sample();
			if (first || !(now == last))
			{
				LogState(now);
				last = now;
				first = false;
			}
			const ULONGLONG t = GetTickCount64();
			if (FocusLost(now))
			{
				// Every 500 ms while it lasts: the post is dropped until the game's WndProc hook is
				// in place (late-attach boots place it seconds after the window is shown).
				if (g_repairMessage != 0 && t - lastRepairPostMs >= 500)
				{
					lastRepairPostMs = t;
					PostMessageW(g_game, g_repairMessage, 0, 0);
					if (!repairPostLogged)
						LOG(1, "[Focus] +%.3fs the game window is active with no keyboard focus: asking the game thread to give it back\n", Seconds());
					repairPostLogged = true;
				}
			}
			else
				repairPostLogged = false;
			const char* p = Problem(now);
			if (p != problem)
			{
				if (problem != nullptr && problemLogged)
					LOG(1, "[Focus] +%.3fs problem over after %llu ms\n", Seconds(), t - problemSinceMs);
				problem = p;
				problemSinceMs = t;
				problemLogged = false;
			}
			else if (problem != nullptr && !problemLogged && t - problemSinceMs >= 1000)
			{
				LOG(0, "[Focus] +%.3fs PROBLEM for 1 s: %s\n", Seconds(), problem);
				problemLogged = true;
			}
			// Fine-grained through the boot, where the trouble is (the wrong-window / dead-keyboard
			// boots); once a second afterwards, which still catches a focus problem that lasts.
			Sleep(GetTickCount64() - g_startMs < 180000 ? 50 : 1000);
		}
		return 0;
	}

	const char* MessageName(UINT msg)
	{
		switch (msg)
		{
		case WM_ACTIVATE: return "WM_ACTIVATE";
		case WM_ACTIVATEAPP: return "WM_ACTIVATEAPP";
		case WM_SETFOCUS: return "WM_SETFOCUS";
		case WM_KILLFOCUS: return "WM_KILLFOCUS";
		case WM_SHOWWINDOW: return "WM_SHOWWINDOW";
		case WM_ENABLE: return "WM_ENABLE";
		case WM_WINDOWPOSCHANGED: return "WM_WINDOWPOSCHANGED";
		case WM_MOUSEACTIVATE: return "WM_MOUSEACTIVATE";
		default: return nullptr;
		}
	}
}

namespace GameFocus
{
	void Start(HWND gameWindow)
	{
		if (gameWindow == nullptr)
			return;
		if (g_started.exchange(true))
		{
			// The game window was corrected (see AdoptGameWindow): follow the new one.
			g_gameThread = GetWindowThreadProcessId(gameWindow, nullptr);
			g_game = gameWindow;
			LOG(1, "[Focus] now watching 0x%p (thread %lu)\n", gameWindow, g_gameThread);
			return;
		}
		g_game = gameWindow;
		g_gameThread = GetWindowThreadProcessId(gameWindow, nullptr);
		g_startMs = GetTickCount64();
		g_repairMessage = RegisterWindowMessageW(L"BBCF_IM_GameFocusRepair");
		LOG(1, "[Focus] watching the game window 0x%p (thread %lu); times below are from now\n", gameWindow, g_gameThread);
		const HANDLE thread = CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);
		if (thread)
			CloseHandle(thread);
	}

	void OnSentMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		if (!g_started.load(std::memory_order_relaxed))
			return;
		if (msg == WM_SETCURSOR)
		{
			// HTERROR on a button press is the click DefWindowProc answers with MessageBeep:
			// the window under the cursor is disabled (or its hit test said so).
			const UINT hit = LOWORD(lParam);
			const UINT mouse = HIWORD(lParam);
			if (hit != static_cast<WORD>(HTERROR))
				return;
			if (mouse != WM_LBUTTONDOWN && mouse != WM_RBUTTONDOWN && mouse != WM_MBUTTONDOWN && mouse != WM_XBUTTONDOWN)
				return;
			static int s_logged = 0;
			if (s_logged++ >= 40)
				return;
			char target[160];
			Describe(hwnd, target, sizeof(target));
			LOG(0, "[Focus] +%.3fs click refused (HTERROR, Windows plays the error sound) on %s; game window enabled=%d\n",
				Seconds(), target, IsWindowEnabled(g_game) ? 1 : 0);
			return;
		}
		const char* name = MessageName(msg);
		if (name == nullptr)
			return;
		if (msg == WM_WINDOWPOSCHANGED)
		{
			const WINDOWPOS* pos = reinterpret_cast<const WINDOWPOS*>(lParam);
			if (pos == nullptr || (pos->flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)) == 0)
				return;   // only shows and hides: moves and z-order changes are too many
			char who[160];
			Describe(hwnd, who, sizeof(who));
			LOG(1, "[Focus] +%.3fs %s %s to %s (flags 0x%X)\n", Seconds(), name,
				(pos->flags & SWP_SHOWWINDOW) ? "SHOW" : "HIDE", who, pos->flags);
			return;
		}
		if (msg == WM_MOUSEACTIVATE)
		{
			static int s_logged = 0;
			if (s_logged++ >= 40)
				return;
		}
		char who[160], other[160] = "";
		Describe(hwnd, who, sizeof(who));
		switch (msg)
		{
		case WM_ACTIVATE:
			Describe(reinterpret_cast<HWND>(lParam), other, sizeof(other));
			LOG(1, "[Focus] +%.3fs WM_ACTIVATE %s to %s (other window %s)\n", Seconds(),
				LOWORD(wParam) == WA_INACTIVE ? "INACTIVE" : LOWORD(wParam) == WA_CLICKACTIVE ? "CLICKACTIVE" : "ACTIVE",
				who, other);
			break;
		case WM_ACTIVATEAPP:
			LOG(1, "[Focus] +%.3fs WM_ACTIVATEAPP %d to %s (other thread %lu)\n", Seconds(), wParam ? 1 : 0, who,
				static_cast<unsigned long>(lParam));
			break;
		case WM_SETFOCUS:
		case WM_KILLFOCUS:
			Describe(reinterpret_cast<HWND>(wParam), other, sizeof(other));
			LOG(1, "[Focus] +%.3fs %s to %s (%s %s)\n", Seconds(), name, who, msg == WM_SETFOCUS ? "from" : "to", other);
			break;
		default:
			LOG(1, "[Focus] +%.3fs %s to %s (wParam 0x%X lParam 0x%X)\n", Seconds(), name, who,
				static_cast<unsigned>(wParam), static_cast<unsigned>(lParam));
			break;
		}
	}

	// The game hides its window and shows it again whenever it applies a display mode
	// (FUN_0043CB00 / FUN_0043B780: SW_HIDE, SetWindowLong, SetWindowPos, SW_SHOW), which it does
	// once at every boot when the saved mode replaces the 1280x768 window it was created with.
	// Hiding the focused window sends it WM_KILLFOCUS and leaves the thread's focus on nothing.
	// The focus only comes back through DefWindowProc's WM_ACTIVATE, i.e. if the show (or the
	// SetWindowPos before it) re-activates the window - and Windows refuses that activation when
	// the game is not the foreground app at that moment (launched in the background, or the
	// player clicked another window while it booted). The window then stays its thread's active
	// window with no focus: a click brings it to the front without any activation message (it is
	// already the active window), so nothing ever calls SetFocus. Keystrokes then arrive as
	// WM_SYSKEYDOWN/WM_SYSCHAR to the focus-less active window, DefWindowProc answers each with
	// the error sound, and the mod's keyboards stay off (their last focus message was the loss).
	// Only alt-tab out and back fixes it: deactivation clears the active window, and the next
	// activation is a real one with WM_ACTIVATE. Vanilla behaviour; the mod's keyboard gate made it
	// a dead keyboard instead of a beeping, half-working one.
	//
	// The fix does what that WM_ACTIVATE would have done: the focus goes back to the game window
	// when it is its thread's active window and nothing has the focus. SetFocus is thread-local:
	// it never brings the game to the front or takes anything from another app. Two triggers:
	// the re-show itself, and the watch thread's repair message. The second one is what catches
	// boots where the mod's WndProc hook was placed after the re-show (the D3D device reached
	// the mod through the late attach, 3 s after the window appeared: Kam's 12-29 boot, 11 s of
	// beeping keys until he alt-tabbed).
	static void GiveFocusBack(const char* why)
	{
		const HWND game = g_gameProc.hWndGameWindow;
		if (game == nullptr || GetActiveWindow() != game || GetFocus() != nullptr || IsIconic(game))
			return;
		if (!IsWindowVisible(game) && !g_testAllowHidden.load())
			return;
		SetFocus(game);
		LOG(1, "[GameWindow] %s as the active window with no keyboard focus (%s the foreground): focus "
			"given back to it (%s)\n", why, GetForegroundWindow() == game ? "it is" : "it is NOT",
			GetFocus() == game ? "ok" : "FAILED");
	}

	void OnGameWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam)
	{
		(void)wParam;
		if (msg == g_repairMessage && g_repairMessage != 0)
		{
			GiveFocusBack("found by the focus watch");
			return;
		}
		if (msg != WM_WINDOWPOSCHANGED)
			return;
		const WINDOWPOS* pos = reinterpret_cast<const WINDOWPOS*>(lParam);
		const HWND game = g_gameProc.hWndGameWindow;
		if (pos == nullptr || (pos->flags & SWP_SHOWWINDOW) == 0 || game == nullptr || pos->hwnd != game)
			return;
		GiveFocusBack("shown again");
	}

	void LoseFocusForTest()
	{
		const HWND game = g_gameProc.hWndGameWindow;
		if (game == nullptr)
			return;
		g_testAllowHidden = true;
		const HWND previousActive = SetActiveWindow(game);
		SetFocus(nullptr);
		LOG(1, "[Focus] test: focus taken away (active was %p, now %p; focus now %p)\n", previousActive,
			GetActiveWindow(), GetFocus());
	}

	void OnTopLevelWindowCreated(HWND hwnd, LPCWSTR className, DWORD style, DWORD exStyle, HMODULE callerModule)
	{
		static std::atomic<int> s_logged{ 0 };
		if (hwnd == nullptr || s_logged.fetch_add(1) >= 64)
			return;
		char cls[96] = {};
		if (className == nullptr || IS_INTRESOURCE(className))
			_snprintf_s(cls, sizeof(cls), _TRUNCATE, "#%u", static_cast<unsigned>(reinterpret_cast<uintptr_t>(className)));
		else
			WideCharToMultiByte(CP_UTF8, 0, className, -1, cls, sizeof(cls) - 1, nullptr, nullptr);
		char module[MAX_PATH] = "?";
		if (callerModule)
		{
			char path[MAX_PATH] = {};
			if (GetModuleFileNameA(callerModule, path, MAX_PATH))
			{
				const char* slash = strrchr(path, '\\');
				strcpy_s(module, slash ? slash + 1 : path);
			}
		}
		LOG(1, "[Focus] top-level window 0x%p created: class '%s' style 0x%08lX exstyle 0x%08lX visible=%d, thread %lu, by %s\n",
			hwnd, cls, style, exStyle, IsWindowVisible(hwnd) ? 1 : 0, GetCurrentThreadId(), module);
	}
}
