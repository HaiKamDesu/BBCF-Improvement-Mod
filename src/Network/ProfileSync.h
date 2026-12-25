#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The network-entry profile sync, rewritten.
//
// Entering network mode runs the game's D-Code sync task (FUN_004B0970, outer network
// task 3). It downloads the player's own profile from ArcSys's server and, in vanilla,
// treats EVERY way that download can fail - a dropped session, a slow server, a
// corrupt reply - as "the server has no profile for you". It then asks "Cannot find
// player information. Would you like to create a new profile?", and OK uploads a blank
// profile over the real one straight away. That is the "my profile got reset" bug.
//
// This module replaces that task outright with a C++ reimplementation that behaves the
// same in every state except the failure path:
//   - a failed download is retried (up to 3 times, signing in again first), behind the
//     same "connecting" screen;
//   - if it still fails, the game's own dormant "Failed to retrieve player information.
//     Try again?" dialog is shown instead. Creating a new profile is still possible, but
//     only through Create New and then the "the information on the server will be reset"
//     confirmation;
//   - when the server answers that it has no profile at all and a backup made by this
//     module exists for the same Steam account, the backup is restored and uploaded.
//
// Two guards sit outside the task: the profile upload (FUN_004A96D0) refuses to send a
// failed or unrequested default profile, and the TUS-latch auto-clear in
// NetworkStallDiagnostics holds while the profile did not come from the server.
//
// Why the backup cannot be used to undo a lost match: it is refreshed from every
// confirmed server load and upload, so it never lags behind the server, and it is only
// ever read when the server says it holds nothing for this account - which a player
// cannot make it say. Full RE: docs/Research/ProfileResetPromptInvestigation.md.
namespace ProfileSync
{
	// Patches the task and the upload guard. Called once from placeHooks_bbcf. Does
	// nothing (vanilla behaviour) when ProfileSyncRewrite is off or the bytes at either
	// site are not the ones this was written against.
	void InstallHooks();

	// False while the player's own profile buffer holds something that must never reach
	// the server: a download in progress or failed (the buffer is zeroed), or a default
	// profile the player did not ask for. Always true when the rewrite is not installed.
	bool OwnProfileSafeToUpload();

	// A profile upload just finished successfully. Commits the copy taken when that
	// upload started to the local backup. Any thread.
	void OnProfileUploadConfirmed();

	bool IsInstalled();

	// ---- Pre-update snapshot of the network profile (see Core/SaveDataSafety.h) ----

	// Whether this Steam account has a network profile snapshot from before `version`.
	bool HasSnapshot(const std::string& version);
	// Restore that snapshot the next time the profile loads from the server (the next entry
	// into Network mode), and upload it. The profile it replaces is kept in
	// BBCF_IM\ProfileBackup\replaced. Survives a restart until it has run.
	bool ScheduleSnapshotRestore(const std::string& version);
	void CancelSnapshotRestore();
	// The version a restore is scheduled from, or empty.
	std::string PendingSnapshotRestore();

	// ---- Wiped / rolled-back profile check ----
	//
	// Every successful download is compared with the local backup (the last profile the server
	// confirmed). Match and win counts and a few other values in the profile can only grow, so
	// any of them coming back lower means the server handed back a wiped or rolled-back
	// profile. The sync then holds on its "connecting" screen and the player is asked: restore
	// one of the last good copies (uploaded through the game's own upload) or keep what the
	// server sent (nothing uploaded). The suspicious download never replaces a backup. Each
	// incident is asked about once. Detection only reads memory and local files.

	enum RollbackCounter
	{
		Counter_RankedMatches,
		Counter_RankedWins,
		Counter_PlayerMatches,
		Counter_PlayerWins,
		Counter_OtherMatches,
		Counter_OtherWins,
		Counter_BestCharStreak,
		Counter_PerCharacterCount,
		// global only
		Counter_RankedScore = Counter_PerCharacterCount,
		Counter_BestStreak,
		Counter_Count,
	};

	struct RollbackDrop
	{
		int character = -1;   // -1: the whole profile (a total, or a global value)
		int counter = 0;      // RollbackCounter
		uint64_t before = 0;  // in the backup
		uint64_t after = 0;   // in what the server sent
	};

	struct RollbackBackup
	{
		std::string when;      // local date and time it was saved, "2026-12-15 21:04"
		uint64_t rankedMatches = 0;
		uint64_t playerMatches = 0;
		bool newest = false;
	};

	struct RollbackQuestion
	{
		std::vector<RollbackDrop> drops;      // totals first, then per character, biggest first
		std::vector<RollbackBackup> backups;  // newest first; all of them hold more than the download
		std::string referenceWhen;            // when the backup it was compared with was saved
		int serial = 0;                       // a new number for every new question
		bool test = false;                    // dev preview: answering changes nothing
	};

	// The question the overlay should show, if one is waiting.
	bool PendingRollbackQuestion(RollbackQuestion* out);
	// The player's answer: index into backups to restore, or -1 to keep the server's profile.
	void AnswerRollback(int backup);
	// Localized name of a counter ("ranked matches").
	std::string RollbackCounterName(int counter);

	// ---- Unconfirmed match results (used by src/Network/ResultUpload.cpp) ----
	//
	// A snapshot of the profile that holds a result the server has not confirmed yet is kept
	// in BBCF_IM\ProfileBackup\pending_<steamid>.dat until it is confirmed, so quitting, a
	// crash or a dead profile server cannot lose it. Same encryption as the backup (only
	// opens for the account that wrote it) plus a header, and a serial mirrored in the
	// registry (per account and per install) so an older copy put back is refused and a
	// deleted one is noticed. The next network entry compares it with what the server sent
	// (see ResultRecovery in ProfileSync.cpp).

	// The own profile buffer holds the player's real profile: downloaded from the server,
	// restored from the backup, or created on purpose. False for a default or reset blob.
	bool OwnProfileIsReal();
	// Ranked matches played, summed over every character (only ever grows).
	uint64_t RankedMatchCount(const uint8_t* blob);
	// Ranked + player + other online matches, summed over every character.
	uint64_t MatchCount(const uint8_t* blob);

	// Writer-thread side (blocking file I/O). Writes the file, then the registry serial.
	bool WritePendingResult(const uint8_t* sealed, uint64_t gen, bool ranked);
	// Registry serial first, then the file, so a crash in between never looks like a
	// deleted file.
	void DeletePendingResult(const char* why);
	// A snapshot the server confirmed: becomes the backup (and finishes a restore the
	// player chose). Blocking; any thread. The async replacement of OnProfileUploadConfirmed.
	void OnProfileUploadConfirmedSnapshot(const uint8_t* sealed);
}
