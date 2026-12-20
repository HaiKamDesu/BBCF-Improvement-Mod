# Linux (Wine/Proton) compatibility

**Date:** 2026-09-01; Proton runs added 2026-12-20 (§13)
**Status:** both hard blockers fixed; first real Linux Steam + Proton runs in §13 (launch
options, 4 GB, the updater, a pad). Six items open. §2 and §3 are written to be lifted
straight into release notes.
**Question:** users keep reporting "this doesn't work on Linux" — most often that custom
music does nothing. Which of the mod's Windows-only dependencies actually break under
Wine/Proton, how badly, and what would each cost to fix?

**Method:** a source audit of every Windows-only API the mod calls, then a purpose-built
probe (`tools/WineProbe/`) run natively on Windows for a baseline and again under Wine, so
the answers are measured rather than inferred. Raw output for both runs is in
`docs/Research/LinuxWineProbeRuns/`.

> "Linux" throughout means **Wine/Proton**. The mod is a Win32 DLL injected into a Win32
> game; nothing here needs a native port. Every question is "does Wine implement this".

---

## 1. Results

Probe run 2026-09-01. Wine 11.16 staging (amd64-wow64), 32-bit probe, no host GStreamer.
"After" reflects the fixes in §2.

| Subsystem | Windows | Wine, before | Wine, after |
|---|---|---|---|
| Mod DLL can load (`mfplat`/`mfreadwrite`/`mf`) | PASS | PASS | PASS (now delay-loaded) |
| Custom music / BGM replacement | PASS — 1 encoder | **FAIL — 0 encoders** | **FIXED** — PCM wave banks |
| Auto-updater (Shell zip extraction) | PASS | **FAIL** | **FIXED** — in-process inflate |
| Opus decoding | PASS | **FAIL** | still FAIL — §6 |
| Crash minidumps | PASS | PASS | PASS (walkability unverified) |
| Controller `ContainerId` | 25/25 devices | 2/2 synthetic only | still blocked — §8 |
| Platform shown in bug reports | correct | "Windows 10", no Wine version | **FIXED** |

---

## 2. What was fixed

Nine changes. Each line is phrased for release notes; the evidence is in the numbered
sections below.

### User-visible

- **Custom music and BGM replacement now work on Linux.** Wine provides no audio encoder,
  so the converter writes uncompressed PCM wave banks instead of WMA, chosen automatically.
  New `MusicWaveBankFormat` setting (Auto / Always WMA / Always PCM). Converted tracks are
  roughly ten times larger on Linux as a result. See §5.
- **The auto-updater works on Linux.** It no longer asks Windows' shell to open the zip —
  something Wine cannot do — and unpacks the update itself. See §6. (Correction 2026-12-20:
  the update check itself was still skipped under Wine until the §13 change; only then did
  any of this run. It is now verified end to end under Proton 11, §13.4.)
- **`ForceEnableControllerSettingHooks` actually does something now.** It was read *after*
  the Wine check that it exists to override, so setting it to 1 changed nothing; and the
  startup path rewrote `EnableControllerHooks = 0` into `settings.ini` on every launch, so
  the setting appeared to revert by itself each time the game started. Both fixed, and the
  flag now genuinely bypasses the platform block — see the table below.
- **Restarting the game from the Settings window goes through Steam** instead of launching
  the executable directly, so the overlay and Cloud saves survive it. Falls back to the old
  behaviour where the `steam://` handler is not registered.
- **Install instructions for Linux and Steam Deck**, including the launch option the mod
  needs in order to load at all (see below). `README.md` and `USER_README.txt`.

### Diagnostics

- **`DEBUG.txt` now reports the real platform.** Wine version, host kernel, and whichever
  of the SteamOS / Steam Deck / Proton / gamescope environment variables are set. The
  Windows version line is now marked as Wine's synthetic value rather than presented as a
  real Windows install. Every Linux bug report from here on is legible.
- **Wine detection is more reliable.** It now also checks for ntdll's `wine_get_version`
  export, which is present in every prefix — the previous registry and environment checks
  both miss setups where neither happens to be set.

### Robustness

- **Media Foundation DLLs are delay-loaded.** `mfplat`/`mfreadwrite` were load-time
  imports, so a prefix missing them, or a user setting `WINEDLLOVERRIDES=mfplat=d`, got a
  mod that silently failed to load. Verified with `dumpbin` that they moved out of the
  load-time import table.
- **The game directory is no longer round-tripped through the ANSI code page.** Under
  Proton the path runs through the Linux home directory (`Z:\home\<user>\...`), so a
  username not representable in that code page previously turned into question marks.

### What the force flag does, verified

All three gates consult it: the master gate `IsControllerHooksRuntimeAllowed()`
(`RuntimePlatform.cpp`), which every one of the ~20 functional call sites goes through;
the startup path that used to rewrite the ini (`dllmain.cpp`); and the Wine popup and reset
in `WindowManager.cpp`.

Measured by linking the real `RuntimePlatform.cpp` into a harness and running it natively
and under Wine 11.16:

| `EnableControllerHooks` | `ForceEnableControllerSettingHooks` | Windows | Wine |
|---|---|---|---|
| 0 | 0 | blocked | blocked |
| 0 | **1** | ALLOWED | **ALLOWED** |
| 1 | 0 | ALLOWED | blocked |
| 1 | **1** | ALLOWED | **ALLOWED** |

**The force flag alone is sufficient** — it does not also require `EnableControllerHooks`.
That is deliberate: older builds wrote `EnableControllerHooks = 0` into people's `settings.ini`
on every Wine launch, so requiring both would leave exactly the users who hit the original
bug still stuck, having to find and fix a second setting. The trade-off is that someone who
turned the hooks off deliberately *and* has the force flag set gets them back; that
combination is unlikely, and the gate reason in `DEBUG.txt` now names which branch decided.

The startup log line was also wrong here and is fixed: with the flag set on Wine it printed
`blocked: Wine/Proton detected` next to `allowed=1`, contradicting itself in the one line a
Linux bug report gets read for. It now reports
`allowed: FORCED ON over the Wine/Proton block - unsupported, expect problems`.

### The launch option, worth repeating

Proton users generally need this in the game's Steam launch options:

```
WINEDLLOVERRIDES="dinput8=n,b" %command%
```

Without it Wine may prefer its own built-in `dinput8` over the mod's, and the mod never
loads — no error, no log, nothing in the F1 menu. This is plausibly a large share of
historical "doesn't work on Linux" reports and cost nothing but documentation to address.

---

## 3. Known issues and open questions

### Known issues

- **All controller features are disabled under Wine.** Assignment and reordering, keyboard
  separation, multiple keyboards, controller position swap, pad hotkeys, TAS mode and URT
  pad input. `ForceEnableControllerSettingHooks = 1` overrides the gate at your own risk
  (and now genuinely does so). The game's own controller support is unaffected. See §8 —
  the cause is now understood and is structural.
- **`.opus`, `.m4a`, `.aac` and `.wma` will not import on Linux.** These depend on codecs
  Windows supplies and Wine does not. `.mp3`, `.wav`, `.flac` and `.ogg` work everywhere.
  The file picker still offers all of them, so the failure currently happens mid-import
  rather than up front. See §7.
- **Custom music files are about 14.6x larger on Linux.** A 3:12 track is 33.9 MB as PCM
  against 2.3 MB as WMA. Unavoidable without an encoder; only Linux pays it, and only in
  exchange for a feature that previously did not work at all. See §5.

### Open questions

- **Do file dialogs appear at all in fullscreen?** The picker is deliberately unowned, which
  is correct on Windows but may put it behind the game under a Linux compositor —
  a button that appears to do nothing. Untested; needs observation before any code.
- **Is the Jukebox custom-track path fine with PCM?** Only the BGM replacement path has been
  exercised. The custom-track path generates its own sound bank rather than reusing a
  shipped one. The format lives in the wave bank, so it should be indifferent, but that is
  reasoning rather than a result. Drop a file into `data/Sound/BGM/custom/` to settle it.
- **Are Wine's minidumps actually usable?** A 132 MB dump with a valid `MDMP` header is
  produced (§9), but a valid header is not a walkable dump. One CDB run answers it.
- **Would the `winebus` registry flags fix controllers outright?** See §8. Worth testing
  before writing any correlation fallback, because it may make one unnecessary.

### The caveat that applies to all of the above

**Nothing has been run end-to-end under Proton.** Every Linux fix here is verified on
Windows and inferred for Linux from the probe. The mod has never been loaded into the game
under Wine with a real prefix. This is the single largest remaining gap, and it is worth
one Linux tester more than any further static analysis.

---

## 4. Investigated and dismissed

Recorded so nobody re-opens them.

| Item | Verdict |
|---|---|
| GPU shows blank in Linux bug reports | **Not true.** `SystemSpecsLogger::LogGpu` already reads the D3D9 adapter identifier, which DXVK fills with the real card. The registry scan at `hooks_detours.cpp:433` that prompted the concern is `[HookDiag]` logging for overlay rescue mode, not a source of reported specs. |
| `joy.cpl` button does nothing under Wine | **Already handled.** `OpenControllerControlPanel` returns early on `ControllerHooksEnabled()`, which is false under Wine unless forced — and Wine ships a `joy.cpl` regardless. |
| Updater cannot relaunch the game under Proton | **Already handled.** `BBCFIMUpdater.cpp:413` tries `steam://rungameid/586140` and falls back to the executable path. This is the pattern since copied into `RestartGame()`. |
| `mf.dll` is a load-time import | **Only two of the three were.** `dumpbin` shows `MFPlat.DLL` and `MFReadWrite.dll` in the import table; nothing references `mf.dll`'s symbols, so its delay-load entry is inert. Harmless, but the original claim was wrong. |

---

## 5. Custom music — no audio encoders at all

`src/Audio/CustomMusicConverter.cpp:167` asks Media Foundation for a PCM → WMAudioV8
encoder MFT. Under Wine that enumeration returns nothing:

```
PCM -> WMAudioV8 (what the mod needs)  0 encoder(s)
PCM -> WMAudioV9                       0 encoder(s)
PCM -> AAC                             0 encoder(s)
Total audio encoders                   0
```

Windows has ten, including the `WMAudio Encoder MFT` the converter needs. The finding is
stronger than "no WMA encoder": Wine's Media Foundation exposes **no audio encoder of any
kind**, so there is no other codec to retarget and no MF-based fallback to build. Both
entry points die with it — `ConvertAudioToPac` (Jukebox custom tracks) and
`ConvertAudioToReplacementPac` (BGM replacement).

Decoding is unaffected for the common cases: mp3/wav/flac/ogg go through miniaudio, which
is portable C.

**The only remaining path is to stop producing WMA.** The XACT wave bank's
`WAVEBANKMINIWAVEFORMAT.wFormatTag` also accepts `0` (PCM) and `2` (MS-ADPCM). That field
lives in the WBND the converter already builds byte-for-byte, and the replacement path
reuses the original sound bank verbatim, which does not encode the format at all. PCM
needs no encoder and no seek table — roughly 42 MB for a four-minute track; MS-ADPCM is
about four times smaller for ~200 lines of encoder.

**Answered, 2026-09-01: yes.** Rather than disassemble the runtime, the question was put
to the game's own data — scanning all 2302 `.pac` files under `data/Sound` for the
`WAVEBANKMINIWAVEFORMAT` of every wave-bank entry:

| tag | ch | rate | blockAlign | bits | entries |
|---|---|---|---|---|---|
| WMA | 1 | 44100 | 99 | — | 29829 |
| **PCM** | 1 | 44100 | 2 | 16 | **1836** |
| **PCM** | 1 | 48000 | 2 | 16 | **151** |
| WMA | 2 | 44100 | 6 | — | 135 |
| WMA | 2 | 48000 | 13 | — | 129 |
| **PCM** | 1 | 22050 | 1 | 8 | **2** |

The game ships **1989 PCM wave-bank entries and plays them every match** — every character
voice line is `wFormatTag = 0`. Voice banks are mixed: `Voice/vbtl_vh_0.pac` holds 121 WMA
entries and one PCM entry in the same bank, so the runtime dispatches on the per-entry
format field. `xactengine2_10` demonstrably handles PCM.

Facts the construction depends on, all verified across every shipped PCM entry:

- `duration x channels x bytesPerSample == PlayRegion.length` — **1989 of 1989**, no
  exceptions. This is also the check that confirms the bit-field decode is right, since it
  cannot hold by accident.
- `blockAlign == channels * bytesPerSample` — every entry.
- Bit 31 is bits-per-sample: `1` = 16-bit, `0` = 8-bit (the 22050 Hz entries are 8-bit with
  `blockAlign` 1, the rest 16-bit with `blockAlign` 2).
- **No seek table.** 1985 of the 1989 sit in banks with no SeekTables segment at all; the
  other four are inside mixed banks and mark their entry `0xFFFFFFFF`. Every bank still
  sets `dwFlags = 0x00080000`, so the flag is carried whether or not the segment exists.

**Residual unknown:** every shipped PCM entry is **mono**. Stereo PCM follows from the same
`blockAlign = channels * bytesPerSample` rule (so 4), and that is XACT's documented
formula, but it is an extrapolation rather than an observation. Both a stereo and a mono
test bank were built so the two cases can be told apart in one sitting.

`tools/make_pcm_pac.py` builds such a bank: it keeps the original track's sound bank byte
for byte and swaps only the wave bank, which is what `ConvertAudioToReplacementPac` does.
Output round-trips through the scanner and satisfies every invariant above.

**Confirmed in-game 2026-09-01**, in two stages:

1. A hand-built stereo PCM bank (`tools/make_pcm_pac.py`) standing in for `001_btl_jn`
   played correctly - tone at the right pitch, with clean left-then-right separation
   sustained over 20 s. That rules out a frame-layout error, which is the only way
   `blockAlign` or the channel count can be wrong, and settles the stereo extrapolation.
2. The converter's own PCM path then replaced `003_btl_rc` with a user `.ogg`
   (`MusicWaveBankFormat = 2`, forcing PCM on a machine that has the WMA encoder). It
   played correctly, and the emitted `.pac` verifies structurally: `tag=0 ch=2 rate=44100
   blockAlign=4 bits=16`, no SeekTables segment, sound bank reused byte-identical, bank
   name preserved, and `duration * ch * 2 == PlayRegion.length` exactly (33898496).

**Implemented.** `MusicWaveBankFormat` (settings.def, `SettingsIniWindow.cpp` metadata and
enum): 0 = Auto, 1 = WMA, 2 = PCM. Auto probes for a PCM->WMAudioV8 encoder MFT once and
picks WMA when it exists, PCM when it does not - which is the entire Windows/Proton split.
`TranscodeToPcm` decodes and applies gain with no Media Foundation involvement at all, and
the replacement path now only calls `MFStartup` on the WMA branch, since requiring it
would fail conversion on exactly the systems PCM exists to serve. The cache stamp records
the format (`"5 PCM"`), so switching rebuilds.

**Cost.** PCM is ~14.6x the size of the WMA the converter used to write: the 3:12 test
track is 33.9 MB against 2.3 MB. Acceptable for a handful of replacements, heavy for a
large Jukebox library. MS-ADPCM (`wFormatTag = 2`) would cut that by about four, but **no
shipped bank uses tag 2**, so unlike PCM it is unverified - it would need the same
evidence before being relied on.

**Still untested:** the Jukebox custom-track path (`ConvertAudioToPac`), which generates
its own sound bank rather than reusing a shipped one. Only the replacement path has been
exercised with PCM. The format lives in the wave bank, so the generated sound bank should
be indifferent to it, but that is reasoning rather than a result.

**Not yet confirmed end-to-end on Linux.** The probe shows no WMA encoder exists under
Wine, and PCM banks are proven to play, so Auto should select a working path there - but
the mod has never been run under Proton with the game attached.

## 6. Auto-updater — fixed

`ExtractZipWithShell` used `Shell.Application`. Wine creates the object happily and then
returns nothing for the archive, which is why this failed with a misleading error:

```
CoCreateInstance(Shell.Application)    hr=0x00000000 created
NameSpace(<zip>) returns a Folder      hr=0x00000000  NO
```

Replaced with in-process extraction (`ExtractUpdateZip`). It consumes the
`ZipValidationResult` the caller already produced, so every path, size, symlink and
compression-method check applies to exactly the bytes written, and an unvalidated archive
is refused outright. Entry CRCs are now verified explicitly — the shell used to do that
implicitly, and dropping it would have let a corrupt download install silently.

**On the inflate implementation.** stb_image's inflate was tried first, since the DLL
already compiles it. It is not safe here: it rejects valid deflate streams whenever the
data compresses heavily enough to leave a single distance code.

| payload | ratio | stb inflate |
|---|---|---|
| real 16 MB release `dinput8.dll` | 2.3:1 | ok |
| incompressible random data | 1.0:1 | ok |
| `"hello world"` | — | ok |
| repetitive text | 308:1 | **fails** |
| `"a" × 100000` | 870:1 | **fails** |

It happens to handle today's payload, but an updater that works or not depending on what
the compressor chose is not something to ship. `depends/miniz/` (MIT) is vendored for
this instead.

Verified by `tools/` harness against real archives — deflate and stored entries extracted
byte-for-byte, corrupted streams refused, traversal refused — passing both natively and
under Wine.

## 7. Opus and the other Windows-only codecs

`src/Audio/AudioDecode.cpp:481` creates `CLSID_MSOpusDecoder`, a Windows-only MFT. Wine
returns `0x80040154` (`REGDB_E_CLASSNOTREG`). `m4a`/`aac`/`wma` go through
`MFCreateSourceReaderFromURL` and are likely in the same position, though Proton's
GStreamer-backed mfplat may cover some — this run had no host GStreamer, so the decoder
count here understates a real Proton system.

`AudioDecode::SupportedExtensions()` therefore over-promises by up to four entries in the
Linux file picker. Downstream of §5; not worth touching until conversion works at all.

## 8. Controllers — the open question, now understood

`src/Core/RuntimePlatform.cpp:39` disables the entire controller subsystem under Wine, and
20+ call sites bail out on it. Dead on Linux: controller assignment and reordering,
keyboard separation, multi-keyboard, position swap, pad hotkeys, TAS mode
(`src/Game/TasManager.cpp:197`) and URT pad input. The commit that introduced the gate
(`9370876`) recorded no diagnosis of *which* call misbehaved.

The probe reported `ContainerId` present on 2/2 devices — but those two are Wine's
synthetic HID mouse and keyboard, because WSL2 has no USB passthrough. `joyGetNumDevs`
found 16 slots with 0 attached; XInput found 0 pads. **This proves only that Wine
implements the property, not that a real gamepad carries a usable one.**

Prime suspect remains `src/Core/ControllerOverrideManager.cpp:1139-1180`, which reads
`ContainerID` out of `HKLM\SYSTEM\...\Enum\...` to correlate one physical pad across
DirectInput, XInput and RawInput.

Closing this needs a physical pad visible to Wine — `usbipd-win` into WSL2, a VM with USB
passthrough, or a Linux tester.

### What the Proton project says about this (researched 2026-09-01)

The duplication we would be trying to resolve is **structural**, and it is not the same
problem `ContainerId` solves on Windows.

`winebus.sys` exposes controllers through two independent backends:

- `bus_udev.c`, reading `/dev/hidraw*` directly, and
- `bus_sdl.c`, going through SDL's evdev backend and synthesising HID/XInput devices.

One physical pad can therefore surface **twice**, as two separately synthesised Windows
devnodes originating from two different bus drivers. Proton's own issue on this
([#4707](https://github.com/ValveSoftware/Proton/issues/4707)) resolves duplicates by
comparing the **udev parent device path** — a Linux-side fact with no Windows-side
equivalent, and the maintainers describe the fix as Linux-side filtering rather than
anything an application inside the prefix can do.

This matters for our approach. On Windows, `ContainerId` works because the PnP manager
assigns one container to all devnodes of a single physical device. On Wine the two views
did not come from one PnP enumeration at all, so even where the property is populated
there is no reason for the two to share a value. **The mod's correlation strategy is
structurally unable to work under Proton**, which is a stronger statement than "the API is
missing" — and it means a Wine fallback has to correlate on something else entirely
(VID/PID plus interface path), accepting that an SDL-synthesised pad may report itself as a
generic virtual Xbox controller rather than its real hardware identity.

There is a lever worth knowing about: Proton 8.7 added two `winebus` settings that collapse
the split by making SDL the only backend, at
`HKEY_LOCAL_MACHINE\System\CurrentControlSet\Services\winebus`:

    "DisableHidraw" = dword:00000001
    "Enable SDL"    = dword:00000001

Wine-GE has set both by default since Proton8-7. If duplication is confirmed to be the
cause, checking these from inside the prefix would let the mod explain the situation
precisely instead of disabling itself silently — and a user who sets them may find the
hooks work without any code change at all. **Worth testing before writing a correlation
fallback**, since it may make one unnecessary.

Sources: [Proton #4707](https://github.com/ValveSoftware/Proton/issues/4707),
[proton-ge-custom CONTROLLERS.md](https://github.com/GloriousEggroll/proton-ge-custom/blob/master/docs/CONTROLLERS.md).

## 9. Crash dumps work — an earlier assumption was wrong

Wine's dbghelp exported `MiniDumpWriteDump` and produced a 132 MB dump with a valid `MDMP`
header. Rewriting crash reporting as a text report for Linux is **not needed**.

Not yet established: whether a Windows debugger can walk the stacks in that dump. A valid
header and a plausible size are not proof. Test with CDB before closing this out.

## 10. Reproducing this

No Linux machine is required. Wine runs in WSL2 with no root:

```bash
curl -LO https://github.com/Kron4ek/Wine-Builds/releases/download/11.16/wine-11.16-staging-amd64-wow64.tar.xz
tar -xf wine-11.16-staging-amd64-wow64.tar.xz
export WINEPREFIX=$HOME/winetest/pfx
wine-11.16-staging-amd64-wow64/bin/wineboot -u
wine-11.16-staging-amd64-wow64/bin/wine WineProbe.exe
```

The `amd64-wow64` build runs 32-bit Windows binaries without i386 host libraries, which is
what makes this work without installing anything.

**Caveat for §5 and §7:** this is upstream Wine, not Proton, and Proton bundles a more
complete GStreamer-backed mfplat. The encoder result almost certainly holds — no free WMA
encoder exists to bundle — but confirming under real Proton would need 32-bit host
libraries and a Proton runtime.

## 11. Next steps

Ordered by value per hour, not by difficulty.

1. **Get one Proton run.** Everything below is worth less until something has actually been
   loaded into the game under Wine. A tester, `usbipd-win` into WSL2, or a VM.
2. **Test the `winebus` flags** (§8) before writing any controller correlation fallback.
   They may resolve it outright, and it is a registry edit rather than a code change.
3. **Filter the file picker's format list on Linux** (§7) so an unsupported codec is refused
   up front with a reason, instead of failing part-way through an import.
4. **One CDB run against the Wine minidump** (§9) — 20 minutes, closes the item either way.
5. **Exercise the Jukebox custom-track path with PCM** (§5) — a file dropped into
   `data/Sound/BGM/custom/`.
6. **Look at a file dialog in fullscreen and in gamescope** (§3) before spending anything on
   an in-overlay picker.

## 12. Where the artefacts live

| What | Where |
|---|---|
| The probe, and how to build it | `tools/WineProbe/` |
| Raw probe output, both runtimes | `docs/Research/LinuxWineProbeRuns/` |
| Hand-built PCM wave-bank generator | `tools/make_pcm_pac.py` |
| Format selection and the PCM path | `src/Audio/CustomMusicConverter.cpp` |
| In-process zip extraction | `src/Updater/PackageStager.cpp` |
| Platform logging | `src/Core/SystemSpecsLogger.cpp` |
| Wine detection and the controller gate | `src/Core/RuntimePlatform.cpp` |


## 13. Real Linux Steam + Proton runs (2026-12-20)

Everything above was Wine without the game. This section is the game, modded, under the real
Linux Steam client and Proton, on a test distro on the dev PC (WSL2 "BBCFLinux", Ubuntu 24.04,
Steam for Linux logged in, game files seeded from the Windows install and verified by Steam).
Tooling: `bbcf-agentctl/linux/bbcflx` (outside the repo); every run's DEBUG.txt, Proton log,
settings.ini and screenshot is under `D:\Temp\linuxtest\`. Runs launch several game copies at
once, each with its own Proton prefix restored from a snapshot and its own hard-linked game
folder, through the same Steam Linux Runtime entry point and environment Steam uses (checked
against a real `steam -applaunch`: same result).

### 13.1 Launch options: what each one actually does

Fresh prefix per run, boot to the title, read DEBUG.txt and the Proton log
(`trace:loaddll` shows which `dinput8.dll` loaded).

| Proton | none | `WINEDLLOVERRIDES="dinput8=n,b"` | `PROTON_FORCE_LARGE_ADDRESS_AWARE=1` | both |
|---|---|---|---|---|
| 11.0-3 (Wine 11) | **mod loads** | mod loads | mod loads | mod loads |
| 9.0-4 | **no mod** (builtin dinput8) | mod loads | **no mod** | mod loads |
| 8.0-5 | **no mod** (builtin dinput8) | mod loads | **no mod** | mod loads |

Same for v8.9.3 and v9.0. No combination crashed at boot.

- **The dinput8 override decides whether the mod loads, on Proton 9 and older only.** Proton 11
  prefers the game folder's `dinput8.dll` without being told; 8 and 9 load Wine's builtin one
  and the mod silently never starts. Nothing in the prefix registry differs; it is the Wine
  version's default load order.
- **`PROTON_FORCE_LARGE_ADDRESS_AWARE=1` does nothing.** Proton 8, 9 and 11 all turn the
  `forcelgadd` compat option on by default (`WINE_LARGE_ADDRESS_AWARE=1` in the game's
  environment in every run, with or without the option). A player for whom "only the LAA
  option" works is on a Proton that needs no override (11 here; 10 and GE builds not tested),
  or had the override set some other way (winecfg/protontricks).

**Fix (commit "Wine: make the prefix load the mod's dinput8.dll by itself").** Once the mod has
started under Wine it writes `HKCU\Software\Wine\AppDefaults\BBCF.exe\DllOverrides`
`dinput8 = native,builtin` into the prefix. Verified on 8.0-5 and 9.0-4: first start with the
option writes it, the next start without the option loads the mod. So: Proton 11 needs nothing;
Proton 8/9 need the option for the first start only. Nothing inside the game can do better than
that, because nothing of ours runs before Wine has chosen the builtin DLL. (A `steam_api.dll`
proxy would load natively everywhere, but it replaces a Steam file that verify puts back and
changes the Windows install story; not worth it for old Protons.)

### 13.2 4 GB under Proton

`WINE_LARGE_ADDRESS_AWARE=1` gives the unflagged BBCF.exe a 4 GB address space
(`GetSystemInfo` reports 0xFFFEFFFF, thread stacks land above 2 GB), and the prefix carries
Microsoft's native `d3dx9_43.dll` from the DirectX redist. The mod decided its 4 GB fixes from
the exe header, so on Linux it logged "2 GB, D3DX effects created as vanilla" while the D3DX
handle problem and the particle sign-extension were live (v8.9.x and v9.0 alike), and 9.0 asked
players to "restart in 4 GB mode", which would have rewritten BBCF.exe for nothing.

**Fix (commit "4 GB fixes follow the real address space").** The fixes now key off
`GetSystemInfo`; no prompt and no exe rewrite when the platform already gives 4 GB. The upper
2 GB is not held under Wine: Proton's 32-bit Unix libraries (Vulkan/GL driver, LLVM, audio) live
in the same 4 GB, and holding it made Proton 8 fail to create its Vulkan device and quit at boot
(caught by these runs before it shipped). Steam's verify is irrelevant here: BBCF.exe stays
byte-identical to Steam's on Linux.

### 13.3 Main-menu crash seen only on software Vulkan

On this test bed every modded run (8.9.2, 8.9.3, 9.0) died about a second after reaching the
main menu with Proton's default renderer, DXVK, on lavapipe (the only Vulkan this machine has
inside the container): `BBCF.exe: potentially unexpected fatal signal 11` in 32-bit Unix code
with `%gs` = 0, no Windows exception, no crash report. Vanilla survived. The same builds
survived with `PROTON_USE_WINED3D=1` and with `PROTON_USE_WOW64=1`, and the frame-stall sampler
being off made no difference. It is in a 32-bit lavapipe/LLVM path that players with a real GPU
driver do not run, so it is treated as a test-bed artefact: modded tests here use wined3d or new
WoW64. If a Linux player ever reports a silent exit right at the main menu, ask for `dmesg`.

### 13.4 Auto-updater

It never ran on Linux: `UpdateCoordinator::StartAsyncCheck` returned early under Wine, and the
unsupported-build flow told Linux players to go to GitHub. Both gates removed (commit "Updater:
stop skipping update checks under Wine/Proton"). Verified on Proton 11 through real Steam: a build
labelled v8.9.2 showed "v8.9.3 is available", downloaded and staged it, `BBCFIMUpdater.exe`
applied it, and the `steam://` relaunch brought the game back running v8.9.3 two seconds later.

### 13.5 Controllers

With `ForceEnableControllerSettingHooks = 1` under Proton 11 the game boots and reaches the main
menu normally (no startup crash). A virtual Xbox 360 pad (uinput, 045E:028E) appeared once, as
XInput "Xbox controller 1" on P1; DirectInput listed it and correctly skipped it as an XInput pad;
its A press drove the menu and the mod logged it. So for an Xbox-type pad the gate is not needed.
Not covered: hidraw-visible pads (DualShock/DualSense, 8BitDo in Switch mode), where winebus can
surface one pad twice (§8). The gate stays on by default until one real non-Xbox pad is tried.

### 13.6 Renderers and speed (title screen, 1920x1080, RTX 3050 behind WSL)

| Path | Device | fps |
|---|---|---|
| DXVK (Proton default), 32-bit | lavapipe (CPU) | 11.7 |
| DXVK, `PROTON_USE_WOW64=1` | lavapipe 64-bit (CPU) | 11.6 |
| wined3d, 32-bit | llvmpipe (CPU) | 14.4 |
| wined3d, WoW64 | llvmpipe 64-bit (CPU) | 15.4 |
| DXVK on Mesa dozen (Vulkan on D3D12) | RTX 3050 | hangs at device creation; dozen is Vulkan 1.2 without robustness2 anyway |
| wined3d on Mesa d3d12 GL | RTX 3050 | runs on the host (`glxinfo`: D3D12 (NVIDIA GeForce RTX 3050), GL 4.6); inside Steam's container the driver cannot reach `/usr/lib/wsl`, and exposing it produced an exception storm |

Good enough to test menus, overlay, updater and logic; not for timing-sensitive tests.

#### 13.6.1 Getting the GPU into Steam's container (2026-12-20, round 2)

Why the GPU rows above failed, and what makes one work:

- **pressure-vessel will not share `/usr/lib/wsl`** ("Not sharing path ... because /usr is
  reserved by the container framework"), and WSL's D3D12 stack only works at that exact path:
  `libdxcore` loads the GPU vendor's user-mode driver from `/usr/lib/wsl/drivers/<inf>/`
  (`libnvwgf2umx.so` here), a location the kernel's dxgkrnl reports. The host's copy is visible in
  the container only as `/run/host/usr/lib/wsl`.
- **Fix, test-bed only:** add `./lib/wsl type=link link=/run/host/usr/lib/wsl` to the runtime's
  `usr-mtree.txt.gz` (the container's `/usr` is rebuilt from that manifest every start, so a plain
  symlink in `files/` is not enough), and preload `libd3d12core.so:libd3d12.so` (pressure-vessel
  rewrites `LD_LIBRARY_PATH` but imports `LD_PRELOAD` paths). Inside the container `wflinfo` then
  reports `D3D12 (NVIDIA GeForce RTX 3050)`, GL 4.6. `bbcf-agentctl/linux/setup/slr_wsl_link.sh`
  applies it to every installed runtime; a runtime update undoes it.
- **32-bit needs new WoW64.** `libd3d12` exists only as 64-bit, so the game must run with
  `PROTON_USE_WOW64=1` (its GL then goes through the 64-bit Unix side). A 32-bit D3D9 test program
  under `PROTON_USE_WINED3D=1 PROTON_USE_WOW64=1 GALLIUM_DRIVER=d3d12` + the preload had
  `libnvwgf2umx.so` mapped, i.e. rendered on the RTX 3050.
- **BBCF on it (release/9-0 a141407, Steam-launched, `PROTON_USE_WINED3D=1 PROTON_USE_WOW64=1
  GALLIUM_DRIVER=d3d12` + the preload):** `libnvwgf2umx.so` mapped in BBCF.exe, 57-60 fps at the
  title and the main menu (the game's 60 cap; lavapipe/DXVK managed 11.7 on the same screen), the
  main menu and the F1 overlay stay up past 30 s - the 13.3 crash does not happen on this path.
  One more piece was needed: GStreamer's GL elements had to be ranked out
  (`GST_PLUGIN_FEATURE_RANK=glupload:0,gldownload:0,glcolorconvert:0,glsinkbin:0,glimagesink:0`).
  With GL available, winegstreamer's movie pipeline negotiated `video/x-raw(memory:GLMemory)` and
  a GStreamer thread (`multiqueue0:src`) either hung the intro movie (white screen) or segfaulted;
  decoding on the CPU plays the movies fine.
- **DXVK cannot use this GPU.** Dozen is Vulkan 1.2 without `VK_EXT_robustness2` (also on Mesa
  main as of 2026-12-20); DXVK 2.x requires Vulkan 1.3 and robustness2. GL via wined3d is the only
  GPU path on a WSL test bed. Real Linux players run DXVK on their native Vulkan driver.
- **The 17 GB log.** Forcing `GALLIUM_DRIVER=d3d12` while the driver cannot reach the GPU makes
  `glx: failed to create drisw screen`; winex11 logs "couldn't initialize OpenGL, expect problems"
  and then a Unix call jumps through an unresolved GL entry point. Wine turns that into an access
  violation returned to the caller (`handle_syscall_fault c0000005`, execute fault at the pointer
  itself), and the first process that touches GL (Proton's desktop process, before the game)
  retries forever: three million faults in 11 s, each traced. A Wine robustness gap, reproduced
  on purpose with the log capped; not something a player sees unless they force a GL driver that
  cannot load.

### 13.9 Controllers, measured (2026-12-20, round 2)

Virtual pads through uinput (`bbcf-agentctl/linux/vpad.py`, real names and VID/PIDs), Proton 11,
Steam-launched, release/9-0 a141407:

| | Xbox 360 045E:028E | DualShock 4 054C:09CC | DualSense 054C:0CE6 | generic 0079:0011 |
|---|---|---|---|---|
| How Proton exposes it | XInput + DirectInput copy | XInput + DirectInput copy | XInput + DirectInput copy | XInput ("Elecom Gamepad") + DirectInput copy |
| Mod's roster (hooks on) | one device, XI:n | one device, XI:n | one device, XI:n | one device, XI:n |

- **Gate on (the default until now):** LocalInput does not start; the game's own pad input works
  (an Xbox A press walks the title into the main menu). None of the mod's controller features exist.
- **Hooks on (`ForceEnableControllerSettingHooks=1`):** every pad listed once - DirectInput's copy
  is skipped as "an XInput pad, listed through XInput instead", so no double listing; pad 1 on P1,
  pad 2 on P2; input from each reaches its side; unplug/plug (DS4 out, DS5 and the generic pad in)
  is picked up from WM_DEVICECHANGE; the Controllers page lists them, "Plays for Player 2" moved a pad
  and pinned it (kept in controllers.ini across a restart); the device page with the button map opens.
  No startup crash.
- **Differences from Windows:** every pad is "Xbox controller N" because Proton (SDL) presents all
  of them as XInput; a PlayStation pad is not DirectInput as on Windows. An XInput slot reused by a
  different pad counts as the same device reconnecting (same as Windows XInput).
- **Not reproducible here:** the real-DualShock double listing of 8 (winebus's hidraw backend):
  uinput has no hidraw and the WSL kernel has no UHID. With the DirectInput copy already skipped by
  XInput match, a second hidraw copy would also be a DirectInput device with the same VID/PID and
  should be skipped the same way; to confirm on real hardware.
- **Steam Input on:** not exercised. Steam saw the pads (`controller.txt` lists their types) but kept
  BBCF's opted-in mask at its default; `UseSteamControllerConfig` in localconfig.vdf did not change it.

**Gate lifted** (commit "Controllers: lift the Wine/Proton gate"): `IsSafeToUseControllerHooks()` is
true everywhere, the Wine prompt is no longer shown, and players whose `EnableControllerHooks = 0`
was written by older builds (they rewrote it on every Wine launch) get it turned back on once.
Someone who answered the old prompt with "Keep disabled" keeps their choice.

### 13.7 Distros

Proton runs inside the Steam Linux Runtime container (sniper for Proton 8/9, steamrt4 for 11),
which supplies its own libraries; the host contributes only the kernel, the GPU driver, the
display/audio servers and `/dev/input`. So the distro barely matters for Steam players. What
does matter, in order: the **Proton version** (load order, §13.1), the **GPU driver**, and how
Steam is packaged: native and Flatpak Steam behave the same for this; Snap Steam is known
fragile; Steam Deck/SteamOS is native Steam with gamescope. **Lutris/Bottles/plain Wine** run
without the container and with whatever Wine the user picked; the per-app override and the 4 GB
detection work there too, but `WINE_LARGE_ADDRESS_AWARE` is not set by default outside Proton.
Support and document Proton (current and one back) and the Deck; treat the rest as best effort.

### 13.8 Still open

Not exercised in these runs: file dialogs in fullscreen/gamescope, music conversion and the
Jukebox under Proton, palettes, replays, training tools, the Steam overlay (its 32-bit preload
cannot load into the 64-bit container launcher here), resolution changes, audio device changes,
fonts, case sensitivity of custom files, `bbcfim://` links. WSLg's own PulseAudio deadlocks
now and then and freezes the game (the tooling now runs a private null-sink server).

## 14. Windows/Linux parity sweep (2026-12-20)

Linux Steam + Proton 11 on the WSL test bed, `gpu` preset (RTX 3050, 60 fps), release/9-0 1abbddf
plus the branch fixes. "Measured" means run in the game; "code" means read only. Evidence and
screenshots: `D:\Temp\linuxtest\parity\`.

| Feature | Linux result | Difference from Windows | Fix |
|---|---|---|---|
| Mod load, F1 overlay, fonts | Measured OK. Spanish UI renders accents; Japanese file names render in Wine's file dialog | none | - |
| Setup wizard (fresh ini) | Measured OK, no Wine controller step any more | none | - |
| Language switch (es) | Measured OK | none | - |
| Stage browser | Measured OK (thumbnails) | none | - |
| Jukebox window, playback | Measured OK (menu song playing) | none | - |
| File dialog (Add songs) | Measured: Wine's own dialog, appears in front; the game window drops behind it while it is open | Windows shows the shell dialog over the game | - |
| Music import/conversion | Converter picks PCM wave banks (no WMA encoder); end-to-end import through the dialog not completed (test tooling could not drive Wine's dialog reliably) | bigger files (5) | - |
| Replay Theater, Replay Extras, rewind | Measured OK with Kam's replays: R went from 92 to 93 s, snapshot load success | none | - |
| Training via teleport, hitbox overlay, input buffer, combo data, palette editor | Measured: windows draw | none | - |
| Steam overlay (Shift+Tab) | Measured OK (Steam's 64-bit overlay renderer in the WoW64 process) | none | - |
| Alt-tab | Measured OK, game keeps running | none | - |
| Perf panel, relay check | Measured: opens, "nearest Valve relay 16 ms (38 relays)" | none | - |
| Perf panel Wi-Fi/wired/VPN | Code: Wi-Fi shown as wired on kernels without wireless extensions; full-tunnel VPNs in other routing tables not seen | label only | f7fc8e2 (Wi-Fi); VPN tables open |
| `bbcfim://` replay links | Were dead on Linux (prefix-only registration); now a freedesktop handler | handler lives in the Linux home | a0e844c |
| Controllers | See 13.9 | names | 345b51d |
| Online: lobby, ranked, palette/music sharing, handshake, spectating | Code: Steam calls through lsteamclient; Wine's crypto, bcrypt, WinINet/WinHTTP cover the rest | none known | - |
| Lobby link paste (`steam://joinlobby`) | Code: Proton registers steam:// to its steam.exe; likely OK, untested | - | - |
| Uploads/DB with servers blocked | Not exercised (production blocked; uploads off) | - | - |
| Clear cache / uninstall | Not exercised; uninstall now also removes the Linux link handler | - | a0e844c |
| Crash reporting | Not forced; handler installs; Wine minidumps worked in 9 | - | - |

### 14.1 Second pass (2026-12-20)

| Feature | Linux result | Difference from Windows | Fix |
|---|---|---|---|
| Music conversion, all formats | Measured: mp3, ogg, wav, flac, **m4a and opus** and a Japanese/mixed-case file name all converted to PCM wave banks at startup (m4a/opus decoded by Proton's Media Foundation; plain Wine could not, section 7) | PCM instead of WMA | docs: m4a/opus do import under Proton |
| Custom song in a match | Not confirmed: DefaultMusic through character select still played a game song, and driving the Jukebox by mouse was unreliable on the test bed | - | measured OK in 14.2 |
| Palettes | Measured: 3 custom palettes loaded from BBCF_IM\Palettes (36 read from disk); CSS picker not driven | none | - |
| Training: state save/load (F5/F9) | Measured OK | none | - |
| Training: dummy triggers, TAS record/playback | Not exercised | - | measured OK in 14.2 |
| Hats | Measured: Santa hat on Kokonoe in a training match (Christmas stage); no hat on the character-select portrait art | as Windows | - |
| Display: resolution / window mode | Not exercised | - | measured OK in 14.2 |
| Audio device change (extra null sink made default, then removed) | Measured: game kept running | none | - |
| Uninstall (throwaway instance) | Measured OK: BBCFIMUpdater --uninstall removed 181 files (918 MB), dialog shown | none | - |
| Clear cache | Not exercised | - | measured OK in 14.2 |
| Forced crash (Debug assert, Retry) | Measured: crash bundle written (logs.txt + crash.dmp, "dump ok=1") | none | - |
| Ghost Bots page | Measured: "Create a bot" opens with the Steam friends list | none | - |
| Replay database page, server blocked | Measured: page opens, "no answer from the replay database"; uploads off | none | - |
| Unlimited Playback window | Debug assert imgui.cpp:8350 on a fresh install (both platforms) | - | fixed on linux-parity-2 |


### 14.2 Third pass (2026-12-20)

release/9-0 79fafce, Debug build, Proton 11, `gpu` preset, four parallel instances driven through
the automation bridge. Every row below was measured in the game; evidence (screenshots) in
`D:\Temp\linuxtest\parity\p3_*.png`, scripts in `D:\Temp\linuxtest\parity3\`. No Linux-only bug
was found, so no code changed.

| Feature | Linux result | Difference from Windows | Fix |
|---|---|---|---|
| Custom song replacing a game song | Measured OK. A one-CD playlist (Last Moments.mp3) playing for `050_btl_rgvsjn`: cue verified, entry 36 pointed at `BBCFIM_Music/050_btl_rgvsjn.pac`; in the Ragna vs Jin training match the game loaded it: "Audio engine playing ID 50 ... duration 20851 frames" = 347.5 s, the mp3's length (the shipped song is 18047 frames) | none | - |
| Custom song as the every-match playlist | Measured OK with "A match starts with: the next CD": `c21202_purify.pac` loaded through XACT, "changed to track 21202 ... reason=queued-match-track" | none | - |
| Jukebox click to play | Measured OK: the play corner on Rebellion switched the match's song ("reason=jukebox window") | none | - |
| Training dummy action (Key Press trigger, notation 5A) | Measured OK: F6 -> "Trigger condition met: Key Press", "Trigger started source='notation' name='5A'", Jin does 5A | none | - |
| TAS | Measured OK: base state saved, "666A" committed (3 frames), played back with the same inputs (6, 6, 6A) on both runs | none | - |
| CSS palette (palettes.ini colour 2 = Kokonoe_Ragna.cfpl) | Measured OK: the character-select preview shows it, and in the match "ApplyDefaultCustomPalette char=Ragna slot=1 -> 'Kokonoe_Ragna'" with the palette on screen | none | - |
| Display: fullscreen -> windowed, 1920x1080 -> 1280x720 | Measured OK through Settings > Interface: D3D ResetEx D3D_OK each time, "Keep these display settings?" answered by click ("kept"), the 15 s timeout reverted cleanly, the overlay draws at the new size and clicks land exactly (imguiPos = osPos at 1280x720; at 1920x1060 client the mod maps 1060 -> 1080 correctly) | none | - |
| Clear cache | Measured OK: Caches ticked, "Caches: deleted 1 of 1 files" (HookAddrCache.bin); the next start wrote it again | none | - |

**Why the earlier custom-song attempt heard a game song.** Two test mistakes, not Linux bugs:

- `DefaultMusic` holds a *game* track id. It only moves character select's music cursor (`DefaultSelections::Tick`
  -> `MusicCatalog::DefaultTrack`, which returns -1 for any id outside the game's song catalogue),
  so a custom id (43464) does nothing, and a teleport into a match skips the music panel anyway.
  Custom songs reach a match through the Jukebox: a playlist that plays for a game song (the
  filename-table replacement) or the every-match playlist.
- The every-match playlist plays only when the footer's "A match starts with" is "the next CD"
  (`MatchStartTrack=1` in `music_preferences.ini`); the default is "the song picked".
- The Jukebox clicks that "did not switch tracks" were sent to a minimised instance (below).

**Test-bed facts found on the way** (tooling, not the mod):

- With several fullscreen instances, wined3d minimises every one that loses focus and WSLg never
  restores it. Keys, clicks and X screenshots of it go stale while the game keeps running.
  `bbcflx -i NAME restore` fixes it (winrestore.exe inside the prefix). This is the same
  minimise-on-deactivate a real Windows fullscreen D3D9 game does; on a real Linux desktop the
  window manager restores it on alt-tab (section 14: alt-tab OK).
- The dummy action fired with the Training tools switch off. That is by design for Debug
  automation runs (`TrainingTools::Enabled()` ignores the switch while automation is on); a
  player has to turn the switch on, on both platforms.


Still needs real hardware or a second account: online matches, lobbies, spectating, palette/music
sharing between two players; DXVK on a native GPU (the test bed can only use wined3d on d3d12); a
real PlayStation pad (raw-HID double listing); Wi-Fi detection on a real Wi-Fi card; Steam Deck
(gamescope, Game Mode, no browser for bbcfim:// links).
