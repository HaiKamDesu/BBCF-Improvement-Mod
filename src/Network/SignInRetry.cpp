#include "SignInRetry.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Hooks/HookManager.h"

#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace
{
	// ---- Patch sites (RVAs at image base 0x00400000) ----

	// NetTask_Update (0x004A6F70) runs outer task 2 through its only call to it:
	// 0x004A70E4  mov ecx,esi / call Task2_NetworkEntry (0x004AFC90). The call is repointed
	// at NetworkEntryTask below, which calls the game's function itself.
	constexpr uintptr_t kNetworkEntryCallRva = 0xA70E4;
	const uint8_t kNetworkEntryCall[] = { 0x8B, 0xCE, 0xE8, 0xA5, 0x8B, 0x00, 0x00 };
	constexpr uintptr_t kNetworkEntryTaskRva = 0xAFC90;

	// Localize_Helper (0x006B2070), thiscall(table, const char* key, int* outIndex), ret 8:
	// binary search of the loaded text ids, returns the text (UTF-16) or 0. Starts
	// push ebp / mov ebp,esp / sub esp,0Ch / push ebx / push esi / mov esi,ecx; the first
	// 6 bytes are replaced. No branch in the exe lands inside them (3 callers, all `call`).
	constexpr uintptr_t kLocalizeLookupRva = 0x2B2070;
	const uint8_t kLocalizeLookupHead[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x53, 0x56, 0x8B, 0xF1 };
	constexpr int kLocalizeLookupPatchSize = 6;

	// ---- Game functions ----
	constexpr uintptr_t kPollLoginRva = 0x6A390;        // Uei_PollLogin: -100 pending, 0 ok, 100 failed, 0x6E not registered
	constexpr uintptr_t kSignInResetRva = 0x6BF80;      // Uei_IdleThunk -> WorkMgr_ResetAll: both slots idle, login latch cleared
	constexpr uintptr_t kMsgWindowGetRva = 0x295830;    // cdecl(int which) -> message window; 0 is the one the network tasks use
	constexpr uintptr_t kMsgParamsInitRva = 0x82AB0;    // fastcall(params): blank parameters with one OK button
	constexpr uintptr_t kMsgWindowOpenRva = 0x297A30;   // MsgWindow_Open, thiscall(window, params), ret 4
	constexpr uintptr_t kMsgWindowResultRva = 0x2959F0; // fastcall(window): 0 while open, else the picked button's value

	typedef int32_t (__cdecl* PollLoginFn)();
	typedef void (__cdecl* VoidFn)();
	typedef void* (__cdecl* MsgWindowGetFn)(int which);
	typedef void* (__fastcall* MsgParamsInitFn)(uint8_t* params);
	typedef void (__thiscall* MsgWindowOpenFn)(void* window, uint8_t* params);
	typedef int32_t (__fastcall* MsgWindowResultFn)(void* window);
	typedef void (__fastcall* TaskFn)(uint8_t* task);
	typedef void (__thiscall* TaskSwitchFn)(uint8_t* task, int32_t taskId);

	// ---- The network task object (DAT_00CF7958), as task 2 uses it ----
	constexpr size_t kTaskState = 0x04;
	constexpr size_t kTaskEntering = 0x08;   // first tick in this state
	constexpr size_t kTaskReenter = 0x0C;    // the driver copies it into +0x08
	constexpr size_t kTaskWait = 0x14;       // state 100: frames before the first poll
	constexpr size_t kTaskToastWait = 0x18;  // state 100: frames between the answer and acting on it
	constexpr size_t kTaskAnswered = 0x1C;   // set when the answer is acted on, cleared after a choice

	constexpr int32_t kStateSignIn = 100;
	// [mod] Retry / Continue question. Task 2's own states are 0, 2, 3, 4, 100, 0x65, 0x66;
	// the game's switch returns at once for any other value, so this one is only ever ours.
	constexpr int32_t kStateAskSignIn = 0x1A0;

	constexpr int32_t kLoginFailed = 100;
	constexpr int32_t kTaskNetworkTop = 1;

	// ---- Message window parameters (copied into the window by MsgWindow_Open) ----
	constexpr size_t kParamsSize = 0x268;
	constexpr size_t kParamMessageKey = 0x04;   // char[64], a localize id
	constexpr size_t kParamCursor = 0x8C;       // button the cursor starts on
	constexpr size_t kParamButtonCount = 0x90;
	constexpr size_t kParamButtonKeys = 0x94;   // char[64] each, up to 6
	constexpr size_t kParamButtonValues = 0x214; // int32 each: what the window reports when picked
	constexpr size_t kKeySize = 0x40;
	// The window reports 2 for B as well, when a button has the value 2 (as the yes/no
	// windows, FUN_00698340, do).
	constexpr int32_t kAnswerRetry = 1;
	constexpr int32_t kAnswerContinue = 2;

	// ---- The mod's own localize ids ----
	enum ModText
	{
		Text_Message,
		Text_Retry,
		Text_Continue,
		Text_Count
	};
	const char* const kTextKeys[Text_Count] = { "BBCFIM_SignInFailed", "BBCFIM_SignInRetry", "BBCFIM_SignInContinue" };
	constexpr char kTextKeyPrefix[] = "BBCFIM_";
	constexpr size_t kTextCapacity = 512;
	// Never freed or moved: text elements keep the pointer for as long as they are shown.
	wchar_t g_texts[Text_Count][kTextCapacity] = {};

	DWORD g_lookupJmpBack = 0;
	bool g_installed = false;
	int g_failures = 0;
	int g_testFailuresDone = 0;

	uintptr_t Base()
	{
		return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	}

	template <typename T>
	T Game(uintptr_t rva)
	{
		return reinterpret_cast<T>(Base() + rva);
	}

	int32_t& Field(uint8_t* object, size_t offset)
	{
		return *reinterpret_cast<int32_t*>(object + offset);
	}

	int32_t& TusLatch()
	{
		return *reinterpret_cast<int32_t*>(Base() + ADDR_TusLatch);
	}

	bool BytesMatch(uintptr_t rva, const uint8_t* expected, size_t size)
	{
		const uint8_t* const at = reinterpret_cast<const uint8_t*>(Base() + rva);
		return !IsBadReadPtr(at, size) && memcmp(at, expected, size) == 0;
	}

	// The English game font has no accented letters (an o with an acute accent draws as a
	// stray icon, checked in-game), so they are written without the accent; anything else outside ASCII is dropped.
	wchar_t FoldForGameFont(wchar_t c)
	{
		if (c < 0x80)
		{
			return c;
		}
		// Latin-1 accented letters, then the same letters without the accent.
		static const wchar_t kFrom[] = L"\x00C0\x00C1\x00C2\x00C3\x00C4\x00C5\x00E0\x00E1\x00E2\x00E3\x00E4\x00E5\x00C8\x00C9\x00CA\x00CB\x00E8\x00E9\x00EA\x00EB\x00CC\x00CD\x00CE\x00CF\x00EC\x00ED\x00EE\x00EF\x00D2\x00D3\x00D4\x00D5\x00D6\x00F2\x00F3\x00F4\x00F5\x00F6\x00D9\x00DA\x00DB\x00DC\x00F9\x00FA\x00FB\x00FC\x00D1\x00F1\x00C7\x00E7\x00DD\x00FD\x00FF";
		static const wchar_t kTo[] = L"AAAAAAaaaaaaEEEEeeeeIIIIiiiiOOOOOoooooUUUUuuuuNnCcYyy";
		for (size_t i = 0; kFrom[i] != 0; ++i)
		{
			if (kFrom[i] == c)
			{
				return kTo[i];
			}
		}
		return 0;
	}

	void SetText(ModText which, const std::string& utf8)
	{
		wchar_t wide[kTextCapacity] = {};
		if (MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, wide, static_cast<int>(kTextCapacity)) <= 0)
		{
			// Too long for the buffer: keep what fits.
			MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(kTextCapacity / 2), wide, static_cast<int>(kTextCapacity - 1));
			wide[kTextCapacity - 1] = 0;
		}
		wchar_t* const out = g_texts[which];
		size_t length = 0;
		for (size_t i = 0; wide[i] != 0 && length + 1 < kTextCapacity; ++i)
		{
			const wchar_t c = FoldForGameFont(wide[i]);
			if (c != 0)
			{
				out[length++] = c;
			}
		}
		out[length] = 0;
	}

	// ---- Localize lookup hook ----

	const wchar_t* __cdecl LookupModText(const char* key)
	{
		if (key == nullptr || strncmp(key, kTextKeyPrefix, sizeof(kTextKeyPrefix) - 1) != 0)
		{
			return nullptr;
		}
		for (int i = 0; i < Text_Count; ++i)
		{
			if (strcmp(key, kTextKeys[i]) == 0)
			{
				return g_texts[i][0] != 0 ? g_texts[i] : nullptr;
			}
		}
		return nullptr;
	}

	// Entered by the game's `call` with ecx = table, [esp+4] = key, [esp+8] = outIndex.
	// Answers the mod's ids itself (ret 8, as the function does); anything else runs the
	// game's lookup from the replaced prologue on.
	void __declspec(naked) LocalizeLookupHook()
	{
		__asm
		{
			push ecx
			push dword ptr [esp + 8]
			call LookupModText
			add esp, 4
			pop ecx
			test eax, eax
			jz game_lookup
			mov edx, dword ptr [esp + 8]
			test edx, edx
			jz done
			mov dword ptr [edx], 0FFFFFFFFh
		done:
			ret 8
		game_lookup:
			push ebp
			mov ebp, esp
			sub esp, 0Ch
			jmp[g_lookupJmpBack]
		}
	}

	// ---- The question ----

	void CopyKey(uint8_t* params, size_t offset, const char* key)
	{
		memset(params + offset, 0, kKeySize);
		strncpy_s(reinterpret_cast<char*>(params + offset), kKeySize, key, _TRUNCATE);
	}

	void* MsgWindow()
	{
		return Game<MsgWindowGetFn>(kMsgWindowGetRva)(0);
	}

	// The same window and call sequence as the game's own yes/no questions in this task
	// (state 0x65, LOBBY_RegistConfirm), with the mod's text and the cursor on Retry.
	void OpenQuestion()
	{
		SetText(Text_Message, L("Couldn't sign in to the profile server.") + "^n;" +
			L("If you continue, your match results won't be saved to the server."));
		SetText(Text_Retry, L("Retry"));
		SetText(Text_Continue, L("Continue without saving"));

		alignas(4) static uint8_t params[kParamsSize + 8];
		memset(params, 0, sizeof(params));
		Game<MsgParamsInitFn>(kMsgParamsInitRva)(params);
		CopyKey(params, kParamMessageKey, kTextKeys[Text_Message]);
		Field(params, kParamCursor) = 0;
		Field(params, kParamButtonCount) = 2;
		CopyKey(params, kParamButtonKeys, kTextKeys[Text_Retry]);
		CopyKey(params, kParamButtonKeys + kKeySize, kTextKeys[Text_Continue]);
		Field(params, kParamButtonValues) = kAnswerRetry;
		Field(params, kParamButtonValues + 4) = kAnswerContinue;
		Game<MsgWindowOpenFn>(kMsgWindowOpenRva)(MsgWindow(), params);
	}

	void GoTo(uint8_t* task, int32_t state)
	{
		Field(task, kTaskState) = state;
		Field(task, kTaskReenter) = 1;
		Game<TaskFn>(ADDR_NetTaskClearRequests)(task);
	}

	void AskTick(uint8_t* task)
	{
		if (Field(task, kTaskEntering) != 0)
		{
			OpenQuestion();
		}
		const int32_t answer = Game<MsgWindowResultFn>(kMsgWindowResultRva)(MsgWindow());
		if (answer == 0)
		{
			return;
		}
		Field(task, kTaskAnswered) = 0;

		if (answer == kAnswerRetry)
		{
			// Task 2's sign-in state from its first frame: the sign-in strategy is reset and
			// user/login sent again. A success goes to the profile sync (task 3) as usual.
			LOG(1, "[SignInRetry] Retry picked: signing in again (attempt %d)\n", g_failures + 1);
			GoTo(task, kStateSignIn);
			return;
		}

		// Continue, B, or anything else the window reports: what vanilla does on a failed
		// sign-in, minus its LOBBY_CannotLogin notice (the question already said it).
		LOG(1, "[SignInRetry] Continue picked (window answer %d): online without a sign-in, nothing is saved\n", answer);
		TusLatch() = 1;
		Game<TaskSwitchFn>(ADDR_NetTaskSwitch)(task, kTaskNetworkTop);
	}

	// Outer task 2, called by NetTask_Update in place of Task2_NetworkEntry.
	void __fastcall NetworkEntryTask(uint8_t* task)
	{
		if (Field(task, kTaskState) == kStateAskSignIn)
		{
			AskTick(task);
			return;
		}

		// State 100 acts on the sign-in answer on the first tick both of its waits are over;
		// a failure there would show LOBBY_CannotLogin and go online signed out.
		if (Field(task, kTaskState) == kStateSignIn && Field(task, kTaskEntering) == 0 &&
			Field(task, kTaskWait) <= 0 && Field(task, kTaskToastWait) <= 0)
		{
			int32_t result = Game<PollLoginFn>(kPollLoginRva)();
			if (result == 0 && g_testFailuresDone < Settings::settingsIni.signInTestFailures)
			{
				// TEST ONLY: drop the sign-in that just succeeded, so the game is signed out
				// exactly as after a real failure, and treat it as one.
				++g_testFailuresDone;
				Game<VoidFn>(kSignInResetRva)();
				result = kLoginFailed;
				LOG(1, "[SignInRetry] TEST: forced sign-in failure %d/%d\n",
					g_testFailuresDone, Settings::settingsIni.signInTestFailures);
			}
			if (result == kLoginFailed)
			{
				++g_failures;
				LOG(1, "[SignInRetry] sign-in to the profile server failed (%d this session); asking Retry / Continue\n", g_failures);
				Field(task, kTaskAnswered) = 1;
				// As vanilla does at this point: nothing may upload while signed out.
				TusLatch() = 1;
				GoTo(task, kStateAskSignIn);
				return;
			}
		}

		Game<TaskFn>(kNetworkEntryTaskRva)(task);
	}
}

void SignInRetry::InstallHooks()
{
	if (g_installed)
	{
		return;
	}
	if (!BytesMatch(kNetworkEntryCallRva, kNetworkEntryCall, sizeof(kNetworkEntryCall)) ||
		!BytesMatch(kLocalizeLookupRva, kLocalizeLookupHead, sizeof(kLocalizeLookupHead)))
	{
		LOG(1, "[SignInRetry] game code differs from the RE'd build; failed sign-ins left vanilla\n");
		return;
	}

	// The text first: without it the question would show its raw ids.
	g_lookupJmpBack = HookManager::SetHook("SignInRetryLocalize", static_cast<DWORD>(Base() + kLocalizeLookupRva),
		kLocalizeLookupPatchSize, reinterpret_cast<void*>(LocalizeLookupHook));
	if (g_lookupJmpBack == 0)
	{
		LOG(1, "[SignInRetry] localize hook not installed; failed sign-ins left vanilla\n");
		return;
	}

	const uintptr_t call = Base() + kNetworkEntryCallRva + 2;
	int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&NetworkEntryTask) - (call + 5));
	WriteToProtectedMemory(call + 1, reinterpret_cast<char*>(&rel), sizeof(rel));
	g_installed = true;
	LOG(1, "[SignInRetry] a failed sign-in now asks Retry / Continue\n");
}
