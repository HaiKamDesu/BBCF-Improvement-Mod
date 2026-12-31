#include "ModGameText.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Hooks/HookManager.h"

#include <Windows.h>

#include <cstdint>
#include <cstring>

namespace
{
	// Localize_Helper (0x006B2070), thiscall(table, const char* key, int* outIndex), ret 8:
	// binary search of the loaded text ids, returns the text (UTF-16) or 0. Starts
	// push ebp / mov ebp,esp / sub esp,0Ch / push ebx / push esi / mov esi,ecx; the first
	// 6 bytes are replaced. No branch in the exe lands inside them (3 callers, all `call`).
	constexpr uintptr_t kLocalizeLookupRva = 0x2B2070;
	const uint8_t kLocalizeLookupHead[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x53, 0x56, 0x8B, 0xF1 };
	constexpr int kLocalizeLookupPatchSize = 6;

	constexpr char kKeyPrefix[] = "BBCFIM_";
	constexpr size_t kKeySize = 64;
	constexpr int kMaxTexts = 16;
	constexpr size_t kTextCapacity = 512;

	struct Entry
	{
		char key[kKeySize];
		// Never freed or moved: text elements keep the pointer for as long as they are shown.
		wchar_t text[kTextCapacity];
	};
	Entry g_entries[kMaxTexts] = {};
	int g_entryCount = 0;

	DWORD g_lookupJmpBack = 0;
	bool g_installTried = false;

	uintptr_t Base()
	{
		return reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	}

	// The English game font has no accented letters (an o with an acute accent draws as a
	// stray icon, checked in-game), so they are written without the accent; anything else
	// outside ASCII is dropped.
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

	const wchar_t* __cdecl LookupModText(const char* key)
	{
		if (key == nullptr || strncmp(key, kKeyPrefix, sizeof(kKeyPrefix) - 1) != 0)
		{
			return nullptr;
		}
		for (int i = 0; i < g_entryCount; ++i)
		{
			if (strcmp(key, g_entries[i].key) == 0)
			{
				return g_entries[i].text[0] != 0 ? g_entries[i].text : nullptr;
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
}

bool ModGameText::Install()
{
	if (g_installTried)
	{
		return g_lookupJmpBack != 0;
	}
	g_installTried = true;
	const uint8_t* const at = reinterpret_cast<const uint8_t*>(Base() + kLocalizeLookupRva);
	if (IsBadReadPtr(at, sizeof(kLocalizeLookupHead)) || memcmp(at, kLocalizeLookupHead, sizeof(kLocalizeLookupHead)) != 0)
	{
		LOG(1, "[ModGameText] localize lookup differs from the RE'd build; the mod's game-UI texts are off\n");
		return false;
	}
	g_lookupJmpBack = HookManager::SetHook("ModGameTextLocalize", static_cast<DWORD>(Base() + kLocalizeLookupRva),
		kLocalizeLookupPatchSize, reinterpret_cast<void*>(LocalizeLookupHook));
	if (g_lookupJmpBack == 0)
	{
		LOG(1, "[ModGameText] localize hook not installed; the mod's game-UI texts are off\n");
		return false;
	}
	return true;
}

void ModGameText::Set(const char* key, const std::string& utf8)
{
	if (key == nullptr || strncmp(key, kKeyPrefix, sizeof(kKeyPrefix) - 1) != 0 || strlen(key) >= kKeySize)
	{
		return;
	}
	Entry* entry = nullptr;
	for (int i = 0; i < g_entryCount && entry == nullptr; ++i)
	{
		if (strcmp(key, g_entries[i].key) == 0)
		{
			entry = &g_entries[i];
		}
	}
	if (entry == nullptr)
	{
		if (g_entryCount >= kMaxTexts)
		{
			LOG(1, "[ModGameText] no room for text id %s\n", key);
			return;
		}
		entry = &g_entries[g_entryCount];
		strncpy_s(entry->key, kKeySize, key, _TRUNCATE);
		++g_entryCount;
	}

	wchar_t wide[kTextCapacity] = {};
	if (MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, wide, static_cast<int>(kTextCapacity)) <= 0)
	{
		// Too long for the buffer: keep what fits.
		MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(kTextCapacity / 2), wide, static_cast<int>(kTextCapacity - 1));
		wide[kTextCapacity - 1] = 0;
	}
	wchar_t* const out = entry->text;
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
