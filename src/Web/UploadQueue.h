#pragma once

#include <cstddef>
#include <string>

// Replays whose upload failed because the database server was down (2026-12-29: ~10 h down,
// every match of that window was lost). Each one is kept in BBCF_IM\upload_queue as
// <hash>.dat (the 64 KiB body exactly as it was sent) + <hash>.meta (the X-BBCF-IM-Version of
// the build that recorded it, when, and the consent that allowed the upload), and sent again
// later, byte for byte the same request. The server files a replay under a hash of its players
// and inputs, so a replay that did arrive after all is not stored twice.
//
// Only replays that were being uploaded get here (the upload path already checked the player's
// yes, the opponent's veto and Ghost Bot recordings: ReplayUploadAllowed). If the player says
// no to uploads later, the whole queue is deleted.
//
// Sent from one worker thread, one at a time, oldest first, never during an online match (from
// character select to the victory screen): about 20 s after boot, when a replay database
// request sees the server back (ReplayDb::HasV2), after any fresh upload goes through, and
// otherwise after a backoff (2 min, doubling to 30 min). Stops at the first failure.
// Caps: 500 replays, 40 MB, 30 days; the oldest go first.
namespace UploadQueue
{
	// Once, after the overlay is up (any thread; it only starts the worker).
	void Start();
	// An upload that got "server down" (httpStatus 0 = no answer): keep it. Worker threads only
	// (writes a file). version: the recording build's X-BBCF-IM-Version value; consent: why the
	// upload was allowed (ReplayUploadAllowed).
	void Add(const unsigned char* data, size_t size, const std::string& version, const std::string& consent, int httpStatus);
	// The server answers again (a replay database request, or an upload went through): try now.
	void Kick();
	// How many replays are waiting (any thread, no disk access).
	int Count();
}
