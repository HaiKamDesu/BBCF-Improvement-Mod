---
name: bbcf-linux-test
description: >
  Test the BBCF Improvement Mod under real Linux Steam + Proton on this PC (WSL2 distro
  BBCFLinux, RTX 3050 through the `gpu` preset, parallel instances, virtual pads). Use for any
  Linux/Proton/Steam Deck report, a Linux check before a release, the launch-option matrix, a
  Windows-vs-Linux parity check, or controller tests on Linux. Trigger: "test on linux",
  "proton", "steam deck", "wine", "linux parity", "linux report", "launch options on linux".
---

# Testing the mod on Linux (BBCFLinux)

All the tooling lives outside the repo, in `/mnt/c/Users/Usuario/bbcf-agentctl/linux/`.
`bbcflx` is the control tool. Its `README.md` there is the source of truth for verbs, presets
and gotchas: read the sections you need before you start. Research notes and measured results
are in `docs/Research/LinuxWineCompatibility.md` (section 13 onwards).

## Before you start (rules)

- **One game per Steam account.** Linux Steam is logged in to Kam's account. Never run a
  Linux game while BBCF runs on Windows (Kam playing, or a bbcfctl test), and the reverse.
  Ask before taking the PC, because input needs the Windows foreground.
- **Steam Cloud stays OFF** for BBCF in the Linux client.
- **Production replay servers** (89.167.76.6, replays.blazqueue.com, bbreplay.ovh) are blocked
  inside the distro at every boot (`bbcflx-block-prod`). Don't undo that. The test settings.ini
  that `inst`/`deploy` write turns uploads, palette downloads, update checks and music sharing off.
- **When done, run `bbcflx down`.** It stops the game and Steam and releases the keepalive.
- **Kill processes by PID only.** Never `pkill -f` a pattern that is in your own command line.
- **`wsl.exe` mangles `$`, pipes and parentheses.** Put shell logic in a script file. A mangled
  `rm -rf dir/$v` once deleted the prefix snapshots.

## The fast path

1. `bbcflx steam`, which starts Steam plus the keepalive. Then `bbcflx deploy <dll|zip>` to put
   a build into the Linux install. Use a **Debug** build when you need the mod's automation
   (BootInto, hurry, teleports); Release ignores automation.
2. **Always use the `gpu` preset** for modded tests: `bbcflx launch gpu`, or
   `bbcflx inst NAME SNAP MOD PROTON gpu`.
   - It runs on the RTX 3050 at 60 fps, through wined3d on Mesa d3d12, with WoW64.
   - The default `dxvk` preset is CPU-only here (about 12 fps) and crashes modded builds at the
     main menu, but only on this machine.
   - DXVK on a real GPU **cannot** be tested here, because dozen only supports Vulkan 1.2. Say so
     whenever a result depends on the renderer.
3. **Run checks in parallel:**
   - `bbcflx inst` makes hard-linked game copies, each with its own prefix copied from
     `prefix_snapshots/{8.0-103,9.0-203,11.0-100}`;
   - then use `-i NAME <verb>` per instance;
   - 4 instances in parallel is measured to work.
4. **Launch-option or Proton-version questions:** use `bbcflx matrix`, which runs 8 cells in
   about 5 minutes. The real Steam launch option is set with `bbcflx setup - none|override|laa|both|wrap`
   (Steam closed).
5. **Drive the game:**
   - `seq` and `run` take bbcfctl step syntax;
   - prefer `waitlog`/`pressuntil` on DEBUG.txt over fixed waits;
   - mouse coordinates are relative to the game window.
   - **Use the automation bridge.** `autoctl.exe` runs inside the game's Wine session and relays
     the mod's automation commands through files. Drive it with
     `bbcflx -i NAME auto start | state | wait | teleport | openwindow`; title to live training
     takes about 8 s. It needs a Debug build: instances write automation.flag, and `deploy`
     copies the debug CRT DLLs, which no Proton prefix has.
   - **Typing into Wine's file dialog:** use `setup/typefile.sh`, which keeps backslashes intact.
   - **Only the focused instance takes input.** wined3d minimises a fullscreen instance that loses
     focus (launching or focusing another one does it) and WSLg never restores it: keys/clicks go
     nowhere and `shot` shows a stale frame. Run `bbcflx -i NAME restore` before driving it; DEBUG.txt
     `[Focus] ... minimized=0` confirms. Automation (`auto teleport` etc.) works on any instance.
   - **Clicks:** `-i NAME` clicks need no offset (handled). A windowed game has a title bar: at
     1920x1060 add (38, 59) to the target. After a window-mode/resolution change run
     `instwait NAME 10` (the X window is renamed back) and answer the 15 s keep prompt quickly.
   - Proton names for `inst`/`instlaunch`: `proton11`, `proton9`, `proton8`.
   - Find each click target in a screenshot, then confirm with the mod's `[OverlayInput] imguiPos`.
6. **Controllers:** `setup/vpadctl.sh start xbox|ds4|ds5|generic N`, then `send N "tap A"`, then
   `stop N` (as root). These are uinput pads only. A real DualShock's raw-HID duplicate can't be
   made here (no UHID in the WSL kernel).
7. **Evidence:**
   - `bbcflx collect NAME` writes result.json plus logs;
   - `bbcflx shot` captures, falling back to `winshot.ps1` when the X capture is black;
   - put results under `D:\Temp\linuxtest\<topic>\`.

## Known results (don't re-measure unless the code changed)

- **dinput8 loading:**
  - Proton 11 loads the mod with no launch option.
  - Proton 8/9 need `WINEDLLOVERRIDES="dinput8=n,b"` once; after that the mod writes the per-app
    override itself (`EnsureWineDinput8Override`).
  - `PROTON_FORCE_LARGE_ADDRESS_AWARE` is a no-op: Proton defaults to 4 GB.
- **4 GB fixes** key off the real address space (`LargeAddressAware::HasLargeAddressSpace`), so they
  apply under Proton.
- **Updater** works end to end through `steam://`.
- **Controllers:** the Wine gate was lifted 2026-12-20. Pads appear as "Xbox controller N" via XInput
  and are each listed once.
- **Music conversion** falls back to PCM wave banks (Wine has no WMA encoder).
- **Parity sweep 2026-12-20** (`docs/Research/LinuxWineCompatibility.md` section 14): the overlay, wizard,
  Spanish, stage browser, Jukebox, Replay Theater with rewind, training overlays, Steam overlay and
  alt-tab all behave as on Windows. bbcfim:// links use a freedesktop handler under Wine. Wine's old-style
  file dialog is used instead of the modern one.
- **Third pass** (section 14.2): custom song in a match (replacement and every-match), Jukebox click to play,
  a dummy action trigger, TAS record/playback, the CSS palette, fullscreen/windowed and resolution changes,
  and Clear cache all match Windows. `DefaultMusic` only takes game track ids; every-match songs need
  "A match starts with: the next CD". Debug automation bypasses the Training tools switch.

## Reporting

Report Linux results as a parity table: feature | Linux result | difference from Windows |
fix/commit. Fixes go on a worktree branch off the release branch, with no trailer and never
pushed. List separately anything that still needs real hardware (a real PS pad, DXVK on a
native GPU, Steam Deck) or a second Steam account (online).
