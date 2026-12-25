#pragma once

#include <cstdint>

// Asynchronous match-result upload ("Option C": the game's transport, our scheduling and
// persistence). Ledger: docs/Decompilation/ResultUpload.md.
//
// Vanilla holds the Rematch / result window (Winner_Phase0 -> MatchCtx_PostMatchTick state 7)
// until ArcSys's profile server has answered the profile upload, up to 3000 frames, and then
// ignores the answer: a failed upload is simply forgotten, and leaving network mode or
// closing the game afterwards loses that result for good.
//
// With this module:
//   - UploadOwnProfile (0x004A96D0) seals the live profile as the game does and copies it into
//     a private snapshot; nothing ever sends the live blob, so nothing can change under an
//     upload in flight. Only the newest snapshot is ever sent; never an older one after it.
//   - A scheduler on the game thread submits it through the game's own Transfer_SubmitUpload
//     the moment the single CUMSTask worker is idle, and watches the job finish.
//   - OwnProfileUploadPoll (0x004B8D30) answers from the scheduler, so every synchronous caller
//     (ranked state 0x37, the network-entry sync) still waits for the real answer.
//   - The post-match call (0x004A868A) waits for the real answer for a short grace (150 frames)
//     and then lets the window open while the job continues - only once the snapshot is safely
//     on disk (pending_<id>.dat), so quitting, a crash or a dead server cannot lose the result.
//   - Failed jobs are retried with back-off; the next network entry sends what is left.
namespace ResultUpload
{
	// Called by ProfileSync::InstallHooks once its upload guard is in (the upload hook is
	// shared). Installs the poll replacement and, with AsyncResultUpload on, the post-match
	// call. Does nothing on a build whose bytes differ.
	void InstallHooks();
	bool Installed();

	// Game thread, every frame (MatchState::OnUpdate).
	void Tick();

	// From the shared UploadOwnProfile hook, after the upload guard allowed it. `caller` is the
	// return address of the game's call (to name the reason in the log). Returns what the
	// game's function returns (0: queued).
	int32_t OnUploadRequested(uintptr_t caller);

	// ProfileSync asks for an upload of the live profile outside the game's own callers
	// (results recovered from the last session, a disconnect charged for a tampered pending
	// file). Same path as the game's call. `ranked`: the profile holds a ranked result (or
	// charge) that the download did not, which the ranked-match count alone may not show (a
	// 0x37 pre-match charge adds none); the pending file written from it keeps the ranked flag,
	// so deleting it is still charged.
	void RequestSnapshot(const char* why, bool ranked = false);
	// The live profile was just downloaded at network entry: the baseline for "did this
	// snapshot add a ranked result", and the end of any doubt about older jobs.
	void OnProfileDownloaded(const uint8_t* blob);
	// The recovery uploaded `results` match result(s) from the last session; say so once
	// the server confirms.
	void NoteRecoveredResults(int results);

	// A result the server has not confirmed yet: in flight, queued or waiting for a retry.
	bool HasUnconfirmed();

	// WM_CLOSE from the game window. True: hold the close (a result is still being saved);
	// the prompt shows and the close is sent again once it lands, after 10 s, or on
	// "Quit anyway".
	bool InterceptClose();
	// Inside the overlay's ImGui frame.
	void DrawQuitPrompt();
	bool QuitPromptOpen();
}
