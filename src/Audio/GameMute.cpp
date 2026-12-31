#include "GameMute.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Hooks/hooks_detours.h"

#include <Windows.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <atomic>

// How it works
// ------------
// The mute is the one the Windows volume mixer shows for BBCF: every audio session of this
// process, on every active output device, gets ISimpleAudioVolume::SetMute. Every device and
// not just the default one, because the game keeps playing on the device it opened when the
// default changes, and AudioDeviceLossFix may reopen it on another.
//
// The COM work runs on a small thread of its own, never on the game's render thread. While
// muted it looks again every 2 s, so a session that appears later (the game reopening its
// audio after a device change) is muted too.
//
// BBCF_IM\game_muted exists while the mod has the game muted. Windows can keep a program's
// mixer mute from one run to the next, so a game closed or crashed while muted would start
// silent with no notice saying why; a game that finds the file at boot unmutes instead. A mute
// the player set in the Windows mixer themselves (no file) is left alone.
//
// Hidden TestLink copies keep their sound off on their own (TestCopyMuteTick); unmuting one of
// them here leaves that mute in place unless BBCF_IM\testlink_sound is there.

namespace GameMute
{
	namespace
	{
		std::atomic<bool> g_muted{ false };
		std::atomic<bool> g_unmutePending{ false };
		HANDLE g_wake = nullptr;
		bool g_bootChecked = false;

		std::wstring MarkerPath() { return GamePathW(L"BBCF_IM\\game_muted"); }

		bool TestCopyKeepsSoundOff()
		{
			return TestCopyHidden() &&
				GetFileAttributesW(GamePathW(L"BBCF_IM\\testlink_sound").c_str()) == INVALID_FILE_ATTRIBUTES;
		}

		struct ApplyResult
		{
			int devices = 0;     // active output devices looked at
			int sessions = 0;    // sessions of this process found
			int failed = 0;      // SetMute calls that did not take
			int holding = 0;     // sessions whose mute reads back as wanted
		};

		void ApplyToVolume(ISimpleAudioVolume* volume, bool mute, ApplyResult& result)
		{
			BOOL now = FALSE;
			if (FAILED(volume->GetMute(&now)) || (now != FALSE) != mute)
			{
				if (FAILED(volume->SetMute(mute ? TRUE : FALSE, nullptr)))
					++result.failed;
			}
			if (SUCCEEDED(volume->GetMute(&now)) && (now != FALSE) == mute)
				++result.holding;
		}

		ApplyResult Apply(bool mute)
		{
			ApplyResult result;
			const DWORD self = GetCurrentProcessId();
			IMMDeviceEnumerator* enumerator = nullptr;
			if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&enumerator)) || !enumerator)
				return result;
			IMMDeviceCollection* devices = nullptr;
			UINT deviceCount = 0;
			if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices)) && devices)
				devices->GetCount(&deviceCount);
			for (UINT d = 0; d < deviceCount; ++d)
			{
				IMMDevice* device = nullptr;
				if (FAILED(devices->Item(d, &device)) || !device)
					continue;
				++result.devices;
				IAudioSessionManager2* manager = nullptr;
				IAudioSessionEnumerator* sessions = nullptr;
				int count = 0;
				if (SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&manager)) && manager &&
					SUCCEEDED(manager->GetSessionEnumerator(&sessions)) && sessions)
					sessions->GetCount(&count);
				for (int s = 0; s < count; ++s)
				{
					IAudioSessionControl* control = nullptr;
					IAudioSessionControl2* control2 = nullptr;
					DWORD pid = 0;
					if (SUCCEEDED(sessions->GetSession(s, &control)) && control &&
						SUCCEEDED(control->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&control2)) && control2 &&
						control2->GetProcessId(&pid) == S_OK && pid == self)
					{
						ISimpleAudioVolume* volume = nullptr;
						if (SUCCEEDED(control->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&volume)) && volume)
						{
							++result.sessions;
							ApplyToVolume(volume, mute, result);
							volume->Release();
						}
					}
					if (control2) control2->Release();
					if (control) control->Release();
				}
				if (sessions) sessions->Release();
				if (manager) manager->Release();
				device->Release();
			}
			if (devices) devices->Release();
			enumerator->Release();
			return result;
		}

		DWORD WINAPI Worker(void*)
		{
			CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			int lastSessions = -1, lastHolding = -1;
			bool lastMuted = false;
			for (;;)
			{
				const bool mute = g_muted.load();
				const bool unmute = !mute && g_unmutePending.load();
				WaitForSingleObject(g_wake, (mute || unmute) ? 2000 : INFINITE);
				const bool wantMute = g_muted.load();
				const bool wantUnmute = !wantMute && g_unmutePending.load();
				if (!wantMute && !wantUnmute)
					continue;
				const ApplyResult r = Apply(wantMute);
				if (wantUnmute && r.sessions > 0 && r.holding == r.sessions)
					g_unmutePending = false;
				if (wantMute != lastMuted || r.sessions != lastSessions || r.holding != lastHolding)
				{
					LOG(1, "[GameMute] %s: %d session(s) of this game on %d output device(s), %d now %s%s\n",
						wantMute ? "muting" : "unmuting", r.sessions, r.devices, r.holding,
						wantMute ? "muted" : "unmuted", r.failed ? " (some SetMute calls failed)" : "");
					lastMuted = wantMute;
					lastSessions = r.sessions;
					lastHolding = r.holding;
				}
			}
		}

		void Wake()
		{
			if (!g_wake)
			{
				g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr))
					CloseHandle(thread);
			}
			SetEvent(g_wake);
		}
	}

	void Toggle()
	{
		const bool mute = !g_muted.load();
		g_muted = mute;
		if (mute)
		{
			g_unmutePending = false;
			const HANDLE marker = CreateFileW(MarkerPath().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (marker != INVALID_HANDLE_VALUE)
				CloseHandle(marker);
		}
		else
		{
			g_unmutePending = !TestCopyKeepsSoundOff();
			DeleteFileW(MarkerPath().c_str());
		}
		LOG(1, "[GameMute] %s by the hotkey\n", mute ? "muted" : "unmuted");
		Wake();
	}

	bool IsMuted()
	{
		return g_muted.load();
	}

	void Tick()
	{
		if (g_bootChecked)
			return;
		g_bootChecked = true;
		if (GetFileAttributesW(MarkerPath().c_str()) == INVALID_FILE_ATTRIBUTES)
			return;
		DeleteFileW(MarkerPath().c_str());
		if (TestCopyKeepsSoundOff())
			return;
		LOG(1, "[GameMute] the last game closed while muted: unmuting this one\n");
		g_unmutePending = true;
		Wake();
	}
}
