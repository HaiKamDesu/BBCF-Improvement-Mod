#!/usr/bin/env bash
# Music sharing, measured: instance A (decides) plays a CD, B (listens) gets it and both start it
# together; audiosync measures how far apart the two games play it (docs/TestLink.md).
#   music_sync_test.sh <cd key> [record seconds=40] [compare from second=25] [keep]
# Needs both instances running: BBCF_INSTANCE=A bbcfctl run boot main-menu -keep (and B).
# "keep" leaves B's received songs (tests a song B already has); default starts B fresh.
set -u
key="$1"; secs="${2:-40}"; skip="${3:-25}"; keep="${4:-}"
root=/mnt/d/BBCF_Test
tool='D:\Temp\audiosync\audiosync.exe'
stamp=$(date +%H%M%S)
out=/mnt/d/Temp/audiosync/run_$stamp
[ -z "$keep" ] && { printf 'share.forget\n' > $root/B/BBCF_IM/testlink_cmd.txt; sleep 1; }
cmd.exe /c "$tool $secs $skip bbcf_test\\a bbcf_test\\b $(wslpath -w $out.csv)" > $out.txt 2>&1 &
rec=$!
sleep 2
from=$(date +%H:%M:%S)
printf 'jukebox.play %s\n' "$key" > $root/A/BBCF_IM/testlink_cmd.txt
wait $rec
echo "== measured: $(tr -d '\r' < $out.txt)"
for n in A B; do
  echo "== $n"
  awk -v from="$from" 'substr($0,13,8) >= from' $root/$n/BBCF_IM/DEBUG.txt | grep -a "MusicShare\]\|JukeboxPlayer\] playing\|TestLink\] command" | cut -c12-220 | head -14
done
