#include "SignInRetry.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/GhidraDefs.h"
#include "Game/ModGameText.h"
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
		ModGameText::Set(kTextKeys[Text_Message], L("Couldn't sign in to the profile server.") + "^n;" +
			L("If you continue, your match results won't be saved to the server."));
		ModGameText::Set(kTextKeys[Text_Retry], L("Retry"));
		ModGameText::Set(kTextKeys[Text_Continue], L("Continue without saving"));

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
	if (!BytesMatch(kNetworkEntryCallRva, kNetworkEntryCall, sizeof(kNetworkEntryCall)))
	{
		LOG(1, "[SignInRetry] game code differs from the RE'd build; failed sign-ins left vanilla\n");
		return;
	}

	// The text first: without it the question would show its raw ids.
	if (!ModGameText::Install())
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
