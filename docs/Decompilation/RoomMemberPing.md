# Room member ping (player rooms)

Feature request: the player room's member list should show each member's ping in ms, like the
+R room list does. An EU player in an NA-hosted room may have 120 ms to the host but 300 ms to
another member, and today nobody can see that.

Research only (2026-11-12): nothing here is implemented or tested in-game. Build 11073075,
base 0x400000. Builds on [Lobby_B](Lobby_B_NetworkTask.md), [Lobby_C](Lobby_C_NetworkServer.md)
and [Lobby_F](Lobby_F_MatchmakingUI.md) ("Connection (Delay) badges").

## Ledger

| VA | Name | Size | Level | Notes |
|---|---|---|---|---|
| 0x00524DF0 | CPlayerRoomMember_Draw | 2926 | L2 | Slot 2, fastcall(this = 0x011A3AD0). Returns at once if this+4 == 0 (the list is not shown). Panel "Member  List" at (this+0x4B0, this+0x4B4) plus the slide-in animation (+0xB5C/+0xB60). 8 rows, 40 px apart (`add ebx,28h; cmp ebx,140h`). Row i is drawn only if this+0xB28+i*4 != 0; **row i is room member slot i**. Per row: the name with Text_DrawTempB (call at 0x00525385, x = panelX-186), then the `net_col_<A..G>.hip` square from RoomMember_GetNetColor(i) at x-32. **No connection badge and no RTT anywhere in this window.** Then the per-member submenu (`NM_ViewIDCard`, `NM_AddGoodPlayerList`, `NM_AddBadPlayerList`, `NM_Kick`) when +0xB48 == 1. |
| 0x00525D30 | CPlayerRoomMember_Open | 244 | L2 | fastcall(this). Resets submenu state, +0xB5C = 10 (slide-in), +0xB4C = 3 or 4 submenu items (4 = with Kick, FUN_0070E310). For slot i in 0..7: +0xB28+i*4 = RoomMember_IsOccupied(i); the local member's slot goes to +0xB54; copies the member's name into the row object this+0x4D8+i*0xCA (text at +8 of it). Callers: the five room controllers 0x00713390, 0x00713B60, 0x007157D0, 0x00716BF0, 0x00717460. |
| 0x005259E0 | CPlayerRoomMember_Get | 108 | L2 | Function-static singleton at **0x011A3AD0** (guard DAT_011A4634 bit 0, ctor 0x00523B40, vtable 0x0094C928). |
| 0x00525BD0 | CPlayerRoomMember_SetLayout | 121 | L1 | thiscall on the singleton. 0x00713390 calls it with (1, 980.0, 280.0, 305, 228, 1.0, 1.0, 1.0, 1.0, 0xCA) right before Open: centre x 980 (+0x4B0), y 280 (+0x4B4), w 305 (+0x4B8), h 228 (+0x4BC), title "Room Member". Panel drawn 405 x 408 (w+100, h+180), so it spans about x 778..1182. |
| 0x00713390 | PlayerRoom_Controller_713390 | 1999 | L1 | One of the room controllers. Menu action **0x0E** (`Input_ActionJustPressedForId(-100, 0xE)`) opens the member list (SetLayout, Open). Which keyboard key maps to action 0x0E ("U" per players) is not checked here. |
| 0x00655160 | Text_DrawTempB | 126 | L2 | cdecl, 12 args, caller cleans: (float x, float y, float z, int layer, const char* text, uint32 argb, 0, 0, 1, float sx, float sy, 0). Same shape as Text_DrawTemp 0x00655060; builds a temp text object (0x00407EA0) and draws it via 0x00654E70. |
| 0x0069D2D0 | Obj_PtrPlus8 | 4 | L2 | `lea eax,[ecx+8]; ret`. Takes no stack args (plain ret), so the 7 values pushed before it at 0x0052531F..0x00525345 are arguments 6..12 of the following Text_DrawTempB call, not its own. Here ECX = row object, so EAX = the row's name text. |
| 0x0070CC90 | Lobby_GetMemberDelayTier | 73 | L2 | cdecl(int slot). If slot is occupied (member+2 == 2): Net_RttToDelayTier((short)member+0x56), else 0. **member+0x56 is that member's own RTT to the host**, see Room_ClientSendStatus. Only caller Lobby_DrawMemberPlate. |
| 0x0070CE70 | RoomMember_GetNetColor | 75 | L2 | cdecl(int slot) -> member+0x5A clamped to 7 (index into def/A..G.hip), 0 if free. |
| 0x0070E080 | RoomMember_IsOccupied | 54 | L2 | cdecl(int slot) -> member+2 == 2. |
| 0x0070E160 | RoomMember_IsHost | 53 | L2 | cdecl(int slot) -> member+0x2E bit 0 (the host flag; the plate draws the crown icon 0x76 for it instead of a badge). |
| 0x0070D2B0 | RoomMember_GetSteamId | 100 | L2 | cdecl(out*, int slot) -> out = {member+4 (SteamID64), valid byte at out+8}. |
| 0x00727790 | Lobby_DrawMemberPlate | 3909 | L2 (badge part) | The name plate over each avatar in the player room (member slot at this+0x13DC). If RoomMember_IsHost: Icon_Draw(0x76 crown) at plate x+80. Else if Lobby_GetMemberDelayTier != -1: Icon_Draw(0x30 + tier). So **the plates already show, for every guest, that guest's RTT to the host**. ConnectionBadgeMs's "LobbyPlate" site already turns these into "NNNms" when ConnectionBadgeShowsMs is on. |
| 0x0049E820 | Room_ClientSendStatus | 595 | L2 | fastcall(netMgr). Guest only (the host runs Room_HostBroadcast instead), about once per second (client keepalive raises 0x40000000 every 60 frames). Increments own member+0x4C (detail sequence), then **own member+0x56 = netServer vt+0x9C (Server_GetHostRtt, reArm = not in a match)**. Sends msg 1 (`0x0001002C`: 4-byte flags + the 9-dword detail block member+0x4C..+0x6F) unreliably to the host member's address (+0x78), and, while in a match, to every member in the same match. |
| 0x004A0400 | Room_ApplyMemberDetail | 500 | L2 | stdcall(detail[8][9], flag) ret 8. For each slot except mine: copies the 9-dword detail block (member+0x4C..+0x6F, which holds +0x56) when the incoming sequence (+0x4C) is >= the stored one. Called by Msg1_MemberStatus (host, one member) and Msg2_RoomSnapshot (guests, all 8). |
| 0x0049DFF0 | Room_HostBroadcast | 653 | L2 (detail part) | The msg 2 snapshot carries, per slot: member+4..+0x2B (10 dwords), +0x2C..+0x4B (8 dwords) and the detail block +0x4C..+0x6F (9 dwords). So every guest's self-reported RTT-to-host reaches every member. |
| 0x0046E790 | Server_GetHostRtt | 137 | L2 | (already in Lobby_C.) netServer+0x25D8 = QoS RTT to the host (-1 unknown); reArm re-adds the host row after its 5 samples, so it keeps re-measuring. |
| 0x0046F5A0 | Server_OnPing | 62 | L2 | (already in Lobby_C.) Replies to 0x38 only while host state (+0x25DD) == 3. **A guest never answers the game's QoS ping**, so the game cannot measure a guest-to-guest RTT, and neither can the mod through 0x38. |
| 0x0046EFB0 | Server_OnJoinRequest | 1390 | L2 | (already in Lobby_C.) The very first check: host state != 3 -> send 0x34 reject reason 1 to the sender and return, before any member lookup. That makes it the one request a vanilla guest answers immediately (see "Vanilla peers"). |

Room member fields used (room = roomMgr 0x00CAD0C0 + 0x22D10, member i = room + 0x48 + i*0x98, the
mod's `RoomMemberEntry`): +2 state (2 = occupied), +4 SteamID, +0x2C flags (0x1000 in match,
bit1 seated, bit0 side), +0x2E bit0 host, +0x30 matchId, +0x4C detail sequence, +0x50 detail flags,
**+0x56 s16 RTT to host in ms (-1 / 0xFFFF unknown; RoomMember_Clear 0x00499C50 sets 0xFFFF)**,
+0x5A net colour, +0x70 frames since the last packet (keepalive), +0x78 P2P address {id64, port 1000}.

## What exists

1. **The member list window has no ping.** CPlayerRoomMember_Draw draws name + net colour per row
   and nothing else (no Net_RttToDelayTier, no Icon_Draw in it).
2. **The game keeps exactly one kind of member RTT: each member's RTT to the host.** Kam's belief is
   right, with one useful addition: it is kept *for every member*, not just for me.
   - A guest measures its own RTT to the host with the QoS listener (Server_GetHostRtt, 5 pings,
     mean of the 4 lowest), writes it into its own member+0x56 and sends it to the host in msg 1
     about once a second.
   - The host copies it into that member's entry and broadcasts it in every msg 2 snapshot.
   - So every member's table holds, for every guest, "that guest's ms to the host". The host's own
     +0x56 stays unknown (it never runs Room_ClientSendStatus); the plate shows a crown for it.
   - The in-room avatar plates (Lobby_DrawMemberPlate) already display exactly this, as a badge.
3. **Nothing measures guest-to-guest.** The only RTT primitive is QoS ping 0x38 / pong 0x39 and only
   hosts answer it. There is no per-member QoS table for room members; the 20-row listener is used
   for search results and for the single host row.
4. **Guests are P2P-connected to each other, not only to the host.** Room_ApplySnapshot calls
   Server_UpdateMemberAddrs (0x0046ECB0), which gives every other member a P2P address
   `{SteamID, 1000}`. Guests send chat (0x3A) to every member, status (msg 1) directly to their match
   partners, and GGPO runs directly between the two players (channel 3). Sessions use the old
   ISteamNetworking API and open lazily on the first SendP2PPacket; the game accepts every session
   request (0x0046F650). So a guest-to-guest Steam P2P session is either already open or opens on
   the first packet, and it is the same session a match between those two would use.
5. **QoS exchange on join** (Lobby_C): after 0x35 the joiner clears the QoS table and adds one row,
   the host. QoS_PumpPings sends ping k (`0x00380010` + u64 µs timestamp) only after pong k-1;
   after 5 the row is done. Server_GetHostRtt re-arms it, so the host RTT refreshes continuously.
   The mod's LobbyFixes re-sends a ping unanswered for 1 s (the "QoS re-send").
6. **Frame quantisation.** Channel 0 is drained once per frame on the main thread
   (CNetworker_Update 0x0041D0E0 -> NetMgr_FrameUpdate 0x0049AEA0). Any request/answer over channel
   0 therefore includes 0..1 frame of queueing on each side (mean about +17 ms total). The game's
   own QoS numbers (+R list, host RTT) carry the same bias, so a mod measurement over channel 0 is
   directly comparable with what players already see.

## Steam interfaces available

- Game: ISteamNetworking (old P2P API: SendP2PPacket, IsP2PPacketAvailable/ReadP2PPacket,
  GetP2PSessionState), wrapped by `src/SteamApiWrapper/SteamNetworkingWrapper.cpp`.
  `P2PSessionState_t` has active/connecting/error/relay/queue/remote IP, but **no RTT**.
- Mod: `SteamNetworkingUtils004` through `SteamClient017::GetISteamGenericInterface`
  (`src/Game/PerformanceMonitor.cpp`): relay pings, ping locations,
  EstimatePingTimeFromLocalHost. Estimating a member's ping that way needs *their* ping location,
  which a vanilla client never publishes, and PerformanceMonitor's privacy rule only allows the
  location exchange with the opponent on a direct session. Not useful for vanilla, unnecessary for
  mod peers (they can be measured directly).
- ISteamNetworkingSockets / ISteamNetworkingMessages would give Steam's own connection ping, but
  both sides must accept a session on that API: vanilla never will, and for mod peers it measures a
  different transport (possibly a different relay route) from the ISteamNetworking session the
  match actually uses. Not recommended.
- No third-party server is involved in anything below (Steam P2P only).

## Recommended design

### What each row shows

| Viewer | Row | Value | Source | Needs |
|---|---|---|---|---|
| host | any guest | their RTT to me | member+0x56 (their own QoS measurement of me) | nothing new, vanilla data, works for vanilla guests |
| guest | the host | my RTT to the host | netServer(0x00A62730)+0x25D8, or my own member+0x56 | nothing new |
| guest | another guest, mod | my RTT to them | mod ping/pong (below) | both run a build with the new cap bit |
| guest | another guest, vanilla | my RTT to them | optional join-request probe (below), else fall back | probe: mod on my side only |
| guest | another guest, no measurement | "~NNN host" greyed (their RTT to the host) or "?" | member+0x56 | nothing |
| anyone | myself | blank, or my RTT to the host | | |

The host-side numbers are the same QoS method as +R's, so they match what players already know.

### Mod peers: ping/pong over the existing channel-0 mod packets

- Append `PacketType_RoomPing` and `PacketType_RoomPong` to `PacketType` (`src/Network/Packet.h`) and a
  cap bit `kModCap_RoomPing = 1 << 2` in ModVersionInfo. Send only to IMPlayers whose
  acknowledge advertised the bit, so no older build ever receives an unknown type. Vanilla peers
  never get it either: they only ever receive the announce (RoomManager::SendAnnounce), and that
  stays unchanged.
- Payload: `{ u32 seq; u64 sentUs; }` (QPC µs). The receiver answers in its packet handler
  (NetworkManager dispatch, same frame it reads it) with a pong echoing both. RTT = now - sentUs,
  matched on seq, ignored if older than 2 s.
- Cadence: one ping per mod peer per second, **only while the member list is open**
  (`*(int*)(0x011A3AD0+4) != 0`, read only after the singleton guard DAT_011A4634 bit 0 is set) or
  while the mod's own Room window (F2) is shown. At most 7 peers x 2 packets x 1 Hz, about 50 bytes
  each. Unreliable send (`SendPacketQuiet`), no logging per packet.
- Display the median of the last 5 samples; show nothing until 2 have arrived, and stop showing a
  value 5 s after the last pong.
- Optional, cheap: each pong can carry the responder's own medians for the other members, so a
  spectator or the host can see the full guest-to-guest matrix. Not needed for the request.
- Optional: mark the value when `GetP2PSessionState(peer).m_bUsingRelay` is set ("relay").

Why channel 0 and the game's drain rather than a private channel with its own polling thread:
it measures the same ISteamNetworking session the match will use, needs no new pump, and carries
the same frame bias as every RTT the game already shows. A private channel plus a 1 ms polling
thread would read about 17 ms lower than +R for the same peer, which would confuse players.

### Vanilla peers: the join-request probe (optional, riskier)

A vanilla guest answers no ping, but it answers a join request: Server_OnJoinRequest's first check
is host state != 3, and a guest is not hosting, so it immediately sends `0x34` reason 1 back to the
sender, from the same per-frame packet dispatch as the game's pong. No member lookup, no UI, no
state change on their side (Room_TouchSender only resets that sender's idle counter).

- Probe: a 0x33 packet built like Pkt33JoinRequest_Init (0x0046C6B0: header `0x00330068`, length
  0x68, type 0x33), sent on channel 0 with the usual wire prefix (u16 wire length, then the game
  packet), own SteamID at pkt+8/+0xC, flags word pkt+0x54 = **0x2000** (on a target that somehow is
  hosting, 0x2000 also ends in a reject, reason 4, without adding us).
- One probe in flight per vanilla guest, 1 Hz, only while the member list is open. RTT = time from
  send to the matching 0x34 from that SteamID within 1.5 s; no timestamp is echoed, so a late answer
  is discarded by the 1.5 s window.
- **The reply must be consumed by the mod before the game reads it, always**, in
  `SteamNetworkingWrapper::ReadP2PPacket` next to `LobbyFixes::DropIncoming`, whether or not
  LobbyFixes is enabled. If the game saw it, Server_OnPacket would set our join state to 4
  (unconditional, Lobby_C) and Server_PollJoinRoom would leave the room.
- Never probe the host (it would resend the 0x35 room snapshot, which sets our join state 3), nor any
  SteamID that owns a Steam lobby we are in, nor any mod peer. Use the host's +0x25D8 for the host row.
- Also drop any 0x35 from a probed guest (LobbyFixes already drops 0x35 from non-owners when enabled;
  make it unconditional for probed peers).

Ship it behind its own setting, default off, until it has been tested against a stock game; it is
the one part that sends a game message to vanilla clients that they never received before.

### Where to draw

**Member list window (the request): redirect the rel32 of the name draw.**

- Site: `call Text_DrawTempB` at **0x00525385** (RVA 0x00125385) in CPlayerRoomMember_Draw.
  Bytes at 0x0052537C: `D9 85 64 FE FF FF D9 1C 24 E8 D6 FD 12 00 83 C4 30`. Guard: `D9 1C 24`
  (fstp [esp]) before the E8, the rel32 resolving to 0x00655160, and `83 C4 30` after it.
- The stub has the same cdecl 12-argument signature, so no naked asm is needed: call the original
  with all arguments unchanged, then work out the row from the text pointer:
  `row = (text - (0x011A3AD0 + 0x4D8 + 8)) / 0xCA` (it must divide exactly and be in 0..7; otherwise
  draw nothing extra). Row = room member slot, so read RoomMemberEntry slot `row` through
  RoomManager::GetRoomMemberEntryByIndex.
- Draw "NNNms" with Text_DrawTemp (0x00655060) at the same y, z, layer and the same argb alpha (that
  keeps the slide-in fade), tinted by tier like ConnectionBadgeMs (TierRgb) at 0.85 scale. Starting
  x: the panel spans about 778..1182 with the name at 794, so try x = name x + 300 and adjust by eye
  from a screenshot (the scaled text is anchored at its top-left).
- Only one draw per row per frame; the row loop runs once per frame, so there is no stash timing to
  manage (unlike ConnectionBadgeMs).

**Avatar plates (already partly done):** with ConnectionBadgeShowsMs on, the LobbyPlate site already
prints each guest's ms *to the host*. For a guest, that number on another guest's plate is not "my
ping to them", which is exactly the confusion players report. Option: redirect the two calls to
Lobby_GetMemberDelayTier inside Lobby_DrawMemberPlate (the stub receives the slot) and, when a
direct measurement for that slot exists, return its tier and stash its ms; otherwise keep the
vanilla value. Display only: Lobby_GetMemberDelayTier has no other caller.

**Mod Room window (F2, `src/Overlay/Window/RoomWindow.cpp` DrawPlayers):** add a "Ping" column to
the existing member table from the same per-slot data. Cheapest place to verify the numbers before
touching the game UI.

## Risks

- The member list position is from the layout constants, not checked on screen; long names may
  reach the ms label. Verify by screenshot at 1080p and at a low resolution.
- Row-from-text-pointer assumes the singleton at 0x011A3AD0 is the only CPlayerRoomMember drawn
  through this function. The exact-division check makes any other instance draw nothing extra.
- Mod ping frame bias (+0..33 ms, mean about +17) matches the game's own numbers; it is not the
  true network RTT. Say "ping as the game measures it".
- A guest-to-guest session may not be open yet; Steam opens it on the first packet, and the first
  ping can be lost. Medians hide that.
- The vanilla probe sends a game message to vanilla peers that their game never received from the
  mod before. The mechanism is safe on paper (reject reason 1, no state change), but it touches the
  Kakuy "the mod kicks you from rooms" fear (memory: announce vs vanilla peers). Off by default.
- The probe reply handling must run with LobbyFixes off, or a probe reply would make us leave the
  room. That is the single most important line of the probe.
- A member's self-reported +0x56 is whatever their game says; a modified client could lie. It is
  display only, so this does not matter for tournament legality (no gameplay effect).

## Work estimate

- Vanilla data only (host sees everyone's true ping to it, guests see the host's ping), member list
  hook + Room window column: about half a day, testable with 2 players.
- Mod ping/pong (packet types, cap bit, per-slot sample ring, 1 Hz while open): about 1 to 1.5 days
  including the display; needs a 3-player room (host + 2 guests, ideally far apart) to verify.
- Plate override: about half a day on top.
- Vanilla probe: about 1 day plus a test against a stock game with no dinput8.dll; optional.

## Open questions

- Which keyboard key maps to menu action 0x0E (players say "U").
- The exact on-screen x where the ms label fits (screenshot needed).
- Whether the slot order of the list rows changes while the list is open (Open copies names once;
  a member leaving or joining while it is open leaves the row array stale until it is reopened).
  Reading RoomMemberEntry by slot each frame is safe either way, but the name and the ping could
  disagree for one open.
- Lobby_DrawState_745EC0 / 7486E0 read an RTT at +0x5C of some other member structure; which screen
  that is (ID card?) and whether it should also get the direct value.
- What FUN_004A77E0, called on the RTT right before the tier in Lobby_GetMemberDelayTier, does.
- Whether voice chat packets already keep guest-to-guest sessions open (would make the first ping
  arrive reliably).
