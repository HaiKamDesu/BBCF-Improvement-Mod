#include "TestUi.h"

#ifdef BBCF_DEV_TOOLS
#include "Core/GameFocus.h"
#include "Core/HotkeyManager.h"
#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/Settings.h"
#include "Game/gamestates.h"
#include "Game/StageCatalog.h"
#include "Network/TestLink.h"
#include "Overlay/Widget/JukeboxNowPlaying.h"
#include "Overlay/Window/MainMenu/MainMenuNav.h"
#include "Overlay/Window/MainWindow.h"
#include "Overlay/Window/Ranked/RankedProgressWindow.h"
#include "Overlay/Window/ReplayBrowserWindow.h"
#include "Overlay/WindowManager.h"
#include "Overlay/WindowContainer/WindowType.h"

#include <imgui.h>
#include <d3d9.h>
#include <deque>
#include <fstream>
#include <string>
#include <vector>

namespace TestUi
{
namespace
{
	struct Step { float x, y; int button; bool down; bool move; };
	std::deque<Step> g_steps;
	struct KeyStep { ImGuiKey key; bool ctrl; bool down; bool shift = false; };
	std::deque<KeyStep> g_keys;   // "ui.key ctrl+c": pressed one frame, released the next
	bool g_driving = false;       // the mouse is ours (until ui.release)
	float g_x = -1.0f, g_y = -1.0f;
	std::string g_shotPath;
	bool g_registered = false;
	// "stage.clean 1": the match without the HUD and with both characters drawn at scale 0, so
	// a shot shows only the stage (how the stage pictures the game has none for were made).
	bool g_stageClean = false;
	std::string g_typed;   // "ui.type": characters still to type, one per frame
	float g_wheel = 0.0f;  // "ui.wheel": notches still to scroll, once the mouse is there
	bool g_dragAlt = false;
	bool g_wheelCtrl = false;   // "ui.wheel x y n ctrl": Ctrl held for that scroll
	bool g_wheelCtrlRelease = false;   // "ui.drag ... alt": Alt held for the whole drag
	// "hotkey.capture <ms> [iniKey]": a rebind prompt listening for that long; what it catches
	// is logged and, with an ini key, assigned to that action.
	ULONGLONG g_captureUntil = 0;
	std::string g_captureAction;

	void Register()
	{
		if (g_registered || !TestLink::TestCopy()) return;
		g_registered = true;
		TestLink::RegisterCommand("ui.menu", [](const std::string& a) {
			MainMenu::GoToPage((MainMenu::PageId)atoi(a.c_str()));
			if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_Main)) w->Open();
		});
		TestLink::RegisterCommand("ui.jukebox", [](const std::string&) { JukeboxUi::OpenJukebox(false); });
		TestLink::RegisterCommand("ui.close", [](const std::string&) {
			for (int t : { (int)WindowType_Main, (int)WindowType_Jukebox })
				if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow((WindowType_)t)) w->Close();
		});
		TestLink::RegisterCommand("ui.move", [](const std::string& a) {
			float x = 0, y = 0;
			if (sscanf_s(a.c_str(), "%f %f", &x, &y) == 2) { g_driving = true; g_steps.push_back({ x, y, 0, false, true }); }
		});
		TestLink::RegisterCommand("ui.click", [](const std::string& a) {
			float x = 0, y = 0;
			char b[8] = {};
			const int n = sscanf_s(a.c_str(), "%f %f %7s", &x, &y, b, (unsigned)sizeof(b));
			if (n < 2) return;
			const int button = (n == 3 && b[0] == 'r') ? 1 : 0;
			g_driving = true;
			g_steps.push_back({ x, y, button, false, true });
			g_steps.push_back({ x, y, button, true, false });
			g_steps.push_back({ x, y, button, false, false });
		});
		TestLink::RegisterCommand("ui.dclick", [](const std::string& a) {
			float x = 0, y = 0;
			if (sscanf_s(a.c_str(), "%f %f", &x, &y) != 2) return;
			g_driving = true;
			g_steps.push_back({ x, y, 0, false, true });
			for (int k = 0; k < 2; ++k) { g_steps.push_back({ x, y, 0, true, false }); g_steps.push_back({ x, y, 0, false, false }); }
		});
		// "ui.drag x1 y1 x2 y2 [r|alt]": press at the first point, move there in steps, release.
		TestLink::RegisterCommand("ui.drag", [](const std::string& a) {
			float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
			char b[8] = {};
			const int n = sscanf_s(a.c_str(), "%f %f %f %f %7s", &x1, &y1, &x2, &y2, b, (unsigned)sizeof(b));
			if (n < 4) return;
			const int button = (n == 5 && b[0] == 'r') ? 1 : 0;
			g_dragAlt = n == 5 && b[0] == 'a';
			g_driving = true;
			g_steps.push_back({ x1, y1, button, false, true });
			g_steps.push_back({ x1, y1, button, true, false });
			for (int i = 1; i <= 8; ++i)
				g_steps.push_back({ x1 + (x2 - x1) * i / 8.0f, y1 + (y2 - y1) * i / 8.0f, button, false, true });
			g_steps.push_back({ x2, y2, button, false, false });
		});
		TestLink::RegisterCommand("ui.party", [](const std::string&) {
			if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow(WindowType_ListeningParty)) w->Open();
		});
		TestLink::RegisterCommand("ui.key", [](const std::string& a) {
			// "ctrl+c", "ctrl+v", "shift+e", "delete", "a".."z", "enter", "space", "left"/"right"/"up"/"down", "[", "]"
			std::string k = a;
			bool ctrl = false, shift = false;
			for (bool more = true; more;)
			{
				more = false;
				if (k.rfind("ctrl+", 0) == 0) { ctrl = more = true; k = k.substr(5); }
				if (k.rfind("shift+", 0) == 0) { shift = more = true; k = k.substr(6); }
			}
			ImGuiKey key = ImGuiKey_None;
			if (k.size() == 1 && k[0] >= 'a' && k[0] <= 'z') key = (ImGuiKey)(ImGuiKey_A + (k[0] - 'a'));
			else if (k == "delete") key = ImGuiKey_Delete;
			else if (k == "escape") key = ImGuiKey_Escape;
			else if (k == "enter") key = ImGuiKey_Enter;
			else if (k == "space") key = ImGuiKey_Space;
			else if (k == "left") key = ImGuiKey_LeftArrow;
			else if (k == "right") key = ImGuiKey_RightArrow;
			else if (k == "up") key = ImGuiKey_UpArrow;
			else if (k == "down") key = ImGuiKey_DownArrow;
			else if (k == "[") key = ImGuiKey_LeftBracket;
			else if (k == "]") key = ImGuiKey_RightBracket;
			if (key == ImGuiKey_None) return;
			g_keys.push_back({ key, ctrl, true, shift });
			g_keys.push_back({ key, ctrl, false, shift });
		});
		// "ui.open <WindowType number>" opens any window (WindowContainer/WindowType.h);
		// "ui.ranked <action bits>" the ranked windows (RankedMainMenuAction: 1 ladder,
		// 2 rules selector, 8 leaderboard, 16 rank history).
		TestLink::RegisterCommand("ui.open", [](const std::string& a) {
			if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow((WindowType_)atoi(a.c_str()))) w->Open();
		});
		// "ui.closew <WindowType number>" closes any window.
		TestLink::RegisterCommand("ui.closew", [](const std::string& a) {
			if (IWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow((WindowType_)atoi(a.c_str()))) w->Close();
		});
		// "ui.dbprofile <steamid64>": the replay database profile of an account, opened the way
		// the Steam user menu's "Replay database profile" opens it.
		TestLink::RegisterCommand("ui.dbprofile", [](const std::string& a) {
			if (ReplayBrowserWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow<ReplayBrowserWindow>(WindowType_ReplayBrowser))
				w->OpenProfileOf(_strtoui64(a.c_str(), nullptr, 10), -1);
		});
		TestLink::RegisterCommand("ui.ranked", [](const std::string& a) { OpenRankedFromMainMenu((uint32_t)strtoul(a.c_str(), nullptr, 10)); });
		// "ui.hotkey <binding>" ("Ctrl+F12", "F3"): that key held for 3 frames as far as the mod's
		// hotkeys can tell, focus or not - presses a hotkey, or answers a rebind prompt.
		TestLink::RegisterCommand("ui.hotkey", [](const std::string& a) {
			HotkeyManager::InjectKeysForTest(HotkeyManager::BindingFromString(a), 3);
		});
		TestLink::RegisterCommand("hotkey.focus", [](const std::string& a) {
			HotkeyManager::HoldFocusForTest((unsigned int)strtoul(a.c_str(), nullptr, 10));
		});
		TestLink::RegisterCommand("hotkey.capture", [](const std::string& a) {
			const size_t sp = a.find(' ');
			g_captureUntil = GetTickCount64() + strtoul(a.c_str(), nullptr, 10);
			g_captureAction = sp == std::string::npos ? std::string() : a.substr(sp + 1);
			HotkeyManager::BeginCapture();
			LOG(1, "[TestUi] capture: listening\n");
		});
		// "focus.lose": the game window active with no keyboard focus (the boot-time beeping keys).
		TestLink::RegisterCommand("focus.lose", [](const std::string&) { GameFocus::LoseFocusForTest(); });
		TestLink::RegisterCommand("ui.release", [](const std::string&) { g_driving = false; g_steps.clear(); });
		TestLink::RegisterCommand("ui.shot", [](const std::string& path) { g_shotPath = path; });
		// "ui.guiscale <f>": the Mod GUI scale for this session (settings.ini untouched), applied next frame.
		// "ui.settings": the F1 menu with the Settings window open on it.
		TestLink::RegisterCommand("ui.settings", [](const std::string&) {
			if (MainWindow* w = WindowManager::GetInstance().GetWindowContainer()->GetWindow<MainWindow>(WindowType_Main)) { w->Open(); w->RequestSettings(); }
		});
		TestLink::RegisterCommand("ui.guiscale", [](const std::string& a) { Settings::settingsIni.modGuiScale = (float)atof(a.c_str()); });
		// "ui.type <text>": typed into the focused text box; "ui.wheel <x> <y> <notches>" (+ up).
		TestLink::RegisterCommand("ui.type", [](const std::string& text) { g_typed += text; });
		TestLink::RegisterCommand("ui.wheel", [](const std::string& a) {
			float x = 0, y = 0, n = 0;
			char mod[8] = {};
			const int got = sscanf_s(a.c_str(), "%f %f %f %7s", &x, &y, &n, mod, (unsigned)sizeof(mod));
			if (got < 3) return;
			g_driving = true;
			g_steps.push_back({ x, y, 0, false, true });
			g_wheel += n;
			g_wheelCtrl = got == 4 && mod[0] == 'c';
		});
		// "stage.pick <name>": the character select's stage cursor on the first catalogue stage
		// whose name starts with <name> (hidden stages too), as the stage picker does.
		TestLink::RegisterCommand("stage.pick", [](const std::string& name) {
			for (int i = 0; i < StageCatalog::Count(); ++i)
			{
				const StageCatalog::Stage& st = StageCatalog::Get(i);
				if (!name.empty() && _strnicmp(st.name, name.c_str(), name.size()) == 0)
				{
					StageCatalog::Pick(i);
					LOG(1, "[TestUi] stage.pick: %s (catalogue %d, cursor %d,%d, hidden id %d)\n", st.name, i, st.x, st.y, st.hiddenStageId);
					return;
				}
			}
			LOG(1, "[TestUi] stage.pick: no stage named %s\n", name.c_str());
		});
		TestLink::RegisterCommand("stage.clean", [](const std::string& on) {
			g_stageClean = on != "0";
			LOG(1, "[TestUi] stage.clean %d\n", (int)g_stageClean);
		});
	}

	bool SaveBmp(IDirect3DDevice9* device, const std::string& path)
	{
		IDirect3DSurface9* rt = nullptr;
		if (FAILED(device->GetRenderTarget(0, &rt)) || !rt) return false;
		D3DSURFACE_DESC d = {};
		rt->GetDesc(&d);
		IDirect3DSurface9* src = rt;
		IDirect3DSurface9* resolved = nullptr;
		if (d.MultiSampleType != D3DMULTISAMPLE_NONE)
		{
			if (FAILED(device->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr)) ||
				FAILED(device->StretchRect(rt, nullptr, resolved, nullptr, D3DTEXF_NONE)))
			{
				if (resolved) resolved->Release();
				rt->Release();
				return false;
			}
			src = resolved;
		}
		IDirect3DSurface9* sys = nullptr;
		bool ok = SUCCEEDED(device->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
			SUCCEEDED(device->GetRenderTargetData(src, sys));
		D3DLOCKED_RECT lr = {};
		if (ok) ok = SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY));
		if (ok)
		{
			std::ofstream f(path, std::ios::binary);
			const unsigned w = d.Width, h = d.Height, size = 54 + w * h * 4;
			unsigned char head[54] = { 'B', 'M' };
			*(unsigned*)(head + 2) = size; *(unsigned*)(head + 10) = 54; *(unsigned*)(head + 14) = 40;
			*(int*)(head + 18) = (int)w; *(int*)(head + 22) = -(int)h; *(unsigned short*)(head + 26) = 1;
			*(unsigned short*)(head + 28) = 32; *(unsigned*)(head + 34) = w * h * 4;
			f.write((const char*)head, 54);
			for (unsigned y = 0; y < h; ++y) f.write((const char*)lr.pBits + (size_t)y * lr.Pitch, w * 4);
			ok = f.good();
			sys->UnlockRect();
		}
		if (sys) sys->Release();
		if (resolved) resolved->Release();
		rt->Release();
		return ok;
	}
}

void BeforeNewFrame()
{
	Register();
	if (g_captureUntil)
	{
		HotkeyBinding got;
		if (HotkeyManager::PollCapture(got))
		{
			g_captureUntil = 0;
			LOG(1, "[TestUi] capture: got %s\n", HotkeyManager::BindingToString(got).c_str());
			const HotkeyManager::Action action = HotkeyManager::ActionFromIniKey(g_captureAction.c_str());
			if (!g_captureAction.empty() && action != HotkeyManager::Hotkey_Count)
			{
				HotkeyManager::SetBinding(action, got);
				LOG(1, "[TestUi] capture: %s now bound to %s\n", g_captureAction.c_str(), HotkeyManager::DisplayString(got).c_str());
			}
		}
		else if (GetTickCount64() >= g_captureUntil)
		{
			g_captureUntil = 0;
			HotkeyManager::CancelCapture();
			LOG(1, "[TestUi] capture: nothing pressed\n");
		}
	}
	if (g_stageClean && isInMatch())
	{
		if (g_gameVals.pIsHUDHidden)
			*g_gameVals.pIsHUDHidden |= 1;
		for (Player* p : { &g_interfaces.player1, &g_interfaces.player2 })
			if (!p->IsCharDataNullPtr())
			{
				p->GetData()->scaleX = 0;
				p->GetData()->scaleY = 0;
			}
	}
	ImGuiIO& io = ImGui::GetIO();
	if (!g_keys.empty())
	{
		const KeyStep k = g_keys.front();
		g_keys.pop_front();
		io.AddKeyEvent(ImGuiMod_Ctrl, k.ctrl && k.down);
		io.AddKeyEvent(ImGuiMod_Shift, k.shift && k.down);
		io.AddKeyEvent(k.key, k.down);
	}
	if (!g_typed.empty())
	{
		io.AddInputCharacter((unsigned char)g_typed[0]);
		g_typed.erase(0, 1);
	}
	if (g_wheelCtrlRelease)
	{
		io.AddKeyEvent(ImGuiMod_Ctrl, false);
		g_wheelCtrlRelease = false;
	}
	if (g_wheel != 0.0f && g_steps.empty())
	{
		if (g_wheelCtrl)
		{
			io.AddKeyEvent(ImGuiMod_Ctrl, true);
			g_wheelCtrl = false;
			g_wheelCtrlRelease = true;
		}
		io.AddMouseWheelEvent(0.0f, g_wheel);
		g_wheel = 0.0f;
	}
	if (!g_driving) return;
	if (!g_steps.empty())
	{
		const Step s = g_steps.front();
		g_steps.pop_front();
		if (g_dragAlt)
			io.AddKeyEvent(ImGuiMod_Alt, !g_steps.empty());
		if (g_steps.empty())
			g_dragAlt = false;
		g_x = s.x; g_y = s.y;
		io.AddMousePosEvent(g_x, g_y);
		if (!s.move) io.AddMouseButtonEvent(s.button, s.down);
	}
	else if (g_x >= 0.0f)
		io.AddMousePosEvent(g_x, g_y);   // stays where it was put (Windows' cursor is elsewhere)
}

void Shot(const char* path)
{
	g_shotPath = path;
}

void AfterOverlay(IDirect3DDevice9* device)
{
	if (g_shotPath.empty() || !device) return;
	const std::string path = g_shotPath;
	g_shotPath.clear();
	const bool saved = SaveBmp(device, path);
	LOG(1, "[TestUi] shot %s: %s\n", path.c_str(), saved ? "saved" : "failed");
}
}
#else
namespace TestUi
{
void BeforeNewFrame() {}
void AfterOverlay(IDirect3DDevice9*) {}
void Shot(const char*) {}
}
#endif
