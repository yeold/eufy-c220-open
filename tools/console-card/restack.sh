#!/bin/sh
# restack.sh - restart OUR stack (not the vendor one) from scratch, so the new
# stack.sh (mic pair ordering fix) is what is actually running.
#
# Kills the old supervisor first: with the previous stack.sh in memory it would
# keep restarting the mic pair with the racy ordering and fight this script.
SD=/mnt/sdcard
BIN=$SD/bin
LOG=$SD/restack.log

exec >>"$LOG" 2>&1
echo "=== restack $(date) ==="

# Every supervisor, matched on its command line: busybox ps sometimes shows the
# progname form "{stack.sh} /bin/sh ..." and sometimes a plain argv, so a fixed
# "{stack.sh}" pattern misses it - that miss is how two supervisors ended up
# running and fighting over the same children.
SUP=$(ps | awk '/\/mnt\/sdcard\/stack\.sh/ && !/awk/ {print $1}')
echo "old supervisor(s): $SUP"
for p in $SUP; do
    kill -9 "$p"
done
sleep 1

# our three processes; the vendor app is already gone and must stay gone
killall -9 mic_udp 2>/dev/null
killall -9 c220rtsp 2>/dev/null
killall -9 vid_probe 2>/dev/null
sleep 2
echo "left over: $(ps | grep -v grep | grep -E 'vid_probe|mic_udp|c220rtsp|stack.sh' | tr '\n' ' ')"

# start the stack exactly as the boot hook would
nohup sh "$SD/stack.sh" </dev/null >/dev/null 2>&1 &
echo "launched stack.sh"
sync
