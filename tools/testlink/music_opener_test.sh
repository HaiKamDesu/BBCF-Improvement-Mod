#!/bin/bash
# The match's first song, focus-free: both TestLink copies (booted with boot_quiet.sh, at the
# main menu) teleport into a versus match at the same moment while audiosync records from before
# the start; the decider announced the opening song beforehand. Then prints the lag per 5 s
# window (the start is the first windows) and both logs.
# Usage: tools/testlink/music_opener_test.sh [seconds=40]
CTL=${BBCFCTL:-/mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl}
AS=${AUDIOSYNC:-/mnt/d/Temp/audiosync/audiosync.exe}
SECS=${1:-40}
CSV='D:\Temp\audiosync\opener.csv'
"$AS" $SECS 0 'BBCF_Test\A' 'BBCF_Test\B' "$CSV" > /tmp/opener_sync.txt &
SYNC=$!
sleep 1
for n in A B; do ( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n BBCF_NOFOCUS=1 timeout 120 ./bbcfctl seq "teleport:versus:Hakumen:5:Hakumen:3" 2>&1 | tail -1 ) & done
wait $SYNC; wait
cat /tmp/opener_sync.txt
python3 - "$(wslpath -u "$CSV")" <<'PY'
import csv,math,sys
r=list(csv.DictReader(open(sys.argv[1])))
a=[float(x['a']) for x in r]; b=[float(x['b']) for x in r]
def best(xa,xb):
    bl,bc=0,-2
    for lag in range(-100,101,2):
        pts=[(xa[i],xb[i+lag]) for i in range(len(xa)) if 0<=i+lag<len(xb)]
        n=len(pts); ma=sum(p[0] for p in pts)/n; mb=sum(p[1] for p in pts)/n
        c=sum((p[0]-ma)*(p[1]-mb) for p in pts); va=sum((p[0]-ma)**2 for p in pts); vb=sum((p[1]-mb)**2 for p in pts)
        if va*vb>1e-9 and c/math.sqrt(va*vb)>bc: bc=c/math.sqrt(va*vb); bl=lag
    return bl*5,bc
for s in range(0,len(a)-1000,1000):
    l,c=best(a[s:s+1000],b[s:s+1000]); print("%2d-%2ds lag %+5d ms corr %.2f  levels A %.2f B %.2f"%(s*5//1000,(s+1000)*5//1000,l,c,sum(a[s:s+1000])/1000,sum(b[s:s+1000])/1000))
PY
for n in A B; do echo "== $n"; grep -a "opens\|override\|PlayTrack(\|Applied queued\|joining\|not synced\|off from" /mnt/d/BBCF_Test/$n/BBCF_IM/DEBUG.txt | grep -v Overlay | tail -7 | cut -c12-200; done
