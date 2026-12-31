# Jukebox redesign and music sharing (plan, 2026-12-14)

Kam approved the concept (`D:\Temp\jukebox_concept.html`, built from
`scratchpad/jukebox/template.html`) on 2026-12-14. One change: **spectators hear the shared
music too.** The bar for sharing is that it is seamless: a song has to arrive between the
moment the deciding side picks the music and the moment the match's music starts.

## Stages (each one committed and checked in game on its own)

1. **One Jukebox window.** It replaces JukeboxWindow and BgmReplacementWindow, using the data
   model below. Every feature of the two old windows stays (see "Feature map").
2. **Playlists play for a song.** A playlist whose "Plays for" lists a game song plays its CDs in
   place of that song in a match. The first CD is loaded the way replacements are today (the
   filename-table pointer, so the game loads it itself). The ones after it play through the
   Jukebox's mid-match player when each song ends. The every-match playlist is the rotation
   (any playlist, marked; see the end).
3. **Pictures for CDs.** A user image is cut to the disc's half-circle like Rebellion III's
   panel. Songs without one use the Auto panel. Since 2026-12-17 a CD's picture is built from
   layers in the composer (below, "CD pictures").
4. **Sharing** (below).

## Data model (`src/Audio/JukeboxLibrary.*`)

- **CD**: a key. `ost:<file stem>` is a soundtrack song (`ost:000_btl_rg`; Rebellion III is
  `ost:r3`). `song:<file name>` is a song in `data/Sound/BGM/custom`. A CD can have its own
  picture (`BBCF_IM\JukeboxArt\<hash>.png`, keyed by CD) and its own volume (the existing
  per-song gain).
- **Playlist**:
  - `{ id, name, items: [cd keys, in order, duplicates allowed], playsFor: [ost keys],`
    `order: InOrder | Shuffle, atEnd: Loop | Stop }`
  - A game song is in at most one playlist's `playsFor`.
  - Playlist `every` is special. It is the rotation, and stands for what used to be "ticked tracks".
- **Saved to** `BBCF_IM\jukebox.ini`. On first run it migrates from `music_preferences.ini`
  (ticked tracks become `every`) and `bgm_replacements.ini` (each song with the tracks it
  replaces becomes a one-CD playlist with that `playsFor`).
- **Runtime mapping:**
  - A one-CD playlist that plays for songs is exactly today's replacement: BgmReplacementManager
    assigns that source to those tracks.
  - Longer playlists assign their **first** CD the same way.
  - MusicManager learns an ordered list to rotate through: the playlist's items. Until now it
    rotated over a set of ticked ids in list order.

## Feature map (old windows to new)

| Old | New |
|---|---|
| Replace a track with a file, or with another game song | a playlist's "Plays for" (a one-CD playlist) |
| Ticked tracks, Enable/Disable all, categories | the "Every match" playlist (add or remove CDs) |
| Rotation mode, repeat single, F10/F11 | Shuffle / Repeat by the transport, same keys |
| Volume, tag levelling, rebuild, convert progress | the now-playing slider; a CD's options |
| Add music, custom folder, delete, use a different file | "Add songs...", a CD's options |
| Play original / play yours / previews | the CD's play corner; "Play the original" in its options |
| Match start / rematch choices | the footer |
| Playlist and replacement import/export | one import/export (it reads both old formats) |
| Reset, put everything back | the footer's Reset |
| Astral / system / story tracks | the Soundtrack shelf under their own headings |

## Sharing (stage 4)

### What travels and how

- **Transport: Steam only.** Mod packets go over `SendP2PPacket` on channel 0. Every mod packet
  does today (the receive hook only reads channel 0), with 1200-byte payloads, reliable. There
  is no server, so it costs nothing to run.
- **Payload:** Opus. libopus 1.5.2 is vendored (official tarball, sha256
  `65c1d2f7...a7ce1`, checked against xiph's SHA256SUMS). Settings are 48 kHz stereo, VBR,
  about 40 kb/s, frame size 20 ms. A 4-minute song is about 1.2 MB. It is wrapped in a mod
  container: magic, version, sample count, the length of each packet, then the packets.
- **Safety** (Kam's condition 2):
  - The receiver never opens or runs anything it was sent, and never writes a file under a name
    the sender chose.
  - It checks the total size (8 MB cap), the header field by field, every packet length (at most
    1275 bytes, the Opus maximum) and the sample count (at most 12 minutes).
  - It decodes with libopus, which is fuzzed continuously on OSS-Fuzz, into PCM. It then builds
    its own game file from that PCM with the existing converter, the same path a user's mp3 takes.
  - The game only ever reads files the receiving mod built itself.
  - Pictures are not sent.
- **Content addressing.** Each song is identified by the SHA-256 of its Opus container. The
  receiver caches the built game file under that hash (`BBCF_IM\SharedMusic\<hash>.pac`,
  size-capped, oldest removed first). If a hash is already in the cache, nothing is sent. Most
  sets replay the same few songs, so only the first match of a song costs anything.

### Making it seamless

The deadline is when the match music starts. Online, that is several seconds after the deciding
side confirms the music: the rest of character select, the VS screen and the match load.
*Measure this in stage 4: log the music confirm and "match song loaded" timestamps online.*

1. **Prefetch before the pick.** When character select opens, the deciding side's mod sends a
   manifest: the hashes of every CD that could play this match. That is the playlist for the
   song under the cursor, the default song, and Every match. Receivers request what they do not
   have, and the transfer starts while players are still picking characters.
2. **Follow the cursor.** While the decider browses the music menu, the playlist for the song
   under the cursor moves to the front of the queue.
3. **First CD first.** Only the first CD of the chosen song's playlist is needed when the match
   starts. The rest have the whole first song's length to arrive.
4. **Pacing.** The sender sends chunks per frame, about 300 KB/s during character select and the
   VS screen, and drops to about 20 KB/s once the match runs, so the match connection is never
   crowded. The receiver acknowledges in windows; lost chunks are re-sent.
5. **Late arrival.** If the song is not ready at match start, the game's song plays. When the
   song arrives during round 1's first seconds (setting: up to about 20 s), the Jukebox switches
   to it. Otherwise it is kept for the next match.
6. **Spectators** receive the same as the players: the decider sends to every modded member of
   the match. A late spectator asks for the song, so the late-joiner gap of palettes does not
   repeat.

### Control (Kam's condition 3)

- The settings `ShareMyMusic` and `HearSharedMusic`, as switches in the Jukebox footer and in the
  In-game window's music row.
- "Stop their music" for the match being played, in the In-game window.
- Blocked players: the palette block list (`BlockedPalettes.txt` `U` lines) covers music too,
  plus music-only blocks if wanted.
- Cosmetic only, and both sides opt in, so it stays tournament-legal.

### New packets (capability bit `kModCap_MusicShare`)

`MusicManifest` (the hashes and the ones the cursor is on), `MusicRequest` (a hash and the
chunks wanted), `MusicChunk` (the hash, the chunk index, up to 1150 bytes) and `MusicDecline`.
Older builds never receive them: they are gated on the capability bit.

### Fast sync (2026-12-22)

Report: Scumplank 12-21/22, "his plays at 10 s, theirs 20 s later". The logs (his friend's
10 MB songs, in a match) showed the listener joining 9 s to a minute late, or never: a listener
joins a song where the decider is, but the song came from its start, at the match's flat
40 KB/s (1.22x the 32 KB/s the song plays at), and joining waited for everything up to that
point plus 8 s. Owners also waited up to 10 s (from the pick) for the opponent.

- **Where it is needed first.** The listener asks for the header (one piece), then from the
  decider's position plus a lead (enough to fill the start buffer at the expected rate) to the
  end, then the start (the loop). Every build's sender takes a `Want` for the song it is
  sending as "go on from there", so this is steered by the listener alone (`SteerIncoming`) and
  works with 9.0 senders. Pieces land where they belong (`Ranges`); pieces of an old range
  still on their way are kept, never re-asked.
- **Adaptive start.** Playback starts once `BufferNeeded` seconds are ready where it starts:
  ~0.8 s when the song arrives well faster than it plays, +0.5 s under 1.5x, +0.5 s under
  1.15x, plus twice the round trip (jitter), plus the shortfall when slower than it plays.
  The rate is measured by the clock (250 ms windows) and remembered per player.
- **Rates.** Out of a match: up to 1.5 MB/s in all, the queue to each player kept under
  24 KB (12 KB on the versus screen), so a re-steered fetch starts within a fraction of a
  second. In a match: from 40 KB/s, +8 KB/s per calm half second up to 128 KB/s, only for the
  song playing now; down x0.6 (floor 36 KB/s) as soon as more than 1.2 KB is queued to that
  player or the round trip (pinged every 0.5 s while sending) rises 25 ms over the lowest
  recent one. The queue to a player is kept under 3 KB, so a match packet waits behind at
  most ~3 pieces. Fetched-ahead songs stay at 40 KB/s.
- **Owner.** Waits for the first "ready" of the waited listeners (the opponent in a match;
  in a room every listener whose build sends `Msg_Caps` with `kCapRoomReady`), at most 3 s
  after announcing (10 s from the pick if the song is not ready here). Late listeners join.
- **Kept.** A fetch interrupted for another song is set aside with what came (6 kept), the
  current song's included; nothing that came is fetched twice. Cache keys are unchanged.
- **Compatibility.** `Msg_Caps` ("MSFe", read at any length >= 4) is new; older builds drop
  its tag. Message version stays 7, no struct changed.
- **Logs.** Listener: `asking for it from N s on (why)`, `playable from N s, X s ready there
  (needs Y s at R KB/s, Kx its rate), T s after asking`, `first sound of <song>: J s into
  <decider>'s song, H s after hearing of it`, `all of <song> here: N KB in T s`. Owner:
  `<player> is ready for <song> T s after it was announced`, `match send rate to <player>`.
- **Not done.** The decider still makes a first-time song ready (decode + ADPCM, 2.5-5 s for
  an mp3 in Nidori's log) before anyone can fetch it; songs the plan, the opener and character
  select predict are made ready ahead, a song picked out of the blue is not.
- **Measured (TestLink 12-23, 150 KB/s link, 60 ms each way, A-only mp3s of 6.8-10.5 MB = 9-19 MB
  shared, Debug builds).** Time until the listener hears the song, 9.0.1 (50a848ec) vs this:

  | Case | 9.0.1 | fast sync |
  |---|---|---|
  | Room, both start a new song together | 3.3 s | 1.6 s |
  | Room, listener joins a song 60 s in | 21.9 s | 1.3 s |
  | Match, a playlist's first song (11 MB) | 41 s | 3.2 s |
  | Room, the next song when it starts | ready 99 s before | ready 143 s before |
  | Match, the next song (fetched ahead at 40 KB/s) | - | started at 0.6 s with 344 s of it here |

  Fixed while measuring: a song being stored was fetched a second time (11 MB, both builds); a
  join steered the sender to the old cue's position; a join in a match on the frame the stream
  began failed silently and came 3 s later. In a match the send rate stayed at 35-45 KB/s: on
  TestLink the queue (pieces paced behind each other) and the round trip (frame-polled pings,
  125-156 ms) both trip the "too fast" rules, so it never climbs toward 128 KB/s. Still ahead
  of a song playing (32 KB/s); not tuned without a real link to measure.

### Streamed when it is not all there in time (2026-12-28)

Kam 12-28: "all of our music sharing should be streamed if it doesnt arrive fully in time. so
that if we use them before they're fully ready then they're streamed anyway." The case: ranked,
Kam vs Creigh. The match's game song was known 13 s before the match; the replacement was
decoded (3.6 s) and compressed (9.6 s, Debug build) before it could even be announced, then had
a ~110 KB/s link to cross, and a listener ignored an opening song not whole by the match. Creigh
heard the game's song, and the replacement took over ~10 s in.

- **Sent while it is made.** A song made ready here for the first time is decoded whole (its
  length gives its size), then compressed block by block, in order, straight into its blob
  (`Adpcm::EncodeBlocks`: the same bytes as one `Encode`). From the end of the decode the blob's
  header and picture are there and the audio grows (`Out::state` 3, `Out::avail`); `Pump` sends
  only what is made. Its hash is not known until the last block, so it goes by an early name
  (`Out::temp`). Announced as a shared song with `kNowEarly` (a "now") or `have = kOpenerEarly`
  (an opening song), only to builds with `kCapEarly`; older builds are told `Kind_Preparing` and
  nothing, as before. Once made, `Msg_Named` ("MSNm") says the real hash, before anything names
  the song by it; the sender keeps serving the early name (`g_madeNames`).
- **Listener.** A fetch by an early name is checked against the hash `Msg_Named` said, else
  against nothing but kept under the hash worked out here, so the cache stays addressed by
  content. The song is kept under its early name while it may be playing (the name it plays
  by), and renamed to its hash out of a match once nothing uses it (`PromoteTick`). Either name
  finds it (`LocalHex`, `SameSong`).
- **Opening song still arriving.** The opening song is fetched before anything else the decider
  is not playing now, as a song to play, so a provisional .pac is on the shelf early. When the
  match loads, if enough of it is here from its start (`OpenerBufferNeeded`: a second, the link's
  jitter, and what the quiet versus screen and first 3 s of the match will be short of), the
  match loader loads that file in place of the game's song on the same frame as the decider's
  game loads its own (`PeekFollowOpener` / `FollowOpener`), and the rest is written into the
  match song's file slot (0x3F) as it comes: `MusicManager::AdoptLoadedOpener` notes that buffer
  for `WritePlaying`, and nothing is written until one block the file had is seen in it
  (`PlayingHolds`). Too little here: the game's song plays, and the decider's is joined in time
  where the decider is once enough has come (as before).
- **Underruns.** Playback that reaches a stretch not here yet plays silent there and keeps its
  time; the sender is asked from a round trip past playback, so the sound comes back in sync as
  soon as the link catches up. Pausing would put the listener behind the decider, and swapping to
  the game's song and back is worse than a moment of silence. Logged (`ran out of what is here`,
  `sound again at`), and counted in the `all of ... here` line.
- **Unchanged.** Match bandwidth (the quiet phases, the match rate and its back-off), what plays
  on the game thread (no file I/O or decoding added there), songs already made (read from the
  out cache: no early name), requests (the asker still makes the song before asking).
- **TestLink.** `share.unready <cd key>` forgets this side's made copy of a song (a first share
  again); the link is throttled with `link.set <latency ms> <KB/s>`.

## Files, upgrading and downgrading (2026-12-15, tested with TestLink copies and the v8.9.3 release DLL)

### Jukebox files (`.bbcfim-jukebox`)

- Scopes: the whole Jukebox (every song of the user's, used or not), replacements, one playlist
  (right-click it), one folder (right-click its title), one CD (the CD card's export button or its
  menu: a song with its picture, name and volume; a game song with what replaces it, its picture
  and name). Every file carries pictures (with their framing), renamed CDs and song volumes.
- Size: songs are written once even when the library holds the same file under two names; the
  mod's own Rebellion III file is never shipped (it is `ost:RebellionIII` everywhere); mp3, wav
  and the manifest get the strongest deflate, formats compressed already (flac, m4a, ogg, png,
  jpg) are stored. Kam's whole Jukebox: 529 MB -> 427 MB. Lossy re-encoding was not done.
- Import adds: songs land in the custom folder (an identical file already there is reused),
  replacements take over the game songs they name, playlists are added (a whole Jukebox's
  ready-made playlists go over the receiver's own), a folder of the same name is merged.
- Import (2026-12-18) is a window, not a blind merge. Kam: importing the same playlist twice
  doubled his CDs (his songs were `file:` CDs kept in a music pack; the import unpacked them into
  the custom folder as new `song:` CDs, and the playlist was added again). Now:
  1. **Read first.** The manifest, and a fingerprint of every song in the file: the first 16
     bytes of the SHA-256 of the file's bytes, the identity music sharing uses for "a listener has
     this song already" (`SharedMusic/prints.txt`). The user's songs of the same size are
     fingerprinted too (a different size cannot be the same file). A match is reused, whatever
     its name and wherever it is kept; it is never copied again.
  2. **Choose.** What the file holds and what each item meets: a playlist of the same name or
     with the same CDs, a replacement for the same game song, a folder of the same name. Per item,
     or for all of them: skip / replace mine / keep both (a number after the name) / merge (what
     it has that mine does not). Identical items default to skip. Two modes: *add to mine*, and
     *replace mine* (playlists, replacements and folders cleared first; songs and the ready-made
     playlists stay), with a warning. "Make <playlist> play every match" when the file has one;
     "use their names, pictures and volumes for CDs I have" (off in add mode). Songs can be
     unticked. A **preview** shows the Jukebox after it (songs before/after, playlists,
     replacements, folders, what is new / replaced / merged); the preview and the import run the
     same code (`Simulate`), so it is what happens.
  3. **Apply.** `jukebox.ini` is copied to `BBCF_IM\JukeboxBackups\jukebox_<time>.ini` first
     (newest 10 kept, a `.txt` beside it says why and lists the songs the import added). New songs
     are unpacked under new names only (never over a file: the old "same size = same file" reuse
     is gone), pictures through the content-named JukeboxArt store, so a picture imported twice is
     one file. Progress: the file being unpacked, n of total, MB.
  4. **Summary**: songs added / reused / left out, items added / replaced / merged / kept both /
     skipped / unchanged, names-pictures-volumes changed, failures with the reason, conversions
     still running, and "Undo this import" (restores the backup, deletes the songs it brought).
  - Importing the same file again changes nothing (everything matches: "Nothing would change").
  - Replacements were never doubled (one row per game song); what doubled was the CD they pointed at.
  - Import > Restore a backup lists the backups; a restore first backs up what is there.
  - Old 8.x files (`.bbcfim-music`, `.bbcfim-playlist`) still import straight away, as before.

### Upgrading from 8.x

- No `jukebox.ini`: made once from the old settings (`Migrate`). Replacements become rows (songs
  outside the custom folder become `file:` CDs, game-file sources `ost:` CDs whichever slash the
  path used); replacements switched off in 8.x are left out (the Jukebox has no "off"; the
  original kept playing there too). The old ticks become "Every match" when rotation was on.
  Song volumes, gains, converted caches (`c#####_*.pac`) and settings are kept as they are.
- Old files open in the Jukebox's Import: `.bbcfim-music` (replacement pack) adds its
  replacements; `.bbcfim-playlist` (old playlist) becomes a new playlist of what it ticked and
  adds its replacements. Neither touches the user's playlists, other replacements or settings.

### Downgrading to 8.x (and coming back)

| What | In 8.9.3 | Back in 9.0 |
|---|---|---|
| Replacements | play (it reads the same `bgm_replacements.ini`; caches are compatible) | kept |
| Random / shuffled replacements | the last pick plays, fixed | random again |
| "Every match" | 8.9.3's rotation plays the same songs (9.0 keeps the old ticks in step) | kept |
| Playlists for one song, folders, pictures, names, shared songs, sharing | not there (`jukebox.ini` etc. are left alone) | all back |
| Rebellion III in place of Rebellion II | not known: plays Rebellion II, and dropped from the ini if 8.9.3 saves it | put back |
| Replacements changed in 8.9.3 | - | taken in: added ones become rows, removed ones stay removed (`[Jukebox]` stamp in `bgm_replacements.ini`, which 8.9.3's save drops) |
| `.bbcfim-jukebox` files | cannot be opened | - |

## Listening party (2026-12-15, after the first online test with Heythan)

- **Owner and listeners.** The decider owns the party; everyone else listens along. Playing
  something while listening along asks: "Play it just for me" (stops listening along) or "Ask
  <owner> to play it" (a DJ: "Play it for everyone"). The CD shows *Requested* until the owner
  answers, then *Up next* / *Playing it* / *Passed* for a few seconds.
- **Requests stream from who asked.** The owner's answer goes to everyone with the asker as the
  song's source: the owner and every listener fetch it from the asker at once (each sender serves
  its receivers a piece at a time), play it as it arrives, and start it together. The owner
  playing its own copy of the same song still announces the asker's (theirs is ready to send).
- **Several requests at once**, newest first: Play now, Play next (once, after the song playing
  now, then the queue goes on; menus with the Jukebox playing), No, Block; "No to all".
- **Roles.** Listener (default) or DJ, set by the owner for when they own the party, kept in
  MusicSharing.ini (`[Roles] Dj=<id>|<name>`), listed for players not in the room too. A DJ's
  request is accepted on arrival. The owner tells each player their role in its Hello.
- **Toast.** Requests and answers over the game, under the round timer; shrinks to a pill after
  10 s untouched, a new request opens it; the cursor shows only while the mouse is used on it.
  Hidden while the Jukebox is open.
- **Listening party window** (the Jukebox bar's Party button): the room (P1 / P2 / spectating,
  owner, listening or not, Steam pictures), roles, DJs not here, blocked players with a search
  (a clipped list: thousands are fine). The same panel is the "Shared with you" shelf's.
- **Own copies.** Songs carry the fingerprint of the file they were made from (SHA-256, first
  16 bytes); a listener with the same file plays its own. Fingerprints are made by one
  background worker and kept in `SharedMusic/prints.txt`.
- **Pause** is shared: the owner's pause is a flag in its "now"; listeners pause and go on with it.
  A listener's own pause keeps it in the party (2026-12-29): it stays paused, nothing pulls it
  back meanwhile, and unpausing joins the owner where the owner is now (`paused here` /
  `unpaused: back in sync`). Pausing never asks.
- **Leaving the party asks first** (Kam 2026-12-29: "every action that means leaving a party has
  that warning"). One question for all of it (`src/Overlay/Window/PartyLeavePrompt.*`, drawn over
  everything, Jukebox open or not): playing a CD or a playlist ("Play it just for me" / "Ask
  <owner> to play it" / Cancel), Next ("Skip it just for me" / Cancel), Stop ("Stop it just for
  me" / Cancel). The owner and anyone not listening along are never asked. The Next hotkey in a
  match, with no overlay window using the mouse, does not open it (a modal mid-fight needs the
  mouse, and muting the game's input for it would freeze the player online): the toast says
  "Press F11 again to leave <owner>'s listening party and skip this song", and a second press
  within 3 s does it. Out of a match the question mutes the game's input (its Esc must not back
  out of the menus); in a match (a button click there) the fight goes on under it.
- **Leaving lasts** until "Listen along" (or the room ends): `MusicShare::LeaveParty` sets the
  override and a left-by-choice flag. A match start no longer brings the listener back (no
  opener, no opener file, no scene or astral songs of the owner's), the owner's next song is not
  followed, and the Jukebox says "You left <owner>'s listening party (they play ...)" with the
  Listen along button; the toast says it once. Before 12-29 nothing left on purpose: the
  override was guessed per frame from `NoteOwnChoice`, which the F11 hotkey never called, so a
  listener's Next skipped the song and was pulled back ~3 s later; every match start cleared it.
  The guess stays as a fallback for other paths.
- **Next after leaving** (menus) plays this side's own music, never the owner's upcoming songs
  (the player may still hold the owner's plan): its own playlist playing, else its "Every match"
  playlist, else the screen's own song. In a match Next is the listener's own rotation.
  `JukeboxLibrary::Next` is the one Next (hotkey, Now playing button, `jukebox.next`).
- Protocol version 5 (older 9.0 test builds do not talk to it).

## CD pictures (2026-12-17; a layer editor since 2026-12-18, `src/Audio/CdArt.*`, `src/Overlay/Window/JukeboxCdComposer.*`)

Kam 12-18: "make this feel like an actual image editor that is easy to use... orderable layers...
the frame should not be something negotiable, it is always there for every cd". A CD's picture is
the game's music-menu panel (512x256, the parts from `data/ETC/char_select_simg.pac > fhd_ads.pac`)
in one of two modes, picked at the top of the editor:

- **Vanilla CD**: it looks like one of the game's CDs, as it is. A searchable grid of every
  game CD (song title or character name); one tile per look.
- **Custom**: any number of layers, bottom to top, and the game's frame (`chara_bgm_waku`) always
  drawn over them. The frame is not a layer and cannot be turned off, so every CD belongs with
  the others; a design saved with the frame off (12-17 composer) shows it now.

| Layer type | Draws | Its options |
|---|---|---|
| Solid colour | one colour over everything | colour |
| Gradient | linear (along its box's width) or radial (from its centre to the box's edge), 2-16 stops | stops (colour with see-through, position), add / remove / reverse |
| Crest | a character's emblem, placed like the character CDs (1024x1024 at 0.45) | character, colour (white = its own) |
| VS mark | `chara_bgm_vs` | colour |
| Custom image | a file of the user's (PNG see-through kept), covering the panel at 100% | another image, a colour mixed in |
| Game CD picture | any game CD's whole picture | which CD (the same searchable picker), colour |
| Disc | `chara_bgm_base`, the engraved half-moon | colour, or "a character's colour" (the game's per-character tint) |

Every layer: name (automatic until typed), shown / hidden (the eye), locked (not movable on the
canvas), opacity, "Inside the disc" (clipped to `mask_blazon2`; a game CD to the disc's outline,
so its own rim stays), and a place: position, width / height (negative = flipped), turn, slant.

- **The editor.** Left: the canvas (zoom: Fit, 100%, - / +, Ctrl + wheel) and the picture at the
  shelf / Now playing / small sizes. Right: the layer list (top = in front; eye, type picture,
  name, lock; drag a row to reorder, or the arrows; Add layer asks the kind first; Duplicate;
  Delete) and the selected layer's options. The selected layer gets a transform box on the
  canvas: drag inside = move (Shift: straight), corners / sides = resize (Shift keeps the
  proportions, Alt from the centre), the round handle = turn (Shift: 15 degree steps), Ctrl + top
  or bottom side = slant; clicking another layer's box selects it. Arrow keys nudge (Shift: 10
  px), Delete, Ctrl+J duplicates, Ctrl+Z / Ctrl+Y (Ctrl+Shift+Z) undo / redo every change (a
  drag is one step, 200 kept). "Start from...": the game's CD, like a character CD (Rebellion
  III's recipe), plain disc, empty. Switching an empty Custom on starts it as a Game CD layer of
  the CD it looked like.
- **Confirmations.** Save asks "Change this CD's picture?" (now / after side by side) when it
  changes anything; "Use the game's picture" asks in the editor and in the CD's menu.
- **Export the CD's current image...** in the CD's menu: a PNG (512x256 as composed; a shared
  song's 256x128) through a save dialog, composed and written off the game's thread.
- **One composer for every place.** `CdArt::Compose` makes the picture on a background thread
  (cached by the design's text) and every place draws that same 256x128 picture: the shelf, the
  CD card, Now playing (`JukeboxUi::DrawCdArt` -> `JukeboxLibrary::DrawArt`). Images are decoded
  once (GDI+, at most 2048 a side, with halvings so a big picture shown small is not grainy;
  ~128 MB kept). The editor's preview has a thread of its own (the newest draft wins, at most 30
  a second) and keeps the layers under and over the one being edited composed, so dragging a
  layer composes that layer only, however many there are.
- **Saved** in `jukebox.ini [Pictures]` as `Art=<cd>|v=2;mode=0;n=<count>;<i>.t=img;<i>.x=..;...`
  (`CdArt::Design::Serialize`; per layer only what differs from its defaults; unknown keys are
  skipped). Version 1 texts (12-17: `disc=..;bg=..;bimg=..;front=..`) load as the same layers
  (disc, colour, background, crest, front picture, VS); one that is only a game CD becomes that
  Vanilla CD. Images are copied into `BBCF_IM\JukeboxArt` (named by content, 64 MB cap). A
  `Picture=<cd>|<image>|zoom|x|y` line is still written for the topmost image so builds before
  9.0 show something close; a CD with only `Picture=` (older files) becomes "disc + that image".
- **Jukebox files** carry `[Art]` with every image of every layer (each file once, named by its
  place in the file) next to the old `[Pictures]`; importing an old file uses `[Pictures]`.
- **Sharing** never sends the layers or their images: a shared song carries one flat 256x128
  picture (`CdArt::ComposeShare`), since blob version 2 as a JPEG of its colours plus its
  see-through mask deflated (`CdArt::EncodeShare`, the quality steps down until it fits 24 KB;
  before: 131072 bytes of raw pixels). The receiver decodes it once into `<id>.art` (raw, what is
  drawn) and keeps the bytes as they came in `<id>.artz` (to pass the song on with the same
  hash). Music sharing's message version is 7: builds before it do not talk to it.
  Measured 12-18 (`jukebox.shareart`, dev build): 1 layer (a 4000x3000 JPEG) 9905 bytes, 50
  layers with 34 large images 10476 bytes, a 7-layer CD 14240 bytes, mean error ~2.4/255;
  `share.selftest` stored it and passed it on byte for byte (9 of 9 damaged copies refused).
- **Speed** (dev build, on a PC at 100% CPU from other work): the editor's own frame ~3 ms with
  150 layers (layer list clipped); moving one layer of 150 recomposes only it (75-130 ms in the
  dev build); a full 150-layer compose 2-12 s there (images decoded and halved once).
- Not done: the game's own character select music panel still shows the game's picture (the
  mod's pictures are on the Jukebox's own CDs, and in pick mode on character select). No true
  perspective warp (move / scale / turn / slant only).
- Test commands (dev builds): `jukebox.compose <cd>`, `jukebox.composeset <design>`,
  `jukebox.composeimg <path>`, `jukebox.composemode custom|vanilla`, `jukebox.composevanilla <song
  id>`, `jukebox.composesearch <text>`, `jukebox.layeradd <solid|gradient|crest|vs|image|cd|disc>
  [path|song id|character]`, `jukebox.layersel <i>`, `jukebox.layerset <k=v;...>`,
  `jukebox.layerdrag <move|rot|skewn|skews|n|s|e|w|ne|nw|se|sw> x0 y0 x1 y1 [shift] [alt]` (panel
  pixels, through the mouse's code), `jukebox.layerorder <from> <to>`, `jukebox.layerdup`,
  `jukebox.layerdel`, `jukebox.undo`, `jukebox.redo`, `jukebox.viewzoom <z>`,
  `jukebox.composestress <n> [image]`, `jukebox.composeperf`, `jukebox.composesave`,
  `jukebox.composecancel`, `jukebox.confirm yes|no`, `jukebox.usegame <cd>`, `jukebox.exportart
  <cd>|<path.png>`, `jukebox.shareart <cd>` (logs the bytes a shared song's picture costs),
  `jukebox.art <cd>|<design>` (empty design = the game's picture).

## "Every match" is a mark, not a playlist (2026-12-18)

Any playlist can be the one that plays every match (the rotation): right-click it > Play every
match, or the button in its "Plays in place of" box. One at a time; none = the game picks.
Saved as `EveryMatch=1` in its `[PlaylistN]` (`[Jukebox] Layout=2`). An older `jukebox.ini`
(layout 1: playlist 0 was always "Every match"): with CDs in it, it stays as an ordinary playlist
called "Every match", marked, so the same songs keep playing; empty, it is removed. Jukebox files
mark their every-match playlist the same way; a file from before carries an empty one, which an
import drops.

Playlists' right-click menu: play every match, play now, rename (a window, like the palettes'),
duplicate, export, delete (asks). Rows in a playlist select like the shelf's CDs (click, Ctrl,
Shift, Ctrl+A, Delete); a drag carries the selection, moving it within the list or copying it onto
another playlist's name. The Jukebox's remove / delete buttons are bins.

## One volume per CD, every CD (2026-12-18)

Every playable CD has one volume in dB, the game's songs (Rebellion III too) as well as the
user's, and it applies wherever that CD plays: as itself in menus and matches, in place of
another song, in playlists, in the Jukebox's player, and in a listening party on this side.
There is no separate replacement volume any more: a replacement entry is always made at its CD's
volume (`ApplyReplacements` makes an entry left at another value again). Only this side hears it.

- A game song's volume is baked into a copy of its `.pac` (decoded, levelled, encoded again, its
  own sound bank kept): `<its folder>/BBCFIM_Volume/<file>.pac`, the dB it was made at in
  `<file>.gain` beside it. `BgmReplacementManager::SetTrackVolume`. The table entry points at the
  copy whenever nothing else stands in for the song (`DefaultPointer`), and
  `GetActiveReplacementPlayPath` / `TrackPlayPath` answer with it, so MusicManager, JukeboxPlayer,
  the CSS resident song and music sharing all play it. Shipped files are never touched. A game
  song standing in for another is converted at the song's volume (a `.pac` source is transplanted
  as it is only at 0 dB). Rebellion III's copy is made from its own file.
- Saved with the user's songs' volumes: `music_preferences.ini [CustomTrackVolume]`,
  `ost:<name>=<dB>` (older builds keep the line when they rewrite the file). Read by
  BgmReplacementManager at its Initialize, before the game's boot, so copies are in place for
  201_charaselect.
- Migration: a game song standing in for another with a `[Gain]` on that entry (8.9.3, a pack)
  takes it as its CD volume when it has none (`AdoptGameReplacementGains`, mark
  `GameGainsAdopted` in music_preferences.ini, like `OldGainsAdopted`).
- The CD options: the volume bar on every CD with a volume (`HasVolume`), "Volume: +3.0 dB" with
  "louder / quieter than the original", Apply / Undo, double-click = 0 dB; "Volume back to 0 dB"
  in the gear menu. While the CD plays, the slider is heard at once: the game's Music category
  (0x4BFD10) turned by the difference (`JukeboxPlayer::SetMusicOffsetDb`); after Apply that stays
  until the new file is made, then the CD starts again from it where it was. Tiles show a small
  speaker with the dB when not 0; Now playing says "volume +3.0 dB".
- TestLink: `jukebox.volume <key> <dB>`, `jukebox.preview <key> <dB> [ms]`, `jukebox.volumes`,
  `ui.jbcd <key> [dB]`.
