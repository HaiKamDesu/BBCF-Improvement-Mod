# Source this: tl <copy> <command...> sends one TestLink command (BBCF_IM/testlink_cmd.txt) and waits
# for the copy to take it; mark / since <copy> show the [MusicShare] log lines written after mark.
# tl <instance> <command...>: one TestLink command, waits for the previous one to be taken
tl(){ local C=/mnt/d/BBCF_Test/$1/BBCF_IM/testlink_cmd.txt; for i in $(seq 1 50); do [ -f $C ] || break; sleep 0.1; done; shift; printf '%s\n' "$*" > $C.tmp && mv $C.tmp $C; sleep 0.4; }
mark(){ mkdir -p "${TMPDIR:-/tmp}/bbcf_testlink"; for n in A B C; do wc -l < /mnt/d/BBCF_Test/$n/BBCF_IM/DEBUG.txt > ${TMPDIR:-/tmp}/bbcf_testlink/mark_$n; done; }
since(){ tail -n +$(( $(cat ${TMPDIR:-/tmp}/bbcf_testlink/mark_$1) + 1 )) /mnt/d/BBCF_Test/$1/BBCF_IM/DEBUG.txt | grep -E "MusicShare|TestLink\] (added|import|export)" ; }
