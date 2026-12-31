#include "NetworkStallDiagnostics.h"

#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Network/RankedListConnectionFilter.h"
#include "Core/Localization.h"
#include "Overlay/NotificationBar/NotificationBar.h"
#include "Network/ProfileSync.h"
#include "Network/ResultUpload.h"
#include "Core/BackgroundIo.h"
#include <algorithm>
#include <string>
#include <vector>
#include <atomic>

#include <Windows.h>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Addresses below are RVAs (VA - module base 0x00400000). Traced statically via
// Ghidra headless decompiles in docs/Research/DCodeBugGhidraReport.txt through
// DCodeBug9GhidraReport.txt; full narrative in docs/Research/DCodeNetworkStallBug.md.
namespace
{
	// Defined with the upload watch further down; the sign-in recovery notice needs it.
	extern int g_uploadConsecutiveFailures;
	// Network user data singleton. Same RVA as RankedProgressWindow.cpp's kNetworkUserDataRva
	// (returned by 004A0FE0, Ghidra VA of the backing global is 00CAD0C0).
	constexpr uintptr_t kNetworkUserDataRva = 0x008AD0C0;

	// Per-room-member row: netUserData + kRoomRowBaseOffset + slot * kRoomRowStride.
	// (FUN_0049D560 uses this same row to serve D-Code / rank-prediction display data.)
	// The row's first 0x6800 bytes are the member's profile blob itself (contains the
	// 0x28 per-character 0x180-stride ranked entries at +0xD4), transferred over
	// GAMESTEAM_COnlineStorageTransfer and validated with a 16-bit ones'-complement
	// checksum (FUN_0040DF10) -- the same checksum the save-data code uses.
	constexpr uintptr_t kRoomRowBaseOffset = 0x2326C;
	constexpr uintptr_t kRoomRowStride = 0x68A4;
	constexpr size_t kProfileBlobSize = 0x6800;
	// Row -> per-slot async fetch sub-object pointer, and the fetch state field within it.
	// State machine (FUN_004A25C0): 0=idle, 1=request queued, 2=request sent/awaiting
	// completion, 3=ready, 6=response received but rejected (size != 0x6800 or checksum
	// failure). State 6 wipes the blob (FUN_004A0D50) and wedges the slot until process
	// exit: FUN_004A0B80 returns 100 (hard error) and FUN_004A1AB0 reports "busy" for
	// state 6, so the game never re-triggers a fetch. Captured live in
	// docs/Research/Debug_DCodeError1.txt (slot 0, 3->2->6, 2026-07-11 20:50:50).
	constexpr uintptr_t kRoomRowSubObjectPtrOffset = 0x68A0;
	constexpr uintptr_t kSubObjectFetchStateOffset = 0xCC;
	// Transport status area handed to COnlineStorageTransfer: +0xD0 is the received
	// size FUN_004A25C0 compares against 0x6800; +0xD4..+0xE8 are adjacent context.
	constexpr uintptr_t kSubObjectRecvSizeOffset = 0xD0;
	constexpr int kSubObjectContextDwords = 7; // 0xD0..0xE8 inclusive
	constexpr int kRoomSlotCount = 2;     // self + opponent, 1v1 ranked (poll layer)
	constexpr int kRoomSlotCountMax = 6;  // the per-frame pump FUN_0049D440 walks 6 rows

	// Generic warning/error popup message-key buffer (FUN_006983E0 -> FUN_00698420 ->
	// FUN_00450C70 copies the key string here). Every popup shown through this system
	// ("Failed to connect to room", room creation errors, etc., if routed through it)
	// lands in this single 64-byte null-terminated buffer. VA 0x01500BD8.
	constexpr uintptr_t kPopupMessageBufferRva = 0x01100BD8;
	constexpr size_t kPopupMessageBufferSize = 0x40;

	// CSaveDataManager singleton getter (FUN_004B9770, no-arg singleton accessor,
	// same calling convention as RankedProgressWindow.cpp's kRankedTableBaseFnRva).
	// Note (2026-07-14): live logging proved the "auto-save trigger global"
	// DAT_00EA97C8 (RVA 0xAA97C8) read by GAME_CSaveTask::update_task IS
	// manager+kSaveActionRunningOffset -- the manager is statically allocated, so
	// the "global" and the field move in lockstep. Save requests are made by tiny
	// helpers (FUN_004BB2C0 sets nextAction=7, FUN_004BB410 sets 1, FUN_004BB300
	// sets 2, mode param stored at +0x1B11F8), all driven by the save-task state
	// machine FUN_006C4990 (pumped per frame by FUN_006C4880). See
	// DCodeBug10GhidraReport.txt.
	constexpr uintptr_t kSaveDataManagerGetterRva = 0x000B9770;
	constexpr uintptr_t kSaveActionRunningOffset = 0x1B11F0;
	constexpr uintptr_t kSaveNextActionOffset = 0x1B11F4;
	constexpr uintptr_t kSaveModeParamOffset = 0x1B11F8;

	// Local player's net color (square color) and its progression counter, stored
	// in the static netUserData block. Same offsets as NetworkSquareColorWindow.cpp.
	constexpr uintptr_t kNetColorOffset = 0x0194;
	constexpr uintptr_t kNetColorCounterOffset = 0x0195;

	// ---- TUS ("Title User Storage") disabled latch -- the progress-reset cause ----
	// DAT_00CF77A8 (Ghidra VA) -> RVA 0x8F77A8. A process-wide flag meaning
	// "network profile storage is unavailable". Set to 1 when the own-profile sync
	// runs out of retries (FUN_004B0970 at 0x4B0ACE: dec [esi+0x20] starting from
	// 0xBB8 = 3000 ticks, then latch) and on sibling error paths (0x4AC098,
	// 0x4AFED2, 0x4B0AB2); cleared to 0 only on a successful sync (0x4B0A1A).
	// While set:
	//   - FUN_004A96D0 (upload my 0x6800 profile blob as L"bbdc.dat" via
	//     FUN_004B9210 -> uei::ThinkLogicStrategyUploadTUS) returns immediately,
	//     so ranked/net-color progress is NEVER made durable. A restart then loads
	//     the last successfully uploaded profile == the reported "progress reset".
	//   - FUN_004B8CF0 / FUN_004B8D30 short-circuit, so D-Code reads stop working.
	// Nothing but a process restart clears it if no sync ever succeeds again.
	// Full derivation: docs/Research/DCodeNetworkStallBug.md (phases 18-23).
	constexpr uintptr_t kTusDisabledGateRva = 0x008F77A8;

	// ---- ArcSys WebApi client -- the actual D-Code transport ----
	// 2026-09-06 (phases 27-29): "TUS" has nothing to do with Steam. The fetch
	// bottoms out in FUN_00434750, which POSTs to the base URL at 009D4C48,
	// http://153.122.81.62/steam/api, with the endpoint taken from the table at
	// 009D4C54 by request type: 1 = user/login, 9 = tus/read, 10 = tus/write.
	// Every request body is Jansson json_pack("{ss,ss,si,si,ss,si}", ...) reading
	// these fields straight out of the client singleton DAT_00A5A168 (FUN_00432730,
	// key literals verified in the binary at 00850A30):
	//   +0x00 steamId  (u64, formatted "%lld")
	//   +0x08 session  (inline NUL-terminated char array, through +0x2B)
	//   +0x2C language (int)
	//   +0x30 date     (time64, rewritten before every request; low dword sent)
	//   +0x38 platform (int)
	//   +0x40..+0x6F   twelve per-request-type pending slots (ctor FUN_004309B0
	//                  memsets exactly this range), object is 0x148 bytes
	// The session token is obtained ONCE at boot by FUN_0042E660 (user/login) and
	// reused by every later request -- which is why a wedge is session-wide, hits
	// our own account as readily as an opponent's, and survives every retry.
	// Logging it across the healthy -> wedged boundary is the test that decides
	// whether the server is invalidating our session.
	//
	// steamId is logged as a deliberate self-check: it must equal our own Steam
	// ID. If it does, this whole field map is confirmed live; if it doesn't, the
	// rest of the line is noise and the raw hexdump beside it is the fallback.
	constexpr uintptr_t kWebApiClientPtrRva = 0x0065A168;
	constexpr uintptr_t kWebApiSteamIdOffset = 0x00;
	constexpr uintptr_t kWebApiSessionOffset = 0x08;
	constexpr size_t kWebApiSessionMaxLen = 0x24;
	constexpr uintptr_t kWebApiLanguageOffset = 0x2C;
	constexpr uintptr_t kWebApiDateOffset = 0x30;
	constexpr uintptr_t kWebApiPlatformOffset = 0x38;
	constexpr size_t kWebApiHeaderDumpBytes = 0x40;

	// ---- The pending HTTP request object (phase 31) ----
	// BBCF statically links libcurl 7.54.1 (FUN_007DF840 == curl_easy_setopt).
	// FUN_00438890 allocates a 0xE44-byte request descriptor and FUN_00438D20
	// runs it on its own thread (uei::web::client::HttpRequestThread). The
	// descriptor is reachable from the WebApi client: slot = client + 0x40 +
	// type*4, and slot[0] is the descriptor.
	//
	// Layout recovered from FUN_00438890 (init), FUN_00438A30 (destroy) and
	// FUN_00433D90 (parse):
	//   +0x00  std::string  URL (SSO buffer, length +0x10, capacity +0x14)
	//   +0x1C  request body copy  -- CONTAINS THE SESSION TOKEN, never logged
	//   +0x24  response body, std::vector<char> {begin, end, cap}
	//   +0xE38 completed flag (FUN_00433010 treats != 0 as "finished")
	//   +0xE3C HTTP-success flag; FUN_00433D90 refuses to parse unless it is 1
	//
	// +0xE3C is the field that finally separates the two surviving hypotheses
	// for the 0xB wedge, which need completely different fixes:
	//   0 -> the HTTP request itself failed (timeout / refused / reset). The fix
	//        is transport-side: force a fresh connection or reset the client.
	//   1 -> the server answered with valid JSON carrying an application error
	//        code (the same shape as the TL_CREATE_USER_ERR_* codes in
	//        FUN_004287E0). The fix is then session-side, i.e. phase 30's
	//        forced re-login, and the response body names the actual reason.
	// Timing alone cannot tell these apart -- it already misled this
	// investigation twice -- so read the flag instead of inferring it.
	constexpr uintptr_t kWebApiPendingSlotsOffset = 0x40;
	constexpr int kWebApiTypeUserLogin = 1;
	constexpr int kWebApiTypeTusRead = 9;
	constexpr int kWebApiTypeTusWrite = 10;
	constexpr uintptr_t kHttpReqUrlOffset = 0x00;
	constexpr uintptr_t kHttpReqUrlLengthOffset = 0x10;
	constexpr uintptr_t kHttpReqUrlCapacityOffset = 0x14;
	constexpr uintptr_t kHttpReqResponseVectorOffset = 0x24;
	constexpr uintptr_t kHttpReqDoneOffset = 0xE38;
	constexpr uintptr_t kHttpReqHttpOkOffset = 0xE3C;
	constexpr size_t kHttpReqSize = 0xE44;
	constexpr size_t kHttpResponseLogBytes = 400;

	// ---- Strategy-ticker thread probe (phase 37) ----
	// The forced-re-login repair calls FUN_00428050, which FREES mgr+0xE0 and
	// reassigns it. That is only safe from the thread that ticks the strategies,
	// and static analysis cannot name that thread: the tick chain ends at
	//   FUN_00428260(mgr)   // ticks mgr+0xE0 and mgr+0xE4 via vftable+0x0C
	//     <- FUN_0041D410   // { mgr = FUN_00427CD0(); FUN_00428260(mgr); }
	//        == slot +0x14 of AASTEAM_CNetworker (vtable VA 0084FF54)
	// and that slot is only ever invoked polymorphically, so there is no call
	// site to walk up from.
	//
	// So ask the running game instead. Swapping the single vtable pointer for a
	// trampoline that records GetCurrentThreadId() and tail-calls the original
	// answers it in one online session -- no repro of the wedge needed, the
	// ticker runs throughout normal online play. One pointer in .rdata, verified
	// against its expected value before the write, restored on shutdown, and the
	// trampoline itself only logs and forwards.
	constexpr uintptr_t kCNetworkerVtableUpdateSlotRva = 0x0044FF68; // VA 0084FF68
	constexpr uintptr_t kCNetworkerUpdateRva = 0x0001D410;           // VA 0041D410

	// ---- The repair: force a fresh user/login ----
	// FUN_00428050(workMgr) releases the strategy at mgr+0xE0 and arms a type-1
	// (Login) strategy in its place, i.e. it re-runs user/login and mints a new
	// session token. That is exactly what restarting the game does, and a
	// restart has cured this in 10s (2026-09-20) and 110s (2026-09-08).
	//
	// Safe to call from here, both parts verified rather than assumed:
	//  - it frees mgr+0xE0, which only AASTEAM_CNetworker::Update consumes, and
	//    that runs on the game thread (probe, 2026-09-20: same=1) -- the same
	//    thread as this poll, so the free cannot race the tick.
	//  - its `if (DAT_00A5A070 == 0)` guard does NOT always pass. Phase 32
	//    concluded it did, from mgr+0x20 having exactly one xref (the read).
	//    That was wrong, and the 2026-09-20 forced-wedge test caught it: the
	//    Login strategy itself sets the latch on success, in FUN_0042E660 as
	//    `*(undefined1 *)(param_2 + 8) = 1` -- param_2 is the manager as
	//    `undefined4 *`, so that byte is mgr+0x20. The write goes through a
	//    pointer, which is exactly the loophole phase 32 flagged and then
	//    dismissed. Consequence: after the boot login succeeds the latch is 1
	//    and FUN_00428050 is a permanent no-op, which is why the game has no
	//    re-login path at all and why only a restart has ever cured this.
	//    So clear the latch first -- and ONLY the latch.
	//
	//    2026-09-20 second test: clearing the session token alongside it, to
	//    imitate a fresh process, was actively harmful. Requests already in
	//    flight then go out with an empty session, the server rejects them and
	//    echoes `"session":""` back, and the client stores the session from
	//    every response -- so the empty value overwrites the good token the
	//    login had just minted, 0.2-1.0s later, every single time. That is a
	//    self-sustaining wipe loop, and the token timeline in that capture shows
	//    it happening five times in a row. The latch clear alone is what works:
	//    `login state 1 (user/login ok)` followed every attempt.
	//  - Login lives at mgr+0xE0 while the TUS transfers live at mgr+0xE4, so
	//    re-arming it cannot disturb an in-flight tus/read or tus/write.
	constexpr uintptr_t kWorkMgrStartLoginRva = 0x00028050; // VA 00428050
	constexpr uintptr_t kWorkMgrLoginLatchRva = 0x0065A070;  // VA 00A5A070 == mgr+0x20

	typedef void(__fastcall* StartLoginFn)(void* workMgr, void* unused);

	constexpr int kReloginFailureThreshold = 2;  // two consecutive rejects, not a blip
	constexpr ULONGLONG kReloginCooldownMs = 20000;
	// 2026-09-26: a flat per-session cap of 8 ran out mid-session. The wedge
	// recurred every few minutes for two hours, the fix recovered it twelve
	// times, hit 8/8 at 14:32, and from then on 71 straight rejections with
	// nothing left to try -- 35 minutes of progress at risk while the game was
	// still running. A cap must never be able to run out while the player is
	// still playing, so it is a sliding window instead: the cooldown above
	// already prevents a tight loop, and this only guards against a server that
	// rejects every fresh session too.
	constexpr int kMaxReloginsPerWindow = 6;
	constexpr ULONGLONG kReloginWindowMs = 10 * 60 * 1000;
	// Requests already in flight when the re-login fires still carry the old
	// token and will fail; they must not count toward the next trigger.
	constexpr ULONGLONG kReloginGraceMs = 5000;

	int g_consecutiveWebApiFailures = 0;
	int g_reloginsThisSession = 0;      // for logging only
	int g_reloginsInWindow = 0;
	ULONGLONG g_reloginWindowStartMs = 0;
	ULONGLONG g_lastReloginMs = 0;
	ULONGLONG g_reloginGraceUntilMs = 0;

	// ---- Defending the newly-minted token ----
	// 2026-09-20 third test: the re-login works and recovery DOES happen, but it
	// took 7 attempts over 10 minutes. Cause: the client stores the session from
	// *every* response, and the responses to tus requests that were already in
	// flight echo back the poisoned token they were sent with -- so they restore
	// it over the good one the login just obtained, typically within a second.
	// Recovery only landed on the attempt that happened to fall in a ~4s gap
	// with no stale response in flight (16:31:56 login -> 16:32:00 result 7).
	//
	// So defend it, narrowly: remember exactly which fingerprint was poisoned,
	// and if the live token reverts to that specific value inside the window,
	// put the good one back. Any other value is left alone, so a legitimate
	// rotation on a successful response still takes effect.
	constexpr ULONGLONG kSessionDefenceMs = 20000;

	uint8_t g_goodSessionSnapshot[kWebApiSessionMaxLen] = {};
	uint32_t g_poisonedSessionHash = 0;
	bool g_haveGoodSnapshot = false;
	ULONGLONG g_sessionDefenceUntilMs = 0;
	unsigned g_reloginTickMark = 0;
	int g_sessionRestores = 0;
	uint32_t g_lastDefenceHash = 0;
	ULONGLONG g_sessionRejectedAtMs = 0; // last tus/read or tus/write refused with param.status 3
	ULONGLONG g_lastSignInOkMs = 0;      // last time a (re-)login was seen landing
	// A forced re-login that failed is tried again at 30 / 60 / 120 s (inside the same
	// 6-per-10-min budget) while results wait or the outage lasts.
	ULONGLONG g_signInRetryAtMs = 0;
	int g_signInRetries = 0;
	bool g_forcedLoginPending = false;
	ULONGLONG g_sessionOutageStartMs = 0; // first status-3 of the current outage; 0 once a transfer succeeds again
	bool g_sessionOutageWarned = false;
	unsigned g_rejectionHolds = 0;
	uint32_t g_loginSlotBaselineHash = 0; // session in the user/login slot when the re-login was forced
	unsigned g_loginTokensEnforced = 0;


	typedef void(__fastcall* CNetworkerUpdateFn)(void* self, void* unused);

	CNetworkerUpdateFn g_originalCNetworkerUpdate = nullptr;
	void** g_cNetworkerUpdateSlot = nullptr;
	DWORD g_strategyTickThreadId = 0;
	unsigned g_strategyTicks = 0;
	DWORD g_gameThreadId = 0;
	bool g_strategyTickProbeInstalled = false;


	// ---- Work-manager completion codes (DAT_00A5A050+4) ----
	// The strategy ticks publish their outcome here:
	//   1 login ok (FUN_0042E660), 4 user created (FUN_004287E0),
	//   7 tus/read ok, 8 tus/write ok,
	//   9 tus/read returned a payload whose length != 0x6800 -- the game's own
	//     error string DAT_008503DC is "TUS data absent"; this is the observed
	//     D-Code wedge,
	//   0xB request refused / HTTP error (DAT_00850400, "TUS read failed").
	// FUN_00422B00 clears the field between attempts, so by the time a failure
	// surfaces as fetch state 6 the code is already gone. Sample it every tick
	// instead, so the next capture states the outcome instead of us inferring it
	// from how long the attempt took.
	int32_t g_lastWorkMgrState = 0;
	ProfilePersistState g_profilePersist;

	bool IsDiagnosticsEnabled()
	{
		return Settings::settingsIni.enableInDevelopmentFeatures;
	}

	int32_t g_lastSlotFetchState[kRoomSlotCount] = { -2, -2 }; // -2 = never observed, -1 = unreadable
	int32_t g_lastSaveActionRunning = -2;
	int32_t g_lastSaveNextAction = -2;
	ULONGLONG g_lastSaveFileWriteTime = 0;
	int32_t g_lastTusGate = -2;
	int g_tusGateClears = 0;
	ULONGLONG g_lastTusGateClearMs = 0;
	constexpr int kMaxTusGateClears = 20;          // per process
	constexpr ULONGLONG kTusGateClearCooldownMs = 10000;
	char g_lastPopupMessage[kPopupMessageBufferSize + 1] = {};
	bool g_havePopupMessage = false;
	ULONGLONG g_lastPollTickMs = 0;
	constexpr ULONGLONG kPollIntervalMs = 200;

	// ---- Tick-hook layer (OnFetchTickEnter) ----

	constexpr ULONGLONG kState2StallMs = 15000; // generous; healthy fetches finish in ~1-3s
	constexpr int kMaxAutoRecoveries = 3;       // per slot per process, guards a corrupt-peer retry storm

	struct SlotTrack
	{
		int32_t lastState = -2;
		ULONGLONG stateSinceMs = 0;
		bool haveSnapshot = false;
		bool stallHandled = false;
		int autoRecoveries = 0;
		int32_t snapshotCtx[kSubObjectContextDwords] = {};
		uint8_t snapshotBlob[kProfileBlobSize] = {};
		// Session-rejection hold: the transfer failed with param.status 3 and we
		// are keeping the slot at 2 (transport "still pending") until the
		// re-login lands, then re-issuing the fetch from 0.
		bool holdingForRelogin = false;
		ULONGLONG holdSinceMs = 0;
		int releases = 0;            // re-fetches issued by the hold
		// Set when the hold releases the slot; cleared once the re-fetch is on the worker
		// again (state 2) or after kRefetchWorkerWaitMs. See DCodeFetchNeedsWorker.
		ULONGLONG refetchSinceMs = 0;
		ULONGLONG firstReleaseMs = 0;
	};

	SlotTrack g_slotTracks[kRoomSlotCountMax];
	constexpr ULONGLONG kRefetchWorkerWaitMs = 2000;
	constexpr ULONGLONG kHoldWorkerWaitMs = 10000; // the hold itself gives up after 8 s

	// TEST ONLY (BBCF_IM\test_dcode_upload_race.flag, once per launch, in network mode):
	// corrupts the session token, arms row 5 with our own profile (a real tus/read on
	// the real fetch tick) so the server refuses it with status 3 and the rejection hold
	// starts, and asks for a result-upload snapshot the moment the hold starts. Without
	// the worker gate the upload takes the worker during the hold and the slot is wiped
	// (fetch state 2 -> 6); with it the slot re-fetches after the re-login (2 -> 3) and the
	// upload goes after it.
	constexpr int kRaceTestSlot = 5;
	bool g_raceTestDone = false;
	bool g_raceTestArmed = false;
	bool g_raceTestSnapshotTaken = false;

	// ---- Persistent incident sink ----
	// DEBUG.txt is recreated on every game launch, so anything the user doesn't
	// harvest immediately is lost. Every important [DCodeTick] line therefore
	// also goes to BBCF_IM\DCodeIncidents.log (append-only, survives across
	// sessions), and on each failure the current DEBUG.txt is snapshotted to a
	// timestamped copy automatically.

	bool g_incidentSessionHeaderWritten = false;
	int g_debugSnapshotsThisSession = 0;
	constexpr int kMaxDebugSnapshotsPerSession = 5;

	// ---- Forced-failure test mode (DCodeForceFailureOnce) ----
	// Offset chosen inside the per-character entry array (row+0xD4..), away from
	// the +0x8 magic and +0xC0 header fields the validator also touches.
	constexpr uintptr_t kForcedCorruptionOffset = 0x1000;
	constexpr size_t kForcedCorruptionBytes = 16;
	int g_forcedFailureSlot = -1;
	bool g_forcedFailureDone = false;

	void AppendToIncidentFile(const char* message)
	{
		AppendToSessionLog(L"DCodeIncidents.log", message);
	}

	// Mirrors the message to DEBUG.txt (via LOG) and DCodeIncidents.log.
	void IncidentPrintf(const char* fmt, ...)
	{
		char message[1024];
		va_list args;
		va_start(args, fmt);
		vsnprintf_s(message, _TRUNCATE, fmt, args);
		va_end(args);

		LOG(1, "%s", message);

		if (!g_incidentSessionHeaderWritten)
		{
			g_incidentSessionHeaderWritten = true;
			AppendToIncidentFile("==== session start (first D-code event this game launch) ====\n");
		}
		AppendToIncidentFile(message);
	}

	// Snapshots kept in BBCF_IM across sessions: each is a whole DEBUG.txt (up to the logger's
	// 32 MB), and they used to pile up forever, 5 per session.
	constexpr size_t kDebugSnapshotsKept = 10;

	void PruneDebugSnapshots()
	{
		const std::wstring dir = GamePathW(L"BBCF_IM");
		std::vector<std::wstring> names;
		WIN32_FIND_DATAW fd = {};
		const HANDLE h = FindFirstFileW((dir + L"\\DEBUG_DCodeIncident_*.txt").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
			return;
		do
			names.push_back(fd.cFileName);
		while (FindNextFileW(h, &fd));
		FindClose(h);
		std::sort(names.begin(), names.end());   // timestamped names sort oldest first
		for (size_t i = 0; i + kDebugSnapshotsKept < names.size(); ++i)
			DeleteFileW((dir + L"\\" + names[i]).c_str());
	}

	// Preserves the full context around a failure before the next game launch
	// overwrites DEBUG.txt. Copied on the background I/O worker, not here on the game
	// thread: DEBUG.txt can be tens of MB on a hard drive. A short wait first lets the
	// logger's writer thread put the lines just logged on disk.
	void SnapshotDebugLog(int slot)
	{
		if (!IsLoggingEnabled())
			return;   // no DEBUG.txt this session
		if (g_debugSnapshotsThisSession >= kMaxDebugSnapshotsPerSession)
		{
			IncidentPrintf("[DCodeTick] DEBUG.txt snapshot skipped (cap of %d per session reached)\n",
				kMaxDebugSnapshotsPerSession);
			return;
		}
		++g_debugSnapshotsThisSession;
		SYSTEMTIME st;
		GetLocalTime(&st);
		// The install folder is the user's: a path past MAX_PATH skips the copy (CopyFileW could
		// not make it anyway) instead of ending the process in swprintf_s.
		wchar_t path[MAX_PATH];
		if (_snwprintf_s(path, _TRUNCATE, L"%s\\BBCF_IM\\DEBUG_DCodeIncident_%04u%02u%02u_%02u%02u%02u_slot%d.txt",
				GetGameDirectoryW().c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, slot) < 0)
			return;
		const std::wstring dest = path;
		const std::string name = utf16_to_utf8(dest.substr(dest.rfind(L'\\') + 1));
		BackgroundIo::Post([dest, name]() {
			Sleep(500);
			if (CopyFileW(GamePathW(L"BBCF_IM\\DEBUG.txt").c_str(), dest.c_str(), FALSE))
				IncidentPrintf("[DCodeTick] DEBUG.txt snapshotted to BBCF_IM\\%s\n", name.c_str());
			else
				IncidentPrintf("[DCodeTick] DEBUG.txt snapshot failed, error %u\n", GetLastError());
			PruneDebugSnapshots();
		});
	}

	// Replica of the game's own payload check FUN_0040DF10: 16-bit ones'-complement
	// sum over the buffer; valid payloads sum to 0xFFFF.
	uint16_t ProfileChecksum16(const uint8_t* buf, size_t size)
	{
		uint32_t sum = 0;
		const size_t words = size / 2;
		for (size_t i = 0; i < words; ++i)
		{
			uint16_t word;
			memcpy(&word, buf + i * 2, sizeof(word));
			sum += word;
			sum = (sum & 0xFFFF) + (sum >> 16);
		}
		return static_cast<uint16_t>(sum);
	}

	int DeriveSlotIndex(uintptr_t row, uintptr_t moduleBase)
	{
		const uintptr_t firstRow = moduleBase + kNetworkUserDataRva + kRoomRowBaseOffset;
		if (row < firstRow)
		{
			return -1;
		}
		const uintptr_t delta = row - firstRow;
		if (delta % kRoomRowStride != 0)
		{
			return -1;
		}
		const uintptr_t slot = delta / kRoomRowStride;
		return slot < kRoomSlotCountMax ? static_cast<int>(slot) : -1;
	}

	void LogBlobHexdump(const char* tag, const uint8_t* blob, size_t bytes)
	{
		char line[3 * 16 + 1];
		for (size_t off = 0; off < bytes; off += 16)
		{
			char* p = line;
			for (size_t i = 0; i < 16 && off + i < bytes; ++i)
			{
				p += sprintf_s(p, 4, "%02X ", blob[off + i]);
			}
			IncidentPrintf("%s +0x%04X: %s\n", tag, static_cast<unsigned>(off), line);
		}
	}

	void DumpBlobToFile(int slot, const uint8_t* blob, size_t size)
	{
		const ULONGLONG tick = GetTickCount64();
		wchar_t path[MAX_PATH];
		if (_snwprintf_s(path, _TRUNCATE, L"%s\\BBCF_IM\\DCodeBlobFail_slot%d_tick%llu.bin",
				GetGameDirectoryW().c_str(), slot, tick) < 0)
			return; // the install folder is too long for MAX_PATH
		const HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			IncidentPrintf("[DCodeTick] blob dump failed, CreateFileW error %u\n", GetLastError());
			return;
		}
		DWORD written = 0;
		WriteFile(hFile, blob, static_cast<DWORD>(size), &written, nullptr);
		CloseHandle(hFile);
		IncidentPrintf("[DCodeTick] pre-wipe payload dumped to BBCF_IM\\DCodeBlobFail_slot%d_tick%llu.bin (%u bytes)\n",
			slot, tick, written);
	}

	void LogSubObjectContext(const char* tag, int slot, const int32_t* ctx)
	{
		IncidentPrintf("%s slot %d transport ctx +0xD0..+0xE8: %08X %08X %08X %08X %08X %08X %08X\n",
			tag, slot, ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5], ctx[6]);
	}

	// AASTEAM_CUserManagedStorage singleton (DAT_00A29E30, created by
	// thunk_FUN_00422cd0). Its +4 points to the AASTEAM_CUMSTask worker (0x110
	// bytes, ctor FUN_00422410) that performs the actual Steam RemoteStorage
	// FileShare / UGCDownload for the D-Code profile blobs. Field map from
	// FUN_00422E70 (poll) / FUN_00422A10 (submit) / FUN_00422CC0 (result getter),
	// DCodeBug12/13GhidraReport.txt:
	//   +0x1C done flag, +0x1D busy flag, +0x30..0x8F request block (0x60 bytes,
	//   includes UGC handle / steamID), +0x90/+0x94 request ids, +0xB8 Steam
	//   EResult, +0xC0 bit0 = error latch (poll returns 100 -> state 6).
	constexpr uintptr_t kUserManagedStorageSingletonRva = 0x00629E30;
	// Steam work manager (DAT_00A5A050, getter FUN_00427CD0) driving the actual
	// RemoteStorage UGCDownload/FileShare for bbdc.dat.
	constexpr uintptr_t kSteamWorkMgrRva = 0x0065A050;
	constexpr uintptr_t kUMSWorkerRequestBlockOffset = 0x30;
	constexpr size_t kUMSWorkerRequestBlockSize = 0x60;

	void LogUMSWorkerState(uintptr_t moduleBase)
	{
		const uint8_t* const* const singletonPtr =
			reinterpret_cast<const uint8_t* const*>(moduleBase + kUserManagedStorageSingletonRva);
		if (IsBadReadPtr(singletonPtr, sizeof(void*)) || *singletonPtr == nullptr)
		{
			IncidentPrintf("[DCodeTick] UMS singleton unreadable\n");
			return;
		}
		const uint8_t* const ums = *singletonPtr;
		if (IsBadReadPtr(ums + 4, sizeof(void*)))
		{
			IncidentPrintf("[DCodeTick] UMS worker pointer unreadable\n");
			return;
		}
		const uint8_t* const worker = *reinterpret_cast<const uint8_t* const*>(ums + 4);
		if (worker == nullptr || IsBadReadPtr(worker, 0x110))
		{
			IncidentPrintf("[DCodeTick] UMS worker null/unreadable (%p)\n", worker);
			return;
		}

		IncidentPrintf("[DCodeTick] UMS worker: done=%u busy=%u reqIds=%08X/%08X steamEResult=%d resultAux=%08X errFlags=%02X recv=%08X/%08X\n",
			worker[0x1C], worker[0x1D],
			*reinterpret_cast<const uint32_t*>(worker + 0x90),
			*reinterpret_cast<const uint32_t*>(worker + 0x94),
			*reinterpret_cast<const int32_t*>(worker + 0xB8),
			*reinterpret_cast<const uint32_t*>(worker + 0xBC),
			worker[0xC0],
			*reinterpret_cast<const uint32_t*>(worker + 0xC8),
			*reinterpret_cast<const uint32_t*>(worker + 0xCC));

		char hex[3 * kUMSWorkerRequestBlockSize + 1];
		char* p = hex;
		for (size_t i = 0; i < kUMSWorkerRequestBlockSize; ++i)
		{
			p += sprintf_s(p, 4, "%02X ", worker[kUMSWorkerRequestBlockOffset + i]);
		}
		IncidentPrintf("[DCodeTick] UMS request block +0x30: %s\n", hex);

		// One level deeper: the Steam work manager singleton (DAT_00A5A050,
		// getter FUN_00427CD0) that the bbdc paths poll. +4 = completion state
		// written by the Steam CallResult (7 dl-done, 8 share-done, 9 dl-empty,
		// 0xB error; anything else after the 3x3s poll = CallResult never fired),
		// +0xD0/+0xD4 steamID and +0xD8/+0xDC UGC handle of the current request,
		// +0xE4 current work item. See DCodeBug17GhidraReport.txt.
		const uint8_t* const workMgr = reinterpret_cast<const uint8_t*>(moduleBase + kSteamWorkMgrRva);
		if (!IsBadReadPtr(workMgr, 0xE8))
		{
			IncidentPrintf("[DCodeTick] SteamWorkMgr: state=%d steamId=%08X%08X ugcHandle=%08X%08X workItem=%08X\n",
				*reinterpret_cast<const int32_t*>(workMgr + 4),
				*reinterpret_cast<const uint32_t*>(workMgr + 0xD4),
				*reinterpret_cast<const uint32_t*>(workMgr + 0xD0),
				*reinterpret_cast<const uint32_t*>(workMgr + 0xDC),
				*reinterpret_cast<const uint32_t*>(workMgr + 0xD8),
				*reinterpret_cast<const uint32_t*>(workMgr + 0xE4));
		}
	}

	void DefendReloginSession(uintptr_t moduleBase); // defined below, called every frame
	uint32_t ReadLoginResponseSession(uintptr_t moduleBase, char* out, size_t outSize); // defined below
	void ReArmAllSlots(uintptr_t moduleBase, const char* tag); // defined below

	void TryForceRelogin(uintptr_t moduleBase, const char* reason); // defined below
	uint8_t* UMSWorker(uintptr_t moduleBase); // defined below

	// Set by RequestRelogin from any thread, consumed by the strategy ticker.
	std::atomic<const char*> g_pendingReloginReason{ nullptr };

	void __fastcall CNetworkerUpdateTrampoline(void* self, void* unused)
	{
		++g_strategyTicks;
		const DWORD tid = GetCurrentThreadId();
		if (tid != g_strategyTickThreadId)
		{
			// Logged on the first tick, and again if it ever moves -- a ticker
			// that migrates between threads would itself be the answer.
			const DWORD previous = g_strategyTickThreadId;
			g_strategyTickThreadId = tid;
			IncidentPrintf("[WebApi] strategy ticker (AASTEAM_CNetworker::Update) on thread %lu"
				" (game thread %lu, same=%d%s)\n",
				tid, g_gameThreadId, (g_gameThreadId != 0 && tid == g_gameThreadId) ? 1 : 0,
				previous != 0 ? ", MOVED" : "");
		}

		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase != 0)
		{
			if (const char* const reason = g_pendingReloginReason.exchange(nullptr))
			{
				TryForceRelogin(moduleBase, reason);
			}
			DefendReloginSession(moduleBase);
		}

		if (g_originalCNetworkerUpdate != nullptr)
		{
			g_originalCNetworkerUpdate(self, unused);
		}
	}

	void InstallStrategyTickProbe(uintptr_t moduleBase)
	{
		if (g_strategyTickProbeInstalled)
		{
			return;
		}
		g_strategyTickProbeInstalled = true; // one attempt, success or not

		void** const slot = reinterpret_cast<void**>(moduleBase + kCNetworkerVtableUpdateSlotRva);
		if (IsBadReadPtr(slot, sizeof(void*)))
		{
			IncidentPrintf("[WebApi] strategy tick probe: vtable slot unreadable, not installed\n");
			return;
		}

		// Refuse to patch anything that is not exactly what was reverse
		// engineered -- a patched or different build must be left alone.
		void* const expected = reinterpret_cast<void*>(moduleBase + kCNetworkerUpdateRva);
		if (*slot != expected)
		{
			IncidentPrintf("[WebApi] strategy tick probe: slot holds %p, expected %p; not installed\n",
				*slot, expected);
			return;
		}

		DWORD oldProtect = 0;
		if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect))
		{
			IncidentPrintf("[WebApi] strategy tick probe: VirtualProtect failed, error %lu\n", GetLastError());
			return;
		}
		g_originalCNetworkerUpdate = reinterpret_cast<CNetworkerUpdateFn>(*slot);
		g_cNetworkerUpdateSlot = slot;
		*slot = reinterpret_cast<void*>(&CNetworkerUpdateTrampoline);
		DWORD restored = 0;
		VirtualProtect(slot, sizeof(void*), oldProtect, &restored);

		IncidentPrintf("[WebApi] strategy tick probe installed at vtable slot %p (original %p)\n",
			slot, reinterpret_cast<void*>(g_originalCNetworkerUpdate));
	}

	// ---- ArcSys WebApi session ----

	const uint8_t* WebApiClient(uintptr_t moduleBase)
	{
		const uint8_t* const* const ptr =
			reinterpret_cast<const uint8_t* const*>(moduleBase + kWebApiClientPtrRva);
		if (IsBadReadPtr(ptr, sizeof(void*)))
		{
			return nullptr;
		}
		const uint8_t* const client = *ptr;
		if (client == nullptr || IsBadReadPtr(client, kWebApiHeaderDumpBytes))
		{
			return nullptr;
		}
		return client;
	}

	// The session token is a live credential for that backend, and these logs get
	// attached to bug reports, so it is never written out verbatim -- only its
	// length and a hash. That answers the only question the capture needs to
	// answer ("is this the same token as before?") without leaking it.
	//
	// The field is an inline char array and is not guaranteed NUL-terminated if
	// the object is in a half-initialised state, so bound it explicitly.
	uint32_t WebApiSessionFingerprint(const uint8_t* client, size_t* lengthOut)
	{
		uint32_t hash = 2166136261u; // FNV-1a
		size_t length = 0;
		for (size_t i = 0; i < kWebApiSessionMaxLen; ++i)
		{
			const uint8_t c = client[kWebApiSessionOffset + i];
			if (c == 0)
			{
				break;
			}
			hash = (hash ^ c) * 16777619u;
			++length;
		}
		if (lengthOut != nullptr)
		{
			*lengthOut = length;
		}
		return length != 0 ? hash : 0;
	}

	void TryForceRelogin(uintptr_t moduleBase, const char* reason)
	{
		if (!Settings::settingsIni.dcodeAutoRelogin)
		{
			return;
		}
		const ULONGLONG now = GetTickCount64();
		if (g_reloginWindowStartMs == 0 || (now - g_reloginWindowStartMs) >= kReloginWindowMs)
		{
			g_reloginWindowStartMs = now;
			g_reloginsInWindow = 0;
		}
		if (g_reloginsInWindow >= kMaxReloginsPerWindow)
		{
			if (!g_sessionOutageWarned && g_notificationBar != nullptr)
			{
				g_sessionOutageWarned = true;
				g_notificationBar->AddNotification("%s",
					L("The profile server keeps dropping your sign-in and the automatic sign-in has paused. Progress may not be saving; check Steam uploads.").c_str());
			}
			return; // window exhausted; it reopens by itself
		}
		if (g_lastReloginMs != 0 && (now - g_lastReloginMs) < kReloginCooldownMs)
		{
			// The cooldown stops a stale answer for the token we already logged away from
			// from driving a second login. A refusal of a token minted since then is a new
			// rejection: 2026-10-09 21:05:48, the login's own token was refused 10 s after
			// it landed, the cooldown swallowed it and the dead token stayed in use for
			// three minutes. The per-window cap still bounds this.
			const uint8_t* const client = WebApiClient(moduleBase);
			const uint32_t held = client != nullptr ? WebApiSessionFingerprint(client, nullptr) : 0;
			const bool refusedNow = g_sessionRejectedAtMs != 0 && (now - g_sessionRejectedAtMs) < 2000;
			if (!refusedNow || held == 0 || held == g_poisonedSessionHash)
			{
				return;
			}
			IncidentPrintf("[WebApi] the token from the last re-login (%08X) was refused too; re-login despite the cooldown\n",
				held);
		}

		// Only ever from the thread that ticks the strategies.
		if (g_strategyTickThreadId != 0 && GetCurrentThreadId() != g_strategyTickThreadId)
		{
			IncidentPrintf("[WebApi] re-login skipped: on thread %lu, ticker is %lu\n",
				GetCurrentThreadId(), g_strategyTickThreadId);
			return;
		}

		g_lastReloginMs = now;
		++g_reloginsThisSession;
		++g_reloginsInWindow;

		uint8_t* const latch = reinterpret_cast<uint8_t*>(moduleBase + kWorkMgrLoginLatchRva);
		const uint8_t latchBefore = IsBadReadPtr(latch, 1) ? 0xFF : *latch;
		if (latchBefore != 0xFF && !IsBadWritePtr(latch, 1))
		{
			*latch = 0; // without this FUN_00428050 does nothing at all
		}

		const StartLoginFn startLogin =
			reinterpret_cast<StartLoginFn>(moduleBase + kWorkMgrStartLoginRva);
		void* const workMgr = reinterpret_cast<void*>(moduleBase + kSteamWorkMgrRva);
		g_reloginGraceUntilMs = now + kReloginGraceMs;
		g_sessionDefenceUntilMs = now + kSessionDefenceMs;
		g_haveGoodSnapshot = false;
		g_lastDefenceHash = 0;
		{
			const uint8_t* const poisoned = WebApiClient(moduleBase);
			g_poisonedSessionHash = (poisoned != nullptr)
				? WebApiSessionFingerprint(poisoned, nullptr) : 0;
			// The previous login's reply is still in the slot; anything else
			// that shows up there during the window is the login we just asked for.
			char previousLogin[kWebApiSessionMaxLen + 1];
			g_loginSlotBaselineHash = ReadLoginResponseSession(moduleBase, previousLogin, sizeof(previousLogin));
			SecureZeroMemory(previousLogin, sizeof(previousLogin));
		}
		// 2026-09-20: a run where the defence never armed. Either the token never
		// held a good value, or the ticker that drives the defence was not
		// running (this happened during match load). Record the tick count so
		// the next capture distinguishes them instead of leaving it open.
		g_reloginTickMark = g_strategyTicks;
		IncidentPrintf("[WebApi] !!! forcing a fresh user/login (%s, #%d this session, %d/%d in the last %llu min;"
			" login latch %u -> 0, tickerTicks=%u)\n",
			reason, g_reloginsThisSession, g_reloginsInWindow, kMaxReloginsPerWindow,
			kReloginWindowMs / 60000, latchBefore, g_strategyTicks);
		g_forcedLoginPending = true;
		startLogin(workMgr, nullptr);
	}

	// Runs every frame from the ticker trampoline while the window is open --
	// the overwrite lands within about a second, so the 200ms poll is not
	// reliably fast enough to catch it before the next request goes out.
	void DefendReloginSession(uintptr_t moduleBase)
	{
		if (g_sessionDefenceUntilMs == 0 || GetTickCount64() >= g_sessionDefenceUntilMs)
		{
			return;
		}
		uint8_t* const client = const_cast<uint8_t*>(WebApiClient(moduleBase));
		if (client == nullptr)
		{
			return;
		}
		size_t length = 0;
		const uint32_t current = WebApiSessionFingerprint(client, &length);

		// Inside the window only, so the volume stays trivial: without this a
		// token that flips good and is overwritten between two result lines
		// leaves no trace at all, which is what made the 2026-09-20 run
		// ambiguous.
		if (current != g_lastDefenceHash)
		{
			IncidentPrintf("[WebApi] session %08X -> %08X during the defence window (tick %u)\n",
				g_lastDefenceHash, current, g_strategyTicks - g_reloginTickMark);
			g_lastDefenceHash = current;
		}

		// 2026-09-27 00:41:11 (natural wedge): the login reply and a stale
		// tus/read rejection echoing the rejected token were parsed in the SAME
		// strategy tick, login first. The client ended the tick holding the
		// rejected token again, so the cross-tick diff below saw no change and
		// the fresh login went unused for three minutes. Read the login slot's
		// own reply: if it carries a token that is not the previous login's and
		// not the rejected one, that is our login, and a client still holding
		// the rejected token gets it written back directly.
		if (current == g_poisonedSessionHash && length != 0 &&
			!IsBadWritePtr(client + kWebApiSessionOffset, kWebApiSessionMaxLen))
		{
			char fresh[kWebApiSessionMaxLen + 1];
			const uint32_t freshHash = ReadLoginResponseSession(moduleBase, fresh, sizeof(fresh));
			if (freshHash != 0 && freshHash != g_loginSlotBaselineHash && freshHash != g_poisonedSessionHash)
			{
				memset(client + kWebApiSessionOffset, 0, kWebApiSessionMaxLen);
				memcpy(client + kWebApiSessionOffset, fresh, strlen(fresh));
				memcpy(g_goodSessionSnapshot, client + kWebApiSessionOffset, kWebApiSessionMaxLen);
				g_haveGoodSnapshot = true;
				++g_loginTokensEnforced;
				IncidentPrintf("[WebApi] login reply carries %08X but the client still held the rejected %08X;"
					" written back (%u, tick %u)\n",
					freshHash, g_poisonedSessionHash, g_loginTokensEnforced, g_strategyTicks - g_reloginTickMark);
				g_lastDefenceHash = freshHash;
			}
			SecureZeroMemory(fresh, sizeof(fresh));
		}

		if (!g_haveGoodSnapshot)
		{
			// The login has landed once the token is neither empty nor the
			// poisoned value we started from.
			if (length != 0 && current != g_poisonedSessionHash)
			{
				memcpy(g_goodSessionSnapshot, client + kWebApiSessionOffset, kWebApiSessionMaxLen);
				g_haveGoodSnapshot = true;
				g_lastSignInOkMs = GetTickCount64();
				IncidentPrintf("[WebApi] new session %08X held against the rejected one %08X\n",
					current, g_poisonedSessionHash);
			}
			return;
		}

		// Only ever undo a revert to the exact value the server was rejecting.
		// A legitimate rotation to some other value is left alone.
		if (current == g_poisonedSessionHash && !IsBadWritePtr(client + kWebApiSessionOffset, kWebApiSessionMaxLen))
		{
			memcpy(client + kWebApiSessionOffset, g_goodSessionSnapshot, kWebApiSessionMaxLen);
			++g_sessionRestores;
			if (g_sessionRestores <= 5 || (g_sessionRestores % 50) == 0)
			{
				IncidentPrintf("[WebApi] a stale response restored the rejected session; put the new one back (%d)\n",
					g_sessionRestores);
			}
		}
	}

	// ---- TEST ONLY: make the server reject us on demand ----
	// Flips one byte of the live session token, which produces the genuine
	// failure (work-manager result 11, response param.status 3) rather than a
	// simulated one, so the re-login path can be proven end-to-end in a single
	// session instead of waiting days for a natural occurrence.
	bool g_forcedSessionWedgeDone = false;
	int g_successfulTransfers = 0;
	constexpr int kForceWedgeAfterTransfers = 3;

	void MaybeForceSessionWedge(uintptr_t moduleBase)
	{
		if (!Settings::settingsIni.dcodeForceSessionWedge || g_forcedSessionWedgeDone)
		{
			return;
		}
		// 2026-09-20: firing the instant a token appeared corrupted it during the
		// online ENTRY sequence -- matching/* and lobby/* share the session, so
		// the player could not get online at all and the wedge never resembled
		// the real one. Wait until profile traffic has actually succeeded, which
		// means we are online and past entry, and only then wedge it mid-session
		// the way the real bug does.
		if (g_successfulTransfers < kForceWedgeAfterTransfers)
		{
			return;
		}
		uint8_t* const client = const_cast<uint8_t*>(WebApiClient(moduleBase));
		if (client == nullptr)
		{
			return;
		}
		uint8_t* const session = client + kWebApiSessionOffset;
		if (session[0] == 0 || IsBadWritePtr(session, 1))
		{
			return; // not signed in yet; wait for a real token
		}
		g_forcedSessionWedgeDone = true;
		const uint8_t before = session[0];
		session[0] = (before == 'X') ? 'Y' : 'X';
		IncidentPrintf("[WebApi] TEST: DCodeForceSessionWedge corrupted the session token"
			" (first byte '%c' -> '%c'); the server should now reject every request\n",
			before, session[0]);
	}

	typedef void* (__cdecl* RaceNetManagerFn)();
	typedef void* (__thiscall* RaceBlockInitFn)(uint8_t* block);
	typedef void (__thiscall* RaceCopyOwnIdFn)(void* netManager, uint8_t* block);
	typedef int32_t (__thiscall* RaceLoaderArmFn)(uint8_t* row, uint8_t* idBlock, int32_t kind);

	void ArmRaceTestSlot(uintptr_t moduleBase, uint8_t* row)
	{
		alignas(16) uint8_t block[0x100] = {};
		reinterpret_cast<RaceBlockInitFn>(moduleBase + 0x00007940)(block);          // 0x00407940
		reinterpret_cast<RaceCopyOwnIdFn>(moduleBase + 0x0009A470)(
			reinterpret_cast<RaceNetManagerFn>(moduleBase + 0x0009A400)(), block);   // 0x0049A470 / 0x0049A400
		reinterpret_cast<RaceLoaderArmFn>(moduleBase + 0x000A26A0)(row, block, 1);  // Loader_Arm
	}

	bool g_raceTestRearmed = false;

	void MaybeStartRaceTest(uintptr_t moduleBase)
	{
		// Outside a room no screen re-arms a released slot, so the test does what the
		// D-Code display (0x0049D560) does every frame: arm it again once it is idle.
		if (g_raceTestArmed && !g_raceTestRearmed && g_slotTracks[kRaceTestSlot].refetchSinceMs != 0)
		{
			uint8_t* const row = reinterpret_cast<uint8_t*>(moduleBase + kNetworkUserDataRva + kRoomRowBaseOffset +
				kRaceTestSlot * kRoomRowStride);
			uint8_t* const subObject = *reinterpret_cast<uint8_t* const*>(row + kRoomRowSubObjectPtrOffset);
			if (subObject != nullptr && *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset) == 0)
			{
				g_raceTestRearmed = true;
				ArmRaceTestSlot(moduleBase, row);
				IncidentPrintf("[DCodeTick] TEST: slot %d re-armed after the release (as the D-Code display would), state %d\n",
					kRaceTestSlot, *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset));
			}
		}
		if (g_raceTestDone || g_successfulTransfers < 1 || !Settings::settingsIni.dcodeRetryOnRejection)
		{
			return;
		}
		static ULONGLONG lastCheckMs = 0;
		const ULONGLONG now = GetTickCount64();
		if (now - lastCheckMs < 1000)
		{
			return;
		}
		lastCheckMs = now;
		if (GetFileAttributesW(GamePathW(L"BBCF_IM\\test_dcode_upload_race.flag").c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			return;
		}
		uint8_t* const worker = UMSWorker(moduleBase);
		uint8_t* const client = const_cast<uint8_t*>(WebApiClient(moduleBase));
		uint8_t* const row = reinterpret_cast<uint8_t*>(moduleBase + kNetworkUserDataRva + kRoomRowBaseOffset +
			kRaceTestSlot * kRoomRowStride);
		if (worker == nullptr || worker[0x1D] != 0 || client == nullptr || client[kWebApiSessionOffset] == 0 ||
			IsBadReadPtr(row + kRoomRowSubObjectPtrOffset, sizeof(void*)))
		{
			return;
		}
		uint8_t* const subObject = *reinterpret_cast<uint8_t* const*>(row + kRoomRowSubObjectPtrOffset);
		if (subObject == nullptr || IsBadReadPtr(subObject + kSubObjectFetchStateOffset, sizeof(int32_t)))
		{
			return;
		}
		const int32_t state = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
		if (state == 1 || state == 2)
		{
			return;
		}
		g_raceTestDone = true;
		g_raceTestArmed = true;
		g_forcedSessionWedgeDone = true; // one corruption per launch, whichever switch asks
		const uint8_t before = client[kWebApiSessionOffset];
		client[kWebApiSessionOffset] = (before == 'X') ? 'Y' : 'X';
		ArmRaceTestSlot(moduleBase, row);
		const int32_t after = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
		IncidentPrintf("[DCodeTick] TEST: test_dcode_upload_race.flag: token corrupted ('%c' -> 'X/Y'), slot %d armed with"
			" our own profile (state %d -> %d)\n", before, kRaceTestSlot, state, after);
	}

	// "steamId=... sessionLen=... sessionHash=... language=... date=... platform=..."
	// steamId is the deliberate self-check described at kWebApiClientPtrRva: it
	// must equal our own Steam ID, and if it does then this whole field map --
	// including the session offset -- is confirmed live.
	bool DescribeWebApiSession(uintptr_t moduleBase, char* out, size_t outSize)
	{
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			sprintf_s(out, outSize, "webapi client not constructed yet");
			return false;
		}

		uint64_t steamId = 0;
		memcpy(&steamId, client + kWebApiSteamIdOffset, sizeof(steamId));
		int32_t language = 0;
		memcpy(&language, client + kWebApiLanguageOffset, sizeof(language));
		int32_t date = 0;
		memcpy(&date, client + kWebApiDateOffset, sizeof(date));
		int32_t platform = 0;
		memcpy(&platform, client + kWebApiPlatformOffset, sizeof(platform));

		size_t sessionLength = 0;
		const uint32_t sessionHash = WebApiSessionFingerprint(client, &sessionLength);

		sprintf_s(out, outSize,
			"steamId=%llu sessionLen=%u sessionHash=%08X language=%d date=%d platform=%d",
			steamId, static_cast<unsigned>(sessionLength), sessionHash, language, date, platform);
		return true;
	}

	uint32_t g_lastWebApiSessionHash = 0;
	size_t g_lastWebApiSessionLength = 0;
	bool g_haveWebApiSession = false;

	// The token ROTATES on every completed request (confirmed 2026-09-06: 9
	// rotations for 9 results in one session, sessionLen constant at 13). So a
	// changed hash is the normal case and logging every rotation is pure noise --
	// the per-result lines below carry the hash instead, which makes "did it stop
	// rotating?" answerable by reading straight down the log with no extra state
	// and no sampling race. Only genuinely notable transitions are logged here:
	// first sight, and the token appearing or disappearing (login / logout).
	void WatchWebApiSession(uintptr_t moduleBase)
	{
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return;
		}

		size_t sessionLength = 0;
		const uint32_t sessionHash = WebApiSessionFingerprint(client, &sessionLength);
		const bool notable = !g_haveWebApiSession ||
			(sessionLength == 0) != (g_lastWebApiSessionLength == 0) ||
			sessionLength != g_lastWebApiSessionLength;

		g_lastWebApiSessionHash = sessionHash;
		g_lastWebApiSessionLength = sessionLength;
		if (!notable)
		{
			return;
		}

		char described[256];
		DescribeWebApiSession(moduleBase, described, sizeof(described));
		IncidentPrintf("[WebApi] %s: %s\n",
			g_haveWebApiSession ? "session token replaced" : "session state at first sight",
			described);
		g_haveWebApiSession = true;
	}

	// Failure-time dump: the decoded fields plus the raw header bytes, so the
	// capture stays useful even if any single offset above turns out to be off.
	// The session range is masked -- see WebApiSessionFingerprint.
	void LogWebApiSessionDetail(uintptr_t moduleBase)
	{
		char described[256];
		DescribeWebApiSession(moduleBase, described, sizeof(described));
		IncidentPrintf("[DCodeTick] WebApi %s\n", described);

		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return;
		}

		uint8_t masked[kWebApiHeaderDumpBytes];
		memcpy(masked, client, sizeof(masked));
		memset(masked + kWebApiSessionOffset, 0xCC, kWebApiSessionMaxLen); // token withheld
		LogBlobHexdump("[DCodeTick] WebApi client (session bytes masked CC)", masked, sizeof(masked));
	}

	// ---- WebApi response envelope ----
	// Captured 2026-09-20: a response is 32 hex characters of MD5, then base64
	// of the payload XORed with the five-byte key "dummy". Decoded:
	//   {"session":"6aaf56c0001f0","result":1,"date":...,"param":{"status":3}}
	// "result" is the field FUN_00428AC0 reads as local_108, so non-zero is what
	// becomes work-manager 0xB, and param.status carries the real reason.
	//
	// The first version of this logged the raw envelope and ran the scrub over
	// it. That could never match: the payload is obfuscated, so the literal
	// "session" is not present and live tokens went to disk in a form a
	// five-byte key undoes. Decode first, then scrub, and -- the part that
	// actually makes it safe -- never emit bytes that failed to decode, because
	// an undecoded blob cannot be scrubbed.
	constexpr char kEnvelopeXorKey[] = "dummy";
	constexpr size_t kEnvelopeXorKeyLen = sizeof(kEnvelopeXorKey) - 1;
	constexpr size_t kEnvelopeHashChars = 32;

	int Base64Value(char c)
	{
		if (c >= 'A' && c <= 'Z') return c - 'A';
		if (c >= 'a' && c <= 'z') return c - 'a' + 26;
		if (c >= '0' && c <= '9') return c - '0' + 52;
		if (c == '+') return 62;
		if (c == '/') return 63;
		return -1;
	}

	// Decodes in-place into `out`, tolerating a missing '=' tail (the game's
	// payloads are not always padded). Returns the byte count, or 0 on any
	// invalid character.
	size_t Base64Decode(const char* in, size_t inLength, uint8_t* out, size_t outCapacity)
	{
		uint32_t accumulator = 0;
		int bits = 0;
		size_t written = 0;
		for (size_t i = 0; i < inLength; ++i)
		{
			if (in[i] == '=')
			{
				break;
			}
			const int value = Base64Value(in[i]);
			if (value < 0)
			{
				return 0;
			}
			accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
			bits += 6;
			if (bits >= 8)
			{
				bits -= 8;
				if (written >= outCapacity)
				{
					// Truncate rather than fail. A successful tus/read carries the
					// whole 0x6800 profile and runs to ~47KB, and returning 0 here
					// made those log as "undecodable envelope" -- precisely the
					// responses worth reading. The JSON header with "result" comes
					// first, so the leading bytes are all that is needed.
					break;
				}
				out[written++] = static_cast<uint8_t>((accumulator >> bits) & 0xFF);
			}
		}
		return written;
	}

	void ScrubSessionValue(char* text)
	{
		static const char kKey[] = "\"session\"";
		char* at = strstr(text, kKey);
		if (at == nullptr)
		{
			return;
		}
		char* p = at + (sizeof(kKey) - 1);
		while (*p == ':' || *p == ' ')
		{
			++p;
		}
		if (*p != '"')
		{
			return;
		}
		// Replace the value with '#' + its FNV-1a fingerprint -- the same hash
		// WebApiSessionFingerprint computes over client+0x8 -- so a response's
		// session can be compared against the sessionHash= on the result lines
		// without the token itself ever reaching the log. Needed to test whether
		// some endpoint's response carries a session the client never stored.
		char* const valueStart = p + 1;
		char* valueEnd = valueStart;
		uint32_t hash = 2166136261u;
		for (; *valueEnd != '\0' && *valueEnd != '"'; ++valueEnd)
		{
			hash = (hash ^ static_cast<uint8_t>(*valueEnd)) * 16777619u;
		}
		const size_t valueLength = static_cast<size_t>(valueEnd - valueStart);
		for (size_t i = 0; i < valueLength; ++i)
		{
			valueStart[i] = '#';
		}
		if (valueLength >= 9 && valueLength > 0)
		{
			char hex[9];
			sprintf_s(hex, "%08X", hash);
			memcpy(valueStart + 1, hex, 8);
		}
	}

	// true only when the envelope decoded to something that really is one of
	// these responses. Anything else leaves `out` empty and the caller logs
	// nothing but a length -- a format change should cost diagnostics, not a
	// leaked credential.
	bool DecodeWebApiResponse(const char* raw, size_t rawLength, char* out, size_t outSize, bool scrub = true)
	{
		out[0] = '\0';
		if (rawLength <= kEnvelopeHashChars)
		{
			return false;
		}
		const char* const body = raw + kEnvelopeHashChars;
		const size_t bodyLength = rawLength - kEnvelopeHashChars;

		uint8_t decoded[1024];
		const size_t decodedLength = Base64Decode(body, bodyLength, decoded, sizeof(decoded));
		if (decodedLength == 0)
		{
			return false;
		}

		size_t copy = decodedLength;
		if (copy > outSize - 1)
		{
			copy = outSize - 1;
		}
		for (size_t i = 0; i < copy; ++i)
		{
			const uint8_t c = static_cast<uint8_t>(decoded[i] ^ kEnvelopeXorKey[i % kEnvelopeXorKeyLen]);
			out[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '.';
		}
		out[copy] = '\0';

		// Only trust it if it looks like the JSON we expect.
		if (out[0] != '{' || strstr(out, "\"result\"") == nullptr)
		{
			out[0] = '\0';
			return false;
		}
		if (scrub)
		{
			ScrubSessionValue(out);
		}
		return true;
	}

	// The session the user/login slot's completed response carries, unscrubbed
	// (it never reaches a log: only its fingerprint does). 0 when the slot is
	// empty, unfinished, failed, or not a result-0 login reply.
	uint32_t ReadLoginResponseSession(uintptr_t moduleBase, char* out, size_t outSize)
	{
		out[0] = '\0';
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return 0;
		}
		const uint8_t* const slotPtr = client + kWebApiPendingSlotsOffset + kWebApiTypeUserLogin * 4;
		if (IsBadReadPtr(slotPtr, sizeof(void*)))
		{
			return 0;
		}
		const uint8_t* const* const slot = *reinterpret_cast<const uint8_t* const* const*>(slotPtr);
		if (slot == nullptr || IsBadReadPtr(slot, sizeof(void*)))
		{
			return 0;
		}
		const uint8_t* const req = *slot;
		if (req == nullptr || IsBadReadPtr(req, kHttpReqSize))
		{
			return 0;
		}
		if (*reinterpret_cast<const int32_t*>(req + kHttpReqDoneOffset) == 0 ||
			*reinterpret_cast<const int32_t*>(req + kHttpReqHttpOkOffset) == 0)
		{
			return 0;
		}
		const char* const begin = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset);
		const char* const end = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset + 4);
		if (begin == nullptr || end <= begin || (end - begin) > 4096 || IsBadReadPtr(begin, static_cast<size_t>(end - begin)))
		{
			return 0;
		}
		char json[1100];
		if (!DecodeWebApiResponse(begin, static_cast<size_t>(end - begin), json, sizeof(json), false) ||
			strstr(json, "\"result\":0") == nullptr)
		{
			return 0;
		}
		const char* at = strstr(json, "\"session\"");
		if (at == nullptr)
		{
			return 0;
		}
		at += 9;
		while (*at == ':' || *at == ' ')
		{
			++at;
		}
		if (*at != '"')
		{
			return 0;
		}
		++at;
		uint32_t hash = 2166136261u;
		size_t length = 0;
		while (at[length] != '\0' && at[length] != '"' && length < outSize - 1 && length < kWebApiSessionMaxLen)
		{
			hash = (hash ^ static_cast<uint8_t>(at[length])) * 16777619u;
			++length;
		}
		if (length == 0 || at[length] != '"')
		{
			return 0;
		}
		memcpy(out, at, length);
		out[length] = '\0';
		return hash;
	}

	// param.status of the completed response in one request slot, or -1.
	int PendingResponseStatus(uintptr_t moduleBase, int type)
	{
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return -1;
		}
		const uint8_t* const slotPtr = client + kWebApiPendingSlotsOffset + type * 4;
		if (IsBadReadPtr(slotPtr, sizeof(void*)))
		{
			return -1;
		}
		const uint8_t* const* const slot = *reinterpret_cast<const uint8_t* const* const*>(slotPtr);
		if (slot == nullptr || IsBadReadPtr(slot, sizeof(void*)))
		{
			return -1;
		}
		const uint8_t* const req = *slot;
		if (req == nullptr || IsBadReadPtr(req, kHttpReqSize) ||
			*reinterpret_cast<const int32_t*>(req + kHttpReqDoneOffset) == 0 ||
			*reinterpret_cast<const int32_t*>(req + kHttpReqHttpOkOffset) == 0)
		{
			return -1;
		}
		const char* const begin = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset);
		const char* const end = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset + 4);
		if (begin == nullptr || end <= begin || (end - begin) > 4096 || IsBadReadPtr(begin, static_cast<size_t>(end - begin)))
		{
			return -1;
		}
		char json[1100];
		if (!DecodeWebApiResponse(begin, static_cast<size_t>(end - begin), json, sizeof(json)))
		{
			return -1;
		}
		const char* at = strstr(json, "\"status\":");
		return at != nullptr ? atoi(at + 9) : -1;
	}

	// The AASTEAM_CUMSTask worker (see LogUMSWorkerState for the field map).
	uint8_t* UMSWorker(uintptr_t moduleBase)
	{
		uint8_t* const* const singletonPtr = reinterpret_cast<uint8_t* const*>(moduleBase + kUserManagedStorageSingletonRva);
		if (IsBadReadPtr(singletonPtr, sizeof(void*)) || *singletonPtr == nullptr)
		{
			return nullptr;
		}
		uint8_t* const ums = *singletonPtr;
		if (IsBadReadPtr(ums + 4, sizeof(void*)))
		{
			return nullptr;
		}
		uint8_t* const worker = *reinterpret_cast<uint8_t* const*>(ums + 4);
		if (worker == nullptr || IsBadReadPtr(worker, 0x110) || IsBadWritePtr(worker, 0x110))
		{
			return nullptr;
		}
		return worker;
	}

	// Dumps the pending request descriptor for one WebApi request type. Only
	// called once a failure has been observed, at which point the descriptor is
	// complete and is only ever freed from this same (game) thread by
	// FUN_00434750, so reading it here does not race the HttpRequest thread.
	void LogPendingHttpRequest(uintptr_t moduleBase, int type, const char* label)
	{
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return;
		}
		const uint8_t* const slotPtr = client + kWebApiPendingSlotsOffset + type * 4;
		if (IsBadReadPtr(slotPtr, sizeof(void*)))
		{
			return;
		}
		const uint8_t* const* const slot = *reinterpret_cast<const uint8_t* const* const*>(slotPtr);
		if (slot == nullptr || IsBadReadPtr(slot, sizeof(void*)))
		{
			IncidentPrintf("[WebApi] %s: no pending request slot\n", label);
			return;
		}
		const uint8_t* const req = *slot;
		if (req == nullptr || IsBadReadPtr(req, kHttpReqSize))
		{
			IncidentPrintf("[WebApi] %s: request descriptor unreadable\n", label);
			return;
		}

		const int32_t done = *reinterpret_cast<const int32_t*>(req + kHttpReqDoneOffset);
		const int32_t httpOk = *reinterpret_cast<const int32_t*>(req + kHttpReqHttpOkOffset);

		// std::wstring, not std::string -- FUN_00438890 compares it with
		// lstrcmpW(L"https") and its SSO capacity is 7 wchars. Reading it as narrow
		// stopped at the first wchar's NUL, which is why every line so far said
		// url="h". MSVC layout: 8 inline wchars at +0 (a wchar_t* once capacity
		// exceeds 7), size at +0x10, capacity at +0x14.
		const uint32_t urlLength = *reinterpret_cast<const uint32_t*>(req + kHttpReqUrlLengthOffset);
		const uint32_t urlCapacity = *reinterpret_cast<const uint32_t*>(req + kHttpReqUrlCapacityOffset);
		const wchar_t* url = reinterpret_cast<const wchar_t*>(req + kHttpReqUrlOffset);
		if (urlCapacity > 7)
		{
			url = *reinterpret_cast<const wchar_t* const*>(req + kHttpReqUrlOffset);
		}
		char urlText[160] = "<unreadable>";
		if (url != nullptr && urlLength < sizeof(urlText) - 1 &&
			!IsBadReadPtr(url, (urlLength + 1) * sizeof(wchar_t)))
		{
			size_t i = 0;
			for (; i < urlLength; ++i)
			{
				const wchar_t w = url[i];
				urlText[i] = (w >= 0x20 && w < 0x7F) ? static_cast<char>(w) : '?';
			}
			urlText[i] = '\0';
		}

		const char* const begin = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset);
		const char* const end = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset + 4);
		const ptrdiff_t bodyLength = (begin != nullptr && end >= begin) ? (end - begin) : -1;

		IncidentPrintf("[WebApi] %s: done=%d httpOk=%d url=\"%s\" responseBytes=%d\n",
			label, done, httpOk, urlText, static_cast<int>(bodyLength));

		if (bodyLength <= 0)
		{
			return;
		}
		size_t copy = static_cast<size_t>(bodyLength);
		if (copy > kHttpResponseLogBytes)
		{
			copy = kHttpResponseLogBytes;
		}
		if (IsBadReadPtr(begin, copy))
		{
			return;
		}
		char rawBody[kHttpResponseLogBytes + 1];
		memcpy(rawBody, begin, copy);
		rawBody[copy] = '\0';

		char decodedBody[kHttpResponseLogBytes + 1];
		if (DecodeWebApiResponse(rawBody, copy, decodedBody, sizeof(decodedBody)))
		{
			IncidentPrintf("[WebApi] %s response: %s%s\n", label, decodedBody,
				static_cast<size_t>(bodyLength) > copy ? " ...(truncated)" : "");
		}
		else
		{
			// Deliberately no payload here -- see DecodeWebApiResponse. The hash
			// prefix is safe to show (it is an MD5 over the payload, not a
			// credential) and says whether the envelope even has the expected
			// shape; 8 base64 characters after it decode to ~6 plaintext bytes,
			// far short of the session value, and are enough to tell a JSON
			// envelope from something else entirely. Added 2026-09-20: large
			// successful reads keep landing here, and they are exactly the
			// responses needed to tell whether a read recovered.
			char prefix[41] = {};
			const size_t show = (copy < 40) ? copy : 40;
			memcpy(prefix, rawBody, show);
			bool hashLooksHex = copy >= kEnvelopeHashChars;
			for (size_t i = 0; hashLooksHex && i < kEnvelopeHashChars; ++i)
			{
				const char c = rawBody[i];
				hashLooksHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
			}
			IncidentPrintf("[WebApi] %s response: undecodable envelope, %d bytes"
				" (hashLooksHex=%d, prefix='%s', payload withheld)\n",
				label, static_cast<int>(bodyLength), hashLooksHex ? 1 : 0, prefix);
		}
	}

	// The Login and UserCreate strategies do NOT publish to mgr+4 like the TUS
	// ones -- FUN_0042E660 writes `*param_2`, i.e. mgr+0x00. Not watching it is
	// why the 2026-09-20 forced-wedge test could not say whether the re-login
	// had even been attempted. Watch it, and the latch beside it.
	int32_t g_lastWorkMgrLoginState = 0;
	int g_lastLoginLatch = -1;

	void SampleWorkMgrLoginState(uintptr_t moduleBase)
	{
		const int32_t* const statePtr = reinterpret_cast<const int32_t*>(moduleBase + kSteamWorkMgrRva);
		const uint8_t* const latchPtr = reinterpret_cast<const uint8_t*>(moduleBase + kWorkMgrLoginLatchRva);
		if (IsBadReadPtr(statePtr, sizeof(int32_t)) || IsBadReadPtr(latchPtr, 1))
		{
			return;
		}
		const int32_t state = *statePtr;
		const int latch = *latchPtr;

		if (state != g_lastWorkMgrLoginState && state != 0)
		{
			g_lastWorkMgrLoginState = state;
			const char* meaning = "?";
			switch (state)
			{
			case 1:   meaning = "user/login ok"; break;
			case 2:   meaning = "login rejected (needs user/create?)"; break;
			case 4:   meaning = "user/create ok"; break;
			case 0xB: meaning = "login failed / timed out"; break;
			default:  break;
			}
			IncidentPrintf("[WebApi] login state %d (%s), latch=%d\n", state, meaning, latch);
			if (state == 1 || state == 4)
			{
				g_lastSignInOkMs = GetTickCount64();
				g_forcedLoginPending = false;
				g_signInRetries = 0;
				g_signInRetryAtMs = 0;
			}
			else if ((state == 0xB || state == 2) && g_forcedLoginPending)
			{
				// The forced sign-in itself failed. Without this nothing tries again until the
				// next refusal, and a session with no traffic never produces one.
				g_forcedLoginPending = false;
				static const ULONGLONG kDelays[] = { 30000, 60000, 120000 };
				if (g_signInRetries < 3 && (g_sessionOutageStartMs != 0 || ResultUpload::HasUnconfirmed()))
				{
					g_signInRetryAtMs = GetTickCount64() + kDelays[g_signInRetries];
					++g_signInRetries;
					IncidentPrintf("[WebApi] the forced sign-in failed; trying again in %llu s (%d/3)\n",
						kDelays[g_signInRetries - 1] / 1000, g_signInRetries);
				}
			}
		}
		else if (state != g_lastWorkMgrLoginState)
		{
			g_lastWorkMgrLoginState = state;
		}

		if (latch != g_lastLoginLatch)
		{
			IncidentPrintf("[WebApi] login latch %d -> %d\n", g_lastLoginLatch, latch);
			g_lastLoginLatch = latch;
		}
	}

	// Endpoint table at 009D4C54, indexed by request type.
	const char* const kWebApiEndpointNames[12] = {
		"user/create", "user/login", "catalog/get_region", "catalog/get_area",
		"catalog/get_lobby", "lobby/get_status", "matching/start", "matching/confirm",
		"matching/end", "tus/read", "tus/write", "tss/read",
	};

	// One compact line per request type that has a completed descriptor: the
	// endpoint, the completion flags, and the head of the decoded response with
	// the session already reduced to its fingerprint.
	//
	// Why: the 2026-09-26 onsets show the REJECTED request carrying the newest
	// token the client knows -- the one minted by the immediately preceding
	// success -- so a race between two tus requests is ruled out, and so is an
	// idle timeout (a 3m47s gap succeeded, a 14s gap failed). What is left is
	// that some other endpoint (lobby/get_status, matching/*) rotates the
	// server-side session and the client does not store that response's token.
	// This shows, at the moment of rejection, what session each endpoint's last
	// response carried versus what the client holds.
	void LogAllPendingRequests(uintptr_t moduleBase)
	{
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client == nullptr)
		{
			return;
		}
		size_t heldLength = 0;
		const uint32_t held = WebApiSessionFingerprint(client, &heldLength);
		IncidentPrintf("[WebApi] endpoint state at rejection (client holds session #%08X, len %u):\n",
			held, static_cast<unsigned>(heldLength));

		for (int type = 0; type < 12; ++type)
		{
			const uint8_t* const slotPtr = client + kWebApiPendingSlotsOffset + type * 4;
			if (IsBadReadPtr(slotPtr, sizeof(void*)))
			{
				continue;
			}
			const uint8_t* const* const slot = *reinterpret_cast<const uint8_t* const* const*>(slotPtr);
			if (slot == nullptr || IsBadReadPtr(slot, sizeof(void*)))
			{
				continue;
			}
			const uint8_t* const req = *slot;
			if (req == nullptr || IsBadReadPtr(req, kHttpReqSize))
			{
				continue;
			}
			const int32_t done = *reinterpret_cast<const int32_t*>(req + kHttpReqDoneOffset);
			const int32_t httpOk = *reinterpret_cast<const int32_t*>(req + kHttpReqHttpOkOffset);
			const char* const begin = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset);
			const char* const end = *reinterpret_cast<const char* const*>(req + kHttpReqResponseVectorOffset + 4);
			const ptrdiff_t bodyLength = (begin != nullptr && end >= begin) ? (end - begin) : -1;

			char head[96] = "(no body)";
			if (bodyLength > 0)
			{
				size_t copy = static_cast<size_t>(bodyLength);
				if (copy > kHttpResponseLogBytes)
				{
					copy = kHttpResponseLogBytes;
				}
				if (!IsBadReadPtr(begin, copy))
				{
					char rawBody[kHttpResponseLogBytes + 1];
					memcpy(rawBody, begin, copy);
					rawBody[copy] = '\0';
					char decoded[kHttpResponseLogBytes + 1];
					if (DecodeWebApiResponse(rawBody, copy, decoded, sizeof(decoded)))
					{
						// The header -- session fingerprint, result, date -- is all
						// that is needed here; cut before any payload.
						const char* cut = strstr(decoded, ",\"param\"");
						if (cut == nullptr) cut = strstr(decoded, ",\"psnVer\"");
						size_t n = cut != nullptr ? static_cast<size_t>(cut - decoded) : strlen(decoded);
						if (n > sizeof(head) - 1) n = sizeof(head) - 1;
						memcpy(head, decoded, n);
						head[n] = '\0';
					}
					else
					{
						sprintf_s(head, "(undecodable, %d bytes)", static_cast<int>(bodyLength));
					}
				}
			}
			IncidentPrintf("[WebApi]   [%2d] %-18s done=%d httpOk=%d bytes=%-6d %s\n",
				type, kWebApiEndpointNames[type], done, httpOk, static_cast<int>(bodyLength), head);
		}
	}

	// Records every non-zero outcome the strategy ticks publish, so a capture
	// says "9" (no TUS data) or "0xB" (HTTP error) outright.
	void SampleWorkMgrState(uintptr_t moduleBase)
	{
		const int32_t* const statePtr = reinterpret_cast<const int32_t*>(moduleBase + kSteamWorkMgrRva + 4);
		if (IsBadReadPtr(statePtr, sizeof(int32_t)))
		{
			return;
		}
		const int32_t state = *statePtr;
		if (state == g_lastWorkMgrState)
		{
			return;
		}
		g_lastWorkMgrState = state;
		if (state == 0)
		{
			return; // cleared between attempts, not an outcome
		}

		const char* meaning = "?";
		switch (state)
		{
		case 1:   meaning = "user/login ok"; break;
		case 4:   meaning = "user/create ok"; break;
		case 7:   meaning = "tus/read ok"; break;
		case 8:   meaning = "tus/write ok"; break;
		case 9:   meaning = "tus/read returned no data (length != 0x6800)"; break;
		case 0xB: meaning = "request refused / HTTP error"; break;
		default:  break;
		}
		// The session fingerprint rides along on every outcome, so the wedge
		// signature is readable directly: `result 9` repeating while sessionHash
		// stops advancing == the token desynchronised; `result 9` with the hash
		// still advancing == the session is fine and the record itself is empty.
		size_t sessionLength = 0;
		uint32_t sessionHash = 0;
		const uint8_t* const client = WebApiClient(moduleBase);
		if (client != nullptr)
		{
			sessionHash = WebApiSessionFingerprint(client, &sessionLength);
		}
		IncidentPrintf("[WebApi] work manager result %d (%s) sessionHash=%08X sessionLen=%u\n",
			state, meaning, sessionHash, static_cast<unsigned>(sessionLength));

		// On a failure outcome, show the server's actual answer. This is the one
		// observation that decides transport-failure vs application-error, and
		// therefore which of the two candidate fixes is the right one.
		if (state == 9 || state == 0xB)
		{
			LogPendingHttpRequest(moduleBase, kWebApiTypeTusRead, "tus/read");
			LogPendingHttpRequest(moduleBase, kWebApiTypeTusWrite, "tus/write");
			LogAllPendingRequests(moduleBase);
			const bool sessionRejected = state == 0xB &&
				(PendingResponseStatus(moduleBase, kWebApiTypeTusRead) == 3 ||
				 PendingResponseStatus(moduleBase, kWebApiTypeTusWrite) == 3);
			if (sessionRejected)
			{
				g_sessionRejectedAtMs = GetTickCount64();
				if (g_sessionOutageStartMs == 0)
				{
					g_sessionOutageStartMs = g_sessionRejectedAtMs;
					g_sessionOutageWarned = false;
				}
			}

			// A single reject can be a blip; a streak is the wedge, and the wedge
			// never heals on its own -- 26/26 failures over 24 minutes on
			// 2026-09-08, 12/12 over 6 minutes on 2026-09-20, both cured
			// instantly by a restart, i.e. by a fresh login.
			if (g_reloginGraceUntilMs != 0 && GetTickCount64() < g_reloginGraceUntilMs)
			{
				// Still inside the grace window after a re-login: this is almost
				// certainly a request that was already in flight with the old
				// token, so do not let it drive another attempt.
			}
			else
			{
				++g_consecutiveWebApiFailures;
				// The threshold exists to ignore a blip; a response body that says
				// status 3 is not a blip, and the rejection hold below keeps the
				// slot from ever producing a second failure to count.
				if (sessionRejected || g_consecutiveWebApiFailures >= kReloginFailureThreshold)
				{
					TryForceRelogin(moduleBase, "profile server rejecting the session");
				}
			}
		}
		else if (state == 7 || state == 8)
		{
			++g_successfulTransfers;
			if (state == 8)
			{
				// A confirmed tus/write is the only event that makes progress
				// durable. Stamp it so the overlay can show the player exactly
				// which state the server holds and what they would lose.
				++g_profilePersist.serial;
				g_profilePersist.haveTime = true;
				GetLocalTime(&g_profilePersist.whenLocal);
				g_profilePersist.whenTickMs = GetTickCount64();
			}
			if (g_consecutiveWebApiFailures > 0)
			{
				IncidentPrintf("[WebApi] recovered after %d consecutive failure(s)\n",
					g_consecutiveWebApiFailures);
				// The transport is healthy again, so give back the per-slot retry
				// budgets the outage consumed and un-wedge anything still sat at
				// state 6. Otherwise the D-Code stays missing until the next match.
				ReArmAllSlots(moduleBase, "WebApi");
				// Tell the player it happened and healed -- the whole point of the
				// work above is that nothing on screen gives it away any more.
				if (g_sessionOutageStartMs != 0 && g_notificationBar != nullptr)
				{
					const unsigned seconds = static_cast<unsigned>((GetTickCount64() - g_sessionOutageStartMs + 500) / 1000);
					char text[256];
					// "Nothing was lost" only holds when no result upload failed during the outage;
					// otherwise the last result is not on the server yet (Cuack, 12-20: closing the
					// game then made the last matches "reset").
					// With the async result upload the scheduler knows: a result still waiting is
					// kept on this PC and goes up on its own.
					const bool resultWaiting = ResultUpload::Installed()
						? ResultUpload::HasUnconfirmed() : g_uploadConsecutiveFailures != 0;
					snprintf(text, sizeof(text), (!resultWaiting
						? L("The profile server dropped your sign-in for %u s. Signed back in automatically; nothing was lost.")
						: ResultUpload::Installed()
						? L("The profile server dropped your sign-in for %u s. Signed back in automatically; your last result is kept on this PC and is being sent now.")
						: L("The profile server dropped your sign-in for %u s. Signed back in automatically, but your last result is not saved yet: it goes up with your next match.")).c_str(), seconds);
					g_notificationBar->AddNotification("%s", text);
				}
				g_sessionOutageStartMs = 0;
			}
			g_consecutiveWebApiFailures = 0;
		}
	}

	// ---- TUS latch handling (shared by the 200ms poll and the failure handler) ----

	int32_t* TusGatePtr(uintptr_t moduleBase)
	{
		int32_t* const gate = reinterpret_cast<int32_t*>(moduleBase + kTusDisabledGateRva);
		return IsBadReadPtr(gate, sizeof(int32_t)) ? nullptr : gate;
	}

	// Re-arms every wedged slot so the game's own retry path issues fresh fetches,
	// and returns each slot's retry budget. Called whenever the layer underneath
	// the per-slot fetches comes back, because everything that wedged while it
	// was down is collateral damage rather than evidence of a bad peer:
	//   - after the TUS latch is cleared
	//   - after a forced re-login restores the session (2026-09-20). Without it
	//     a slot that spent its 3 kMaxAutoRecoveries during the outage stays at
	//     state 6 for the rest of the room even though the transport is healthy
	//     again -- which is exactly why the D-Code came back only on the NEXT
	//     match rather than the one that broke.
	void ReArmAllSlots(uintptr_t moduleBase, const char* tag)
	{
		const uint8_t* const netUserData = reinterpret_cast<const uint8_t*>(moduleBase + kNetworkUserDataRva);
		int rearmed = 0;
		for (int slot = 0; slot < kRoomSlotCountMax; ++slot)
		{
			g_slotTracks[slot].autoRecoveries = 0;
			g_slotTracks[slot].stallHandled = false;

			const uint8_t* const row = netUserData + kRoomRowBaseOffset + slot * kRoomRowStride;
			if (IsBadReadPtr(row + kRoomRowSubObjectPtrOffset, sizeof(void*)))
			{
				continue;
			}
			uint8_t* const subObject = *reinterpret_cast<uint8_t* const*>(row + kRoomRowSubObjectPtrOffset);
			if (subObject == nullptr || IsBadReadPtr(subObject + kSubObjectFetchStateOffset, sizeof(int32_t)))
			{
				continue;
			}
			int32_t* const state = reinterpret_cast<int32_t*>(subObject + kSubObjectFetchStateOffset);
			if (*state == 6)
			{
				*state = 0; // the precondition the game itself uses to re-issue a fetch
				g_slotTracks[slot].lastState = 0;
				++rearmed;
			}
		}
		IncidentPrintf("[%s] re-armed %d wedged slot(s) and reset all retry budgets\n", tag, rearmed);
	}

	// Returns true if the latch was found set (whether or not we cleared it).
	bool g_tusGateHeldForProfile = false;

	bool HandleTusGate(uintptr_t moduleBase, ULONGLONG now, const char* progress)
	{
		int32_t* const gate = TusGatePtr(moduleBase);
		if (gate == nullptr)
		{
			return false;
		}

		const int32_t value = *gate;
		if (value != g_lastTusGate)
		{
			if (value != 0)
			{
				IncidentPrintf("[TusGate] !!! network profile storage DISABLED (%d -> %d): profile uploads are being skipped, progress earned from here would NOT persist. %s\n",
					g_lastTusGate, value, progress ? progress : "");
			}
			else
			{
				IncidentPrintf("[TusGate] network profile storage available (%d -> %d), %s\n",
					g_lastTusGate, value, progress ? progress : "");
			}
			g_lastTusGate = value;
		}

		if (value == 0)
		{
			return false;
		}

		if (!Settings::settingsIni.dcodeTusGateAutoClear)
		{
			return true;
		}

		if (g_tusGateClears >= kMaxTusGateClears)
		{
			return true; // give up quietly; the transition above was already logged
		}
		if (g_lastTusGateClearMs != 0 && (now - g_lastTusGateClearMs) < kTusGateClearCooldownMs)
		{
			return true; // cooling down, try again on a later poll
		}

		// The latch is also what keeps a FAILED profile download from being uploaded:
		// after a failure the own blob is the game's zeroed default, and clearing the
		// latch would let the next upload overwrite the real profile on the server.
		if (!ProfileSync::OwnProfileSafeToUpload())
		{
			if (!g_tusGateHeldForProfile)
			{
				g_tusGateHeldForProfile = true;
				IncidentPrintf("[TusGate] auto-clear held: the own profile did not come from the server this session\n");
			}
			return true;
		}
		g_tusGateHeldForProfile = false;

		// 0 is the value the game itself writes once a sync succeeds (0x4B0A1A),
		// so this only puts the subsystem back into a state the game produces.
		*gate = 0;
		++g_tusGateClears;
		g_lastTusGateClearMs = now;
		g_lastTusGate = 0;
		IncidentPrintf("[TusGate] auto-clear: latch reset to 0 (%d/%d this session), profile uploads re-enabled\n",
			g_tusGateClears, kMaxTusGateClears);
		ReArmAllSlots(moduleBase, "TusGate");
		return true;
	}

	// ---- Profile upload observation ----
	// Reads the shared CUMSTask worker: +0x90 nonzero = an upload/share request
	// (FUN_00423950 path, i.e. our own bbdc.dat going out), +0x94 nonzero = a
	// download.
	//
	// 2026-08-03 finding (third-party report, v8.2): uploads can fail FOREVER
	// without the DAT_00CF77A8 latch (kTusDisabledGateRva) ever setting, so the
	// TusGate auto-clear cannot help this case. Root cause traced statically
	// (DCodeBug25/26GhidraReport.txt): the upload strategy's tick method
	// (uei::ThinkLogicStrategyUploadTUS::vftable+0x1C, FUN_0042EDD0) checksums
	// the OWN local profile buffer with the same FUN_0040DF10 check used to
	// validate downloads, BEFORE attempting any Steam call. If that checksum is
	// already invalid, it sets the shared error state immediately -- no Steam
	// round-trip happens at all. The buffer is netUserData+0xD0
	// (FUN_0049D5C0() == FUN_004A0FE0()+0xD0, the SAME live singleton this file
	// reads everywhere else, not a stack copy) -- i.e. the player's own
	// in-memory profile blob. Nothing rewrites that region between attempts, so
	// once it goes checksum-invalid it stays invalid for the rest of the
	// process, and every retry fails identically forever.
	//
	// This is NOT yet an automatic fix: we don't know what makes the buffer
	// invalid or whether overwriting it live is safe, so for now this only
	// detects and evidences the condition (dumping the buffer once per streak)
	// so the next capture can show the actual corrupted bytes. A raw one-line-
	// per-attempt log of this would be unusable in practice -- the report that
	// found this had 7503 near-identical failure lines in one session -- so
	// logging is rate-limited to the first few occurrences plus periodic
	// heartbeats.
	// 2026-09-06: the previous "is this a new request?" test compared worker+0x90
	// against the last value seen. FUN_00423950 stores the SOURCE BUFFER POINTER
	// there, and bbdc always uploads out of the same static buffer, so after the
	// first upload of a session every later one was deduped away as "already
	// seen". Confirmed against DCodeIncidents.log: exactly one
	// "[Upload] profile upload finished ok" per session in every session on
	// record, always ~1.5s after that session's first save. Upload failures were
	// therefore invisible -- the very thing this watcher exists to catch.
	//
	// Use the worker's own run bracket instead. FUN_004230A0 (CUMSTask::Run) is:
	//     errFlags &= ~3;                              // entry: clear done+error
	//     if (+0x94) download(); else if (+0x90) share();
	//     errFlags |= 2;                               // exit: done
	// so bit1 of errFlags is an exact per-run edge, and testing +0x94 before
	// +0x90 classifies the run the same way the game itself does. Neither
	// request field is cleared on completion -- which is precisely why the old
	// value-based dedupe could never work.
	constexpr uint8_t kUmsRunDoneBit = 0x02;
	constexpr uint8_t kUmsRunErrorBit = 0x01;

	int g_lastUmsRunDoneBit = -1; // -1 = never sampled
	bool g_umsRunIsUpload = false;
	int g_uploadConsecutiveFailures = 0;
	int g_uploadSuccesses = 0;
	constexpr int kUploadFailureFullLogCount = 3;     // log full detail this many times
	constexpr int kUploadFailureHeartbeatEvery = 200; // then only a periodic count
	constexpr int kUploadSuccessFullLogCount = 20;    // then only every Nth
	constexpr int kUploadSuccessHeartbeatEvery = 20;

	// Own-profile buffer at netUserData+0xD0 (see FUN_0049D5C0 in the comment
	// above). Distinct from the per-slot room-row blob this file already reads.
	constexpr uintptr_t kOwnProfileBufferOffset = 0xD0;

	void ObserveProfileUploads(uintptr_t moduleBase, const char* progress)
	{
		const uint8_t* const* const singletonPtr =
			reinterpret_cast<const uint8_t* const*>(moduleBase + kUserManagedStorageSingletonRva);
		if (IsBadReadPtr(singletonPtr, sizeof(void*)) || *singletonPtr == nullptr)
		{
			return;
		}
		const uint8_t* const ums = *singletonPtr;
		if (IsBadReadPtr(ums + 4, sizeof(void*)))
		{
			return;
		}
		const uint8_t* const worker = *reinterpret_cast<const uint8_t* const*>(ums + 4);
		if (worker == nullptr || IsBadReadPtr(worker, 0xC4))
		{
			return;
		}

		const uint32_t uploadReq = *reinterpret_cast<const uint32_t*>(worker + 0x90);
		const uint32_t downloadReq = *reinterpret_cast<const uint32_t*>(worker + 0x94);
		const uint8_t errFlags = worker[0xC0];
		const int doneBit = (errFlags & kUmsRunDoneBit) != 0 ? 1 : 0;

		const int previousDoneBit = g_lastUmsRunDoneBit;
		g_lastUmsRunDoneBit = doneBit;

		if (doneBit == 0)
		{
			// A run is in progress. Classify it exactly as FUN_004230A0 does.
			g_umsRunIsUpload = (downloadReq == 0 && uploadReq != 0);
			return;
		}

		// Only the 0 -> 1 edge is a completion. Anything else is either the idle
		// tail of a run already accounted for, or a run that started and finished
		// entirely between two polls (nothing we can report on).
		if (previousDoneBit != 0)
		{
			return;
		}
		if (!g_umsRunIsUpload)
		{
			return; // downloads are covered by the fetch-state layer
		}

		if ((errFlags & kUmsRunErrorBit) == 0)
		{
			++g_uploadSuccesses;
			if (g_uploadConsecutiveFailures > 0)
			{
				IncidentPrintf("[Upload] profile upload recovered after %d consecutive failure(s), %s\n",
					g_uploadConsecutiveFailures, progress ? progress : "");
			}
			else if (g_uploadSuccesses <= kUploadSuccessFullLogCount ||
				(g_uploadSuccesses % kUploadSuccessHeartbeatEvery) == 0)
			{
				IncidentPrintf("[Upload] profile upload finished ok (#%d this session), %s\n",
					g_uploadSuccesses, progress ? progress : "");
			}
			g_uploadConsecutiveFailures = 0;
			// The async scheduler confirms its own jobs, with the exact snapshot it sent.
			if (!ResultUpload::Installed())
			{
				ProfileSync::OnProfileUploadConfirmed();
			}
			return;
		}

		++g_uploadConsecutiveFailures;
		const bool logFull = g_uploadConsecutiveFailures <= kUploadFailureFullLogCount ||
			(g_uploadConsecutiveFailures % kUploadFailureHeartbeatEvery) == 0;
		if (!logFull)
		{
			return;
		}

		IncidentPrintf("[Upload] !!! profile upload FAILED (errFlags=%02X, streak=%d), %s\n",
			errFlags, g_uploadConsecutiveFailures, progress ? progress : "");

		if (g_uploadConsecutiveFailures <= kUploadFailureFullLogCount)
		{
			LogWebApiSessionDetail(moduleBase);

			const uint8_t* const netUserData =
				reinterpret_cast<const uint8_t*>(moduleBase + kNetworkUserDataRva);
			const uint8_t* const ownBuffer = netUserData + kOwnProfileBufferOffset;
			if (!IsBadReadPtr(ownBuffer, kProfileBlobSize))
			{
				const uint16_t sum = ProfileChecksum16(ownBuffer, kProfileBlobSize);
				IncidentPrintf("[Upload] own profile buffer (netUserData+0x%X) checksum16=0x%04X (valid=0xFFFF)\n",
					static_cast<unsigned>(kOwnProfileBufferOffset), sum);
				LogBlobHexdump("[Upload] own buffer", ownBuffer, 0x40);
			}
			else
			{
				IncidentPrintf("[Upload] own profile buffer unreadable\n");
			}
		}
	}

	// Handles both failure shapes with the same evidence dump + optional recovery.
	void HandleSlotFailure(const char* kind, int slot, SlotTrack& track, uint8_t* subObject)
	{
		int32_t liveCtx[kSubObjectContextDwords] = {};
		if (!IsBadReadPtr(subObject + kSubObjectRecvSizeOffset, sizeof(liveCtx)))
		{
			memcpy(liveCtx, subObject + kSubObjectRecvSizeOffset, sizeof(liveCtx));
		}

		IncidentPrintf("[DCodeTick] !!! %s on slot %d (autoRecoveries so far %d)\n", kind, slot, track.autoRecoveries);
		LogSubObjectContext("[DCodeTick] live", slot, liveCtx);

		// Steam-level ground truth: the CUMSTask worker's EResult tells us WHY
		// the transfer failed (stale UGC handle, rate limit, IO failure, ...).
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase != 0)
		{
			LogUMSWorkerState(moduleBase);
			// The session token every tus/read carries. Compare it against the
			// "[WebApi] session acquired" line from this session's boot: unchanged
			// means the server stopped honouring a session it had been accepting.
			LogWebApiSessionDetail(moduleBase);
		}

		if (track.haveSnapshot)
		{
			const uint16_t sum = ProfileChecksum16(track.snapshotBlob, kProfileBlobSize);
			IncidentPrintf("[DCodeTick] snapshot (last in-flight tick): checksum16=0x%04X (valid=0xFFFF), recvSize=0x%X\n",
				sum, track.snapshotCtx[0]);
			LogSubObjectContext("[DCodeTick] snap", slot, track.snapshotCtx);
			LogBlobHexdump("[DCodeTick] snap blob", track.snapshotBlob, 0x40);
			DumpBlobToFile(slot, track.snapshotBlob, kProfileBlobSize);
		}
		else
		{
			IncidentPrintf("[DCodeTick] no in-flight snapshot available for slot %d\n", slot);
		}

		// Deal with the underlying cause before the symptom. While the TUS latch is
		// set the transfer layer is disabled, so retrying the fetch cannot succeed
		// and must not consume this slot's budget -- that is what exhausted every
		// budget in the 2026-07-30 report while the real problem went unaddressed.
		// HandleTusGate also re-arms wedged slots, which restarts this fetch.
		bool latchHandled = false;
		if (moduleBase != 0 && HandleTusGate(moduleBase, GetTickCount64(), nullptr))
		{
			latchHandled = true;
			IncidentPrintf("[DCodeTick] slot %d failure attributed to the TUS latch; not counted against its retry budget\n",
				slot);
		}

		if (!latchHandled)
		{
			if (Settings::settingsIni.dcodeAutoRecover && track.autoRecoveries < kMaxAutoRecoveries)
			{
				// State 0 is the exact precondition the game's own display path
				// (FUN_0049D560 via FUN_004A1AB0) uses to justify issuing a fresh
				// fetch, so this only re-arms an existing retry path.
				*reinterpret_cast<int32_t*>(subObject + kSubObjectFetchStateOffset) = 0;
				++track.autoRecoveries;
				IncidentPrintf("[DCodeTick] auto-recover: slot %d fetch state forced to 0 (retry %d/%d)\n",
					slot, track.autoRecoveries, kMaxAutoRecoveries);
			}
			else if (Settings::settingsIni.dcodeAutoRecover)
			{
				IncidentPrintf("[DCodeTick] auto-recover budget exhausted for slot %d, leaving state as-is\n", slot);
			}
		}

		// Last: the copy now contains every line above.
		SnapshotDebugLog(slot);
	}
}

void NetworkStallDiagnostics::OnFetchTickEnter(void* rowPtr)
{
	if (!IsLoggingEnabled() && !Settings::settingsIni.dcodeAutoRecover &&
		!Settings::settingsIni.dcodeRetryOnRejection)
	{
		return;
	}

	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (!moduleBase || rowPtr == nullptr)
	{
		return;
	}

	// Every tick, not just on transitions: FUN_00422B00 clears the work-manager
	// result between attempts, so this is the only place the 7/8/9/0xB outcome
	// can be caught while it is still there.
	SampleWorkMgrState(moduleBase);

	uint8_t* const row = static_cast<uint8_t*>(rowPtr);
	const int slot = DeriveSlotIndex(reinterpret_cast<uintptr_t>(row), moduleBase);
	if (slot < 0)
	{
		return; // not a netUserData room row we track
	}

	if (IsBadReadPtr(row + kRoomRowSubObjectPtrOffset, sizeof(void*)))
	{
		return;
	}
	uint8_t* const subObject = *reinterpret_cast<uint8_t* const*>(row + kRoomRowSubObjectPtrOffset);
	if (subObject == nullptr || IsBadReadPtr(subObject + kSubObjectFetchStateOffset, sizeof(int32_t)))
	{
		return;
	}

	SlotTrack& track = g_slotTracks[slot];
	const int32_t state = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
	const ULONGLONG now = GetTickCount64();

	// TEST ONLY (DCodeForceFailureOnce=1): sabotage the first in-flight fetch of
	// the session by corrupting the receive buffer, so the game's own checksum
	// validation rejects it -- an authentic state-6 wedge on demand, to verify
	// detection + auto-recovery end-to-end. Corrupts local memory only; nothing
	// is sent to the peer. Fires once per launch.
	if (Settings::settingsIni.dcodeForceFailureOnce && !g_forcedFailureDone)
	{
		if (g_forcedFailureSlot == -1 && state == 2)
		{
			g_forcedFailureSlot = slot;
			IncidentPrintf("[DCodeTick] TEST: DCodeForceFailureOnce armed, corrupting in-flight payload on slot %d\n", slot);
		}
		if (g_forcedFailureSlot == slot)
		{
			if (state == 2)
			{
				if (!IsBadWritePtr(row + kForcedCorruptionOffset, kForcedCorruptionBytes))
				{
					memset(row + kForcedCorruptionOffset, 0xA5, kForcedCorruptionBytes);
				}
			}
			else
			{
				g_forcedFailureDone = true;
				IncidentPrintf("[DCodeTick] TEST: slot %d left state 2 (now %d), sabotage disarmed for this launch\n",
					slot, state);
			}
		}
	}

	// 2026-09-27: a session rejection must not become a failed fetch. What the
	// screen does with a failure: the ranked match-setup state (FUN_004AF1A0
	// case 0x36) polls FUN_0049D560 for the opponent's row every frame and
	// moves on the moment the row is ready OR FUN_0049A7F0 says the slot is at
	// 6 -- it builds the opponent card from the wiped row and never looks again,
	// so a later successful re-fetch changes nothing (the "invisible D-Code").
	// It does keep waiting, up to 600 frames, while the slot is merely busy.
	// The lobby/ranking D-Code views (FUN_0070BB50 etc.) behave the same:
	// "NM_LoadingDCode" while busy, an error card on 6.
	//
	// So when the transport has finished with param.status 3 (worker done,
	// error latch set, recv 0 written through worker+0xBC into this row's
	// context), keep the slot at 2 by clearing the worker's done flag: the
	// tick's poll (FUN_00422E70) then returns -100 and nothing is wiped. Once
	// the re-login has landed, set the slot to 0: the display re-triggers
	// (FUN_004A26A0 -> FUN_004A0CF0 reset -> state 1) and the next tick
	// re-submits (FUN_0041AB10 resets done/busy, the worker clears its latch),
	// this time with the new session. The screen sees ~3 s of "loading" and
	// then the real card. Only for status 3; anything else takes the game's path.
	if (track.refetchSinceMs != 0 && ((state == 2 && !track.holdingForRelogin) ||
		(now - track.refetchSinceMs) > kRefetchWorkerWaitMs))
	{
		if (state != 2)
		{
			IncidentPrintf("[DCodeTick] slot %d: re-fetch not back on the worker after %llums (state %d); the upload may go\n",
				slot, now - track.refetchSinceMs, state);
		}
		track.refetchSinceMs = 0;
	}

	if (state == 2 && Settings::settingsIni.dcodeRetryOnRejection)
	{
		uint8_t* const worker = UMSWorker(moduleBase);
		const bool rejectedNow = !track.holdingForRelogin && worker != nullptr &&
			g_sessionRejectedAtMs != 0 && (now - g_sessionRejectedAtMs) < 5000 &&
			worker[0x1C] != 0 && (worker[0xC0] & 1) != 0 &&
			*reinterpret_cast<uint8_t* const*>(worker + 0xBC) == subObject + kSubObjectRecvSizeOffset &&
			!IsBadReadPtr(subObject + kSubObjectRecvSizeOffset, sizeof(int32_t)) &&
			*reinterpret_cast<const int32_t*>(subObject + kSubObjectRecvSizeOffset) == 0;
		if (rejectedNow)
		{
			if (track.firstReleaseMs == 0 || (now - track.firstReleaseMs) > 30000)
			{
				track.firstReleaseMs = now;
				track.releases = 0;
			}
			if (track.releases < 4)
			{
				track.holdingForRelogin = true;
				track.holdSinceMs = now;
				++g_rejectionHolds;
				IncidentPrintf("[DCodeTick] slot %d: fetch refused (session rejected); holding it as pending until the re-login lands (hold #%u)\n",
					slot, g_rejectionHolds);
				if (g_raceTestArmed && slot == kRaceTestSlot && !g_raceTestSnapshotTaken)
				{
					g_raceTestSnapshotTaken = true;
					IncidentPrintf("[DCodeTick] TEST: hold started on slot %d; asking for a result upload now\n", slot);
					ResultUpload::RequestSnapshot("test: upload during a D-Code hold");
				}
			}
			else
			{
				IncidentPrintf("[DCodeTick] slot %d: fetch refused again after %d re-fetches in 30 s; leaving it to the game\n",
					slot, track.releases);
			}
		}
		if (track.holdingForRelogin)
		{
			const bool loginLanded = g_haveGoodSnapshot && g_sessionDefenceUntilMs != 0 && now < g_sessionDefenceUntilMs;
			const bool noLoginComing = g_sessionDefenceUntilMs == 0 || now >= g_sessionDefenceUntilMs;
			const bool timedOut = (now - track.holdSinceMs) > 8000;
			// No result upload can be on the worker here (it waits on DCodeFetchNeedsWorker),
			// and the requests are serialized there and build their envelope from the current
			// token when sent (0x00434750 -> 0x00432730), so the re-fetch goes first.
			if (loginLanded || noLoginComing || timedOut)
			{
				track.refetchSinceMs = now;
				if (worker != nullptr)
				{
					worker[0x1C] = 1; // leave the finished job looking finished
				}
				*reinterpret_cast<int32_t*>(subObject + kSubObjectFetchStateOffset) = 0;
				track.holdingForRelogin = false;
				++track.releases;
				IncidentPrintf("[DCodeTick] slot %d: %s after %llums; fetch state 2 -> 0, the display re-issues it (re-fetch %d)\n",
					slot, loginLanded ? "re-login landed" : (timedOut ? "hold timed out" : "no re-login pending"),
					now - track.holdSinceMs, track.releases);
				track.lastState = 0;
				track.stateSinceMs = now;
				return; // nothing else to do this tick; the game sees state 0 and returns -1
			}
			if (worker != nullptr)
			{
				worker[0x1C] = 0; // poll answers "still pending"
			}
		}
	}

	// While a request is in flight the row buffer already contains whatever the
	// transport has written; the tick that completes the exchange validates and,
	// on failure, wipes it before returning. Snapshotting at entry therefore
	// captures the exact payload the game is about to accept or reject.
	if (state == 2 && !IsBadReadPtr(row, kProfileBlobSize))
	{
		memcpy(track.snapshotBlob, row, kProfileBlobSize);
		if (!IsBadReadPtr(subObject + kSubObjectRecvSizeOffset, sizeof(track.snapshotCtx)))
		{
			memcpy(track.snapshotCtx, subObject + kSubObjectRecvSizeOffset, sizeof(track.snapshotCtx));
		}
		track.haveSnapshot = true;
	}

	if (state != track.lastState)
	{
		int32_t recvSize = -1;
		if (!IsBadReadPtr(subObject + kSubObjectRecvSizeOffset, sizeof(int32_t)))
		{
			recvSize = *reinterpret_cast<const int32_t*>(subObject + kSubObjectRecvSizeOffset);
		}
		IncidentPrintf("[DCodeTick] slot %d fetch state %d -> %d (recvSize=0x%X, heldPrevFor=%llums)\n",
			slot, track.lastState, state, recvSize,
			track.stateSinceMs != 0 ? now - track.stateSinceMs : 0);

		if (state == 3)
		{
			// Success baseline: log what a healthy accepted payload looks like.
			if (!IsBadReadPtr(row, kProfileBlobSize))
			{
				IncidentPrintf("[DCodeTick] slot %d accepted payload checksum16=0x%04X (valid=0xFFFF)\n",
					slot, ProfileChecksum16(row, kProfileBlobSize));
			}
			track.autoRecoveries = 0;
		}
		else if (state == 6 && track.lastState != -2)
		{
			HandleSlotFailure("state 6 (payload rejected)", slot, track, subObject);
		}

		track.stateSinceMs = now;
		track.stallHandled = false;
		// Re-read: HandleSlotFailure may have forced the state back to 0.
		track.lastState = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
		return;
	}

	// Silent-stall watchdog: request handed to the transport but no completion
	// signal ever arrives (the originally theorized failure shape).
	if (state == 2 && !track.stallHandled && track.stateSinceMs != 0 && now - track.stateSinceMs > kState2StallMs)
	{
		track.stallHandled = true;
		HandleSlotFailure("state 2 stall (no completion signal)", slot, track, subObject);
		track.lastState = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
		track.stateSinceMs = now;
	}
}

extern "C" void __cdecl DCodeFetchTickEnterThunk(void* row)
{
	NetworkStallDiagnostics::OnFetchTickEnter(row);
}

void NetworkStallDiagnostics::RequestRelogin(const char* reason)
{
	// No ticker seen yet means nothing would ever consume the request; TryForceRelogin
	// itself accepts any thread until a ticker has been identified.
	if (g_strategyTickThreadId == 0)
	{
		const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
		if (moduleBase != 0)
		{
			TryForceRelogin(moduleBase, reason);
		}
		return;
	}
	g_pendingReloginReason.store(reason);
}

void NetworkStallDiagnostics::IncidentLog(const char* fmt, ...)
{
	char buffer[1024];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);
	IncidentPrintf("%s", buffer);
}

void NetworkStallDiagnostics::GetProfilePersistState(ProfilePersistState* out)
{
	if (out != nullptr)
	{
		*out = g_profilePersist;
	}
}

void NetworkStallDiagnostics::OnUpdate()
{
	// Room slot identity tracking and the popup-message watch below feed
	// RankedListConnectionFilter (a normal, non-dev-gated feature), so they run
	// regardless of enableInDevelopmentFeatures. Only the verbose diagnostic
	// logging (fetch-state transitions, save manager internals) is dev-gated.
	const bool diagnosticsEnabled = IsDiagnosticsEnabled();

	const ULONGLONG now = GetTickCount64();
	if (g_lastPollTickMs != 0 && (now - g_lastPollTickMs) < kPollIntervalMs)
	{
		return;
	}
	g_lastPollTickMs = now;

	const uintptr_t moduleBase = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress());
	if (!moduleBase)
	{
		return;
	}

	// --- Per-room-member async fetch state (drives D-Code / rank-prediction display) ---
	// Kept as a coarse backup for the tick-hook layer above (it still works if the
	// DCodeFetchTick signature scan ever fails on a patched exe).
	const uint8_t* const netUserData = reinterpret_cast<const uint8_t*>(moduleBase + kNetworkUserDataRva);
	for (int slot = 0; slot < kRoomSlotCount; ++slot)
	{
		const uint8_t* const row = netUserData + kRoomRowBaseOffset + slot * kRoomRowStride;
		int32_t fetchState = -1; // -1 = row/sub-object pointer currently unreadable

		if (!IsBadReadPtr(row + kRoomRowSubObjectPtrOffset, sizeof(void*)))
		{
			const uint8_t* const subObject = *reinterpret_cast<uint8_t* const*>(row + kRoomRowSubObjectPtrOffset);
			if (subObject != nullptr && !IsBadReadPtr(subObject + kSubObjectFetchStateOffset, sizeof(int32_t)))
			{
				fetchState = *reinterpret_cast<const int32_t*>(subObject + kSubObjectFetchStateOffset);
			}
		}

		if (diagnosticsEnabled && fetchState != g_lastSlotFetchState[slot])
		{
			LOG(1, "[NetStall] room slot %d fetch state %d -> %d\n", slot, g_lastSlotFetchState[slot], fetchState);
		}
		g_lastSlotFetchState[slot] = fetchState;
	}

	// --- Save machinery + on-disk save watch ---
	// Promoted out of the dev gate after the 2026-07-13 rollback happened with a
	// fully healthy fetch log: the save timeline of every session must survive in
	// DCodeIncidents.log. Each line carries the current net color/counter so a
	// future rollback shows exactly what progress existed at each save event.
	{
		char progress[64];
		const uint8_t* const netColorBase = reinterpret_cast<const uint8_t*>(moduleBase + kNetworkUserDataRva);
		if (!IsBadReadPtr(netColorBase + kNetColorOffset, 2))
		{
			sprintf_s(progress, "netcolor=%u counter=%u",
				netColorBase[kNetColorOffset], netColorBase[kNetColorCounterOffset]);
		}
		else
		{
			sprintf_s(progress, "netcolor=unreadable");
		}

		// --- TUS disabled latch: the actual progress-reset switch ---
		// Watched unconditionally, and also checked at failure time inside
		// HandleSlotFailure so recovery happens on the same frame as the symptom.
		HandleTusGate(moduleBase, now, progress);

		// --- ArcSys WebApi session ---
		// Logged at first sight and on every change, so a capture shows whether
		// the token survived across the healthy -> wedged boundary. Backs up the
		// per-frame result sampling too, in case the DCodeFetchTick hook is not
		// installed on a patched exe.
		WatchWebApiSession(moduleBase);

		// This poll runs on the game thread, so it is the reference the probe
		// compares the ticker against.
		g_gameThreadId = GetCurrentThreadId();
		InstallStrategyTickProbe(moduleBase);
		SampleWorkMgrLoginState(moduleBase);
		if (g_signInRetryAtMs != 0 && GetTickCount64() >= g_signInRetryAtMs)
		{
			g_signInRetryAtMs = 0;
			NetworkStallDiagnostics::RequestRelogin("retrying a forced sign-in that failed");
		}
		// Also from here, not just the ticker. The ticker is
		// AASTEAM_CNetworker::Update, and there is no guarantee it runs in every
		// game context -- the 2026-09-20 run wedged during match load and the
		// defence never armed once. This poll is driven off the overlay update,
		// so it keeps running when the networker does not. Whichever fires
		// first wins; the function is idempotent.
		DefendReloginSession(moduleBase);
		MaybeForceSessionWedge(moduleBase);
		MaybeStartRaceTest(moduleBase);
		SampleWorkMgrState(moduleBase);

		// --- Profile upload activity ---
		// FUN_004A96D0 rebuilds the whole 0x6800 profile from live state before
		// submitting, so a single successful upload after recovery persists all
		// accumulated progress -- nothing needs replaying. Watch the shared CUMSTask
		// worker for upload requests (+0x90 nonzero = share/upload) to confirm they
		// resume once the latch is cleared.
		ObserveProfileUploads(moduleBase, progress);

		// CSaveDataManager action state (actionRunning doubles as the "auto-save
		// trigger global" -- same memory, see header comment).
		typedef void* (__cdecl* SaveDataManagerGetterFn)();
		const SaveDataManagerGetterFn saveDataManagerGetter =
			reinterpret_cast<SaveDataManagerGetterFn>(moduleBase + kSaveDataManagerGetterRva);
		const uint8_t* const saveDataManager = reinterpret_cast<const uint8_t*>(saveDataManagerGetter());
		if (saveDataManager != nullptr && !IsBadReadPtr(saveDataManager + kSaveActionRunningOffset, sizeof(int32_t) * 3))
		{
			const int32_t actionRunning = *reinterpret_cast<const int32_t*>(saveDataManager + kSaveActionRunningOffset);
			const int32_t nextAction = *reinterpret_cast<const int32_t*>(saveDataManager + kSaveNextActionOffset);
			const int32_t modeParam = *reinterpret_cast<const int32_t*>(saveDataManager + kSaveModeParamOffset);
			if (actionRunning != g_lastSaveActionRunning || nextAction != g_lastSaveNextAction)
			{
				IncidentPrintf("[SaveWatch] save manager actionRunning %d -> %d, nextAction %d -> %d, mode=%d, %s\n",
					g_lastSaveActionRunning, actionRunning, g_lastSaveNextAction, nextAction, modeParam, progress);
				g_lastSaveActionRunning = actionRunning;
				g_lastSaveNextAction = nextAction;
			}
		}

		// bbsave.dat on disk -- filesystem ground truth that a save actually
		// reached the file, independent of any in-memory state machine.
		WIN32_FILE_ATTRIBUTE_DATA saveAttr = {};
		if (GetFileAttributesExW(L"Save\\bbsave.dat", GetFileExInfoStandard, &saveAttr))
		{
			const ULONGLONG writeTime =
				(static_cast<ULONGLONG>(saveAttr.ftLastWriteTime.dwHighDateTime) << 32) |
				saveAttr.ftLastWriteTime.dwLowDateTime;
			if (g_lastSaveFileWriteTime == 0)
			{
				g_lastSaveFileWriteTime = writeTime; // baseline, don't log old state as an event
				IncidentPrintf("[SaveWatch] bbsave.dat baseline (size=%u), %s\n",
					saveAttr.nFileSizeLow, progress);
			}
			else if (writeTime != g_lastSaveFileWriteTime)
			{
				g_lastSaveFileWriteTime = writeTime;
				IncidentPrintf("[SaveWatch] bbsave.dat WRITTEN (size=%u), %s\n",
					saveAttr.nFileSizeLow, progress);
			}
		}
	}

	// --- Generic warning/error popup message key (catches "Failed to connect to
	// room", room creation errors, etc. if routed through FUN_006983E0) ---
	const char* const popupMessageBuffer = reinterpret_cast<const char*>(moduleBase + kPopupMessageBufferRva);
	if (!IsBadReadPtr(popupMessageBuffer, kPopupMessageBufferSize))
	{
		char currentMessage[kPopupMessageBufferSize + 1] = {};
		memcpy(currentMessage, popupMessageBuffer, kPopupMessageBufferSize);
		currentMessage[kPopupMessageBufferSize] = '\0';

		if (!g_havePopupMessage || strncmp(currentMessage, g_lastPopupMessage, kPopupMessageBufferSize) != 0)
		{
			if (diagnosticsEnabled)
			{
				LOG(1, "[NetStall] popup message \"%s\" -> \"%s\"\n", g_lastPopupMessage, currentMessage);
			}
			memcpy(g_lastPopupMessage, currentMessage, sizeof(g_lastPopupMessage));
			g_havePopupMessage = true;

			// "RankMatchLeaveMyself" is the observed symptom of the RTT-check timeout
			// behind "Failed to connect to room" (see docs/Research/ - RMSR_CheckingRTT
			// -> RankMatchLeaveMyself, ~34s apart). Marks whoever we most recently
			// attempted JoinLobby() on (see SteamMatchmakingWrapper::JoinLobby).
			if (strcmp(currentMessage, "RankMatchLeaveMyself") == 0)
			{
				RankedListConnectionFilter::GetInstance().NotifyConnectionAttemptFailed("RankMatchLeaveMyself");
			}
		}
	}
}

bool NetworkStallDiagnostics::DCodeFetchNeedsWorker()
{
	const ULONGLONG now = GetTickCount64();
	for (const SlotTrack& track : g_slotTracks)
	{
		// Time-bounded on both legs: the fetch tick stops running when the screen that pumps
		// the rows closes, and a hold it can no longer release must not stop the upload.
		if ((track.holdingForRelogin && (now - track.holdSinceMs) <= kHoldWorkerWaitMs) ||
			(track.refetchSinceMs != 0 && (now - track.refetchSinceMs) <= kRefetchWorkerWaitMs))
		{
			return true;
		}
	}
	return false;
}

ULONGLONG NetworkStallDiagnostics::LastSessionRejectionMs()
{
	return g_sessionRejectedAtMs;
}

ULONGLONG NetworkStallDiagnostics::LastSignInOkMs()
{
	return g_lastSignInOkMs;
}

unsigned NetworkStallDiagnostics::SuccessfulTransfers()
{
	return static_cast<unsigned>(g_successfulTransfers);
}

uint64_t NetworkStallDiagnostics::ConfirmedWrites()
{
	return g_profilePersist.serial;
}
