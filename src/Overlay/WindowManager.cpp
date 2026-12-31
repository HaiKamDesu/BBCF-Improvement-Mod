#include "Audio/JukeboxLibrary.h"
#include "Audio/RebellionIII.h"
#include "Game/ReplayAi/BotNotes.h"
#include "Game/ReplayAi/ReplaySim.h"
#include "WindowManager.h"
#include "OverlayProfile.h"
#include "Core/Automation.h"
#include "Core/dllmain.h"
#include "Overlay/TestUi.h"
#include "Overlay/OffscreenImage.h"
#include "Window/ReplayAiWindow.h"
#include "Game/ReplayAi/BotBuilder.h"
#include "Core/LaaStress.h"
#include "Core/TestProbes.h"
#include "Core/LaaExe.h"
#include "Input/LocalInputManager.h"

#include "Branding.h"
#include "SteamAvatars.h"
#include "Palette/ColourSlotArt.h"
#include "Palette/PaletteThumbnails.h"
#include "fonts.h"
#include "NotificationBar/NotificationBar.h"
#include "WindowContainer/WindowContainer.h"
#include "Window/LogWindow.h"
#include "Window/MainWindow.h"
#include "Window/MainMenu/MainMenuNav.h"
#include "Window/MainMenu/MainMenuPages.h"
#include "Window/ReplayExtrasWindow.h"
#include "Window/PaletteEditorWindow.h"
#include "Window/PalettesConfigWindow.h"
#include "Window/NetworkSquareColorWindow.h"
#include "Window/ScrWindow.h"
#include "Window/Ranked/RankedProgressWindow.h"
#include "Window/RoomWindow.h"
#include "Window/PerfStatsWindow.h"
#include "Window/ConnectionIcons.h"
#include "Window/UnlimitedPlaybackWindow.h"
#include "Window/WinePopupWindow.h"

#include "Audio/GameMute.h"
#include "Game/EntityDiagnostics.h"
#include "Game/OnlineInputDelay.h"
#include "Game/TasManager.h"
#include "Game/ReplayPauseHud.h"
#include "Game/DesyncChecksumFix.h"
#include "Game/ReplayFiles/ReplayLinks.h"
#include "Core/FileImport.h"
#include "Overlay/Window/ReplayDBPopupWindow.h"
#include "Overlay/Window/MusicSharePopupWindow.h"
#include "Overlay/Window/SetupWizardWindow.h"
#include "Overlay/Window/DisplayConfirm.h"
#include "Overlay/Window/PartyLeavePrompt.h"
#include "Overlay/Window/ProfileRollbackPrompt.h"
#include "Network/ResultUpload.h"
#include "Overlay/Window/InterfaceSettingsPage.h"
#include "Game/gamestates.h"
#include "Game/FrameStallDiagnostics.h"
#include "Game/FrameStallWatchdog.h"
#include "Network/LobbyAvatarManager.h"
#include "Network/LobbyLinkManager.h"
#include "Game/NetplayArenaKeeper.h"
#include "Game/ReplayTakeover/ReplayTakeoverFeatureFlags.h"

#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
#include "Window/UnlimitedReplayTakeoverWindow.h"
#endif

#include "Core/HotkeyManager.h"
#include "Core/info.h"
#include "Core/InputDevices.h"
#include "Core/interfaces.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/RuntimePlatform.h"
#include "Core/Settings.h"
#include "Overlay/Seasonal.h"
#include "Core/SystemSpecsLogger.h"
#include "Core/WineCheck.h"
#include "Core/utils.h"
#include "Web/update_check.h"
#include "Web/UploadQueue.h"
#include "Audio/MusicManager.h"
#include "Audio/BgmReplacementManager.h"
#include "Updater/UpdateCoordinator.h"
#include "Overlay/Widget/StageSelectWidget.h"
#include "Overlay/Widget/MusicSelectWidget.h"
#include "Overlay/Widget/LobbyAvatarMaker.h"
#ifdef BBCF_DEV_TOOLS
#include "Overlay/Window/HatEditor/HatEditorWindow.h"
#endif
#include "Game/HatRenderer.h"

#include "imgui_utils.h"

#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>

#define DEFAULT_ALPHA 0.87f

// Mod GUI scale (ModGuiScale; the Interface page previews it while open): fonts through ImGui's main
// font scale, spacing from the style as it was first seen, scaled. Colours are kept from the live
// style (other windows change them), so only sizes come from the snapshot.
static void ApplyGuiScale()
{
	static bool s_haveBase = false;
	static ImGuiStyle s_base;
	static float s_applied = 1.0f;
	float want = InterfaceSettingsPage::PreviewGuiScale();
	if (want <= 0.0f)
		want = Settings::settingsIni.modGuiScale;
	want = (std::max)(0.5f, (std::min)(3.0f, want));
	ImGuiStyle& style = ImGui::GetStyle();
	if (!s_haveBase)
	{
		s_base = style;
		s_haveBase = true;
	}
	if (std::fabs(want - s_applied) < 0.001f)
		return;
	ImGuiStyle scaled = s_base;
	scaled.ScaleAllSizes(want);
	memcpy(scaled.Colors, style.Colors, sizeof(style.Colors));
	scaled.Alpha = style.Alpha;
	scaled.FontScaleDpi = style.FontScaleDpi;
	scaled.FontScaleMain = want;
	style = scaled;
	s_applied = want;
}


// Fixed ImGui coordinate space requested by the 'viewport' setting, or (0,0) to follow the
// game window's client size. Applied every frame in ApplyViewportOverride().
static ImVec2 g_displaySizeOverride = ImVec2(0.0f, 0.0f);

static void SetDisplaySizeOverride(float width, float height)
{
	g_displaySizeOverride = ImVec2(width, height);
}

// Renders ImGui in a fixed coordinate space instead of the window client size, and rescales
// mouse input to match. Mouse events arrive from the Win32 backend in client pixels; without
// the matching rescale, hit-testing happens in a different space than rendering.
//
// The scale is applied AT THE SOURCE, inside the Win32 backend, and must be. Re-emitting a
// corrected position here instead - which is what this function used to do, on the stated
// assumption that "our position event is the last one queued and therefore wins" - does not
// work: ImGui's input-queue trickling stops applying queued MousePos events as soon as it has
// applied a mouse button change (UpdateInputEvents, "Trickling Rule: Stop processing queued
// events if we already handled a mouse button change"). The corrected position is queued
// after the button, so on every frame that carries a click it is discarded and the click is
// hit-tested at the raw client pixel instead. When the override is smaller than the window
// that lands outside the ImGui space entirely, so hovering highlights correctly and no click
// registers anywhere. See docs/ViewportMouseScaling.md.
static void ApplyViewportOverride()
{
	if (g_displaySizeOverride.x <= 0.0f || g_displaySizeOverride.y <= 0.0f)
	{
		ImGui_ImplWin32_SetMousePosScale(1.0f, 1.0f);
		return; // stock behaviour: backend-provided client size and unscaled mouse
	}

	ImGuiIO& io = ImGui::GetIO();

	RECT rect;
	if (!GetClientRect(g_gameProc.hWndGameWindow, &rect))
	{
		return;
	}

	const float clientWidth = (float)(rect.right - rect.left);
	const float clientHeight = (float)(rect.bottom - rect.top);
	if (clientWidth <= 0.0f || clientHeight <= 0.0f)
	{
		ImGui_ImplWin32_SetMousePosScale(1.0f, 1.0f);
		return;
	}

	io.DisplaySize = g_displaySizeOverride;

	const float scaleX = g_displaySizeOverride.x / clientWidth;
	const float scaleY = g_displaySizeOverride.y / clientHeight;

	// Applies from the next message pumped, which is what makes every position event in the
	// queue - not just the last one - already be in the overridden space.
	ImGui_ImplWin32_SetMousePosScale(scaleX, scaleY);

	// Seed the position for the first frame after the scale changes, and for the case where
	// no WM_MOUSEMOVE has arrived yet. Already in overridden space, so it agrees with the
	// events the backend queues rather than competing with them. Only while the cursor is
	// actually over the client area, so the backend's own mouse-leave event stays
	// authoritative when it isn't.
	POINT pos;
	if (GetCursorPos(&pos) && ScreenToClient(g_gameProc.hWndGameWindow, &pos))
	{
		if (pos.x >= 0 && pos.y >= 0 && (float)pos.x < clientWidth && (float)pos.y < clientHeight)
		{
			io.AddMousePosEvent((float)pos.x * scaleX, (float)pos.y * scaleY);
		}
	}
}

// GetTickCount() of the last frame the overlay actually submitted to ImGui. Read by
// PassKeyboardInputToGame in hooks_bbcf.cpp, which cannot trust io.WantCaptureKeyboard on
// its own: that flag is only recomputed inside NewFrame/EndFrame, and every early return in
// Render below leaves the last value latched for as long as the overlay stays dark.
// A 32-bit tick is written and read as one instruction on x86, so no lock is needed; a
// wrap after 49 days costs at most one frame of keys reaching the game.
unsigned int g_overlayLastRenderTick = 0;

// Counted in hooks_bbcf.cpp by the wrapper around ImGui_ImplWin32_WndProcHandler.
extern unsigned int g_overlayMouseMoveMsgs;
extern unsigned int g_overlayMouseButtonMsgs;
extern unsigned int g_overlayKeyMsgs;

// Answers "mouse clicks don't register" from a log instead of from guesses. Two reports in
// a row could not be diagnosed because nothing about the overlay's input state was ever
// written down: opening the mod menu logs nothing, so a reporter's DEBUG.txt looks identical
// whether the overlay worked perfectly or swallowed every click.
//
// Cost discipline, because this runs inside the render loop of a fighting game:
//
//  - Per frame it touches ONLY values already in memory (io, the draw data ImGui just
//    produced, the modal window's own rect). No Win32 calls, no allocation - the key is
//    built into a fixed buffer and compared with strcmp.
//  - The Win32 calls that locate the real cursor (GetCursorPos / ScreenToClient /
//    GetClientRect) happen only when that cheap key has changed, or once a second for the
//    alignment probe. In a steady state - overlay closed, nothing moving - this function
//    makes no system calls at all and writes no lines.
//  - It is change-driven, and deliberately does NOT key on the cursor position or the
//    vertex count. Both change every frame and would flood the log; they are reported in
//    the line, they just never decide whether to write one.
static void LogOverlayInputState(int openWindows)
{
	ImGuiIO& io = ImGui::GetIO();

	// Valid because this is called after ImGui::Render(). "Did the overlay actually draw
	// anything" is the question that separates "a window is blocking clicks" from "a window
	// is blocking clicks and you cannot even see it", which is the case a reporter cannot
	// describe and we could not otherwise tell apart.
	const ImDrawData* const drawData = ImGui::GetDrawData();
	const int totalVtx = (drawData != nullptr) ? drawData->TotalVtxCount : -1;

	// A modal blocks every click outside itself, by design. An unanswered first-launch
	// prompt therefore makes the whole overlay unclickable, which is indistinguishable from
	// broken mouse input unless the log says so. Its rect is carried too: a modal that is
	// open but positioned outside the display is blocking input while invisible, and that
	// is the only way a user can be stuck without ever seeing what is asking them.
	ImGuiWindow* const modal = ImGui::GetTopMostPopupModal();
	const char* const modalName = (modal != nullptr) ? modal->Name : "";
	ImVec2 modalPos(0.0f, 0.0f), modalSize(0.0f, 0.0f);
	bool modalOnScreen = true;
	if (modal != nullptr)
	{
		modalPos = modal->Pos;
		modalSize = modal->Size;
		// Any overlap with the display counts as visible; a fully off-display rect does not.
		modalOnScreen =
			(modalPos.x + modalSize.x) > 0.0f && modalPos.x < io.DisplaySize.x &&
			(modalPos.y + modalSize.y) > 0.0f && modalPos.y < io.DisplaySize.y &&
			modalSize.x > 0.0f && modalSize.y > 0.0f;
	}

	// Note what is NOT in this key. The mouse button state is reported but not keyed on:
	// it flips twice per click, which measured at 1200 lines for ten minutes of ordinary
	// clicking while telling us nothing the clicksSeen bit does not already say. Same for
	// the cursor position and the vertex count.
	// WantCaptureKeyboard and ActiveId are keyed on, not just reported. They are the two
	// values that decide whether the GAME sees a keystroke at all: PassKeyboardInputToGame
	// (hooks_bbcf.cpp) skips the game's keyboard read whenever the first is set, and ImGui
	// sets it whenever a modal exists OR an item is active - so a widget that captured
	// ActiveId and never released it withholds the keyboard just as completely as a modal,
	// with nothing on screen to explain why. "The game doesn't recognise my inputs" is the
	// same bug reported from the other side, and neither could be told apart from a log.
	ImGuiContext& g = *ImGui::GetCurrentContext();
	char key[384];
	snprintf(key, sizeof(key),
		"display=%.0fx%.0f openWindows=%d capture=%d wantKb=%d activeId=0x%08X drew=%d modal='%s' "
		"modalOnScreen=%d clicksSeen=%d",
		io.DisplaySize.x, io.DisplaySize.y, openWindows,
		io.WantCaptureMouse ? 1 : 0,
		io.WantCaptureKeyboard ? 1 : 0,
		(unsigned int)g.ActiveId,
		totalVtx > 0 ? 1 : 0, modalName, modalOnScreen ? 1 : 0,
		g_overlayMouseButtonMsgs != 0 ? 1 : 0);

	static char s_lastKey[sizeof(key)] = { 0 };
	const bool keyChanged = strcmp(key, s_lastKey) != 0;

	static unsigned long long s_lastProbeMs = 0;
	static int s_lastDeltaClass = -2;
	static unsigned long long s_lastEmitMs = 0;
	static unsigned int s_suppressed = 0;
	static unsigned int s_linesWritten = 0;
	const unsigned long long nowMs = GetTickCount64();

	// Absolute guarantee, independent of what the user does with the mouse: this is a
	// diagnostic, and a couple of hundred lines is far more than enough to diagnose
	// anything. After that it says so once and goes quiet for the rest of the session.
	static const unsigned int kMaxLines = 200;
	if (s_linesWritten > kMaxLines)
	{
		return;
	}

	// Rate ceiling comes BEFORE the Win32 calls, not after. Measured the other way round it
	// still made 81k system calls in ten minutes of a cursor waved across a window edge,
	// because change-detection let every flap through to the syscalls and only the logging
	// was capped.
	const bool probeDue = (nowMs - s_lastProbeMs) >= 1000;
	const bool ceilingOpen = (nowMs - s_lastEmitMs) >= 1000;

	if (!keyChanged && !probeDue)
	{
		return; // steady state: no system calls, no line
	}
	if (keyChanged && !ceilingOpen && !probeDue)
	{
		// Hold the newest state rather than dropping it: s_lastKey is only committed once a
		// line is actually written, so this change is still pending and gets reported as
		// soon as the ceiling opens.
		++s_suppressed;
		return;
	}

	// Cursor alignment is the one thing here that needs Win32, so it is reached at most
	// about twice a second. A non-zero delta while the cursor is over the window means
	// hit-testing and rendering are in different coordinate spaces, which is what makes a
	// visible button unclickable.
	int delta = -1;
	int deltaClass = -1;
	POINT osPos = {};
	RECT client = {};
	const bool osPosKnown =
		GetCursorPos(&osPos) && ScreenToClient(g_gameProc.hWndGameWindow, &osPos) != FALSE;
	GetClientRect(g_gameProc.hWndGameWindow, &client);
	if (osPosKnown)
	{
		const int dx = (int)io.MousePos.x - osPos.x;
		const int dy = (int)io.MousePos.y - osPos.y;
		delta = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
		deltaClass = (delta <= 2) ? 0 : ((delta <= 40) ? 1 : 2);
	}

	if (probeDue)
	{
		s_lastProbeMs = nowMs;
	}

	// A probe that found nothing new stays silent.
	if (!keyChanged && deltaClass == s_lastDeltaClass)
	{
		return;
	}
	if (!ceilingOpen)
	{
		++s_suppressed;
		return;
	}

	const unsigned int suppressed = s_suppressed;
	s_suppressed = 0;
	s_lastEmitMs = nowMs;
	s_lastDeltaClass = deltaClass;
	memcpy(s_lastKey, key, sizeof(key));

	if (++s_linesWritten > kMaxLines)
	{
		LOG(1, "[OverlayInput] %u lines written; going quiet for the rest of the session. "
		       "The state above is the last one recorded.\n", kMaxLines);
		return;
	}

	static const char* const kDeltaNames[] = { "aligned", "small", "LARGE" };
	LOG(1, "[OverlayInput] %s down=%d client=%ldx%ld cursorDelta=%s(%d) imguiPos=(%.0f,%.0f) "
	       "osPos=(%ld,%ld) vtx=%d modalRect=(%.0f,%.0f)+(%.0fx%.0f) msgs move=%u button=%u key=%u suppressed=%u\n",
		key, io.MouseDown[0] ? 1 : 0,
		client.right - client.left, client.bottom - client.top,
		deltaClass < 0 ? "unknown" : kDeltaNames[deltaClass], delta,
		io.MousePos.x, io.MousePos.y,
		osPosKnown ? osPos.x : -1, osPosKnown ? osPos.y : -1,
		totalVtx,
		modalPos.x, modalPos.y, modalSize.x, modalSize.y,
		g_overlayMouseMoveMsgs, g_overlayMouseButtonMsgs, g_overlayKeyMsgs, suppressed);

	// One-shot, loud, and the line that would have answered this report on its own: a modal
	// that has been swallowing every overlay click for ten seconds is not a transient
	// prompt, it is a user who is stuck and probably cannot tell why.
	static unsigned long long s_modalSinceMs = 0;
	static bool s_modalWarned = false;
	static char s_warnedModal[128] = { 0 };
	// The website-replay question (ReplayLinks) holds the clicks and the keyboard on purpose,
	// centred on screen until it is answered: not a stuck modal, so neither warning is written.
	const bool deliberate = modal != nullptr && modalOnScreen && (ReplayLinks::PromptOpen() || FileImport::PromptOpen());
	if (modal == nullptr || deliberate)
	{
		s_modalSinceMs = 0;
		s_modalWarned = false;
	}
	else
	{
		if (s_modalSinceMs == 0 || strncmp(s_warnedModal, modalName, sizeof(s_warnedModal) - 1) != 0)
		{
			s_modalSinceMs = nowMs;
			s_modalWarned = false;
			strncpy_s(s_warnedModal, modalName, sizeof(s_warnedModal) - 1);
		}
		if (!s_modalWarned && (nowMs - s_modalSinceMs) >= 10000)
		{
			s_modalWarned = true;
			LOG(0, "[OverlayInput] Modal '%s' has blocked every overlay click for %llus "
			       "(onScreen=%d rect=(%.0f,%.0f)+(%.0fx%.0f)). Nothing else in the overlay can "
			       "be clicked until it is answered; if onScreen=0 the user cannot even see "
			       "what is asking.\n",
				modalName, (nowMs - s_modalSinceMs) / 1000, modalOnScreen ? 1 : 0,
				modalPos.x, modalPos.y, modalSize.x, modalSize.y);
		}
	}

	// The same treatment for the keyboard, which the modal warning above does not cover: a
	// stuck ActiveId withholds every keystroke from the game with no modal and nothing
	// visible at all. Reported as "I'm stuck on the title screen and the game doesn't
	// recognise my inputs", which reads like a broken keyboard hook and is not one.
	static unsigned long long s_kbSinceMs = 0;
	static bool s_kbWarned = false;
	if (!io.WantCaptureKeyboard || deliberate)
	{
		s_kbSinceMs = 0;
		s_kbWarned = false;
	}
	else
	{
		if (s_kbSinceMs == 0)
		{
			s_kbSinceMs = nowMs;
		}
		if (!s_kbWarned && (nowMs - s_kbSinceMs) >= 10000)
		{
			s_kbWarned = true;
			LOG(0, "[OverlayInput] The overlay has withheld the keyboard from the game for "
			       "%llus (modal='%s' activeId=0x%08X activeIdWindow='%s'). The game reads no "
			       "keys at all while this is set, so a keyboard player cannot move, and "
			       "cannot answer whatever is asking for it either.\n",
				(nowMs - s_kbSinceMs) / 1000, modalName, (unsigned int)g.ActiveId,
				g.ActiveIdWindow != nullptr ? g.ActiveIdWindow->Name : "<none>");
		}
	}

	// Every window ImGui actually placed this frame, by name and rect. The open-window COUNT
	// could never answer the report this exists for - "there is a small square in the corner
	// that I can't move, close or click past" - because the only thing that identifies which
	// window that is, is its name. Change-driven and hard-capped: in a steady state this
	// writes nothing.
	unsigned int layoutHash = 2166136261u;
	int placedCount = 0;
	for (int i = 0; i < g.Windows.Size; ++i)
	{
		const ImGuiWindow* const w = g.Windows[i];
		if (w == nullptr || !w->WasActive)
		{
			continue;
		}
		++placedCount;
		const unsigned int bits[] = {
			(unsigned int)(uintptr_t)w, (unsigned int)w->Pos.x, (unsigned int)w->Pos.y,
			(unsigned int)w->Size.x, (unsigned int)w->Size.y, (unsigned int)w->Flags,
			w->Collapsed ? 1u : 0u,
		};
		for (unsigned int b : bits)
		{
			layoutHash = (layoutHash ^ b) * 16777619u;
		}
	}

	static unsigned int s_lastLayoutHash = 0;
	static unsigned int s_layoutDumps = 0;
	if (layoutHash != s_lastLayoutHash && s_layoutDumps < 30)
	{
		s_lastLayoutHash = layoutHash;
		++s_layoutDumps;
		LOG(1, "[OverlayWindows] %d placed, display=%.0fx%.0f, openPopupStack=%d:\n", placedCount,
			io.DisplaySize.x, io.DisplaySize.y, g.OpenPopupStack.Size);

		// The popup stack, because BeginPopupModal only returns true when the popup sits at
		// the level the caller is at: IsPopupOpen tests OpenPopupStack[BeginPopupStack.Size].
		// Two of the mod's popup windows each calling OpenPopup every frame therefore fight
		// over level 0 - the later one evicts the earlier, whose BeginPopupModal then returns
		// false and leaves only its wrapper Begin() on screen: an empty, title-less window,
		// which is what "a small square in the corner I can't move or close" is. Whether that
		// is happening is not guessable from anything else in this log.
		for (int i = 0; i < g.OpenPopupStack.Size; ++i)
		{
			const ImGuiPopupData& popup = g.OpenPopupStack[i];
			LOG(1, "[OverlayWindows]   popup[%d] id=0x%08X window='%s' openedOnFrame=%d\n", i,
				(unsigned int)popup.PopupId,
				popup.Window != nullptr ? popup.Window->Name : "<not begun>",
				popup.OpenFrameCount);
		}
		for (int i = 0; i < g.Windows.Size; ++i)
		{
			const ImGuiWindow* const w = g.Windows[i];
			if (w == nullptr || !w->WasActive)
			{
				continue;
			}
			LOG(1, "[OverlayWindows]   '%s' pos=(%.0f,%.0f) size=(%.0fx%.0f) flags=0x%08X "
			       "collapsed=%d hidden=%d focused=%d\n",
				w->Name, w->Pos.x, w->Pos.y, w->Size.x, w->Size.y,
				(unsigned int)w->Flags, w->Collapsed ? 1 : 0, w->Hidden ? 1 : 0,
				(g.NavWindow == w) ? 1 : 0);
		}
	}
}

WindowManager* WindowManager::m_instance = nullptr;

WindowManager& WindowManager::GetInstance()
{
	if (m_instance == nullptr)
	{
		m_instance = new WindowManager();
	}
	return *m_instance;
}

// Set when Initialize gave up waiting for the init thread; Render then starts the overlay once
// that thread is done.
static bool s_overlayStartPutOff = false;

bool WindowManager::Initialize(void* hwnd, IDirect3DDevice9* device)
{
	if (m_initialized)
	{
		return true;
	}

	LOG(2, "WindowManager::Initialize\n");

	if (!hwnd)
	{
		LOG(2, "HWND not found!\n");
		return false;
	}
	if (!device)
	{
		LOG(2, "Direct3DDevice9 not found!\n");
		return false;
	}

	// The title hook can get here before the init thread has built what the windows read: on
	// 2026-12-28 the BGM replacement check took 16 s off a cold disk (168 replacements), BootInto
	// had the game at the title screen 10 s after launch, and PaletteEditorWindow's constructor
	// read palettes through a still-null PaletteManager (AV reading 0x34). Skipping the logos by
	// hand gets there nearly as fast. So wait for that state; the game is at a still title screen
	// meanwhile. If it never comes, do not build the overlay on half a mod: return, and Render
	// starts it on the first frame after the init thread is done (or a title/menu hook calls this
	// again first) - without waiting a second time.
	{
		const ULONGLONG waitStart = GetTickCount64();
		if (!WaitForModCoreInit(0))
		{
			LOG(0, "[Init] Overlay start is waiting for the init thread (settings, language, palettes)\n");
			if (s_overlayStartPutOff || !WaitForModCoreInit(60000))
			{
				s_overlayStartPutOff = true;
				LOG(0, "[Init] Init thread still not done after %llu ms; overlay start put off\n",
					GetTickCount64() - waitStart);
				return false;
			}
			LOG(0, "[Init] Init thread done after waiting %llu ms; starting the overlay\n",
				GetTickCount64() - waitStart);
		}
	}

	ImGui::CreateContext();

	// The overlay's window layout lives in menus.ini, NOT ImGui's default imgui.ini. This used to
	// be a one-line edit inside depends/imgui/imgui.cpp (IniFilename = "menus.ini"), which meant
	// updating ImGui silently reverted it and orphaned every saved window position. Set it here
	// instead so the vendored files stay pristine. Must be set before the first NewFrame(), which
	// is when ImGui loads the file. The pointer is not copied, so it needs static lifetime.
	ImGui::GetIO().IniFilename = "menus.ini";

	// Before the first frame: that file is parsed then, and a handler registered after it
	// never sees its own lines.
	PalettesConfigWindow::RegisterLayoutSettings();
	PaletteEditorWindow::RegisterLayoutSettings();
	MainMenu::RegisterLayoutSettings();
	ReplayExtras::RegisterLayoutSettings();
	RoomWindow::RegisterLayoutSettings();
	PerfStatsWindow::RegisterLayoutSettings();

	m_initialized = ImGui_ImplWin32_Init(hwnd) && ImGui_ImplDX9_Init(device);
	if (!m_initialized)
	{
		LOG(2, "ImGui backend init failed!\n");
		return false;
	}

	// The 1.53 DX9-only backend had no cursor handling at all. The Win32 backend does, and would
	// start calling SetCursor() every frame over a game that manages its own cursor. Keep the OS
	// cursor untouched; the overlay's own software cursor (io.MouseDrawCursor, set in Render())
	// stays the only cursor logic, exactly as before.
	ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

	// After the ImGui DX9 backend, which is what proves the device is usable.
	Branding::Initialize(device);
	PaletteThumbnails::Initialize(device);
	OffscreenImage::Initialize(device);
	SteamAvatars::Initialize(device);

	m_pLogger = g_imGuiLogger;

	m_pLogger->Log("[system] Initialization starting...\n");

	// So a bug report's DEBUG.txt carries hardware/software context on its own,
	// without a separate round trip asking the reporter for their specs.
	LogSystemSpecs(device);

	// No-op unless LogFrameStalls is enabled in settings.ini.
	FrameStallWatchdog::Start();

        m_windowContainer = new WindowContainer();

        const bool wineLikely = WineCheck();
        // The Wine/Proton controller prompt is gone with the gate it explained (RuntimePlatform.cpp,
        // IsSafeToUseControllerHooks); the one-time settings migration runs in BBCF_IM_Start.
        (void)wineLikely;
        const bool askWine = false;

        ImGui::StyleColorsDark();
	ImGuiStyle& style = ImGui::GetStyle();
	style.WindowBorderSize = 1;
	style.FrameBorderSize = 1;
	style.ScrollbarSize = 14;
	style.Alpha = DEFAULT_ALPHA;

	// Add default font

	float unicodeFontSize = 18;

	const int menuSize = Settings::EffectiveMenuSize();
	if (menuSize == 1)
	{
		ImFont* font = ImGui::GetIO().Fonts->AddFontFromMemoryCompressedBase85TTF(TinyFont_compressed_data_base85, 10);
		unicodeFontSize = 14;
	}
	else if (menuSize == 3)
	{
		ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(DroidSans_compressed_data, DroidSans_compressed_size, 20);
		unicodeFontSize = 25;
	}
	else if (menuSize == 4)
	{
		ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(DroidSans_compressed_data, DroidSans_compressed_size, 30);
		unicodeFontSize = 35;
	}
	else
	{
		// 13 is the size AddFontDefault picks by itself; passing it explicitly is what lets the
		// Unicode font below merge in at its own size. Left implicit, ImGui 1.92 asserts in
		// AddFont (imgui_draw.cpp "Cannot use MergeMode with an explicit reference size"), which
		// aborted every Debug build at boot. Renders the same: the flag only feeds that assert.
		ImFontConfig defaultConfig;
		defaultConfig.SizePixels = 13.0f;
		ImGui::GetIO().Fonts->AddFontDefault(&defaultConfig);
	}

	// Add Unicode font

	ImFontConfig config;
	config.MergeMode = true;
	config.OversampleH = 1;
	config.OversampleV = 1;
	config.PixelSnapH = true;

	// No glyph range is supplied on purpose. Since 1.92 the font atlas is dynamic: glyphs are
	// rasterized on demand, and a merged source supplies any codepoint the earlier source lacks.
	// That covers the Japanese set plus the Western typography GitHub release notes rely on
	// (em-dash, curly quotes, ellipsis, bullet, arrows...) without hand-maintaining ranges, and
	// without paying for an atlas full of glyphs nobody displays.
	ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(mplusMedium_compressed_data, mplusMedium_compressed_size,
		unicodeFontSize, &config);

	// The font of the pictures the mod saves (OffscreenImage: the Ghost Bot card): DroidSans with
	// M+ merged in for Japanese, the same whatever the menu size, so a card looks the same on
	// every PC. M+ is the overlay's own copy, shared (not decompressed a second time: it is
	// megabytes in a 32-bit process); the atlas is dynamic, so nothing is baked until a card asks.
	{
		const ImFontConfig& mplus = ImGui::GetIO().Fonts->Sources.back();
		void* const mplusData = mplus.FontData;
		const int mplusSize = mplus.FontDataSize;
		ImFont* cardFont = ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(DroidSans_compressed_data, DroidSans_compressed_size, 20.0f);
		if (cardFont && mplusData && mplusSize > 0)
		{
			ImFontConfig shared;
			shared.MergeMode = true;
			shared.FontDataOwnedByAtlas = false;
			ImGui::GetIO().Fonts->AddFontFromMemoryTTF(mplusData, mplusSize, 25.0f, &shared);
		}
		OffscreenImage::SetFont(cardFont);
	}


	//ImGui::GetIO().Fonts->AddFontFromMemoryCompressedTTF(DroidSans_compressed_data, DroidSans_compressed_size, 20);
	// Set up toggle buttons

	HotkeyManager::ReloadFromSettings();
	for (int i = 0; i < HotkeyManager::Hotkey_Count; ++i)
	{
		const HotkeyManager::Action action = (HotkeyManager::Action)i;
		m_pLogger->Log("[system] Hotkey '%s' bound to '%s'\n",
			HotkeyManager::DisplayName(action),
			HotkeyManager::DisplayString(HotkeyManager::GetBinding(action)).c_str());
	}

	// Load custom palettes.
	//
	// Reading them inline used to freeze the title screen for as long as the collection took
	// to come off a cold disk - 14.5 seconds in one report, with 1388 palette files. The
	// worker does that work while the game keeps drawing, and anything that needs a palette
	// before it lands blocks on it individually. palettes.ini stays synchronous: it is a
	// single file, and character select reads it straight away.

	g_interfaces.pPaletteManager->StartAsyncPaletteLoad();
	g_interfaces.pPaletteManager->LoadPaletteSettingsFile();

	MusicManager::GetInstance().Initialize();
	BgmReplacementManager::GetInstance().Initialize();

	// Calling a frame to initialize beforehand to prevent a crash upon first call of Update() if the game window is not focused.
	// Simply calling ImGui_ImplDX9_CreateDeviceObjects() might be enough too
	ImGui_ImplWin32_NewFrame();
	ImGui_ImplDX9_NewFrame();
	ImGui::NewFrame();
	ImGui::EndFrame();
	///////

	srand(time(NULL));

	StartAsyncUpdateCheck();
	// Replays kept while the database server was down: sent again from a worker thread.
	UploadQueue::Start();

	// The start-up questions. A new player (none answered yet) gets them all in the setup
	// wizard; anyone else gets a popup for each one still open, one at a time, in the order of
	// WindowContainer::ShouldDeferExclusivePopup.
	if (SetupWizardWindow::IsNewPlayer())
	{
		m_windowContainer->GetWindow<SetupWizardWindow>(WindowType_SetupWizard)->Start(askWine);
	}
	else
	{
		if (ReplayDBPopupWindow::ShouldAskAtStart())
		{
			m_windowContainer->GetWindow<ReplayDBPopupWindow>(WindowType_ReplayDBPopup)->OpenAtStart();
		}

		if (askWine)
		{
			m_windowContainer->GetWindow<WinePopupWindow>(WindowType_WinePopup)->Open();
		}

		if (MusicSharePopupWindow::ShouldAskAtStart())
		{
			m_windowContainer->GetWindow(WindowType_MusicSharePopup)->Open();
		}

		if (Settings::settingsIni.allowPaletteDownloads == -1)
		{
			m_windowContainer->GetWindow(WindowType_PaletteSharePopup)->Open();
		}

		if (LaaExe::ShouldAsk())
		{
			m_windowContainer->GetWindow(WindowType_LargeAddressPopup)->Open();
			LOG(1, "[LAA] Asking whether to run in 4 GB mode.\n");
		}
	}




	std::string notificationText = MOD_WINDOW_TITLE;
	notificationText += " ";
	notificationText += MOD_VERSION_NUM;

#ifdef _DEBUG
	notificationText += " (DEBUG)";
#endif

        g_notificationBar->AddLocalizedNotification([notificationText]() {
                const char* format = Messages.Main_window_notification_format();
                const auto& toggleButton = Settings::settingsIni.togglebutton;

                const int size = std::snprintf(nullptr, 0, format, notificationText.c_str(), toggleButton.c_str()) + 1;
                std::string formatted(static_cast<size_t>(size), ' ');
                std::snprintf(&formatted[0], static_cast<size_t>(size), format,
                        notificationText.c_str(), toggleButton.c_str());

                return formatted;
        });

	m_pLogger->Log("[system] Finished initialization\n");
	m_pLogger->LogSeparator();
	LOG(2, "Initialize end\n");

	return true;
}

void WindowManager::Shutdown()
{
	if (!m_initialized)
	{
		return;
	}

	LOG(2, "WindowManager::Shutdown\n");

	FrameStallWatchdog::Stop();
	InputDevices::Shutdown();

	SAFE_DELETE(m_windowContainer);
	delete m_instance;

	ImGui_ImplDX9_Shutdown();
	PaletteThumbnails::Shutdown();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext();
}

void WindowManager::InvalidateDeviceObjects()
{
	if (!m_initialized)
	{
		return;
	}

	LOG(2, "WindowManager::InvalidateDeviceObjects\n");
	ImGui_ImplDX9_InvalidateDeviceObjects();
	Branding::InvalidateDeviceObjects();
	// Palette thumbnails are D3DPOOL_DEFAULT, so a reset invalidates them too. They are
	// rebuilt lazily the next time the grid draws.
	PaletteThumbnails::ReleaseAll();
	SteamAvatars::ReleaseAll();
#ifdef BBCF_DEV_TOOLS
	HatEditorWindow::InvalidateDeviceObjects();   // the hat review grid's atlas pages
#endif
	HatRenderer::InvalidateDeviceObjects();   // the in-game hats' textures
}

void WindowManager::CreateDeviceObjects()
{
	if (!m_initialized)
	{
		return;
	}

	LOG(2, "WindowManager::CreateDeviceObjects\n");
	ImGui_ImplDX9_CreateDeviceObjects();
	Branding::CreateDeviceObjects();
}

void WindowManager::Render()
{
	if (!m_initialized)
	{
		// A start put off at the title (the init thread was over 60 s late) used to wait for the
		// next title/menu hook, which never comes while the player stays on the main menu - and
		// BootInto puts them there. Start it on the first frame the init thread is done instead.
		if (s_overlayStartPutOff && WaitForModCoreInit(0))
		{
			s_overlayStartPutOff = false;
			LOG(0, "[Init] Init thread done after the overlay start was put off; starting the overlay\n");
			Initialize(g_gameProc.hWndGameWindow, g_interfaces.pD3D9ExWrapper);
		}
		return;
	}
	OverlayProfile::Frame profile;

	if (!g_interfaces.pSteamApiHelper)
	{
		// This guard is the whole of the "the mod didn't load" report: everything
		// initialises, "Finished initialization" is logged, and then nothing is ever
		// drawn because the Steam interface pointers were never captured. See the
		// comment on placeSteamInitHook_detours - if the game calls SteamAPI_Init
		// before our detour lands, g_tempVals stays null, InitSteamApiWrappers builds
		// nothing, and this returns on every frame for the rest of the session.
		//
		// Say so, once. Diagnosing it otherwise means noticing that a line which is
		// only written when the detour fires ("SteamAPI_Init") is absent, which is not
		// something a reader finds by searching for what went wrong.
		static bool s_warned = false;
		if (!s_warned)
		{
			s_warned = true;
			LOG(0, "[Overlay] pSteamApiHelper is null, so the overlay will not draw for the rest "
			       "of this session. The Steam interface pointers were never captured - our "
			       "SteamAPI_Init detour was installed after the game had already called it. "
			       "This is a startup race, not a failed install: the DLL loaded and hooked "
			       "everything else. Restarting the game usually wins the race.\n");
		}
		return;
	}

	// The "return to Character Select?" confirm dialog's message id only exists in the
	// render-phase UI buffer, so the Jukebox has to sample it from here.
	GetMusicManager().PollDialogRenderPhase();
	OverlayProfile::Mark("PollDialogRenderPhase");
	GetMusicManager().NoteScene();
	OverlayProfile::Mark("NoteScene");
	GetBgmReplacements().Update();
	OverlayProfile::Mark("BgmReplacements");
	// Every frame on every screen (the game-frame hook does not run in menus): playlists ->
	// replacements and the rotation.
	JukeboxLibrary::Update();
	OverlayProfile::Mark("JukeboxLibrary (rest)");

	// Sampled here rather than from the hitbox overlay so the entity catalogue is produced whether
	// or not that window happens to be open.
	if (!BotBuilder::Busy())
		EntityDiagnostics::Update();
		OverlayProfile::Mark("EntityDiagnostics");

	// One line whenever the game changes mode or state. Cheap - two integer compares per frame -
	// and it gives anything reading the log a precise sync point, so an automated run can wait for
	// "the main menu exists" instead of sleeping for a guessed number of seconds. Every prior
	// investigation in here had to infer where the game was from side effects.
	if (g_gameVals.pGameMode && g_gameVals.pGameState)
	{
		static int s_mode = -1;
		static int s_state = -1;
		static int s_playback = -2;
		static unsigned long long s_lastBeat = 0;
		const int mode = *g_gameVals.pGameMode;
		const int state = *g_gameVals.pGameState;
		const unsigned long long now = GetTickCount64();

		// Whether a replay is paused, read from the field the game itself pauses on. A script
		// driving a pause test has no other honest way to know: a paused frame and a running
		// frame can photograph identically, which is exactly how a "fix" that stopped the pause
		// from happening at all was once mistaken for a working one.
		const int playback = (mode == GameMode_ReplayTheater) ? ReplayPauseHud::PlaybackState() : -1;

		// Whether the round announcement is over and the match is actually running. Every
		// in-match measurement needs this: for the first several seconds of a match the screen
		// is the character intro and the round banner, and anything compared there is comparing
		// two frames of an animation. There is no game state for it - gameState is 15 from the
		// moment the match loads - but the match timer is pinned until the round starts, so the
		// first tick down is the transition. Latched, because the timer also stands still during
		// a pause, and reset whenever the match is left.
		ReplaySim::OnRenderedFrame(state);
		static int s_prevTimer = -1;
		static bool s_roundLive = false;
		const int timer = (state == 15 && g_gameVals.pMatchTimer) ? *g_gameVals.pMatchTimer : -1;
		if (timer < 0)
		{
			s_roundLive = false;
		}
		else if (s_prevTimer >= 0 && timer < s_prevTimer)
		{
			s_roundLive = true;
		}
		s_prevTimer = timer;
		static bool s_prevRoundLive = false;

		// On change, and as a heartbeat. The heartbeat matters for anything scripting the
		// game: a reader that only sees transitions cannot tell "already at the title" from
		// "never got there", and would wait forever for a line that was printed before it
		// started looking.
		//
		// Half a second, not two. A script that taps a key until the mode changes has to wait
		// out a full heartbeat before it can know the last press landed, and at two seconds
		// that window was long enough to fire a second and third press - which confirmed
		// straight past the menu the script was trying to stop on. The rate only matters while
		// something is driving the game, so without automation (every player's game) it is
		// every 30 s: 7200 lines an hour was a few percent of everyone's DEBUG.txt for nothing.
		const unsigned long long beatMs = Automation::Enabled() ? 500 : 30000;
		if (mode != s_mode || state != s_state || playback != s_playback
			|| s_roundLive != s_prevRoundLive || now - s_lastBeat > beatMs)
		{
			LOG(1, "[State] gameMode=%d gameState=%d playback=%d round=%s\n",
				mode, state, playback, s_roundLive ? "live" : "intro");
			s_mode = mode;
			s_state = state;
			s_playback = playback;
			s_prevRoundLive = s_roundLive;
			s_lastBeat = now;
		}
	}

	// Mirrored per frame rather than only when the Settings window is saved, which is the one
	// moment applyRuntimeSettings covers - that left the value stale for every other way it can
	// change, a hand-edited ini among them. Copying it per frame costs a comparison and removes
	// that whole class of "the setting is on but nothing happens". Logged on change so a test can
	// say which state it actually ran in.
	{
		const int wanted = Settings::settingsIni.showHudWhenReplayPaused ? 1 : 0;
		if (wanted != g_modVals.showHudWhenReplayPaused)
		{
			g_modVals.showHudWhenReplayPaused = wanted;
			LOG(2, "[HUD] keep-the-input-display-while-paused is now %s\n", wanted ? "ON" : "off");
		}

		// AND the game mode in, because the branches being patched are not replay-specific: they
		// are the generic "and we are not paused" half of four display switches, reached in every
		// mode. Patched unconditionally, a training-mode pause would keep the input display up
		// too - which the setting explicitly promises it will not. SetEnabled only writes on a
		// real change, so this is a comparison per frame and two writes per mode transition.
		const bool inReplayTheater =
			g_gameVals.pGameMode && *g_gameVals.pGameMode == GameMode_ReplayTheater;
		ReplayPauseHud::SetEnabled(wanted != 0 && inReplayTheater);

		// Same mirror-and-gate for hiding the history columns: the branch it patches is in the
		// replay HUD function, but that function has a second caller in another mode.
		ReplayPauseHud::SetHideInputHistory(Settings::settingsIni.hideReplayInputHistory && inReplayTheater);

		// Masks the local-only burst-hit flag out of the desync checksum, only when both players
		// have the fix (mod against mod; DesyncChecksumFix.h says why). Written only on a change.
		DesyncChecksumFix::SetEnabled(DesyncChecksumFix::BothSidesHaveFix());
	}

	OverlayProfile::Mark("state block");
	if (g_interfaces.pSteamApiHelper->IsSteamOverlayActive())
	{
		return;
	}

	if (IsIconic(g_gameProc.hWndGameWindow))
	{
		return; // don't render when window is minimized, since this sometimes moves ui around
	}


	LOG(7, "WindowManager::Render\n");

	HandleButtons();
	OverlayProfile::Mark("HandleButtons");

	// Overlay self-A/B (OverlayAbTestSeconds): drop the entire ImGui pass for
	// this frame. Hotkeys above still run, so the mod stays usable; only the
	// build/submit of the overlay's draw data is removed. NewFrame and Render
	// are skipped together, which is the one thing ImGui requires - never one
	// without the other. Inert unless the setting is set.
	if (FrameStallDiagnostics::OverlayAbSkipActive())
	{
		return;
	}

	// Must be set before NewFrame so hit-testing and rendering share the same
	// coordinate space; overriding DisplaySize after NewFrame offsets mouse hitboxes
	if (Settings::settingsIni.viewport == 2)
	{
		SetDisplaySizeOverride((float)Settings::settingsIni.renderwidth, (float)Settings::settingsIni.renderheight);
	}
	else if (Settings::settingsIni.viewport == 3)
	{
		SetDisplaySizeOverride(1280.0f, 768.0f);
	}
	else
	{
		// The game's own choice of resolution. When that is not the size of the window it is
		// shown in (a 1920x1080 game on a 1600x900 screen), the overlay must be laid out in the
		// game's resolution too: laid out in window pixels it was drawn into the larger picture
		// and shrunk with it, so the menus covered only part of the screen and every click
		// landed beside what it was aimed at. Same size: no override, as before.
		float width = 0.0f, height = 0.0f;
		IDirect3DSurface9* backBuffer = nullptr;
		if (g_interfaces.pD3D9ExWrapper &&
			SUCCEEDED(g_interfaces.pD3D9ExWrapper->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) && backBuffer)
		{
			D3DSURFACE_DESC desc;
			if (SUCCEEDED(backBuffer->GetDesc(&desc)))
			{
				width = (float)desc.Width;
				height = (float)desc.Height;
			}
			backBuffer->Release();
		}
		RECT client;
		if (width > 0.0f && GetClientRect(g_gameProc.hWndGameWindow, &client) &&
			(float)(client.right - client.left) == width && (float)(client.bottom - client.top) == height)
			width = height = 0.0f;
		SetDisplaySizeOverride(width, height);
	}

	// Keys whose release the Steam overlay swallowed (its Shift+Tab) stay "held" in ImGui forever,
	// and a held Shift+Tab makes ImGui cycle focus through every widget at key-repeat rate. The game
	// side of the same problem is handled in the local input system (c5f6337); this is the overlay's.
	int releasedVks[8] = {};
	const int releasedKeys = ImGui_ImplWin32_ReleaseKeysNotHeld(releasedVks, 8);
	if (releasedKeys > 0)
	{
		char list[64] = {};
		for (int i = 0; i < releasedKeys && i < 8; ++i)
		{
			char one[8];
			sprintf_s(one, "%s0x%02X", i ? "," : "", releasedVks[i]);
			strcat_s(list, one);
		}
		LOG(1, "[OverlayInput] released %d key(s) [%s] the overlay still held but Windows has reported "
			"up for 200 ms (their release never arrived, e.g. eaten by the Steam overlay)\n", releasedKeys, list);
	}

	ImGui_ImplWin32_NewFrame();
	ImGui_ImplDX9_NewFrame();
	ApplyViewportOverride();
	ApplyGuiScale();
	TestUi::BeforeNewFrame();
	ImGui::NewFrame();
	Seasonal::NewFrame();
	OverlayProfile::Mark("NewFrame");

	// Each window answers for itself, rather than a skip list of the ones known not to want
	// a mouse. The overlays that only draw in specific game states answer no while they are
	// not drawing, which is what stops a cursor sitting on the title screen. The names are
	// logged so a capture says which window is asking, not just how many.
	ImGui::GetIO().MouseDrawCursor = false;
	int openWindowCount = 0;
	std::string cursorClaimants;
	for (auto p : m_windowContainer->GetWindows()) {
		if (!p.second) continue;
		if (p.second->WantsMouseCursor()) {
			ImGui::GetIO().MouseDrawCursor = true;
			++openWindowCount;
			if (!cursorClaimants.empty()) cursorClaimants += ", ";
			cursorClaimants += std::to_string(static_cast<int>(p.first));
		}
	}
	if (cursorClaimants != m_lastCursorClaimants) {
		LOG(1, "[OverlayCursor] windows wanting the cursor: [%s] (was [%s])\n",
			cursorClaimants.empty() ? "none" : cursorClaimants.c_str(),
			m_lastCursorClaimants.empty() ? "none" : m_lastCursorClaimants.c_str());
		m_lastCursorClaimants = cursorClaimants;
	}


	DrawAllWindows();
	OverlayProfile::Mark("DrawAllWindows (rest)");
	MainMenu::DrawFreezeToast();   // "paused by the mod, press C to unpause" while the freeze holds
	MainMenu::DrawMuteToast();     // "game muted by the mod, press Ctrl+F12 to unmute" while muted
#ifdef BBCF_DEV_TOOLS
	HatEditorWindow::Tick();         // autosave, test commands
	HatEditorWindow::DrawInGame();   // "Show hat in game": the hats on the fighters
	ColourSlotArt::DrawTestPreview(); // "ui.colours <character> [slot]": the colour-slot pictures
#endif
	BotNotes::Draw();   // Ctrl+C in a bot fight writes a note into its fight log
	OverlayProfile::Mark("HatEditor..BotNotes");

	// Hotkey-triggered save/load runs here, in the same frame phase the buttons that used to
	// be its only trigger ran in. See ScrWindow::RunPendingSaveStateRequests.
	if (ScrWindow* scr = m_windowContainer->GetWindow<ScrWindow>(WindowType_Scr))
	{
		scr->RunPendingSaveStateRequests();
	}
	// Same reason as the line above: UnlimitedPlaybackManager::Tick() runs from a naked asm
	// hook mid-frame, and the playback loop's snapshot must not be built from there.
	UnlimitedPlaybackManager::Instance().RunDeferredSetup();
	DrawRankedProgressOverlayStandalone();
	DrawNetworkSquareColorProgressStandalone();
	DrawConnectionIconsStandalone(m_windowContainer->GetWindow(WindowType_Main)->IsOpen());
	OverlayProfile::Mark("ConnectionIcons");
	DrawUnlimitedPlaybackLoopSetupIndicatorStandalone();
	RebellionIII::DrawOverGamePanel();   // the Strive panel over the game's own, while III is shown
	DrawSaveStateSetupDelayStandalone();
#if BBCF_ENABLE_UNLIMITED_REPLAY_TAKEOVER
	DrawUnlimitedReplayTakeoverSetupDelayIndicatorStandalone();
#endif
	Updater::UpdateCoordinator::GetInstance().DrawSkippedLink();

	ReplayLinks::DrawPrompt();   // a replay link from the website asking what to do (over everything)
	FileImport::DrawPrompt();    // files dropped on the window: import them?
	DisplayConfirm::Draw();      // after a display-settings restart: keep them, or they go back
	PartyLeavePrompt::Draw();    // leaving someone's listening party (Next, Stop, a CD just for me)?
	ProfileRollbackPrompt::Draw(); // the network profile came back wiped or rolled back: restore or keep
	ResultUpload::DrawQuitPrompt(); // closing while a match result is still being saved
	Seasonal::DrawGreeting();    // Dec 25 / Jan 1: a one-time greeting (popup on menus, notification elsewhere)
	g_notificationBar->DrawNotifications();
	OverlayProfile::Mark("Notifications");

	// While a Ghost Bot build plays replays the game flashes through them at high speed: the
	// screen behind the build window is darkened (flashing is rough for people with epilepsy,
	// Toby 12-21). The background list is drawn under every window and over the game.
	const bool buildPlaysReplays = BotBuilder::Busy();
	if (buildPlaysReplays)
		ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize, IM_COL32(0, 0, 0, 235));

	ReplayAiWindow::BotCardFrame();     // (its dev commands)
	OffscreenImage::BuildPending();   // a picture being saved (the Ghost Bot card): built inside the frame
	ImGui::Render();
	OverlayProfile::Mark("ImGui::Render");
	// During a Replay AI build only its window is shown: the game is just a tool playing
	// replays at high speed then. Everything was updated and laid out as always; the other
	// windows' draw lists are dropped from what gets rendered.
	if (buildPlaysReplays)
	{
		ImDrawData* drawData = ImGui::GetDrawData();
		int kept = 0;
		for (int i = 0; i < drawData->CmdLists.Size; ++i)
		{
			ImDrawList* list = drawData->CmdLists[i];
			const char* owner = list->_OwnerName ? list->_OwnerName : "";
			// The window and its children ("Replay AI###ReplayAi/..."), plus the foreground
			// list that carries the software mouse cursor.
			if (strstr(owner, "###ReplayAi") || strcmp(owner, "##Foreground") == 0 ||
				(buildPlaysReplays && strcmp(owner, "##Background") == 0))
				drawData->CmdLists[kept++] = list;
		}
		drawData->CmdLists.resize(kept);
		drawData->CmdListsCount = kept;
	}
	g_overlayLastRenderTick = GetTickCount();
	LogOverlayInputState(openWindowCount);
	ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
	OverlayProfile::Mark("RenderDrawData");
	OffscreenImage::RenderPending();   // after the overlay's render, which uploaded the glyphs it uses
	TestUi::AfterOverlay(g_interfaces.pD3D9ExWrapper);
}

void WindowManager::HandleButtons()
{
	if (!m_initialized)
	{
		return;
	}

	// The single poll site for every hotkey in the mod. Everything else in this frame -
	// the windows drawn below, the playback manager, the lobby link shortcuts - reads the
	// press edges this call computes, so they all agree on what happened this frame.
	// Gating (window focus, typing into an overlay text field) lives inside it.
	HotkeyManager::Update();

	// Keeps device state and the Controllers page live while the game is not ticking its
	// controllers (loading screens); the game's own update polls first when it is, so this is
	// usually a no-op. Keyboards stop reaching the game while an overlay text box has focus.
	LocalInput::Manager::Get().SetOverlayWantsKeyboard(ImGui::GetIO().WantTextInput);
	{
		IWindow* database = m_windowContainer->GetWindow(WindowType_ReplayBrowser);
#ifdef BBCF_DEV_TOOLS
		IWindow* hatEditor = m_windowContainer->GetWindow(WindowType_HatEditor);   // its keys (A/D, Enter, Space...) are not the game's
		const bool hatEditorOpen = hatEditor && hatEditor->IsOpen() && HatEditorWindow::Focused();
#else
		const bool hatEditorOpen = false;
#endif
		// (the bot-fight note box too: the Enter that saves a note used to pause the game)
		LocalInput::Manager::Get().SetGameInputMuted((database && database->IsOpen()) || hatEditorOpen || BotBuilder::Busy() || BotNotes::IsOpen() ||
			ReplayLinks::PromptOpen() || FileImport::PromptOpen() || DisplayConfirm::PromptOpen() || PartyLeavePrompt::MutesGame() || ProfileRollbackPrompt::PromptOpen() || ResultUpload::QuitPromptOpen() ||
			StagePickerOpen() || LobbyAvatarMaker::PickerOpen());   // their Esc closes them, and must not back out of the game's menus
	}
	LocalInput::Manager::Get().Tick(false);

	// Save states and the replay-takeover load used to read their hotkeys from inside the
	// buttons that trigger them, on mod-menu pages. That made a bind work only while the
	// menu was open on the right page. Polled here with everything else instead.
	if (ScrWindow* scr = m_windowContainer->GetWindow<ScrWindow>(WindowType_Scr))
	{
		scr->TickSaveStateHotkeys();
	}

	// One integer compare in the common case. Polled rather than pushed because the value
	// can change from the Settings window, the mod menu or settings.ini by hand, and this
	// way none of them has to remember to tell the patch about it.
	OnlineInputDelay::EnsureApplied();

	// Same reason: freezing the match, stepping a frame, and rewinding a replay were all
	// read from inside the control that draws them, so each one only worked while the mod
	// menu happened to be open on the right page.
	MainMenu::TickFreezeAndStepHotkeys();
	ReplayExtras::TickRewindHotkey();

	{
		// The replay database covers the screen over the mod menu. The menu key only puts it
		// away (with the menu): the next press brings it back where it was - its page, folder,
		// list and scroll - instead of the mod menu. Only its own Close button closes it.
		// (Put away it is closed for everything else, so the game gets its input back.)
		IWindow* browser = m_windowContainer->GetWindow(WindowType_ReplayBrowser);
		if (browser && browser->IsOpen())
			m_replayDbHiddenByToggle = false;   // shown again some other way
		IWindow* jukebox = m_windowContainer->GetWindow(WindowType_Jukebox);
		if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_ToggleMainWindow))
		{
			// The Jukebox open (from the menu or its own key): the menu key puts it away, with
			// the menu, like the Jukebox's own key does (Kam 2026-12-15).
			IWindow* party = m_windowContainer->GetWindow(WindowType_ListeningParty);
			if ((jukebox && jukebox->IsOpen()) || (party && party->IsOpen()))
			{
				if (jukebox) jukebox->Close();
				if (party) party->Close();   // the listening party window too (Kam 2026-12-15)
				m_windowContainer->GetWindow(WindowType_Main)->Close();
			}
			else if (browser && browser->IsOpen())
			{
				browser->Close();
				m_windowContainer->GetWindow(WindowType_Main)->Close();
				m_replayDbHiddenByToggle = true;
			}
			else if (browser && m_replayDbHiddenByToggle)
			{
				browser->Open();
				m_replayDbHiddenByToggle = false;
			}
			else
				m_windowContainer->GetWindow(WindowType_Main)->ToggleOpen();
		}
	}

	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_ToggleOnlineWindow))
	{
		m_windowContainer->GetWindow(WindowType_Room)->ToggleOpen();
	}

	// Ctrl+F2 by default. Modifiers match exactly, so this and plain F2 never both fire.
	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_ToggleOnlinePerformance))
	{
		if (PerfStatsWindow* stats = m_windowContainer->GetWindow<PerfStatsWindow>(WindowType_PerfStats))
			stats->ToggleFromHotkey();
	}

	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_ToggleHud) && g_gameVals.pIsHUDHidden)
	{
		*g_gameVals.pIsHUDHidden ^= 1;
	}

	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_ToggleJukebox))
	{
		IWindow* jukebox = m_windowContainer->GetWindow(WindowType_Jukebox);
		const bool opening = !jukebox->IsOpen();
		jukebox->ToggleOpen();
		if (!opening)
			if (IWindow* party = m_windowContainer->GetWindow(WindowType_ListeningParty)) party->Close();
		if (opening)
		{
			GetMusicManager().StartCustomMusicDiscovery();
		}
	}

	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_JukeboxNextTrack))
	{
		PartyLeavePrompt::NextHotkey();   // in someone's listening party: asks before leaving it
	}

	// Every sound the game makes, off / on (Audio/GameMute.h). Audio only: the Windows mixer
	// mute of this process; the game itself runs exactly the same.
	GameMute::Tick();
	if (HotkeyManager::WasPressed(HotkeyManager::Hotkey_MuteGame))
	{
		GameMute::Toggle();
	}

	// Ensures freeze always engages immediately when requested, rather than waiting
	// for the frame counter to reach whatever value it had reached the last time
	// the game was frozen and then advanced past via step-frame. Does not take effect during TAS Timeline.
	if (g_gameVals.pFrameCount)
	{
		static unsigned s_prevFrameCountForResetWatch = 0;
		if (*g_gameVals.pFrameCount < s_prevFrameCountForResetWatch && !TasManager::Instance().IsPlaybackRunning())
		{
			g_gameVals.framesToReach = 0;
		}
		s_prevFrameCountForResetWatch = *g_gameVals.pFrameCount;
	}

	// Driven from the render loop rather than the GetFrameCounter hook: that hook only
	// fires while the match frame counter advances, so it ticks in training but is dead
	// on the online room screen -- exactly where copying a room link has to work.
	LobbyLinkManager::GetInstance().Tick();

	// Puts the 100 MB address-space reserve back after the netplay arena or a big file
	// buffer had to be given it. Cheap: one atomic load on almost every frame.
	TickNetplayArenaKeeper();
	LaaStress::Tick();
	TestProbes::OnRenderFrame();

	// Same reason as above: the lobby avatar only exists on menu screens, where the frame
	// counter hook never fires.
	LobbyAvatarManager::GetInstance().Tick();
}

void WindowManager::DrawAllWindows() const
{
	// While a Replay AI bot is being built its window is always up. Every other window still
	// runs as usual (several do per-frame bookkeeping that game hooks rely on); they are only
	// kept off the screen, by HideAllButReplayAi after ImGui::Render.
	// (The Replay AI window draws its small progress window from Update whether or not its
	// wizard is open.)
	for (const auto& window : m_windowContainer->GetWindows())
	{
		if (!window.second)
		{
			continue;
		}
		window.second->Update();
		OverlayProfile::Mark("window", static_cast<int>(window.first));
	}
}
