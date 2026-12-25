# Match result upload: scheduling, persistence and the post-match gate

Boundary: how the own profile (the 0x6800-byte blob at netUserData+0xD0, `bbdc.dat`) is uploaded
after a result is recorded, and how long the Rematch / result window waits for it. Rewrite:
`src/Network/ResultUpload.cpp` (scheduler, poll, post-match gate, quit hold) and the pending-file
and recovery parts of `src/Network/ProfileSync.cpp`. Mapped and written 2026-12-22 (static: the
decompile archive + `tools/bbcf_disasm_ascii.txt` + bytes of the archived BBCF.exe). Companions:
[ProfileSync.md](ProfileSync.md), [OnlineRematch.md](OnlineRematch.md),
[Lobby_B_NetworkTask.md](Lobby_B_NetworkTask.md) (task 5 = ranked).

## Functions

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x004A96D0 | UploadOwnProfile | 162 | L3 | Entry JMP shared with the upload guard; with the scheduler installed the C++ side does its steps (blob+0x18 = 0, 0x004A2740, 0x004A1C10), copies the sealed blob as a snapshot and returns 0. Vanilla returns the CUMSTask submit's 0 / -100 (a busy worker DROPS the upload, nobody resubmits). |
| 0x004B8D30 | OwnProfileUploadPoll | 31 | L3 | thiscall(transfer, blob), ret 4. Replaced: answers from the scheduler (-100 / 0 / 100). Vanilla calls UMS vt+0x18 = 0x00422E70 with the blob pointer, which answers 0 for any handle that is not the worker's +0x90/+0x94, i.e. "done" while somebody else's request is on the worker. |
| 0x00422E70 | UMS_PollRequest | 242 | L2 | thiscall(ums, handle). handle 0 or == worker+0x90/+0x94: done flag +0x1C clear -> -100, error bit +0xC0&1 -> 100, else 0. Any other handle -> 0. |
| 0x004B9210 | Transfer_SubmitUpload | 141 | L2 | thiscall(transfer, user, idBlock, buffer, size, kind), ret 0x14. vt+0x18 builds the request ("bbdc.dat"), UMS vt+0xC submits it. |
| 0x00423950 | CUMSTask_SubmitUpload | 250 | L2 | thiscall(ums, request, buffer, size). Busy (+0x1D) -> returns -100, nothing queued. Copies the 0x60-byte request to worker+0x30, **stores the buffer POINTER at +0x90** and the size at +0x98, +0x94 = 0, +0xBC = 0, then 0x0041AB10 (busy = 1, done = 0, wake the thread). |
| 0x004230A0 | CUMSTask_Run | 66 | L2 | errFlags &= ~3; +0x94 ? download : +0x90 ? upload; errFlags |= 2. |
| 0x004237B0 | CUMSTask_Upload | 407 | L2 | `bbdc.dat` -> 0x00423A50. |
| 0x00423A50 | CUMSTask_UploadTus | 361 | L2 | Holds mutex DAT_00A29E2C (shared with downloads). 3 tries; each hands +0x90/+0x98 to the work manager (0x00428180 -> mgr+0xD8/+0xDC, strategy 8) and waits up to 300 x Sleep(10) (1100 with LobbyFixes) for mgr+4 = 8 (ok) or 0xB (error). No success -> error bit. |
| 0x0042EDD0 | StrategyUploadTUS_Tick | 530 | L2 | Checksums mgr+0xD8 (the POINTER given above, not the live blob) and RC4s a copy for every try. So a private buffer works and must not change while the job runs. |
| 0x0041A9E0 | AASTEAM_CAsyncTaskThread_ThreadProc | 289 | L2 | After task vt[0]: +0x1D = 0, then +0x1C = 1 (both under the task CS). |
| 0x004A8190 | MatchCtx_PostMatchTick | 1379 | L1 | State 7 (0x004A8635): entry calls UploadOwnProfile (call 0x004A864D), ctx+0x10 = 3000; each later frame `dec [esi+10h]`, poll (call **0x004A868A**, `E8 A1 06 01 00`), != -100 or ctx+0x10 < 0 -> state 8. The answer is otherwise ignored. Kinds 2 and 5 skip to 8. Second caller 0x0054C6E0. Jump table 0x004A86F4 (no entry inside the patched call). |
| 0x004AF1A0 | NetTask_Ranked | 2647 | L1 | State 0x37 (first match of a ranked pairing only; rematches go 0x3C -> 0x39): Profile_ApplyDisconnectPenalty, UploadOwnProfile (ret 0x004AF754), poll (0x004AF785) until != -100; its timeout tests +0x20 instead of +0x14 so it never fires. |
| 0x004A0DC0 | Profile_ApplyDisconnectPenalty | 22 | L2 | fastcall(blob): +0xC0 -= catalog+0x20008C. |
| 0x004A1CA0 | ProfileAddRankedResult | 293 | L2 | Matches++ vs opponent; win: wins++, streaks, rank up; loss: streaks 0, rank down (0x004BE320) or 0x004BE280; **+0xC0 += catalog+0x200088**, clamped to [catalog+0x200094, catalog+0x200090]; +0x14 bit0 = (+0xC0 < 0); win adds ranked score. |
| 0x004A9DB0 | Battle_RecordMatchResult | 20 | L1 | Caller 0x00568E90 (battle scene leave) -> 0x004A9DE0. The result is in the live blob BEFORE the Winner scene uploads it. |
| 0x004A2740 | Profile_SealWithSaveTime | 133 | L2 | thiscall(blob): +0x08 = 0x10001, +0x0C/+0x10 = save time (8 bytes), seal. |
| 0x00407940 | UploadIdBlock_Init | 45 | L2 | thiscall(block), returns block. |
| 0x0049A470 | NetData_CopyOwnId | 24 | L2 | thiscall(netMgr, block), ret 4. |
| 0x0044F350 | GameWindow_HandleMessage | 160 | L2 | WM_CLOSE (0x10) -> DestroyWindow, WM_DESTROY -> PostQuitMessage. The mod's PassMsgToImGui hook (0x0044F359) can answer "handled" (1) first. |

## Design (as implemented)

1. **Snapshot.** Every UploadOwnProfile call (after the upload guard) seals the live blob as the
   game does and copies it to `g_next` (gen++). The reason comes from the return address
   (0x004A8652 post-match, 0x004AF754 ranked 0x37, 0x004AB30B / 0x004B0441 menu tasks, the mod's
   DLL = network-entry sync).
2. **Scheduler** (game thread: every poll call and `MatchState::OnUpdate`). When nothing of ours
   is on the worker and the newest snapshot was never tried, it is copied into `g_sending` (never
   written while in flight) and submitted the game's way (0x00407940, 0x0049A470,
   Transfer_SubmitUpload with user = charSelect+0x25F0). In flight = worker+0x90 == g_sending and
   +0x94 == 0; finished = +0x1D == 0 and +0x1C == 1, failed = +0xC0 bit0. If another request
   replaced ours before a tick saw it finish, a tus/write confirmed since the submit decides.
3. **Poll** answers -100 while the newest snapshot is in flight or queued, 0 once confirmed (or
   with the TUS latch set, as vanilla), 100 when its latest job failed. Synchronous callers keep
   their own behaviour (0x37 proceeds on 100 exactly like vanilla does after a failed upload).
4. **Post-match gate** (call 0x004A868A only): the real answer for `ResultUploadGraceFrames`
   (150) frames, then 0 while the job continues - **only once the snapshot is on disk**
   (otherwise it keeps waiting like vanilla). `AsyncResultUpload=0` keeps waiting for the real
   answer (the snapshot / poll / persistence stay, the vanilla poll cannot work with a private
   buffer: it would answer 0 at once).
5. **Persistence.** Post-match, 0x37 and mod snapshots, and every snapshot after them until one is
   confirmed, are written by a background thread to `BBCF_IM\ProfileBackup\pending_<id>.dat`
   (header + SHA-512 + RC4 with the backup's account key; temp + MoveFileEx write-through) and the
   serial to `HKCU\Software\BBCF_IM\ProfileBackup\pending_<id>_<install hash>` (+ `pendingRanked_`).
   Never from a profile that is not the real one (ProfileSync::OwnProfileIsReal). On a confirm: the
   backup is written from the exact snapshot, then pending is deleted (registry first).
6. **Retries.** Each job keeps the game's 3 tries. Between failed jobs 20/40/80/160 s, then 300 s;
   back to 2 s (and the start of the ladder) as soon as any other tus/read or write succeeds;
   status 3 -> a re-login is requested and the retry goes 2 s after it lands. Background retries
   only with saving on, a real profile and in network mode (game mode 15, or a profile-server
   answer in the last minute); at most 12 per hour (then only new matches, network entry, quit).
   A failed forced sign-in is retried at 30 / 60 / 120 s inside the 6-per-10-min budget
   (NetworkStallDiagnostics). No job is submitted while a D-Code slot is held for a re-login, nor
   until its re-fetch is back on the worker (2 s at most after the release): the held slot stays
   "pending" only while the worker carries its own request (UMS_PollRequest answers 0 for any
   other handle, so DCodeFetchTick would wipe the card, state 6). There is no token race to
   avoid: every tus/read and tus/write goes through the one CUMSTask worker (busy flag +0x1D,
   mutex DAT_00A29E2C) and the one TUS strategy slot (work manager +0xE4), and WebApi_Submit
   0x00434750 builds the envelope (0x00432730) from the current token when the request is sent.
   Only user/login runs beside them (strategy slot +0xE0); DefendReloginSession covers that.
   Test switch: `BBCF_IM\test_dcode_upload_race.flag`.
7. **Recovery at network entry** (ProfileSync fetch branch). D = download, B = backup before this
   download, P = pending: D at least as new as P and D lacks nothing of P -> landed, deleted.
   P newer, P lacks nothing of D and D == B -> P into the profile (game validator 0x004A1DD0),
   uploaded as a new snapshot, "Sent N result(s)" once confirmed. Otherwise -> server copy kept,
   P moved to `ProfileBackup\unsent\`, logged, one notice. A wiped/rolled-back download that asks
   the rollback question leaves P for the next entry.
8. **Quit.** WM_CLOSE (Alt+F4, X, SC_CLOSE) while a snapshot is unconfirmed is held up to 10 s
   ("Saving your last results... [Quit anyway]"), with one immediate retry; it closes as soon as
   the job is confirmed. The main-menu Exit is not covered: it does not go through WM_CLOSE (not
   mapped); the pending file covers that path.

## Anti-exploit analysis

What a ranked result costs and when (decompile): the first match of a ranked pairing runs task 5
state 0x37, which charges `+0xC0 -= NetSetsudanAddPt` (0x004A0DC0) and uploads synchronously
before the battle; every recorded ranked result gives `catalog+0x200088` back
(0x004A1CA0). A rematch (0x3C -> 0x39) is NOT charged again. Results are written into the live
blob at battle leave (0x004A9DB0) and only reach the server through the next full upload.

| Player does, right after a loss | Vanilla | With this module |
|---|---|---|
| Kills the game / pulls the network while the result uploads | First match: server keeps the 0x37 charge, loss gone. Rematch: server keeps the previous result, loss gone, **no** charge. | The snapshot is on disk before the window can open without the server. Next network entry: D == B, P grows from D -> P is uploaded, the loss lands. |
| Waits on the Rematch screen, then Exit / quits | Upload finished or failed before the window opened; a failed one is lost when leaving network mode or quitting. | Same snapshot is retried in the background, held on quit up to 10 s, and sent at the next entry. |
| "Quit anyway" | n/a | Only skips the wait; P stays on disk and goes up next time. |
| Deletes pending_<id>.dat (or replaces it with an older copy) | n/a | Registry serial says it existed: if it held a ranked result (0x37 or ranked matches grew) one disconnect is charged at the next entry (0x004A0DC0, the game's own charge), then uploaded. |
| Deletes both the file and the registry value | n/a | Same as vanilla killing the game (the server keeps what it had). |
| Plays without the mod / on another PC before coming back | n/a | Diverged: server copy kept, P moved to `unsent` (honest two-PC players are not charged). Equivalent to vanilla. |
| Edits the pending file | n/a | The SHA-512 / account-key RC4 / checksum only stop casual edits: the key comes from a fixed salt + the SteamID and the hash is not keyed, so anyone who reads the mod can re-seal an edited file (it then also has to pass the game's own validator). What actually holds: P must only GROW from the download (FindDrops(D -> P) empty), so a file with fewer ranked losses than the server is refused, and the registry serial says a pending file existed, so removing or replacing it counts as a deletion (row above). |

- No user-facing choice can discard a result: the quit prompt only has "Quit anyway" (keeps P),
  recovery asks nothing, the rollback question is untouched (and leaves P alone).
- Only the game's own sealed in-memory profile is ever sent (snapshots are copies taken by
  UploadOwnProfile; P is the game's sealed blob, checked by the game's validator before it goes
  back into the profile and resealed by the normal upload).
- Newest only: one job at a time, always the newest gen; an older gen is never submitted after a
  newer one. With a healthy server: one upload per snapshot, the same count as vanilla.
- Nothing reaches the opponent: no packets, no change to the battle, rollback or rematch
  handshake timing beyond the window opening earlier on a slow server for this player only.

Why ranked search is not blocked until the previous result lands: the next ranked first match
runs 0x37, whose synchronous upload is the full blob - it carries the pending result along with
the charge; and between matches every snapshot is cumulative.

## Open questions

| Question | How to settle it |
|---|---|
| Main-menu Exit path (not WM_CLOSE) | Map the title/main menu exit; hold it like WM_CLOSE. |
| Does game mode stay 15 in every network menu? | Log `*pGameMode` in the lobby; the retry gate also accepts any profile-server answer in the last minute. |
| 0x0054C6E0 (second caller of MatchCtx_PostMatchTick) | Name it; the gate applies there too (same call site). |
