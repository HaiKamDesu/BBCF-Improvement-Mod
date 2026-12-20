#include "TickProfiler.h"

#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace TickProfiler
{
namespace
{
	constexpr uintptr_t kImageBase = 0x00400000;    // BBCF.exe's preferred base: addresses are written as in the decompile
	constexpr uintptr_t kFrameTick = 0x0056B1F0;    // Battle_FrameTick
	constexpr uintptr_t kFrameTickSize = 1512;
	constexpr size_t kStackCopy = 16 * 1024;

	HANDLE g_thread = nullptr;
	uintptr_t g_stackBase = 0, g_stackLimit = 0;   // the game thread's stack (its thread block, read on that thread)
	uintptr_t g_base = 0, g_end = 0;   // the running image
	volatile long* g_busy = nullptr;

	std::unordered_map<uint32_t, uint32_t> g_exclusive, g_inclusive, g_site;
	uint64_t g_samples = 0, g_tries = 0;

	uint32_t Original(uintptr_t a) { return (uint32_t)(a - g_base + kImageBase); }
	bool InImage(uintptr_t a) { return a >= g_base && a < g_end; }

	void Dump()
	{
		wchar_t name[64];
		swprintf_s(name, L"BBCF_IM\\ReplayAI\\profile_%lu.txt", GetCurrentProcessId());
		FILE* f = nullptr;
		if (_wfopen_s(&f, GamePathW(name).c_str(), L"wb") != 0 || !f)
			return;
		fprintf(f, "samples %llu tries %llu\n", (unsigned long long)g_samples, (unsigned long long)g_tries);
		for (const auto& e : g_exclusive)
			fprintf(f, "E %08X %u\n", e.first, e.second);
		for (const auto& e : g_inclusive)
			fprintf(f, "I %08X %u\n", e.first, e.second);
		for (const auto& e : g_site)
			fprintf(f, "S %08X %u\n", e.first, e.second);
		fclose(f);
	}

	DWORD WINAPI Run(void*)
	{
		timeBeginPeriod(1);
		std::vector<uint8_t> copy(kStackCopy);
		ULONGLONG lastDump = GetTickCount64();
		std::unordered_set<uint32_t> seen;
		for (;;)
		{
			Sleep(1);
			if (GetTickCount64() - lastDump > 15000)
			{
				lastDump = GetTickCount64();
				Dump();
			}
			if (!*g_busy)
				continue;
			++g_tries;
			if (SuspendThread(g_thread) == (DWORD)-1)
				continue;
			CONTEXT ctx = {};
			ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
			size_t got = 0;
			const bool busy = *g_busy != 0;
			if (busy && GetThreadContext(g_thread, &ctx) && ctx.Esp >= g_stackLimit && ctx.Esp < g_stackBase)
			{
				// ReadProcessMemory, not a plain copy: a bad range is an error here, not a fault
				// (a plain memcpy crashed this thread once, 2026-11-20, read at 0x3E3854EF).
				SIZE_T read = 0;
				const size_t want = (std::min)(kStackCopy, (size_t)(g_stackBase - ctx.Esp));
				if (ReadProcessMemory(GetCurrentProcess(), (const void*)(uintptr_t)ctx.Esp, copy.data(), want, &read))
					got = read;
			}
			ResumeThread(g_thread);
			if (!got)
				continue;

			// Only now, with the game running again, read the copy.
			++g_samples;
			if (InImage(ctx.Eip))
				++g_exclusive[Original(ctx.Eip)];
			else
				++g_exclusive[0];   // outside BBCF.exe (d3dx9, the CRT, the mod)
			auto word = [&](uintptr_t at, uint32_t& out) {
				if (at < ctx.Esp || at + 4 > ctx.Esp + got)
					return false;
				memcpy(&out, copy.data() + (at - ctx.Esp), 4);
				return true;
			};
			seen.clear();
			uintptr_t ebp = ctx.Ebp;
			for (int depth = 0; depth < 64; ++depth)
			{
				uint32_t next = 0, ret = 0;
				if (!word(ebp, next) || !word(ebp + 4, ret))
					break;
				if (InImage(ret) && seen.insert(Original(ret)).second)
					++g_inclusive[Original(ret)];
				if (next <= ebp)
					break;
				ebp = next;
			}
			// Which of Battle_FrameTick's calls is running: its return address on the stack.
			for (size_t o = 0; o + 4 <= got; o += 4)
			{
				uint32_t w;
				memcpy(&w, copy.data() + o, 4);
				if (InImage(w))
				{
					const uint32_t a = Original(w);
					if (a > kFrameTick && a < kFrameTick + kFrameTickSize)
					{
						++g_site[a];
						break;
					}
				}
			}
		}
	}
}

void StartIfAsked(volatile long* busy)
{
	if (g_thread || GetFileAttributesW(GamePathW(L"BBCF_IM\\ReplayAI\\profile.txt").c_str()) == INVALID_FILE_ATTRIBUTES)
		return;
	g_busy = busy;
	const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
	g_stackBase = (uintptr_t)tib->StackBase;
	g_stackLimit = (uintptr_t)tib->StackLimit;
	g_base = (uintptr_t)GetModuleHandleW(nullptr);
	const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(g_base + ((const IMAGE_DOS_HEADER*)g_base)->e_lfanew);
	g_end = g_base + nt->OptionalHeader.SizeOfImage;
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_thread,
		THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);
	if (!g_thread)
		return;
	CreateThread(nullptr, 0, Run, nullptr, 0, nullptr);
	LOG(1, "[TickProfiler] sampling the game thread's fast-forward ticks\n");
}
}
