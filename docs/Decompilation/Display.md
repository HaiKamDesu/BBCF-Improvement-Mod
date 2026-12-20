# Display: resolution, render size, aspect ratio, Screen Option, the render pipeline

How BBCF (Steam build 11073075) sizes and shows its picture, what the in-game **Display Options >
Screen Option** menu changes and where it keeps it, and how the frame reaches the screen. Mapped
2026-12-05 for the mod's Interface page (src/Overlay/Window/InterfaceSettingsPage.cpp), which is a
second view onto the same options.

## Summary

- The game's native canvas is **5:3, 1280x768**. "Rendering Mode" picks the render size: the
  selected resolution, or fixed 5:3 sizes 1280x768 / 2560x1536 / 3840x2304.
- **Keep Aspect Ratio keeps 5:3**, not 16:9: on a 16:9 screen it renders a centred 5:3 box with
  side bars. The ratio is one double (0x00851338, 1.6666666) loaded once by `App_ComputeRenderSize`.
- With Keep Aspect Ratio off the game renders at the screen's own shape and **lays its HUD out for
  it**: per-render-size text offsets exist for 1920x1080, 1600x900, 1366x768 and 1280x768, and a
  4:3 resolution (verified at 1400x1050) gives a real 4:3 layout - whole HUD re-placed inside 4:3,
  characters unsquished, the camera showing a narrower slice of the stage. On a 16:9 monitor in
  borderless mode Windows then stretches that 4:3 backbuffer to the window.
- The "squish" players remember: Rendering Mode 1280x768 (5:3) shown on a 16:9 screen with Keep
  Aspect Ratio off is stretched. The game has no 16:9 fixed render size.
- Every frame is drawn into a window-sized scene render target and copied to the backbuffer with a
  LINEAR `StretchRect` (measured with the mod's D3D wrapper, see [Render pipeline](#render-pipeline)).

## Functions

| Address | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x0043C820 | App_ComputeRenderSize | 725 | L1 | fastcall(app), ret. From Rendering Mode `app+0x104` (byte): 1 -> render 0x500x0x300 (1280x768), 2 -> 0xA00x0x600, 3 -> 0xF00x0x900, else the screen size `app+0x134/+0x138`. If Keep Aspect Ratio `app+0xE4` != 0: window size (`GetSystemMetrics` when `app+0xD4` fullscreen) is fitted to **5:3** (`fld qword [0x00851338]` = DD 05 at 0x0043C932, operand at 0x0043C934, the only load of the ratio here) giving bars `iVar7/iVar6`; with Rendering Mode 0 the render size becomes the box. Writes render size `app+0xB4/+0xB8` and copies to `app+0x12C/+0x130`, picture offset `app+0x114/+0x118`, picture size `app+0x11C/+0x120`. |
| 0x0043AEA0 | App_ApplyDisplayOptions_AltEnter | 1432 | L1 | fastcall(app), ret. Called from `UiManager_Tick` (0x00699040) on Alt+Enter only. Reads the option data (resolution index `+0x57E78`, w/h `+0x57E7C/+0x57E80`, validated against the mode table; Keep Aspect `+0x57E84` -> `app+0xE4`; Rendering Mode `+0x57E88` -> `app+0x104`; V-sync `+0x38` -> present interval at `app+0x6C/+0xA4`), sets `app+0xBC = 1` (device reset needed), resizes the window. |
| 0x0043DBE0 | App_ApplyDisplayOptions | 1517 | L1 | fastcall(app), ret. **What the Screen Option menu calls** after writing its values (`App_Get(); App_ApplyDisplayOptions()`, 0x00712xxx). Returns early (only `FUN_0043E1D0`) when fullscreen `app+0xD4`, resolution `app+0xF1`, Rendering Mode `app+0x104` and Keep Aspect `app+0xE4` all equal the option data; otherwise reads the option data, `App_ComputeRenderSize`, window position/size, `app+0xBC = 1` (device reset, done later in the frame loop). To force a recompute and device reset without changing an option (the mod's fit or scaling filter changed), make `app+0xE4` differ first. |
| 0x0043E280 | App_IsNotNative1080 | 67 | L2 | fastcall(app). False for render 1920x1080, true for 1280x768, else `width != 1920`. One of several per-render-size checks used by text/HUD layout. |
| 0x004665A0 | UiText_AdjustY_A | 145 | L2 | Text y offsets per render size: 1920x1080 +6, 1280x768 +6, 1600x900 +3, else by height. |
| 0x00466640 | UiText_AdjustY_B | 177 | L2 | Same family: 1920x1080, 1280x768, 1366x768, height thresholds. |
| 0x0064D340 | ScreenOption_Build | 5278 | L1 | void. Builds the "Screen Option" window ("ScreenOptionWindow"): item ids 0xB Upper HUD (`MOSS_TopCockpit`), 0xC Lower HUD, 0 FPS, 1 FSAA, 6 ScreenSize (list `"%d x %d"` from the mode table), 7 RenderingMode (`MOSS_RenderingModeV%d`), 4 ScreenMode, 5 KeepAspectRatio, 8 VSync, 9 Bloom, 0xA CharaBlendFilter (Blur), 0xD Default, 0xE Exit. |
| 0x00711720 | MainMenu_KeyConfigChangedCheck | | L1 | (misnamed) The options menu task. Case 0x2A writes the Screen Option values into the option data (table in [Data](#option-data-screen-option)) then `App_ApplyDisplayOptions`. Its exit path (flag `menu+0x6BFE`) is where leaving Screen Option ends up saving. |
| 0x0077C410 | DisplayModes_Build | 33 | L2 | Fills the resolution table (widths 0x00A5A1F0, heights 0x00A5A2F0, count 0x00A5A4F0) once, guard bit 0x00A5A4FC & 1. |
| 0x004BB460 | OptionMgr_RequestSave | 131 | L1 | thiscall(optMgr, int copyNow, int arg), ret 8. Save request kind 0 (the system save). Only when idle (`optMgr+0x1B11F0 == 0`): copies 0x61D8 bytes of profile data to `optMgr+0x4388`; when `copyNow == 0` also snapshots the live option data `optMgr+8` (0x588B8 bytes) to `optMgr+0x588C0`; then `+0x1B11F8 = copyNow`, `+0x1B11FC = arg`, `+0x1B11F0 = 1` (busy), `+0x1B11F4 = 0` (kind). Seen called with (0, -1) when Screen Option is left. |
| 0x004BB2C0 | OptionMgr_RequestSaveKind7 | 56 | L1 | thiscall(optMgr, arg), ret 4. Kind 7 request, same idle check. Called just before kind 0 by the save sequence on Screen Option exit. Siblings: 0x004BB300 kind 2, 0x004BB350 kind 3, 0x004BB3A0 kind 5, 0x004BB3E0 kind 6, 0x004BB410 kind 1. |
| 0x004BB010 | OptionMgr_IsBusy | | L2 | Polled by the save sequence until the request finishes. |
| 0x004B9F70 | OptionMgr_SaveStep | 236 | L2 | Task callback (no static callers). Advances `DAT_00EA97C8` 1 -> 2 -> 3 and sets `optMgr+0x1B11F0` (2 working, 3 error, 0 done). The save path builder `FUN_004CB210` ("Save\\bbsave.dat") is reached from here on the main loop (stack at 0x004B9FFB). |
| 0x006C4990 | SaveSequence_Tick | | L1 | The "SaveSequence" task (state 0x01704BF8). Its step 0x006C6E50 issues the kind 7 then kind 0 requests and polls `OptionMgr_IsBusy`. Starters (set 0x01704BF8): 0x006C43D0 (state 1, boot), 0x006C4130 SaveSeq_Start (0x21), 0x006C3BE0 (System Options "save"), 0x006C3C80, 0x006C3FB0, 0x006C4070, 0x006C41F0, 0x006C45A0, 0x006C4670. None of the nine fired when Screen Option was left, so that save is started some other way (open question). |

## Data

### Option data (Screen Option)

`GetOptionData()` (0x004B9700) returns the live option block; offsets used by the Screen Option:

| Offset | Option | Values |
|---|---|---|
| +0x3C | Upper HUD | slider |
| +0x40 | Lower HUD | slider |
| +0x44 | Display FPS | 0/1 |
| +0x48 | Anti-alias (FSAA) | 0 off, 1 2x MSAA, 2 4x MSAA (capped at the adapter's max `app+0xF2`; 3/4 other modes) - `FUN_0043C6A0` |
| +0x34 | Screen Mode | 0 Windowed, 1 Borderless, 2 Fullscreen (verified in game) |
| +0x38 | V-SYNC | 0/1 (-> present interval 1 or immediate) |
| +0x57E84 | Keep Aspect Ratio | 0/1 |
| +0x57E78 | Resolution | index into the mode table |
| +0x57E7C / +0x57E80 | Resolution width / height | copied from the table |
| +0x57E88 | Rendering Mode | 0 selected resolution, 1 1280x768, 2 2560x1536, 3 3840x2304 |
| +0xBB90 | Light Bloom | stored inverted (`== 0` means on) |
| +0x54A54 | Blur Filter (CharaBlendFilter) | byte |
| +0xBBB4 | (item 3, not on this screen) | via 0x0043B6D0 |

### App (`App_Get()` 0x0043BAF0)

| Offset | Meaning |
|---|---|
| +0xB4 / +0xB8, copied to +0x12C / +0x130 | render size (what the per-size text code tests) |
| +0xBC | 1 = device reset needed |
| +0xD4 | fullscreen |
| +0xE4 | Keep Aspect Ratio |
| +0x104 | Rendering Mode (byte) |
| +0x114 / +0x118 | picture offset inside the window (keep-aspect bars) |
| +0x11C / +0x120 | picture size |
| +0x134 / +0x138 | screen (resolution) size |

### Other

- 0x00851338: double 1.6666666 (5:3). Loaded by the instruction at 0x0043C932 (`App_ComputeRenderSize`, operand at 0x0043C934) and
  0x005EC61F (unrelated multiply). Patching the 4-byte operand at 0x0043C934 (instruction at 0x0043C932) changes the Keep Aspect Ratio
  shape without touching the other user. (The mod did this for a 4:3 Keep Aspect for one build, d8fd82d; dropped
  2026-12-06 - a 4:3 resolution already gives the game's own 4:3 layout, see below.)
- Save file: `Save\bbsave.dat` in the game folder (Steam Cloud syncs it).

## Render pipeline

Measured 2026-12-05 by logging the D3D9 calls in the mod's device wrapper (1920x1080 window):

1. `CreateRenderTargetEx` 1920x1080 (the scene) and 1920x1152 (= 1280x768 x1.5, the 5:3 canvas
   at window width); `CreateTexture` render targets 1280x768 (x6), 1920x1080 (x4), 768x768,
   768x384, 384x192.
2. Per frame: draw into the scene target; copy scene -> a 1920x1080 effects texture
   (`StretchRect`, LINEAR); draw effects back into the scene; **`StretchRect` scene -> backbuffer,
   LINEAR, source (0,0)-(1920,1080)**; the mod's overlay draws in `EndScene`; `PresentEx`.
3. The game calls `GetBackBuffer` every frame.

## How the mod shows the picture (2026-12-06)

The game asks the device for a backbuffer the size of its resolution, and in borderless mode at
another resolution than the monitor's Windows stretches that backbuffer over the window - the game
itself has no way to center it or keep its shape. The mod (src/D3D9EXWrapper/ScreenScaling.cpp):

- In `Settings::applySettingsIni` (the D3DPRESENT_PARAMETERS of every CreateDeviceEx/ResetEx) it notes
  the game's resolution and, when a fit other than Stretch or the sharp filter is chosen and the
  window's client area is another size, sets `BackBufferWidth/Height` to the client size.
- The game still renders its scene at its own resolution and lays its HUD out for it; only the
  final `StretchRect` scene -> backbuffer (step 2 of the pipeline above) is redirected: the game's
  destination (its whole resolution, or its own 5:3 Keep Aspect box) is mapped into the placed
  rectangle (Stretch, Centered at 1:1 unless too big, or Keep aspect ratio), the rest is filled
  black, and POINT replaces LINEAR for the sharp filter.
- The overlay therefore draws at the window's size; overlays that work in game coordinates
  (hitboxes) map through `ScreenScaling::GameSize`/`MapToScreen`.
- Exclusive fullscreen is left alone (the monitor switches to the resolution), and so is windowed
  (the window is sized to the resolution).

So "4:3" is simply a 4:3 resolution with Keep aspect ratio: the game's real 4:3 layout, pillarboxed.

## Verified in-game (2026-12-05)

- Resolution Setting 1400x1050, Rendering Mode "Selected Resolution", Keep Aspect off, borderless:
  the backbuffer becomes 1400x1050 (ResetEx), the HUD is laid out for 4:3, and Windows stretches it
  to the 1920x1080 window.
- Leaving Screen Option with Return writes `Save\bbsave.dat` at once (mtime 22:50:38.5 for a
  Return at 22:50:38). The writes reach the file through the SaveSequence task requests above.

## Saving from the mod: the profile trap

`OptionMgr_RequestSave` writes the **whole** save, and it takes the profile part (P$, unlocks...)
from the live profile `FUN_004783C0()+0x2128` (0x61D8 bytes) at that moment. Before the game has
loaded the profile - anywhere before the main menu first comes up - that block is all defaults.
2026-12-05: a mod-requested save during boot (to store migrated display options) reset 4,258,061 P$
to 25,000 in `Save\bbsave.dat` (value at file offset 48080); restored from a backup. The game's own
Screen Option save only happens in the menus. **Only request a save once the main menu has been up
this session, and never in a battle** (GameDisplayOptions::SafeToSave). When testing anything that
saves, back up `Save\bbsave.dat` first and check offset 48080 afterwards.

## Open questions

- What starts the SaveSequence when Screen Option is left (none of the nine known starters fired).
- Whether the device reset after `App_ApplyDisplayOptions` is safe to trigger from the mod's
  `EndScene` hook (the menu calls it from the menu task during the update).
