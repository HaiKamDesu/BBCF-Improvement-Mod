#include "OverlayProfile.h"

#include "Core/logger.h"

#include <Windows.h>
#include <algorithm>
#include <stdio.h>

namespace OverlayProfile
{
	namespace
	{
		constexpr double kSlowMs = 20.0;
		constexpr int kMaxPieces = 96;
		struct Piece { const char* name; int index; long long ticks; };
		Piece g_pieces[kMaxPieces];
		int g_count = 0;
		long long g_begin = 0, g_last = 0;
		bool g_open = false;
		double g_tickMs = 0.0;
		ULONGLONG g_lastLogMs = 0;
		unsigned g_unlogged = 0;
		double g_unloggedWorstMs = 0.0;

		long long Now()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}
	}

	void Begin()
	{
		if (g_tickMs == 0.0)
		{
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			g_tickMs = 1000.0 / (double)f.QuadPart;
		}
		g_count = 0;
		g_begin = g_last = Now();
		g_open = true;
	}

	void Mark(const char* name, int index)
	{
		if (!g_open)
			return;
		const long long now = Now();
		if (g_count < kMaxPieces)
			g_pieces[g_count++] = { name, index, now - g_last };
		g_last = now;
	}

	void End()
	{
		if (!g_open)
			return;
		Mark("(rest)");
		g_open = false;
		const double totalMs = (g_last - g_begin) * g_tickMs;
		if (totalMs < kSlowMs)
			return;
		const ULONGLONG nowMs = GetTickCount64();
		if (nowMs - g_lastLogMs < 1000)
		{
			++g_unlogged;
			g_unloggedWorstMs = (std::max)(g_unloggedWorstMs, totalMs);
			return;
		}
		g_lastLogMs = nowMs;
		std::sort(g_pieces, g_pieces + g_count, [](const Piece& a, const Piece& b) { return a.ticks > b.ticks; });
		char line[512];
		int at = sprintf_s(line, "[OverlaySlow] %.1f ms:", totalMs);
		for (int i = 0; i < g_count && i < 6 && at > 0 && at < (int)sizeof(line) - 48; ++i)
		{
			const double ms = g_pieces[i].ticks * g_tickMs;
			if (ms < 0.5)
				break;
			at += g_pieces[i].index >= 0
				? sprintf_s(line + at, sizeof(line) - at, " %s#%d %.1f,", g_pieces[i].name, g_pieces[i].index, ms)
				: sprintf_s(line + at, sizeof(line) - at, " %s %.1f,", g_pieces[i].name, ms);
		}
		if (at > 0 && line[at - 1] == ',')
			line[--at] = 0;
		if (g_unlogged)
			sprintf_s(line + at, sizeof(line) - at, " (+%u slow frames since the last line, worst %.1f ms)", g_unlogged, g_unloggedWorstMs);
		g_unlogged = 0;
		g_unloggedWorstMs = 0.0;
		LOG(1, "%s\n", line);
	}
}
