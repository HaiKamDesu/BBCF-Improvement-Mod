# Background music (BGM): the sound table, the XACT banks, and who plays what

How BBCF.exe (Steam build 11073075) loads, starts, stops and fades its music, worked out
2026-12-14 from the decompile and the disassembly only (no in-game run). Purpose: let the
Jukebox play its songs through the game's own player in menus, character select and matches,
and read which song is playing at any moment.

Confidence marks used below: **(M)** read in the decompiled C, **(L)** checked in the assembly,
**(H)** hypothesis or inference.

Related docs: `MusicSelect.md` (CSS music menu, `Engine_SetBgm`, match BGM load at 0x5566E4),
`Memory.md` (file slots), `Scenes.md` (scene ids, Init/Update/Leave), `docs/BgmReplacementTiming.md`
(when a 0x9DC650 pointer swap is heard).

## The short version

- There is no "BGM player object" with a current-song field. Music is one more **XACT sound bank**,
  reached through a fixed **sound table** of 17 `{handle, valid}` pairs at **0x00EBFFF8**.
  Table slot **4** is "the scene's music" (menus, VS screen, match, results...), slot **2** is the
  resident character-select song, slot **3** the resident "here comes a new challenger" jingle,
  slot **5** the match's extra music (Astral, Bang's short theme). (M)
- A scene loads its `.pac` into a file slot in its Init, then a later state calls
  `SoundTable_LoadBank(4, &fpac, 1, 0)` and `Bgm_PlayIndex(&0, ..., flags, 100)`. Scene exit
  destroys every bank above the boot level and clears the slot 4-13 valid flags. (M)
- The song playing now is the **cue name** stored in the bank's cue record (`cue+0x58`, 64 chars),
  which equals the `.pac` base name (`000_btl_rg`). (M)
- The 2026-10-08 "next character select has no cursor and no input" break was **not** an XACT
  problem: the Jukebox code of that day wrote `engine+0x118/+0x11C/+0x128`, which is player block
  0 (`+0` = "side 0 is human", read by `Engine_IsSideHuman`), and restored a once-per-process
  capture taken in the main menu (0) at scene changes. CSS setup then saw no human side. (M)

## Functions

Names already owned by another doc keep that name (listed in prose under "Shared with other
docs" so the ledger has one row per function).

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0040E1A0 | SoundEngineHolder_Get | 168 | L2 | cdecl(), ret (L). Returns the holder at 0x00A23630: `+0` AA_CSoundEngine_XACT* (the static object at 0x009D6938), `+4` CSoundBank** bank array, `+8` bank factory (AA_CSoundBankFactory_XACT), `+0xC` capacity (0x40), `+0x10` bank count, `+0x14+4*level` level marks. A bank **handle** is an index into `+4`. |
| 0x0040E250 | SoundEngine_GetBank | 29 | L2 | thiscall(holder, uint* handle), ret 4 (L). `handle < count ? banks[handle] : 0`. |
| 0x0040E270 | SoundEngine_Init | 92 | L1 | thiscall(holder, capacity, factory, engine). Called once by Sound_EngineInit with 0x40. |
| 0x0040E2D0 | SoundEngine_AllocBank | 62 | L1 | thiscall(holder, uint* outHandle). New bank from the factory at `banks[count]`, `*out = count++`. No reuse of freed handles. |
| 0x0040E310 | SoundEngine_DestroyAll | 128 | L1 | fastcall(holder). Deletes every bank and frees the arrays (shutdown only). |
| 0x0040E390 | SoundEngine_FreeFromLevel | 68 | L1 | thiscall(holder, level). Deletes banks `[mark[level], count)`, `count = mark[level]`. Called by SceneUnloadAll with level 0. |
| 0x0040E3E0 | SoundEngine_RecreateBank | 92 | L1 | thiscall(holder, uint* handle). Deletes `banks[*handle]` (dtor 0x471E30 -> XactBank_Clear) and puts a fresh bank at the same handle. |
| 0x00409DB0 | ResList_MarkLevel | 17 | L1 | thiscall(list, level): `mark[level] = count`. Shared by every resource list; for the sound holder it is called by Sound_InitBootBanks, 0x004C1390 and Scene_MarkResourceLevels. |
| 0x004C0F20 | SoundTable_Get | 152 | L2 | cdecl(), ret (L). Returns 0x00EBFFF8: 17 x `{u32 handle, u32 valid}` + `+0x88` narration language. Slot map in "Data". |
| 0x004C0A70 | SoundTable_LoadBank | 431 | L2 | cdecl(slot, FpacRef* fpacs, count, reuse), ret, returns 1 (L). `reuse == 0`: SoundEngine_AllocBank, store handle in `table[slot]`, valid = 1. `reuse != 0`: SoundEngine_RecreateBank on `table[slot].handle` **only if valid, else on handle 0** (the system SE bank). Then `bank->InitCues(cueCount[slot])` and, per FPAC (`fpacs[i]` is a pointer cell used as `this` by 0x457AC0/AD0/B10), registers each wave bank (second half of the entries) then each sound bank (first half). Cue counts per slot: 0x20,4,1,1,1,1,3,3,0x10,0x10,8,4,4,0x20,1,1,1. |
| 0x004C0EF0 | SoundTable_GetHandle | 47 | L1 | thiscall(table, uint* out, slot), ret 8 (L). Copies the handle when valid; returns valid. |
| 0x004C1150 | SoundTable_InvalidateSceneSlots | 71 | L1 | fastcall(table). Valid flags of slots 4..13 = 0. Called by SceneUnloadAll. Slots 0-3 and 14-16 (boot) stay. |
| 0x00473AF0 | Sound_EngineInit | 354 | L1 | Boot task. XACT engine from file slot 3 (`data/Sound/shared_setting.pac`, the .xgs), holder with capacity 0x40, Sound_InitBootBanks, the AA_CSoundCtrl task (per-frame bank tick), then the five category volumes from OptionData. |
| 0x004C0540 | Sound_InitBootBanks | 635 | L1 | Table slot 0 <- file slot 4 (`sound/SE/se00.pac`), 1 <- file 10 (`sound/ns/ns000.pac`), 3 <- file 6 (`251_rannyu`), 2 <- file 7 (`201_charaselect`), 0xE/0xF/0x10 <- the three FPACs inside `sound/sample.pac` (file 5, ships). Then `mark[0] = count` (7 on a stock install). |
| 0x004837D0 | Boot_LoadResidentFiles | ? | L1 | Requests the resident files 1..0xD, including file 6 = `[0x9DC7A4]` (251_rannyu) and 7 = `[0x9DC770]` (201_charaselect). The only readers of those two table entries, so swapping them needs a restart (BgmReplacementTiming.md). |
| 0x004BFC70 | Sound_ReloadNarrationBank | 146 | L1 | `SoundTable_LoadBank(1, file 10, 1, reuse 1)`, `table+0x88 = OptionData+0xBB98`. |
| 0x004BEC80 | Sound_RequestNarrationPac | 280 | L1 | Async read of `sound/ns/<lang>.pac` into file slot 10. |
| 0x004BEC30 | Sound_FreeNarration | 80 | L1 | Recreates the slot 1 bank, frees file slot 10. |
| 0x004BE920 | Sound_Shutdown | 213 | L1 | Exit path (registered via 0x7798E0): stop everything, SoundEngine_DestroyAll. |
| 0x004BF1A0 | Bgm_PlayIndex | 263 | L2 | cdecl(int* cueIndex, int* outHandle, int* outCue, u32 flags, int volPct), ret (L), returns cue != -1. **Calls Sound_StopStreams first** (stops slots 4 and 2), then `bank(table[4])->PlayByIndex(&cue, *cueIndex, &{flags,-1,-1,-1,100})` and `SetCueVolume(&cue, volPct/100, 0)`. Returns false when slot 4 is not valid. The common "play this scene's music" call (27 callers). |
| 0x004BF020 | Bgm_PlayByName | 378 | L1 | cdecl(const char* name, int* outHandle, int* outCue, u32 flags, int volPct), ret (L). As Bgm_PlayIndex but by cue name; the extension is stripped first. Story/ADV scripts (0x754460) and 3 others. |
| 0x004BF2B0 | CssBgm_PlayIndex | 259 | L1 | cdecl(int* cueIndex, int* outHandle, int* outCue, int volPct), ret (L). Same on table slot **2** (resident 201_charaselect), flags 0, no StopStreams. Callers: Css_StartBgm, 0x6F5E20. |
| 0x004BEDA0 | Slot5_PlayByName | 367 | L1 | cdecl(name, outHandle, outCue, flags, vol). Table slot 5, no stop. |
| 0x004BEF10 | Slot5_PlayIndex | 258 | L1 | cdecl(int* idx, outHandle, outCue, flags, vol). Table slot 5 (match extra music: Astral, Bang short theme), no stop. Callers in the match phase code 0x55F780, 0x561DB0. |
| 0x004BF3C0 | Slot12_PlayByName | 294 | L1 | Table slot 12 by name. |
| 0x004BE890 | Bgm_IsStreamPlaying | 132 | L1 | cdecl(). Slot 4 or slot 2 bank `IsAnyPlaying` (XACT state 8). |
| 0x004BE800 | SoundEngine_ForEachBankVt44 | 68 | L1 | cdecl(x): every bank `vt+0x44(x)` = XactBank_SetPaused (H: pause/unpause all). |
| 0x004BE850 | SoundEngine_StopAllBanks | 64 | L1 | cdecl(): every bank `StopAll(1)`. |
| 0x004BEA00 | SoundTable_SlotVt50 | 73 | L0 | `bank(table[slot])->vt+0x50`. |
| 0x004BFD10 | Sound_SetMusicVolume | 42 | L2 | cdecl(int 0..100), ret. `engine->SetCategoryVolume("Music", v)` -> 0x451B50: XACT volume `v*0.5/100`. Options +0x4C. |
| 0x004BFD40 | Sound_SetBgSeVolume | 42 | L1 | Category "BgSe" (0x8AA390), options +0x5C. |
| 0x004BFD70 | Sound_SetSeVolume | 42 | L1 | Category "Se" (0x8AA38C), options +0x58. |
| 0x004BFDA0 | Sound_SetSVoiceVolume | 42 | L1 | Category "SVoice", options +0x54. |
| 0x004BFDD0 | Sound_SetVoiceVolume | 76 | L1 | Categories "Voice" and "WVoice", options +0x50. |
| 0x004BFF00 | Sound_SetCueVolume | 58 | L1 | cdecl(uint* handle, int* cue, int pct, int frames). |
| 0x004BFF40 | SoundTable_SetSlotVolume | 101 | L1 | cdecl(slot, int pct, int frames). One bank's volume ramp (bank +0x94). |
| 0x004BFFB0 | Sound_SetStreamsVolume | 39 | L1 | cdecl(int pct, int frames). Ramps slots 2,3,4 (0x4BFFE0), 6,7,12,14,15 (0x4C0390) and 0,1,8-11,13,15 (0x4C00F0): **every slot except 5**, SE included. Scenes use `(100,0)` before playing and `(0,0x14..0x1E)` to fade out. |
| 0x004BFFE0 | Sound_SetMusicSlotsVolume | 261 | L1 | Slots 2, 3, 4. |
| 0x004C0390 | Sound_SetVoiceSlotsVolume | 425 | L1 | Slots 6, 7, 12, 14, 15. |
| 0x004C00F0 | Sound_SetSeSlotsVolume | 668 | L1 | Slots 0, 1, 15, 8, 9, 10, 11, 13. |
| 0x004C0D20 | Slot5_Stop | 82 | L1 | `bank(table[5])->StopAll(1)`. |
| 0x004C0E10 | SoundTable_StopMappedCue | 125 | L1 | (group, n, cue): Scene_ModeMap slot, `StopCue(&cue)`. |
| 0x004C0E90 | Slot12_StopCue | 92 | L1 | `bank(table[12])->StopCue(&cue)`. |
| 0x0054FEE0 | File_GetSize | 80 | L1 | cdecl(path, 0), ret (L). Size via `[[0xC929C8]+0x2C]->vt+0x28`. `[0xC929C8]+0x2C` is the async file reader (AAWin_CFileReader_Thread), **not a BGM player** (see MusicManager notes). |
| 0x0054FE30 | Scene_MarkResourceLevels | 99 | L1 | Every scene Init: `mark[0] = count` on the resource lists, sound holder included. |
| 0x0054FEC0 | Scene_UnloadAllAndFreeSlots | 17 | L1 | SceneUnloadAll, then FileSlotFreeRange (0x82..0x3D3). Called from each scene's unload state. |
| 0x00612E90 | Css_StartBgm | 62 | L1 | CSS state: `Sound_SetStreamsVolume(100,0)`, `CssBgm_PlayIndex(&0, .., 100)`. |
| 0x0072CEF0 | MainMenu_StartBgm | 171 | L1 | Sound_StopStreams; if file slot 0x36A is loaded: LoadBank(4, 0x36A, 1, 0), volume 100, PlayIndex(0, flags 0). File from MainMenuEX Init 0x72DD10 = `[0x9DC77C]` (204_mainmenu). |
| 0x0054B510 | Dcc_StartBgm | 175 | L1 | D-Code scene: file 0x36A (204_mainmenu, Init 0x54B640), flags 0. |
| 0x005069F0 | Gallery_StartBgm | 178 | L1 | File 0x3A2 (`[0x9DC784]` 206_mainmenu2, Init 0x506CC0), LoadBank reuse 0, volume 100, flags **4**. |
| 0x0050BDC0 | Gallery_RestartBgm | 211 | L1 | **The game's own "put the menu song back" recipe**: RecreateBank(table[4]), LoadBank(4, 0x3A2, 1, **reuse 1**), PlayIndex(0, flags 4). Used after a gallery item that played its own audio. |
| 0x0050C750 | Gallery_OpenItem | 937 | L1 | Items 100/101: LoadBank(4, file 0x3A8, 1, reuse 0) (new handle, freed at scene exit). |
| 0x005F8A00 | Title_StartBgm | ? | L1 | File 0x83 (`[0x9DC76C]` 200_title, Init 0x5F8AD0), flags 0. |
| 0x006154A0 | StageInfo_StartBgm | ? | L1 | File 0xFF (`[0x9DC774]` 202_introduction, Init 0x615690), flags 0. |
| 0x0061B8C0 | VsInfo_StartBgm | ? | L1 | File 0x83 (VSInfo Init 0x61BBB0 picks 250_vsinfo or another id, H), flags 2. |
| 0x00628CC0 | Winner_LoadBgm | ? | L1 | Slot 4 = three FPACs: files 0x144/0x145/0x146 = 252_winner, 203_continue, 253_gameover (Init 0x628F70). Cue chosen later by index (H). |
| 0x00707940 | Result_StartBgm | ? | L1 | File 0x144 (252_winner, Init 0x707E30). |
| 0x0054CA50 | Scene54CB20_StartBgm | ? | L0 | File 0x144 (252_winner) loaded by 0x54CB20; scene not identified. |
| 0x006F6CF0 | StaffRoll_StartBgm | ? | L1 | File 0x11D (`[0x9DC754]` 101_staffroll, Init 0x6F6F70), flags 2. |
| 0x00730CC0 | StorySelect_StartBgm | ? | L1 | File 0x39B (206_mainmenu2, Init 0x730E20), flags 2. |
| 0x0074B510 | Lobby_StartBgm | ? | L1 | File 0x38C (Lobby Init 0x74B7F0 reads `[0x9DC650 + esi*4]`, the lobby's own track, H: 207-212), flags 0. |
| 0x006ACB00 | Library_StartBgm | ? | L1 | File 0x394 (206_mainmenu2), flags 4. Replay theater (0x6C3520) and tutorial menu (0x6DFE80) load the same file into 0x394 (H: same start state). |
| 0x0066DD40 | Extra_StartBgm | ? | L1 | Story pre-battle scene: file 0x83 (Init 0x66DF50, variable id), flags 2. |
| 0x00683A50 | Abyss_StartBgm | ? | L1 | File 0x3C4+i (Init 0x6850E0, variable id), flags from data. Also 0x006842F0. |
| 0x006E9430 | Legion_StartBgm | ? | L1 | File 0x3BF+i (Init 0x6E97C0), flags 0xA or 0xC. |
| 0x006363E0 | Ending_LoadBanks | ? | L1 | Slot 4 = up to 4 FPACs (files 0x157-0x15A), slot 5, 12, 13. |
| 0x00754460 | Story_PlayBgmByName | ? | L1 | Story/ADV: slot 4 from several FPACs, then Bgm_PlayByName(name). |
| 0x0076B880 | Story_BgmIdFromName | ? | L0 | Compares a name against every 0x9DC650 entry (0x76C41C) (H: script BGM name -> id). |

### CSoundBank_XACT (vtable 0x0089DF3C) and its cues

All thiscall on the bank. Offsets of the bank and of the 0x98-byte cue record are in "Data".

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00471E30 | XactBank_Dtor | ? | L0 | vt+0. Scalar deleting dtor; runs XactBank_Clear. |
| 0x004510D0 | XactBank_InitCues | 181 | L1 | vt+4 (n). Clear if a cue array exists, then a new array of n cue records. |
| 0x00451890 | XactBank_Clear | 291 | L1 | vt+8. StopAll(1), destroy cues, `IXACTSoundBank::Destroy` each SB, decrement the WaveBankDb refcount of each WB (destroyed at 0), zero counts, volume 1.0. |
| 0x00450D40 | XactBank_AddSoundBank | 129 | L1 | vt+0xC (data, size). `IXACTEngine::CreateSoundBank` (IXACTEngine* at 0x9D693C, vt+0x24) into `+8+4*n`; asserts `SUCCEEDED(hr)` ("SoundBank ????", the red debug screen). |
| 0x00451190 | XactEngine_Init | 135 | L1 | thiscall(engine 0x9D6938, globalSettings, size). XactEngine_Create into `+4`, then `IXACTEngine::Initialize` (vt+0x18) with XACT_RUNTIME_PARAMETERS {lookAheadTime 250, the settings buffer, everything else 0}: no notification callback, no own IXAudio2, default renderer. So nothing in the game reacts to a lost audio device; XAudio2 2.7 stops its engine and XACT keeps calling it (crash fixed by src/Audio/AudioDeviceLossFix.cpp, 2026-12-17). Then GetFinalMixFormat (vt+0x14) into `+8` and X3DAudio init. |
| 0x00452430 | XactEngine_Create | 217 | L1 | cdecl(flags, void** out). `CoCreateInstance` of the XACT engine (audition / debug / retail CLSID by flags and HKLM\Software\Microsoft\XACT DebugEngine). |
| 0x00450DD0 | XactBank_AddWaveBank | 64 | L1 | vt+0x10 (data, size). WaveBankDb_Register -> handle into `+0x4C+4*n`. |
| 0x004515B0 | XactBank_PlayByName | 324 | L1 | vt+0x14 (int* outCue, name, params*). GetCueIndex in each SB (also lower-cased) -> XactBank_StartCue. |
| 0x00451440 | XactBank_PlayByIndex | 367 | L1 | vt+0x18 (int* outCue, cueIndex across SBs, params*). |
| 0x00451CF0 | XactBank_StopCue | 44 | L1 | vt+0x1C (uint* cue): `IXACTCue::Stop(0)`. |
| 0x00451D20 | XactBank_StopAll | 78 | L1 | vt+0x20 (bool release). Skips cues with flag 0x20. release: XactCue_Release. |
| 0x00451D70 | XactBank_StopAllForce | 72 | L1 | vt+0x24. Same, ignoring flag 0x20. |
| 0x004512E0 | XactBank_IsAnyPlaying | 95 | L1 | vt+0x28. Any cue `GetState == 8` (PLAYING). |
| 0x00451280 | XactBank_IsCuePlaying | 92 | L1 | vt+0x2C (uint* cue, char out[64] name or 0). |
| 0x00450F40 | XactBank_CueVt0 | 42 | L0 | vt+0x30 (uint* cue): cue record vt[0]. |
| 0x00450F10 | XactBank_GetCueElapsed | 39 | L1 | vt+0x34 (uint* cue): `cue+0x14` (frames ticked). |
| 0x00451C70 | XactBank_SetVolume | 118 | L1 | vt+0x38 (float, frames): bank volume ramp `+0x94/+0x98/+0x9C`. |
| 0x00451AD0 | XactBank_SetCueVolume | 123 | L1 | vt+0x3C (uint* cue, float, frames): `cue+0x28/+0x2C/+0x30`. |
| 0x00451AA0 | XactBank_SetCuePan | 46 | L1 | vt+0x40. |
| 0x00451BA0 | XactBank_SetPaused | 60 | L1 | vt+0x44 (x): `+0xA0` and each `cue+0x40`. |
| 0x00451040 | XactBank_GetCueVolume | 39 | L1 | vt+0x48. |
| 0x00450FF0 | XactBank_CountCues | 74 | L1 | vt+0x50. Sum of `IXACTSoundBank::GetNumCues`. |
| 0x00451220 | XactBank_HasCue | 88 | L1 | vt+0x54 (name). |
| 0x00451DC0 | XactBank_Tick | 220 | L1 | vt+0x58. Advances the bank ramp, ticks every cue. |
| 0x00451340 | XactBank_StartCue | 247 | L1 | (int* out, sbIndex, cueIndex, params*). Instance limits from params, picks a free record (or steals the oldest non-0x1-flag one), XactCue_Prepare, `IXACTCue::Play`, first tick. |
| 0x00450E10 | XactBank_CountCueInstances | 63 | L1 | |
| 0x00450E50 | XactBank_CountCueUnstarted | 69 | L1 | |
| 0x00450EC0 | XactBank_PickStealSlot | 71 | L1 | |
| 0x00451070 | XactBank_ResetFields | 93 | L1 | From the ctor 0x4740D0. |
| 0x00450B50 | XactCue_Ctor | 192 | L1 | vtable AA_CSoundCue_XACT. |
| 0x00451700 | XactCue_Prepare | 189 | L1 | `IXACTSoundBank::Prepare`, "Volume" variable index -> `+0xC`, length -> `+0x10`, sb/cue/params -> `+8/+0x18/+0x1C/+0x44..+0x54`, friendly name -> `+0x58`. |
| 0x004519C0 | XactCue_Release | 129 | L1 | `IXACTCue::Stop(1)` + Destroy, `+4 = 0`, resets the record. |
| 0x00451A50 | XactCue_Restart | 70 | L1 | Destroys and re-prepares the same cue. |
| 0x00451EA0 | XactCue_Tick | 1106 | L1 | `GetState == 0x20` (STOPPED): flag 4 -> XactCue_Restart + Play, else XactCue_Release. Applies `vol = cue+0x28 * bankVol` (flag 8: 1.0; paused without flag 0x10: 0) to the "Volume" variable in dB (-85 below 0.01), pan via 3D calc, `+0x14++`. |
| 0x00450F70 | XactCue_GetLengthFrames | 112 | L1 | From `IXACTCue::GetProperties` (H: length in ms * 60 / 1000). |
| 0x004517C0 | WaveBankDb_Register | 205 | L1 | Table 0x00A5C1A8, 0x40 x `{data ptr key, IXACTWaveBank*, refcount}`. Same data pointer -> refcount++ and reuse; else `CreateInMemoryWaveBank`. |
| 0x00451B50 | XactEngine_SetCategoryVolume | 75 | L1 | AA_CSoundEngine_XACT vt+0xC (name, float 0..100): GetCategory, SetVolume(`v*0.5/100`). |
| 0x00450FE0 | XactEngine_Get | 6 | L1 | Returns 0x009D6938 (the engine object; `+4` = IXACTEngine*). |
| 0x00452540 | Xact_RegisterDll | 163 | L0 | Runs `REGSVR32 -s XACTENGINE3_7.DLL`: the engine is **XACT 3.7**, not 2.x as MusicManager's comment says. |

### Shared with other docs (not repeated as rows)

`Engine_SetBgm` 0x0047FF60 (engine+0x1690 = match BGM id), `Sound_StopStreams` 0x004C0D80 (slots 4
and 2 `StopAll(1)`), `Sound_StopCategory` 0x004C0C20, `Scene_RequestBattle` 0x004C0CA0 (this is
really "StopAllForce on a Scene_ModeMap slot", vt+0x24; misnamed in Lobby_B_NetworkTask.md),
`Scene_ModeMap` 0x004C1060, `SceneUnloadAll` 0x0054FCF0, `FileSlotAlloc` 0x0047C930 (thiscall(mgr,
slot, size), ret 8), `FileSlotFree` 0x0047C9A0 (ret 4), `FileSlotFreeRange` 0x0047C9F0, file slot
getter 0x0047CA50 (thiscall(mgr, slot), ret 4), file slot manager getter 0x0047CA90 (returns
0x00C8E4C8, 0x3D4 x `{ptr, size}`), the match loader `PlatinumVoiceLoadRoutine` 0x00555A20 (match BGM
into file slot 0x3F at 0x5566E4), the battle bank registration `PlatinumVoiceCueTableRegister`
0x0056B850, `SCENE_CBattle::OnlineSyncStep` 0x0056BCB0, `CSS_FinishToMatch` 0x00612530,
`Engine_IsSideHuman` 0x0047DF90.

## Data

### Sound table, 0x00EBFFF8 (M)

17 entries `{u32 engineHandle, u32 valid}`; `valid` is the only "is loaded" flag. Slots 4..13 are
invalidated on every scene unload (SoundTable_InvalidateSceneSlots); 0-3 and 14-16 are boot banks.

| Slot | Offset | Bank | Loaded by |
|---|---|---|---|
| 0 | +0x00 | system SE (se00) | boot |
| 1 | +0x08 | narration (ns) | boot, reloaded on language change |
| 2 | +0x10 | **201_charaselect** (CSS song) | boot, resident for the whole process |
| 3 | +0x18 | **251_rannyu** (new challenger) | boot, resident |
| 4 | +0x20 | **the scene's music** | each scene (menus, VS, match, results, story...) |
| 5 | +0x28 | match extra music: file slots 0x40-0x43 (088_bangthem2_short + Astral, by option +0xBBB0) | battle |
| 6, 7 | +0x30, +0x38 | P1 / P2 voices | battle |
| 8, 9 | +0x40, +0x48 | P1 / P2 SE (H) | battle |
| 10, 11 | +0x50, +0x58 | stage/system battle SE (H) | battle |
| 12, 13 | +0x60, +0x68 | extra voice/SE (story, ending) | battle (optional), ending, story |
| 14-16 | +0x70.. | `sound/sample.pac` banks | boot |

### Engine bank handles (M for the order, H for the exact numbers)

Handles are allocated in order and never reused inside a level. A stock install has 7 boot banks
(handles 0-6, sample.pac ships), so a scene's first bank is handle 7 (the main menu music), and in
a match the battle registers slots 6, 7, 8, 9, 10, 11 (handles 7-12) and then slot 4: **handle 13 =
the match music**. That is the only reason MusicManager's hard-coded "Bank[13]" works in matches.
Outside a match handle 13 usually does not exist (count 8 in the main menu, 7 in the CSS), or is
some other bank in a scene that allocates more (gallery items, ending, story). Always go through
`table[4]`.

### CSoundBank_XACT (0xA4 bytes) (M)

`+4` cue record count, `+8[16]` IXACTSoundBank*, `+0x48` SB count, `+0x4C[16]` WaveBankDb handles,
`+0x8C` WB count, `+0x90` cue records (0x98 each), `+0x94` volume, `+0x98` target, `+0x9C` step,
`+0xA0` paused.

### Cue record, AA_CSoundCue_XACT, 0x98 bytes (M)

| Off | Meaning |
|---|---|
| +0x00 | vtable |
| +0x04 | IXACTCue* (0 = free / finished) |
| +0x08 | IXACTSoundBank* it came from |
| +0x0C | "Volume" variable index (short) |
| +0x10 | length in frames (H: from the cue properties) |
| +0x14 | frames ticked since start |
| +0x18 / +0x1C | SB index / cue index |
| +0x20 / +0x24 | last applied volume / pan |
| +0x28 / +0x2C / +0x30 | volume / target / step |
| +0x34 / +0x38 / +0x3C | pan / target / step |
| +0x40 | paused |
| +0x44 | play flags (the `flags` argument of Bgm_PlayIndex): 4 = restart when it stops, 8 = ignore bank volume, 0x10 = ignore pause, 0x20 = immune to StopAll; 1 and 2 not identified |
| +0x48 / +0x4C | max instances / max unstarted |
| +0x50 | requested record (-1 = any) |
| +0x54 | volume % (100) |
| +0x58 | **cue friendly name**, char[64] (`000_btl_rg`, `204_mainmenu`...) |

### Other globals

- `0x00A23630` sound holder (above). `0x009D6938` AA_CSoundEngine_XACT, `0x009D693C` IXACTEngine*.
- `0x00A5C1A8` WaveBankDb (0x40 x 12 bytes).
- `0x00C903B0 + 0x1690` = match BGM table index (`Engine_SetBgm`); `+0x168C` = match stage id
  (read by the loader for `sound/bg_env/`). Both are match *requests*; the loader indexes 0x9DC650
  with `+0x1690` unchecked.
- `0x009DC650` filename table, 175 entries; 160-174 are voice-pack format strings, 175 is null,
  176+ is a tutorial voice table. Readers with a fixed index: 0x4764CB.. (voice), 0x483ACF (85),
  0x483B55 (72), 0x506E9B / 0x6AD6D6 / 0x6C39FD / 0x6E0048 / 0x7310FB (77), 0x54BC99 / 0x72DE4C (75),
  0x54D09F / 0x629D41 / 0x70807F (86), 0x5F9158 (71), 0x6160DF (73), 0x61C9F2 (84), 0x629DD0 (74),
  0x629E5F (87), 0x6F72C4 (65), 0x55672B (58), 0x556787..0x55686F (97-105, Astral). Indexed
  readers: 0x5566E4 (match), 0x66E401 (Extra), 0x685B14 (Abyss), 0x6E9B20 (Legion), 0x74B8D0
  (Lobby), 0x76C41C (story name lookup), 0x556D07 (`[eax*4+0x9DC634]`, H: tutorial).

## How it works

### A scene's song (M)

1. **Init** (`Scene_MarkResourceLevels`, then): `File_GetSize("data/sound/BGM/" + [0x9DC650+4k])`,
   `FileSlotAlloc(slot, size)`, async read request (0x408E70). The table pointer is read here, once
   per scene entry, which is why a pointer swap is heard "next time the screen comes up".
2. **Wait** state until the read completes (`0x408A40` on the request).
3. **Start** state: `SoundTable_LoadBank(4, &slotBuffer, 1, 0)`, `Sound_SetStreamsVolume(100, 0)`,
   `Bgm_PlayIndex(&0, &h, &cue, flags, 100)`. Bgm_PlayIndex first stops slots 4 and 2.
4. **Leave**: usually `Sound_SetStreamsVolume(0, 0x14..0x1E)` (fade over 20-30 frames), then the
   unload state `Scene_UnloadAllAndFreeSlots`: SceneUnloadAll -> SoundEngine_FreeFromLevel(0)
   destroys every scene bank (XactBank_Clear releases its SB/WB), SoundTable_InvalidateSceneSlots,
   then file slots 0x82+ are freed. File slots below 0x82 (0x3F match BGM, 0x40-0x43) stay
   resident until overwritten.

Per scene: see the *_StartBgm rows. Flags: 0 for main menu, title, lobby, battle; 4 (restart on
end) for gallery, library; 2 for VS, story select, staff roll, extra.

### Character select (M)

CSS loads no music. Css_StartBgm plays cue 0 of the **resident** slot 2 bank (201_charaselect,
loaded at boot). Slot 4 is invalid during CSS (the previous scene's unload cleared it).
`CSS_FinishToMatch` calls Sound_StopStreams unless the next scene is 0xB/0xC/0xD.

### Match (M)

The VS screen starts the loader `0x555A20`: file slot 0x3F = `[0x9DC650 + engine+0x1690]`, 0x40 =
088_bangthem2_short, 0x41-0x43 = Astral set. `0x56B850` registers slot 4 from file 0x3F and slot 5
from 0x40-0x43, then (offline) `Bgm_PlayIndex(&0, .., 0, 100)`; online the same call waits for the
netplay sync in `SCENE_CBattle::OnlineSyncStep`. Astral/Bang music plays from slot 5 via
Slot5_PlayIndex. Replays use the same path; the id comes from the replay header through
Engine_SetBgm (old replays get ids > 0x22 bumped). The mod hooks the table read at 0x5566E4 to
load the match's first Jukebox song there (MusicSelect.md, option A2).

### Bang's theme and the Astrals: who starts them (M, 2026-12-20)

- File slots 0x40-0x43 are read by the match loader into resident buffers; `{data, size}` at
  `0x88E4C8 + slot * 8`. The size is the file's **rounded up to 512 bytes** (8279148 -> 8279552).
  Slot 5's bank plays from those buffers in place (writing them changes what is heard).
- Bang: 0x55F780 loops over both sides; a Bang (player object +0x34 == 8) in Overdrive
  (FUN_00571BB0: `[engine + 0x25E8 + side*4] + 0x1C0 != 0`) makes `[ebp-0x70]` non-zero, and with
  flag 0x4000000 clear the call at **0x55FF65** (`mov [ebp-0x7C], 3; call Slot5_PlayIndex`, cdecl,
  plain `ret`) starts cue 3. 0x4BEF10 has exactly two callers: 0x55FF65 and 0x561DEF.
- Astral: **0x58D9C0** is stdcall(variant) reached only through entity vtable slot 1032 (base
  vtable 0x9509E4 -> 0x951A04, player vtable 0x9565F4 -> 0x957614; no direct calls). Its `ecx` is
  the object whose script ran it (ignored by the game); the performer is that object or its root
  player (+0x1E8). It calls 0x561DB0 (flags check, cue `variant`, flag 0x80000000, slot 4 muted).
- Music sharing uses both (MusicShare.cpp "Overlay songs"): the Bang call's rel32 redirected and
  the two vtable entries wrapped, so the performer's song is written into the cue's buffer before
  the game starts it.

### End of song (M/H)

The game never re-triggers music itself. With flag 4, XactCue_Tick restarts a stopped cue. With
flag 0 (menus, battle) a stopped cue is released; songs keep playing because the loop is authored
in the .xsb (H, every shipped BGM loops in game).

### Volume (M/H)

"Music" is an XACT category (from shared_setting.xgs); `Sound_SetMusicVolume(v)` sets it to
`v*0.5/100`. Which category each cue uses is in its .xsb, not in the exe: that every BGM .pac
uses "Music" is (H), supported by the Jukebox's out-of-match player silencing all game music with
`Sound_SetMusicVolume(0)` (72ba812). On top of that: a bank volume ramp
(SoundTable_SetSlotVolume / Sound_SetStreamsVolume, used for fades) and a per-cue volume (the
`volPct` argument, always 100 for music), both applied through the cue's "Volume" variable.

## Native Jukebox playback: design

### (a) Read the current song, anywhere (game thread)

```
table   = (u32*)0x00EBFFF8;                       // SoundTable_Get
holder  = 0x00A23630;  banks = *(void***)(holder+4);  count = *(u32*)(holder+0x10);
for slot in {5, 4, 2, 3}:                          // priority: Astral > scene > CSS > jingle
    if (!table[slot*2+1]) continue;                // valid
    h = table[slot*2];  if (h >= count) continue;
    bank = banks[h];  if (!bank) continue;
    n = *(u32*)(bank+4);  cues = *(u8**)(bank+0x90);
    for i < n: cue = cues + i*0x98;
        if (*(void**)(cue+4) == 0) continue;       // no live IXACTCue
        name = (char*)(cue+0x58);                  // e.g. "204_mainmenu"
        elapsed = *(u32*)(cue+0x14); length = *(u32*)(cue+0x10);
        return (slot, name, elapsed, length);
```

Map `name` to a table index by comparing it, case-insensitively, with the base name of each
0x9DC650 entry without `.pac` (a replacement keeps the original cue name, so it maps to the entry
it replaces; `205_abyss` is entries 76 and 109, both fine). In a match, `engine+0x1690` is the id
the loader used, but the mod itself has written that field before, so prefer the cue name. For
"really audible", call `bank->vt+0x28` (XactBank_IsAnyPlaying) or check that the slot's bank
volume (`bank+0x94`) is not 0. Do this on the game thread: scene unload frees banks.

### (b) Play a chosen song natively

**Pre-scene (no code calls, already proven):** BgmReplacementManager's pointer swap in 0x9DC650 for
the entry the next scene reads (75 main menu, 77 gallery/library/story select, 71 title, 84 VS, the
match entry `engine+0x1690`, ...). Heard from the next scene entry. Not usable for 72 and 85 (read
once at boot) or for a change mid-scene.

**Any moment (the runtime path), replacing PlayTrackPhysically:**

1. Read the `.pac` (inflated) into a **mod-owned buffer** B (keep the previous one, P).
2. `table = SoundTable_Get()`. `reuse = table[4].valid ? 1 : 0`. **Never pass reuse 1 when slot 4 is
   not valid**: SoundTable_LoadBank would recreate handle 0, the system SE bank.
3. Optional fade: `SoundTable_SetSlotVolume(4, 0, 20)`, wait 20 frames.
4. `void* ref = B; SoundTable_LoadBank(4, &ref, 1, reuse);` (cdecl, 4 args). With reuse 1 the old
   bank (and its cue, and its WaveBankDb refcount) is destroyed first: exactly Gallery_RestartBgm.
   With reuse 0 (CSS, or a scene whose music bank was never made) a new handle is allocated above
   the scene level, so the scene unload frees it.
5. `SoundTable_SetSlotVolume(4, 100, 0)` (not Sound_SetStreamsVolume, which also moves every SE bank).
6. `int idx = 0, h, cue; Bgm_PlayIndex(&idx, &h, &cue, 4, 100);` (cdecl, 5 args; flag 4 loops by
   restart). For a .pac with several cues, `Bgm_PlayByName(cueName, &h, &cue, 4, 100)`.
   Bgm_PlayIndex stops slots 4 and 2 first, so in the CSS it also silences the resident CSS song.
7. Free P only when no bank references it: after step 4 with reuse 1, or once `table[4].valid`
   is 0 or its handle changed (scene unload). Never free under a live bank: XACT reads in-memory
   wave banks in place (the black-screen summary bug).

**Giving the scene its song back:**
- Scenes with their file still loaded: repeat steps 4-6 with that file slot's buffer
  (`FileSlot_Get(mgr, slot)`; 0x36A main menu, 0x3A2 gallery, 0x394 library, 0x39B story select,
  0x38C lobby, 0x83 title/VS, 0x3F match) and the scene's flags (table above).
- CSS: `Sound_StopStreams()`, then `CssBgm_PlayIndex(&0, &h, &cue, 100)`. Do not rebuild slot 2: it is
  loaded once per process.
- Otherwise do nothing: the next scene unload removes the mod's bank and the next scene starts
  its own.

**Where to hook, if the Jukebox should replace a scene's song as it starts:** the entry of
Bgm_PlayIndex 0x004BF1A0 (cdecl, 5 args, 27 callers), Bgm_PlayByName 0x004BF020 and
CssBgm_PlayIndex 0x004BF2B0, each a 5-byte JMP to a same-signature C++ function that calls the
original through a trampoline, then performs steps 4-6. Byte-check the prologues (0x4BF1A0:
`55 8B EC 83 EC 24`) and scan for jumps into them first. The caller identifies the scene
(return address), and the cue index it asked for tells which song of a multi-song bank (Winner).

**What this removes from today's MusicManager:** the hard-coded engine bank 13, direct
InitCues/AddWaveBank/AddSoundBank calls, the memset of the bank's SB/WB arrays (it leaks
WaveBankDb refcounts: the next .pac read into a buffer at the same address would be matched to
the stale IXACTWaveBank), the play-controller slot scrubbing at 0x00A128BC (unknown object), the
writes to `engine+0x1690` (the match loader indexes the filename table with it unchecked, and
replays record it), and the CSS cursor writes. Inside a match, `table[4]` is handle 13 anyway, so
behaviour there does not change.

### Why the CSS broke on 2026-10-08 (M)

`28deec9` (10-08) made the Jukebox refuse outside matches after "main menu -> Training" left the
CSS with no cursor and no input. That day's `PlayTrackPhysically` STEP 1 wrote
`engine+0x118 = 0`, `+0x11C = 0`, `+0x128 = -1` ("deactivate audioManager BGM slot 0") and then
restored a once-per-process capture of `+0x118/+0x11C`; `ClearBgmForSceneExit` did the same on
every scene change. `engine+0x118` is player block 0 (0x710 bytes per side): `+0` is the "side is
human" flag (`Engine_IsSideHuman` = `block+0 == 1`), `+4` the ruleset/version the roster and stage
picker key on. Captured in the main menu, where the menu code clears both blocks, the capture is
0; restored on the transition into character select, it marks side 0 as not human, and
`CssUi_Setup` 0x0060A3F0 (`Engine_IsSideHuman` call at 0x0060AE7A; not human -> `panel+0x374 = 1`, `panel+0x28 = 0`, a CPU panel)
builds the CSS without a human cursor. The audio side was most likely inert: with 8 engine banks in
the main menu the `bankCount > 13` guard skipped every XACT call (H, count from code). The block
writes were removed the next day (`df1f285`, for an online desync), so the "only in a match" rule
guards against a bug that no longer exists; the remaining out-of-match problem is that "bank 13" is
not the music bank there.

### Risks

- Game thread only (the bank tick and scene unload run there; H that XACT DoWork does too).
- reuse 1 with slot 4 invalid wipes the system SE bank (L).
- Handle capacity 0x40: allocate with reuse 0 at most once per scene.
- A malformed .xsb trips the `SUCCEEDED(hr)` assert in XactBank_AddSoundBank (debug screen):
  validate files first (ReadPacCueName).
- Bgm_PlayIndex also stops the CSS song (slot 2); Sound_SetStreamsVolume moves SE too.
- Scenes that later address their own cue (`outCue`) keep working with reuse 1 (same handle,
  record 0); verify Winner (3 songs in one bank) and story (by name).
- Online: purely local and cosmetic (tournament rule), as long as `engine+0x1690`, `+0x168C` and the
  player blocks are never written.

### Verify in game

1. Log `table[0..16]`, holder count and slot 4's cue name in each scene: confirm the slot map, the
   handle numbers (7 boot banks, 13 = match music) and cue names = base names.
2. Main menu: runtime path with reuse 1, song changes; leave to CSS: cursor and input normal,
   CSS song plays; back to main menu: its own song.
3. CSS: reuse 0 path; the CSS song stops; enter a match: the match song plays; count of handles
   after CSS unload back to 7.
4. Gallery item 100/101 then back (game's own restart) after a mod song.
5. Mid-match swap and rematch, replay theater, online vs vanilla (no desync, no checksum change).
6. Music volume 0 silences the mod's bank (category check).

## Open questions

- **Flags 1 and 2 of the cue record** (`+0x44`): VS, staff roll, story select pass 2. Settle by
  reading XactCue_Tick/0x4523B0 fully. Blocks nothing for the design (use 4 or 0).
- **Do BGM cues loop in the .xsb** (flags 0 songs never end)? Parse one .xsb's loop count, or
  play the main menu past its length. Blocks the end-of-song handling for flag 0.
- **Category of each BGM cue** ("Music"?): parse an .xsb's sound category index against
  shared_setting.xgs. Supports the volume answer.
- **Which scene owns 0x54CB20 / 0x54CA50**, and whether replay theater and tutorial menu start
  their 0x394 file through 0x6ACB00. Grep their state tables.
- **What 0x00A128BC is** (MusicManager's "play controller", 0x124-byte slots, `+0x118` status):
  near 0x00A12890 used by 0x4BEA90 (H: lip-sync/voice timing). Needed only to delete the scrub
  safely (it should not reference a bank built by SoundTable_LoadBank).
- **Who plays slot 3 (251_rannyu)** and when slot 5 takes over in a match (Astral), so the reader
  can prefer the right one: callers of Slot5_PlayIndex 0x55F780, 0x561DB0.
- **Exact engine bank count per scene**: confirm 8 in the main menu, 7 in CSS, 16 in a match by
  logging `*(u32*)0x00A23640`. Confirms the CSS-breakage reasoning.
- **XACT DoWork thread**: confirm the AA_CSoundCtrl task runs on the main thread before calling the
  runtime path from the overlay's frame hook.
