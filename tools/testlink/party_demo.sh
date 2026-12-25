#!/bin/bash
# See both sides of a listening party on one PC, by yourself (Kam 2026-12-15).
#
#   tools/testlink/party_demo.sh            A (P1, picks the music) and B (P2, listens along)
#   tools/testlink/party_demo.sh spectator  ...plus C, spectating
#
# Each copy's window title says which one it is. They talk to each other as if they were
# online (TestLink, 40 ms each way), so everything works between them: requests, the toast,
# DJs, the Party window, sharing songs, pausing. Only A plays sound (two copies of the same
# song echo); `audiosync.exe mute "BBCF_Test\B" 0` unmutes B, 1 mutes it again.
# Needs a developer build (TestLink is compiled out of Release): the script puts the last
# Debug build (bin/Debug's zip) into the copies first. Stop them with:
#   for n in A B C; do BBCF_INSTANCE=$n "$CTL" stop; done    (CTL = the bbcfctl script, set below)
#
# Things to try:
#   - On B: double-click a CD in the Jukebox (F10) -> "Ask A to play it". On A: the toast
#     under the timer (Play now / Play next / No), or the request in A's Jukebox.
#   - On A: Jukebox -> Party -> make B a DJ; B's picks then play on both at once.
#   - On A: pause in the Jukebox; B pauses too.
#   - A song only one copy has: put an mp3 in BBCF_Test\B\data\Sound\BGM\custom (B's alone).
set -e
cd "$(dirname "$0")/../.."
REPO=$(pwd)
CTL=${BBCFCTL:-/mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl}
AS=${AUDIOSYNC:-/mnt/d/Temp/audiosync/audiosync.exe}
COPIES="A B"; [ "$1" = "spectator" ] && COPIES="A B C"
ZIP=$(ls -t bin/Debug/BBCF.IM.win-x86.*.zip 2>/dev/null | head -1)
[ -n "$ZIP" ] || { echo "No Debug build: build Debug|Win32 first."; exit 1; }
TMP=$(mktemp -d)
unzip -q -o "$ZIP" -d "$TMP"
DLL=$(find "$TMP" -name dinput8.dll | head -1)
for n in $COPIES; do
	( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n ./bbcfctl stop >/dev/null 2>&1 || true )
done
sleep 2
for n in $COPIES; do cp "$DLL" "/mnt/d/BBCF_Test/$n/dinput8.dll"; rm -f "/mnt/d/BBCF_Test/$n/BBCF_IM/testlink_nojoin"; done
rm -rf "$TMP"
# Only A is heard: the others are muted as soon as they have sound.
( for i in $(seq 1 900); do for n in $COPIES; do [ $n = A ] || "$AS" mute "BBCF_Test\\$n" 1 >/dev/null 2>&1; done; sleep 0.2; done ) &
MUTER=$!
for n in $COPIES; do
	( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n timeout 240 ./bbcfctl run boot-quiet -boot 1 -nofocus -keep 2>&1 | tail -1 )
done
for n in $COPIES; do [ $n = A ] || "$AS" mute "BBCF_Test\\$n" 1 >/dev/null 2>&1; done
kill $MUTER 2>/dev/null || true
echo "Up: $COPIES (window titles say which is which). A is heard; the others are muted."
