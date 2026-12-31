#include "OnlineLobbyConfirm.h"

#include "Core/Localization.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/ModGameText.h"
#include "Hooks/HookManager.h"

#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace
{
	// ---- game addresses (RVAs; BBCF loads at 0x5F0000, not 0x400000) ------------------------

	// MainMenu_ItemDecide (VA 0x0071A5A0, the ledger's "MainMenu_OpenKeyConfig"),
	// thiscall(mm, viaId11), ret 4. One caller (MainMenu_ListTick); no branch into bytes 1..5.
	constexpr uintptr_t kItemDecideRva = 0x0031A5A0;
	const uint8_t kItemDecidePrologue[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C };

	// MainMenu_ListTick (VA 0x0071A0D0), fastcall(mm), ret. One caller (MainMenuNet_Dispatch).
	constexpr uintptr_t kListTickRva = 0x0031A0D0;
	const uint8_t kListTickPrologue[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44 };

	constexpr uintptr_t kItemLockedRva = 0x0030E4A0;    // MainMenu_IsItemUnlocked, thiscall(mm, item), ret 4 -> al
	constexpr uintptr_t kNetStateRva = 0x000A40A0;      // cdecl() -> int* (net sign-in state)
	constexpr uintptr_t kMsgWinGetRva = 0x00295830;     // cdecl(int which) -> msgWin (0 = the shared one)
	constexpr uintptr_t kMsgParamsCtorRva = 0x00082AB0; // fastcall(params)
	constexpr uintptr_t kMsgParamsYesNoRva = 0x00298340;// fastcall(params): buttons MSGW_OK=1 / MSGW_NG=2, cursor on NG
	constexpr uintptr_t kMsgWinOpenRva = 0x00297A30;    // thiscall(msgWin, params*), ret 4 -> handle

	// Main menu object: current category index +0x6B74, categories at +0x74 (stride 0x6B0) with
	// the cursor at +0xBC and items at +0xC0 (stride 0x44, item id first).
	constexpr int kOnlineLobbyItem = 0x12;

	// Message window: +0x264 open, +0x268 answer (valid for the frame it closes on), +0x298 the
	// handle MsgWindow_Open returned.
	constexpr size_t kMsgOpen = 0x264;
	constexpr size_t kMsgAnswer = 0x268;
	constexpr size_t kMsgHandle = 0x298;
	constexpr int kAnswerYes = 1;
	constexpr size_t kMsgParamsSize = 0x264;
	constexpr size_t kMsgParamsText = 0x4;   // char[0x40], a text id looked up through Localize_Helper

	constexpr size_t kMsgParamsButtons = 0x94; // char[0x40] per button label id
	constexpr size_t kMsgKeySize = 0x40;

	const char kTextId[] = "BBCFIM_OnlineLobbyConfirm";
	// The game's yes/no windows label the buttons OK / Cancel (MSGW_OK / MSGW_NG); this
	// question asks Yes / No.
	const char kYesId[] = "BBCFIM_Yes";
	const char kNoId[] = "BBCFIM_No";

	DWORD g_itemDecideBack = 0;
	DWORD g_listTickBack = 0;

	// The window we opened: the main menu it belongs to and its handle. Game thread only.
	uintptr_t g_pendingMenu = 0;
	int g_pendingHandle = 0;

	uintptr_t Base() { return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()); }

	// The translated question, with the game's "^n;" for each new line.
	void SetQuestionText()
	{
		const std::string& text = L("You are about to connect to the Online Lobby.\nThis can take a few minutes.\nAre you sure?");
		std::string game;
		for (char c : text)
		{
			if (c == '\n') game += "^n;";
			else if (c == '^') game += ' ';   // never open a format code by accident
			else game += c;
		}
		ModGameText::Set(kTextId, game);
		ModGameText::Set(kYesId, L("Yes"));
		ModGameText::Set(kNoId, L("No"));
	}

	void CopyKey(uint8_t* params, size_t offset, const char* key)
	{
		std::memset(params + offset, 0, kMsgKeySize);
		strncpy_s(reinterpret_cast<char*>(params + offset), kMsgKeySize, key, _TRUNCATE);
	}

	int CurrentItem(uintptr_t mm)
	{
		const int cat = *reinterpret_cast<int*>(mm + 0x6B74);
		const uintptr_t catBase = mm + static_cast<uintptr_t>(cat) * 0x6B0;
		const int cursor = *reinterpret_cast<int*>(catBase + 0xBC);
		return *reinterpret_cast<int*>(catBase + 0xC0 + static_cast<uintptr_t>(cursor) * 0x44);
	}

	uintptr_t MsgWin()
	{
		using GetFn = uintptr_t(__cdecl*)(int);
		return reinterpret_cast<GetFn>(Base() + kMsgWinGetRva)(0);
	}

	// Returns 1 when the window was opened (the game's decide must not run now).
	int __cdecl OnItemDecide(uintptr_t mm, int viaId11)
	{
		if (!Settings::settingsIni.confirmOnlineLobby || viaId11 != 0 || mm == 0)
			return 0;
		if (CurrentItem(mm) != kOnlineLobbyItem)
			return 0;
		// Only where the game itself would start the lobby connect (MainMenu_ItemDecide
		// 0x0071A5F6..0x0071A61F): the item is unlocked and the sign-in state is 0 or 3.
		using LockedFn = bool(__fastcall*)(uintptr_t, int, int);
		if (!reinterpret_cast<LockedFn>(Base() + kItemLockedRva)(mm, 0, kOnlineLobbyItem))
			return 0;
		using NetStateFn = int* (__cdecl*)();
		const int* state = reinterpret_cast<NetStateFn>(Base() + kNetStateRva)();
		if (state != nullptr && *state != 0 && *state != 3)
			return 0;
		const uintptr_t win = MsgWin();
		if (win == 0 || *reinterpret_cast<int*>(win + kMsgOpen) != 0)
			return 0;   // another message is up: never stack ours on it

		SetQuestionText();
		alignas(8) uint8_t params[kMsgParamsSize + 0x10] = {};
		using ParamsFn = void(__fastcall*)(void*);
		reinterpret_cast<ParamsFn>(Base() + kMsgParamsCtorRva)(params);
		reinterpret_cast<ParamsFn>(Base() + kMsgParamsYesNoRva)(params);
		CopyKey(params, kMsgParamsText, kTextId);
		CopyKey(params, kMsgParamsButtons, kYesId);             // answer 1
		CopyKey(params, kMsgParamsButtons + kMsgKeySize, kNoId); // answer 2, also Back; the cursor starts here
		using OpenFn = int(__fastcall*)(uintptr_t, int, void*);
		g_pendingHandle = reinterpret_cast<OpenFn>(Base() + kMsgWinOpenRva)(win, 0, params);
		g_pendingMenu = mm;
		LOG(1, "[LobbyConfirm] ONLINE LOBBY chosen: asking first (handle %d)\n", g_pendingHandle);
		return 1;
	}

	// Called in place of the original item-decide on Yes.
	void __declspec(naked) OriginalItemDecide()
	{
		__asm
		{
			push ebp
			mov ebp, esp
			sub esp, 0Ch
			jmp [g_itemDecideBack]
		}
	}

	// Returns 1 to skip this frame's MainMenu_ListTick (the window is ours and still up, or
	// the answer was just handled).
	int __cdecl OnListTick(uintptr_t mm)
	{
		if (g_pendingMenu == 0)
			return 0;
		if (g_pendingMenu != mm)
		{
			// A new menu object: ours went away with the old scene.
			g_pendingMenu = 0;
			return 0;
		}
		const uintptr_t win = MsgWin();
		if (win == 0)
		{
			g_pendingMenu = 0;
			return 0;
		}
		if (*reinterpret_cast<int*>(win + kMsgOpen) != 0)
			return 1;   // still asking; the menu stays frozen behind it
		const int answer = *reinterpret_cast<int*>(win + kMsgHandle) == g_pendingHandle
			? *reinterpret_cast<int*>(win + kMsgAnswer) : 0;
		g_pendingMenu = 0;
		if (answer == kAnswerYes && CurrentItem(mm) == kOnlineLobbyItem)
		{
			LOG(1, "[LobbyConfirm] Yes: connecting to the online lobby\n");
			using DecideFn = void(__fastcall*)(uintptr_t, int, int);
			reinterpret_cast<DecideFn>(reinterpret_cast<void*>(OriginalItemDecide))(mm, 0, 0);
			return 1;
		}
		LOG(1, "[LobbyConfirm] No (answer %d): staying in the menu\n", answer);
		*reinterpret_cast<int*>(mm + 0x10) = 4;   // the menu's own input delay, as after a page change
		return 1;
	}

	void __declspec(naked) ItemDecideHook()
	{
		__asm
		{
			push ecx
			push dword ptr [esp + 8]   // viaId11
			push ecx                   // mm
			call OnItemDecide
			add esp, 8
			pop ecx
			test eax, eax
			jz original
			ret 4
		original:
			push ebp
			mov ebp, esp
			sub esp, 0Ch
			jmp [g_itemDecideBack]
		}
	}

	void __declspec(naked) ListTickHook()
	{
		__asm
		{
			push ecx
			push ecx
			call OnListTick
			add esp, 4
			pop ecx
			test eax, eax
			jz original
			ret
		original:
			push ebp
			mov ebp, esp
			sub esp, 44h
			jmp [g_listTickBack]
		}
	}

	bool Matches(uintptr_t rva, const uint8_t* bytes, size_t n)
	{
		const void* p = reinterpret_cast<const void*>(Base() + rva);
		return !IsBadReadPtr(p, n) && std::memcmp(p, bytes, n) == 0;
	}
}

void InstallOnlineLobbyConfirm()
{
	if (!Matches(kItemDecideRva, kItemDecidePrologue, sizeof(kItemDecidePrologue)) ||
		!Matches(kListTickRva, kListTickPrologue, sizeof(kListTickPrologue)))
	{
		LOG(0, "[LobbyConfirm] Main menu code did not match the expected BBCF.exe; no Online Lobby confirmation.\n");
		return;
	}
	if (!ModGameText::Install())
	{
		LOG(0, "[LobbyConfirm] Could not hook the text lookup; no Online Lobby confirmation.\n");
		return;
	}
	g_listTickBack = HookManager::SetHook("LobbyConfirmTick", static_cast<DWORD>(Base() + kListTickRva),
		sizeof(kListTickPrologue), reinterpret_cast<void*>(ListTickHook));
	if (!g_listTickBack)
	{
		LOG(0, "[LobbyConfirm] Could not hook the main menu list; no Online Lobby confirmation.\n");
		return;
	}
	g_itemDecideBack = HookManager::SetHook("LobbyConfirmDecide", static_cast<DWORD>(Base() + kItemDecideRva),
		sizeof(kItemDecidePrologue), reinterpret_cast<void*>(ItemDecideHook));
	LOG(1, "[LobbyConfirm] %s\n", g_itemDecideBack ? "Installed (setting ConfirmOnlineLobby)"
		: "Could not hook the main menu decide; no Online Lobby confirmation");
}
