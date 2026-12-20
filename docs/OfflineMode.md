# Offline / tournament mode: research and plan

Draft, 2026-11-11. Goal: a setup at an offline (tournament, meetup, cabinet-style station) that
needs no menu work between sets, built on the mod's teleports (docs/Decompilation/Scenes.md
"Teleport design", `src/Core/Automation.cpp`). Nothing here changes gameplay, netcode or what a
vanilla opponent sees, so it stays inside the tournament-legal rule.

## What other games and organisers do

- **A dedicated tournament mode** (KOF XV): player-vs-player only, handicap locked off, a set
  length setting ("first to N", 1 to 100) with the win count shown in battle and on results,
  player names registered ahead and shown in battle, and a loop: connect controllers, pick names,
  play until someone reaches N, counts reset, next pair.
- **Wish lists from players** (toptier.gg "definitive list"): start/home/share/pause disabled
  during matches, notifications off, an option to force the match intro (stream presentation),
  character/stage/costume bans, side select on the character select or rematch screen so new
  challengers swap controllers faster, a short button check before round 1, and at match end both
  players choose rematch / character select / stage select / main menu.
- **Skipping screens**: Under Night In-Birth II has "auto skip VS screen" for offline versus.
- **Organiser rulesets for BBCF** (e.g. FanimeCon): default settings, 99 timer, 2/3 rounds,
  sets FT2 / FT3, banned stages, winner keeps character, loser may switch.

## What BBCF does today, offline

Title, main menu, Battle > Versus, pad assign, character select (both players), stage, music, VS
screen, match, winner quote, result menu (rematch / character select / main menu), loop. Start
pauses the match. No set counter, no names, no auto-skip of anything.

## Plan, in order of value

| # | Feature | How (teleports and hooks) | State |
|---|---|---|---|
| 1 | Open on versus character select | BootInto = 3 (title -> mode setup -> request 3) | **done**, verified |
| 2 | After a match, straight back to character select (or rematch) | Battle Leave vtable slot wrapped (`src/Core/OfflineMode.cpp`): `+0x110` 0x10 -> 6 (both `+0x5E4 = 0`) or 0xF (rematch, no VS screen); `MatchState::OnMatchRematch` since the Winner hook is skipped. Setting OfflineAfterMatch: results / character select / rematch | **done**, verified |
| 3 | Skip VS screen | Battle loads itself (Scenes.md target 2): CSS exit `+0x110` 0xE -> 0xF, `Resume_SaveKind3(0xE)` for palettes | verified via teleport flag 1; CSS-exit hook to build |
| 4 | Skip the versus intros | Phase 0 sub 0 -> 2 while `0x0123A9D8+0xD4` bit 0x10 is set (the game's own Start-skip without its fade, Scenes.md target 3); off when a TO wants forced intros for stream | **done** (OfflineSkipIntros), verified |
| 4b | Skip the round-end poses | Phase 4 sub 3 -> 4 and phase 5 sub 0 -> fade, sub 4: what Start does (Scenes.md `MatchPhase_RoundEnd` / `MatchPhase_RoundResult`). Setting OfflineSkipRoundEnd | **done**, verified: final hit -> rematch live 13.1 s |
| 5 | Set counter "first to N" with win counts on screen, reset when someone reaches N | Mod overlay; win detected at the battle exit (the battle Leave already counts wins: block `+0x6CC`, shown on the CSS as "N Wins (wins/matches)"). Setting: set length | to build |
| 6 | Player names on screen | Mod overlay, names entered in the F1 menu or a names file | to build |
| 7 | Pause lock in versus (Start does nothing mid-match) | Input filter while `gameMode == 5 && gameState == 15`; a held combo (e.g. Start for 2 s) still pauses | to build, needs Controllers.md check |
| 8 | Ruleset preset applied at boot (rounds, timer, default settings) | Write the game's option values at boot | to map |
| 9 | Side swap between sets without the pad-assign screen | Teleport to versus CSS with swapped pad ids | teleport ready |
| 10 | Stage bans / random from an allowed list | CSS stage cursor (Menus.md `+0x21E0/+0x21E4`) or `engine+0x168C` before the battle | to map |

Each feature is a setting, off by default, grouped as an "Offline mode" section; one switch turns
on the recommended set (1, 2, 3, 7). Automation reuses the same code paths.

## Open questions

- Which result-menu choice the game would show for a draw (Scenes.md: a draw goes to the CSS).
- Whether "stage select" as a separate post-match choice exists in BBCF's result menu (it does
  not appear to); a teleport into the CSS stage phase may be possible.
- How TOs want the set counter reset: automatically at N, or a key.

Sources: [toptier.gg feature list](https://toptier.gg/the-definitive-list-of-features-that-every-fighting-game-should-have),
[KOF XV manual, Tournament Mode](https://snk-corp.co.jp/webmanual/kofxv/en/gamemode1.php),
[UNI2 auto skip VS](https://seekingtech.com/how-to-automatically-skip-intros-in-under-night-in-birth-ii-sysceles/),
[FanimeCon BBCF ruleset](https://www.fanime.com/?p=7559).
