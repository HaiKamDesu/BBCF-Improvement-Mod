#include "InputDevices.h"

#include "dllmain.h"
#include "interfaces.h"
#include "logger.h"
#include "XInputRuntime.h"

#include <dinput.h>
#include <Xinput.h>
#include <Windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace
{
	// Safety net only. Hot-plug is normally driven by WM_DEVICECHANGE
	// (NotifyDeviceChange), so this exists purely for the case where that message
	// never arrives - the WndProc hook failing to install, for instance. Long on
	// purpose: walking the device tree is the expensive thing this module does,
	// and only bindings that name a DirectInput device ever reach it at all.
	constexpr DWORD kEnumFallbackIntervalMs = 60000;

	// XInputGetState on an empty slot is measurably slow on some systems, so slots that
	// answered "nothing plugged in" are only re-checked occasionally rather than every frame.
	constexpr DWORD kDisconnectedRecheckMs = 2000;

	// Axis half-press threshold on the -1000..1000 range every axis is normalized to. Well
	// past the resting slop of a worn analog stick, well below a deliberate push.
	constexpr LONG kAxisThreshold = 600;

	// XInput triggers are 0..255 analog; the game's own trigger handling uses the same cut.
	constexpr BYTE kTriggerThreshold = 128;

	struct XInputButtonDef
	{
		WORD mask;              // 0 for the analog triggers, which are not in wButtons
		const char* name;
		bool isLeftTrigger;
		bool isRightTrigger;
	};

	// Order is load-bearing: it is the control-code order, and it matches the legacy
	// Unlimited Playback controller table (0x1000 + index) that old settings.ini files
	// still contain. Never reorder, only append.
	const XInputButtonDef kXInputButtons[InputDevices::kXInputButtonCount] = {
		{ XINPUT_GAMEPAD_A,              "Pad A",     false, false },
		{ XINPUT_GAMEPAD_B,              "Pad B",     false, false },
		{ XINPUT_GAMEPAD_X,              "Pad X",     false, false },
		{ XINPUT_GAMEPAD_Y,              "Pad Y",     false, false },
		{ XINPUT_GAMEPAD_LEFT_SHOULDER,  "Pad LB",    false, false },
		{ XINPUT_GAMEPAD_RIGHT_SHOULDER, "Pad RB",    false, false },
		{ XINPUT_GAMEPAD_BACK,           "Pad Back",  false, false },
		{ XINPUT_GAMEPAD_START,          "Pad Start", false, false },
		{ XINPUT_GAMEPAD_LEFT_THUMB,     "Pad LS",    false, false },
		{ XINPUT_GAMEPAD_RIGHT_THUMB,    "Pad RS",    false, false },
		{ XINPUT_GAMEPAD_DPAD_UP,        "Pad Up",    false, false },
		{ XINPUT_GAMEPAD_DPAD_DOWN,      "Pad Down",  false, false },
		{ XINPUT_GAMEPAD_DPAD_LEFT,      "Pad Left",  false, false },
		{ XINPUT_GAMEPAD_DPAD_RIGHT,     "Pad Right", false, false },
		{ 0,                             "Pad L2",    true,  false },
		{ 0,                             "Pad R2",    false, true  },
	};

	struct XPadState
	{
		bool connected = false;
		DWORD lastDisconnectedCheckTick = 0;
		bool everChecked = false;
		bool down[InputDevices::kXInputButtonCount] = {};
		bool captureBaseline[InputDevices::kXInputButtonCount] = {};
	};

	struct AxisInfo
	{
		bool present = false;
		LONG min = -1000;
		LONG max = 1000;
	};

	struct DIDeviceState
	{
		LPDIRECTINPUTDEVICE8A device = nullptr;
		std::string id;
		std::string displayName;
		bool connected = false;
		// Set by the render thread when a read fails (lost, not acquired, or an error).
		// From then on only the device worker touches the device until a read works again:
		// re-acquiring and reading a failing device waits for DirectInput's device-list
		// lock, which is held for the whole of any EnumDevices walk in the process.
		bool failing = false;
		// Added while a rebind prompt was open: its first read becomes its capture baseline.
		bool baselinePending = false;
		AxisInfo axes[InputDevices::kControlAxisCount];
		bool down[InputDevices::kControlMax] = {};
		bool captureBaseline[InputDevices::kControlMax] = {};
	};

	// g_mutex guards everything below except what is marked "worker only". The worker
	// never holds it across a DirectInput call, so the render thread never waits on one.
	std::recursive_mutex g_mutex;
	bool g_shutdown = false;
	LPDIRECTINPUT8A g_dinput = nullptr;   // worker only (until Shutdown has stopped it)
	bool g_dinputInitFailed = false;      // worker only
	// The device worker: enumerates, opens and closes DirectInput devices, and re-acquires
	// failing ones. Started on the first request, woken through g_workerWake.
	HANDLE g_worker = nullptr;
	HANDLE g_workerWake = nullptr;
	std::atomic<bool> g_workerStop{ false };
	std::atomic<bool> g_enumRequested{ false };
	DWORD g_lastEnumTick = 0;
	bool g_everEnumerated = false;
	// Set when a rebind prompt opens, so the device list is refreshed exactly once
	// for that prompt instead of on a repeating interval.
	bool g_captureEnumPending = false;
	// Set from the window message pump when Windows reports a device change.
	std::atomic<bool> g_deviceChangePending{ false };
	XPadState g_pads[XUSER_MAX_COUNT];
	std::map<std::string, DIDeviceState> g_diDevices;
	bool g_capturing = false;

	std::string GuidToId(const GUID& guid)
	{
		char buf[64];
		std::snprintf(buf, sizeof(buf),
			"DI:%08lX-%04X-%04X-%02X%02X%02X%02X%02X%02X%02X%02X",
			(unsigned long)guid.Data1, guid.Data2, guid.Data3,
			guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3],
			guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
		return buf;
	}

	// Maps a DIJOYSTATE2 member offset onto our flat axis index. Anything we do not
	// recognise (the second set of sliders, force-feedback actuators) is simply not bindable.
	int AxisIndexFromOffset(DWORD ofs)
	{
		switch (ofs)
		{
		case DIJOFS_X:         return 0;
		case DIJOFS_Y:         return 1;
		case DIJOFS_Z:         return 2;
		case DIJOFS_RX:        return 3;
		case DIJOFS_RY:        return 4;
		case DIJOFS_RZ:        return 5;
		case DIJOFS_SLIDER(0): return 6;
		case DIJOFS_SLIDER(1): return 7;
		default:               return -1;
		}
	}

	LONG AxisValueFromState(const DIJOYSTATE2& js, int axisIndex)
	{
		switch (axisIndex)
		{
		case 0: return js.lX;
		case 1: return js.lY;
		case 2: return js.lZ;
		case 3: return js.lRx;
		case 4: return js.lRy;
		case 5: return js.lRz;
		case 6: return js.rglSlider[0];
		case 7: return js.rglSlider[1];
		default: return 0;
		}
	}

	BOOL CALLBACK EnumAxesCallback(LPCDIDEVICEOBJECTINSTANCEA instance, LPVOID context)
	{
		DIDeviceState* state = (DIDeviceState*)context;
		const int axisIndex = AxisIndexFromOffset(instance->dwOfs);
		if (axisIndex < 0 || axisIndex >= InputDevices::kControlAxisCount)
			return DIENUM_CONTINUE;

		state->axes[axisIndex].present = true;

		// Prefer a normalized -1000..1000 range so one threshold fits every device. Devices
		// that refuse the range (some HID gamepads report DIERR_UNSUPPORTED) keep their own,
		// which is why the real range is read back and used for scaling instead of assumed.
		DIPROPRANGE range = {};
		range.diph.dwSize = sizeof(DIPROPRANGE);
		range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
		range.diph.dwHow = DIPH_BYID;
		range.diph.dwObj = instance->dwType;
		range.lMin = -1000;
		range.lMax = 1000;
		state->device->SetProperty(DIPROP_RANGE, &range.diph);

		DIPROPRANGE actual = {};
		actual.diph.dwSize = sizeof(DIPROPRANGE);
		actual.diph.dwHeaderSize = sizeof(DIPROPHEADER);
		actual.diph.dwHow = DIPH_BYID;
		actual.diph.dwObj = instance->dwType;
		if (SUCCEEDED(state->device->GetProperty(DIPROP_RANGE, &actual.diph)) && actual.lMax > actual.lMin)
		{
			state->axes[axisIndex].min = actual.lMin;
			state->axes[axisIndex].max = actual.lMax;
		}

		return DIENUM_CONTINUE;
	}

	// True when this DirectInput device is really an XInput pad. Such devices show up on both
	// APIs, and listing the same controller twice under two different button numberings is
	// exactly the kind of confusion this whole feature is meant to remove. Microsoft's own
	// documented marker is "IG_" in the HID device path.
	bool IsXInputDevice(LPDIRECTINPUTDEVICE8A device)
	{
		DIPROPGUIDANDPATH path = {};
		path.diph.dwSize = sizeof(DIPROPGUIDANDPATH);
		path.diph.dwHeaderSize = sizeof(DIPROPHEADER);
		path.diph.dwHow = DIPH_DEVICE;
		if (FAILED(device->GetProperty(DIPROP_GUIDANDPATH, &path.diph)))
			return false;

		for (int i = 0; i < MAX_PATH - 2 && path.wszPath[i]; ++i)
		{
			if ((path.wszPath[i] == L'i' || path.wszPath[i] == L'I') &&
				(path.wszPath[i + 1] == L'g' || path.wszPath[i + 1] == L'G') &&
				path.wszPath[i + 2] == L'_')
				return true;
		}
		return false;
	}

	// Opens one device for reading. Worker thread, no lock held: CreateDevice, Acquire and
	// the property calls all take DirectInput's device-list lock.
	bool OpenDevice(const DIDEVICEINSTANCEA& instance, DIDeviceState& state)
	{
		LPDIRECTINPUTDEVICE8A device = nullptr;
		if (FAILED(g_dinput->CreateDevice(instance.guidInstance, &device, nullptr)) || !device)
			return false;

		if (IsXInputDevice(device))
		{
			device->Release();
			return false;
		}

		if (FAILED(device->SetDataFormat(&c_dfDIJoystick2)))
		{
			device->Release();
			return false;
		}

		// BACKGROUND | NONEXCLUSIVE is the whole safety story: the game keeps full access to
		// the same device, and hotkeys still work when the window is not focused (the focus
		// check lives in the hotkey layer, not here).
		if (g_gameProc.hWndGameWindow)
			device->SetCooperativeLevel(g_gameProc.hWndGameWindow, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);

		state.device = device;
		state.id = GuidToId(instance.guidInstance);
		state.displayName = instance.tszInstanceName[0] ? instance.tszInstanceName : "Controller";

		device->EnumObjects(EnumAxesCallback, &state, DIDFT_AXIS);
		// A device that will not acquire yet starts out failing; the worker keeps retrying.
		state.failing = FAILED(device->Acquire());
		return true;
	}

	BOOL CALLBACK CollectDevicesCallback(LPCDIDEVICEINSTANCEA instance, LPVOID context)
	{
		static_cast<std::vector<DIDEVICEINSTANCEA>*>(context)->push_back(*instance);
		return DIENUM_CONTINUE;
	}

	void EnsureDirectInput()
	{
		if (g_dinput || g_dinputInitFailed || g_workerStop.load())
			return;

		// Deliberately the pointer resolved from the real system dinput8.dll rather than the
		// import-lib DirectInput8Create: this module IS dinput8.dll, so the import would
		// resolve back into our own forwarding export.
		if (!orig_DirectInput8Create)
		{
			g_dinputInitFailed = true;
			return;
		}

		LPDIRECTINPUT8A dinput = nullptr;
		const HRESULT hr = orig_DirectInput8Create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION,
			IID_IDirectInput8A, (LPVOID*)&dinput, nullptr);
		if (FAILED(hr) || !dinput)
		{
			g_dinputInitFailed = true;
			LOG(1, "[hotkeys] DirectInput8Create failed (hr=0x%08X); controller binds limited to XInput\n", hr);
			return;
		}

		g_dinput = dinput;
	}

	// Worker thread. Walks the machine's whole HID device tree: normally a few milliseconds,
	// but 46-141 ms on some PCs (yori's two-interface GP2040-CE 2026-12-25, a vJoy machine,
	// a machine with many virtual devices), and DirectInput holds its process-wide
	// device-list lock for all of it. That is why it never runs on the render thread.
	void WorkerEnumerate()
	{
		EnsureDirectInput();
		if (!g_dinput)
			return;

		std::set<std::string> known;
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			for (const auto& entry : g_diDevices)
				known.insert(entry.first);
		}

		const ULONGLONG start = GetTickCount64();
		std::vector<DIDEVICEINSTANCEA> instances;
		const HRESULT enumResult = g_dinput->EnumDevices(DI8DEVCLASS_GAMECTRL, CollectDevicesCallback, &instances, DIEDFL_ATTACHEDONLY);
		if (FAILED(enumResult))
		{
			LOG(1, "[hotkeys] DirectInput EnumDevices failed (hr=0x%08lX); device list kept\n", (unsigned long)enumResult);
			return;
		}

		std::set<std::string> present;
		std::vector<DIDeviceState> opened;
		for (const DIDEVICEINSTANCEA& instance : instances)
		{
			const std::string id = GuidToId(instance.guidInstance);
			present.insert(id);
			if (known.count(id))
				continue;
			DIDeviceState state;
			if (OpenDevice(instance, state))
				opened.push_back(state);
		}
		const ULONGLONG took = GetTickCount64() - start;

		// Map changes only under the lock; logging and releasing happen after it.
		std::vector<LPDIRECTINPUTDEVICE8A> closed;
		std::vector<std::string> removedNames;
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			for (DIDeviceState& state : opened)
			{
				state.baselinePending = g_capturing;
				if (!g_diDevices.emplace(state.id, state).second && state.device)
					closed.push_back(state.device);
			}
			for (auto it = g_diDevices.begin(); it != g_diDevices.end(); )
			{
				if (present.count(it->first))
				{
					++it;
					continue;
				}
				removedNames.push_back(it->second.displayName);
				if (it->second.device)
					closed.push_back(it->second.device);
				it = g_diDevices.erase(it);
			}
		}

		// Out of the map, so the render thread can no longer reach them.
		for (LPDIRECTINPUTDEVICE8A device : closed)
		{
			device->Unacquire();
			device->Release();
		}

		for (const DIDeviceState& state : opened)
			LOG(2, "[hotkeys] DirectInput device added: %s (%s)%s\n", state.displayName.c_str(), state.id.c_str(),
				state.failing ? ", not readable yet" : "");
		for (const std::string& name : removedNames)
			LOG(2, "[hotkeys] DirectInput device removed: %s\n", name.c_str());
		LOG(2, "[hotkeys] DirectInput device list refreshed off the render thread: %u found, %u opened, %u removed, %llu ms\n",
			(unsigned)instances.size(), (unsigned)opened.size(), (unsigned)removedNames.size(), took);
	}

	// Worker thread. Re-acquires and re-reads devices the render thread gave up on. Returns
	// whether any device is still failing (the worker then checks again in a while).
	bool WorkerRetryFailing()
	{
		std::vector<std::pair<std::string, LPDIRECTINPUTDEVICE8A>> failing;
		{
			std::lock_guard<std::recursive_mutex> lock(g_mutex);
			for (const auto& entry : g_diDevices)
				if (entry.second.failing && entry.second.device)
					failing.emplace_back(entry.first, entry.second.device);
		}
		if (failing.empty())
			return false;

		// Only the worker removes devices from the map, so these pointers stay valid here,
		// and the render thread does not read a device while it is marked failing.
		std::vector<std::string> recovered;
		for (const auto& entry : failing)
		{
			LPDIRECTINPUTDEVICE8A device = entry.second;
			device->Acquire();
			device->Poll();
			DIJOYSTATE2 js = {};
			if (SUCCEEDED(device->GetDeviceState(sizeof(js), &js)))
				recovered.push_back(entry.first);
		}

#ifdef BBCF_DEV_TOOLS
		// Tests: each retry round of a failure, the first 20 per session (a dead interface
		// fails forever).
		static int s_retryLogs = 0;
		if (s_retryLogs < 20)
		{
			++s_retryLogs;
			LOG(2, "[hotkeys] test: worker retry: %u failing, %u readable again\n",
				(unsigned)failing.size(), (unsigned)recovered.size());
		}
#endif
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		for (const std::string& id : recovered)
		{
			auto it = g_diDevices.find(id);
			if (it != g_diDevices.end())
				it->second.failing = false;
		}
		return recovered.size() < failing.size();
	}

	// How often the worker re-tries a device that keeps failing (a dead interface such as
	// the second device of a GP2040-CE in PS4 mode fails forever).
	constexpr DWORD kFailingRetryMs = 500;

	DWORD WINAPI DeviceWorkerMain(LPVOID)
	{
		DWORD wait = INFINITE;
		while (!g_workerStop.load())
		{
			WaitForSingleObject(g_workerWake, wait);
			if (g_workerStop.load())
				break;
			if (g_enumRequested.exchange(false))
				WorkerEnumerate();
			wait = WorkerRetryFailing() ? kFailingRetryMs : INFINITE;
		}
		return 0;
	}

	// Render thread, under g_mutex.
	void WakeWorker()
	{
		if (g_shutdown)
			return;
		if (!g_workerWake)
			g_workerWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
		if (!g_worker && g_workerWake)
		{
			g_worker = CreateThread(nullptr, 0, DeviceWorkerMain, nullptr, 0, nullptr);
			if (!g_worker)
				LOG(1, "[hotkeys] could not start the controller worker (error %lu)\n", GetLastError());
		}
		if (g_workerWake)
			SetEvent(g_workerWake);
	}

	void PollXInput()
	{
		const DWORD now = GetTickCount();
		for (DWORD slot = 0; slot < XUSER_MAX_COUNT; ++slot)
		{
			XPadState& pad = g_pads[slot];

			if (pad.everChecked && !pad.connected &&
				(now - pad.lastDisconnectedCheckTick) < kDisconnectedRecheckMs)
				continue;

			XINPUT_STATE state = {};
			if (XInputRuntime::GetState(slot, &state) != ERROR_SUCCESS)
			{
				pad.connected = false;
				pad.everChecked = true;
				pad.lastDisconnectedCheckTick = now;
				std::memset(pad.down, 0, sizeof(pad.down));
				continue;
			}

			pad.everChecked = true;

			pad.connected = true;
			for (int i = 0; i < InputDevices::kXInputButtonCount; ++i)
			{
				const XInputButtonDef& def = kXInputButtons[i];
				if (def.isLeftTrigger)
					pad.down[i] = state.Gamepad.bLeftTrigger > kTriggerThreshold;
				else if (def.isRightTrigger)
					pad.down[i] = state.Gamepad.bRightTrigger > kTriggerThreshold;
				else
					pad.down[i] = (state.Gamepad.wButtons & def.mask) != 0;
			}
		}
	}

	void PollDirectInput()
	{
		for (auto& entry : g_diDevices)
		{
			DIDeviceState& dev = entry.second;
			// A failing device belongs to the worker until a read works again (DIDeviceState::failing).
			if (!dev.device || dev.failing)
			{
				dev.connected = false;
				std::memset(dev.down, 0, sizeof(dev.down));
				continue;
			}

			DIJOYSTATE2 js = {};
			const HRESULT hr = dev.device->Poll();
			if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED ||
				FAILED(dev.device->GetDeviceState(sizeof(js), &js)))
			{
				dev.failing = true;
				dev.connected = false;
				std::memset(dev.down, 0, sizeof(dev.down));
#ifdef BBCF_DEV_TOOLS
				LOG(2, "[hotkeys] test: read of %s failed on the render thread; handed to the worker\n", dev.displayName.c_str());
#endif
				WakeWorker();
				continue;
			}

			dev.connected = true;
			std::memset(dev.down, 0, sizeof(dev.down));

			for (int i = 0; i < InputDevices::kControlButtonCount && i < 128; ++i)
				dev.down[InputDevices::kControlButtonBase + i] = (js.rgbButtons[i] & 0x80) != 0;

			for (int hat = 0; hat < InputDevices::kControlPovHats; ++hat)
			{
				const DWORD pov = js.rgdwPOV[hat];
				if (LOWORD(pov) == 0xFFFF)
					continue;

				// Hundredths of a degree, clockwise from up. Each direction owns a 135 degree
				// window so a diagonal reports both of its neighbours -- matching what the
				// user sees on the stick, and letting a hat be used as four usable binds.
				const int angle = (int)(pov % 36000);
				const bool up = angle >= 29250 || angle <= 6750;
				const bool right = angle >= 2250 && angle <= 15750;
				const bool downDir = angle >= 11250 && angle <= 24750;
				const bool left = angle >= 20250 && angle <= 33750;

				const int base = InputDevices::kControlPovBase + hat * 4;
				dev.down[base + 0] = up;
				dev.down[base + 1] = right;
				dev.down[base + 2] = downDir;
				dev.down[base + 3] = left;
			}

			for (int axis = 0; axis < InputDevices::kControlAxisCount; ++axis)
			{
				if (!dev.axes[axis].present)
					continue;

				const LONG raw = AxisValueFromState(js, axis);
				const LONG min = dev.axes[axis].min;
				const LONG max = dev.axes[axis].max;
				const LONG center = min + (max - min) / 2;
				const LONG halfRange = (max - min) / 2;
				if (halfRange <= 0)
					continue;

				// Scale onto -1000..1000 so kAxisThreshold means the same thing on a device
				// that kept its native 0..65535 range as on one that accepted ours.
				const LONG normalized = ((raw - center) * 1000) / halfRange;
				const int base = InputDevices::kControlAxisBase + axis * 2;
				dev.down[base + 0] = normalized <= -kAxisThreshold;
				dev.down[base + 1] = normalized >= kAxisThreshold;
			}

			if (dev.baselinePending)
			{
				dev.baselinePending = false;
				if (g_capturing)
					std::memcpy(dev.captureBaseline, dev.down, sizeof(dev.down));
			}
		}
	}

	bool IsXInputId(const std::string& deviceId)
	{
		return deviceId.size() >= 3 && deviceId[0] == 'X' && deviceId[1] == 'I';
	}

	// -1 when the id means "any XInput pad".
	int XInputSlotFromId(const std::string& deviceId)
	{
		if (deviceId.size() < 3 || deviceId[2] == '*')
			return -1;
		const int slot = deviceId[2] - '0';
		return (slot >= 0 && slot < XUSER_MAX_COUNT) ? slot : -1;
	}
}

bool InputDevices::IsXInputDeviceId(const std::string& deviceId)
{
	return IsXInputId(deviceId);
}

void InputDevices::NotifyDeviceChange()
{
	// Called from the window procedure, so it must not block: this only raises a
	// flag and the next Update() on the render thread does the actual work.
	g_deviceChangePending.store(true, std::memory_order_relaxed);
}

namespace
{
	// What the controller-hotkey poll costs the render thread, logged every 30 s while it
	// runs (only when a hotkey is bound to a controller or a rebind prompt is open). A
	// stutter report with controller hotkeys can then be checked against this line.
	struct PollTiming
	{
		LARGE_INTEGER freq = {};
		LARGE_INTEGER start = {};
		ULONGLONG windowStartMs = 0;
		unsigned frames = 0;
		unsigned slowFrames = 0; // over 5 ms
		double totalMs = 0.0;
		double maxMs = 0.0;
	};
	PollTiming g_pollTiming;

	struct PollTimer
	{
		PollTimer() { QueryPerformanceCounter(&g_pollTiming.start); }
		~PollTimer()
		{
			PollTiming& t = g_pollTiming;
			LARGE_INTEGER end;
			QueryPerformanceCounter(&end);
			if (!t.freq.QuadPart)
				QueryPerformanceFrequency(&t.freq);
			const double ms = (end.QuadPart - t.start.QuadPart) * 1000.0 / (double)t.freq.QuadPart;
			const ULONGLONG nowMs = GetTickCount64();
			if (!t.windowStartMs)
				t.windowStartMs = nowMs;
			++t.frames;
			t.totalMs += ms;
			if (ms > t.maxMs)
				t.maxMs = ms;
			if (ms > 5.0)
				++t.slowFrames;
			if (nowMs - t.windowStartMs >= 30000)
			{
				LOG(2, "[hotkeys] controller poll: %u frames in %.0f s, avg %.3f ms, max %.1f ms, %u over 5 ms\n",
					t.frames, (nowMs - t.windowStartMs) / 1000.0, t.totalMs / t.frames, t.maxMs, t.slowFrames);
				t.windowStartMs = nowMs;
				t.frames = t.slowFrames = 0;
				t.totalMs = t.maxMs = 0.0;
			}
		}
	};
}

void InputDevices::Update(bool needDirectInputDevices)
{
	PollTimer timer;
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	if (g_shutdown)
		return;

	const DWORD now = GetTickCount();

	// DirectInput enumeration is by far the most expensive thing this module does:
	// it walks the machine's whole HID device tree, which costs a few milliseconds
	// normally but was measured at ~100ms on a machine carrying a large set of
	// virtual devices, 46-63 ms on yori's PC. It runs on the device worker, never
	// here (WorkerEnumerate); this only asks for it. Two rules keep it rare:
	//
	//   1. Only enumerate when a binding actually reads the DirectInput device
	//      list. XInput pads are served from the XInput poll below and never touch
	//      it, so a pad-bound hotkey costs nothing here.
	//   2. During a rebind prompt, enumerate once when the prompt opens rather
	//      than on a repeating interval. Re-walking the tree every second made the
	//      prompt itself stutter on the same machine, and a device plugged in
	//      *while* the prompt is open is a rare enough case to not pay for.
	const bool deviceChanged = g_deviceChangePending.exchange(false, std::memory_order_relaxed);
	const bool refreshNow = g_captureEnumPending || !g_everEnumerated || deviceChanged;
	const bool refreshDue = needDirectInputDevices && (now - g_lastEnumTick) >= kEnumFallbackIntervalMs;

	if ((needDirectInputDevices || g_capturing) && (refreshNow || refreshDue))
	{
		g_lastEnumTick = now;
		g_everEnumerated = true;
		g_captureEnumPending = false;
		g_enumRequested.store(true);
		WakeWorker();
	}

	PollXInput();
	PollDirectInput();
}

void InputDevices::Shutdown()
{
	HANDLE worker = nullptr;
	{
		std::lock_guard<std::recursive_mutex> lock(g_mutex);
		g_shutdown = true;
		worker = g_worker;
		g_worker = nullptr;
	}

	// Stop the worker before touching the devices it may be using. Never wait long: at exit
	// it can be stuck in a DirectInput call or already killed. If it does not stop, the
	// devices are left alone (the process is going away anyway).
	g_workerStop.store(true);
	if (g_workerWake)
		SetEvent(g_workerWake);
	bool workerStopped = true;
	if (worker)
	{
		workerStopped = WaitForSingleObject(worker, 1000) == WAIT_OBJECT_0;
		CloseHandle(worker);
	}

	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	if (!workerStopped)
	{
		LOG(1, "[hotkeys] controller worker did not stop in 1 s; leaving its devices open\n");
		g_diDevices.clear();
		g_dinput = nullptr;
		return;
	}

	for (auto& entry : g_diDevices)
	{
		if (!entry.second.device)
			continue;
		entry.second.device->Unacquire();
		entry.second.device->Release();
	}
	g_diDevices.clear();

	if (g_dinput)
	{
		g_dinput->Release();
		g_dinput = nullptr;
	}
}

std::vector<InputDevices::DeviceInfo> InputDevices::GetDevices()
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	std::vector<DeviceInfo> devices;

	for (int slot = 0; slot < XUSER_MAX_COUNT; ++slot)
	{
		if (!g_pads[slot].connected)
			continue;
		DeviceInfo info;
		info.id = "XI" + std::to_string(slot);
		info.displayName = "Xbox pad " + std::to_string(slot + 1);
		info.isXInput = true;
		info.connected = true;
		devices.push_back(info);
	}

	for (const auto& entry : g_diDevices)
	{
		DeviceInfo info;
		info.id = entry.second.id;
		info.displayName = entry.second.displayName;
		info.isXInput = false;
		info.connected = entry.second.connected;
		devices.push_back(info);
	}

	return devices;
}

bool InputDevices::IsControlDown(const std::string& deviceId, int control)
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	if (deviceId.empty() || control < 0 || control >= kControlMax)
		return false;

	if (IsXInputId(deviceId))
	{
		if (control >= kXInputButtonCount)
			return false;

		const int slot = XInputSlotFromId(deviceId);
		if (slot >= 0)
			return g_pads[slot].connected && g_pads[slot].down[control];

		for (int i = 0; i < XUSER_MAX_COUNT; ++i)
			if (g_pads[i].connected && g_pads[i].down[control])
				return true;
		return false;
	}

	auto it = g_diDevices.find(deviceId);
	if (it == g_diDevices.end() || !it->second.connected)
		return false;
	return it->second.down[control];
}

void InputDevices::BeginCapture()
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	g_capturing = true;
	g_captureEnumPending = true;

	// Snapshot rather than "wait for everything to be released": a hitbox with a resting
	// trigger axis or a stuck POV would otherwise make the capture prompt hang forever.
	for (int slot = 0; slot < XUSER_MAX_COUNT; ++slot)
		std::memcpy(g_pads[slot].captureBaseline, g_pads[slot].down, sizeof(g_pads[slot].down));

	for (auto& entry : g_diDevices)
		std::memcpy(entry.second.captureBaseline, entry.second.down, sizeof(entry.second.down));
}

void InputDevices::EndCapture()
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	g_capturing = false;
}

bool InputDevices::PollCapture(std::string& outDeviceId, int& outControl)
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);
	if (!g_capturing)
		return false;

	for (int slot = 0; slot < XUSER_MAX_COUNT; ++slot)
	{
		if (!g_pads[slot].connected)
			continue;
		for (int i = 0; i < kXInputButtonCount; ++i)
		{
			if (g_pads[slot].down[i] && !g_pads[slot].captureBaseline[i])
			{
				outDeviceId = "XI" + std::to_string(slot);
				outControl = i;
				g_capturing = false;
				return true;
			}
		}
	}

	for (auto& entry : g_diDevices)
	{
		if (!entry.second.connected)
			continue;
		for (int control = 0; control < kControlMax; ++control)
		{
			if (entry.second.down[control] && !entry.second.captureBaseline[control])
			{
				outDeviceId = entry.second.id;
				outControl = control;
				g_capturing = false;
				return true;
			}
		}
	}

	return false;
}

bool InputDevices::AnyControlDown()
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);

	for (int slot = 0; slot < XUSER_MAX_COUNT; ++slot)
	{
		if (!g_pads[slot].connected)
			continue;
		for (int i = 0; i < kXInputButtonCount; ++i)
			if (g_pads[slot].down[i])
				return true;
	}

	for (const auto& entry : g_diDevices)
	{
		if (!entry.second.connected)
			continue;
		for (int control = 0; control < kControlMax; ++control)
			if (entry.second.down[control])
				return true;
	}

	return false;
}

std::string InputDevices::ControlName(const std::string& deviceId, int control)
{
	if (control < 0 || control >= kControlMax)
		return "None";

	if (IsXInputId(deviceId))
	{
		if (control < kXInputButtonCount)
			return kXInputButtons[control].name;
		return "Pad button";
	}

	char buf[64];
	if (control >= kControlAxisBase)
	{
		const int axis = (control - kControlAxisBase) / 2;
		const bool positive = ((control - kControlAxisBase) % 2) != 0;
		std::snprintf(buf, sizeof(buf), "Axis %d %s", axis + 1, positive ? "+" : "-");
		return buf;
	}

	if (control >= kControlPovBase)
	{
		static const char* const kPovNames[4] = { "Up", "Right", "Down", "Left" };
		const int hat = (control - kControlPovBase) / 4;
		const int dir = (control - kControlPovBase) % 4;
		std::snprintf(buf, sizeof(buf), "Hat %d %s", hat + 1, kPovNames[dir]);
		return buf;
	}

	std::snprintf(buf, sizeof(buf), "Button %d", control + 1);
	return buf;
}

std::string InputDevices::DeviceDisplayName(const std::string& deviceId)
{
	std::lock_guard<std::recursive_mutex> lock(g_mutex);

	if (IsXInputId(deviceId))
	{
		const int slot = XInputSlotFromId(deviceId);
		if (slot < 0)
			return "Any controller";
		return "Xbox pad " + std::to_string(slot + 1);
	}

	auto it = g_diDevices.find(deviceId);
	if (it != g_diDevices.end())
		return it->second.displayName;

	return "Unplugged controller";
}
