#include "CaretTextGuard.h"

#include "Core/logger.h"
#include "Core/utils.h"
#include "Hooks/HookManager.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace
{
	// LocalizeText_NextToken (VA 0x006B1CE0), cdecl(const uint16_t** cursor, bool formatting), plain
	// `ret`, returns the token in eax (low word kind, high word character: kind 0 = a character).
	// Its prologue is the patch site; the four callers (0x006AF263, 0x006AF35D, 0x006AFCD7,
	// 0x006B18C6) all call the entry and no branch lands in bytes 1..5.
	//   55          push ebp
	//   8B EC       mov  ebp, esp
	//   83 EC 2C    sub  esp, 2Ch
	constexpr uintptr_t kTokenRva = 0x002B1CE0;
	const uint8_t kTokenPrologue[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x2C };

	// The same limits the game asserts on (0x006B1D50..0x006B1D58): the code's text, after the
	// letter, may hold up to 32 characters before the ';'.
	constexpr uint16_t kCaret = 0x5E;   // '^'
	constexpr uint16_t kCodeEnd = 0x3B; // ';'
	constexpr int kMaxCodeText = 32;

	DWORD g_tokenBack = 0;
	std::atomic<bool> g_loggedOnce{ false };

	// 0 = let the game read this token; otherwise the token to answer with (never 0: the
	// character sits in the high word).
	uint32_t __cdecl StrayCaretToken(const uint16_t** cursor, uint32_t formatting)
	{
		if ((formatting & 0xFF) == 0 || cursor == nullptr)
			return 0;
		const uint16_t* const text = *cursor;
		if (text == nullptr || text[0] != kCaret)
			return 0;
		// The game reads text[1] as the code letter and scans from text[2]. A string that ends
		// at the letter would have it scan past its own end.
		bool closed = false;
		if (text[1] != 0)
		{
			for (int i = 0; i <= kMaxCodeText; ++i)
			{
				const uint16_t c = text[2 + i];
				if (c == kCodeEnd) { closed = true; break; }
				if (c == 0 || i == kMaxCodeText) break;
			}
		}
		if (closed)
			return 0;
		if (!g_loggedOnce.exchange(true))
		{
			LOG(1, "[CaretTextGuard] Text with an unclosed '^' code drawn as a plain '^' (vanilla: BB_Assert "
				"cons_LocalizeText.cpp line 995 and the game quits). Logged once per session.\n");
		}
		*cursor = text + 1;
		return static_cast<uint32_t>(kCaret) << 16;   // kind 0, character '^'
	}

	void __declspec(naked) TokenHook()
	{
		__asm
		{
			push dword ptr [esp + 8]   // formatting
			push dword ptr [esp + 8]   // cursor
			call StrayCaretToken
			add esp, 8
			test eax, eax
			jz original
			ret
		original:
			push ebp
			mov ebp, esp
			sub esp, 2Ch
			jmp[g_tokenBack]
		}
	}

	// ---- dev test ---------------------------------------------------------------------------
	// LocalizeText_Layout (VA 0x006AF180), fastcall(holder): holder[0] = the text object; lays the
	// text out in lines (count +0x8, widest +0xC, per-line widths +0x10) unless +0x4 is already
	// set. Raw text: +0x330 != 0 (no localization lookup), +0x364 == 0 (narrow, widened bytewise,
	// formatting on) - how a player name reaches it.
	constexpr uintptr_t kLayoutRva = 0x002AF180;
	const uint8_t kLayoutPrologue[] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x30, 0x04, 0x00, 0x00 };

	struct Sample { const char* label; uint8_t bytes[16]; };
	// The bytes the game's narrow walk sees, up to the first 0 (a UTF-16LE name stops at its first
	// 0x00 byte, which is why an ASCII character before the 0x5E hides it).
	const Sample kSamples[] =
	{
		{ "Kam (ASCII)",                     { 'K', 'a', 'm' } },
		{ "zozo U+305E x2 as UTF-16LE",      { 0x5E, 0x30, 0x5E, 0x30 } },          // first '^' -> 'A' by the game
		{ "nen U+5E74 as UTF-16LE",          { 0x74, 0x5E } },                      // '^' then the end
		{ "heart + caret as UTF-16LE",       { 0x64, 0x27, 0x5E } },                // U+2764 U+005E
		{ "a^b (ASCII)",                     { 'a', '^', 'b' } },
		{ "x^0;y closed code (ASCII)",       { 'x', '^', '0', ';', 'y' } },         // vanilla path, unchanged
		{ "A^n;B new-line code (ASCII)",     { 'A', '^', 'n', ';', 'B' } },         // two lines
	};
	constexpr int kSampleCount = sizeof(kSamples) / sizeof(kSamples[0]);

	alignas(16) uint8_t g_textObject[0x400];
	char g_sampleText[32];
	int32_t g_holder[4];

	int MeasureOne(int index)
	{
		const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		const uint8_t* layout = reinterpret_cast<const uint8_t*>(base + kLayoutRva);
		if (std::memcmp(layout, kLayoutPrologue, sizeof(kLayoutPrologue)) != 0)
			return -3;
		std::memset(g_textObject, 0, sizeof(g_textObject));
		std::memset(g_sampleText, 0, sizeof(g_sampleText));
		std::memcpy(g_sampleText, kSamples[index].bytes, sizeof(kSamples[index].bytes));
		*reinterpret_cast<const char**>(g_textObject + 0x314) = g_sampleText;
		*reinterpret_cast<int32_t*>(g_textObject + 0x330) = 1;   // raw text
		g_holder[0] = static_cast<int32_t>(reinterpret_cast<uintptr_t>(g_textObject));
		g_holder[1] = 0;
		LOG(1, "[CaretTextGuard] measuring sample %d '%s'\n", index, kSamples[index].label);
		using LayoutFn = void(__fastcall*)(int32_t* holder);
		reinterpret_cast<LayoutFn>(base + kLayoutRva)(g_holder);
		const int32_t lines = *reinterpret_cast<int32_t*>(g_textObject + 0x8);
		const int32_t widest = *reinterpret_cast<int32_t*>(g_textObject + 0xC);
		const uint16_t* wide = *reinterpret_cast<uint16_t**>(g_textObject + 0x1A4);
		char shown[40] = {};
		for (int i = 0; wide != nullptr && i < 32 && wide[i] != 0; ++i)
			shown[i] = (wide[i] >= 0x20 && wide[i] < 0x7F) ? static_cast<char>(wide[i]) : '?';
		LOG(1, "[CaretTextGuard] sample %d '%s': text the layout read \"%s\", %d line(s), widest %d, line 1 %d, line 2 %d\n",
			index, kSamples[index].label, shown, lines, widest,
			*reinterpret_cast<int32_t*>(g_textObject + 0x10), *reinterpret_cast<int32_t*>(g_textObject + 0x14));
		return 1;
	}
}

void InstallCaretTextGuard()
{
	const uintptr_t site = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) + kTokenRva;
	if (IsBadReadPtr(reinterpret_cast<const void*>(site), sizeof(kTokenPrologue)) ||
		std::memcmp(reinterpret_cast<const void*>(site), kTokenPrologue, sizeof(kTokenPrologue)) != 0)
	{
		LOG(0, "[CaretTextGuard] Text token reader did not match the expected BBCF.exe; not patched.\n");
		return;
	}
	g_tokenBack = HookManager::SetHook("CaretTextGuard", static_cast<DWORD>(site), sizeof(kTokenPrologue),
		reinterpret_cast<void*>(TokenHook));
	LOG(1, "[CaretTextGuard] %s\n", g_tokenBack ? "Installed: a name with an unclosed '^' code no longer asserts (line 995)"
		: "Could not install the text token guard");
}

int CaretTextGuard_MeasureSample(int sample)
{
	if (sample >= kSampleCount)
		return -3;
	if (sample >= 0)
		return MeasureOne(sample);
	for (int i = 0; i < kSampleCount; ++i)
	{
		const int r = MeasureOne(i);
		if (r != 1)
			return r;
	}
	return 1;
}
