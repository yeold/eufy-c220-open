#!/bin/sh
# bench-vid.sh - one-shot full-pipeline run (AIQ + V4L2 + VENC), ON THE CAMERA.
#
# Same constraints as bench-venc.sh: the vendor stack has to die to free the CMA
# (19456 kB, all of it held by baize_eufy) and the board resets on its own ~40-90 s
# later, so the whole run is one script that logs to the card, syncs, and pushes
# the result to the host.
#
# Prereqs on the card: /mnt/sdcard/bin/vid_probe, /mnt/sdcard/bench-vid.sh
# Host: firewall udp/69 open, tools/console-card/tftp_recv.py <dir> 69 running.
#
# Usage on the camera:
#   sh /mnt/sdcard/bench-vid.sh [frames] [WxH] [host-ip] [nbufs] [poolcnt] [mode] [udp] [wdt]
#   mode = day | night | keep (default: keep, i.e. leave the IR-cut as it was)
#   udp  = HOST:PORT to stream MPEG-TS to, or - for none (default -)
#   wdt  = yes kills resource_scheduler first so vid_probe can own /dev/watchdog
#          (needed for runs longer than ~30 s: otherwise the WDT resets the board)
#   defaults: 20 1280x720 192.168.1.10 2 2 keep - no
frames=${1:-20}
size=${2:-1280x720}
host=${3:-192.168.1.10}
nbufs=${4:-2}
poolcnt=${5:-2}
mode=${6:-keep}
udp=${7:--}
wdt=${8:-no}

exec >/mnt/sdcard/bench-vid.log 2>&1
echo "=== bench-vid start ($frames frames, $size, nbufs=$nbufs poolcnt=$poolcnt, mode=$mode, udp=$udp, wdt=$wdt) ==="
killall -9 post_chk guard.sh system_call_daemon baize_eufy 2>/dev/null
sleep 2
killall -9 baize_eufy 2>/dev/null
sleep 1
if [ "$wdt" = yes ]; then
    echo "--- killing resource_scheduler so vid_probe can take /dev/watchdog ---"
    killall -9 resource_scheduler 2>/dev/null
    sleep 1
fi
# The IR-cut is a latching solenoid: whatever a previous experiment left it at
# survives reboots. A filter left OUT reads as a uniform magenta cast, which is
# easy to misdiagnose as an AWB or Bayer-order bug.
case "$mode" in
day)
    echo "--- forcing day mode: filter IN (gpio1 pulse), IR LEDs off ---"
    echo 0 > /sys/class/gpio/gpio64/value 2>/dev/null
    echo 1 > /sys/class/gpio/gpio1/value 2>/dev/null
    usleep 200000
    echo 0 > /sys/class/gpio/gpio1/value 2>/dev/null
    ;;
night)
    echo "--- forcing night mode: filter OUT (gpio2 pulse), IR LEDs on ---"
    echo 1 > /sys/class/gpio/gpio64/value 2>/dev/null
    echo 1 > /sys/class/gpio/gpio2/value 2>/dev/null
    usleep 200000
    echo 0 > /sys/class/gpio/gpio2/value 2>/dev/null
    ;;
esac
echo "--- CMA after kill (probe needs capture bufs + pool + encoder buffers) ---"
grep Cma /proc/meminfo
/mnt/sdcard/bin/vid_probe /mnt/sdcard/vid.h264 "$frames" "$size" "$nbufs" "$poolcnt" 8 "$udp"
echo "--- vid_probe exit=$? ---"
sync
ls -l /mnt/sdcard/vid.h264 2>&1
echo "--- pulling results to host ($host) ---"
tftp -p -l /mnt/sdcard/vid.h264 -r vid.h264 "$host" 69
tftp -p -l /mnt/sdcard/bench-vid.log -r bench-vid.log "$host" 69
echo "bench-done"
