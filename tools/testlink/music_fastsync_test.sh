#!/usr/bin/env bash
# Fast music sync, measured (2026-12-22): how long a listener (B) waits for the first sound of a
# song the decider (A) plays and B does not have, over a given link, and how far apart both then
# play it (audiosync). Both copies must be running (tools/testlink/boot_quiet.sh A B).
#
#   music_fastsync_test.sh start <rateKBps> <latencyMs> <cd key> [record s=30]
#       A plays the song; B (listening along, in the room) is waited for: both start together.
#   music_fastsync_test.sh join  <rateKBps> <latencyMs> <cd key> [join after s=20] [record s=30]
#       B is not listening while A plays; after N s B starts listening and joins where A is.
#   music_fastsync_test.sh match <rateKBps> <latencyMs> "<key>|<key>" [record s=40]
#       both teleported into a versus match; A's playlist through the match rotation; B joins
#       each song at A's position at the in-match rate (watch "match send rate" on A).
#
# rateKBps 0 = unlimited. The link is set live on both copies (TestLink "link.set"), B's received
# songs are forgotten first (share.forget), and the lines that tell the story are printed:
#   B: fetching / asking for it from / playable from / playing ... while it arrives /
#      first sound of ... (the number to judge) / all of ... here
#   A: ready here / ... is ready for ... / starting ... / match send rate to ...
set -u
mode=$1; rate=$2; lat=$3; key=$4
root=/mnt/d/BBCF_Test
AS=${AUDIOSYNC:-/mnt/d/Temp/audiosync/audiosync.exe}
CTL=${BBCFCTL:-/mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl}
cmd(){ local C=$root/$1/BBCF_IM/testlink_cmd.txt; for i in $(seq 1 50); do [ -f $C ] || break; sleep 0.1; done; printf '%s\n' "$2" > $C.tmp && mv $C.tmp $C; sleep 0.4; }
mark(){ for n in A B; do wc -l < $root/$n/BBCF_IM/DEBUG.txt > /tmp/fastsync_mark_$n; done; }
since(){ tail -n +$(( $(cat /tmp/fastsync_mark_$1) + 1 )) $root/$1/BBCF_IM/DEBUG.txt | grep -a "$2" | cut -c12-230; }

cmd A "link.set $lat $rate"; cmd B "link.set $lat $rate"
cmd B "share.forget"; sleep 1
cmd A "jukebox.stop"; sleep 2
mark
case $mode in
start)
	secs=${5:-30}
	cmd B "share.listen 1"
	"$AS" $secs 0 'BBCF_Test\A' 'BBCF_Test\B' > /tmp/fastsync_as.txt 2>&1 &
	sleep 1; cmd A "jukebox.play $key"; wait ;;
join)
	after=${5:-20}; secs=${6:-30}
	cmd B "share.listen 0"; sleep 1
	cmd A "jukebox.play $key"; sleep $after
	"$AS" $secs 0 'BBCF_Test\A' 'BBCF_Test\B' > /tmp/fastsync_as.txt 2>&1 &
	sleep 1; cmd B "share.listen 1"; wait ;;
match)
	secs=${5:-40}
	cmd B "share.listen 1"
	for n in A B; do ( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n BBCF_NOFOCUS=1 timeout 120 ./bbcfctl seq "teleport:versus:Hakumen:5:Jin:3" 2>&1 | tail -1 ) & done; wait
	sleep 3
	"$AS" $secs 0 'BBCF_Test\A' 'BBCF_Test\B' > /tmp/fastsync_as.txt 2>&1 &
	sleep 1; cmd A "jukebox.testlist $key"; wait ;;
*) echo "mode: start | join | match"; exit 1 ;;
esac
echo "== link $rate KB/s, $lat ms one way, $mode: measured $(tr -d '\r' < /tmp/fastsync_as.txt | tail -1)"
echo "== B"; since B "MusicShare\] \(fetching\|.*asking for it from\|.*playable from\|playing .* while it arrives\|first sound of\|all of\|listening along\|joining\|starting\|ready:\)" | head -30
echo "== A"; since A "MusicShare\] \(.*ready here\|.* is ready for\|starting\|match send rate\|sending\|sent\)" | head -30
