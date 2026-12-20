# Desync checker: checksum production, compare, overlay

How BBCF (Steam build 11073075) decides that two online peers have desynchronised, what memory
goes into the checksum, and why "DESYNC DETECTED" shows. Mapped 2026-12-06, static only
(decompile archive + disassembly of the archived BBCF.exe with capstone; every convention below
was read in the assembly, nothing was run in game).

Companions, not repeated here: [Lobby_E_ConnectionNetcode.md](Lobby_E_ConnectionNetcode.md)
section 6 (channel 4 transport, F11, suspected bug 2 "channel 4 trusts any sender") and
[OnlineRematch.md](OnlineRematch.md) "Rollback analysis" (what the rollback store saves, the
online frame function). `src/Game/DesyncDiagnostics.cpp` already reads the checker log.

## Summary

- **Who has a checker.** `RollbackMgr_StartSession` 0x00783750 creates one (0x220 bytes) for
  players only, with the first REMOTE player's SteamID and interval 90 (`push 5Ah`).
  Spectators (`StartSpectating` 0x00783940) have none.
- **What is hashed.** Six objects are registered in the rollback store's "hashed" list (list A,
  `RollbackStore_AddHashed` 0x00785900) by `Online_RegisterRollbackState` 0x004E5A60. Four of them
  produce data: the object manager (9 scene dwords, the first 0x68 bytes of the match state,
  both CCharBase, every live entity), the camera/screen manager (0x154 bytes), the synced MT19937
  generator (0x9CC bytes) and the BG manager (4 bytes). Each chunk is **copied** into a 2 MB
  per-slot stream, the copy is "fixed up" (pointers turned into entity ids, volatile ranges
  zeroed), and the whole stream is summed with a Fletcher-32 variant (0x00787240).
- **When.** Only on save calls where the game frame `mgr+0xF4` is a multiple of 90
  (`RollbackMgr_IsChecksumFrame` 0x00783470). GGPO saves every simulated frame, so a checkpoint
  frame is hashed when first simulated (possibly from predicted inputs) and **re-hashed on every
  rollback that re-simulates it**; each re-hash overwrites the checker slot and clears its
  confirmed/sent/compared flags (`DesyncChecker_RecordLocal` 0x00783A80).
- **Confirmed before sent.** A slot is sent only after GGPO's confirmed-frame event (0xB) reaches
  it (`DesyncChecker_ConfirmUpTo` 0x00783B70), and that event is raised in `DoPoll` after
  `Sync_CheckSimulation` has applied every rollback the received inputs require. With identical
  frame numbering a sent checksum therefore always comes from final inputs (proof in
  [Confirmation vs rollback](#confirmation-vs-rollback)). Open question 1: the slot frame is the
  game's own counter, the confirmed frame is GGPO's. They are compared directly.
- **Overlay.** `mgr+8 checker +0x210` counts mismatches **in a row** (one matching compare resets
  it). At 2 or more `NetOverlay_Draw` 0x004E5340 prints "DESYNC DETECTED" at (500, 360+y). Above
  5, `GGPO_PeerDisconnected` 0x007836A0 reports the session broken (network error).
- **Offline.** The store exists only after 0x004E5A60, which the game runs only online. The mod's
  `SnapshotApparatus::EnsureNetInit` already forces it in training, and then every
  `save_game_state` call hashes, because the static manager's frame `+0xF4` stays 0 (0 % 90 == 0).
  A mod can therefore produce the same stream in training (see
  [Producing the stream offline](#producing-the-stream-offline)).
- **Burst into a blue-beat combo: most likely a false positive.** The hit-combo update
  `Hit_ApplyComboState` 0x005C17F0 sets bit 0x80000 in the defender's `+0x260` flags. It does
  this only when the attacker is "BurstObj", the defender's hit count is 1, and **the burster is
  the local human side** (`Engine_IsLocalHumanSide` 0x0047F150, instruction at 0x005C1FEF). The
  bit stays set until the combo ends (`Combo_End` 0x005CA3C0 clears it at 0x005CA4D2), on the
  burster's machine only. `+0x260` is hashed, and the checksum fix-up masks only bit 0x80 of it
  (0x0055D0D9). That bit 0x80 is the other local-only bit set four instructions later, at
  0x005C2047. Every checkpoint that falls inside the burst combo therefore mismatches. Two
  checkpoints in a row (a combo that continues more than about 1.5 to 3 s after the burst hit)
  show the overlay. Details and the other candidates are in
  [Why a burst into blue beat shows DESYNC DETECTED](#why-a-burst-into-blue-beat-shows-desync-detected).
- **Verified in-game 2026-12-06** (mod's `DesyncDiagnostics` logs, local Versus against a Replay AI
  bot on P2): `P1 burst (CmnActBurstBegin); P2 hit count 0`, then 0.18 s later `P2 burst-hit flag
  SET` (game frame 806), `cleared` at frame 852 when that combo ended. The flag is **never set in
  Training (engine mode `+0x108` == 6) or mode 11**: `Engine_IsLocalHumanSide` with `checkMission`
  returns 0 there (`FUN_006CC520` / `FUN_006CC4A0`), so a Training test cannot show it - Versus,
  Arcade and online can.
- **Fixed in the mod (setting `FixBurstDesync`, on by default, `src/Game/DesyncChecksumFix.cpp`):**
  0x0055D0E1 `FF` -> `F7` (mask `0xFFF7FF7F`), byte-checked against the whole instruction. Checked
  from the code before applying: (1) the fix-up runs only from the checksum producer
  `ObjMgr_HashChecksum` 0x0055DA00, on the copy `RollbackStore_HashChunk` returns (characters
  0x0055DC72, entities 0x0055DCE5), never on a live object; (2) the checksum stream is write-only -
  `Ggpo_LoadStateCb` restores from the main snapshot (list B load methods) and only re-selects the
  stream slot (`ChecksumStream_SelectSlot`, indices and frame only); (3) bit 0x80000 of `+0x260` has
  exactly one setter (0x005C1FEF) and one clearer (0x005CA4D2) in .text and no immediate test;
  (4) the checksum is compared only by the desync checker (GGPO only logs it). So it changes no game
  state; with a vanilla peer it removes the mismatch when the mod user bursts (the vanilla machine
  never sets the bit for a remote burster: `Engine_IsLocalHumanSide` requires the side's pad to be
  the local one) and leaves a vanilla burster's mismatch as it was. It could only add a mismatch if
  both machines set the bit, which would mean no mismatch today - contradicted by the report.
  Online confirmation still pending.
  **Applied mod against mod only (2026-12-13).** Against a vanilla peer it would remove the
  mismatch only for the mod user's bursts while a vanilla burster keeps it: an edge for using the
  mod. The mod now applies it only in an online match where the opponent's acknowledge advertises
  the `BDSF` feature tag, ModFeature_BurstDesyncFix (DesyncChecksumFix::BothSidesHaveFix); everywhere else the checksum is
  vanilla.

## Functions

### Checker object (0x220 bytes)

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00783A00 | DesyncChecker_ctor | 122 | L2 | thiscall(this, peerIdLo, peerIdHi, interval), ret 0Ch. `+0x190 = 0`, memset(`+0x194`, 0, 0x78), `+0x218/+0x21C` = peer SteamID, `+0x210 = 0`, `+0x20C = interval`, memset(`+0x190`, 0, 0x7C), memset(this, 0, 0xC8) (local slots), memset(`+0xC8`, 0, 0xC8) (remote slots). Returns this. Only caller: `RollbackMgr_StartSession` 0x00783802 with interval 0x5A. |
| 0x00783A80 | DesyncChecker_RecordLocal | 66 | L2 | thiscall(this, frame, checksum), ret 8. Slot `i = (frame / [this+0x20C]) % 10` (two signed idiv). Writes local slot `this + i*0x14` = {frame, checksum, confirmed 0, sent 0, compared 0}. So a re-save of a checkpoint frame (rollback re-simulation) overwrites the checksum and clears all three flags. Only caller: `Ggpo_SaveStateCb` 0x007843A9. |
| 0x00783AD0 | DesyncChecker_Compare | 149 | L2 | fastcall(this), ret. For each of the 10 slots: if local `confirmed (+8) != 0`, local `compared (+0x10) == 0` and `local.frame == remote.frame` (`+0xC8 + i*0x14`): equal checksums -> `+0x210 = 0`; different -> if `+0x190 < 10` append {frame, local, remote} to `+0x194 + n*0xC` and `+0x190++`, then `+0x210++`; in both cases local `compared = 1`. Remote flags are not read. Only caller: `Ggpo_SaveStateCb` 0x007843B0, so compares run **only during a checkpoint save** (any slot that is ready, not only the frame being saved). |
| 0x00783B70 | DesyncChecker_ConfirmUpTo | 210 | L2 | thiscall(this, confirmedFrame), ret 4. Unrolled over 10 local slots: `if (slot.frame > 0 && slot.frame <= confirmedFrame) slot.confirmed = 1`. Frame 0 is never confirmed. Only caller: `Ggpo_OnEventCb` event 0xB (0x007841EE). |
| 0x00783C50 | DesyncChecker_ReceiveAll | 265 | L2 | fastcall(this), ret. Loop `ISteamNetworking::IsP2PPacketAvailable(&size, ch 4)` / `ReadP2PPacket(buf[0x40], 0x40, &size, &sender, ch 4)` through `SteamInternal_ContextInit(0x9D3210)+0x20`. **Sender and size are not checked.** Remote slot `i = (buf.frame / [+0x20C]) % 10`; copies the 5 received dwords to `+0xC8 + i*0x14`, then forces `+0xD0 = 1, +0xD4 = 0, +0xD8 = 0` of that slot. Caller: `RollbackMgr_Idle` 0x00783454. |
| 0x00783D60 | DesyncChecker_SendPending | 102 | L2 | fastcall(this), ret. For each local slot with `confirmed != 0 && sent == 0`: `SendP2PPacket(peer [+0x218/+0x21C], &slot, 0x14, k_EP2PSendReliable 2, ch 4)`; on true `sent = 1`. The packet is the raw 20-byte slot (its flag words are junk to the receiver). Caller: `RollbackMgr_Idle` 0x0078344C. |

### Rollback session manager (static 0x00A5BD08, pointer 0x0182A920): checker-related members

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00783430 | RollbackMgr_Idle | 59 | L2 | thiscall(mgr, timeout), ret 4. Session `[mgr]` null -> return 1. If checker `[mgr+8]`: `DesyncChecker_SendPending` then `DesyncChecker_ReceiveAll`. Then `ggpo_idle(session, timeout)` (cdecl 0x0077C700). Callers 0x0044F790, `OnlineBattle_Tick` 0x004E5643 (timeout 0, once per displayed frame, before the frame loop). |
| 0x00783470 | RollbackMgr_IsChecksumFrame | 22 | L2 | fastcall(mgr) -> eax 1 when `[mgr+0xF4] % 90 == 0` (signed idiv by literal 0x5A, not by the checker's `+0x20C`), else 0. Called twice by `Ggpo_SaveStateCb`. |
| 0x00783490 | RollbackMgr_InRollback | 20 | L2 | fastcall(mgr) -> al = session && `mgr+0x114`. |
| 0x007834B0 | RollbackMgr_IsRunning | 7 | L2 | fastcall(mgr) -> al = `mgr+0x110`. |
| 0x007833A0 | RollbackMgr_GetState | 4 | L2 | fastcall(mgr) -> `mgr+0x28` (the 0xEC-byte state block; the save/load/event callbacks index it, offsets below are given from mgr). |
| 0x007833B0 | RollbackMgr_GetPingStats | 24 | L2 | fastcall(mgr): session and listener `[mgr+4]` non-null -> `listener->vt[0x18]() + 0xC`, else 0. The overlay prints the word there as "%d MS". |
| 0x007833D0 | RollbackMgr_FramesToRun | 48 | L1 | fastcall(mgr) -> frames to simulate this tick. Spectator (`+0x111`) more than 60 frames behind the confirmed frame `+0x10C` sets `+0x115` and runs 2. Caller `OnlineBattle_Tick` 0x004E564D. |
| 0x007834C0 | RollbackMgr_AdvanceFrame | 139 | L2 | thiscall(mgr, frame), ret 4. Asserts frame >= 0 ("Negative framenumber error.", RollbackSessionManager.cpp:0x18A, non-fatal log 0x007871C0). **`mgr+0xF4 = frame`**; listener vt+4(frame, `mgr+0x114`); `ggpo_advance_frame(session)` (0x0077C6A0: GGPO saves the new frame here -> `Ggpo_SaveStateCb`); local handle = first player entry (`mgr+0x2C`, stride 0x18) with type 1 -> `+0x30`, else -1; listener vt+0x14(session, handle). Returns the advance result. Only caller `Online_BattleFrame` 0x004E6690, with frame = sum over rounds 0..current of `[FUN_0069D2E0()+0x490+i*0xA0]` (open question 1). |
| 0x00783550 | RollbackMgr_Close | 84 | L2 | fastcall(mgr). `ggpo_close_session`, `[mgr]=0`; listener vt[0](1) (deleting dtor), `[mgr+4]=0`; checker freed with plain `operator delete` (dtor is `Stub_Nop`), `[mgr+8]=0`; tail-jumps `RollbackMgr_Reset`. |
| 0x007835B0 | RollbackMgr_Reset | 150 | L2 | fastcall(mgr). Zeroes `+0/+4/+8`, the callbacks copy `+0xC..+0x24`, the state block `+0x28..+0x113` (0xEC bytes, so `+0xF4` frame = 0), word `+0x114`, `+0x118`, byte `+0x11C`, `+0x120`. Called by the static ctor 0x00783360 and by Close. |
| 0x00783650 | RollbackMgr_SetPlayerState | 66 | L2 | thiscall(state = mgr+0x28, handle, connState), ret 8. Finds the entry with `mgr+0x30+i*0x18 == handle` (count `mgr+0xEC`): `+0xC = connState`, `+0x10 = 0` (i.e. `mgr+0x34/+0x38` of that entry). |
| 0x00783E10 | RollbackMgr_SetPlayerInterrupted | 72 | L2 | thiscall(state, handle, nowMs, timeoutMs), ret 0Ch. Entry `+0x18 = nowMs` (timeGetTime, read in event 7), `+0x14 = timeoutMs`, `+0xC = 4`. Wall clock, but only in the player table, which is not hashed or saved. |
| 0x00783E60 | RollbackMgr_SetSyncProgress | 68 | L2 | thiscall(state, handle, percent), ret 8. Entry `+0x10 = percent`. |
| 0x007836A0 | GGPO_PeerDisconnected | 46 | L2 | fastcall(mgr) -> eax. 0 without a session; else 1 when `mgr+0x112` (disconnected / host inputs lost) or checker `+0x210 >= 6`. Callers: network tasks 0x004ABA50, 0x004ACED0, 0x004AF1A0 (Lobby_B). |
| 0x007836D0 | RollbackMgr_TimesyncSkipFrame | 86 | L2 | fastcall(mgr) -> al. When `mgr+0x118` (frames ahead, added by TIMESYNC) > 0, `mgr+0x11C` set and `mgr+0xF4 % 10 == 0`: `+0x118--`, `+0x11C = 0`, return 1 (skip a frame); otherwise `+0x11C = 1`, return 0. |
| 0x00783730 | RollbackMgr_DesyncOverlayActive | 28 | L2 | fastcall(mgr) -> al = session && checker && checker `+0x210 >= 2`. Only caller `NetOverlay_Draw` 0x004E5470. |
| 0x00783750 | RollbackMgr_StartSession | 496 | L1 | thiscall, ret 30h (Lobby_E). Checker part: first player entry (stride 0x40) with type 1 (remote) -> SteamID at entry `+0x38/+0x3C` (0 if none); `new(0x220)` + `DesyncChecker_ctor(id, 90)` -> `[mgr+8]`; listener `new(0x6E8)` (0x00783000) -> `[mgr+4]`; copies the 7 callbacks to `mgr+0xC`. |
| 0x007843D0 | RollbackMgr_BindGlobals | 226 | L1 | cdecl(mgr, store, std::function advance). `[0x0182A920] = mgr`, `[0x0182A924] = store`, std::function at 0x0182A930/0x0182A940 (= `Online_BattleFrame`). Caller 0x004E5740. Without it the save/load callbacks dereference null. |

### GGPO callbacks (filled by RollbackMgr_FillCallbacks 0x00783DD0)

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00783DD0 | RollbackMgr_FillCallbacks | 56 | L2 | cdecl(cb), ret. `cb+0` begin_game 0x00668190, **`+4` save 0x007842B0 (instruction `C7 40 04 B0 42 78 00` at 0x00783DEA, imm32 at 0x00783DED)**, `+8` load 0x00783F20, `+0xC` log 0x00668190, `+0x10` free 0x00783F00, `+0x14` advance 0x00783EB0, `+0x18` on_event 0x00783FA0. |
| 0x007842B0 | Ggpo_SaveStateCb | 281 | L2 | cdecl(unsigned char** buf, int* len, int* checksum, int ggpoFrame), returns al=1. **ggpoFrame (4th arg) is ignored.** `st = mgr+0x28`; `frame = mgr+0xF4`; `isCk = RollbackMgr_IsChecksumFrame` (twice); store `+0x178` vt 0x007870B0; `RollbackStore_BeginSave(store, frame, isCk)`; `RollbackStore_HashAndSave(store)`; `*buf = main slot +4` (`[store+0x170]` slot `[+0x2D0]*0x48`); `*len = Snapshot_GetCurrentLen`; `*checksum = stream slot +0xC` (`[store+0x174]` slot `[+0xF4]*0x18`), also `mgr+0xF8`. If isCk: `mgr+0x100 = frame`, `+0x104 = checksum`, `+0x108 = mgr+0xFC` (max rollback since the last checkpoint), `mgr+0xFC = 0`; if checker: `DesyncChecker_RecordLocal(frame, *checksum)` then `DesyncChecker_Compare`. Finally `RollbackStore_EndSave`. |
| 0x00783F20 | Ggpo_LoadStateCb | 121 | L2 | cdecl(buf, len), returns 1. `RollbackStore_Load(store, buf)`; **`mgr+0xF4 = main slot +0`** (the frame stored by `Snapshot_BeginSlot`); listener vt+4(`mgr+0xF4`, InRollback); `RollbackStore_EndSave`. |
| 0x00783F00 | Ggpo_FreeBufferCb | 29 | L2 | cdecl(buf). `RollbackStore_SelectSlotByBuffer(store, buf)` then tail-jump `RollbackStore_FreeSlot(store)`. GGPO frees a ring position right before re-saving into it, which is what rewinds the stream slot's write cursor. |
| 0x00783EB0 | Ggpo_AdvanceFrameCb | 70 | L2 | cdecl(flags), al=1. `synchronize_input(mgr, &inputs, &disc)` (0x007839D0, thiscall ret 8), then the std::function `[0x0182A940]` vt+8 (= `Online_BattleFrame`); null -> `_Xbad_function_call`. |
| 0x00783FA0 | Ggpo_OnEventCb | 714 | L2 | cdecl(GGPOEvent* ev), al=1. Jump table 0x0078426C (14 codes). 0 connected (`SetPlayerState(h,1)`), 1 synchronizing (`SetSyncProgress(h, count*100/total)`), 2 synchronized (100), 3 running (`mgr+0x110 = 1`), 4 disconnected (state 3, `mgr+0x112 = 1`), 5 spectator disconnected (state 3), 6 timesync (`mgr+0x118 += framesAhead`), 7 interrupted (`SetPlayerInterrupted(h, timeGetTime(), timeout)`), 8 resumed (state 2), **9 rollback begin**: `mgr+0xFC = max(mgr+0xFC, arg)`, `mgr+0x114 = 1`, `RollbackStore_SetRollbackFlag(1)`; **0xA rollback end**: `mgr+0x114 = 0`, flag 0; **0xB confirmed frame**: `mgr+0x10C = arg`, `DesyncChecker_ConfirmUpTo(arg)`; 0xC input notification: listener vt+8 if `mgr+0xF4 > mgr+0x10C` and not in rollback, else vt+0xC; 0xD host inputs lost (`mgr+0x112 = 1`). Listener vt+0x10 gets most codes. |

### Rollback store (static 0x00A12718, pointer 0x0182A924)

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x004E56F0 | OnlineBattle_InitNetplay | 68 | L2 | fastcall(scene). Only when `Net_IsOnlineMatch` (jcc at 0x004E5701, 2 bytes) and not spectator/replay (`FUN_004A7F70`, `FUN_004A7F50` on 0x004A77E0): `Online_RegisterRollbackState`, then tail-jump 0x004E5740 (session start). Caller 0x0056BFE0. The mod NOPs 0x004E5701, 0x004E577D and 0x004E5A9C to run it offline (`SnapshotApparatus::EnsureNetInit`). |
| 0x004E5A60 | Online_RegisterRollbackState | 1239 | L2 | cdecl, ret. Net kind (`FUN_0049A340`) 1 or 2 (jcc at 0x004E5A9C). Lazily constructs the store (0x00408500, guard 0x00A128A0). Builds the sub-stores and passes them to `RollbackStore_Init` (call 0x004E5C4E): main snapshot `new(0x2E0)` (0x00786020), checksum stream `new(0x108)` (0x00784770, esi), `+0x178` `new(0x4668)` (0x00786D40, ebx), `+0x17C` deferred-event store `new(0x2188)` (0x007844C0, edi), `+0x180` `new(0x1EB8)` (0x00784B50, two std::function bound to the Eff3D manager). Registration order in [Registered objects](#registered-objects). |
| 0x007855F0 | RollbackStore_Init | 375 | L2 | thiscall(store, mainSnap, stream, s178, s17C, s180), ret 14h. `+0x170 = mainSnap` + its init 0x007864C0 (netplay arena); `+0x174 = stream`; map holder `new(4)` -> 0x00785120(0x192) (pointer -> id hash map); `ChecksumStream_Init(stream, holder)`; `+0x178/+0x17C/+0x180` + their inits; memset list A `+0x2C` and list B `+0xB0` (0x84 each); clears both job queues under their spinlocks (`+0x10`, `+0x24`); starts the 3 workers (0x00785770); `+0x184 = 0`, `+0x28 = 0`. |
| 0x00785900 | RollbackStore_AddHashed | 20 | L2 | thiscall(store, iface), ret 4. `[store+0x30 + n*4] = iface`, `+0x2C++` (list A: vt slot 0 = hash, called with no args). |
| 0x007859C0 | RollbackStore_AddSaved | 29 | L2 | thiscall(store, obj), ret 4. `[store+0xB4 + n*4] = obj`, `+0xB0++` (list B: vt slot 0 = save(0), slot 1 = load). |
| 0x00785920 | RollbackStore_AddChunkJobs | 148 | L2 | thiscall(store, obj, parts), ret 8. Under spinlock `+0x10`: pushes parts entries {obj, i, parts} into the 64-entry ring at `[store+0xC]` (index `+8`, count `+0`). |
| 0x00785860 | RollbackStore_BeginSave | 85 | L2 | thiscall(store, frame, hashEnable), ret 8. **`store+0x184 = hashEnable`**; `Snapshot_BeginSlot(main, frame)`; `ChecksumStream_Begin(stream, frame)`; `+0x178` 0x00786F20(frame); `+0x17C` 0x007845E0(frame); `+0x180` 0x00784E70(frame). |
| 0x00785B30 | RollbackStore_HashAndSave | 105 | L2 | fastcall(store). For each list A entry: `iface->vt[0]()` (thiscall, no args). This is where every chunk is appended and fixed up. Then `RollbackStore_SaveAll` (0x00785CB0), main 0x007863B0, **if `+0x184`: `ChecksumStream_Hash(stream)` (call at 0x00785B71, `E8 0A ED FF FF`)**, `+0x178` 0x00786D90, `+0x17C/+0x180` Stub_Nop. |
| 0x00785CB0 | RollbackStore_SaveAll | 139 | L1 | (OnlineRematch.md.) fastcall(store). Second queue 0x007852B0, `+0x28 = 0`, SetEvent the 3 workers (`+0x134`), list B `vt[0](0)` each, drain the job ring (0x00785BC0), WaitForMultipleObjects on `+0x140`, ResetEvent. |
| 0x007858C0 | RollbackStore_EndSave | 59 | L2 | fastcall(store). `Snapshot_NextSlot(main)`, `ChecksumStream_Next(stream)`, `+0x178/+0x17C/+0x180` advance (0x00786F50). Called by both the save and the load callback. |
| 0x00785BA0 | RollbackStore_HashChunk | 30 | L2 | thiscall(store, tag, src, len), ret 0Ch -> copy address, or 0 when `+0x184 == 0` (nothing copied). Else `ecx = [store+0x174]`, tail **`jmp ChecksumStream_Append` at 0x00785BB9 (`E9 E2 EE FF FF`)**. Callers: 0x0040C2A0, 0x0055309B, 13 sites in 0x0055DA00, 0x00565F6B. Tag is always 0x0084EC44 ("") or a zeroed local buffer; it is never stored. |
| 0x00785E00 | RollbackStore_SelectSlotByBuffer | 99 | L2 | thiscall(store, buf), ret 4. `i = Snapshot_FindSlotByBuffer(main, buf)`; sets slot i in every sub-store with isLoad=0 (main 0x00786AF0, `ChecksumStream_SelectSlot`, 0x00787040, 0x007846F0, 0x00784FB0). |
| 0x007855B0 | RollbackStore_FreeSlot | 59 | L2 | fastcall(store). Frees the current slot of each sub-store: main 0x007863D0, `ChecksumStream_FreeSlot`, 0x00786DB0, 0x00784570, 0x00784DF0. |
| 0x007857E0 | RollbackStore_Load | 121 | L2 | thiscall(store, buf), ret 4 -> length. Slot `i` by buffer, every sub-store SelectSlot(i, isLoad=1), `len = Snapshot_GetCurrentLen`, `RollbackStore_LoadAll` (0x00785520). |
| 0x00785E70 | RollbackStore_SetRollbackFlag | 61 | L2 | thiscall(store, bool), ret 4. Copies the flag to main `+0x2D4`, stream `+0x100`, and `+0xC` of the other three sub-stores. |
| 0x00786470 | Snapshot_GetCurrentLen | 19 | L2 | fastcall(main) -> `slot[+0x2D0].+0x20 + slot.+8` (slot stride 0x48). |
| 0x00786490 | Snapshot_FindSlotByBuffer | 33 | L2 | thiscall(main, buf), ret 4 -> index with `main + 4 + i*0x48 == buf`, or -1. |
| 0x00786780 | Snapshot_BeginSlot | 22 | L2 | thiscall(main, frame), ret 4. `slot[+0x2D0].+0 = frame` (what the load callback restores into `mgr+0xF4`). |
| 0x007867A0 | Snapshot_NextSlot | 22 | L2 | fastcall(main). `+0x2D0 = (+0x2D0 + 1) % 10`. |

### Checksum stream (0x108 bytes, `[store+0x174]`)

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00784770 | ChecksumStream_ctor | 80 | L2 | fastcall(this) -> this. Zeroes `+0xF0..+0x104` and the 10 slots (0xF0 bytes). |
| 0x00784910 | ChecksumStream_Init | 77 | L2 | thiscall(this, mapHolder), ret 4. `+0xF0 = mapHolder`; each slot: `+0 = new(0x200000)` (operator new thunk 0x00787469; null -> log 0x007871C0, line 0x27), cursor `+0x14 = +0`. |
| 0x007849B0 | ChecksumStream_dtor | 189 | L1 | Deletes the map holder (0x007847C0) and the 10 buffers. |
| 0x00784960 | ChecksumStream_Begin | 44 | L2 | thiscall(this, frame), ret 4. If `+0x100 == 0` (not in rollback): `+0xFC = frame`. `slot[+0xF4].+8 = frame`, `+0xF8 = frame`. **Does not rewind the cursor** (only `ChecksumStream_FreeSlot` does). |
| 0x00784AA0 | ChecksumStream_Append | 53 | L2 | thiscall(this, tag, src, len), ret 0Ch -> copy address. `s = slot[+0xF4]`; `memcpy(s.+0x14, src, len)`; `s.+0x10++`; `s.+0x14 += len`; returns the old cursor. **No bounds check against the 2 MB buffer.** Reached only from 0x00785BB9. |
| 0x00784880 | ChecksumStream_Hash | 60 | L2 | fastcall(ecx = this), ret (esi, edi saved). `s = slot[+0xF4]`; `s.+4 = s.+0x14 - s.+0`; `s.+0xC = Fletcher32_Int16(s.+0, s.+4)`; `+0x104 = max(+0x104, s.+4)`. Only caller 0x00785B71. |
| 0x00784990 | ChecksumStream_Next | 22 | L2 | fastcall(this). `+0xF4 = (+0xF4 + 1) % 10` (cmovge). |
| 0x007848C0 | ChecksumStream_FreeSlot | 65 | L2 | fastcall(this). `s = slot[+0xF4]`: len, frame, count, checksum = 0, cursor = start; if map holder: `PtrIdMap_Clear([[+0xF0]])`. |
| 0x00784A70 | ChecksumStream_SelectSlot | 47 | L2 | thiscall(this, index, isLoad), ret 8. `+0xF4 = index`; if isLoad: `+0xFC = +0xF8`, `+0xF8 = slot[index].+8`. |
| 0x00784AE0 | PtrIdMap_Clear | 98 | L1 | thiscall(map). Frees every node of the pointer -> id unordered_map, resets buckets (0x0055E570), mask 7 / max 8. |
| 0x0055E820 | PtrIdMap_Find | | L1 | thiscall(map, &outNode, &key), ret 8. FNV-1a over the 4 key bytes (also inlined in 0x0055D060). A node's value (entity id) is at `+0xC`; `outNode == map->end` means not found. |
| 0x00787240 | Fletcher32_Int16 | 120 | L2 | cdecl(const int16_t* data, uint32 lenBytes) -> eax. `n = len >> 1` (an odd last byte is ignored); `a = b = 0xFFFF`; per block of up to 360 words: `a += (int)word` (**sign-extended**), `b += a`, then `a = (a & 0xFFFF) + (a >> 16)`, same for b (arithmetic shift). Result `((b & 0xFFFF) + (b >> 16)) << 16 | ((a & 0xFFFF) + (a >> 16))` (low half may exceed 16 bits; OR'd as is). |

### Hash methods (list A vt slot 0) and fix-ups

Each hash method copies a chunk with `RollbackStore_HashChunk`, and when the copy is non-null calls a
fix-up functor `thiscall(functor, copy, [stream+0xF0] map holder), ret 8` on **the copy**. The live
object is never modified.

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0055DA00 | ObjMgr_HashChecksum | 797 | L2 | thiscall(iface = scene 0x011B6AE0 + 8), ret. Vtable 0x0094F26C. Chunks in order: dwords at scene `+0x63DA4, +0x62774, +0x62778, +0x6277C, +0x62780, +0x62DC4, +0x62DC8, +0x62DCC, +0x62DD0` (4 bytes each, no fix-up); 0x68 bytes at scene `+0x62B7C` (the match-state block `ms`, 0x0121965C, OnlineRematch.md) + `Referee_ChecksumFixup`. Then it rebuilds the pointer -> id map: for slots 0..0xFB of the entity pointer array `[scene+0x62788]`, if `ent+0x10 != 0` then `map[ent] = ent+0xC` (insert 0x00557380/0x00557410). Then the 2 CCharBase at `[scene+0x62B78] + i*0x24978` (0x24978 bytes each) + `CharBase_ChecksumFixup`. Then entity slots **2..0xFB** with `ent+0x10 != 0` (0x2248 bytes each) + `Entity_ChecksumFixup`. |
| 0x0055D060 | Entity_ChecksumFixup | 2212 | L2 | thiscall(functor 0x0094F274, copy, mapHolder), ret 8. Zeroes `+0`, `[0x3C,0x150)`, `[0x350,0x448)`, `+0x9DC`, `[0x9E0,0x1300)`, `[0x1308,0x1328)`, `[0x1358,0x1FF4)`; `+0x260 &= ~0x80`. Pointer -> id (0 when null or not in the map): `+0x1E8..+0x22C` (18 dwords), `+0x230..+0x250` (9), `+0x450..+0x474` (10), `+0x478`, `+0x47C`, `+0x734`, `+0x738`, `+0x73C`, `+0x2034`. Full byte map in [Data](#hashed-bytes-entities-and-ccharbase). |
| 0x0055D910 | CharBase_ChecksumFixup | 65 | L2 | thiscall(functor 0x0094F27C, copy, mapHolder), ret 8. `Entity_ChecksumFixup(copy, holder)`, then zeroes `[0x2294,0x516C)` (0x2ED8) and `[0x5B28,0x1E738)` (0x18C10). |
| 0x0055D960 | Referee_ChecksumFixup | 38 | L2 | thiscall(functor 0x0094F284, copy, holder), ret 8. Zeroes `+0x58..+0x67` of the match-state copy. |
| 0x00565EF0 | ScreenMgr_HashChecksum | 168 | L2 | thiscall(iface = 0x0123A9D8 + 4), ret. Vtable 0x0094F9E4 (BATTLE_CScreenManager). 0x154 bytes from 0x0123A9D8 + `ScreenMgr_ChecksumFixup`. |
| 0x00565AA0 | ScreenMgr_ChecksumFixup | 180 | L2 | thiscall(functor 0x0094F9EC, copy, holder), ret 8. Zeroes `+0, +4, +0xCC, +0xD0, +0xFC, +0x100, +0x104, +0x108`; `+8` and `+0xC` (camera target entities) pointer -> id. |
| 0x0040C220 | RandomMgr_HashChecksum | 173 | L2 | thiscall(iface = 0x00A135C4), ret. Vtable 0x0084F3B0 (AA_CRandomManager). 0x9CC bytes from `[0x00A135C8] + 0x9CC` (the **second**, synced MT19937; the first one at `+0` is neither saved nor hashed) + `RandomMgr_ChecksumFixup`. |
| 0x0040C200 | RandomMgr_ChecksumFixup | 27 | L2 | thiscall(functor 0x0084F3B8, copy, holder), ret 8. `copy+0x9C8 = 625 - copy+0x9C0` (replaces a machine-specific field with a position-independent count). |
| 0x00553030 | BGMgr_HashChecksum | 128 | L2 | thiscall(iface = 0x011AE740 + 0x14), ret. Vtable 0x0094E5C0. 4 bytes at 0x011AE75C, no fix-up. |
| 0x0040C2D0 | RandomMgr_SaveState | 132 | L2 | List B slot 0, thiscall(rng 0x00A135C0, int), ret 4. Saves the same 0x9CC bytes (`[+8]+0x9CC`) through 0x00786CA0. Load = 0x0040C0F0 (0x007869A0). So the hashed RNG bytes are rolled back. |
| 0x00566010 | ScreenMgr_SaveState | | L1 | List B slot 0. Saves the same 0x154 bytes. |
| 0x005530B0 | BGMgr_SaveState | | L1 | List B slot 0 at `+0x10`. Saves 0x82C8 bytes from 0x011AE740 (covers `+0x1C`) plus 0x2F8-byte list nodes. |
| 0x0055E210 | ObjMgrMemPool_SaveChunk | 215 | L2 | Chunk job, vtable 0x00948A5C (`BATTLE_CObjectManagerMemPoolSerializerDummy`), thiscall(this, part, parts), ret 8. Saves part `part` of the object-manager memory pool `{[[0x0123A93C]], [[0x0123A93C]+0x10]}` through `Chunk_Split` 0x00785370 + 0x00786C30. The CCharBase and entity objects live in this pool, so **they are saved byte for byte, including every range the checksum zeroes.** |

### Draw and tick

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x004E55E0 | OnlineBattle_Tick | 154 | L2 | fastcall(netObj). `RollbackMgr_Idle(0)`; `n = RollbackMgr_FramesToRun`; n x `Online_SampleLocalInput` 0x004E6000 (-> GGPO -> `Online_BattleFrame`); then `OnlineBattle_Draw` once. Caller 0x0056AFF0 (0x0056B14C). |
| 0x004E5520 | OnlineBattle_Draw | 187 | L1 | fastcall(netObj). Per displayed frame: layer/blend setup (0x0040DDE0, 0x0040C650, 0x0040C5F0, 0x0040DE60), fade draw 0x00494C60, scene draw 0x0055B520, BG draw 0x005523E0, UI holder 0x006428E0(0), 0x004B2110, then `NetOverlay_Draw`. Outside the simulated step. |
| 0x004E5340 | NetOverlay_Draw | 480 | L2 | fastcall(netObj), ret. Only for net kind 1/2. Copies the 0xEC-byte state block (`mgr+0x28`) to the stack. Prints "ROLLBACK FRAMES %d" (0x00948A64) with `mgr+0x108` at x 920.0 (0x00948B5C), y 720.0 + yOff (yOff 8.0 when `App+0xC0 == 0`). `RollbackMgr_DesyncOverlayActive` (`je` at **0x004E5477 `74 43`**) -> "DESYNC DETECTED" (string pushed at 0x004E547C) at x 500.0 (0x009478A8, loaded at 0x004E54AA), y 360.0 (0x00899660, at 0x004E548A) + yOff. Then "%d MS" from `RollbackMgr_GetPingStats` at x 750.0. Text through 0x00495260. |

### Blue-beat path (hit processing, only the parts that matter here)

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x005C17F0 | Hit_ApplyComboState | | L1 | thiscall(defender, attacker), ret 4. Caller `Hit_Process` 0x00578900. Increments `+0x5770` hitCount / `+0x5774`, combo damage `+0x5780/+0x5784`, `+0x5788`, `+0x5798`, proration `+0x578C`, `+0x579C`; starter `+0x5790` / `+0x5794` from the attacker's `+0x494`. Blue beat: `+0x5800 = 0` when hitCount <= 1, `= 1` when (`+0x5808` and hitCount >= 2) or `+0x580C`, with a 3-deep history at `+0x5A9C/+0x5AA0/+0x5AA4`. **Local-only writes: 0x005C1FEF `or [def+0x260], 80000h`** when `Engine_IsLocalHumanSide(attacker root side)` and hitCount == 1 and attacker `+0x2014` == "BurstObj" (0x0094A194); **0x005C2047 `or [def+0x260], 80h`** when local and (`+0x5800` or 0x005C2700 or 0x005C2880 or 0x0047F340). Local blue beat -> `Achievement_BlueBeat` 0x004BB520. |
| 0x005CA3C0 | Combo_End | 352 | L2 | fastcall(char) -> int. Resets the combo block (`+0x5770..+0x5818`, proration 10000, `+0x57AC = 100`), 20 strings at `+0x581C` (stride 0x20), **`+0x260 &= ~0x80000` (0x005CA4D2)**, local-gated `Achievement_BlueBeat`. Callers 0x005CA580, 0x005CF960 (hit recovery). |
| 0x0047F150 | Engine_IsLocalHumanSide | 321 | L2 | thiscall(engine, side, checkFlag, checkMission), ret 0Ch -> 1 only for the side whose controller id `engine+0x25F4+side*4` is the local one `engine+0x25F0`, the side is human (`+0x118 + side*0x710 == 1`), mode not 7/8. Online: 0 for spectators/replay (`FUN_004A7F50`); otherwise `FUN_0069DA00(id)`. **Differs between the two peers by construction.** About 60 call sites in battle code. Those checked write only StatBattleTmp counters (list B, not hashed) or deferred achievements, except 0x005C1FEF and 0x005C2047. |
| 0x004BB520 | Achievement_BlueBeat | 128 | L1 | cdecl. `FUN_00485CA0(2, 0x2A, 0)` and `(2, 0x2B, 0)`: posts into the rollback-aware deferred store `+0x17C` (0x00784670 dedups per slot, 0x007846F0 cancels entries of slots after a loaded one). Not hashed. |

## Data

### Checker (0x220 bytes, `[mgr+8]`)

| Offset | Field |
|---|---|
| +0x000 | local slots[10], 0x14 each: `+0` frame, `+4` checksum, `+8` confirmed, `+0xC` sent, `+0x10` compared |
| +0x0C8 | remote slots[10]: `+0` frame, `+4` checksum, `+8` = 1 on receive, `+0xC`/`+0x10` = 0 (sender's flag words overwritten) |
| +0x190 | logged mismatches (stops at 10) |
| +0x194 | log[10] {frame, local, remote}, 0xC each (to +0x20B) |
| +0x20C | interval (90). Slot = `(frame / interval) % 10`, so 10 slots = 900 frames of history |
| +0x210 | mismatches in a row: `++` on a different compare, `= 0` on an equal one. Overlay at >= 2, session broken at >= 6 |
| +0x214 | unused (zeroed by the ctor memset only) |
| +0x218/+0x21C | peer SteamID (first remote player) |

### Manager fields used (static 0x00A5BD08)

`+0` GGPOSession*, `+4` listener, `+8` checker, `+0xC..+0x24` callbacks copy, `+0x28` local handle,
`+0x2C + i*0x18` player entries {type, handle `+0x30`, state `+0x34`, progress `+0x38`, timeout
`+0x3C`, interrupt time `+0x40`}, `+0xEC` player count, **`+0xF4` current game frame** (written by
`RollbackMgr_AdvanceFrame` and `Ggpo_LoadStateCb`), `+0xF8` last saved checksum, `+0xFC` max rollback
depth since the last checkpoint, `+0x100/+0x104/+0x108` last checkpoint {frame, checksum, max
rollback} (the overlay's "ROLLBACK FRAMES"), **`+0x10C` last confirmed frame** (event 0xB), `+0x110`
running, `+0x111` spectator, `+0x112` disconnected, `+0x114` in rollback, `+0x115` spectator catch-up,
`+0x118` timesync frames to absorb, `+0x11C` toggle, `+0x120` input size.

### Rollback store (static 0x00A12718)

`+0` / `+8` job count / write index, `+0xC` job ring (64 x {obj, part, parts}), `+0x10` spinlock,
`+0x14..+0x24` second queue + lock, `+0x28` direction (0 save, 1 load), `+0x2C` list A count, `+0x30`
list A (hashed), `+0xB0` list B count, `+0xB4` list B (saved), `+0x134` 3 worker start events,
`+0x140` 3 done events, `+0x170` main snapshot (10 slots x 0x48, current `+0x2D0`, rollback flag
`+0x2D4`; the mod's `SnapshotManager` in GhidraDefs.h), `+0x174` checksum stream, `+0x178`,
`+0x17C` deferred events (10 x 0x358), `+0x180`, **`+0x184` hash enable** (byte).

### Checksum stream slot (0x18 bytes, 10 slots, then `+0xF0` map holder, `+0xF4` current slot, `+0xF8` frame, `+0xFC` previous frame, `+0x100` in rollback, `+0x104` max length)

`+0` buffer (2 MB), `+4` length, `+8` frame, `+0xC` checksum, `+0x10` chunk count, `+0x14` write cursor.
A checkpoint stream is: 9 x 4 + 0x68 + 2 x 0x24978 + n x 0x2248 + 0x154 + 0x9CC + 4 bytes,
n = live entities in slots 2..0xFB. That is 0x4A0CC + n x 0x2248, so **more than 203 live
entities overflow the 2 MB buffer** (no check in `ChecksumStream_Append`).

### Registered objects

`Online_RegisterRollbackState` 0x004E5A60, in call order:

| List | Call site | Object | Role |
|---|---|---|---|
| A (hashed) | 0x004E5C69 | BattleScene 0x011B6AE0 + 8 | `ObjMgr_HashChecksum` |
| A | 0x004E5C84 | 0x0123A9D8 + 4 (`FUN_00565FA0`) | `ScreenMgr_HashChecksum` |
| A | 0x004E5C9F | 0x00A77098 + 4 (`FUN_0047AC00`, GAME_CEff3DInstHndlManager) | Stub_Nop |
| A | 0x004E5CBA | 0x00A135C0 + 4 (`FUN_0040C180`, AA_CRandomManager) | `RandomMgr_HashChecksum` |
| A | 0x004E5CD5 | 0x00CF77F0 + 4 (`FUN_004A7460`, battle_stat::StatBattleTmp) | Stub_Nop |
| A | 0x004E5CF0 | 0x011AE740 + 0x14 (`FUN_00552950`, BATTLE_CBGManager) | `BGMgr_HashChecksum` |
| B (saved) | 0x004E5D00..0x004E5E55 | BattleScene, `FUN_0040B290` (0x00A12A00), 0x0123A9D8, `FUN_00408720` (AA_CCameraManager 0x00A128A4), 0x00A135C0, 0x00CF77F0, 0x011AE740+0x10, 0x00EDFFB0, `FUN_004097A0` (AA_CModelInstanceManager 0x00A1294C), `FUN_0069D2E0` (replay recorder 0x0155B470), 0x00A77098, `FUN_0074CAE0` (0x0181EAA0), 0x00EC2F98, `FUN_00494EF0` (fade 0x00CACF34), `FUN_00643B40` | slot 0 save / slot 1 load |
| chunk jobs (8 parts) | 0x004E5E72..0x004E5F20 | `FUN_004097A0`+4, `FUN_0040B290`+4, BattleScene+4 (`BattleScene_SaveChunk`, 0x83E60 bytes), 0x00EDFFA4 (`ObjMgrMemPool_SaveChunk`), `FUN_00643B40`+4, `FUN_0069D2E0`+4 | parallel copy |

**Snapshot vs checksum.** Every hashed byte is inside a saved region: the object-manager pool
(chars, entities) and the scene block are saved whole, and RNG, screen and BG save exactly what
they hash. The snapshot is a strict superset of the checksum. No field is "hashed but not
restored", so a mismatch needs one of these: (a) a write to hashed state that differs between the
peers inside the simulation, (b) a write between simulated frames that lands at different
simulated times, (c) unsaved state that feeds the simulation (the first MT19937, statics outside
the registered objects), or (d) a checker artefact.

### Hashed bytes: entities and CCharBase

Entity copy (0x2248 bytes), after `Entity_ChecksumFixup`:

| Range | Treatment |
|---|---|
| `0x0000-0x0003` | zeroed (vtable) |
| `0x0004-0x003B` | hashed |
| `0x003C-0x014F` | zeroed |
| `0x0150-0x01E7` | hashed |
| `0x01E8-0x022F, 0x0230-0x0253` | pointer -> entity id (27 dwords; 0x1E8 = root owner) |
| `0x0254-0x034F` | hashed; **0x260 bit 0x80 cleared, every other bit of 0x260 hashed** |
| `0x0350-0x0447` | zeroed (0x358, 0x360 also written 0 first) |
| `0x0448-0x044F` | hashed |
| `0x0450-0x047F` | pointer -> id (12 dwords) |
| `0x0480-0x0733` | hashed (attack data 0x4A0-0x58D) |
| `0x0734-0x073F` | pointer -> id (3 dwords) |
| `0x0740-0x09DB` | hashed (invul 0x994-0x9A4, HP 0x9D0-0x9D8) |
| `0x09DC-0x12FF` | zeroed |
| `0x1300-0x1307` | hashed |
| `0x1308-0x1327` | zeroed (script pointers 0x1320/0x1324) |
| `0x1328-0x1357` | hashed (sprite frame counters, current sprite name) |
| `0x1358-0x1FF3` | zeroed |
| `0x1FF4-0x2033` | hashed (lastAction, current_action2) |
| `0x2034-0x2037` | pointer -> id |
| `0x2038-0x2247` | hashed (set_action_override, currentAction) |

CCharBase copy (0x24978 bytes): `Entity_ChecksumFixup` on 0..0x2248, then the three ranges below.

| Range | Treatment |
|---|---|
| `0x0000-0x2247` | as the entity table |
| `0x2248-0x2293` | hashed (char_abbr, facingLeft2 0x2260, blockstun 0x2274) |
| `0x2294-0x516B` | zeroed |
| `0x516C-0x5B27` | **hashed**: hitstun 0x5170, hard landing 0x5200, default proration 0x5214, **the whole combo block 0x5770-0x583C** (hitCount, timeAfterTech 0x5778, comboDamage, proration 0x578C, starter 0x5790, comboTime 0x5794, realTimeComboTime 0x57A0, blue beat 0x5800/0x5808/0x580C, proration stack 0x581C), hit-count history 0x5A9C-0x5AA4, heat 0x5AD4, OD 0x5AE4, barrier 0x5B04 |
| `0x5B28-0x1E737` | zeroed |
| `0x1E738-0x24977` | hashed (includes both input/motion buffers 0x1E79C, rebuilt every frame from the synced inputs) |

### Confirmation vs rollback

1. GGPO saves every simulated frame: `ggpo_advance_frame` -> Sync::IncrementFrame -> save
   callback, and every re-simulated frame during `Sync_AdjustSimulation`. `Ggpo_FreeBufferCb` runs
   first for a reused ring position and rewinds the stream slot. So checkpoint frame F is hashed
   when first simulated, from whatever inputs were predicted, and again on every rollback that
   reaches F. Each time `DesyncChecker_RecordLocal` overwrites slot F and clears confirmed, sent
   and compared.
2. The only way to set `confirmed` is event 0xB. `SteamPeer2PeerBackend_DoPoll` (0x0077D280, Lobby_E)
   raises it with `total_min_confirmed` **after** `Sync_CheckSimulation`, in the same call where
   `Poll_Pump` delivered the inputs. Every input at frame <= C has therefore been received, and any
   misprediction among them has already been rolled back and re-saved, before slot frames <= C are
   confirmed. Inputs older than an already received frame cannot arrive later. So if F <= C and F
   has been simulated, slot F holds the final checksum when it is confirmed, sent and compared.
   `RollbackMgr_Idle` sends it on the next tick.
3. The proof assumes slot frames and GGPO frames are the same numbers. The slot frame is
   `mgr+0xF4`, the value `Online_BattleFrame` passes to `RollbackMgr_AdvanceFrame` (open question
   1). GGPO passes its own frame as the 4th save argument, and the game ignores it. If the game
   counter ever runs behind GGPO's frame count, a slot can be confirmed and sent from a predicted
   state. The peer would then compare against it once (its local slot is marked compared). The
   later corrected packet replaces the remote slot but is never compared, so the count is wrong
   by one until the next equal compare resets it.
4. A local slot is never compared with a remote slot from a previous 900-frame cycle (the frames
   must be equal). Frame 0 is never confirmed.

### Producing the stream offline

The stream is produced exactly when `Ggpo_SaveStateCb` runs with `[0x0182A924]` = store, the store
initialised, and `mgr+0xF4 % 90 == 0`. In a normal offline match `Online_RegisterRollbackState` does
not run (net-kind gate at 0x004E5A9C), so there is no store. After the mod's
`SnapshotApparatus::EnsureNetInit` (NOPs at 0x004E5701, 0x004E577D, 0x004E5A9C, then
`OnlineBattle_InitNetplay`), the store, lists, map holder, workers and `[0x0182A920/0x0182A924]`
exist. The manager stays reset (`+0xF4 = 0`, no session, no checker), so every
`save_game_state` the mod makes hashes, and the checksum lands in the mod's `checksum` variable.
To get a stream on demand without going through GGPO, the mod has two options:
- call `Ggpo_FreeBufferCb(buf)` for the slot it reuses (rewinds the cursor and clears the id map),
  then `Ggpo_SaveStateCb(&buf, &len, &ck, 0)`; or
- set `store+0x184 = 1` and call `RollbackStore_BeginSave(frame, 1)`, `RollbackStore_HashAndSave`,
  `RollbackStore_EndSave`. This also writes a full snapshot slot (it consumes one of the 10 ring
  slots shared with SnapshotApparatus, see `SnapshotSlotPool`).

Never call it twice on a slot without freeing it first. The cursor does not rewind and the
2 MB buffer overflows. The per-chunk layout is identical online and offline. The values differ
only where the fix-ups leave state that legitimately differs, so offline A/B runs of the same
inputs give comparable per-chunk hashes.

## Why a burst into blue beat shows DESYNC DETECTED

What the overlay needs: two consecutive checkpoints (90 frames apart) whose final checksums
differ.

**1. Local-only flag in the defender's hashed `+0x260` (proven mechanism; high confidence it fires,
medium-high that it is this report).**
- 0x005C1F76..0x005C1FEF in `Hit_ApplyComboState`: `Engine_IsLocalHumanSide(engine, [attacker->root
  (+0x1E8)]+0x30, 1, 1)`. If true, the defender's hitCount `+0x5770 == 1`, and the attacker's
  `+0x2014` equals "BurstObj" (0x0094A194, the object spawned by the burst routine 0x005B9CA0):
  `or dword ptr [defender+0x260], 80000h`.
- `Engine_IsLocalHumanSide` compares the side's controller id with the local one, so it is true on
  the burster's machine and false on the other. Nothing else in the binary sets bit 0x80000 of
  `+0x260`. Only `Combo_End` clears it (0x005CA4D2, `and ..., 0FFF7FFFFh`), when the combo ends.
  No reader of the bit was found (no `test [..+260h],80000h` / `+262h` byte test / register test
  after a `+0x260` load). It looks like a presentation or achievement marker that does nothing to
  gameplay. That makes it a **checksum-only (false) desync**.
- `+0x260` is hashed. `Entity_ChecksumFixup` masks only bit 0x80 (0x0055D0D9, `81 A7 60 02 00 00
  7F FF FF FF`). 0x80 is the other local-only bit, set at 0x005C2047 under the same kind of gate
  (local side and blue beat `+0x5800` or friends). So the developers already excluded one local
  bit of this word and missed the neighbouring one.
- Snapshot load restores `+0x260` from the same machine's snapshot. Re-simulation re-applies the
  same gate, so each peer is self-consistent, and the peers differ for exactly as long as the
  combo started by the burst lasts. A burst that ends the combo quickly spans at most one
  checkpoint (count 1, no overlay, reset at the next checkpoint). A burst followed by a continued
  combo (the blue-beat counter case) spans 2 or more checkpoints and shows "DESYNC DETECTED". Six
  checkpoints (about 9 s of combo) would end the match through `GGPO_PeerDisconnected`.
- Cheap confirmation: the hooks below give the diverging chunk (a CCharBase) and block
  (0x240..0x27F). A one-byte fix candidate is the imm32 of 0x0055D0D9 -> 0xFFF7FF7F (byte
  0x0055D0E1 `FF` -> `F7`). It changes only the checksum, not gameplay. It helps only when the
  burster runs it, because the bit is set on the burster's machine; a vanilla burster still sends
  a checksum that includes the bit. Not implemented; doc only.

**2. Game frame numbering vs GGPO frames (hypothesis, unverified).** See
[Confirmation vs rollback](#confirmation-vs-rollback) point 3. Not burst-specific, but a burst is a
long freeze and super flash. If the game counter (sum of the replay recorder's per-round counts)
stalls or lags during it, checkpoint slots could be confirmed early. Settled by hook H3.

**3. Local-gated writes elsewhere (checked, nothing hashed found).** The `Engine_IsLocalHumanSide`
branches in `Hit_Process`, `Char_EnterState` 0x005975C0, 0x005BE7A0, 0x005BEB90, 0x005BFF10,
0x005B9ED0/0x005BC4E0 (burst/OD), 0x005CF1E0 and 0x005D33B0 write only StatBattleTmp counters
(saved, list A Stub_Nop = not hashed), deferred achievements (`+0x17C`), or tutorial hooks
(0x006D0490/0x006CC520). Not exhaustive: the sites at 0x0057C8xx, 0x005A9323, 0x005C141E and
0x005C43EA were only read up to their tutorial call.

**4. Wall clock and draw path (checked, nothing found).** The only clock read in the battle,
netcode and checker range (0x4E0000-0x4F0000, 0x540000-0x5E0000, 0x780000-0x790000) is
timeGetTime in `Ggpo_OnEventCb` event 7, which goes to the player table (not hashed). The draw path
`OnlineBattle_Draw` was not traced into 0x0055B520 / 0x006428E0 for writes into the pool. The
combo-block writers (0x005C4BD0, 0x005C17F0, 0x005CA3C0/0x005CA580/0x005CA520, `Char_FrameUpdate`
0x005CC490, `Hit_Process`, 0x005717D0, 0x005707B0, 0x005C0FF0, 0x005D1370, 0x005CA6A0, 0x005C7CD0,
0x005BB890, 0x005B8EC0, 0x00594FF0) are all hit or char-update code. None is reachable from
`OnlineBattle_Draw` by direct calls, but most are reached through vtables, so this is not proof.

**5. Stray channel-4 packets (known, not burst-specific).** Lobby_E suspected bug 2.

## Diagnostic hook design

All four sites rewrite only an existing rel32 or imm32, so instruction boundaries do not change. A
scan of `tools/bbcf_disasm_ascii.txt` found no jump or call into 0x00785BB9-0x00785BBD,
0x00785B71-0x00785B75, 0x00783DEA-0x00783DF0 or 0x007843A9-0x007843AD. 0x00785BA0 itself is only
ever entered at its entry. None of these is hooked by the mod today.

| # | Site (bytes) | Redirect to | Convention to match | Records |
|---|---|---|---|---|
| H1 | 0x00785BB9 `E9 E2 EE FF FF` (jmp `ChecksumStream_Append`) | `Hook_Append` | thiscall(ecx = stream, tag, src, len), ret 0Ch, eax = copy | Before calling 0x00784AA0: `s = stream + [stream+0xF4]*0x18`; push {src, len, offset = [s+0x14]-[s+0], tag} to the current chunk list. Return the original eax. Fix-ups run after it returns, so do not hash here. |
| H2 | 0x00785B71 `E8 0A ED FF FF` (call `ChecksumStream_Hash`) | `Hook_Hash` | fastcall(ecx = stream), ret 0, keep ebx/esi/edi/ebp | Call 0x00784880, then read `s.+0` start, `+4` len, `+8` frame, `+0xC` checksum. Per chunk: our own hash of `[start+offset, +len)`. For chunks of len 0x24978 (CCharBase) or 0x2248 (entity): one hash per 0x40-byte block. Keep a ring of the last N (16) {frame, checksum, len, chunks[], blockHashes[]} keyed by frame (a re-save of the same frame replaces the entry), plus a raw copy of the last 3 streams (up to 2 MB each). Clear the chunk list. |
| H3 | 0x00783DED imm32 `B0 42 78 00` (save_game_state in `RollbackMgr_FillCallbacks`) | `Hook_SaveState` | cdecl(buf**, len*, checksum*, int ggpoFrame), ret, al = 1 | Log ggpoFrame next to `mgr+0xF4` and `mgr+0x10C`, then call 0x007842B0. Settles open question 1. Must be patched before `RollbackMgr_StartSession` copies the callbacks (install at boot). It also affects the mod's own `SnapshotApparatus` callbacks struct, which is harmless because the wrapper forwards. |
| H4 (alt. to H3) | 0x007843A9 `E8 D2 F6 FF FF` (call `DesyncChecker_RecordLocal`) | `Hook_Record` | thiscall(ecx = checker, frame, checksum), ret 8 | Every checkpoint (re)record, with the time and whether `mgr+0x114` (in rollback) is set. |

**Finding the frame that mismatched.** `DesyncDiagnostics` already reads checker `+0x190/+0x194`
({frame, local, remote}) and `+0x210`. The local slots `+0x00..+0xC7` and remote slots
`+0xC8..+0x18F` give the last 10 checkpoint frames and both checksums even past 10 logged
mismatches. On a new log entry for frame F, dump the H2 ring entry for F. When both players run
the mod, send the per-chunk and per-block hash list for F to the peer on the mod's channel-0
packet and print the first diverging (chunk, block). Map it to a field with the tables above and
`src/Game/CharData.h`. The chunk order is fixed (scene dwords, ms, char 0, char 1, entities in slot
order, screen, RNG, BG), so chunk indices line up when both sides have the same live entity set. If
they do not, the entity count already differs, and that is the answer.

**Offline.** Same hooks. They fire on every mod `save_game_state` after `EnsureNetInit` (see
[Producing the stream offline](#producing-the-stream-offline)).

## Open questions

1. **Game frame vs GGPO frame.** The slot frame is `mgr+0xF4` = the sum over rounds of
   `[FUN_0069D2E0()+0x490+i*0xA0]`, computed in `Online_BattleFrame` 0x004E6649..0x004E668A. No
   direct write to `rec+0x490+i*0xA0` or to the frame index `rec+0x64ED8` other than zeroing
   (0x0069C547, 0x0069D7E4) was found in the disassembly. The increment goes through a pointer or a
   bulk copy. The question: do these counters equal GGPO's `_framecount` at every save? If not,
   slots can be confirmed early. Settle with H3 (log ggpoFrame vs `mgr+0xF4`), or by finding the
   writer of `rec+0x490`. Blocks the proof in [Confirmation vs rollback](#confirmation-vs-rollback).
2. **Is bit 0x80000 of `+0x260` read anywhere?** No reader was found with immediate-operand
   patterns. A `shr`/`bt` style reader or a whole-word compare would be missed. If gameplay reads
   it, candidate 1 is a real desync, not a checksum-only one. Settle with an access breakpoint in
   a local match after a burst, or a full scan of `+0x260` loads.
3. **Writes into the object pool from `OnlineBattle_Draw`.** 0x0055B520, 0x005523E0, 0x006428E0 and
   0x004B2110 were not traced. A per-displayed-frame write into hashed char/entity bytes would also
   cause false or real desyncs. Settle with H2 block hashes taken before and after the draw in a
   local test, or by tracing those four functions.
4. **First MT19937 (`[0x00A135C8]+0`).** It is neither saved nor hashed. If any simulation code draws
   from it, the peers diverge after a rollback. Which callers use generator 0 vs `+0x9CC` is unmapped
   (MT_InitGenrand 0x00452940 seeds both per round from the replay header `+0x488/+0x48C`).
5. **Are "ROLLBACK FRAMES %d" and "%d MS" visible in a normal build?** They are drawn on the same
   path as "DESYNC DETECTED" with no extra gate found. Players do not report seeing them, so
   0x00495260 or the text style (`[ebp-0xAC]`, from 0x00408E90) probably hides them. Not checked.
6. **Sub-stores `+0x178` (0x4668 bytes, 0x00786D40) and `+0x180` (0x1EB8 bytes, 0x00784B50).** They
   take part in every save and load but not in the checksum. Their roles were not mapped.

