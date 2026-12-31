# Menus: title -> main menu -> training CSS -> VS -> match

Status 2026-11-11: **mapped for automation** (read-only pass over the decompile and the assembly;
nothing verified in-game yet). Goal: drive the path from the title screen to a live training
match with real key presses, pressing on the first frame each screen acts on input, and checking
that each press landed. Also maps the scene-request field used to jump between scenes.

All addresses are absolute VAs (image base 0x00400000). `GhidraDefs.h` stores RVAs.

Every other scene id, the CSS -> battle hand-off (`CSS_FinishToMatch` in full), the battle's own
load, the round intro phases, post-match routing and the teleport design (straight into a match,
skipping the VS, after-match loops) are in [Scenes.md](Scenes.md).

## Summary

**Scenes.** Every screen is a `SCENE_C*` task object built by a factory. Their vtables share one
layout (slot 1 = the step dispatcher `SCENE_CMatchResult_Step` 0x0054F9B0, which is really the
base-class step machine for every scene). The step counter is `scene+0x2C`, and the dispatcher
copies it to **`engine+0x2600`** (0x00C929B0) every frame before acting, so the mod can read the
current scene's step without knowing the scene object. Step 3 calls slot 2 (Init, writes the scene
id to `engine+0x10C`), step 8 calls slot 4 (start) and slot 7, **step 9 calls slot 5 (Update) every
frame without advancing**, step 10 calls slot 6 (Leave: picks the next scene, writes
`engine+0x110`). A scene leaves step 9 when its own update increments `+0x2C`. Steps 0 and 10 set
`engine+0x255C = 1`, step 9 clears it: that is the "scene running" lock the scene-request code
respects. The scene controller (`FUN_00550F30`, a task, no callers = vtable slot) creates the scene
named by `engine+0x110` once no scene task (priority 0x8000001) is alive, then sets
`+0x110 = 0xFFFF`.

**Per-screen state is in statics.** `DCodeDlcHolder` (0x00643B40, misnamed: it returns the static
UI/work holder 0x012F1ED0) holds fixed pointers to per-scene work objects, filled once by its
constructor (0x00640AA5..0x00640B36): `+0x298C` title state 0x012419E0, `+0x2988` CSS UI
0x0123EF70, `+0x2998` VS state 0x01242558, `+0x29B4` main menu 0x0128C044. None of these move, so
the mod can read them at fixed addresses every frame; their contents are only meaningful while the
matching scene id is in `engine+0x10C`.

**Path.**
1. Title (scene 2..4 = SCENE_CTitleLoop, vtable 0x0095A974). Boot state 3 = press start. Start
   (pad Start, menu-wrapper action 12 = Confirm, or raw Space) on controller id 0/1 stores the id in
   `engine+0x25F0` and starts a **50-frame** fade-out; when the fade ends the boot state becomes 6,
   the scene leaves, and Leave sets `+0x110 = 0x1B`.
2. Main menu (scene 0x1B, SCENE_CMainMenuEX, vtable 0x0097CCB0). It is driven by the network
   menu dispatcher `FUN_0070C120` on the main-menu object 0x0128C044 (`mm`). Sub-screen `mm+0x64`:
   0 = category column, 1 = item list, 2 = pad-assign dialog, 0x13 = leaving. On a fresh boot the
   cursor is category 0 (Practice), item 0 (Tutorial). Training is item id 2, at index 1 of
   Practice. Confirm on it opens the pad-assign dialog (training allows one pick). Confirm there
   sets `mm+0x64 = 0x13`, which runs a **30-frame** fade; then the scene leaves, and
   `MainMenu_StartMode` -> `FUN_0072CA20` sets game mode 6, the controller ids, the local side,
   and `+0x110 = 6`.
3. Character select (scene 6, vtable 0x0095C594). Offline training: the human panel is driven by
   its controller, then the same controller drives the CPU panel, then stage select, then music
   select. The CSS cursor is a **free-moving pointer** (float X/Y, 6 units per held frame); the
   highlighted character comes from a hit-test mask. After everything is decided the CSS waits 70
   frames, fades 30, and leaves 31 frames after the fade started; Leave sets `+0x110 = 0xE`.
4. VS (scene 0xE, vtable 0x0095DFE4). Ends on its own, or on any attack button / Start from a
   human side once the battle has loaded; Leave sets `+0x110 = 0xF`.
5. Battle (scene 0xF). Round live = match state 3 at battle scene `+0x62BAC` (0x0121968C).

**Input** on these screens goes through two families (Controllers.md):
- `Input_*ForId(id, action, "")` (main menu: id -100 = the active id `engine+0x25F0`; pad assign:
  each id 0/1);
- direct `GetMenuWrapperForSide(side)` calls (CSS, VS: side's controller = `engine+0x25F4+side*4`).

Both are blocked while the input-focus name stack top is not `""` (any open message window).
Action ids: 3 Confirm (bit 12, keyboard J), 4 Cancel (bit 13, O), 5 Start (bit 26, Enter),
7 Up, 8 Down, 9 Left, 10 Right, 11 (bit 15, I), 14 (bit 14, U); table re-read from 0x009DE0B0.
"Repeat" = `KeyControler_ActionPressedOrRepeat`: fires on the press, then while held when the
hold counter is > 8 and a multiple of 4. "Held" = every frame while down.

**Teleport.** `engine+0x2558` is a scene request consumed by `ModeStart_AssignFromActive`
0x005505A0 (misnamed: it is the scene controller's request handler). It tears down every scene task
and builds the requested scene directly. Request 3 (char select) keeps `engine+0x108`, which is how
training's "return to character select" works. The safest way to jump to the training CSS from the
main menu is to write the main menu's own cursor fields and let its normal exit run (see
[Teleport](#teleport)).

## Functions

Conventions checked against the assembly (`ret N`, ecx use). "fastcall(this)" = ecx, no stack
args, plain `ret`.

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00643B40 | DCodeDlcHolder | 108 | L1 | cdecl(), ret. Misnamed: returns the static UI/work holder 0x012F1ED0 (lazy, guard 0x012F4898). Holds per-scene work pointers (+0x2988 CSS UI, +0x298C title state, +0x2998 VS, +0x29B4 main menu, +0x29C4 notification object). Rename proposed (Open questions). |
| 0x0054F9B0 | SCENE_CMatchResult_Step | 745 | L1 | fastcall(scene), ret. Base step machine of every scene (misnamed). Copies `scene+0x2C` to `engine+0x2600`. Step 0: `engine+0x255C = 1`; 3: slot 2 Init; 4: slot 8; 5: slot 9; 6: slot 10; 7: slot 3; 8: slot 4 + slot 7; 9: `engine+0x255C = 0`, slot 5 Update, no advance; 10: only when `FUN_006C3DA0()==0 && FUN_006C3E10()==0`: `engine+0x255C = 1`, `FUN_0047F130` (UI reset), slot 6 Leave; 0xB: slot 11. File error at step 4/7 -> `+0x2558 = 1` (title). |
| 0x00550F30 | SceneController_Update | 162 | L2 | Task vtable slot (no callers), plain ret, ecx = controller. Runs the request handler 0x005505A0, then if no task of priority 0x8000001 exists, `engine+0x110 != 0xFFFF`, `engine+0x2558 == 0`, ranked object `[0x00CF7758]+8 != 9` and `FUN_006C3E10()==0`: `SceneFactory_Create(engine+0x110)`, `engine+0x110 = 0xFFFF`. |
| 0x005505A0 | ModeStart_AssignFromActive | 1857 | L1 | fastcall(controller), ret. **The scene-request handler** (misnamed). State `ctrl+0x18`: 0 -> starts when `engine+0x2558 != 0 && != 0xC && engine+0x255C == 0 && OptionMgr+0x1B11F0 == 0` (sysMgr+0x2C slot 2, state 1); 1 -> waits sysMgr+0x2C slot 3, tears down (Scene_ReturnToMenu, kills priority 0x8000000 and 0x2000000 tasks, `+0x110 = 0xFFFF`, UI reset), state 2; 2 -> file-error dialog if any, else state 3; 3 -> once no 0x8000000 task is alive, builds the requested scene (table in [Teleport](#teleport)), then `+0x2558 = 0`, state 0. |
| 0x00550CF0 | SceneFactory_Create | 403 | L1 | stdcall(sceneId), ret 4. Scene id -> factory: 1 Warning, 2/3/4 TitleLoop, 5 Ranking, 6 CharSelect, 0xB ModeSelect, 0xC Profile, 0xD StageInfo, 0xE VSInfo, 0xF Battle, 0x10-0x12 Winner, 0x13 Ending, 0x14 StaffRoll, 0x15 Result, 0x16 Extra, 0x18 StorySelect, 0x19 Gallery, 0x1A ReplayTheater, 0x1B MainMenuEX, 0x1C TutorialUI, 0x1D LibraryMode, 0x1E MatchResult, 0x1F Lobby, 0x20 AdvCtrTask, 0x22 AbyssUI, 0x26 TestMyRoom, 0x27 Dcc, 0x28 TestRingCommand, 0x29 PreTeamBattle. |
| 0x0047FCB0 | Engine_ResetModeAndPlayers | 99 | L2 | fastcall(engine), ret. `+0x104 = +0x108 = +0x168C = +0x1690 = +0x1688 = 0`; for both player blocks: `+0 = 0`, `+0x524 = 1000`, `Engine_ClearPlayerBlock`. Run by requests 1, 2, 7. |
| 0x0047EEF0 | Engine_ClearPlayerBlock | 260 | L1 | fastcall(block). `+0x528 = -1` (no character), colour/options 0, `+0x520 = 100`, `+0x5E4 = 0`, `+0x6F4..+0x70C = 0`. |
| 0x0047DF90 | Engine_IsSideHuman | 29 | L2 | thiscall(engine, side), ret 4: `block[side]+0 == 1`. |
| 0x00486710 | Engine_SetSideHuman | 40 | L2 | stdcall(side), ret 4: `block[side]+0 = 1`, then FUN_00481BD0. |
| 0x005F8920 | SCENE_CTitleLoop_Update | 210 | L1 | Slot 5, fastcall(scene). Calls `BootSequence_Tick` on `[holder+0x298C]` (call at 0x005F8959, the mod's hook), runs battle objects when boot state is 3 (title demo), and on done: `engine+0x104 &= ~2`, `scene+0x2C++`. |
| 0x005F9810 | BootSequence_Tick | 78 | L1 | fastcall(boot), ret, returns done. Dispatch on `boot+0`: 0 ESRB, 1/2 logos, 3 `Title_PressStartTick`, 4 movie, 7 attract. Done when state is 5, 6 or 8. |
| 0x005F9A40 | Title_PressStartTick | 906 | L1 | fastcall(boot), ret. First tick (`+0x10 == 0`): title animation, `engine+0x10C = 4`. Every tick: any device activity resets `+0x10` to 1; `+0x10++`. While `+0x14` or `+0x18` is set, waits for the fade (0x005F93C0), then state 4 (attract) or 6 (start). Attract: 1800 idle frames (`+0x10 > 0x707`) with `engine byte+0x106 bit 0` clear -> 20-frame fade, `+0x14 = 1`. Start: for id 0..1 if connected: quit check (pad bit 27 or raw Esc) first, then pad Start (bit 26), MenuWrapper(id) action 12, or raw Space edge -> `+0x18 = 1`, 50-frame fade-out, `engine+0x25F0 = id`. **No settle delay**: acts on the first tick of state 3. |
| 0x005F9450 | Title_AnyPlayerPressed | 180 | L1 | fastcall(boot). Logo/movie skip, not used in state 3 (Controllers.md). |
| 0x005F93C0 | Fade_IsRunning | 130 | L1 | cdecl(), ret. True if fade layer 0 or 1 is active (`+0x10`) and not done (`+0xC == 0`). |
| 0x005F8790 | ModeStart_AssignFromActive_8 | 399 | L1 | Title scene slot 6 (Leave; misnamed). Boot state 5 -> attract battle (`+0x110 = 0xF`, random pair); 6 -> `+0x110 = 0x1B`, clears the main-menu cursor-restore flag (0x0070C0A0), `engine+0x25D0 = 1`, `netTask+0xEC = 1`; 8 -> another path (not mapped). |
| 0x00494ED0 | FadeMgr_GetLayer | 25 | L2 | thiscall(fadeMgr, n), ret 4: `fadeMgr+4+n*4` for n <= 9. fadeMgr = 0x00CACF34 (getter 0x00494EF0). |
| 0x004C95D0 | Fade_StartIn | 177 | L1 | cdecl(frames). Layers 0 and 1 (if active): `+4 = frames`, `+8 = clock`, `+0xC = 0`, `+0x10 = 1`, `+0x14 = 1` (in). |
| 0x004C97B0 | Fade_StartOut | 103 | L1 | cdecl(frames). Layer 0: same with `+0x14 = 0` (out). |
| 0x004C98C0 | Fade_SetBlack | 102 | L1 | cdecl(). Layer 0: 1-frame out. |
| 0x0072DD10 | SCENE_CMainMenuEX::Init | 8635 | L1 | Slot 2. `engine+0x10C = 0x1B`, `engine+0x108 = 0xD`, both blocks `+4 = 2`, `engine+0x1694 = 0`, loads mainmenu pacs. |
| 0x007296E0 | SCENE_CMainMenuEX_Start | 474 | L0 | Slot 4 (step 8). Calls `MainMenu_UiReset` 0x0070D840. |
| 0x0070D840 | MainMenu_UiReset | 1704 | L1 | fastcall(mm), ret. `mm+8 = 0`, `mm+0x38 = 0`, **`mm+0x10 = 10`**, `mm+0x64 = 0`, `mm+0x6B9C = 0`, `mm+0x6C00/+0x6C04 = -1`, rebuilds the category table (0x00710260), restores the saved cursor if `[0x0181E738] != 0`, pushes net request 3, fade-in 25 frames. |
| 0x00710260 | MainMenu_BuildCategories | 1858 | L1 | fastcall(mm). `mm+0x6B74 = 0`, item cursors 0. Categories in order (id: items): 1 Practice: 1 Tutorial, 2 Training, 9 Challenge; 2 Story: 4, 7; 3 Battle: 8 Arcade, 3 VS, 10 Abyss, 0xB Score Attack, 0xE Speed Star; 4 Network: 0x10, 0x11, 0x12, 0x14, 0x17, 0x18, 0x15; 5 Network OFF: 0xF; 7 PlayerMatchTop (hidden); 8 RankMatchTop (hidden); 9 Collection: 0x25, 0x26, 0x27; 10 Option: 0x28..0x2E. |
| 0x00708E90 | MainMenu_AddItem | 144 | L2 | thiscall(mm, catId, itemId, name, icon), ret 0x10. Appends to the category whose `+0x74 == catId` if count < 24. |
| 0x0070FD80 | MainMenu_FindCategory | 52 | L2 | thiscall(mm, catId), ret 4 -> index or -1. |
| 0x0072AA40 | SCENE_CMainMenuEX_Update | 865 | L1 | Slot 5, fastcall(scene). If `scene+0x78 == 0` (no pending file loads): `FUN_0070C120(mm)`. When that returns 1 and the load queue is empty: `scene+0x2C++` (-> step 10). |
| 0x0070C120 | MainMenuNet_Dispatch | 1939 | L1 | fastcall(mm), ret, returns 1 = leave the scene. `mm+0x6B98 = 0` each call. If `mm+8 != 0`: returns 1 once fade layer 0 is done. Else if `mm+0x38 > 0`: decrements, draws the fade, returns 1 when it hits 0. Else dispatch on `netTask+0xD8` (screen id; 0 = offline main menu) and, for screen 0, on `mm+0x64`: 0 `MainMenu_TopTick`, 1 `MainMenu_ListTick`, 2 `MainMenu_PadAssignTick`, 4 key-config check, 0x13 -> `mm+0x38 = 30`. `netTask+0x270 != 0` -> `mm+0x38 = 60`. |
| 0x0071AC90 | MainMenu_TopTick | 1251 | L1 | fastcall(mm), ret. Category column. Gate: `netTask+0x1C != 0`; `mm+0x10 > 0` -> decrement and return; pending notification -> `mm+0x10 = 10`; `mm+0x6B9C == 0` -> init (enables categories 1,2,3,9,10, hides 7,8, `mm+0x6B9C = 1`, `mm+0x10 = 4`). Up/Down (repeat) move `mm+0x6B74` over enabled categories (wrap only on a fresh press), `mm+0x10 = 3`. Confirm (3) or Right (10) -> `mm+0x64 = 1`, `mm+0x6B9C = 0`. Cancel (4) -> `mm+0x64 = 0x13`, `mm+0x825C = 1` (back to title, *hypothesis*). |
| 0x0071A0D0 | MainMenu_ListTick | 1229 | L1 | fastcall(mm), ret. Item list of the current category. Same gate and init as TopTick (init sets `mm+0x10 = 4`). Up/Down (repeat) move `cat+0xBC` in 0..`cat+0xB8`-1 (wrap only on a fresh press), `mm+0x10 = 2`. Confirm (3) or id 11 -> `MainMenu_OpenKeyConfig`. Cancel (4) or Left (9) -> `mm+0x64 = 0`, `mm+0x6B9C = 0`. |
| 0x0071A5A0 | MainMenu_OpenKeyConfig | 1585 | L1 | thiscall(mm, viaId11), ret 4. **Item decide** (misnamed; key config is only items 0x2D/0x2E). Locked item (0x0070E4A0) -> error sound. Items 2 (Training), 8, 0xB, 0xC, 0xE: `mm+0x6C08 = 1` (max picks); 3 (VS): 2; then `mm+0x64 = 2`, `mm+0x6C00 = mm+0x6C04 = -1`, `mm+0x6B98 = 1`, `mm+0x6B9C = 0`. Items 1, 4-7, 9, 10, 0xD, 0x25-0x27: `mm+0x64 = 0x13` directly. |
| 0x00712580 | MainMenu_PadAssignTick | 545 | L1 | fastcall(mm), ret. Gate `netTask+0x1C != 0` only (no delay). For id 0..1 connected, `Input_ActionJustPressedForId(id, ...)`: Confirm (3) with at least one pick -> `mm+0x64 = 0x13`; Cancel (4) -> `mm+0x64 = 1`, `mm+0x10 = 10`; id on P1 + Right -> unpick; id on P2 + Left -> unpick; unpicked id + Left -> `mm+0x6C00 = id` (if picks < `mm+0x6C08`); + Right -> `mm+0x6C04 = id`. `mm+0x6C0C` = pick count. |
| 0x0072A3B0 | MainMenu_StartMode | 1555 | L1 | Slot 6 (Leave), fastcall(scene). Item id = `mm[cat*0x6B0 + 0xC0 + cat.cursor*0x44]`; 2 -> `FUN_0072CA20`. Then FUN_00550010(0), `scene+0x14 = 2`. |
| 0x0072CA20 | MainMenu_StartTraining | 315 | L1 | cdecl(), ret. `MainMenu_ApplyPadAssignment` -> local side; both blocks `+0 = 0`, `+0x524 = 1000`, cleared; both slot blocks zeroed with `+0x1C = 100`; `engine+0x108 = 6`; `engine+0x1688 = side`; `Engine_SetSideHuman(side)`; FUN_006D0490, FUN_006CC910 (training init, *hypothesis*); `engine+0x110 = 6`; NetManager(6)+FUN_005142E0; FUN_00510340, FUN_00510120. |
| 0x0072D060 | MainMenu_ApplyPadAssignment | 300 | L1 | Already in Controllers.md. Local side = 1 only if just P2 was picked. |
| 0x0070C940 | MainMenu_OnDestroy | 383 | L1 | Called by the scene dtor 0x00729030. Saves the cursor (`MainMenu_SaveCursor`) and sets the restore flag unless the category id is 6/7/8. |
| 0x0070FCC0 | MainMenu_SaveCursor | 98 | L2 | fastcall(mm). `[0x0181E6D4] = mm+0x6B74`, `[0x0181E6D8] = cat.cursor`. |
| 0x0070C0A0 | MainMenu_ClearCursorRestore | 11 | L2 | `[0x0181E738] = 0`. |
| 0x0070C110 | MainMenu_SetCursorRestore | 11 | L2 | `[0x0181E738] = 1` (request 2, result screens). |
| 0x00613150 | SCENE_CCharSelect::Init | 4135 | L1 | Slot 2. `engine+0x10C = 6`, loads files. |
| 0x00611F10 | SCENE_CCharSelect_Start | 739 | L1 | Slot 4 (step 8), cdecl-like (no ecx use). Builds the CSS (`CssUi_Setup` 0x0060A3F0 and others), fade-in 1 frame, `scene+0x2C4 = 0`. |
| 0x0060A3F0 | CssUi_Setup | 4040 | L1 | fastcall(css). `CssUi_Reset` then `css+0 = 1`, `css+8 = 1`; flags `css+0x954` per mode (training: 0x2D: bit 0 stage select, bit 2, bit 3, bit 5); initial highlight per panel = `block[p]+0x528` or p (0/1) when -1; cursor centred on it; `+0xD80[p] = 1` for non-human sides; human panel: `+0xAA8[p] = 1`, `+0xAB0[p] = p`, `+0x9B8[p] = 1`; stage (+0x9C0) / music (+0x9C8) = 0 if flag bit 0 else 4. |
| 0x00609C50 | CssUi_Reset | 340 | L1 | fastcall(css). Clears everything; `+0xB3C[0..1] = 60`, `+0xD74 = -1`, remembered colour/char `+0x2A5C/+0x2A64 = -1`. |
| 0x00612CB0 | SCENE_CCharSelect_Update | 428 | L1 | Slot 5, fastcall(scene). `CssUi_Tick(css)`; if it returns 1 (or `css+0x954 & 0x20000`): `scene+0x2C++`. `scene+0x2C4` frames since start. |
| 0x0060E960 | CssUi_Tick | 138 | L1 | fastcall(css), ret. Clears `+0x2A00..+0x2A1C`; online -> CssUi_OnlineTick; offline -> if `CssUi_ReturnDialogTick` returns 1, tail-jumps to `CssUi_OfflineTick`. |
| 0x0060E760 | CssUi_ReturnDialogTick | 507 | L1 | fastcall(css), ret, returns `css+0xD74 < 0`. `+0xD74`: -1 none, >= 0 open request (opens "BTPM_ReturnToMainMenuYesNo"), 0xFF open; Yes -> fade 30, then `engine+0x2558 = 2`. |
| 0x0060E2A0 | CssUi_OfflineTick | 1174 | L1 | fastcall(css), returns 1 when done. If `+0xB2C`: `+0xB30++`, done when > 100. Before `+0xB64 >= 0x3F` (63 ticks) nothing but the counter. Challenger join (resets to char select). `engine byte+0x106 bit 0` -> skip. If `+0xB28`: `+0xB30++`, at 70: `+0xB2C = 1`, fade-out 30. Else per controller c with `+0xAA8[c]`: 1 `CssUi_SideTick(c, +0xAB0[c])`, 2 `CssUi_StageTick(c)`, 3 `CssUi_MusicTick(c)`. When all decided: `+0xB28 = 1`, `+0xB30 = 0`. `+0xB64++`. |
| 0x006095B0 | CssUi_AllDecided | 77 | L2 | fastcall(css), ret. Both `+0x9B8[p]` not 0/1, and `+0x9C0`, `+0x9C8` not 0/1. |
| 0x0060BCD0 | CssUi_SideTick | 3401 | L1 | thiscall(css, ctrlSide, panel), ret 8. Phases on the panel: `+0x9B0 == 1` button-settings (CPU panel in mode 6 auto-confirms); `+0x980 == 0` char phase: confirm when `+0xB3C <= 0` (else decrement) and `+0x9A8 == 0` -> `+0x980 = 1`, `+0xB3C = 25`, initial colour; `+0x980 == 1` colour phase via `CssUi_ColourCursor`, on its 1: `CssUi_ConfirmSide`, `+0x980 = 0`, `+0xB3C = 30`. Cursor move (when no sub-phase): held Right/Left X +-6, Down/Up Y +-6, clamp X [-533.33, 533.33], Y [64, 682.67]; highlight = hit-test. |
| 0x0060CA20 | CssUi_ColourCursor | 803 | L1 | thiscall(css, ctrlSide, panel), ret 8, returns 1 when the 40-frame decide animation ends. `+0xB3C > 0` -> decrement; `+0x990 > 0` -> decrement (1 at 0). Confirm (11/3/14) or Start -> `+0x990 = 40`. Down (repeat) colour +1 (23 -> 0), Up -1 (0 -> 23), skipping locked colours >= 12; Left/Right toggle the per-char option `css+0x1090+(panel*0x40+char)*4` when `+0xF90[char] == 1`. |
| 0x0060CD50 | CharSel_ButtonSettingTick | 1237 | L1 | thiscall(css, ctrlSide, panel), ret 8, returns 1 on confirm or cancel. `+0xB3C > 0` -> decrement, 0. Confirm (11, 3, 14, Start) when `+0xB44[p] == 0` and `+0xA1C[p] != 0` -> `+0xB3C = 30`, 1. Up/Down set `+0xA1C` 1/2 (type), Left/Right `+0xA24` 0..1 with a 40-frame `+0xB44` lock. |
| 0x0060D930 | CssUi_ConfirmSide | 1206 | L1 | thiscall(css, ctrlSide), ret 4. Offline: mode 2 -> `+0x9C0 = 2`; mode 3 -> `+0x9C8 = 2`; mode 1 with `+0x980[panel] == 0` -> `+0x9B8[panel] = 2`, `+0x970[panel] = 0`, cursor recentred; always `CssUi_NextStep(c, 0)`. |
| 0x0060D790 | CssUi_NextStep | 404 | L1 | thiscall(css, ctrlSide, force), ret 8. Mode 1 with the panel in colour phase -> `+0x9B0[panel] = 1` (button settings), return. Else first panel with `+0x9B8 == 0` -> `CssUi_TakePanel`; both decided: mode 1 and `+0x9C0 == 0` -> stage; mode 2 and `+0x9C8 == 0` -> music; mode 3/4 -> 6 (done). |
| 0x0060D710 | CssUi_TakePanel | 86 | L2 | thiscall(css, ctrlSide, panel), ret 8. `+0xAA8[c] = 1`, `+0xAB0[c] = panel`, `+0x970/+0x978[panel] = 1`, `+0x9A8[panel] = 0`, `+0x9B8[panel] = 1`, `+0x9B0[panel] = 0`. |
| 0x0060E190 | CssUi_EnterStageSelect | 64 | L2 | thiscall(css, c), ret 4. `+0xAA8[c] = 2`, `+0xAB0[c] = 2`, `+0x9C0 = 1`, flags `+0x954`: clear 0x200, set 0x100. |
| 0x0060D6D0 | CssUi_EnterMusicSelect | 64 | L2 | thiscall(css, c), ret 4. `+0xAA8[c] = 3`, `+0xAB0[c] = 3`, `+0x9C8 = 1`, flags: clear 0x100, set 0x200. |
| 0x0060D230 | CssUi_StageTick | 994 | L1 | thiscall(css, c), ret 4. `+0xB3C[c] > 0` -> decrement. Confirm (11/3/14) or Start -> ConfirmSide, `+0xB3C[c] = 45`, cursor saved to `+0x2448/+0x244C`. Left/Right/Up/Down (repeat) move `+0x21E0/+0x21E4`, `+0xB3C[c] = 6`. |
| 0x0060B870 | CssUi_MusicTick | 608 | L1 | thiscall(css, c), ret 4. `+0xB3C[c] > 0` -> decrement. Confirm/Start -> ConfirmSide. Right/Left (repeat) move the music list index `css+0x2450+0`, Up/Down the sub index. No cooldown on moves. |
| 0x00609260 | CssUi_CentreCursorOnChar | 74 | L2 | thiscall(css, panel), ret 4. X = (`css+0xC+char*8` + 16) * 2/3, Y = (`css+0x10+char*8` + 24) * 2/3. |
| 0x006099B0 | CssUi_HitTest | 100 | L2 | thiscall(css, int x, int y), ret 8. Mask object `[css+0xAC8]` (vfn 0x18 width W, 0x1C height H, 0x28 pixels): byte at `(y-12)*W + x + 502`, minus 1 = char id; 0xFE = random; -1 outside. |
| 0x00609440 | CssUi_OnHighlightChange | 158 | L2 | thiscall(css, panel), ret 4. Plays the cursor sound when `+0xA0C[panel]` changed. |
| 0x00609600 | CssInput_Confirm | 117 | L2 | stdcall(side), ret 4 (ecx unused). Focus "" and MenuWrapper(side) just pressed 11, 3 or 14. |
| 0x00609910 | CssInput_Cancel | 147 | L2 | stdcall(side), ret 4. Focus "" and just pressed 4. |
| 0x00609A20 | CssInput_Held | 88 | L2 | stdcall(side, action), ret 8. Focus "" and held (0x00464170). |
| 0x00609A80 | CssInput_JustPressed | 88 | L2 | stdcall(side, action), ret 8. |
| 0x00609AE0 | CssInput_Repeat | 88 | L2 | stdcall(side, action), ret 8. Press or repeat (0x004641F0). |
| 0x00612530 | CSS_FinishToMatch | 1911 | L1 | Slot 6 (Leave). Offline: `block[s]+0x528 = css+0xA0C[s]`, `+0x52C = css+0xA14[s]`, `+0x530`, `+0x5E4 = 1`, type; training: slot builders, stage `engine+0x168C`, music; `+0x110 = 0xE`. |
| 0x0061BBB0 | SCENE_CVSInfo::Init | 10258 | L1 | Slot 2, `engine+0x10C = 0xE`. |
| 0x0061B800 | SCENE_CVSInfo_Update | 179 | L1 | Slot 5. `VsInfo_Tick([holder+0x2998])`; on 1: `scene+0x2C++`. |
| 0x0061E680 | VsInfo_Tick | 393 | L1 | fastcall(vs), ret, returns done. `vs+0xC` done, `vs+8` skip pressed (waits for fade layer 0), `vs+4` challenger. Skip when `VsInput_Skip` and `engine byte+0x106 bit 0` clear: fade-out 30, `vs+8 = 1`. Ends without skip when the VS animation `vs+0` is gone. |
| 0x0061E5E0 | VsInput_Skip | 160 | L1 | cdecl(), ret. Only when no battle task (priority 0x8000002) exists or its `+0x83D4 == 3` (loaded, *hypothesis*). Any human side: any attack button just pressed or Start (5). |
| 0x0061B720 | SCENE_CVSInfo_Leave | 219 | L1 | Slot 6. Offline training: `+0x110 = 0xF`. |
| 0x0055F5C0 | MatchState_Reset | 292 | L1 | fastcall(ms). `ms = battleScene+0x62B7C`: `+0x30` match state, `+0x18` timer, `+0x4` rounds (mod hook GetMatchVariables 0x0055F67F). |
| 0x0070E4A0 | MainMenu_IsItemUnlocked | | L2 | thiscall(mm, itemId), ret 4, returns al (0 = locked: MainMenu_OpenKeyConfig plays the error sound and returns). ecx unused. |
| 0x00482AB0 | MsgParams_Init | 230 | L1 | fastcall(params). Message-window parameters (0x264 bytes, copied whole by MsgWindow_Open): +0 vtable 0x01463EC8, +4 char[64] text id, +0x44 flags (bit 1: replace an open window), +0x48 = 1, +0x4C char[64] text override (used instead of +4 when not empty), +0x8C starting cursor, +0x90 button count, +0x94 char[64] label id per button (up to 6), +0x214 int answer per button, +0x22C int[4] controller ids allowed (all 0 = only the active id `engine+0x25F0`). Calls MsgParams_SetOk. |
| 0x00698300 | MsgParams_SetOk | 51 | L2 | fastcall(params): cursor 0, 1 button "MSGW_OK" = 1. |
| 0x00698340 | MsgParams_SetYesNo | 77 | L2 | fastcall(params): cursor 1 (the second button), 2 buttons "MSGW_OK" = 1 / "MSGW_NG" = 2 (English: OK / Cancel). Back also answers 2. Used by every vanilla "...YesNo" question. |
| 0x00695830 | MsgWindow_Get | 256 | L2 | cdecl(which): 0 -> 0x015003C0 (the shared window every menu uses), 1 -> 0x01500678, 2 -> 0x01500928. Window: +0x264 open, +0x268 answer (cleared at the start of every MsgWindow_Tick, so it is readable only on the frame the window closes), +0x298 handle (MsgWindow_Open increments and returns it), +0x2A8 cursor. |
| 0x006959F0 | MsgWindow_GetAnswer | 7 | L2 | fastcall(win) -> +0x268. |
| 0x00695980 | MsgWindow_GetAnswerFor | 30 | L2 | thiscall(win, handle), ret 4 -> +0x268 if handle == +0x298, else 0. |
| 0x006926E0 | MsgWindow_Tick | | L1 | fastcall(win). Per-frame input + draw: +0x268 = 0; closed -> return. Text from +4 (or +0x4C) through the localize lookup, so an unknown id is drawn as its raw characters. Up/Down/Confirm/Back are read with Input_ActionJustPressedForId for the ids in params +0x22C (or the active id). |

## Data

### Engine (0x00C903B0, `GetCharSelectStruct` 0x0047E860)

| Offset | Abs | Meaning |
|---|---|---|
| +0x104 | 0x00C904B4 | flags; bit 0 set by the CSS at tick 62 and cleared on finish, bit 1 cleared when the title leaves |
| +0x106 (byte) bit 0 | 0x00C904B6 | blocks title attract, CSS sides and VS skip (meaning unknown) |
| +0x108 | 0x00C904B8 | game mode (6 training, 0xD menu) |
| +0x10C | 0x00C904BC | current scene id (2 logo, 3 movie, 4 title, 6 CSS, 0xE VS, 0xF battle, 0x1B main menu) |
| +0x110 | 0x00C904C0 | next scene id for the controller, 0xFFFF = none |
| +0x118 + s*0x710 | 0x00C904C8 | player block s: +0 human, +0x524 (=1000), +0x528 char, +0x52C colour, +0x5E4 decided, +0x6D8 random highlight |
| +0x1688 | 0x00C91A38 | local (human) side |
| +0x168C | 0x00C91A3C | stage id |
| +0x2558 | 0x00C92908 | scene request (see Teleport) |
| +0x255C | 0x00C9290C | scene transition lock (1 outside step 9) |
| +0x25D0 | 0x00C92980 | "came from title/menu" flag consumed by CSS start |
| +0x25F0 / +0x25F4 / +0x25F8 | 0x00C929A0.. | active id / P1 id / P2 id |
| +0x2600 | 0x00C929B0 | current scene step (9 = running) |

### Title boot state (0x012419E0 = `[0x012F485C]`)

`+0` state (3 = press start, 6 = start accepted), `+4` came-from-movie, `+0xC` resource,
`+0x10` idle frame counter (reset to 1 by device activity), `+0x14` attract fade pending,
`+0x18` start fade pending, `+0x1C` cleared on entry.

### Main menu (`mm` = 0x0128C044 = `[0x012F5884]`)

| Offset | Meaning |
|---|---|
| +0x08 | leaving after fade (not set on this path) |
| +0x10 | settle/delay counter for Top/List ticks (10 on entry, 4 after init, 3 after a category move, 2 after an item move, 10 after cancelling pad assign) |
| +0x38 | leave countdown (30 after `+0x64 = 0x13`) |
| +0x3C | control-hint string pointer |
| +0x64 | sub-screen: 0 categories, 1 items, 2 pad assign, 4 key config, 0x13 leaving, others network |
| +0x6B70 | category count |
| +0x6B74 | category index |
| +0x6B78 | previous category index |
| +0x6B98 | "decided this frame", zeroed at each dispatch |
| +0x6B9C | sub-screen initialised (0 = next tick is the init tick) |
| +0x6C00 / +0x6C04 | pad assign: P1 / P2 controller id, -1 none |
| +0x6C08 | max picks (1 training, 2 VS) |
| +0x6C0C | current pick count |
| +0x824C | last network screen id |
| cat k = mm + k*0x6B0 | +0x70 enabled, +0x74 category id, +0xB8 item count, +0xBC item cursor, +0xC0 + i*0x44 item id |

Cursor memory: `[0x0181E6D4]` category and `[0x0181E6D8]` item, restored by `MainMenu_UiReset`
when `[0x0181E738] != 0`. The title path clears the flag, so a fresh boot opens on Practice /
Tutorial. Leaving the menu sets it, so returning by request 2 lands on the last item.

### Network task (0x00CF7958, getter 0x004A77E0)

`+0x1C` UI armed (handlers return while 0), `+0xD8` screen id (0 = offline main menu),
`+0x270` online fade flag.

### Input focus

Current name = `[0x013874BC] != 0 ? 0x01463DDC : 0x01415A28 + [0x013874B8]*0x20`. Every check on
these screens needs it to be `""`.

### Fades (manager 0x00CACF34)

Layer n object = `[0x00CACF38 + n*4]`: `+4` duration, `+8` start clock, `+0xC` done,
`+0x10` active, `+0x14` 1 = in / 0 = out.

### CSS UI (`css` = 0x0123EF70 = `[0x012F4858]`)

Per-panel arrays are `[p]` = `+off + p*4` (p = 0 P1 panel, 1 P2 panel). Per-controller arrays
`[c]` use the controller side (0/1).

| Offset | Meaning |
|---|---|
| +0x0 | 1 after setup (offline cancel paths need it) |
| +0xC + char*8 | portrait position (float x, y) |
| +0x20C + char*4 | character selectable |
| +0x954 | flags (training 0x2D; bit 1 = countdown timer mode; 0x100 stage, 0x200 music) |
| +0x960 + p*8 / +0x964 + p*8 | cursor X / Y (float) |
| +0x970[p], +0x978[p] | panel active (display) |
| +0x980[p] | colour phase |
| +0x988[p] | button-settings panel shown |
| +0x990[p] | colour decide animation (40 frames) |
| +0x998[p], +0x9A0[p] | other sub-phases (0 in training, *hypothesis*) |
| +0x9A8[p] | cursor over a UI button (blocks the char confirm) |
| +0x9B0[p] | 1 = button-settings step, 2 = done |
| +0x9B8[p] | panel state: 0 untouched, 1 being edited, 2 decided |
| +0x9C0 / +0x9C8 | stage / music state: 0 pending, 1 active, 2 decided, 4 skipped |
| +0xA0C[p] | highlighted / chosen character id |
| +0xA14[p] | colour 0..23 |
| +0xA1C[p] | button type (1, 2) |
| +0xA2C[p] | style flag |
| +0xAA0[c] | decisions made by controller c |
| +0xAA8[c] | controller mode: 0 idle, 1 char/colour, 2 stage, 3 music, 6 done |
| +0xAB0[c] | panel controller c drives (2 = stage, 3 = music) |
| +0xAB8[c] | controller c joined |
| +0xB28 | all decided |
| +0xB2C | finishing (fade started) |
| +0xB30 | frames since all decided |
| +0xB3C[p] (char/colour) or [c] (stage/music) | input cooldown, acts at <= 0 (60 initial, 25, 30, 45, 6) |
| +0xB44[p] | button-settings L/R lock |
| +0xB64 | ticks since the CSS started (input from 63) |
| +0xD74 | return-to-menu dialog (-1 none) |
| +0xD80[p] | panel is CPU |
| +0x21E0 / +0x21E4 | stage cursor (row/page, column); stage id = `css + 0x1290 + row*0x50 + (col+1)*0xC` |
| +0x2450 | music select object: +0 list index, +4 track |
| +0x2A5C[p] / +0x2A64[p] | colour / char remembered within this visit |

### VS (`vs` = 0x01242558 = `[0x012F4868]`)

`+0` VS animation handle, `+4` challenger, `+8` skip pressed, `+0xC` done, `+0x10` online.

### Battle

Battle scene 0x011B6AE0 (`BattleSceneGet` 0x0055C540). Match state object at `+0x62B7C`:
state `+0x62BAC` (0x0121968C; 3 = Fight), timer `+0x62B94`, rounds `+0x62B80`.

## Automation contract

Common prefix for every screen (`gate`):
`engine+0x2600 == 9 && focusName == "" && (byte[0x00C904B6] & 1) == 0`.
After each press, verify on the next frame by the listed field change. A press that arrives during
a cooldown is **dropped**, not buffered (all checks are edge or repeat checks), so wait for the
ready condition, press for one frame, release, check.

### 1. Title

Publish: `engine+0x10C`, `engine+0x2600`, boot `+0`, `+0x10`, `+0x14`, `+0x18`, `engine+0x25F0`.

Ready: `gate && engine+0x10C == 4 && boot+0 == 3 && boot+0x14 == 0 && boot+0x18 == 0`.

Keys: Confirm (J / pad A), Start (pad Start; Enter is not checked here), raw Space. Avoid Esc and
Backspace/Back: they take the quit path.

Expected: same frame `boot+0x18` 0 -> 1, `engine+0x25F0 = id`. After 50 frames of fade, `boot+0`
-> 6, scene steps to 10, then `engine+0x10C` -> 0x1B when the main menu Init runs.

### 2. Main menu

Publish: `engine+0x10C`, `engine+0x2600`, `netTask+0x1C`, `netTask+0xD8`, `mm+0x08`, `+0x10`,
`+0x38`, `+0x64`, `+0x6B70`, `+0x6B74`, `+0x6B9C`, `+0x6C00`, `+0x6C04`, `+0x6C08`, and for the
current category its `+0x74`, `+0xB8`, `+0xBC`, current item id.

Ready (Top/List): `gate && engine+0x10C == 0x1B && netTask+0x1C != 0 && netTask+0xD8 == 0 &&
mm+0x08 == 0 && mm+0x38 <= 0 && mm+0x64 in {0,1} && mm+0x10 <= 0 && mm+0x6B9C == 1`.
The scene object's `+0x78` (pending loads) also gates the dispatch; it is not published yet (Open
questions). Use the `mm+0x6B98` / counter changes as a heartbeat until then.

Ready (pad assign): same but `mm+0x64 == 2` and no `mm+0x10` / `mm+0x6B9C` condition. It acts on
the frame after the decide.

| Key (active id) | Where | Expected |
|---|---|---|
| Up / Down | Top | `+0x6B74` to the previous/next enabled category, `+0x10 = 3` |
| Confirm or Right | Top | `+0x64` 0 -> 1, `+0x6B9C = 0`; ready again 5 frames later (init tick + 4) |
| Up / Down | List | `cat+0xBC` -1/+1, `+0x10 = 2` |
| Confirm | List, item Training | `+0x64` 1 -> 2, `+0x6C08 = 1`, `+0x6C00 = +0x6C04 = -1` |
| Cancel or Left | List | `+0x64` -> 0 |
| Left (from id 0) | Pad assign | `+0x6C00` -1 -> 0, `+0x6C0C = 1` |
| Confirm | Pad assign, one pick | `+0x64` -> 0x13; next dispatch `+0x38 = 30`, 30 frames later the scene leaves, `engine+0x108 = 6`, `+0x110 = 6`, then `engine+0x10C` -> 6 |

Fresh boot path: Confirm (enter Practice), Down (Tutorial -> Training), Confirm, Left, Confirm.
Hold-to-repeat timing: first move on the press, then on hold frames 12, 16, 20... but the
`+0x10` delay drops repeats that land inside it.

### 3. Training character select

Publish: `engine+0x10C`, `engine+0x2600`, `engine+0x108`, `engine+0x1688`, css `+0x954`,
`+0xB64`, `+0xB28`, `+0xB2C`, `+0xB30`, `+0xD74`, and for p, c in 0..1: `+0xAA8[c]`, `+0xAB0[c]`,
`+0x960/+0x964` (p), `+0xA0C[p]`, `+0xA14[p]`, `+0x980[p]`, `+0x990[p]`, `+0x9A8[p]`, `+0x9B0[p]`,
`+0x9B8[p]`, `+0xB3C[0..1]`, `+0xD80[p]`, `+0x9C0`, `+0x9C8`, `+0x21E0`, `+0x21E4`,
`+0x2450+0`, `+0x2450+4`. Also the portrait table `+0xC + char*8` once per visit.

Let c = local side (`engine+0x1688`, the human's controller side), p = `css+0xAB0[c]`.

`cssGate = gate && engine+0x10C == 6 && css+0xB64 >= 63 && css+0xB28 == 0 && css+0xB2C == 0 &&
css+0xD74 < 0 && (css+0x954 & 2) == 0`.

| Phase (all need cssGate) | Detect | Ready to confirm | Keys and expected change |
|---|---|---|---|
| Char | `AA8[c]==1 && 9B0[p]==0 && 980[p]==0` | `B3C[p] <= 0 && 9A8[p]==0` | Held arrows move `960/964[p]` by 6.0 per frame (moves never wait for the cooldown); `A0C[p]` follows the hit-test. Confirm (or Start) -> `980[p]` 0 -> 1, `B3C[p] = 25` |
| Colour | `980[p]==1` | `B3C[p] <= 0 && 990[p] <= 0` | Down/Up -> `A14[p]` +1/-1. Confirm -> `990[p] = 40`; 40 frames later `980[p] = 0`, `9B0[p] = 1`, `B3C[p] = 30` |
| Button settings (human panel) | `9B0[p]==1 && D80[p]==0` | `B3C[p] <= 0 && B44[p]==0` | Confirm -> `9B0[p] = 2`, `9B8[p] = 2`, `B3C[p] = 30`, then `AB0[c]` -> the other panel, `9B8[other] = 1` |
| CPU panel finish | `9B0[p]==1 && D80[p]==1` | none (automatic next tick) | `9B8[p] = 2`, `AA8[c] = 2` (stage) |
| Stage | `AA8[c]==2` | `B3C[c] <= 0` | Arrows (repeat) change `21E0/21E4`, `B3C[c] = 6`. Confirm -> `9C0 = 2`, `AA8[c] = 3`, `B3C[c] = 45` |
| Music | `AA8[c]==3` | `B3C[c] <= 0` | Confirm -> `9C8 = 2`, `AA8[c] = 6`; next tick `B28 = 1` |
| Finish | `B28==1` | no input | 70 frames -> `B2C = 1` (30-frame fade), done when `B30 > 100`; scene leaves, `+0x110 = 0xE` |

Cooldown traps: the CPU panel's `+0xB3C` is still 60 from the reset when the controller takes it
over, so the first P2 confirm is accepted 60 ticks later. The stage uses `+0xB3C[c]`, which is 30
from the human panel's confirm. Confirm keys here are 3 (J/A), 11 (I/Y), 14 (U/X) and Start; only
send Confirm.

Reaching a character: target cursor = `((x+16)*2/3, (y+24)*2/3)` from the portrait table (the
point the game itself recentres to). Hold the axis keys until both coordinates are within 6.0 of
it, and verify `A0C[p] == target`. Each held frame moves exactly 6.0 per axis, so
frames = ceil(|delta| / 6).

### 4. VS

Publish: `engine+0x10C`, `engine+0x2600`, vs `+4`, `+8`, `+0xC`.

Ready: `gate && engine+0x10C == 0xE && vs+8 == 0 && vs+0xC == 0` plus the battle task being loaded
(not reachable from a fixed address; Open questions). Key: Start or any attack button from the
human side. Expected: `vs+8` 0 -> 1, then 30 frames of fade, `vs+0xC = 1`, scene leaves,
`+0x110 = 0xF`. Not pressing is fine: the VS ends on its own.

### 5. Match

Publish: `engine+0x10C` (0xF), `[0x0121968C]` match state, `[0x01219674]` timer.
Live when `engine+0x10C == 0xF && engine+0x2600 == 9 && matchState == 3`.

## Teleport

`engine+0x2558` (0x00C92908) is consumed by `ModeStart_AssignFromActive` (0x005505A0) only while a
scene is in step 9 (`engine+0x255C == 0`), `OptionMgr+0x1B11F0 == 0` and the request is not 0xC.
After a teardown that takes at least three ticks, it builds:

| Value | Result | Also | Writers seen |
|---|---|---|---|
| 1 | Title loop, boot state forced to 3 (press start) | `Engine_ResetModeAndPlayers` | scene step 7 file error; FUN_0050C750 |
| 2 | Main menu | reset; cursor restore flag set | CSS return dialog 0x0060E760; training pause 0x006D04A0; pause menus 0x0069ACE0, 0x006A2720, 0x006E10B0, 0x006E9DF0; 0x00687B30 |
| 3 | Char select scene, built directly | **mode and players kept** | training pause "character select" 0x006D04A0; pause confirm 0x0069ACE0 (item 0x11) |
| 4 | Story select | | 0x0069ACE0, 0x006CAB00 |
| 5 | Online: local side 0, P1 = active id, P2 = !active, mode 0xF, `Menu_ReturnToNetworkScene` | | InviteSelectPad_Tick |
| 6 | Online variant: same ids + key config applied; no scene built here | | NetTask_Ranked |
| 7 | Replay theater | reset | 0x0069ACE0 |
| 8 | Tutorial UI | | 0x005645D0, 0x006E10B0, 0x0069ACE0 |
| 9 | Char select (same as 3) | | 0x0069ACE0, 0x006A2720 |
| 10 | Legion | | 0x0069ACE0 |
| 0xB | Abyss UI (`+0x110 = 0x22` after setup) | | Result_Resolve, 0x0069ACE0 |
| 0xC | Ignored here (network code) | | Automatch_Tick |
| 0 | Written back by the handler; Task_ExitNetwork also clears it | | |

**Recommended teleport to the training CSS (from the main menu):** on the game thread, inside
the main menu's update (for example from a hook on `MainMenuNet_Dispatch` 0x0070C120 entry), when
the main menu Ready condition holds: `mm+0x6B74 = MainMenu_FindCategory(1)` (0),
`cat+0xBC = index of item 2` (1), `mm+0x6C08 = 1`, `mm+0x6C00 = engine+0x25F0`,
`mm+0x6C04 = -1`, then `mm+0x64 = 0x13`. Everything after that is the game's own code: the
30-frame leave countdown, `MainMenu_StartMode`, `MainMenu_StartTraining` (mode 6, ids, local
side, human flags, training init), `+0x110 = 6`. Only fields the menu itself writes are touched.
Cost: about 31 frames plus the scene change (this is not faster than pressing keys, which need
5 + 1 + 1 + 1 frames of input after the menu is ready; the gain is exactness).

**Direct request alternative (hypothesis, unverified):** from any running scene, call
`MainMenu_StartTraining` 0x0072CA20 (cdecl, no args; it reads `mm+0x6C00/+0x6C04`, so set them
first), then write `engine+0x2558 = 3`. Request 3 does not reset the mode, so the CSS opens in
training. Risks: the main menu's own Leave never runs (`FUN_00550010(0)`, `FUN_004C0D80`), the
training init helpers run while another scene still exists, and the request waits for the
system manager's `+0x2C` object (sound/stream, *hypothesis*). Test from the main menu first.

**CSS fast path (hypothesis; superseded by Scenes.md Teleport design, which also skips the CSS scene entirely):** while `AA8[c] == 1`, write `A0C/A14` for both panels,
`9B0[p] = 2`, `9B8[p] = 2`, `980[p] = 0`, the stage cursor, `9C0 = 9C8 = 2`, `AA8[c] = 6`. Next
tick `CssUi_AllDecided` sets `B28`, and `CSS_FinishToMatch` copies the CSS fields into the player
blocks. It skips `CssUi_ConfirmSide`'s OptionData colour memory and the button-type fields
`+0xA1C/+0xA24` (keep their reset values). Untested.

Never write the request outside step 9, and never from another thread: the handler and every
scene step run on the game thread inside the task tick.

## Verified in-game (2026-11-11)

The mod's automation feed (`src/Core/Automation.cpp`, on only when the test control tool bbcfctl asks) publishes
this contract every frame, and `bbcfctl/sections/go-main-menu` + `go-training` drive the whole
path with it: cold launch to a live training round in 31 s, every press landing on the first
ready frame and verified by the field it changes.

- **Boot skip.** The mod redirects the call at 0x005F8959 and, on the first boot tick, moves
  `boot+0` to 3. The first state is not always 0: on the dev install the ESRB state never runs and
  the first tick is already state 1 (corporate logo), frame 0. Skipping from any pre-title state
  at frame 0 is safe because each state creates its logo or movie on its own first tick. The title
  is up about 150 frames after the first rendered frame.
- **Title.** Keyboard Return is accepted at the title (whatever maps it; not traced). Idle 1800
  frames -> attract movie, as documented.
- **Main menu.** `netTask+0x1C` is 1 and `+0xD8` 0 on the offline menu. The Ready expression
  (without the scene `+0x78` term) was right for every press: Confirm, Down, Confirm, Left,
  Confirm all landed on the first ready frame. Category id of Practice = 1, item id of Training
  Mode = 2. First ready about 1.9 s after the scene appears on a cold boot.
- **Character select.** Phases decode as documented: Character -> Colour (40-frame animation) ->
  Button settings -> the controller moves to the CPU panel with the 60-frame initial cooldown ->
  Character -> Colour -> Stage -> Music -> all decided. First ready 4.4 s after the scene appears
  on a cold boot (load + the 63-tick gate).
- **VS.** A skip press before the battle has loaded is dropped silently (vs+8 stays 0). Pressing
  until vs+8 == 1 took 8 presses / 4.3 s on a cold boot.
- **Match.** matchState reaches 3 about 2.7 s after the scene becomes 0xF.
- **Direct teleport (title -> character select): works.** From the title's first ready frame:
  `mm+0x6C00/+0x6C04` = pad picks, call `MainMenu_StartTraining` 0x0072CA20 (or the versus setup
  0x0072CD00), `engine+0x2558 = 3`. The request handler tears the title down in 4 frames and
  builds the character select; the main menu is never loaded (saves about 2.8 s). Training then
  works normally (Training Setup menu lists both characters, round goes live); versus opens with
  both panels live. Not yet checked: returning to the main menu from a match started this way
  (request 2 has to build a menu that was never initialised). Used by the mod's BootInto
  setting and automation boot=2/3 (`src/Core/Automation.cpp` DirectToCharSelect).
- **Character targeting: works.** Writing the panel's cursor to the recentre point
  `((x+16)*2/3, (y+24)*2/3)` from the portrait table makes the game's own hit-test pick that
  character on the next tick. Checked for every id 0..34 (bbcfctl `check-css-targets`, 2 s
  for all). Id 35 (Jubei) has `css+0x20C[35] == 0` on the dev install: `+0x20C[char]` is the
  unlocked table (the game draws the padlock icon 0x5E over a portrait whose entry is 0 while
  `+0x30C[char]` is set), so the command refuses it, as the game would.
- **Hurry (automation only).** Zeroing the waits between presses keeps every phase intact:
  main menu `+0x10` (to 0) and `+0x38` (to 1); CSS `+0xB64` (to 63), `+0xB3C[0..1]` (to 0),
  `+0x990[0..1]` (to 1: the colour is committed when it reaches 0), `+0xB30` (to 69 once all
  decided). Character select from first ready frame to all decided: 1.6 s instead of about 6 s,
  colours committed correctly.
- **Timeline of a cold automated boot to a live training round (19.7 s, of which ~5 s is
  Steam):** game startup load 4.1 s (frames 1-160), title 0.06 s, character select load 3.3 s,
  picks 1.6 s, finish 0.5 s, VS / battle load 3.4 s, round intro 2.8 s.

## Online Lobby confirmation (mod)

`src/Game/OnlineLobbyConfirm.cpp`, setting ConfirmOnlineLobby (default 1). Item 0x12 (ONLINE
LOBBY) in MainMenu_OpenKeyConfig 0x0071A5A0 asks net request 8 (lobby connect) at once; a
misclick means minutes of "Obtaining server information". The mod:

- hooks the entry of 0x0071A5A0 (6 bytes `55 8B EC 83 EC 0C`; one caller, no branch into them).
  Item 0x12, not via id 11, unlocked (0x0070E4A0) and net state `*0x004A40A0() == 0 or 3` (the
  game's own gate for the lobby case) and no window open -> opens the shared message window
  (MsgParams_Init + MsgParams_SetYesNo, text id `BBCFIM_OnlineLobbyConfirm`, buttons
  `BBCFIM_Yes` / `BBCFIM_No`; cursor starts on No) and returns without deciding;
- hooks the entry of MainMenu_ListTick 0x0071A0D0 (`55 8B EC 83 EC 44`): while the window is open
  the tick is skipped; on the frame it closes, answer 1 calls the original 0x0071A5A0 (vanilla
  decide), anything else (No, Back, a lost answer) stays in the menu with `mm+0x10 = 4`;
- the texts come from ModGameText (hook on Localize_Helper 0x006B2070, shared with SignInRetry).

The window answers the same controller the main menu reads (id -100 = `engine+0x25F0`), so a
second pad that cannot move the menu cannot answer either (vanilla behaviour, checked in-game).
Verified 2026-12-26 on a TestLink copy: keyboard and pad, Yes (lobby connect starts, catalog/
get_area requests), No and Back (menu unchanged), setting 0 = vanilla, Player Match unaffected.

## Open questions

| Question | How to settle | Blocks |
|---|---|---|
| The main-menu scene object (`+0x78` pending loads) has no fixed address | Hook slot 5 0x0072AA40 and publish ecx, or publish a "dispatch ran" counter from a hook on 0x0070C120 | exact main-menu Ready |
| Meaning of `engine byte+0x106 bit 0` | Log it on title/CSS/VS; set when a system overlay is open? | all gates |
| Fade layer fields `+8` / `+0xC` (clock vs frames, who sets done) | Map the fade task tick | exact title/VS frame counts |
| `+0x998/+0x9A0[p]` and the `+0x2A44` timer stay 0 in training | Log during a CSS visit | CSS Ready |
| Main menu after a direct teleport (request 2 builds a never-initialised menu) | Start training via BootInto, pick Main Menu in the training pause | BootInto robustness |
| VS skip gate needs the battle task (`priority 0x8000002`) `+0x83D4 == 3` | Find the battle task pointer (BattleScene task) and log it | VS skip timing |
| Renames: 0x00643B40 -> UiWorkHolder_Get, 0x005505A0 -> SceneController_ProcessRequest, 0x005F8790 -> SCENE_CTitleLoop_Leave, 0x0054F9B0 -> SCENE_CBase_Step, 0x0071A5A0 -> MainMenu_DecideItem | Agree, then rename in every doc at once (names here keep the existing ones to avoid conflicting rows) | archive readability |
