#pragma once

#include <functional>

// One worker thread, at the system's background I/O priority, for file work the overlay asks
// for while it draws (bot summaries and versions, the bot cards' full-size art). One job at a
// time: a dozen threads reading big files at once kept a hard drive so busy that the overlay's
// own small reads on the game thread (bot.ini, scorecards) waited behind them - 15 and 53 s
// stalls opening the Ghost Bots page (2026-11-22). At background priority the game's reads go
// first.
namespace BackgroundIo
{
	// `first`: ahead of what is waiting (something on screen waits for it).
	void Post(std::function<void()> job, bool first = false);

	// A second worker at NORMAL priority, one job at a time, for the few small reads the F1 menu
	// shows first (the stage, song and composed-CD picture caches, a few MB each). In the shared
	// queue they waited behind whatever ran there at background priority, and background I/O gets
	// almost no disk time while something else reads hard (a Steam download, a copy): on
	// 2026-12-19 the stage card was still empty 4 minutes after boot. Not for big or many jobs.
	void PostPictures(std::function<void()> job, bool first = false);
}
