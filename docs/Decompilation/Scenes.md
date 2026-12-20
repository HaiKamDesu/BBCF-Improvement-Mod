# Scenes: the scene machine, every scene id, the match pipeline and teleport points

Status 2026-11-11: **mapped for teleports** (read-only pass over the decompile, the assembly and
the vtables read from BBCF.exe; nothing in this file is verified in-game yet unless it says so).
Companion to [Menus.md](Menus.md), which maps the title -> main menu -> training CSS -> VS -> match
path for key-press automation and holds the verified results. This file covers what Menus.md does
not: every scene the controller can build, how the character select hands its picks to the
battle, the battle's own load, the in-match phases (round intro), the post-match routing, and a
design for jumping straight to any of them ("teleport points").

All addresses are absolute VAs (image base 0x00400000). Engine = `GetCharSelectStruct()` =
0x00C903B0. "Block s" = player block `engine+0x118+s*0x710`; "slot s" = live slot block
`engine+0x1648+s*0x20` (Palettes.md). `css` = 0x0123EF70, `mm` = 0x0128C044.

## Summary

**How a scene changes.** Tasks live in one list sorted by ascending priority (`TaskList_Create`
0x00407110 inserts by `task+0x10`). The scene controller task (`CSceneController`, vtable
0x0094E498, created at boot by 0x004840E9 with priority **0x1006001**) therefore runs **before**
the scene task (priority 0x8000001) in every tick. Each tick it (1) runs the scene-request handler
0x005505A0, then (2) if no 0x8000001 task exists, `engine+0x110 != 0xFFFF`, `engine+0x2558 == 0`,
the ranked object `[0x00CF7758]+8 != 9` and `FUN_006C3E10() == 0`, builds
`SceneFactory_Create(engine+0x110)` and resets `+0x110 = 0xFFFF`. A scene leaves when its step-10
Leave writes `+0x110` and sets `scene+0x14 = 2` (task kill). Because the controller already ran
earlier in that tick, the earliest the next scene can be built is the **next** tick: the mod's
EndScene hook sees one frame where the old scene is at step 10 (`engine+0x2600 == 10`) and
`+0x110` holds the next id. Overriding `+0x110` there redirects the transition (*hypothesis:
assumes one game tick per EndScene; Open questions*).

**Scene requests** (`engine+0x2558`, Menus.md Teleport) tear every scene and battle task down and
set `+0x110 = 0xFFFF`; only values 1-5 and 7-0xB then build something. Any other non-zero value
except 0xC is a **pure teardown**: the handler runs its three teardown states, builds nothing,
and clears the request. Only network code reads the field besides the handler (Task_ExitNetwork
tests 0xC, NetTask_Ranked tests != 0). A teardown request followed by a `+0x110` write is the
generic "go to scene X from anywhere" primitive.

**Character select -> battle.** `CSS_FinishToMatch` 0x00612530 (CSS Leave) is the only place the
offline CSS picks become match state. It copies the CSS widget fields into the player blocks
(character, colour, per-character option, style, button profile, Stylish flag), applies each
side's button profile to its controller's key config, builds both slot blocks with the game's
builders, rolls the pair's default stage and BGM, then overrides them with the CSS stage/music
picks unless the stage/music panels were skipped (`css+0x9C0 == 4`), and sets `+0x110 = 0xE`. It
reads only static objects (the CSS object and the engine), so it can be called with no CSS scene
alive; its scene argument is only written (`scene+0x14 = 2`).

**VS -> battle.** The VS scene starts the battle loader (`SCENE_CLoadTask`, priority 0x8000002)
early so loading overlaps the VS animation; the battle scene's Init creates the loader itself
when none exists, then its steps 4-7 wait for it. The attract demo (title -> battle, scene 0xF
directly) and Extra (0x16 -> 0xF) already go straight into a battle without a VS scene, so
skipping VS is a path the game itself uses.

**Round intro.** Match phase `ms+0x30` (ms = battle scene + 0x62B7C, phase at 0x0121968C): 0
character intros, 1 in-battle story event, 2 round call ("Rebel 1" then "Action"), 3 fight, 4-6
round/match end, 7 leave. **Training never plays an intro**: its mode setup sets match flag 4 and
`MatchState_SetupForMode` puts the phase at 3 on the battle's first frame. The ~2.7 s between
scene 0xF and phase 3 in training (Menus.md timeline) is the battle load, not an intro. Versus
starts at phase 0; Start skips phase 0 (character intros) only.

**After a match.** Battle Leave 0x00568E90 routes by mode. Offline versus: a draw goes straight to
the CSS; a win fills the result object 0x01241A1C and goes to the Winner scene 0x10, whose result
menu picks 0xE (rematch), 6 (CSS) or 0x1B (main menu); `Result_Resolve` 0x00628760 applies it.

## Functions

Conventions checked against the assembly (`ret N`, first ECX use). "fastcall(x)" = ECX, no stack
args, plain `ret`. Names follow Menus.md where a row already exists (renames in Open questions).

### Scene machine and tasks

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00407110 | TaskList_Create | 115 | L2 | thiscall(list, factory**, priority), ret 8. Walks the list to the first task whose `+0x10` (priority) is greater, calls the factory's slot 0 to construct, sets `task+0x10 = priority`, `+0xC = serial`, `+0x14 = 0` (alive), inserts before that task. List is ascending by priority, so lower priority values run first. |
| 0x00407190 | TaskList_Find | 50 | L1 | thiscall(list, matcher*), ret 4. Returns the first task the matcher accepts (`AA_TaskSerchEngine_PriorityEqual` / `PriorityMask` with the priority at matcher+4), 0 if none. |
| 0x004836E0 | SceneController_FactoryCreate | 112 | L1 | Factory slot 0 (vtable 0x008A649C), `operator_new(0x24)` + ctor 0x00550490. Created once at boot by the call at 0x004840E9 with priority 0x1006001 (scenes use 0x8000001, the battle loader 0x8000002, so the controller runs first in every tick). |
| 0x00550490 | CSceneController_ctor | 111 | L1 | fastcall(this). vtable 0x0094E498 (slot 0 dtor 0x00550500, slot 1 `SceneController_Update` 0x00550F30); `+0x18` request state = 0, `+0x20` file error = 0. |
| 0x0054F9B0 | SCENE_CMatchResult_Step | 745 | L1 | (Menus.md.) Addendum: step 10 calls Leave and returns **without** advancing; the Leave's `scene+0x14 = 2` is the task kill. Step 4 calls slot 8, step 5 slot 9, step 6 slot 10, step 7 slot 3: the battle scene uses these four for its load (other scenes point them at the no-op 0x00507460). |
| 0x00550CF0 | SceneFactory_Create | 403 | L1 | (Menus.md.) An id with no case (0, 7-0xA, 0x17, 0x21, 0x23-0x25, > 0x29) builds nothing; the controller still resets `+0x110 = 0xFFFF`. Id 0x20 (AdvCtrTask) is created with priority 0x8000000 instead of 0x8000001. |
| 0x005505A0 | ModeStart_AssignFromActive | 1857 | L1 | (Menus.md, the request handler.) State 1 also calls `Scene_ReturnToMenu` 0x00647CC0 and a UI-holder reset (0x00643470 for request 6, else 0x00643360), kills masks 0x8000000 and 0x2000000, `+0x110 = 0xFFFF`. State 3 builds per the table in Menus.md; **an unlisted value builds nothing** and only runs 0x004C1310 / 0x004C12C0 (every value except 6 runs these) before clearing `+0x2558`. Requests 1, 2, 7 reset mode and players; 3, 9 and unlisted values keep them. |
| 0x00550010 | Scene_StopSounds | 155 | L1 | cdecl(int all). `Sound_StopCategory` on (0,3) (1,3) (0,4) (1,4) (0,5) (1,5) (0,10) (1,10) (0,2) (1,2) (2,2) (2,9) (0,0xC) (1,0xC), plus (2,0) when `all`. Every scene Leave calls it (CSS with 0, VS/battle/Winner/title with 1). |
| 0x004C0C20 | Sound_StopCategory | 126 | L1 | cdecl(group, n). Maps (group, n) through `Scene_ModeMap` to one of 17 sound handles in the table at 0x00EBFFF8 and calls its slot 0x20(1) (stop). n == 0 also runs 0x004C0D80. |
| 0x004C0D80 | Sound_StopStreams | 136 | L1 | cdecl(), returns 1 if anything stopped. Stops the two stream handles at `[0x004C0F20()]+0x10` and `+0x20` (*hypothesis: BGM / voice streams*). |

### Main-menu mode setups (the targets of `MainMenu_StartMode` 0x0072A3B0)

All of these take no stack argument and end in a plain `ret` (or a tail jump); several copy ECX
into ESI and pass it on to `MainMenu_ApplyPadAssignment` 0x0072D060, which does not use it, so
they are called as cdecl() (verified for 0x0072CA20 and 0x0072CD00 by the mod's BootInto).
Every one except the Abyss setup first runs `MainMenu_ApplyPadAssignment` (ids from
`mm+0x6C00/+0x6C04`), and every one clears both player blocks (`+0 = 0`, `+0x524 = 1000`, `Engine_ClearPlayerBlock`) and both slot blocks
(`+0x1C = 100`).

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0072CA20 | MainMenu_StartTraining | 315 | L1 | (Menus.md.) Item 2. Mode 6. Training init = `Training_InitMenuDefaults` 0x006CC910 (TRI_MemorySave, TRI_EsPowerUpTime, TRI_JubeiPowerUp) and `TrainingDisplay_Init` 0x00510120 (TRI_VrKeyInfo / TRI_VrKeyType / TRI_InputInfo); training state object 0x01792D10 (getter 0x006D0490). `+0x110 = 6`. |
| 0x0072CD00 | MainMenu_StartVersus | 489 | L1 | Item 3. Mode 5. Local side, `Engine_SetSideHuman` for the local side and for each side with a pad pick (so both human when both picked). Both blocks `+4 = OptionData+0xBB9C` (game version/ruleset the roster and stage picker key on). `+0x110 = 6`. |
| 0x0072C460 | MainMenu_StartArcade | 345 | L1 | Item 8. Mode 1, both blocks `+0xC = 1` (ladder kind arcade), `+0x5E4 = 0`. `+0x110 = 6`. |
| 0x0072C760 | MainMenu_StartScoreAttack | 349 | L1 | Item 0xB. Mode 1, ladder kind 2. `+0x110 = 6`. |
| 0x0072C8C0 | MainMenu_StartSpeedStar | 345 | L1 | Item 0xE. Mode 1, ladder kind 6. `+0x110 = 6`. |
| 0x0072C5C0 | MainMenu_StartMode_8 | 410 | L1 | Item 9 (Challenge). Mode 8, P1 = active id, P2 = !active, `engine+0x16A0 = 1`, `+0x169C = 0`, challenge state 0x0069EE10 / 0x006A1790, `+0x25D0 = 1`, `TrainingDisplay_Init`. `+0x110 = 6`. |
| 0x0072CB60 | MainMenu_StartMode_7 | 413 | L1 | Item 1 (Tutorial). Mode 7, side 0 human, `engine+0x169C = 1`, tutorial object `[0x006E03D0()]+0x24 = 1`, `TrainingDisplay_Init`. `+0x110 = 0x1C` (TutorialUI). |
| 0x0066E5F0 | ModeStart_AssignFromActive_16 | 439 | L1 | Item 10 (Abyss), stdcall(localSide), ret 4. Mode 0x10, block 0 `+0x534/+0x538` from 0x012F5108/0x012F510C, Abyss state object 0x00672640. `+0x110 = 6`. Also used by request 0xB. |
| 0x0070E120 | MainMenu_GetFlag8258 | 7 | L2 | fastcall(mm): `mm+0x8258`. Non-zero -> `MainMenu_StartMode` starts nothing (*meaning unknown*). |
| 0x0070E650 | MainMenu_IsBackToTitle | 7 | L2 | fastcall(mm): `mm+0x825C` (set by Cancel on the category column). Non-zero -> boot state 3 and `+0x110 = 4` (title). |

### Character select -> match

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00612530 | CSS_FinishToMatch | 1911 | L2 | fastcall(scene), ret; ECX is only written (`scene+0x14 = 2` at 0x00612C99). `BattleScene+0x83E59 = 0`. `css+0x954 & 0x20000` -> skip to the end. **Offline**, per side s: unless mode 1 with the panel not human-decided: `block+0x528 = css+0xA0C[s]` (records "changed" for mode 1), `+0x52C = css+0xA14[s]`, `+0x53C = css+0xA2C[s]` when `css+0x954 & 8`, `+0x5E4 = 1`, `+0x530 = css+0x1090+(char+s*0x40)*4`; then if `css+0x9B0[s] == 2`: `+0x534 = (css+0xA1C[s] == 2)`, `+0x538 = (css+0xA24[s] == 1)`, `[0x004783C0()+0x80F8+profile*4]++` (stats), `ApplyPadKeyConfig_SetB(engine+0x25F4[s], profile)`, keyboard set too when that id is 0, `engine+0x25E0[id] = profile`. **Online**: local side's key config only, then Battle_SetupOnline / Desc_ApplyToLiveSlots, `+0x110 = 0xE` (or 0x29). Then by mode: 1 (ladders) -> human-side ladder setup (`Slot_BuildSinglePlayer`, its own `+0x110`); 0x10 (Abyss) -> `+0x110 = 0x22`; 0x11 -> slots, stage 0x15, BGM 0x3C, `+0x110 = 0xE`; **every other mode (5, 6, 8...)**: both human -> `Slot_BuildFromCss(0/1)`, both `block+0xC = 8`; else `Css_MirrorBumpChallenge`, `Slot_BuildFromCss(local)`, `Slot_BuildFromCss_NoHuman(!local)`; `Slot_RollVariantAndStage(SharedSelectRng & 1)`; if `css+0x9C0 != 4`: stage `CssUi_GetChosenStage` (0x200 = keep), BGM `MusicList_GetSelected(css+0x2450)` (0x100 -> random, 0x200 = keep) -> `Engine_SetBgm`; mode 5 with both human + option -> replay header capture; play-count stats for modes 8/6/5 (`PlayStats_CountModePlay(1, 3/2/9, -1)`); `+0x110 = 0xE`. Always: `Scene_StopSounds(0)`, `Sound_StopStreams()` unless the next scene is 0xB/0xC/0xD. |
| 0x004815A0 | Slot_BuildFromCss | 333 | L2 | thiscall(engine, s), ret 4, returns 1. Slot s = {char = block+0x528, variant 0, colour = +0x52C, option = +0x530, human 1, style = +0x53C (0 in modes 1 and 3), +0x18 = 0, +0x1C = 100}. Mode 0x10 extra Abyss bookkeeping. |
| 0x00480020 | Slot_BuildFromCss_NoHuman | 172 | L2 | thiscall(engine, s), ret 4. Same with `+0x10 = 0` (CPU) and the style copied in every mode. |
| 0x004818D0 | Slot_RollVariantAndStage | 219 | L2 | thiscall(engine, s), ret 4. `engine+0x168C = PickRandomStage(slot[s].char, slot[!s].char, block[s]+4)`; `engine+0x1690 = Bgm_DefaultForPair(slot[s].char, slot[!s].char)` (written directly, not through Engine_SetBgm); variant bits `slot+4` from SharedSelectRng (opposite on a mirror). |
| 0x00476360 | PickRandomStage | 141 | L1 | thiscall(roster = 0x00475300(), charA, charB, version), ret 0xC. Random stage for the pair. |
| 0x00476070 | Bgm_DefaultForPair | 741 | L2 | thiscall(roster, charA, charB), ret 8 (ECX unused). Mirror -> 0x34; named rival pairs -> 0x24..0x31, 0x3F; two groups of characters -> 0x37 / 0x38; else `[0x008A08C8 + charB*4]` (charB's own theme). |
| 0x004769C0 | MessageQueuePost | 306 | L1 | thiscall(roster = 0x00475300(), char, version), ret 8. **Misnamed: "is this character selectable"** (DLC / unlock checks per char id; version < 0 -> 2). The CSS fills `css+0x20C[char]` from it and the attract demo picks only characters it accepts. Roster `+0x2C00` = character count. Name kept: it is `ADDR_MessageQueuePost` in GhidraDefs.h. |
| 0x0047FF60 | Engine_SetBgm | 180 | L2 | thiscall(engine, bgm), ret 4. `engine+0x1690 = bgm`; only online or in mode 0xB (replay theater), an old replay (version < 4) gets ids > 0x22 bumped by one. Offline it is a plain store. |
| 0x0060A340 | CssUi_GetChosenStage | 128 | L2 | fastcall(css), ret. Stage under the stage cursor: `css+0x1290 + css+0x21E0*0x50 + (css+0x21E4+1)*0xC` (table built by the CSS setup); 0x100 -> random from the CSS stage list (`CharSelect_RandomChar` 0x0060A1C0, misnamed: it picks from `css+0x21F8[0..css+0x2444)`, default 0x18); stage 6 has two variants 0x5E / 0x5F by `css+0xA48` (1 / 2), or 1% / 1% at random when `+0xA48 < 0`. Returns 0x200 for "default". |
| 0x004E92F0 | MusicList_GetSelected | 13 | L2 | fastcall(list), ret. `list[list[0]*5 + list[1] + 3]` = entry `list+0`'s track for sub-index `list+4`. |
| 0x004E9300 | MusicList_Reset | 100 | L2 | fastcall(list). `+0 = +4 = 0`; 0x47 entries of 5 dwords from `+8`: {-1, -1, -1, 0, 0}; `+0x594..+0x5A8 = 0`. Run by `CssUi_Reset` on `css+0x2450`: **after a reset the selection reads entry 0's track = -1**. |
| 0x004E6980 | MusicList_Clear | 11 | L2 | fastcall(list): count `+0x594 = 0`. |
| 0x004E6A20 | MusicList_AddDefault | 104 | L2 | fastcall(list). Adds (or refreshes) entry {group 0x45, track 0x200 = "pair default", active 1}. |
| 0x004E8210 | MusicList_AddRandom | 104 | L2 | fastcall(list). Entry {group 0x46, track 0x100 = random, active 1}. |
| 0x004E6A90 | MusicList_AddAll | 5947 | L1 | thiscall(list, unlockAll). Adds the track entries (group = character theme index, two tracks per entry, unlock-gated by 0x00485AD0 / 0x004859A0 unless `unlockAll`). |
| 0x0060A1B0 | CharSelect_Random | 11 | L2 | fastcall(css): tail-jumps to 0x004E9220 on `css+0x2450`. **Misnamed: random music track**, not a random character. |
| 0x0060A270 | CharSel_IsTypeB | 23 | L2 | (Controllers.md.) Button profile: `css+0xA1C[s] == 2`. |
| 0x0060A290 | CharSel_GetOptionA24 | 29 | L2 | (Controllers.md.) `css+0xA24[s] == 1` -> `block+0x538`, read in battle per character object (*likely the Stylish flag*; strings `chsele_button_txt_stylish.hip`, `CharSelect0007_Stylish_Title`). |
| 0x0047F470 | Net_IsOnlineMatch | 12 | L2 | cdecl(), ret: `netTask(0x004A77E0)+0x270`. Called with ECX = engine by most callers but does not use it. Every "offline vs online" branch on this path tests it. |
| 0x0047F5D0 | Engine_BothSidesHuman | 170 | L2 | fastcall(engine), ret. `engine+0x104 & 0x20000` -> 0, else `block0+0 == 1 && block1+0 == 1`. |
| 0x0047DCC0 | Engine_HumanSides | 66 | L2 | fastcall(engine), ret: 0 only P1 human, 1 only P2, 2 both, -1 none. |
| 0x004EE8C0 | PlayStats_Get | 6 | L2 | cdecl(): 0x00F4B190. |
| 0x004EE8D0 | PlayStats_CountModePlay | 252 | L1 | thiscall(stats, kind, mode, value), ret 0xC. Play-count bookkeeping (kind 1 = offline modes 2/3/5/6/9/..., kind 2 = online). No effect on the match. |
| 0x004A2BF0 | Resume_SaveKind3 | 48 | L2 | stdcall(sceneId), ret 4 (ECX unused). `engine+0x16A8 = 3`, `+0x16B0 = sceneId`, then `CharSelectConfigCommit` 0x0047D910 (fires the mod's GetPaletteIndexPointers hook). CSS Init and VS Init call it in modes 5 and 6 (0x004A2B40 in mode 1, 0x004A2B70 in modes 7/8). |
| 0x004800D0 | Slot_BuildRandomPair | 319 | L1 | fastcall(engine) (Palettes.md). Attract demo: two different selectable characters, colour 0, stage from `PickRandomStage(..., 2)`, BGM via `Engine_SetBgm(Bgm_DefaultForPair)`. Called by the title Leave in boot state 5, which then sets `+0x110 = 0xF` directly. |

### VS, battle load and match phases

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0061BBB0 | SCENE_CVSInfo::Init | 10258 | L1 | (Menus.md.) Re-entered every frame of step 3 until done. First entry: `+0x10C = 0xE` (mod hook GetGameStateVersusScreen at 0x0061BBDE), resource reset 0x0054FE30, offline resume save per mode (5/6: `Resume_SaveKind3(0xE)`), VS object clear 0x0061F5D0; then `VsInfo_CreateLoadTask` once (`vsInit+0xC8` latch); then waits for the loader's `+0x83D4 == 2` before allocating the VS portrait/name files. |
| 0x0061F580 | VsInfo_CreateLoadTask | 68 | L2 | cdecl(), returns 1. `TaskList_Create(SCENE_CLoadTask_Factory, 0x8000002)`, `LoadTask_Request(task, 0)`, `task+0x83D0 = 0`. |
| 0x00557360 | LoadTask_Request | 26 | L2 | thiscall(loadTask, phase), ret 4. `+0x83D4 = 1` (requested), `+0x83D8 = phase`. The loader reports 2 (*hypothesis: headers/VS assets ready*) and 3 (done). |
| 0x0061B720 | SCENE_CVSInfo_Leave | 219 | L1 | (Menus.md.) Offline: mode 1 or 5 with a challenger (`vs+4`) -> `+0x110 = 6` (mode 5 also clears both `+0x5E4`); mode 0x10 -> Abyss hooks; else `+0x110 = 0xF`. Online: 0xF unless `vs+0x10`. `Scene_StopSounds(1)`. |
| 0x0056F360 | SCENE_CBattle_Init | 444 | L1 | Slot 2. `+0x10C = 0xF`, `+0x1694 = +0x16A4 = 0` (mode 1 sets `+0x1694`), clears `+0x169C` unless mode 7 and `+0x16A0` unless mode 8, resource reset 0x0054FE30, **creates the loader (`TaskList_Create` 0x8000002 + `LoadTask_Request(0)`) if none exists**, mode 5 replay header capture, `scene+0x70` = 0 (mode 5) / 4, `scene+0x2C++` (runs once). |
| 0x0056F0E0 | SCENE_CBattle_WaitLoad | 112 | L2 | Slots 3 and 8 (steps 7 and 4), fastcall(scene). Advances when the loader's `+0x83D4 == 3`. |
| 0x0056BFE0 | SCENE_CBattle::PreloadSprites | 12486 | L1 | Slot 9 (step 5) (Palettes.md). |
| 0x0056F520 | SCENE_CBattle_RequestLoadPhase1 | 60 | L2 | Slot 10 (step 6), fastcall(scene). `LoadTask_Request(loader, 1)`, advance. |
| 0x00568E90 | SCENE_CBattle_Leave | 2742 | L1 | Slot 6 (Palettes.md "ExitRouter"). Winner slot = `BattleScene+0x62BC0` (-1 draw). Online -> result object, `+0x110 = 0x10` (or 0x29). `scene+0x68 != 0` -> `+0x110 = 0xE` (restart same match). Offline by mode: **1** `FUN_00569990` (arcade ladder: next stage / 0x14 / 0x15 / 0x20); **5** both human: win streak `block+0x6C8`, wins `+0x6CC`, matches `+0x6D0`, winner becomes local side; draw -> `+0x110 = 6`, win -> result object {kind 0, winner char, loser char, winner slot, `+0x12C` presentation} and `+0x110 = 0x10`; **6** training quick change (`[0x01792D10]+0x1B618`): new characters from TRI_QuickChangePlayer/Enemy, colour 0 for a changed character, 1 to break a mirror, `+0x110 = 0xE`; otherwise falls into mode 8; **8** (and 6) both `+0x5E4 = 0`, `+0x110 = 6`; **7** tutorial -> 0x1C or 0xE; **0xB** -> 0x1A; **0xC** (attract demo) -> title or Ranking (5); **0x10** Abyss routing (0x22 / 0x1B / 0x10); **0x11** -> 6; mode 3 builds Winner or CSS tasks directly; **any other mode** (e.g. 0, 0xD) -> boot state 3, `+0x110 = 4` (title). Then stats (0x0040E470), `Scene_StopSounds(1)`. |
| 0x0055F6F0 | MatchState_Init | 68 | L1 | fastcall(ms) (Palettes.md). `MatchState_Reset` (mod hook GetMatchVariables inside it at 0x0055F67F) then `MatchState_SetupForMode`. |
| 0x00561E20 | MatchState_SetupForMode | 3254 | L1 | fastcall(ms). Rounds `ms+4`, time `ms+0x14`, flags `ms+0` per mode: online with option -> `|6`; **mode 5 -> `|0x20`** (challenger may join; `|1` when time is infinite); **mode 6 -> `|7`**; 7 -> `|0x403`; 8 -> `|0x803`; 0xC -> `|7`; 4 story -> `|0x200` and intro skipped (`local_30`). Then: **flag 4 -> phase 3 at once** (camera 3 and 5, HUD "CockpitBase15NoAction", `ms+0x4C = 1`); story -> phase 2 sub 1; attract (char 0x24 in a slot) / no event -> phase 0; event id >= 0 -> phase 1. |
| 0x00561720 | MatchPhase_Dispatch | 1489 | L1 | fastcall(ms) (Palettes.md). Mode 0xC: demo quit on any press -> phase 7. Flag 0x20: challenger join -> phase 7. Unless `ms+0 & 0x1000` or `engine byte+0x106 bit 0`: phase 0 `MatchPhase_Intro`, 1 `MatchPhase_Event`, 2 `MatchPhase_RoundCall`, 3 `MatchPhase_Fight` 0x0055F780, 4 0x00563860, 5 0x00563370, 6 0x005645D0. Draws "EVENT SKIP [Start]" in phase 1 sub 2 / phase 6 sub 0. |
| 0x0055EFE0 | MatchPhase_Intro | 531 | L2 | fastcall(ms), phase 0, sub `ms+0x34`. **0: while battle object `0x0123A9D8` (`FUN_00565FA0`) `+0xD4` bit 0x10 is set the character intros play here** (verified: sub 0 for ~17 s, Hakumen vs Jin); skip press (`MatchIntro_SkipPressed` 0x55EBF0) -> `ms|0x20000`, `Fade_StartOut(30)`, sub 2; bit clear -> local side's controller vtable +0xB0, `engine+0x2564 = 0`, camera 4, sub 1. 1: intro still running (`BattleScene` 0x0055C910) + skip -> fade out, sub 3; otherwise phase 2 (one frame when the intros already ended). 2: wait the fade if `0x20000`, clear `+0xD4` bit 0x10, `FUN_00565D60(0, 0, 0x500)` (actors to stance), free DLC voice ids `ms+0x60/+0x64`, `Fade_StartIn(20)`, camera 4, sub 1. 3: wait the fade if `0x20000`, camera 3 if still playing, `Fade_StartIn(20)`, phase 2 sub 1. |
| 0x0055EBF0 | MatchIntro_SkipPressed | 397 | L1 | fastcall(ms), ret. Focus "" (offline), then for each human side: menu-wrapper Start (action 5) just pressed (ignored offline when 0x0047F780 or the replay-capture flag), or the battle input flags 0x1000/0x2000/0x4000/0x8000. |
| 0x005649A0 | MatchPhase_Event | 1230 | L1 | fastcall(ms), phase 1: in-battle story/arcade event `ms+0x58` from the table at `[0x0074CAE0()]+0xB8FC`; Start skips (fade 30). Ends in phase 2 sub 1, or phase 3 in tutorial/challenge. |
| 0x005643E0 | MatchPhase_RoundCall | 368 | L1 | fastcall(ms), phase 2. Sub 0: 15 frames, `Fade_StartIn(30)`, sub 1. Sub 1: after the fade, announce 0xB ("Rebel": round 1, creates HUD "CockpitBase15"), 0xD (later rounds), 0xE (tutorial, flag 0x400) or 0xF (challenge, 0x800) via 0x00561D10; sub 2. Sub 2: announce 0xB finished -> 0xC ("Action"); announce 0xC..0xF finished -> camera 5, **phase 3**. |
| 0x00563860 | MatchPhase_RoundEnd | 2909 | L1 | fastcall(ms), phase 4. Sub 0: counts `ms+0x54`, waits the finish announce (`MatchAnnounce_IsPlaying`), then match over (`ms+0x3C == 0`) or sub 1 (~3.9 s after a time-out, not skippable). Sub 1: waits 0x0055C950 or 600 frames. Sub 3: **winner's pose; Start (`MatchIntro_SkipPressed`, unless `ms & 0xC00` or arcade 0x0047F880) -> `ms+0x48 = 0`, sub 4**. Sub 4: 31 frames, `ms|0x20000`, `Fade_StartOut`, sub 5, then the next round (`Round_Next` 0x00562B40) or phase 7 - phase 5 is skipped on this path (verified). End of match: stats into the local block `+0x71C..+0x72C`. |
| 0x00563370 | MatchPhase_RoundResult | 1189 | L1 | fastcall(ms), phase 5. Sub 0: while the result announce `ms+0x58` plays, `ms+0x48` counts; **Start with `ms+0x48 > 30` (or announce 9/10) -> `ms|0x20000`, `Fade_StartOut(30)`, sub 4**; natural end -> fade, sub 3. Subs 1/2: score/continue counters (`ms+0x24/+0x28`). 3: after the fade -> `Round_Next`. 4: after the fade, 0x0055EA70, `Round_Next` (next round or phase 7). |
| 0x0055EA90 | MatchAnnounce_IsPlaying | 58 | L2 | thiscall(ms, announceId), ret 4. `ms+0x58 == id` and handle `ms+0x5C != -1`: asks the sound/announce object (0x00642450) and clears the handle when finished; returns non-zero while playing. |

### After the match

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00628BB0 | SCENE_CWinner_Update | 228 | L1 | Slot 5. `Winner_Tick([holder+0x2994])` (= 0x01241A1C), ticks both result menus (`+0x130 + i*0x34C`, slot 0x10) and `+0x7C8`; advance when the tick returns 1. |
| 0x0062B240 | Winner_Tick | 149 | L1 | fastcall(result), returns `result+0x10 == 7`. Phase `+0x10`: 0 0x0062AC30 (winner quote; offline it ends with `+0x14` = 1, or **6 in mode 5** = offline result menu, 4 or 2 for other kinds), 1 0x0062A7B0, 2 0x0062A760, 3 0x0062B960, 4 0x0062AA10, 5 0x0062B870, 6 0x0062A610. |
| 0x00628760 | Result_Resolve | 1060 | L1 | Slot 6 (Winner Leave). Clears `engine+0x104 bit 0`. By `result+0x14`: 0 -> local block `+0x5E4 = 0`, `+0x110 = 6`; 1 -> `Slot_BuildSinglePlayer` (ladder continue); 2 -> `+0x110 = 6`; 3 -> local side swaps, 6; 4 -> Abyss request 0xB / story / `+0x110 = 0x1B` + cursor restore; 5 / 7 -> online rematch logic; **6 -> the first decided result menu (`menu+0x14`) gives the next scene `menu+0x348`: 0x1B (cursor restore) or 6 also clear both `+0x5E4`; otherwise (0xE rematch) just `+0x110 = it`**. `Scene_StopSounds(1)`. |
| 0x00625590 | ResultMenu_Select | 520 | L1 | (Palettes.md.) Input for one result menu (controller of side `menu[0xD0]`): Up/Down (repeat), Confirm -> by item type 1 rematch `menu+0x348 = 0xE`, 2 CSS 6, 3 main menu 0x1B; `menu+0x14 = 1`. |
| 0x006252D0 | ResultMenu_GetNextScene | 7 | L2 | fastcall(menu): `menu+0x348`. |

## Data

### Scene ids

Vtables read from BBCF.exe (slot 2 Init, 5 Update, 6 Leave). "Setup" = the minimum the mod
must have in place before switching to it from the title or main menu; "via" = the game's own
entry, preferred over a raw `+0x110` write.

| Id | Class (vtable) | Init / Update / Leave | What | Leaves to | Setup / via |
|---|---|---|---|---|---|
| 1 | Warning (0x0097AE14) | 0x00708970 / 0x00708930 / 0x007088E0 | boot warning screen | 3 | boot only |
| 2, 3, 4 | TitleLoop (0x0095A974) | 0x005F9320 / 0x005F8920 / 0x005F8790 | 2-3 logos/movie, 4 title (boot state machine, Menus.md) | 0x1B, 0xF (attract) | request 1 (resets mode) |
| 5 | Ranking (0x0097AA14) | 0x00701DD0 / 0x00701990 / 0x00701930 | attract ranking board | 4 | battle Leave in mode 0xC only |
| 6 | CharSelect (0x0095C594) | 0x00613150 / 0x00612CB0 / 0x00612530 | character select, every offline mode and online | 0xE, 0x22, 0x29, ladders | mode setup + request 3 (verified), or the menu |
| 0xB | ModeSelect (0x0097A490) | 0x006F5FD0 / 0x006F5D90 / 0x006F59B0 | ladder mode select (*hypothesis*, from `Slot_BuildSinglePlayer`) | 4, 6 | arcade/score attack setup + CSS |
| 0xC | Profile (0x00968BAC) | 0x0066CF10 / 0x0066CDD0 / 0x0066CD10 | ladder profile/route screen (*hypothesis*) | 0xD, 4, 6 | as 0xB |
| 0xD | StageInfo (0x0095C850) | 0x00615690 / 0x006153D0 / 0x00615370 | ladder stage info before each fight | 0xE, 6 | as 0xB |
| 0xE | VSInfo (0x0095DFE4) | 0x0061BBB0 / 0x0061B800 / 0x0061B720 | VS screen; starts the battle loader | 0xF, 6 | blocks + slots + stage/BGM (CSS_FinishToMatch) |
| 0xF | Battle (0x0094FC64) | 0x0056F360 / 0x0056AFF0 / 0x00568E90 | the match | see SCENE_CBattle_Leave | as 0xE (+ palette note in Teleport design) |
| 0x10-0x12 | Winner (0x0095E994) | 0x00628F70 / 0x00628BB0 / 0x00628760 | winner quote + result menu (0x10 after a battle; 0x12 after Ending/StaffRoll/Result/Abyss with a filled result object) | 6, 0x1B, 0x29, request 0xB | result object 0x01241A1C filled |
| 0x13 | Ending (0x0095F7C0) | 0x00637440 / 0x00636360 / 0x00636220 | arcade/story ending | 0x12, 0x14, 0x19, 0x21 | ladder state |
| 0x14 | StaffRoll (0x0097A4E4) | 0x006F6F70 / 0x006F6C40 / 0x006F6AF0 | credits | 0x12, 0x19, 4 | none known |
| 0x15 | Result (0x0097AD80) | 0x00707E30 / 0x00707850 / 0x00707770 | ladder result (score attack / speed star) | 0x12, 0x14, 4 | ladder state |
| 0x16 | Extra (0x00968C68) | 0x0066DF50 / 0x0066DBB0 / 0x0066DB50 | pre-battle extra scene for story (written by 0x00757DD0) | 0xF | story state |
| 0x18 | StorySelect (0x0097CDEC) | 0x00730E20 / 0x00730BD0 / 0x007308C0 | story chapter select | 0x18, 0x1B, 0x20 | item 4 (or 5/6), request 4 |
| 0x19 | Gallery (0x0094AFC4) | 0x00506CC0 / 0x005067F0 / 0x005065F0 | gallery (mode 9) and shop (mode 0xA) | 0x13, 0x14, 0x1B | items 0x26 / 0x27 |
| 0x1A | ReplayTheater (0x00976558) | 0x006C3520 / 0x006C3320 / 0x006C2960 | replay theater (mode 0xB) | 0x1B, 0xE | item 0x25 or request 7 |
| 0x1B | MainMenuEX (0x0097CCB0) | 0x0072DD10 / 0x0072AA40 / 0x0072A3B0 | main menu (mode 0xD) | everything | request 2 |
| 0x1C | TutorialUI (0x00978810) | 0x006DFE80 / 0x006DEC00 / 0x006DE980 | tutorial menu (mode 7) | 0x1B, 0xE | item 1, request 8 |
| 0x1D | LibraryMode (0x00974980) | 0x006AD4C0 / 0x006ABDD0 / 0x006ABD50 | BB Words glossary (item 7). Its Init writes **0x1C** to `+0x10C`, so the mod sees the tutorial id while it runs | 0x1B | item 7 |
| 0x1E | MatchResult (0x00975CEC) | - / - / 0x006B5990 | network match result; no literal `+0x110 = 0x1E` writer found | | not a teleport target |
| 0x1F | Lobby (0x0097DC8C) | 0x0074B7F0 / 0x0074B400 / 0x0074B390 | online lobby (mode 0xF) | 0x1B, 6 | item 0x12 (online only) |
| 0x20 | CAdvCtrTask (task priority 0x8000000) | | story ADV player (new story: "sceneCH01") | | item 4 |
| 0x21 | (no factory case) | | story ending hand-off; the story manager drives (*hypothesis*) | | |
| 0x22 | AbyssUI (0x009703B0) | 0x006850E0 / 0x00681D60 / 0x00681920 | Grim of Abyss menus (mode 0x10) | 0x12, 0x1B, 0xE, 6 | item 10, request 0xB |
| 0x26 | TestMyRoom (0x0095A830) | 0x005F6600 / 0x005F6500 / 0x005F64A0 | debug/test scene (no writer found) | 4 | not a target |
| 0x27 | Dcc (0x0094E148) | 0x0054B640 / 0x0054B490 / 0x0054B440 | D-Code edit (item 0x17, mode 0x12) | 0x1B | item 0x17 (network) |
| 0x28 | TestRingCommand | | debug (no writer found) | | not a target |
| 0x29 | PreTeamBattle (factory only) | | online room of type 0x5x (net flags `0x22D40`), written by CSS/Battle/Winner Leave and Task7_PlayerRoom | | online only |
| - | Legion (0x00979134) | 0x006E97C0 / 0x006E87E0 / 0x006E8590 | built only by request 10 (no scene id in the factory) | 0x1B, 6 | request 10 |

### Main-menu item -> mode -> scene (`MainMenu_StartMode`)

Items whose decide opens the pad-assign dialog first: 2, 8, 0xB, 0xC, 0xE (one pick), 3 (two).

| Item | Menu name | Setup | Mode `+0x108` | Next scene |
|---|---|---|---|---|
| 1 | TutorialMode_Item | 0x0072CB60 | 7 | 0x1C |
| 2 | TrainingMode_Item | 0x0072CA20 | 6 | 6 |
| 3 | VSMode_Item | 0x0072CD00 | 5 | 6 |
| 4 | StoryMode_Item | inline (sides, ids, play stats) | 4 | 0x20 (new game, "sceneCH01") or 0x18 |
| 5, 6 | (not in the menu) | `+0x25D0 = 1` | kept | 0x18 |
| 7 | BBWordsMode_Item | play stats only | kept | 0x1D |
| 8 | ArcadeMode_Item | 0x0072C460 | 1 (kind 1) | 6 |
| 9 | ChallengeMode_Item | 0x0072C5C0 | 8 | 6 |
| 10 | AbyssMode_Item | 0x0066E5F0(0) | 0x10 | 6 |
| 0xB | ScoreAttackMode_Item | 0x0072C760 | 1 (kind 2) | 6 |
| 0xD | (not in the menu) | inline: side 0 human, `+0x25D0 = 1` | 0x11 | 6 (CSS Leave then uses stage 0x15, BGM 0x3C) |
| 0xE | SpeedStarMode_Item | 0x0072C8C0 | 1 (kind 6) | 6 |
| 0x11, 0x1C, 0x1D, 0x1F, 0x20 | Player match, room create/search, invite | inline | 0xF | 6 (0xE when already in a room) |
| 0x12 | NetworkLobby_Item | inline | 0xF | 0x1F |
| 0x17 | NetworkDcodeEdit_Item | inline | 0x12 | 0x27 |
| 0x25 | ReplayTheater_Item | inline | 0xB | 0x1A |
| 0x26 | Gallery_Item | inline | 9 | 0x19 |
| 0x27 | Shop_Item | inline | 0xA | 0x19 |

Every other item (0xF, 0x10, 0x14, 0x15, 0x18, 0x1E, 0x21-0x24, options 0x28-0x2E) never
reaches `MainMenu_StartMode`: they open in-menu dialogs or network sub-screens (`netTask+0xD8`).
`MainMenu_StartMode` always ends with `Scene_StopSounds(0)`, `Sound_StopStreams()`,
`scene+0x14 = 2`.

### Game modes (`engine+0x108`)

0 none (after request 1/2/7), 1 ladders (block `+0xC`: 1 arcade, 2 score attack, 6 speed star;
CSS and VS Init also test kinds 3 and 7), 3 (unmapped; battle Leave builds Winner/CSS tasks directly), 4 story, 5
versus, 6 training, 7 tutorial, 8 challenge, 9 gallery, 0xA shop, 0xB replay theater, 0xC attract
demo battle (*hypothesis*: battle Leave sends it to Ranking/title and any press quits it), 0xD main menu, 0xF online, 0x10 Abyss, 0x11 item 0xD, 0x12 D-Code edit.

### What carries the picks into the battle

| Field | Written by | Read by |
|---|---|---|
| block `+0` human | mode setups (`Engine_SetSideHuman`) | `Engine_BothSidesHuman`, battle input, intro skip, Winner |
| block `+4` version | main-menu Init (2), versus setup (OptionData+0xBB9C) | roster, `PickRandomStage` |
| block `+0xC` ladder kind | ladder setups; 8 when both human in CSS_FinishToMatch | ladders, VS Init |
| block `+0x528` char, `+0x52C` colour, `+0x530` option, `+0x53C` style | CSS_FinishToMatch | slot builders, next CSS visit (initial highlight / colour) |
| block `+0x534` button profile, `+0x538` Stylish (*hypothesis*) | CSS_FinishToMatch (when `css+0x9B0[s] == 2`) | battle character objects (`+0x538`) |
| block `+0x5E4` decided | CSS_FinishToMatch (1); cleared by Leaves going back to the CSS | CSS |
| **slot s** (char, variant, colour, option, human, style, voice, 100) | slot builders | **the battle** (Palettes.md: character and colour come from here only) |
| `engine+0x168C` stage, `+0x1690` BGM | `Slot_RollVariantAndStage`, CSS picks | VS, battle loader |
| `engine+0x25E0[id]` profile + the applied key config | CSS_FinishToMatch | battle input |
| `engine+0x1688` local side, `+0x25F0..F8` ids | mode setups | everything |
| `engine+0x16A8 / +0x16B0` resume kind/scene, resume snapshot | `Resume_SaveKind3` in CSS/VS Init | ranked resume only (Palettes.md) |
| training state 0x01792D10 | training setup | training menu, quick change |

### Music list (`css+0x2450`)

`+0` selected entry, `+4` sub-index (0/1 = the entry's two tracks), entries from `+8`, 0x14
bytes each: `+0` group (0x45 default, 0x46 random, else a theme group), `+4` / `+8` tracks, `+0xC`
active, `+0x10` flag; `+0x594` count. `CssUi_Setup` (only when the mode has stage select, flag
bit 0) runs `MusicList_Clear` + `MusicList_AddDefault`, so entry 0 = 0x200 and the default
selection returns **0x200 = keep the pair default**. The full list is built when the music panel
opens (0x0060B5B7: Clear, AddDefault, AddRandom, AddAll). After `CssUi_Reset` alone the selection
reads -1, which `CSS_FinishToMatch` would store as the BGM: never let it run with
`css+0x9C0 != 4` unless the CSS setup ran.

### Result object (0x01241A1C = `[holder+0x2994]`)

`+0` kind (0 win, 2 draw, 3, 4), `+4` winner char, `+8` loser char, `+0xC` winner slot, `+0x10`
Winner phase (7 = done), `+0x14` next action for `Result_Resolve`, `+0x12C` presentation kind,
`+0x130 + i*0x34C` result menu i (`+0x14` decided, `+0x348` next scene, `[0xCB]` cursor, `[0xD0]`
side), `+0x7C8` another UI object.

### Match state (`ms` = 0x0121965C = battle scene 0x011B6AE0 + 0x62B7C)

`+0` flags (1 / 2 / 4 = start at phase 3, 0x20 challenger may join, 0x400 tutorial, 0x800
challenge, 0x1000 demo quitting, 0x4000, 0x8000, 0x20000 waiting for a fade), `+4` rounds, `+8`
round number, `+0x18` timer (0x01219674), **`+0x30` phase (0x0121968C)**, `+0x34` sub-phase
(0x01219690), `+0x48` frame counter, `+0x4C` round-call done, `+0x58` announce / event id. Phases
in `MatchPhase_Dispatch`. There is no phase 8: a value outside 0..7 before `MatchState_Init` runs
is stale memory from the previous battle (*hypothesis*).

## Teleport design

Everything below runs on the game thread from the mod's EndScene wrapper (between ticks), like
`Automation::OnFrame`. "Running" = `engine+0x2600 == 9` and `engine+0x255C == 0`. Offline modes
only: never while `Net_IsOnlineMatch()` (tournament-legal rule; online needs both peers).

### Primitive A: go to scene X from any running scene

1. On a running frame, do the setup writes for X (below), then `engine+0x2558 = 0x10` (any value
   the handler does not build: not 0, 1-0xB, 0xC). The handler tears the current scene down (as
   for request 3, verified: 4 frames from the title) and leaves `+0x110 = 0xFFFF`.
2. On the first frame where `engine+0x2558 == 0` again, write `engine+0x110 = X`. The controller
   builds X on the next tick. (Faster variant: write it as soon as `+0x110` reads 0xFFFF after
   step 1 and `+0x2558` still holds the request; then X is built in the tick the request ends.)

Risks: the request waits for the system manager object `[0x00C929C8]+0x2C` (sound/fade,
*hypothesis*) exactly as requests 2 and 3 do; the old scene's Leave never runs, so whatever its
Leave would have done (sound stop, cursor save, stats) does not happen (the teardown does call
`Scene_ReturnToMenu` and the UI reset). Requests 3 (CSS), 2 (menu), 7 (theater), 8 (tutorial),
4 (story select), 0xB (Abyss), 10 (Legion) are the game's own versions for those scenes and are
preferred when they fit.

### Primitive B: redirect a scene's own exit

When a scene leaves normally, its Leave writes `+0x110` at step 10. On the EndScene where
`engine+0x2600 == 10` and `engine+0x110 != 0xFFFF`, overwrite `+0x110`. All of the Leave's own
work has run. Risk: relies on one tick per EndScene (the controller, priority 0x1006001, runs
before the scene in each tick); if the game ever runs two ticks between EndScenes the controller
consumes the original id first. Verify by logging `+0x110` / `+0x2600` per frame (Open
questions). A fallback that cannot race is a 5-byte patch on the specific `mov [eax+110h],imm`
in the Leave (e.g. 0x00612A13 for CSS -> VS in the default branch).

### Target 1: straight into a match, no character select (training and versus)

From the title's first ready frame (Menus.md Ready) or any running offline scene:

1. **Mode setup (game code).** `mm+0x6C00 = P1 controller id`, `mm+0x6C04 = P2 id or -1`
   (training: one pick), then call `MainMenu_StartTraining` 0x0072CA20 or
   `MainMenu_StartVersus` 0x0072CD00 (cdecl(), no args). Result: mode 6/5, controller ids, local
   side, human flags, cleared blocks/slots, training init. This is today's verified
   `DirectToCharSelect` minus the request. For versus with one pick, P2 is CPU (`block1+0 = 0`).
2. **Validate the picks.** For each side: `0x004769C0` thiscall(roster = `0x00475300()`, char,
   `block[s]+4`) ret 8 must be non-zero; colours 0..11 always, 12..23 only when unlocked
   (Palettes.md 0x004B9A00).
3. **Fill the CSS object as the CSS would leave it** (static, needs no CSS scene):
   - `css+0x954`: clear 0x20000, 0x10000, 0x40; set bit 3 (8) as the training/versus CSS does
     (flags 0x2D) so the style copy runs.
   - for s in 0, 1: `css+0xA0C[s] = char`, `+0xA14[s] = colour`, `+0xA2C[s] = 0` (style; CSS
     default), `+0x1090 + (char + s*0x40)*4 = option` (0 unless the character has one,
     `css+0xF90[char] == 1`), `+0x9B0[s] = 2` (button settings done), `+0xA1C[s] = 1` (profile A)
     or 2 (B), `+0xA24[s] = 0/1` (Stylish, *hypothesis*).
   - `css+0x9C0 = 4` (stage and music panels "skipped"): the CSS stage table and music list are
     not built without the CSS scene, and this makes the function keep the pair defaults.
4. **Call `CSS_FinishToMatch` 0x00612530** with ECX = a zeroed dummy buffer of at least 0x18
   bytes (it only writes `+0x14`). It writes blocks, applies both sides' key config, builds both
   slots (human / CPU per side), rolls variant, random stage and pair-default BGM, counts the
   play, stops scene sounds, and sets `+0x110 = 0xE`. In versus with both picks it takes the
   both-human branch (`block+0xC = 8`).
5. **Optional explicit stage / BGM:** `engine+0x168C = stage` (CSS ids; 6 also has 0x5E / 0x5F),
   `engine+0x1690 = bgm` (offline `Engine_SetBgm` is the same store).
6. **Leave the current scene** with primitive A: `engine+0x2558 = 0x10`, then `+0x110 = 0xE` once
   the request clears. (Step 4's `+0x110 = 0xE` is wiped by the teardown, which is why it is
   written again.) From the main menu or the CSS, primitive B is an alternative.
7. The VS scene then runs its normal Init in mode 5/6 (`Resume_SaveKind3`, which fires the mod's
   palette-index hook), starts the loader, and leaves to 0xF. Custom palettes then apply at
   `MatchState_Init` (GetMatchVariables hook) from the live slot colour as usual.

Variant **skip VS too**: write `+0x110 = 0xF` in step 6. The battle Init creates the loader
itself. Before that, either call `Resume_SaveKind3(0xE)` 0x004A2BF0 (stdcall, ret 4: exactly what
VS Init does in modes 5/6, and it fires the mod's GetPaletteIndexPointers hook) or have the mod
set the two palette-index pointers itself (`engine+0x1650` / `+0x1670`): without one of them a
session that never visited the main menu, CSS or VS has a null `m_pCurPalIndex` and custom
palettes do not apply.

Mod-side work skipped by this path (not game state): the CSS Init hooks
(`GetGameStateCharacterSelect`: `RestoreNativePalIndex`, Jukebox `UnloadCustomBgm`,
`CharSelectPalettes::OnLeaveCharacterSelect`; `OnEnterCharSelectFuncEntry`). Call
`GetMusicManager().UnloadCustomBgm()` before the teleport when the Jukebox holds a custom BGM.

Risks: (a) the CSS object keeps our values until the next CSS visit (`CssUi_Setup` resets it on
entry, so a later normal CSS visit is clean); (b) `Sound_StopStreams` / `Scene_StopSounds(0)` run
while the old scene is still up (it is leaving anyway); (c) the main menu after a teleport is
still unverified (Menus.md open question); (d) never in mode 1 (ladders choose their next scene in
`Slot_BuildSinglePlayer`), 0x10 (Abyss) or online.

Alternative "fast CSS" (keeps the CSS scene, loses only the CSS load time savings): request 3 as
today, then on the CSS's first running frame write the panel fields above plus `css+0xB28 = 1`,
`+0xB2C = 1`, `+0xB30 = 100`; the next `CssUi_OfflineTick` is done (`+0xB30 > 100`, checked
before the 63-tick gate), and the game's own Leave runs `CSS_FinishToMatch` with the stage table
and music list really built. Costs the CSS load (~3.3 s cold, Menus.md timeline).

### Target 2: skipping the VS screen

Yes: scene 0xF can follow anything. The battle is **loaded by the battle scene**: its Init
creates the loader when the VS did not, and steps 4-7 wait for it. The VS only starts the loader
early and shows portraits meanwhile. The game itself enters 0xF without a VS from the title
(attract demo) and from Extra (0x16). What breaks: the screen stays black for the whole load
instead of overlapping the VS animation (total time to the fight is roughly the same, about 3.4 s
cold for VS + load in Menus.md); `Resume_SaveKind3` is not called (ranked-resume snapshot not
refreshed, and the mod's palette-index hook not fired: see Target 1); the mod's VS hook
(`PaletteManager::OnMatchEnd`) is a no-op today, so nothing is lost there. How: primitive B on
the CSS exit (`+0x110` 0xE -> 0xF), or primitive A with X = 0xF. Do not try to cut a running VS
short before its Init has finished (Init itself waits for loader state 2).

### Target 3: round intro

Training: nothing to skip. Mode 6 sets match flag 4 and the battle starts in phase 3; the wait
after scene 0xF is the load (steps 4-7). The mod's training reset (ResetLabOverride.md,
`FUN_006D2D40`) never touches the phase.

Versus: phase 0 (character intros) -> phase 2 (round call) -> 3. The intros play in **sub 0**
(battle object `0x0123A9D8 +0xD4` bit 0x10 set), not sub 1 as first read. The exact skip is the
game's own Start-skip without its 30-frame fade: in phase 0 sub 0 with the bit set, write
`ms+0x34 = 2` (leave `ms+0 & 0x20000` clear, so sub 2 does not wait for a fade); sub 2 clears the
bit, puts both actors in stance, fades in 20 frames and goes to sub 1, which enters phase 2 on the
next tick. Sub 1 with an intro still running: `ms+0x34 = 3`. **Verified in-game 2026-11-11**
(automation hurry, `src/Core/Automation.cpp` `Hurry`): the round call starts on the battle's first
running frame, nothing left from the intros on screen; title -> live versus round 7.9 s, of which
4.9 s is the round call. Or press Start (action 5) on a human side.
The round call (phase 2, "Rebel 1"/"Action") is not skippable by the game: it creates the HUD
("CockpitBase15") and sets cameras; jumping to phase 3 directly is what training does but with
its own HUD ("CockpitBase15NoAction") built in `MatchState_SetupForMode`. Not recommended without
an in-game check.

### Target 4: other scenes

Prefer the request when one exists (table in Menus.md): 2 main menu, 3/9 CSS keeping the mode,
4 story select, 7 replay theater (resets mode, then its Init sets it), 8 tutorial UI, 0xB Abyss,
10 Legion. Otherwise run the item's mode setup from the item table (the same functions
`MainMenu_StartMode` calls; inline cases need their writes reproduced) and use primitive A with
the item's next scene. Online scenes (0x1F, 0x27 network, 0x29) are not teleport targets.

### Target 5: after a match (offline "arcade cabinet")

Versus, both human: the battle Leave already counted the win and filled the result object.
- **Back to the CSS, no result screens:** primitive B on the battle exit (`engine+0x10C == 0xF`,
  `+0x2600 == 10`, `+0x110 == 0x10`): write `+0x110 = 6` and `block0+0x5E4 = block1+0x5E4 = 0`
  (exactly what the result menu's "Character select" does in `Result_Resolve` case 6). A draw
  already goes there.
- **Rematch:** same window, `+0x110 = 0xE` (the menu's "Rematch": slots untouched), or 0xF with
  the VS-skip note.
- **Keep the Winner quote, skip the menu:** at Winner phase 0's end the game writes `+0x14 = 6`;
  replace the menu choice by setting menu 0's `+0x348 = 6/0xE/0x1B` and `+0x14 = 1` while the
  menu is up (*hypothesis: the menu is ticked from Winner_Update; check that phase 7 is reached*).
- Mod-side: skipping Winner skips the `GetGameStateVictoryScreen` hook
  (`MatchState::OnMatchRematch`: Jukebox `RestoreNativeBgmForMatchEnd`, palette `OnMatchRematch`,
  online queue clear); call it from the teleport.
- From inside a battle at any time: request 3 (CSS, mode kept) is what the pause menus' "Character
  select" uses, but it skips the battle Leave (no win counts).

## Verified in-game (2026-11-11, automation teleports)

`bbcfctl run test-teleports` and `test-teleports-extra` (bbcf-agentctl), DebugDeploy:
- Every request target reaches its scene: main menu (0x1B), replay theater (0x1A), training and
  versus CSS from the menu and from each other, tutorial menu (0x1C), story select (0x18), and the
  main menu back from a CSS, a teleported training match and a teleported versus match.
- Straight into a match (no CSS): from the title, the main menu, and from inside a match.
  `CSS_FinishToMatch` on the static CSS object + teardown request 0x10 + `+0x110`: 0xE shows the
  VS screen (training, 8 s until the VS screen times out), 0xF loads the battle directly.
  Characters and colours as requested (Ragna 2 / Noel 7, Hakumen 5 / Jin 3, Es 4 / Nu 1), HUD
  right, Training Setup shows both characters and Training Dummy.
- Timings: title -> running versus battle 4.2 s (VS skipped); -> live round 7.9 s with the intro
  skip; match -> another training matchup 3.9 s.

## Verified in-game: offline after-match (2026-11-12)

`src/Core/OfflineMode.cpp`, settings OfflineAfterMatch / OfflineSkipIntros / OfflineSkipRoundEnd
(bbcf-agentctl `test-rematch`, `test-after-css`; rounds ended by time-out with `setround`):
- The battle vtable 0x0094FC64 slot 6 (`SCENE_CBattle_Leave`, thiscall, plain `ret`) is wrapped;
  after it, in mode 5, `+0x110` 0x10 (Winner) -> 0xF (rematch, after `Resume_SaveKind3(0xE)`) or
  6 (CSS, both `+0x5E4 = 0`), `engine+0x104 &= ~1`, and `MatchState::OnMatchRematch` (the mod's
  Winner hook). Rematch: same characters, colours, stage, round markers and heat reset. CSS: both
  cursors on the last picks, the game's win counter shows the win ("1 Wins (001/001)").
- Round-end skip (phase 4 sub 3 -> 4; phase 5 sub 0 -> fade, 4): round end -> next round live
  14.4 s -> 8.9 s; final hit -> rematch live 19.6 s -> 13.1 s (3.9 s finish announce, 1.6 s
  pose cut + fade, 2.4 s battle load, 4.9 s round call).
- The pause menu's Character Select still leaves a rematch loop (confirm OK -> CSS in 1 s).

## Open questions

| Question | How to settle | Blocks |
|---|---|---|
| One game tick per EndScene? (primitive B's window) | Log `+0x2600`, `+0x110`, `+0x10C` every frame across CSS->VS->battle->Winner, also under load | primitive B |
| Unlisted request value (0x10) as a pure teardown | Teleport title -> VS with it, check the log for one teardown and a clean VS | primitive A |
| `CSS_FinishToMatch` called outside the CSS scene from the title | Teleport training (Ragna vs Jin, colours 3/5), check Training Setup lists both, colours right, key config right | Target 1 |
| Battle straight after a teleport with `Resume_SaveKind3(0xE)` | Skip VS, check custom palettes on both sides and the load | Target 2 |
| Versus intro skip | **done**: sub 0 -> 2 (bit 0x10 set), sub 1 -> 3 | Target 3 |
| What `block+0x538` / `css+0xA24` and `css+0xA2C` / `block+0x53C` are | Toggle each in the CSS, log the blocks | Target 1 parameters |
| Loader states 1/2/3 and `+0x83D0` | Log the loader's `+0x83D4` through VS and a VS-less load | Target 2 timing |
| The two result menus: which side's decides, and phase 7 timing | Log `0x01241A1C+0x10/+0x14` and both menus | Target 5 |
| `mm+0x8258` meaning | Log it in the menu | completeness |
| Renames: 0x00612530 `BattleLoad_ApplyPlayerKeyConfig` -> CSS_FinishToMatch (archive), 0x004769C0 `MessageQueuePost` -> Roster_IsCharSelectable, 0x00475300 `MessageQueueHolder` -> Roster_Get, 0x0060A1B0 `CharSelect_Random` -> MusicList_PickRandom, 0x0060A340's callee `CharSelect_RandomChar` -> Stage_PickRandom, 0x0072CD00 -> MainMenu_StartVersus (row added here) | Agree, rename in GhidraDefs.h and every doc at once | archive readability |
