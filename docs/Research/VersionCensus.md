# Version census: how many people run which mod version

Investigation, 2026-12-18. Nothing here is built yet, apart from the first step (the recording
mod's version on every replay upload, mod 9.0 + replay server migration 013). The question:

> Have stats of who has what version and how many of them are online: "25k mod users on 8.9.3",
> a breakdown per version. Older versions reported by others count too (seen, not online). No
> cost in security or performance, and the database must stay small (Libre pays for it).

Short answer: yes. The smallest design that answers both questions costs **about 60 bytes per
person** (one row per person, overwritten) plus **under 1 MB a year** of daily totals: 3 MB at
50,000 people, less than one day of the replay table's normal growth. Details and the arithmetic
below; what Kam has to decide is at the end.

## 1. What the mod already knows

### Other players' versions: the acknowledge handshake (8.9.2+)

`src/Network/Packet.h` (`ModVersionInfo`), `src/Network/RoomManager.cpp`
(`SendAcknowledgeTo`, `ApplyModVersionInfo`, `AcceptAcknowledge`).

- Every mod sends `PacketType_IMID_Announce` (empty) to the other members of each room it joins,
  and again (up to 3 extra times) to a match opponent not yet known as a mod user. Vanilla
  clients receive the announce and ignore it.
- A mod that receives it answers with `PacketType_IMID_Acknowledge`. Since **8.9.2** the ack
  carries 32 bytes of `ModVersionInfo`: magic `IMVI`, caps bits and `MOD_VERSION` (e.g. `v9.0`).
- What each kind of peer gives away:

  | Peer | What we learn | Why |
  |---|---|---|
  | 8.9.2, 8.9.3, 9.0+ | exact version + caps | ack carries `ModVersionInfo` |
  | any mod 3.x - 8.9.1 (8.5 included) | "a mod user, older than 8.9.2", no number | it acks (same `IM_PACKET_VERSION 0x95` since 2020) but with no data |
  | vanilla | nothing (no ack) | indistinguishable from a lost announce, so only "no mod seen" |

- The version is kept per room member (`IMPlayer::modVersion`, `versionKnown`), logged as
  `[ModVersion] <name> runs <version>`, shown in the online window (PerfStatsWindow, "Older mod"
  for pre-8.9.2). It is never sent anywhere outside the P2P session.

So a 9.0+ mod can tell a server "I met SteamID X, and X runs 8.9.3 / an older mod / no mod
detected". Pre-8.9.2 versions cannot be split further (8.5 and 8.9.1 look the same).

### Replays

- The replay file is the game's own format; it holds no mod version (both players' SteamIDs and
  names, the recorder, characters, levels, header settings).
- From 9.0 the upload carries the **recording mod's version** in the `X-BBCF-IM-Version` header
  (this change; server column `replay_metadata.im_version`, table `im_version_days`, endpoint
  `/api/v2/stats/im_versions`). Only the replay the game has just recorded is ever uploaded
  (`UploadReplayToEndpoint` hook -> `UploadReplayBinary`, from the in-memory buffer), so the
  running version is the recording version. A future "upload old files" feature must not send
  the header.
- The server stores one copy per match: the second player's upload of the same match is a
  duplicate key and is dropped, with its version. A census should count the duplicate too.
- Only people who said yes to uploads send anything: 1,007 distinct uploaders in the last 30
  days of the local copy (213 a day on average, 255 at most), against 4,422 accounts that
  played in those uploaded matches (22,692 accounts in the whole database).

### Startup requests

- The updater (`src/Updater/GitHubReleaseClient.cpp`, `UpdateCoordinator::StartAsyncCheck`,
  started from `WindowManager`) calls `https://api.github.com/repos/HaiKamDesu/BBCF-Improvement-Mod/releases/latest`
  once per start. That is GitHub's server, not ours: nothing can piggyback on it, and GitHub gives
  no per-caller statistics. It does give one free number: each release asset's `download_count`
  (releases API), i.e. how many times each version's zip was downloaded, auto-updates included.
  Zero cost, zero privacy questions, but it counts downloads, not people still running it.
- The mod contacts Libre's server only to upload replays (consenting users, after a match) and
  when someone opens the replay browser / Ghost Bots (`/api/v2/...`). There is no startup
  request to it today, so anything that counts people who do not upload is a **new request**.
- The main window's "online" number is Steam's own `GetNumberOfCurrentPlayers` for BBCF (every
  player, mod or not), not mod users.

## 2. Designs

Assumed scale for the arithmetic: 25,000 and 50,000 mod users; 40% start the game on a given
day; Steam concurrency for BBCF of a few hundred to ~1,000 (the in-game counter; design for
2,000 to be safe); mod share of that unknown (that is the point of the census).

### (a) Daily self-report

Each install sends, at most once per UTC day (first start of the day), on a background thread:
`POST /census {id, version}` (~40 bytes of body, ~400 bytes on the wire with headers).

- Rate: 25k x 40% = 10,000 requests/day = 0.12/s on average, a few per second in the busiest
  minute. Negligible next to the server's current work.
- Answers "how many people per version", "daily/monthly active per version". Not "online now".
- Counts only 9.0+ (older versions do not have the code), so on its own it under-counts until
  people update.

### (b) "Online now" heartbeat

The same request repeated every N minutes while the game runs.

| interval | 500 concurrent mod users | 2,000 concurrent |
|---|---|---|
| 5 min | 1.7 req/s | 6.7 req/s |
| 15 min | 0.6 req/s | 2.2 req/s |
| 30 min | 0.3 req/s | 1.1 req/s |

A tiny Flask handler is ~2-5 ms of CPU, so even 6.7 req/s is ~3% of one core. The risk on this
box is not CPU but **workers**: gunicorn `-w 4 --timeout 30` has four synchronous workers, and a
heartbeat blocked on a slow database would take one away from uploads and the website. So the
handler must not touch the database: it puts `(id, version, now)` in a per-worker dict and a
background thread flushes it once a minute as one multi-row `INSERT ... ON DUPLICATE KEY UPDATE`
(at 2,000 concurrent and 15 min, ~130 rows per worker per flush). The request always answers 204
at once.

"Online now" = ids whose last beat is within 1.5 intervals. With 15 min that is "online in the
last ~20 minutes", good enough for "how many are on right now".

### (c) Peer reports (counts versions that cannot report themselves)

A 9.0+ mod also reports who it met: `(peer id, peer version | "older mod" | "no mod seen")`.
This is the only way to count 8.9.x, 8.5 and vanilla players, who never send anything.

- Volume if every lobby peer is reported: a room has up to 8 members, people join several
  rooms a day; 25k users x ~50 distinct peers a day = 1.25 M reports/day = 14/s, almost all of
  them about people already counted. Too much for a nice-to-have.
- Cuts that make it small: report only **match opponents** (not every room member), **once per
  peer per day** (client-side set), and only peers who are **not 9.0+** (9.0+ count themselves).
  That is a handful per user per day, falling to zero as people update. Batch them into the
  daily request of (a).
- Better still, carry them on the replay upload (see (d)): no new request at all.
- Status in the counts: "seen" (by someone else, version as reported), never "online".

### (d) Zero new requests

Everything rides on the replay upload that consenting users already send after each match:

- `X-BBCF-IM-Version`: the uploader's own version (done, 9.0).
- New, one more header: `X-BBCF-IM-Opponent-Version` = the opponent's version from the ack
  (`8.9.3`), `old` (acked without data: a pre-8.9.2 mod) or `none` (no ack: vanilla or lost).
  The opponent's SteamID is already in the replay body, so no new personal data is sent.
- Count duplicates too: the second player's upload of the same match is currently dropped
  before anything is recorded; it would still update the census row of its uploader.

What it covers: every uploader (1,007 a month locally) and every opponent of an uploader (the
4,422 accounts of the last 30 days), so the mod vs vanilla split and the old-version tail come
for free. What it misses: people who never play an uploader (offline-only, small closed
circles) and "online now" (an upload means "played a match in the last few minutes"; "matches
uploaded in the last hour, by version" is the best proxy).

## 3. Identity and privacy

- **Which id.**
  - Random install id (a GUID in `BBCF_IM\`): no personal data, but reinstalls, second PCs and
    test copies each count as a new person, and it cannot be merged with peer reports (those know
    SteamIDs, not install ids). Inflates over time.
  - **SteamID, stored only as a keyed hash**: `HMAC-SHA256(server secret, steamid64)`, first 8
    bytes. Survives reinstalls, merges self-reports, peer reports and uploads, one person = one
    row. The secret never leaves the server, so the stored value cannot be reversed by hashing
    all SteamIDs (a public salt could be: the SteamID space is small enough to brute-force).
    Collisions at 50k rows with 64 bits: ~7e-11, none. Recommended.
  - The client sends the plain SteamID64, as every replay upload already does inside its body;
    the server hashes it on arrival and never stores or logs it. (The replay server is plain
    HTTP by default; the SteamID is no more exposed than in today's uploads.)
- **What is stored**: hashed id, latest version, first and last day seen, last beat (only with
  (b)), source (self / peer). No name, no IP, no SteamID, no history of versions.
- **Retention**: overwrite in place (latest version only); delete rows not seen for 180 days
  (they are not "users" any more); the per-day totals keep the history without any id.
- **Not exposed**: the API gives only totals per version. No endpoint answers "which version
  does SteamID X run".
- **Opt-out**: the upload path (d) is covered by the existing replay-upload consent (the version
  describes the replay; the opponent's SteamID is already in the file). A new request (a)/(b)
  goes beyond that consent, so it needs its own setting (e.g. `ShareVersionStats`, default on,
  in the replay database section, described in the first-run question) and must send nothing
  when off.
- **GDPR-ish**: a hashed SteamID is pseudonymous personal data, not anonymous; so is an IP
  address while the request is handled. Defensible as legitimate interest (aggregate usage
  statistics for a free mod) if it is disclosed, minimal, retained briefly and opt-out-able, all
  of which the design above is. Peer reports describe people who never agreed to anything: keep
  them to opponents of uploaded matches (already in the public replay table), aggregate-only.
  Check that gunicorn/nginx access logs on the box do not keep IPs for the census path longer
  than needed.
- **Abuse** (fake reports inflating "25k users on 9.0"): nothing authenticates a SteamID
  (Steam's ticket check needs a publisher Web API key, which Libre does not have). Mitigations,
  cheapest first: version whitelist (`im_version.parse`: format + plausible range; unknown
  versions go to an "other" bucket); per-IP limit on the census endpoint (e.g. 20/hour); count
  a self-reported id in the headline numbers only if that SteamID also appears in at least one
  stored replay (real players play); cap how many new ids one IP can create per day. A forged
  report can then at most move one real person's version.
- **Security**: one more endpoint taking a fixed-size, fully validated body (SteamID64 as
  digits, version through the same parser as the upload header), answering 204 with no body, no
  reads of user input into SQL beyond bound parameters, rate-limited. No new client surface:
  the mod only sends, never parses an answer.

## 4. Performance

**Client.** On its own thread (like `UploadReplayBinary`), never on the game or render thread;
WinHTTP with 5 s timeouts; one try, no retries (the next day / beat tries again); fails
silently (a log line at most); nothing waits for it. Bytes: (a) ~400 B/day; (b) ~400 B per beat,
~3 KB for a 2-hour session at 15 min; (d) ~40 bytes more per upload.

**Server.** (a) 0.12 req/s average; (b) 0.6-2.2 req/s at 15 min; (d) zero new requests. Rows
written: one upsert per person per day for (a), a buffered upsert per beat for (b) (updates in
place, no growth), one upsert per upload for (d) (~3,400/day today). The per-day totals are
written once a day by a scheduled query (or lazily by the first request of the day, with
`GET_LOCK`, like `stats_cache`). Reads: totals per version = one pass over ≤50k rows (~10-30 ms),
cached for an hour; "online now" the same with a `last_beat` filter, cached for a minute. No
secondary index needed at this size (an index on `last_beat` would cost a write per beat for
nothing).

## 5. Weight

InnoDB costs per row, beyond the columns: 5-byte record header, 6-byte transaction id, 7-byte
roll pointer (18 B), plus ~1 B of null bitmap and page directory. Rows keyed by a hash arrive in
random order, so pages settle around 69% full (page splits); keyed by an increasing value
(dates, auto-increment) they fill ~94%.

**Per-person row (overwritten)**, `census_users`:

| column | type | bytes |
|---|---|---|
| id | BINARY(8), PK (HMAC of SteamID) | 8 |
| im_version | SMALLINT UNSIGNED (as migration 013; 0 = older mod, NULL = no mod seen) | 2 |
| first_day, last_day | DATE, DATE | 6 |
| last_beat | TIMESTAMP (only for (b)) | 4 |
| source | TINYINT (1 self, 2 peer, 3 upload) | 1 |
| | data | 21 |
| | + InnoDB overhead | 19 |
| | = row | 40 |
| | / 0.69 page fill | **~58 B** |

| people | size |
|---|---|
| 25,000 | 1.45 MB |
| 50,000 | 2.9 MB |
| 100,000 | 5.8 MB |

It does not grow per day: rows are overwritten, and new rows only appear for new people
(minus the 180-day prune). Without (b): 36 B -> ~52 B a row, 1.3 / 2.6 MB.

**Daily totals**, `census_days (day DATE, im_version SMALLINT, kind TINYINT, people MEDIUMINT)`:
10 B + 19 = 29 B, sequential (~31 B). Kinds: active that day (self), seen (peer/upload), online
peak. ~15 versions x 3 kinds = 45 rows/day = **1.4 KB/day, 0.5 MB/year**. An hourly online
curve (24 x 15 rows, ~30 B) would be 11 KB/day, 3.9 MB/year: keep hourly rows 90 days (1 MB),
then only the daily peak.

**Append log (one row per report), for comparison**: auto-increment PK 8 + id 8 + version 2 +
time 4 = 22 B + 19 = 41 B (~44 B sequential) + an index on id for distinct counts (~30 B) = ~74 B
per report.

| design | rows per day (25k users, 40% daily) | growth |
|---|---|---|
| (a) daily ping, append log | 10,000 | 0.74 MB/day, 22 MB/month, 270 MB/year |
| (b) 15-min beats, append log | ~90,000 | 6.7 MB/day, 200 MB/month, 2.4 GB/year |
| **per-person row + daily totals** | 0 new (updates) + 45 | **~1.5-3 MB total + 0.5 MB/year** |
| (d) on uploads, per-person row + daily totals | 0 new + 45 | same, people limited to uploaders and their opponents |

**Against today's database**: `replay_metadata` ~1.7 GB on the server (1.47 GB for 1.44 M rows
locally, ~1.07 KB a row with its indexes) and ~5 GB of replay files (~3.4 KB a file). At ~3,400
uploads a day the replay side grows ~3.6 MB/day of table + ~11.6 MB/day of files. The whole
per-person census at 50,000 people (2.9 MB) is smaller than **one day** of that growth, and the
totals add half a megabyte a year. An append log is the only design that would show on Libre's
bill (2.4 GB/year with heartbeats: more than the replay table itself), so: never store one row
per report.

## 6. Recommendation

1. **Now, zero new requests (d)** - the cheapest real answer:
   - done: `X-BBCF-IM-Version` on uploads (9.0);
   - add `X-BBCF-IM-Opponent-Version` (opponent's ack version / `old` / `none`);
   - server: `census_users` (58 B/person) + `census_days` (0.5 MB/year), updated by every upload
     including duplicates; `/api/v2/stats/versions` gives people per version seen in the last
     7/30/90 days, split self-reported vs seen-as-opponent, and the mod vs vanilla share among
     opponents.
   - Weight at today's scale (~5k accounts in 30 days, ~23k ever): **~1.3 MB**, plus 0.5 MB/year.
2. **Later, only if Kam wants people who never upload and "online now"**: (a) + (b) as one
   request to the same table: one beat at start and every 15 minutes while the game runs,
   buffered server-side, behind its own setting. 0.6-2.2 req/s, no growth beyond the 58 B/person.
3. **Free side number**: GitHub's `download_count` per release asset (downloads per version,
   auto-updates included), readable any time from the releases API.

### What Kam must decide

- Is counting **only uploaders and their opponents** (step 1, no new request, covered by the
  existing upload consent) enough, or does he want **every install** (step 2, a new request)?
- If step 2: default **on or off**, and a **separate setting** (recommended) or tied to
  `UploadReplayData`; and whether "online now" is worth a beat every 15 minutes (vs once a day,
  which gives daily actives only).
- Whether to count **vanilla** opponents at all (mod share of the player base) or only mod users.
- **Identity**: keyed hash of SteamID (recommended: one person = one row, merges with peer
  reports) vs a random install id (no SteamID involved, but inflates with reinstalls and can't
  merge with peer reports).
- **Retention**: 180 days for per-person rows (suggested), forever for the per-day totals.
- Libre's side: he runs the server, so he must agree to the new table(s), the hashing secret in
  `credentials/`, and (for step 2) the endpoint and its rate limit.
