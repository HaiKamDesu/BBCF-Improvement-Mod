# Online rematch: the post-match flow, rollback and a faster rematch for two mod users

Research, 2026-11-12 (static only: decompile archive build 11073075 + `tools/bbcf_disasm_ascii.txt`
+ bytes read from the archived BBCF.exe; nothing run in-game). Companion of
[Scenes.md](Scenes.md) "After the match" (the offline version, `src/Core/OfflineMode.cpp`),
[Lobby_B_NetworkTask.md](Lobby_B_NetworkTask.md) (tasks 5 and 7),
[Lobby_E_ConnectionNetcode.md](Lobby_E_ConnectionNetcode.md) (GGPO) and
[Lobby_F_MatchmakingUI.md](Lobby_F_MatchmakingUI.md) "Online rematch".

## Summary

- **The whole battle scene is rollback state.** Online battles register objects with a rollback
  store (static at 0x00A12718) in `Online_RegisterRollbackState` 0x004E5A60. The battle scene
  0x011B6AE0 is saved and loaded as one block of **0x83E60 bytes** (0x011B6AE0..0x0123A940), split
  into 8 chunks run on 3 worker threads (`BattleScene_SaveChunk` 0x0055E160). The match state
  `ms` = 0x0121965C (= scene + 0x62B7C) is inside that block, so phase `+0x30`, sub `+0x34`,
  flags `+0`, counter `+0x48` all roll back. The intro object 0x0123A9D8 (`FUN_00565FA0`) and
  the fade manager (`FUN_00494EF0`) are registered as well. Rollback re-simulation calls the same
  frame function as a normal frame (`Online_BattleFrame` 0x004E6130, bound into the advance
  callback's `std::function` at 0x004E59E2), which runs `MatchPhase_Dispatch` (call at 0x004E6458).
  So the offline trick (write `ms+0x34` from EndScene) would be undone by the next load, or land on
  different frames on each machine: **never online.**
- **The game already lets either player skip intros and round-end poses online, deterministically.**
  `MatchIntro_SkipPressed` 0x0055EBF0 ignores the unsynced menu Start press online (it zeroes it
  when `Net_IsOnlineMatch`), but still returns 1 when either side's **synced battle input** has A,
  B, C or D just pressed (`InputSide_JustPressed(scene+0x62D8C+side*0x1C, 0x1000..0x8000)`).
  Those bits come from the GGPO-synchronized input word (`InputSide_Update` 0x005538F0: word bit
  0x10/0x20/0x40/0x80 -> just-pressed 0x1000/0x2000/0x4000/0x8000). Its callers are the intro
  (phase 0 subs 0/1), the round-end pose (phase 4 sub 3), the round result (phase 5 sub 0) and
  the story event (phase 1); none of them has an online gate.
- **Recommended design: press the button for the player, through the netcode.** Wrap the one call
  that hands the local input to GGPO (`call 0x00783370` at 0x004E60CC in `Online_SampleLocalInput`)
  and, only while the local simulation is in a skippable phase, toggle bit 0x10 (A) on alternate
  frames. Both simulations, spectators and saved replays then see an ordinary A press and run the
  game's own skip. **This cannot desync**, even if the two sides disagree about the opt-in, because
  the only thing that changes is an input, and inputs are what GGPO synchronizes. Hooking
  `MatchIntro_SkipPressed` to return 1 (design A below) would also work for the two players, but
  it breaks spectators and replays (they re-simulate without the flag) and desyncs on any
  disagreement about the flag. Not recommended.
- **After the battle there is no simulation any more** (the GGPO session is closed at battle end,
  0x004E5F40), so the post-match waits are local presentation or lobby handshakes and can be
  shortened locally: the result window's fixed 160-frame delay (`cmp [edi+28h],0A0h` at
  0x0062AF05), an optional automatic "Rematch" choice through the game's own
  `Rematch_SendChoice` 0x0049D6B0, and the online VS screen, which has no skip at all
  (`VsInput_Skip` 0x0061E5E0 returns 0 online).
- **Opt-in agreement:** reuse the 8.9.2 ack capability bits (`ModVersionInfo.caps`,
  `src/Network/Packet.h`) to know the peer can do it, and the `OnlineGameModeManager` pattern
  (exchange choices, activate at match init only when both are equal) for the per-match "both
  want it" decision. Since nothing above can desync, a lost packet only costs a cosmetic
  asymmetry.

## Functions

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0055EBF0 | MatchIntro_SkipPressed | 397 | L2 | fastcall(ms), ret, eax 0/1. Prologue `55 8B EC 51 89 4D FC E8`. Offline: returns 0 unless the input focus name is "" (0x0084EC44). Per human side (`Engine_IsSideHuman`): menu-wrapper action 5 just pressed, **zeroed when online** (`Net_IsOnlineMatch` -> 0x0055ECA0 `xor ebx,ebx`), also zeroed offline in mode 0xB or while `FUN_0069DA40` (replay capture); then `InputSide_JustPressed(BattleScene+0x62D8C+side*0x1C, 0x1000/0x2000/0x4000/0x8000)`, any -> 1. After both sides: ladder kinds 6/7 (`FUN_0047F830` / `FUN_0047F2A0`) with `ms+0x30 == 0`, or `ms & 0x400` (tutorial) with phase 1 -> 1. **Online the result depends only on synced input and `ms`: deterministic.** Call sites (all `E8 rel32`, ECX = ms): 0x0055F084 `E8 67 FB FF FF` (intro sub 0; the address is a branch target after `ret` at 0x0055F083), 0x0055F0CA `E8 21 FB FF FF` (intro sub 1), 0x00563584 `E8 67 B6 FF FF` (round result phase 5 sub 0), 0x00563C2C `E8 BF AF FF FF` (round-end pose phase 4 sub 3), 0x00564AC3 `E8 28 A1 FF FF` (event phase 1). |
| 0x005536C0 | InputSide_JustPressed | 13 | L2 | thiscall(sideInput, mask), ret 4: `[sideInput+0x14] & mask`. sideInput = BattleScene+0x62D8C + side*0x1C. |
| 0x005538F0 | InputSide_Update | 423 | L2 | fastcall(sideInput). From the 16-bit word at `+0`: digit -> direction bits (8->1, 2->4 ...), word 0x10/0x20/0x40/0x80 -> 0x1000/0x2000/0x4000/0x8000, 0x100 -> 0x10000, 0x200 -> 0x20000, 0x2000 -> 0x40000. Against the previous node's bits: newly set -> `+0x14` (just pressed), newly cleared -> `+0x18` (released). Called per side by `BattleInputWrite` / `BattleInputWrite_Alt`. |
| 0x0055A3E0 | BattleInputWrite_Alt | 897 | L1 | (Controllers.md.) Online: per side, word from the netplay/replay record (`FUN_0069DA80` on 0x0069D2E0), zeroed when `rec+0x64ED8 == 0`; then `InputSide_Update`. Runs inside `Online_BattleFrame`. |
| 0x004E6000 | Online_SampleLocalInput | 289 | L2 | (Controllers.md.) Local word = `BattleWrapper_PackBattleWord(GetBattleWrapperForActiveId(side))` for the local side (`NetMgr_GetLocalSide` 0x0049A340 == side+1), default 5; forced to 5 when `FUN_0069A980() != 0` (cmovne at 0x004E60BD); stored at `[ebp-10h]`; **0x004E60C6 `50 B9 08 BD A5 00 E8 9F D2 29 00`** = `push eax(&word); mov ecx,0A5BD08h; call 0x00783370`. On success: `synchronize_input` (0x007839D0) then `Online_BattleFrame`. |
| 0x00783370 | RollbackMgr_AddLocalInput | 41 | L2 | thiscall(mgr 0x00A5BD08, int* word), ret 4. `mgr+0x28` local handle; -1 -> 0; else `ggpo_add_local_input(session, handle, word, mgr+0x120 size)`. Single caller 0x004E60CC. |
| 0x004E6130 | Online_BattleFrame | 1408 | L1 | thiscall(netObj, inputs). One online battle frame: input write (`BattleInputWrite_Alt`), objects, hit checks, `MatchPhase_Dispatch` (0x004E6458), replay record (`FUN_0069DE20`), `RollbackMgr_AdvanceFrame` 0x007834C0. Called from `Online_SampleLocalInput` and, via the `std::function` at 0x0182A940 (bound at 0x004E59E2 `mov [eax+4],4E6130h`), from GGPO's advance callback during rollback. |
| 0x00783DD0 | RollbackMgr_FillCallbacks | 56 | L2 | cdecl(cb). begin_game / log = 0x00668190, save_game_state 0x007842B0, load_game_state 0x00783F20, free_buffer 0x00783F00, advance_frame 0x00783EB0, on_event 0x00783FA0. |
| 0x00783EB0 | Ggpo_AdvanceFrameCb | 70 | L2 | GGPO advance callback: `synchronize_input` then the `std::function` at 0x0182A940 (= 0x004E6130). |
| 0x007842B0 | Ggpo_SaveStateCb | 281 | L1 | `RollbackStore_BeginSave` (0x00785860) + `RollbackStore_SaveAll` (0x00785B30) + checksum (0x00786470); every 90 frames records the checksum for the desync checker (0x00783A80/0x00783AD0). |
| 0x00783F20 | Ggpo_LoadStateCb | 121 | L1 | `RollbackStore_LoadAll` path 0x007857E0 -> 0x00785520, then the listener's vt+4. |
| 0x004E5A60 | Online_RegisterRollbackState | 1239 | L1 | Online only (`FUN_0049A340` 1 or 2). Builds the rollback store 0x00A12718 (`RollbackStore_Init` 0x007855F0) and registers: list A (0x00785900): BattleScene+8, 0x0123A9D8+4, `FUN_0047AC00`+4, `FUN_0040C180`+4, `FUN_004A7460`+4, `FUN_00552950`+0x14; list B (0x007859C0): BattleScene, `FUN_0040B290`, 0x0123A9D8, `FUN_00408720`, `FUN_0040C180`, `FUN_004A7460`, `FUN_00552950`+0x10, 0x00EDFFB0, `FUN_004097A0`, `FUN_0069D2E0`, `FUN_0047AC00`, `FUN_0074CAE0`, 0x00EC2F98, **`FUN_00494EF0` (fade manager)**, `FUN_00643B40`; chunked jobs (0x00785920, 8 parts each): `FUN_004097A0`+4, `FUN_0040B290`+4, **BattleScene+4**, ... |
| 0x00785CB0 | RollbackStore_SaveAll | 139 | L1 | fastcall(store). `+0x28 = 0` (save), wakes the 3 workers (events `+0x134`), list B vt slot 0 for each object, drains the job ring, waits the workers. |
| 0x00785520 | RollbackStore_LoadAll | 142 | L1 | Same with `+0x28 = 1` and list B vt slot 1. |
| 0x00785D40 | RollbackStore_Worker | 187 | L1 | Thread proc (3 created by 0x00785770): wait event, run jobs in save or load direction, signal. |
| 0x0055E160 | BattleScene_SaveChunk | 161 | L1 | Slot 0 of the vtable at BattleScene+4 (0x0094F260). base = this-4 = 0x011B6AE0, size **0x83E60**; `Chunk_Split` 0x00785370 picks part `job[1]` of `job[2]`; `RollbackStore_CopyRegion` 0x00786C30. 0x0055E210 is the static-instance twin. |
| 0x0055E090 | BattleScene_SaveLists | 201 | L1 | Slot 0 of the BattleScene vtable 0x0094F254: the two per-side input history lists (`+0x62D8C + i*0x1C`, nodes 0x14 bytes) and the 0x3F0-byte block at `[scene+0x62788]`. Slot 1 0x0055B450 = load. |
| 0x00568E90 | SCENE_CBattle_Leave | 2742 | L1 | Online branch: `scene+0x60 != 0` (aborted) -> `FUN_004AA6B0`; else win counters in netData (`+0x22CFC + side*4`, draw `+0x22D04/+0x22D08` reset), member `+0x5C` result bytes, `netTask+0x23C = winner`, `Match_MarkBattleFinished` 0x00496F20, result object {kind 0 / 4 draw, chars, slot, `+0x12C`} and `+0x110 = 0x10` (Winner), or **0x29** when `netData+0x22D40` low nibble 1 and high nibble 0x50 (lobby cabinet room). |
| 0x00496F20 | Match_MarkBattleFinished | 97 | L2 | fastcall(netMgr). My member `+0x5B = 0xD` (battle finished, rematch possible) + dirty bit; if `!Match_CanRematch`, `netServer+0xAAC = 0`. |
| 0x004A7F00 | Match_CanRematch | 79 | L1 | (Lobby_B.) In match and (endless `+0x22D08` or both win counters below the limit `+0x22D04`) and role 0/3/4. |
| 0x0062AC30 | Winner_Phase0 | 1547 | L1 | fastcall(result). Online: `MatchCtx_PostMatchTick(netTask+0x1F0)` (0x0062AD81) and, until done, `MatchCtx_ReplaySavePrompt`; while either is busy the window logic is skipped. If `Match_CanRematch`: **at `result+0x28 > 0xA0` (0x0062AF05 `81 7F 28 A0 00 00 00`)** and the window not open -> `ResultWindow_Open` 0x00626600 (item 1 disabled when role 3); ticks the window (`[result+0x7C8]` vt+0xC); finish when any decided side's label is 0x1B (Exit) or both sides decided -> close (0x006258D0), `FUN_004BFFB0(0,0x1E)`, `Fade_StartOut(0x1E)`, `result+0x60 = 1`; after the fade `result+0x10 = 7`, `+0x14 = 7` (rematch possible) or 5. Offline mode 5 has its own gate at 0x0062AFCC. |
| 0x00628760 | Result_Resolve | 1060 | L1 | Case 5 (no rematch possible): play stats, then `Match_SetStage(0xE)` (leave the match, back to the room) or `+0x110 = 0x29`. Case 7: stats; `Rematch_SomeoneWants` or `Rematch_BothAccept` -> `MatchCtx_Reset(netTask+0x1F0, kind)` (role 0/1/2 -> 1, or 2 when spectator; role 3 ranked -> 0; role 4 -> 3); otherwise `Match_SetStage(0xE)`. Never writes `+0x110` online in case 7: the network task does. |
| 0x004A8190 | MatchCtx_PostMatchTick | 1379 | L1 | thiscall(netTask+0x1F0). State machine `ctx[1]`: replay auto-save by option (`OptionData +0xBC58/+0xBC5C/+0xBC60/+0x57E74/+0xBC64` by kind), `NetSessionReady`, server/replay upload states 2-8. Non-zero while busy (*hypothesis* on the exact return contract); holds the Winner window. |
| 0x004A8720 | MatchCtx_ReplaySavePrompt | 420 | L1 | While `ctx+0x58`: action 0xB just pressed -> save replay (`ReplayAutoSaveErrorSlotFull` when full). |
| 0x0049D6B0 | Rematch_SendChoice | 148 | L2 | thiscall(netMgr `0x0049A400()`, side, value, forced), ret 0Ch. Packet 0x300010 {matchId, side, value, forced} to the match host entry (`Room_FindMatchHostEntry` 0x0049D4B0: in-match member with flag 4 and my matchId). Called by the window's confirm (0x00626B41, value = the item's value: Rematch 0, CharSelect 1, Exit 2) and the timeout (0x006266A5, `(side, 2, 1)` forced Exit). |
| 0x0049C760 | Msg30_Handler | 172 | L1 | (Lobby_B.) Host: matching matchId and side not yet decided (or forced) -> block `+0x22CEC + side*8` decided, choice, forced; reply 0x310008; dirty. Clients get the block in the 0x30088 room-state broadcast. |
| 0x004A7D20 / 0x004A7D90 / 0x004A7D60 | Rematch_SomeoneWants / Rematch_BothAccept / Rematch_Declined | | L1 | (Lobby_B.) Read the block through `+0x1C2D0/+0x1C2D1` (side 0) and `+0x1C2D8/+0x1C2D9` (side 1). |
| 0x004ACED0 | NetTask_PlayerRoom (task 7) | | L1 | States 0x55-0x5C (below). |
| 0x004AF1A0 | NetTask_Ranked (task 5) | 2647 | L1 | States 0x39-0x3C (below). |
| 0x0061E680 | VsInfo_Tick | 393 | L1 | (Menus.md.) Online: `vs[4] = netTask+0x274` (aborted) ends it. Skip only through `VsInput_Skip` (call at **0x0061E786 `E8 55 FE FF FF`**, ECX = vs, return tested); skip = `FUN_004BFFB0(0,0x1E)` + `Fade_StartOut(0x1E)`, done when fade layer 0 finishes. Otherwise done when the VS animation `vs[0]` stops (`FUN_00642450`). |
| 0x0061E5E0 | VsInput_Skip | 160 | L2 | cdecl, ret. Only when the battle loader task (priority 0x8000002) is absent or at `+0x83D4 == 3`; **returns 0 when online**; offline any human side's attack or Start just pressed. |
| 0x0047F880 | Engine_IsLadderKind5 | 76 | L1 | thiscall(engine, side): mode 1, not both human, local block `+0x124 == 5`. Blocks the round-end skip in that ladder. (`FUN_0047F830` = kind 6, `FUN_0047F2A0` = kind 7.) |

## Flow timeline after an online match

"Sim" = inside the GGPO simulation (rollback state). "Local" = presentation on one machine only.
"Net" = waits for the other side or the room host.

| # | Step | Kind | Who decides / length | Skippable today |
|---|---|---|---|---|
| 1 | Final hit -> phase 4 sub 0: finish announce, `ms+0x54` count | Sim | announce length (Scenes.md: 3.9 s; `MatchAnnounce_IsPlaying` asks the sound object) | no |
| 2 | Phase 4 sub 1/2: wait for actors (`FUN_0055C950`, max 600 f), 30 f | Sim | | no |
| 3 | Phase 4 sub 3: winner pose | Sim | until the pose ends | **yes: A/B/C/D by either player** -> sub 4 |
| 4 | Sub 4: 31 f, fade out, sub 5; `Round_Next` or phase 7 (phase 5 for some paths: round result announce, skippable after 30 f) | Sim | | phase 5 sub 0: yes |
| 5 | Battle Leave (online branch): win counters, stage 0xD, result object, `+0x110 = 0x10` (or 0x29); GGPO session closed | Local + Net (stage broadcast) | | |
| 6 | Winner: quote animation; post-match server/replay task (`MatchCtx_PostMatchTick`) | Local + Net (server) | blocks the window while busy | no |
| 7 | Result window opens at `result+0x28 > 160` frames (2.7 s) | Local | fixed delay | no |
| 8 | Each player picks Rematch / Character select (not ranked) / Exit; choice -> host -> broadcast | Net | humans; forced Exit at 1200 f (20 s) | n/a |
| 9 | Both decided (or any Exit): close + 30-frame fade; Winner done; `Result_Resolve` case 7 | Local | 0.5 s | no |
| 10 | Network task: wait opponent stage 0xD, then `Rematch_*` | Net | | |
| 11 | Player room (task 7 0x57-0x58): host `Match_SendRandomStage`, wait stage/music, `Battle_SetupOnline`, `+0x110 = 0xE`. Ranked (task 5 0x3A-0x3C): resend char select (msg 0x13), wait both, then the same | Net | 1-3 round trips | no |
| 12 | VS screen (0xE): battle loader runs during it | Local | full VS animation (`VsInput_Skip` is 0 online) | no |
| 13 | Battle init: GGPO session, 5 sync round trips each side, network task waits RUNNING (error 4 after 1200 f) | Net | | no |
| 14 | Phase 0: character intros (up to ~17 s, Scenes.md) | Sim | | **yes: A/B/C/D by either player** |
| 15 | Phase 2: round call "Rebel 1 / Action" (4.9 s) | Sim | | no |

Character select instead of rematch: task 7 0x57 `Rematch_SomeoneWants` -> both `+0x5E4 = 0`,
`MatchData_Reset`, `MatchFlags_Reset`, `Match_SetStage(0)`, `+0x110 = 6`. No rematch possible
(set limit reached, role 1/2): Winner ends with `+0x14 = 5` -> `Match_SetStage(0xE)` -> task 7
0x56/0x5A/0x5B -> back to the room (state 0x59) or 0x29 (cabinet); ranked 0x39 -> 0x3F leaves.

## Rollback analysis

- **What is saved.** `Ggpo_SaveStateCb` 0x007842B0 runs `RollbackStore_SaveAll` on the store
  0x00A12718, which calls slot 0 of every list-B object and runs every chunked job.
  BattleScene+4's job is `BattleScene_SaveChunk` 0x0055E160 over `[0x011B6AE0, +0x83E60)`.
  0x0121965C (ms) - 0x011B6AE0 = 0x62B7C < 0x83E60: **ms is saved and restored every
  rollback.** So are the per-side input history (`+0x62D8C`, also saved by
  `BattleScene_SaveLists`), the intro object 0x0123A9D8 (list A and B) and the fade manager
  (`FUN_00494EF0`, list B). `Fade_IsRunning` waits inside the intro / round-end subs are therefore
  rollback-consistent too.
- **Resimulation runs the same code.** `Sync_AdjustSimulation` 0x007821C0 -> advance callback
  0x00783EB0 -> `std::function` 0x0182A940 -> `Online_BattleFrame` 0x004E6130 -> input write +
  `MatchPhase_Dispatch`. Anything we put into the dispatch path runs again on every resimulated
  frame, with the inputs of that frame.
- **Why EndScene writes desync.** A write to `ms+0x34` between ticks lands on frame N on one
  machine and on another frame (or never, after the next `RollbackStore_LoadAll`) on the other; the
  checksum (every 90 frames, channel 4) then differs and "DESYNC DETECTED" follows.
- **Why a synced-input press stays in sync.** The skip decision reads only `ms` and
  `InputSide_JustPressed`, both rollback state, and the just-pressed bits are computed from the
  GGPO-synchronized words of both sides. Both machines (and every spectator, and a replay
  played back later) evaluate the same function on the same inputs at the same frame.

## Recommended design

### B (recommended): inject the skip press into the local input

Wrap the call at **0x004E60CC** (`E8 9F D2 29 00`, guard the 11 bytes at 0x004E60C6:
`50 B9 08 BD A5 00 E8 9F D2 29 00`) with
`int __fastcall AddLocalInputWrap(void* mgr, void* /*edx*/, uint32_t* word)` (fastcall with one
stack argument pops 4 bytes, the same as the original thiscall `ret 4`), which edits `*word` and
then calls 0x00783370 with ECX = mgr. Rewriting the `E8 rel32` keeps instruction boundaries, so no
branch-target issue. No other hook in the mod touches 0x004E60C6-0x004E60D0 (the spectator hook is
at 0x004E60F1, the delay byte at 0x004E5974).

Edit rule, when the session flag is on and we are a player (not a spectator):
1. Read the local current state: `phase = [0x0121968C]`, `sub = [0x01219690]`, `flags = [0x0121965C]`.
2. Skippable when: phase 0 and sub 0 or 1 (intros); phase 4, sub 3, `(flags & 0xC00) == 0`
   (winner pose); phase 5, sub 0 (round result announce; the game itself needs `ms+0x48 > 30`).
   Optional per-setting: intros only, poses only, both.
3. If skippable: on even frames clear 0x10, on odd frames set 0x10 (A), so every odd frame is a
   fresh just-pressed edge even if the player holds A. Otherwise pass the word through.

Why this is safe:
- It is a normal button press. The opponent's machine, spectators and replays see the same press
  through the synced input and take the game's own vanilla skip path (fade 30 / sub 2 / fade-in
  20 for intros; sub 4 for poses). **No desync is possible from it, whatever the flag says on the
  other side.**
- The state read in step 1 may be predicted (up to 8 frames) and the press lands `delay` frames
  later (2 stock, 8 max). That is harmless: from every skippable state the next fighting phase is
  seconds away (intro -> fade 30 -> round call 4.9 s; pose -> 31 f + fade -> round call), and those
  states cannot be entered by a misprediction (they start seconds after the KO, far outside the
  8-frame window).
- Tournament-legal: it does what either player can do by pressing A.

Expected savings (both players auto-pressing, versus nobody pressing): intros up to ~16 s
(Scenes.md measured ~17 s of sub 0 for Hakumen vs Jin; the vanilla skip costs ~50 frames of fades),
round-end poses ~5.5 s per round end (offline measurement of the same subs: round end -> next
round live 14.4 s -> 8.9 s). A typical 2-0 / 2-1 match has 2-3 round ends: **~10-20 s per match**.
Against players who already mash, the gain is their reaction time (~0.5-1.5 s per skip).

### A (not recommended): make `MatchIntro_SkipPressed` return 1

Rewrite the call sites (0x0055F084, 0x0055F0CA, 0x00563584, 0x00563C2C) to a
`int __fastcall(uint32_t* ms)` that returns 1 when online and a match-latched flag is on, else
calls the original. Deterministic for the two players **only if both latch the identical flag
before the GGPO session starts and never change it during the battle**. It fails in three ways:
a spectator (vanilla, or a mod user without the same latch) desyncs; replays saved by either
player desync on playback anywhere (the press is not in the inputs); and any disagreement about
the flag (a lost or late packet) is a guaranteed desync. Design B has none of these problems.

### Post-match (local, no simulation)

1. **Result window delay.** While `+0x10C == 0x10`, online, flag on, and
   `[result+0x28] < 0xA0` (result = `[DCodeDlcHolder()+0x2994]` = 0x01241A1C): set
   `result+0x28 = 0xA0` from EndScene. The Winner scene is not rollback state (the session is
   closed), so this is local only. It also moves the 1200-frame forced Exit 160 frames earlier
   (harmless). Alternative: patch the imm32 at 0x0062AF08 (`A0 00 00 00`; guard
   `81 7F 28 A0 00 00 00` at 0x0062AF05) while the flag is on. Saves 2.7 s.
2. **Auto rematch (separate opt-in).** When the window is open and our side is undecided,
   call `Rematch_SendChoice(0x0049A400(), localSide, 0, 0)` = exactly what the window's confirm
   sends. Only if both players chose "auto rematch"; otherwise the window opens early and the
   humans pick. Saves the decision time (~1-3 s).
3. **VS screen.** Rewrite the call at 0x0061E786 (`E8 55 FE FF FF`, cdecl, eax) to return 1 when
   online, flag on, and the loader check passes (no task 0x8000002, or its `+0x83D4 == 3`, as
   `VsInput_Skip` does first). The VS screen then fades out (30 f) as soon as the battle is loaded,
   and the battle's GGPO sync absorbs any difference between the two machines (well under the
   1200-frame error 4). Saves the VS animation time left after loading (*length not measured*).
   The bigger alternative, `+0x110` 0xE -> 0xF at task 7 0x58 / task 5 0x3C (battle without the
   VS scene, Scenes.md target 2), touches the online VS Init (`Net_IsOnlineMatch` is among its
   callees) and needs its own study; not recommended yet.
4. Not shortened: the post-match server/replay task (step 6), the rematch handshake and stage
   pick (steps 10-11), the battle load and GGPO sync (step 13), the finish announce and the round
   call. These are network or simulation waits.

## Where the "both opted in" flag comes from

Existing patterns in the mod:
- **Capabilities in the ack** (`src/Network/Packet.h`): `PacketType_IMID_Acknowledge` carries
  `ModVersionInfo {magic "IMVI", infoVersion, flags, caps, version[24]}`; `caps` bits are
  `kModCap_PerformanceReport` (1<<0) and `kModCap_RouteRequestFlag` (1<<1). A peer older than
  8.9.2 sends no data and is treated as "no capabilities". Add `kModCap_FastRematch` (1<<2): the
  peer's build can do it.
- **Per-match agreement** (`src/Network/OnlineGameModeManager.cpp`): each player sends its choice
  (`PacketType_GameMode`, reliable P2P on channel 0, `RoomManager::SendPacketToSameMatchIMPlayers`);
  `OnMatchInit` (called from the `GetMatchVariables` hook inside `MatchState_Reset`, 0x0055F67F)
  activates the mode only when both choices are equal; `OnMatchEnd` clears them. The same
  "equal values or nothing" rule is what the tournament-legal rule asks of netcode settings
  (`OnlineInputDelay` is not negotiated at all: it only offers stock-or-higher delay).

Proposal: a new `PacketType_FastRematch` (append at the end of the enum) with the user's bit set
(skip intros / skip poses / early window / auto rematch / VS skip), sent to the opponent when
the match is set up (room task 7 0x55, ranked 0x33) and again on change, only to peers whose caps
include the bit. Latch `agreed = mine & theirs` at match init and keep it to the next match init.
With design B and the local post-match items, a disagreement (lost packet, setting changed
mid-match) only means one side skips something locally or presses A for both; nothing desyncs.
Spectators never inject (they send no input) and need no flag.

## Ranked vs player room

| | Player room (task 7, role 0, type 0x1x) | Ranked (task 5, role 3) |
|---|---|---|
| Rematch window items | Rematch / Character select / Exit | Character select disabled (role 3) |
| Rematch possible | `Match_CanRematch`: win counters below the room's limit, or endless | same counters; set ends at the limit |
| After both pick Rematch | 0x57: host `Match_SendRandomStage` -> 0x58 wait stage/music -> `Battle_SetupOnline` -> VS (0xE) | 0x3A: resend msg 0x13 (char select) -> 0x3B wait both -> host stage -> 0x3C -> VS (0xE) |
| Character select | 0x57 `Rematch_SomeoneWants` -> `+0x110 = 6` | not offered |
| No rematch | back to the room (0x59) or 0x29 (type 0x5x cabinet) | 0x3F leave the room, 0x40 back to ranked |
| First match only | type 0x2x waits P2P 600 f (0x61) | VS intro 60 f (0x31), CSS, D-code wait up to 601 f (0x36), profile upload (0x37) |
| Battle Leave | `+0x110 = 0x10`, or 0x29 for a 0x5x room | `+0x110 = 0x10` |

The in-battle skips (design B) are the same in both. The ranked handshake has one more round trip
per rematch (the char-select resend), which the mod cannot remove without changing the protocol a
vanilla client expects.

## Risks

- **Gameplay effect of the injected A** in a non-fighting phase: expected none (actors are scripted
  during intros, poses and the round call; the press also expires long before "Action"). Verify
  in-game: log the input history and both characters' action ids around each injected press.
- **Input-system interplay:** the press must be added after the game's neutral override at
  0x004E60BD (it is, at 0x004E60CC) and must not run while `FUN_0069A980() != 0` if that means a
  menu or chat is open (*hypothesis*); also check `src/Input/` does not own this word.
- **A held by the player:** handled by toggling (release frames clear 0x10). The player loses
  control of A only in non-fighting phases.
- **Desync checker:** design B adds no state; design A would need a flag both sides latched
  identically, which cannot be guaranteed over a lossy handshake.
- **Result window early:** cosmetic overlap with the winner quote; the server/replay task still
  gates it.
- **VS skip with a slower loader on one side:** that side keeps its VS screen; the faster side
  waits at GGPO sync, as in vanilla when one PC loads slower.
- **Byte guards:** every call-site rewrite must check the `E8 rel32` bytes listed above and
  restore them on unload; scan for jumps into the 5 rewritten bytes (none can land mid-instruction
  since the boundary is unchanged).

## Open questions

| Question | How to settle | Blocks |
|---|---|---|
| Does an injected A in phase 0 / 4 sub 3 / 5 sub 0 ever change an actor's state? | Online test between two mod builds: log `ms` phase/sub, the injected frames and both CharData action ids | design B |
| What does `FUN_0069A980` (forces neutral input) mean? | Read it; log when it is non-zero | design B edge |
| `MatchCtx_PostMatchTick` 0x004A8190: exact return contract and how long it holds the Winner in ranked vs player rooms | Log `ctx[1]` and the return value per frame through Winner | timeline step 6 |
| Online VS screen length after load | Log `vs[0]` animation end vs loader `+0x83D4 == 3` | VS skip value |
| Does the mod's room/IM handshake (announce + ack) run in ranked rooms? | Check `RoomManager::IsRoomFunctional` and the IM player list during a ranked match | flag agreement in ranked |
| `MatchAnnounce_IsPlaying` asks the sound object inside the simulation: is the announce handle rollback-safe? | Vanilla behaviour; log finish-announce durations under rollback | understanding only |
| Does `ResultWindow_Open` 0x00626600 need anything that the 160-frame delay waits for (resource load)? | Open it at frame 1 in a test; watch for missing graphics | early window |
