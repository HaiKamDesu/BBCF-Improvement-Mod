# TestLink: testing online features with two games on one PC

Two (or more) copies of BBCF run side by side on one PC and talk to each other as if they were
online, so the mod's online features can be tested, and measured, without a second player.
Developer builds only (`BBCF_DEV_TOOLS`: Debug / DebugDeploy); a Release build compiles it out.

Built 2026-12-14 for music sharing; meant to be reused for any feature that talks over Steam P2P.

## Pieces

| Piece | Where | What it does |
|---|---|---|
| Test instances | `tools/testlink/make_instance.ps1` | A folder per copy (`D:\BBCF_Test\A`, `B`...): `data\*` junctions to the real install, `data\Sound\BGM` hard links (the mod writes its music caches there), `BBCF.exe` / `steam_api.dll` hard links + `steam_appid.txt`, own copies of settings, save and the mod's small files. Almost no disk. Re-run to refresh the DLL. |
| The link | `src/Network/TestLink.*` | Reads `BBCF_IM\testlink.ini`. Replaces Steam P2P for test peers inside `SteamNetworkingWrapper` (send, available, read, session state, any channel) with UDP on 127.0.0.1, adding latency, jitter, loss (a lost packet arrives a round trip late, like Steam's reliable resend) and a bandwidth cap. Gives each copy a fake Steam ID, a seat and a "decides" flag. |
| The room | features ask `TestLink` first | `TestLink::Peers()`, `ThisSeat()`, `Decides()`. Music sharing (`MusicShare.cpp`: `Online`, `IsMatchPlayer`, `Deciding`, `ThisSideSpectates`) does; a new feature does the same. The game itself does not go online. |
| Commands | `TestLink::RegisterCommand` | A script writes `<command> <args>` lines to an instance's `BBCF_IM\testlink_cmd.txt`; the mod runs and deletes it (logged `[TestLink] command:`). Registered now: `jukebox.play <cd key>`, `jukebox.stop`, `share.forget`. |
| Driving | bbcfctl, `BBCF_INSTANCE=A` | Targets that instance only: its folder, its process, its automation memory (`Local\BBCF_IM_Automation_A`). E.g. `BBCF_INSTANCE=A bbcfctl run boot main-menu -keep`. |
| Measuring | `tools/testlink/audiosync.cpp` | Samples both processes' audio level every 5 ms and cross-correlates the two curves: `lag_ms` (B minus A) is what is heard, not what the logs claim. Build with the x86 VS prompt: `cl /EHsc /std:c++17 audiosync.cpp`. |
| A ready-made test | `tools/testlink/music_sync_test.sh` | A plays a CD, B listens along; prints the measured lag and both sides' logs. |

## testlink.ini

```ini
[TestLink]
Enabled=1
Name=A          ; this copy's player name (and its instance name)
Id=1            ; fake Steam ID = 0x0110000100000000 + Id
Port=27811      ; UDP port it listens on (127.0.0.1)
Seat=0          ; 0 / 1 match player, -1 spectator
Decides=1       ; picks the stage and music
LatencyMs=40    ; one way, added to everything it sends
JitterMs=0
LossPct=0
RateKBps=0      ; 0 = no limit
HideQueue=0     ; 1 = the queue to a peer reads 0, like Steam toward a slow player (bytes wait in the link)
Peer=2|B|27812|1   ; id|name|port|seat, one line per peer
```

## Testing while someone uses the PC (focus-free)

A test must not be broken by someone taking the focus, and must not bother them:

- `tools/testlink/boot_quiet.sh A B` boots the copies with `-nofocus` and the mod's BootInto
  (no key presses, straight to the main menu; the foreground window stays whoever's it was),
  and mutes each copy's audio session as soon as it exists (`audiosync.exe mute <part> [0|1]`).
  The level meter reads before the mute, so `audiosync` still measures.
- Everything after that goes through `testlink_cmd.txt` or the automation memory (teleports:
  `BBCF_INSTANCE=A BBCF_NOFOCUS=1 bbcfctl seq teleport:versus:...`), never through input.
- Checked 2026-12-15 with another game in the foreground the whole time: it kept the focus.

Commands (dev builds): `jukebox.play <key>`, `jukebox.playat <seconds> <key>` (as if joining
there), `jukebox.queue <key>|<key>` (a looping queue, started together), `jukebox.testlist
<key>|<key>` (a "TestLink" playlist through the Jukebox's playlist path: MusicManager's rotation in
a match), `jukebox.stop`, `jukebox.cues` (logs every live cue the engine holds: a song left playing
shows up), `share.listen 0|1`, `share.join 0|1`, `share.forget`. A file `BBCF_IM\testlink_nojoin`
makes that copy join at 0:00 from boot.

Jukebox files: `jukebox.export <path> <jukebox|replacements|playlist[:n]|folder:n|cd:<key>>`,
`jukebox.import <path>` (any music file, old 8.x ones too), `jukebox.rename <key>|<name>`,
`jukebox.reset`. `jukebox.import` opens the import window (12-18); without the window:
`jukebox.importauto <path> [add|replace]` (read, then apply the default choices), and for the
window `jukebox.importmode add|replace`, `jukebox.importchoice <playlist|replacement|folder>
<index|all> <add|skip|replace|both|merge>`, `jukebox.importevery 0|1`, `jukebox.importlooks 0|1`,
`jukebox.importapply`, `jukebox.importclose`; backups `jukebox.backups`, `jukebox.restore
<file|latest> [keep]`; `jukebox.dump [tag]` logs every playlist, replacement, folder and song
(`[JukeboxDump]`) to compare before / after; `jukebox.setevery <playlist|-1>`. Jukebox window:
`ui.jbplaylist <n>` (opens playlist n), `ui.jbselect <pos,pos,...>` (selects rows of it),
`ui.jbrename <n>` (its rename window). CD picture editor (12-18): `jukebox.compose <cd>`,
`jukebox.layeradd`, `jukebox.layerdrag`, `jukebox.composestress`, `jukebox.shareart` and the rest
are listed in docs/JukeboxRedesign.md ("CD pictures"). The overlay without focus (`src/Overlay/TestUi.*`): `ui.menu <page>`,
`ui.jukebox`, `ui.close`, `ui.move x y`, `ui.click x y [r]`, `ui.release`, `ui.shot <path.bmp>`
(the game's own frame with the overlay, so another window on top does not matter),
`pal.sendcs <side> <colour>` (with PaletteSlotCount 48/100: calls the game's Room_SendCharSelect through the mod's hook, as an online confirm would; offline it sends nothing, and the next teleported match uses the pick), `ui.dbprofile <steamid64>` (the replay database profile of an account, as the Steam user menu
opens it; with `BBCF_IM\replaydb_v2.txt` naming a local server).

Training (12-18, `TrainingTestCommands` in `UnlimitedPlaybackManager.cpp`): `dev.input <side>
<step>...` plays battle inputs on one side, steps as `<numpad direction><buttons>:<frames>`
(`dev.input 0 6:120 5:2 6BC:3` walks P1 in and throws); lines in one command file start on the
same frame, so both sides can be scheduled against each other. `dev.topt <TRI_name> <value>`
sets a vanilla training-menu item (`TRI_ThrowReject 1` + `TRI_CounterHit 0` = the dummy techs
every throw). How the throw-tech trigger was tested: docs/Research/TriggerTimingInvestigation.md.

Listening party (12-15): `jukebox.add <path>` (a song only that copy has; its key is logged),
`share.suggest <cd key>`, `share.accept [next]` / `share.decline` (the newest request),
`share.role <test id> dj|none`, `jukebox.pause 0|1`; overlay: `ui.dclick x y`, `ui.party`.

Links (12-22): `link.set <latency ms> <rate KB/s> [jitter ms] [loss %]` changes that copy's
sending link live (no reboot). `tools/testlink/music_fastsync_test.sh start|join|match <rate>
<latency> <key>` measures the listener's first sound of a song it does not have (fast sync,
docs/JukeboxRedesign.md).

Playlists (12-23): `jukebox.atend <playlist> loop|repeatlast` (what it does after its last song),
`jukebox.playsfor <ost key> <key>|<key>` (a playlist "Plays for (test)" standing in for that game
song; the ost key alone takes it off). A copy alone (no peers) has no TestLink, so no commands:
for an "offline" test give it a peer that never runs (`Peer=9|Z|27899|1`).

`tools/testlink/music_match_test.sh "<key>|<key>"` teleports both copies into a versus match and
measures a playlist there. `tools/testlink/music_opener_test.sh` teleports both at once while
recording, for the match's first song. More commands for it: `jukebox.everymatch <key>|<key>`
(a playlist "Every match (test)" of them, marked to play every match), `jukebox.replace <ost key>|<cd key>`, `share.openerfor <ost key>`
(the decider announces that game song as the match's: a teleport has no character select; a
mirror match plays `082_btl_douchara`).

## Running the music sharing test

```bash
# once, or after a rebuild (DebugDeploy puts the DLL in the real install):
powershell.exe -File tools/testlink/make_instance.ps1 -Name A -Dll '<install>\dinput8.dll'   # and B
# write each instance's BBCF_IM\testlink.ini (A decides, B listens), then:
BBCF_INSTANCE=A bbcfctl run boot main-menu -keep
BBCF_INSTANCE=B bbcfctl run boot main-menu -keep
tools/testlink/music_sync_test.sh "song:(s)The Crazy Blossoms Severance.m4a" 40 20        # B fresh
tools/testlink/music_sync_test.sh "song:(s)The Crazy Blossoms Severance.m4a" 30 15 keep   # B has it
```

Let a transfer finish before the next run (on a slow link a song takes a minute to arrive).

## Results (2026-12-14, a 4:45 song of Kam's, 9 MB shared)

| Link | B has it? | Pick to both playing | Measured lag (B after A) |
|---|---|---|---|
| 40 ms each way | no | 1.6 s (8.3 s before the decider's on-disk cache) | +10 ms |
| 100 ms, 15 ms jitter, 2% loss, 150 KB/s | no | 2.6 s | +10 / +20 ms |
| same | yes | 0.9 s | +30 ms |

| 40 ms each way, a game song | (game file) | 0.5 s | +10 ms (correlation 1.000: the same file both sides) |
| same, B's copy of the game file one byte different | - | 0.5 s (B says it cannot; A starts at once) | not synced, and B's Jukebox says why |

Joining part way, plans (2026-12-15, focus-free, both muted, 40 ms each way; two 30 s songs):

| Test | Result |
|---|---|
| B joins A's game song 30 s in (menus) | 20-30 ms after A, correlation 0.95-0.96 |
| A's queue of two songs, B follows the plan (menus), 4 changes | 0-30 ms at every change, 0.99 |
| Same in a match (MusicManager rotation), 2 changes | B changed 26-27 ms after A; 10-20 ms, 0.83-0.90 (match sounds) |
| B joins a looping song 10 s in, across the loop | 20 ms, 0.992 over 45 s |

The match's first song (2026-12-15, same setup, both copies teleported into the match at once):

| Opener | Result |
|---|---|
| The decider's rotation draws it ahead; the listener queues it | both start it on the round intro's first frame: 10-20 ms |
| The game's song, replaced on the decider's side only; the listener's game is pointed at a copy | both games load it themselves: 0-30 ms, then both move on at the song end 35 ms apart |

A spectator (2026-12-15, a third copy C with `Seat=-1`, same setup, A against C):

| Test | Result |
|---|---|
| Menus, a queue started fresh (B by the ready handshake, C by joining) | B +10 ms, C -10 / +20 ms |
| The match opener, all three at once | C +10 to -30 ms; song end 31 ms after A |
| The game's song joined in the match (no opener announced) | C and B 15-25 ms from A at the song end |
| A rematch (the same song id twice) | A's song end at 30.0 s after the start, listeners -1 / +18 ms |
| C entering the match 4.7-5.0 s late (a spectator whose screen runs behind), opener announced | "spectating 5036 ms behind A: the music follows this screen"; +56 ms from A's song as its screen sees it; song change 5.13 s after A's |
| Same, no opener (the game's song joined) | 4680 ms behind; +16 ms; song change 4.69 s after A's |

A spectator's music follows its own screen (Kam 2026-12-15): the decider's NowMsg carries how
long its match has run (`matchMs`), the spectator compares it with its own match and, in the
match, acts on the decider's "now" and plan that much later (`ScreenDelayTick`); from the
decider's match load until its own match starts, what the decider says waits. A real spectator's
delay is logged as `[MusicShare] spectating N ms behind` and, every 10 s, `spectating: frame F,
N frame(s) of inputs waiting`.

Found by it (12-15): the game's cue clock counts frames, and after the load's last stall the game
runs frames back to back, so a match song read ~0.2 s ahead of what was heard (now wall clock from
the cue's first frame); the "match started" flag was never cleared between matches (the game-frame
hook stands still in menus), so the next load followed songs again; a rematch's song kept the last
match's clock (same id); a spectator starting a song with the decider started it at 0:00, a trip
late (joins under 0.25-0.5 s were ignored); dropping a finished preload unlocked a destroyed mutex
(abort in Debug, use after free in Release).

Found by it: a Jukebox song played between two scenes (the mod's fast boot and teleports, a
real transition too) got a bank the next scene's unload never frees: it played on under the next
songs and shifted every later bank, so MusicManager's match song went into the wrong one (two
songs at once). Now held until the scene has started its own song. Also: a song buffer freed
while XACT still held its wave bank (an access violation in xactengine at the next load); a
listener moving on by plan read as "it chose something else"; a listener without a rotation of
its own never reached the song end.

One frame is 16.7 ms: both sides can only act on a frame, so ~10-20 ms is the floor.

Found by it: a "hello" said once was never repeated (a restarted game never learned the other
listens: now every 5 s); the ping average was pulled up by resent pings (now the median); a song
deleted while arriving left the transfer half-known (now cancelled); a song "now playing" showed
for a few frames during a screen's song change got announced (now only after 0.5 s steady).

Listening party (2026-12-15, A owns, B opponent, C spectating, 40 ms each way):

| Test | Result |
|---|---|
| A plays a song B and C have as their own files (no shared copy) | both play their own file (matched by the file's fingerprint), nothing fetched; B 47 ms after A |
| C requests a song only C has; A plays it | C sends it to A and B at once (a piece each in turn); A and B start it together 1.9 s after the answer, 7 ms apart; C plays its own |
| C is a DJ: its pick | plays without asking; A and B together 0.4 s after it arrives, 4 ms apart |
| A queues a request ("Play next") | after the song playing now; both listeners get the 2-song plan |
| A pauses / resumes | B and C pause ~0.1 s later and resume ~0.12 s later (270 vs 269 frames paused) |

Found by it: the owner's own song, never made ready to send, held a DJ's pick 10 s (now announced as
the requester's, who has it ready); a sender served its receivers one after the other, so the
opponent's copy waited behind the owner's (now in turn); an accepted request whose song arrived
before the Jukebox listed it never started.

Rooms (2026-12-15): `Host=1` / `Match=<n>` in testlink.ini (and `|match|host` after the seat in
Peer lines) say which copy hosts the room and which match each is in (0: in the room). With A
hosting and B, C in match 1 (B decides): in the room B and C follow A; in the match C follows B; B
back in the room follows A again and takes A's scene songs; A off in a match -> nobody followed
live, A's room songs stay. Scene tables: the owner's replacements for songs that start on their
own (screens, jingles, astrals, Bang's themes) applied to the listener's game (overrides).
Modded files: owner or listener with a different file of a game song -> the owner's version is
decoded and streamed (test: replace a copy's hard-linked BGM file by a copy of another song;
never edit the linked file itself, it is the real install's).

Mod handshake test room (2026-12-24): the mod's own room discovery (announce / acknowledge, the
"No mod" / version column) runs between the copies over channel 0. `room.join` builds a room table
from the copy and its Peer lines (same slot order on every copy, seats from the ini, one match) and
calls the real JoinRoom; `room.status` logs what this copy knows of each member (`[TestRoom]
status:`), `room.matchstart` runs the match-init re-announce, `room.sendmatch` sends a mod packet to
the match's mod users. `room.blackout <ms> [out|in|both] [silent]` drops this copy's channel-0
messages for a while; the session reads as connecting meanwhile, or as up with `silent`. A Peer
that is not running (C) stands in for a vanilla player who never answers. Scripted scenarios used
for the "friend sees me as No mod" fix: one-way and both-way blackouts around the join, then
status / sendmatch / matchstart.

## Limits

- No lobby or real online match between the copies: room logic is TestLink's, not the game's.
- Both copies share one Steam account; anything that needs two real Steam IDs (lobbies, Steam's
  own P2P) is still untested by this.
- Both games' audio goes to the same speakers (audiosync reads each process separately).
