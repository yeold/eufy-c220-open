#!/bin/sh
# bench-venc.sh - one-shot VENC bench run, executed ON THE CAMERA.
#
# Why a script: freeing CMA means killing the vendor stack, and the camera then
# resets on its own after ~40-90 s (watchdog). Multi-line interactive sessions
# lose their output at that point, so the whole run is one process that logs to
# the SD card, syncs, and pushes the result to the host TFTP receiver.
#
# Prereqs (put them on the card once, they survive reboots; /tmp does not):
#   /mnt/sdcard/bin/venc_probe     # tools/video/venc_probe
#   /mnt/sdcard/bench-venc.sh      # this file
#   host: tools/console-card/tftp_recv.py <dir> 69     (to receive the pull)
#         firewall open for udp/69
#
# Usage on the camera:  sh /mnt/sdcard/bench-venc.sh [frames] [host-ip]
# Then on the host:     read <dir>/venc.h264 with ffprobe.
#
# Exit status is meaningless after the reset; judge by bench.log and the file.
frames=${1:-10}
host=${2:-192.168.1.10}

exec >/mnt/sdcard/bench.log 2>&1
echo "=== bench start ==="
killall -9 post_chk guard.sh system_call_daemon baize_eufy 2>/dev/null
sleep 2
killall -9 baize_eufy 2>/dev/null
sleep 1
echo "--- mem before (CmaAllocated must be small, pool creation needs ~5 MB) ---"
grep Cma /proc/meminfo
/mnt/sdcard/bin/venc_probe /mnt/sdcard/venc.h264 "$frames"
sync
ls -l /mnt/sdcard/venc.h264
echo "--- pulling to host ---"
tftp -p -l /mnt/sdcard/venc.h264 -r venc.h264 "$host" 69
echo "bench-done"
