#!/bin/bash
# Boots TestLink instances so a test cannot be disturbed by, or disturb, someone using the PC:
#   - no focus taken (bbcfctl -nofocus + the mod's BootInto: no key presses, straight to the
#     main menu), so another game keeps the keyboard and the screen;
#   - each copy's audio session muted the moment it exists (audiosync measures the level before
#     the mute, so sync tests still work);
#   - everything after this goes through BBCF_IM\testlink_cmd.txt, never input.
# Usage: tools/testlink/boot_quiet.sh A B      (instances under D:\BBCF_Test)
# Needs: bbcf-agentctl (BBCFCTL, default /mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl),
#        audiosync.exe (AUDIOSYNC, default /mnt/d/Temp/audiosync/audiosync.exe).
CTL=${BBCFCTL:-/mnt/c/Users/Usuario/bbcf-agentctl/bbcfctl}
AS=${AUDIOSYNC:-/mnt/d/Temp/audiosync/audiosync.exe}
[ $# -gt 0 ] || set -- A B
# Mute as soon as each copy has an audio session (polled through the boot, then once more).
( for i in $(seq 1 900); do for n in "$@"; do "$AS" mute "BBCF_Test\\$n" 1 >/dev/null 2>&1; done; sleep 0.2; done ) &
MUTER=$!
for n in "$@"; do
	( cd "$(dirname "$CTL")" && BBCF_INSTANCE=$n timeout 240 ./bbcfctl run boot-quiet -boot 1 -nofocus -keep 2>&1 | tail -1 )
done
for n in "$@"; do "$AS" mute "BBCF_Test\\$n" 1; done
kill $MUTER 2>/dev/null
