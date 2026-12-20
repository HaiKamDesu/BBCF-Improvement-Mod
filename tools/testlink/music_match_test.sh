#!/bin/bash
# Music sharing in a match, focus-free: both TestLink copies (already booted with boot_quiet.sh)
# are teleported into a versus match (no key presses), A plays a playlist through the match's
# rotation, B listens along. Prints every live cue on both sides (a song left playing shows up
# here) and the measured lag over a few windows that cross song changes.
# Usage: tools/testlink/music_match_test.sh "<key>|<key>" [windows=3] [seconds=25]
CTL=${BBCFCTL:-/mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl}
AS=${AUDIOSYNC:-/mnt/d/Temp/audiosync/audiosync.exe}
LIST=$1; WIN=${2:-3}; SECS=${3:-25}
cmd(){ printf '%s\n' "$2" > /mnt/d/BBCF_Test/$1/BBCF_IM/testlink_cmd.txt; }
for n in A B; do ( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n BBCF_NOFOCUS=1 timeout 120 ./bbcfctl seq "teleport:versus:Hakumen:5:Jin:3" 2>&1 | tail -1 ) & done; wait
sleep 3
cmd A "jukebox.testlist $LIST"; sleep 10
cmd A "jukebox.cues"; cmd B "jukebox.cues"; sleep 1
for n in A B; do echo "== $n live cues"; grep -a "live cue" /mnt/d/BBCF_Test/$n/BBCF_IM/DEBUG.txt | grep -v Overlay | tail -6 | cut -c12-200; done
for i in $(seq 1 $WIN); do "$AS" $SECS 0 'BBCF_Test\A' 'BBCF_Test\B'; done
for n in A B; do echo "== $n"; grep -a "PlayTrack(\|decider's next\|not synced\|joined part\|waits for the screen\|left playing" /mnt/d/BBCF_Test/$n/BBCF_IM/DEBUG.txt | grep -v Overlay | tail -8 | cut -c12-180; done
