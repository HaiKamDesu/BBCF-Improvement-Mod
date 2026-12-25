#include "LongNameCopyGuard.h"

#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace
{
	// LobbyData_SendChat (VA 0x0046B840), the name copy:
	//   0046B8C9  6A 21           push 21h          count
	//   0046B8CB  FF 10           call [eax]        ISteamFriends::GetPersonaName -> src
	//   0046B8CD  50              push eax          src
	//   0046B8CE  8D 45 D8        lea  eax, [ebp-28h]
	//   0046B8D1  6A 20           push 20h          dstSize
	//   0046B8D3  50              push eax          dst
	//   0046B8D4  E8 E8 77 33 00  call _strncpy_s   (0x007A30C1, cdecl)
	//   0046B8D9  8B 07           mov  eax, [edi]
	//   ...       83 C4 10        add  esp, 10h     the caller pops the four arguments
	// Only the call's rel32 changes, so instruction boundaries, branch targets and the stack stay
	// exactly as the game built them. rel32 is position-independent: the same bytes at any base.
	constexpr uintptr_t kCallRva = 0x0006B8D4;
	constexpr uintptr_t kStrncpyRva = 0x003A30C1;
	constexpr uintptr_t kCheckFrom = 3;   // guard starts at the "push 20h"
	const uint8_t kExpected[] = { 0x6A, 0x20, 0x50, 0xE8, 0xE8, 0x77, 0x33, 0x00, 0x8B, 0x07 };

	constexpr size_t kGameDstSize = 0x20;
	constexpr size_t kGameCount = 0x21;

	using StrncpyFn = int(__cdecl*)(char* dst, size_t dstSize, const char* src, size_t count);
	StrncpyFn g_gameStrncpy = nullptr;
	std::atomic<bool> g_loggedOnce{ false };

	// strncpy_s(dst, dstSize, src, count) without the fast-fail: copies what fits, backs off to a
	// UTF-8 character boundary when it had to cut, and always leaves a 0 inside dst[0..dstSize).
	int __cdecl SafeNameCopy(char* dst, size_t dstSize, const char* src, size_t count)
	{
		if (dst == nullptr || dstSize == 0)
			return EINVAL;
		if (src == nullptr)
		{
			dst[0] = '\0';
			return EINVAL;
		}
		size_t len = 0;
		while (len < count && src[len] != '\0')
			++len;
		const size_t fullLen = len;
		if (len > dstSize - 1)
		{
			len = dstSize - 1;
			// src[len] is the first byte left out; while it continues a character, the character
			// it belongs to does not fit either.
			while (len > 0 && (static_cast<uint8_t>(src[len]) & 0xC0) == 0x80)
				--len;
		}
		std::memcpy(dst, src, len);
		dst[len] = '\0';
		if (len != fullLen && !g_loggedOnce.exchange(true))
		{
			LOG(1, "[LongNameCopyGuard] Steam name of %u+ bytes sent to the lobby as its first %u bytes (vanilla: "
				"strncpy_s fast-fails the game). Logged once per session.\n",
				static_cast<unsigned>(fullLen), static_cast<unsigned>(len));
		}
		return 0;
	}

	// ---- dev test ---------------------------------------------------------------------------
	struct Sample { const char* label; const char* name; };
	// UTF-8 bytes, as ISteamFriends::GetPersonaName returns them.
	const Sample kSamples[] =
	{
		{ "Kam (3 bytes)", "Kam" },
		{ "31 ASCII (fits)", "ABCDEFGHIJKLMNOPQRSTUVWXYZabcde" },
		{ "32 ASCII (Steam max)", "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdef" },
		{ "16 Cyrillic (32 bytes)", "\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94"
		                             "\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94\xD0\x94" },
		{ "11 hiragana (33 bytes)", "\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82"
		                             "\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82" },
		{ "10 hiragana (30 bytes, fits)", "\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82"
		                                   "\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82\xE3\x81\x82" },
		{ "8 emoji (32 bytes)", "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80"
		                         "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80" },
	};
	constexpr int kSampleCount = sizeof(kSamples) / sizeof(kSamples[0]);

	bool ValidUtf8(const uint8_t* s, size_t n)
	{
		for (size_t i = 0; i < n;)
		{
			const uint8_t c = s[i];
			const size_t extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 9;
			if (extra == 9)
				return false;
			for (size_t k = 1; k <= extra; ++k)
				if (i + k >= n || (s[i + k] & 0xC0) != 0x80)
					return false;
			i += 1 + extra;
		}
		return true;
	}

	int RunOne(int index, int vanilla)
	{
		// The call site's current target: ours once installed, the game's strncpy_s otherwise.
		const uintptr_t site = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) + kCallRva;
		const int32_t rel = *reinterpret_cast<const int32_t*>(site + 1);
		StrncpyFn target = reinterpret_cast<StrncpyFn>(site + 5 + rel);
		if (vanilla)
			target = g_gameStrncpy;
		if (target == nullptr)
			return -3;

		// The game's buffer: 0x21 zeroed bytes at [ebp-28h], with the stack beyond. 0xCC after the
		// 32 bytes the call may use shows any write past them.
		uint8_t buf[48];
		std::memset(buf, 0, 0x21);
		std::memset(buf + 0x21, 0xCC, sizeof(buf) - 0x21);
		const char* name = kSamples[index].name;
		LOG(1, "[LongNameCopyGuard] sample %d '%s' (%u bytes) through %s\n", index, kSamples[index].label,
			static_cast<unsigned>(std::strlen(name)), vanilla ? "the game's strncpy_s" :
			(target == reinterpret_cast<StrncpyFn>(&SafeNameCopy) ? "the patched call (guard)" : "the call site (unpatched)"));
		const int err = target(reinterpret_cast<char*>(buf), kGameDstSize, name, kGameCount);

		size_t len = 0;
		while (len < kGameDstSize && buf[len] != 0)
			++len;
		bool overrun = buf[0x20] != 0;
		for (size_t i = 0x21; i < sizeof(buf); ++i)
			overrun |= buf[i] != 0xCC;
		const bool terminated = len < kGameDstSize;
		const bool prefix = std::memcmp(buf, name, len) == 0;
		const bool utf8 = ValidUtf8(buf, len);
		const bool unchanged = terminated && name[len] == '\0';
		char hex[3 * 32 + 1] = {};
		for (size_t i = 0; i < len; ++i)
			sprintf_s(hex + i * 3, sizeof(hex) - i * 3, "%02X ", buf[i]);
		LOG(1, "[LongNameCopyGuard] sample %d '%s': err %d, %u bytes [%s], terminated %d, written past 32 %d, "
			"prefix %d, whole UTF-8 %d, name %s\n", index, kSamples[index].label, err, static_cast<unsigned>(len), hex,
			terminated, overrun, prefix, utf8, unchanged ? "unchanged" : "shortened");
		return (terminated && !overrun && prefix && utf8) ? 1 : -1;
	}
}

void InstallLongNameCopyGuard()
{
	const uintptr_t base = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	uint8_t* const site = reinterpret_cast<uint8_t*>(base + kCallRva);
	uint8_t* const check = site - kCheckFrom;
	if (IsBadReadPtr(check, sizeof(kExpected)) || std::memcmp(check, kExpected, sizeof(kExpected)) != 0 ||
		reinterpret_cast<uintptr_t>(site) + 5 + *reinterpret_cast<const int32_t*>(site + 1) != base + kStrncpyRva)
	{
		LOG(0, "[LongNameCopyGuard] Lobby name copy did not match the expected BBCF.exe; not patched.\n");
		return;
	}
	g_gameStrncpy = reinterpret_cast<StrncpyFn>(base + kStrncpyRva);

	const int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&SafeNameCopy) -
		(reinterpret_cast<uintptr_t>(site) + 5));
	DWORD old = 0;
	if (!VirtualProtect(site + 1, sizeof(newRel), PAGE_EXECUTE_READWRITE, &old))
	{
		LOG(1, "[LongNameCopyGuard] VirtualProtect failed (%lu); not installed\n", GetLastError());
		return;
	}
	std::memcpy(site + 1, &newRel, sizeof(newRel));
	VirtualProtect(site + 1, sizeof(newRel), old, &old);
	FlushInstructionCache(GetCurrentProcess(), site, 5);
	LOG(1, "[LongNameCopyGuard] Installed: a Steam name of 32+ bytes no longer fast-fails the game in a lobby\n");
}

int LongNameCopyGuard_RunSample(int sample, int vanilla)
{
	if (sample >= kSampleCount)
		return -3;
	if (sample >= 0)
		return RunOne(sample, vanilla);
	int result = 1;
	for (int i = 0; i < kSampleCount; ++i)
	{
		const int r = RunOne(i, vanilla);
		if (r != 1)
			result = r;
	}
	return result;
}
