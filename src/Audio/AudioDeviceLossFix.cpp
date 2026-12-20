#include "AudioDeviceLossFix.h"

#include "Core/logger.h"
#include "Core/Settings.h"

#include <Windows.h>
#include <detours.h>
#include <atomic>
#include <cstring>

// Why the game crashed after an audio device change (WER: XAUDIO2_7.DLL+0x3da72, c0000005)
// ---------------------------------------------------------------------------------------
// BBCF plays everything through XACT3 (xactengine3_7.dll), which drives XAudio2 2.7
// (XAudio2_7.dll, the June 2010 redist; 9.29.1962.0 is the only build that exists). XACT
// gives XAudio2 no critical-error handler, so when the endpoint the game plays on is gone and
// Windows cannot move the stream anywhere (the session is disconnected), XAudio2 stops its
// processing thread for good and XACT simply carries on calling it.
//
// XAudio2 2.7 queues voice changes as "commands". IXAudio2::CommitChanges and every voice
// creation call CLeapSystem::Commit(operationSet):
//   - engine running: it queues a commit MARKER (Command type 3, sink = NULL) that the
//     processing thread understands and deletes;
//   - engine stopped: it runs CCommandManager::CommitOperation(operationSet) right there,
//     which executes every queued command of that operation set through
//     ExecuteAndDeleteCommand -> cmd->sink->Execute(cmd).
// A marker that was queued while the engine was still running but never reached the
// processing thread (the device died first) is still in the list. The next stopped-engine
// commit of that operation set - in practice the next new sound, since every source-voice
// creation commits operation 0x1337F001 - "executes" the marker and calls through its NULL
// sink. That is the crash, on the game's main thread, seconds after the device went away:
// reproduced 2026-12-17 (copy C, both endpoints disabled mid-match), dump showed the command
// {type 3, op 0x1337F001, sink 0}, same faulting offset as every crash in Kam's WER archive.
//
// The fix: a command without a sink has nothing to execute, so ExecuteAndDeleteCommand
// deletes it and reports success, which is what the processing thread does with a marker.
// Real commands still run unchanged. Vanilla BBCF has the same bug.
//
// Why the game froze when the headset was unplugged (2026-12-20, main menu, 0 samples in the mod)
// ---------------------------------------------------------------------------------------------
// BBCF registers an IMMNotificationClient (AudioDeviceControlManager, singleton 0xA5C4AC; the
// default-device callback 0x779970 raises the flag at 0xA5C4F8). The next frame the sound engine
// update (0x452300) runs the reset callback 0x4BE920: stop sounds, shut XACT down, then destroy the
// Steam voice-chat XAudio2 engine (AASTEAM_CVoiceSound, 0x425C30: mastering voice DestroyVoice, then
// Release), then initialize everything again on the new default device.
// When the default device changed because the device in use was REMOVED, XAudio2 2.7 also gets
// IAudioSessionEvents::OnSessionDisconnected on an MMDevApi notification worker for that same
// engine. The two then deadlock:
//   - main thread: DestroyVoice(mastering) takes the engine lock (CLeapSystem+0x44), disconnects
//     the renderer, releases its IAudioSessionControl, and AudioSes' UnregisterMediaCallback waits
//     for every notification callback still running to return;
//   - MMDevApi worker: OnSessionDisconnected -> CLeapSystem::OnCriticalError, which waits for the
//     engine lock the main thread holds.
// Reproduced on copy G 2026-12-20 18:25 (endpoint made default, then disabled: the "plug in a
// headset, then pull it" sequence); cdb showed exactly those two stacks and the one locked CS.
// Pure timing: the worker has to be inside OnCriticalError while the main thread is in the reset.
//
// The fix: OnCriticalError only waits a bounded time for the engine lock. If it gets it, the
// original runs under it (the lock is recursive), unchanged. If the lock stays taken, its owner is
// tearing the renderer down and waiting on this very callback, so the engine is being destroyed:
// the error is recorded (the original's interlocked store) and the callback returns, which lets
// the teardown finish. The game's own reset then rebuilds sound on the new device.
namespace AudioDeviceLossFix
{
	namespace
	{
		// XAudio2_7.dll 9.29.1962.0: PE TimeDateStamp and SizeOfImage. Anything else is left alone.
		constexpr DWORD kTimeStamp = 0x4C0641E5;
		constexpr DWORD kImageSize = 0x0008E000;

		constexpr DWORD kRvaExecuteAndDeleteCommand = 0x3DA50; // thiscall(CCommandManager*, Command*), ret 4
		constexpr DWORD kRvaDeleteCommand = 0x3DAA0;           // thiscall(CCommandManager*, Command*), ret 4
		constexpr DWORD kRvaLeapOnCriticalError = 0x34740;     // stdcall(CLeapSystem* (+0xC iface), HRESULT), ret 8
		constexpr DWORD kRvaCriticalSectionLockVtable = 0x1450; // CCriticalSectionLock::`vftable'

		// Offsets from the pointer OnCriticalError receives (see its disassembly):
		// +0x40 CCriticalSectionLock (vtable, then the CRITICAL_SECTION), +0x60 first critical error.
		constexpr DWORD kOffEngineLock = 0x40;
		constexpr DWORD kOffCriticalError = 0x60;

		// How long OnCriticalError waits for the engine lock before deciding its owner is waiting on
		// this callback. Ordinary holders keep it for microseconds.
		constexpr DWORD kEngineLockWaitMs = 250;

		// Command layout (as read by ExecuteAndDeleteCommand): +0 type, +4 operation set, +0xC sink.
		struct Command
		{
			DWORD type;
			DWORD operationSet;
			DWORD unknown8;
			void* sink;
		};

		// thiscall functions called as fastcall (ecx = this, edx unused, the rest on the stack).
		typedef HRESULT(__fastcall* ExecuteAndDelete_t)(void* self, void* edx, Command* cmd);
		typedef void(__fastcall* DeleteCommand_t)(void* self, void* edx, Command* cmd);
		typedef void(__stdcall* OnCriticalError_t)(void* self, HRESULT error);

		ExecuteAndDelete_t g_origExecuteAndDelete = nullptr;
		DeleteCommand_t g_deleteCommand = nullptr;
		OnCriticalError_t g_origOnCriticalError = nullptr;
		std::atomic<long> g_dropped{ 0 };
		uintptr_t g_lockVtable = 0;

		HRESULT __fastcall HookExecuteAndDelete(void* self, void* edx, Command* cmd)
		{
			if (cmd && !cmd->sink)
			{
				const long n = ++g_dropped;
				if (n <= 5 || (n % 100) == 0)
					LOG(0, "[Audio] Dropped a stale XAudio2 commit marker (type %lu, operation 0x%08lX) after the audio device was lost (%ld so far)\n",
						cmd->type, cmd->operationSet, n);
				g_deleteCommand(self, nullptr, cmd);
				return S_OK;
			}
			return g_origExecuteAndDelete(self, edx, cmd);
		}

		// The engine lock of `self`, or null if the object does not look like the known layout.
		CRITICAL_SECTION* EngineLock(void* self)
		{
			__try
			{
				BYTE* lock = static_cast<BYTE*>(self) + kOffEngineLock;
				if (*reinterpret_cast<uintptr_t*>(lock) != g_lockVtable)
					return nullptr;
				return reinterpret_cast<CRITICAL_SECTION*>(lock + 4);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return nullptr;
			}
		}

		void __stdcall HookOnCriticalError(void* self, HRESULT error)
		{
			CRITICAL_SECTION* lock = EngineLock(self);
			if (!lock)
			{
				LOG(0, "[Audio] XAudio2 critical error 0x%08lX: the audio device was lost (thread %lu)\n",
					(unsigned long)error, GetCurrentThreadId());
				g_origOnCriticalError(self, error);
				return;
			}

			// Take the lock first and log afterwards: this callback holds up AudioSes until it
			// returns, so it must not spend time anywhere the engine teardown could catch it.
			const DWORD start = GetTickCount();
			bool locked = TryEnterCriticalSection(lock) != FALSE;
			while (!locked && GetTickCount() - start < kEngineLockWaitMs)
			{
				Sleep(1);
				locked = TryEnterCriticalSection(lock) != FALSE;
			}

			if (locked)
			{
				g_origOnCriticalError(self, error);
				LeaveCriticalSection(lock);
				LOG(0, "[Audio] XAudio2 critical error 0x%08lX: the audio device was lost (thread %lu)\n",
					(unsigned long)error, GetCurrentThreadId());
				return;
			}

			InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(static_cast<BYTE*>(self) + kOffCriticalError), error, 0);
			LOG(0, "[Audio] XAudio2 critical error 0x%08lX on thread %lu: engine lock held by thread %lu for %lu ms "
				"(the engine is being torn down and waits on this callback); skipped the handler to avoid a deadlock\n",
				(unsigned long)error, GetCurrentThreadId(), (unsigned long)(uintptr_t)lock->OwningThread,
				GetTickCount() - start);
		}

		bool BytesMatch(const BYTE* at, const BYTE* expected, size_t n)
		{
			__try
			{
				return std::memcmp(at, expected, n) == 0;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				return false;
			}
		}
	}

	void Install()
	{
		static bool done = false;
		if (done)
			return;
		done = true;

		if (!Settings::settingsIni.fixAudioDeviceLossCrash)
		{
			LOG(0, "[Audio] FixAudioDeviceLossCrash=0: XAudio2 device-loss fix not installed\n");
			return;
		}

		// The game loads it later through COM (XACT). Loading it here first keeps one reference
		// for the whole process, so the patched copy can never be unloaded and reloaded unpatched.
		HMODULE xa = LoadLibraryW(L"XAudio2_7.dll");
		if (!xa)
		{
			LOG(0, "[Audio] XAudio2_7.dll not found (error %lu): device-loss fix not needed/installed\n", GetLastError());
			return;
		}

		const BYTE* base = reinterpret_cast<const BYTE*>(xa);
		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE ||
			nt->FileHeader.TimeDateStamp != kTimeStamp || nt->OptionalHeader.SizeOfImage != kImageSize)
		{
			LOG(0, "[Audio] XAudio2_7.dll is not the known 9.29.1962.0 build (stamp 0x%08lX, size 0x%lX): device-loss fix not installed\n",
				nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
			return;
		}

		// mov edi,edi; push ebp; mov ebp,esp; sub esp,8; mov [ebp-8],ecx; mov dword [ebp-4],0; mov eax,[ebp+8]; push eax; mov ecx,[ebp+8]; mov edx,[ecx+0Ch]
		static const BYTE kExecuteAndDelete[] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x89, 0x4D, 0xF8, 0xC7, 0x45, 0xFC,
			0x00, 0x00, 0x00, 0x00, 0x8B, 0x45, 0x08, 0x50, 0x8B, 0x4D, 0x08, 0x8B, 0x51, 0x0C };
		static const BYTE kPrologue[] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
		BYTE* execute = const_cast<BYTE*>(base) + kRvaExecuteAndDeleteCommand;
		BYTE* del = const_cast<BYTE*>(base) + kRvaDeleteCommand;
		BYTE* critical = const_cast<BYTE*>(base) + kRvaLeapOnCriticalError;
		if (!BytesMatch(execute, kExecuteAndDelete, sizeof(kExecuteAndDelete)) ||
			!BytesMatch(del, kPrologue, sizeof(kPrologue)) || !BytesMatch(critical, kPrologue, sizeof(kPrologue)))
		{
			LOG(0, "[Audio] XAudio2_7.dll code differs from the expected bytes: device-loss fix not installed\n");
			return;
		}

		g_lockVtable = reinterpret_cast<uintptr_t>(base) + kRvaCriticalSectionLockVtable;
		g_deleteCommand = reinterpret_cast<DeleteCommand_t>(del);
		g_origExecuteAndDelete = reinterpret_cast<ExecuteAndDelete_t>(DetourFunction(execute, reinterpret_cast<PBYTE>(HookExecuteAndDelete)));
		g_origOnCriticalError = reinterpret_cast<OnCriticalError_t>(DetourFunction(critical, reinterpret_cast<PBYTE>(HookOnCriticalError)));
		LOG(0, "[Audio] XAudio2 device-loss fix %s (XAudio2_7.dll at 0x%p, critical-error log %s)\n",
			g_origExecuteAndDelete ? "installed" : "FAILED", xa, g_origOnCriticalError ? "on" : "off");
	}
}
