# BBCF Improvement Mod

Additional features and tweaks for **BlazBlue: Central Fiction** (Steam).

Training tools the game never shipped with, quality-of-life for online play, custom palettes and custom music — without touching a single file the game installed.

Join the [BB Improvement Mod Discord](https://discord.gg/j2mCX9s) to report bugs, ask for features, or follow development.

---

## Installing

1. Download the latest release zip from the [Releases page](https://github.com/HaiKamDesu/BBCF-Improvement-Mod/releases).
2. Drop **`dinput8.dll`** and **`BBCFIMUpdater.exe`** next to `BBCF.exe` in your BlazBlue Centralfiction folder.
3. Launch the game. Press **F1**.

That's the whole install. Everything else — `settings.ini`, `palettes.ini`, every folder the mod uses — is created for you on first launch, and the mod keeps itself up to date from then on.

> **Where is my game folder?** In Steam, right-click BlazBlue Centralfiction → Manage → Browse local files.

Nothing the mod does modifies the files Steam installed, so "Verify integrity of game files" has nothing to undo.

### Uninstalling

F1 → **Settings** (bottom of the menu) → **Uninstall...** removes the mod and restarts the game without it. By default it keeps your settings, palettes, music and recordings in the game folder, so installing again picks them up; untick that to remove everything the mod ever made. It also undoes what 4 GB mode set up: its copy of the game, and the Windows and NVIDIA settings it copied from `BBCF.exe`.

If the game won't start at all, deleting `dinput8.dll` stops the mod from loading. That leaves its files and settings in place.

### On Linux and Steam Deck

The mod runs under Proton. Install it exactly as on Windows (drop the files next to
`BBCF.exe`).

**Proton 11 or newer: nothing else to do.** Proton 11 loads the mod's `dinput8.dll` from
the game folder by itself.

**Proton 9 or older (and Proton 8, still the default on some setups): add this to the
game's launch options once** (right-click BlazBlue Centralfiction → Properties → General →
Launch Options):

```
WINEDLLOVERRIDES="dinput8=n,b" %command%
```

On those versions Proton loads its own built-in `dinput8` instead of the mod's, and the mod
never starts — no error, no log, nothing in the F1 menu. The first time the mod does start it
records the override inside the game's Proton prefix, so later starts work even without the
launch option. Leaving the option in place is harmless on every version.

`PROTON_FORCE_LARGE_ADDRESS_AWARE=1` is not needed: Proton already runs the game with 4 GB
of memory by default, and the mod detects that and applies its 4 GB fixes on its own.

What is different once it is running:

- **Controller features work as on Windows.** Under Proton every pad shows up as an Xbox-style
  controller (that is how Proton presents pads); assignment, hotplug and the Controllers page work
  the same. If you turned them off with an older version's prompt, turn `EnableControllerHooks`
  back on in the Settings.
- **Automatic updates work** as on Windows.
- **Custom music works, and the files are larger.** Wine provides no audio encoder, so the
  mod stores converted tracks uncompressed instead — roughly ten times the size of the same
  track on Windows. It selects this automatically; you do not need to change anything.
- **`.m4a` and `.opus` import under Proton** (tested on Proton 11), through Proton's own media
  decoders. `.aac` and `.wma` are untested and may not import, and plain Wine without Proton may
  lack those decoders too. `.mp3`, `.wav`, `.flac` and `.ogg` work everywhere.

If something else misbehaves, `BBCF_IM/DEBUG.txt` now records your Wine version, distro and
Deck/gamescope status at the top, so a bug report with that file attached is far easier to
act on.

---

## What this mod provides

### Training
- **Frame data overlay** — startup/active/recovery, frame advantage, and a scrolling frame meter (see [FrameHistory](#framehistory) below)
- **Hitbox overlay** with per-attribute invulnerability display
- **Freeze and frame step**, so you can walk through a sequence one frame at a time
- **Dummy actions** — recorded playback slots saved to disk, and wake-up, on-block, on-hit, gap and throw-tech reactions, each trigger holding a list of actions with its own delay; the dummy can also be put into any state directly
- **Training input delay** — practise with your inputs held back the way online play holds them
- **Training file** — export, import or reset the whole Training page in one go
- **HP numbers** over the health bars in training
- **TAS combo tool** — build a combo frame by frame with a real editor: play, step, scrub, undo/redo, typed input composer, editable input list, named section markers
- **Custom game modes** and freely adjustable in-game currency

### Replays
- **Replay takeover** — jump into a replay at any point and play it out yourself
- **Replay rewind**
- **Local replay file loading** and a replay database browser

### Online
- **Ranked and player room lists** with sorting and filtering
- **Rank history** of every ranked match you play with the mod, and a progress bar showing how far into your rank you are
- **PC & connection stats** (Ctrl+F2) — whose PC or connection is causing the lag, with optional on-screen icons for each player
- **Online input delay** — play with more input delay than the game's fixed 2 frames
- **Lobby links** — copy and join a lobby from a link (Ctrl+C / Ctrl+V)
- **See each other's custom palettes** in online matches, and block palettes or players you'd rather not see
- Change avatars and accessories in rooms without backing out to a menu

### Look and sound
- **Custom palettes** — create, edit (in a visual editor) and load palettes and effects, with no file modification at all. Export one as a PNG and you get a sheet of your character — several poses, their effects, and a swatch block — *painted in that palette*, ready to recolour in any image editor and import straight back
- **Music replacement** — hand any track the game ships with (including Astral themes) a song of your own. Supports **mp3, wav, flac, ogg, opus, m4a/aac and wma**, with per-song volume, applied on the spot
- **Jukebox** — an in-game player with rotation, search and manual track selection, plus a `[ custom ]` category fed from your own files
- **Graphics options** beyond what the game exposes, and performance options

### Everything else
- **Any keyboard or controller on either side** — automatic detection, per-device button settings, and separate keyboards for P1 and P2
- **Rebindable hotkeys**, on keyboard or controller
- **4 GB mode** — runs the game with 4 GB of memory instead of 2, which stops the out-of-memory crashes of long sessions (on by default: the first start turns it on and restarts the game once; it can be turned off in Settings)
- **Clear cache** — frees up space by deleting old logs, crash reports, update backups and other leftovers
- **Switchable overlay language** (English/Spanish, extendable — see [`docs/localization.md`](docs/localization.md))
- **Automatic updates**, and a one-click **uninstall**

---

## Ghost Bots: which graphics cards train

Training a Ghost Bot downloads its own copy of Python and PyTorch into `BBCF_IM\ReplayAI\Trainer` (playing, exporting and importing bots never needs them). Before the download, the training window says what your graphics card will do:

| Graphics card | Trains on | Download |
|---|---|---|
| NVIDIA GeForce GTX 750, GTX 900 / 10 / 16 series, RTX 20 / 30 / 40 series (compute capability 5.0 to 9.x) | the graphics card, a few minutes per bot | about 2.5 GB (PyTorch 2.6, CUDA 12.4) |
| NVIDIA RTX 50 series (Blackwell) | the graphics card, a few minutes per bot | about 3.3 GB (PyTorch 2.7.1, CUDA 12.8) |
| Older NVIDIA cards (GTX 600 / 700 series except the 750, Kepler and older) | the processor | about 250 MB |
| AMD or Intel graphics, or no graphics card | the processor | about 250 MB |

The processor version works on every PC; it is just slower: two hours or more per bot instead of minutes. The graphics card versions need an NVIDIA driver for CUDA 12 (528.33 or newer). If a training stops with a graphics card error anyway (out of video memory, an old driver), the window says what happened and offers **Train on the processor instead**.

## Default hotkeys

Every one of these is rebindable in F1 → **Settings** (bottom of the menu) → Hotkeys, to a key **or a controller button**.

| Key | Action |
|---|---|
| `F1` | Open/close the mod menu |
| `F2` | Open/close the online window |
| `Ctrl+F2` | Show PC & connection stats |
| `F3` | Hide/show the game HUD |
| `F4` | Load replay takeover state |
| `F5` / `F9` | Save / load training state |
| `F6` / `F7` | Start recorded playback / start-stop the playback loop |
| `F10` / `F11` | Open/close the Jukebox / next song |
| `C` / `V` | Pause / advance one frame |
| `R` | Rewind the replay |
| `Ctrl+C` / `Ctrl+V` | Copy room invite link / join a copied link |
| `I` / `J` / `L` | TAS: apply typed inputs / step back / step forward |

---

## Custom music

**Replacing a track:** F1 → Look & Sound → **Replace songs...**. Pick any track the game ships with, hand it a file, and that's the song now — everywhere, permanently, until you undo it. The mod keeps its converted copy off to one side and redirects the game to it, so none of the game's own files are changed and undoing a swap is one click.

Two things the window will also tell you: Astral music is loaded when a match starts, so a swap made mid-match is heard on the *next* one; and your Astral Heat BGM sound option decides which set of tracks actually plays, so replace all three variants of a set to be sure.

**Adding songs to the Jukebox:** put audio files in `data/Sound/BGM/custom/` (create the folder if it isn't there) and open the Jukebox. New files are converted in the background and appear under the cyan `[ custom ]` category. Keep the originals in place — that's how the mod finds them on later launches.

**On volume:** by default the mod measures each song and levels it against the rest of the game's music, so one track isn't twice as loud as the next. If you'd rather set it yourself, untick that and use the slider — **Listen** plays the song at that volume immediately, anywhere in the game, so you're not converting and starting a match just to find out it's too loud.

**On quality:** everything is re-encoded to the format the game's audio engine expects (~96 kbps WMA). Importing a FLAC gets you the convenience of not converting it yourself, not lossless audio in-game.

---

## Crash reports and troubleshooting

If the game crashes while the mod is loaded, a bundle is written to `BBCF_IM/CrashReports/Crash_<timestamp>/` containing `crash.dmp`, `logs.txt` and `crash_context.txt`.

**Zip the whole `Crash_<timestamp>` folder and send it to us in Discord.** It already carries the log stream inside the dump, which is usually enough to find the cause.

### FrameHistory

A frame meter with two rows per character. For each non-idle frame it draws a column of rectangles.

- **First row — player state:**
  - Hard landing recovery → blush
  - Startup → green
  - Active → red
  - Recovery → blue
  - Blockstun → yellow
  - Hitstun → purple
  - Special (states that resist classification, e.g. dashes) → aquamarine
  - Unclassified but unable to act → byzantium
  - Unclassified otherwise → burgundy
- **Second row — attribute invulnerability**, colours and shapes mixed and overlaid respectively:
  - Head → red rectangle
  - Body → green rectangle
  - Foot → blue rectangle
  - Projectile → green disk
  - Throw → red disk

---

## Building

Visual Studio 2022, platform toolset **v143**, Windows SDK 10. Load `BBCF_IM.sln` and build — no solution or source changes needed.

```
MSBuild.exe BBCF_IM.sln /m /p:Configuration=Debug /p:Platform=Win32 /p:PlatformToolset=v143
```

Configurations are `Debug`, `Release`, and the `DebugDeploy` / `ReleaseDeploy` variants, which additionally copy the built DLL into your game folder. That path goes in `deploy/DeploySettings.props` (copy `deploy/DeploySettings.props.example`; the real file is not checked in), see [`docs/VisualStudioPlaySetup.md`](docs/VisualStudioPlaySetup.md). `Debug` and `Release` package their output as a release zip plus `update-manifest.json` in `bin/<Configuration>/`.

UI strings live in `resource/localization/Localization.csv` and are compiled into the DLL by a build step; see [`docs/localization.md`](docs/localization.md) to add a language.

Contributors: the design notes and investigations live in [`docs/`](docs/); [`docs/Decompilation/`](docs/Decompilation/README.md) maps the game's own code subsystem by subsystem.

---

## Credits

This mod is a fork of **[libreofficecalc](https://github.com/libreofficecalc/BBCF-Improvement-Mod)**'s continuation of the original **[BBCF Improvement Mod by kovidomi](https://github.com/kovidomi/BBCF-Improvement-Mod)**. Practically everything load-bearing here — the D3D9 hooking, the palette system, the overlay, the online layer — traces back to their work. Thank you.

### Features contributed by the community
- **SJS** — the TAS combo tool, built from scratch and brought to the Discord
- **aikuxa** — the Jukebox
- **rekijitsu** — custom Jukebox track fixes
- **HIKARI** — the CFPL↔PNG converters that established how BBCF palettes travel as images, **and the per-character reference sheets the mod's PNG export is built on**. Palettes move freely between the mod and their tools
- **Tadatys (sublimacija)** — replay list downloader fixes, and a great deal of Ghidra reverse engineering
- **libreofficecalc** — the replay database, and its migration to the current server
- **KDing0**, **philippejaram**, **LGriebsch**, **GrimFlash**, **SIY**, **PC_volt**, **MorphRed**, **Unisectyn**, **Tyler Coble**, **gauntlet36**, **AnthonyYoManz** — code contributions across the project's history

### Thanks
GrimFlash · KoviDomi · Neptune · Rouzel · Dormin · NeoStrayCat · KDing · PC_volt · MorphRed · Tadatys (sublimacija) · corpse warblade · Euchre · SegGel2009 · Noel

…and everybody in the BlazBlue PC community who has reported a bug, tested a build, or argued with me about where a menu item belongs. A lot of what's in this list started as someone complaining in Discord.

### Third party
- **Atom0s** — DirectX 9.0 hooking article
- **Durante** — dsfix source
- [Dear ImGui](https://github.com/ocornut/imgui) · [Microsoft Detours](https://github.com/microsoft/Detours) · [miniaudio](https://github.com/mackron/miniaudio) · [stb](https://github.com/nothings/stb)

---

## Legal

```
BBCF Improvement Mod is NOT associated with Arc System Works or any of its partners / affiliates.
BBCF Improvement Mod is NOT intended for malicious use.
BBCF Improvement Mod is NOT intended to give players unfair advantages in online matches.
BBCF Improvement Mod is NOT intended to unlock unreleased / unpurchased contents of the game.
BBCF Improvement Mod should only be used on the official version that you legally purchased and own.

Use BBCF Improvement Mod at your own risk.
The maintainers and contributors are not responsible for what happens while using
BBCF Improvement Mod. You take full responsibility for any outcome that happens to you
while using this application.
```
