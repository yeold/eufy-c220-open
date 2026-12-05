#!/bin/sh
# bench-rtsp.sh - start the whole own stack on the camera: producer -> RTSP server.
#
# Runs ON THE CAMERA (from the SD card, like the other bench scripts). It kills
# the vendor stack (needed for CMA), takes the watchdog over via the producer,
# then leaves producer + server running in the background so the host can probe
# rtsp://<camera>:8554/cam0.
#
# Usage: sh /mnt/sdcard/bench-rtsp.sh [size] [hostless]
#   size default 1280x720
#
# Stop with: killall -9 vid_probe c220rtsp   (the board will then reset ~35 s
# later because nobody feeds /dev/watchdog any more - that is expected).
size=${1:-1280x720}

exec >/mnt/sdcard/bench-rtsp.log 2>&1
echo "=== bench-rtsp start $(date) size=$size ==="
echo "--- killing vendor stack (frees CMA) and resource_scheduler (watchdog) ---"
killall -9 post_chk guard.sh system_call_daemon baize_eufy 2>/dev/null
sleep 2
killall -9 baize_eufy 2>/dev/null
killall -9 resource_scheduler 2>/dev/null
sleep 1
echo "--- day mode: IR-cut filter IN, IR LEDs off ---"
echo 0 > /sys/class/gpio/gpio64/value 2>/dev/null
echo 1 > /sys/class/gpio/gpio1/value 2>/dev/null
usleep 200000
echo 0 > /sys/class/gpio/gpio1/value 2>/dev/null
echo "--- CMA ---"
grep Cma /proc/meminfo

echo "--- starting producer (UDP only, no file: do not fill the card) ---"
/mnt/sdcard/bin/vid_probe - 0 "$size" 2 2 8 127.0.0.1:5000 &
prod=$!
sleep 6

echo "--- enabling the codec capture route (the vendor app leaves it on; the
     driver refuses capture with the ADC MIC switch off: EINVAL for every
     parameter combination) ---"
/mnt/sdcard/ctl_probe set 48 1

echo "--- starting mic (G.711 mu-law -> 127.0.0.1:5001) ---"
/mnt/sdcard/bin/mic_udp 127.0.0.1:5001 0 >/mnt/sdcard/mic.log 2>&1 &
mic=$!
sleep 2
# gains must be set AFTER capture is open (DAPM powered), and measured values
# are: MIC switch 49 = 0 (that is the *live* mic), gain 37 = 2,
# ALC 38 = 20, digital 39 = 225 => room noise -27 dBFS with speech headroom.
# 39=255/38=31 pins the meter at -5 dBFS, i.e. clipping.
/mnt/sdcard/ctl_probe set 49 0
/mnt/sdcard/ctl_probe set 37 2
/mnt/sdcard/ctl_probe set 38 20
/mnt/sdcard/ctl_probe set 39 225

echo "--- starting RTSP server ---"
/mnt/sdcard/bin/c220rtsp -ts :5000 -rtsp :8554 -http :8080 &
srv=$!
sleep 3

echo "prod=$prod mic=$mic srv=$srv"
ps | grep -E "vid_probe|c220rtsp" | grep -v grep
echo "--- listeners ---"
netstat -ln 2>/dev/null | grep -E "8554|8080|5000" || cat /proc/net/tcp /proc/net/udp | sed -n '1,4p'
echo "bench-rtsp up"
sync
