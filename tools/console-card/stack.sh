#!/bin/sh
# stack.sh - M4: bring up our own camera stack on every boot, no human involved.
#
# Launched detached by iq.sh (which app.sh runs as root from the SD card). The
# order below is not arbitrary; each step exists because of something measured on
# this board:
#
#   1. kill the vendor app and its supervisors -> frees all 19 MB of CMA, which
#      the encoder needs, and releases the ISP, VENC, motor and codec.
#   2. kill resource_scheduler and start the producer immediately -> it is the
#      only feeder of /dev/watchdog, the WDT is nowayout, and an unfed timer
#      resets the SoC ~35 s later. There is a real window here, so the producer
#      is started before anything else is touched.
#   3. day mode (IR-cut in) because a filter left out reads as a magenta image.
#   4. mic gains *after* capture is open: values written before the PCM stream
#      exists do not survive DAPM power-up.
#
# A supervisor loop keeps the three processes alive; if the producer dies the
# board would reset on the watchdog, so that is the one restart that matters.
#
# Remove iq.sh (or this file) from the card and the next boot is stock again.

SD=/mnt/sdcard
BIN=$SD/bin
# Rates for talk-back, measured on the bench with a 440 Hz tone in /api/talk and
# the frequency read back through the microphone: the codec consumes exactly TWICE
# the rate hw_params is asked for (ask 8 kHz, get 16 kHz; ask 16 kHz, get 32 kHz).
# So the stream is opened at 8 kHz and the content is produced at 16 kHz - that
# pairing measured 440 Hz in, 440 Hz out. Any other pairing gave an exact octave
# error, which is the "chipmunk" (or "slow and deep") symptom.
PB_RATE=${PB_RATE:-8000}
TALK_RATE=${TALK_RATE:-16000}
LOG=$SD/stack.log

# Mount orientation. The camera hangs upside down, so:
#   ROT=1  vid_probe rotates the picture 180 degrees ("r") and c220rtsp inverts
#          both PTZ axes (-rot180), so the pad moves the picture the way it says.
#   ROT=0  raw orientation, PTZ directions as the mechanism sees them.
# ONE variable on purpose: the picture and the controls have to agree, and when
# they are set in two places one of them ends up wrong after an edit.
ROT=${ROT:-1}
if [ "$ROT" = "1" ]; then
    PROD_ROT="r"
    PTZ_ROT="-rot180"
else
    PROD_ROT=""
    PTZ_ROT=""
fi

# Singleton: two supervisors restart each other's children in a loop and both log
# to the same file. This actually happened after a restack (the marker the old
# restack grepped for was not in `ps` any more), so refuse to be the second one.
#
# Checked via a pidfile + /proc, NOT by grepping `ps`: the telnet pty is narrow,
# so ps output wraps and `grep -c stack.sh` counted ONE process twice - which made
# every supervisor refuse to start ("another supervisor is already running"),
# leaving a boot with no stack at all.
if [ -f /tmp/stack.pid ]; then
    old=$(sed -n '1p' /tmp/stack.pid 2>/dev/null)
    if [ -n "$old" ] && [ -r "/proc/$old/cmdline" ] && grep -aq 'stack\.sh' "/proc/$old/cmdline" 2>/dev/null; then
        echo "stack.sh: supervisor $old is already running, exiting" >&2
        exit 0
    fi
fi
echo $$ > /tmp/stack.pid

# keep the card from filling up: one previous generation, then start clean
for f in stack.log vid.log rtsp.log mic.log ctl.log; do
    [ -f "$SD/$f" ] && mv -f "$SD/$f" "$SD/$f.1"
done
# day/night defaults to auto; the web UI overwrites this file
[ -f "$SD/daynight" ] || echo auto > "$SD/daynight"

exec >"$LOG" 2>&1
echo "=== stack.sh start $(date) ==="

alive() { ps | grep -v grep | grep -q "$1"; }

# ---- 1. vendor stack ----------------------------------------------------
echo "--- killing vendor stack (frees CMA, releases ISP/VENC/motor/codec) ---"
# a spk_alsa left behind by a previous boot holds pcmC0D0p exclusively and makes
# every later open block, so clear it before anything else touches the codec
killall -9 spk_alsa 2>/dev/null
killall -9 post_chk guard.sh system_call_daemon baize_eufy 2>/dev/null
sleep 2
killall -9 baize_eufy 2>/dev/null
sleep 1
echo "still alive: $(ps | grep -v grep | grep -E 'baize_eufy|guard.sh|post_chk|system_call' | tr '\n' ' ')"

# ---- 2. watchdog + producer --------------------------------------------
echo "--- taking the watchdog: kill resource_scheduler, then start producer ---"
killall -9 resource_scheduler 2>/dev/null
sleep 1

# wait for CMA to come back before starting the encoder (it fails with NOMEM
# while the app's buffers are still being torn down)
i=0
while [ "$i" -lt 15 ]; do
    free=$(grep CmaAllocated /proc/meminfo | sed 's/[^0-9]//g')
    [ -n "$free" ] && [ "$free" -lt 4000 ] && break
    i=$((i + 1))
    sleep 1
done
echo "--- CMA after kill (allocated=${free} kB) ---"

# ---- 3. day mode --------------------------------------------------------
echo "--- day mode: IR-cut filter in, IR LEDs off ---"
echo 0 > /sys/class/gpio/gpio64/value 2>/dev/null
echo 1 > /sys/class/gpio/gpio1/value 2>/dev/null
usleep 200000
echo 0 > /sys/class/gpio/gpio1/value 2>/dev/null

start_producer() {
    echo "--- producer $(date) ---"
    # argv[8] = "r": rotate 180 degrees. The camera is mounted upside down and this
    # board exposes no ISP flip control, so vid_probe rotates while it copies the
    # frame into the encoder buffer (RTSP, recordings and snapshots all end up
    # the right way up). Set ROT=0 at the top of this file to get the raw
    # orientation back - that also stops c220rtsp inverting the PTZ axes.
    "$BIN/vid_probe" - 0 1280x720 2 2 8 127.0.0.1:5000 $PROD_ROT >>"$SD/vid.log" 2>&1 &
}

start_mic() {
    echo "--- mic $(date) ---"
    # Two processes on purpose. Playback and capture cannot share a thread: the
    # codec consumes twice the rate hw_params is given, so content that matches
    # the real rate looks like 2x to ALSA's accounting, which refuses the write.
    # In-process that meant dropping audio (chop + growing delay) or pacing the
    # loop (half speed). A separate player simply BLOCKS on writes and paces
    # itself, and capture keeps its own (now 32 ms) period.
    #
    # Retried as a unit: if a capture instance already holds the PCM the player
    # dies immediately with EBUSY, and the only way back is to clear both and
    # let the player go first.
    n=0
    while [ "$n" -lt 3 ]; do
        n=$((n + 1))
        killall -9 mic_udp 2>/dev/null
        # a stale half-duplex flag would mute the uplink until the next boot
        rm -f /tmp/talk.flag
        usleep 300000
        "$BIN/mic_udp" play "$PB_RATE" >>"$SD/play.log" 2>&1 &
        # The player MUST win the PCM. If capture opens it first the player exits
        # with EBUSY and talk-back is silently gone; at boot both were started
        # back to back and the race went the wrong way ("pb: open failed rc=-16"
        # in play.log, no player in ps). Wait for it for real instead of sleeping
        # a fixed amount.
        i=0
        while [ "$i" -lt 20 ]; do
            alive "mic_udp play" && break
            i=$((i + 1))
            usleep 250000
        done
        alive "mic_udp play" && break
        echo "!!! player did not take the PCM (try $n) $(date)"
    done
    if ! alive "mic_udp play"; then
        echo "!!! no player after 3 tries - talk-back will be missing $(date)"
    fi
    # argv[4] is the playback rate the other process uses; the capture instance
    # then fails to open the PCM (busy) and runs capture-only, which is intended.
    "$BIN/mic_udp" 127.0.0.1:5001 0 /dev/null "$PB_RATE" >>"$SD/mic.log" 2>&1 &
}

start_server() {
    echo "--- rtsp $(date) ---"
    # TALK_RATE is the CONTENT rate. The player opens the stream at PB_RATE and
    # the codec consumes twice that, so content must be 2 x PB_RATE: with
    # PB_RATE=8000 and TALK_RATE=16000 a 440 Hz tone measured 440 Hz in and out,
    # while 8000 content came back an octave high and 32000 an octave low.
    TALK_RATE="$TALK_RATE" \
        "$BIN/c220rtsp" -ts :5000 -rtsp :8554 -http :8080 -ptz $PTZ_ROT >>"$SD/rtsp.log" 2>&1 &
}

# gains measured through the RTSP stream (see own-stack-handoff.md):
# MIC switch 49 = 0 is the LIVE mic, 1 silences it; 37 = 2, 38 = 20, 39 = 225
# gives -28 dBFS of room noise with headroom; MICBIAS 48 = 1.
set_gains() {
    sleep 2
    for kv in "48 1" "49 0" "37 2" "38 20" "39 225"; do
        set -- $kv
        "$SD/ctl_probe" set "$1" "$2" >>"$SD/ctl.log" 2>&1
    done
    # Speaker. Per the Rockchip RV ACodec guide (RV1103B): "DAC Control Manually"
    # is the peripheral PA switch - None(0)/Off(1)/On(2) - and 0x1 was silence.
    # "DAC VCM Manually" On powers the DAC common mode, LINEOUT 0 dB is 26,
    # HPMIX 0 dB is 1 and +6 dB is 2. gpioSpeaker 4 (tl_speaker.json) is driven as
    # well in case the DT has no pa-ctl-gpios on this board.
    [ -d /sys/class/gpio/gpio4 ] || echo 4 > /sys/class/gpio/export
    usleep 100000
    echo out > /sys/class/gpio/gpio4/direction 2>/dev/null
    echo 1 > /sys/class/gpio/gpio4/value 2>/dev/null
    # 15/23 are the SAI SDI0 loopback switches. The driver leaves them ON, which
    # mixes playback straight into capture - that is a digital feedback path, so
    # they must stay off (enable only for the loopback diagnostics in README).
    for kv in "15 0" "23 0" "52 2" "53 2" "50 30" "51 2" "54 0"; do
        set -- $kv
        "$SD/ctl_probe" set "$1" "$2" >>"$SD/ctl.log" 2>&1
    done
    echo "--- gains + speaker amp applied $(date) ---"
}

start_producer
sleep 8
start_mic
set_gains
start_server
sleep 3

# WiFi from the SD card: only when a config file is actually there, and always
# detached - a config edit must never delay the camera or the watchdog. The
# vendor app is dead by now, so nothing fights over wlan0. Log: wifi.log.
if [ -f "$SD/wifi.conf" ] || [ -f "$SD/wpa_supplicant.conf" ]; then
    echo "--- wifi from the card $(date) ---"
    nohup sh "$BIN/wifi.sh" apply >>"$SD/wifi.log" 2>&1 &
fi

# ---- 4. supervisor ------------------------------------------------------
tick=0
while :; do
    sleep 10
    tick=$((tick + 1))
    if ! alive vid_probe; then
        echo "!!! producer died at $(date), restarting (watchdog!) ---"
        start_producer
        sleep 8
        alive "mic_udp play" && alive "dev/null" || start_mic
        set_gains
    fi
    # Two instances with different argv, so neither check proves the other: the
    # player is "mic_udp play 8000", the capture is "mic_udp <ip> 0 /dev/null …".
    # Matching plain "mic_udp" only ever proved the player was alive, which is how
    # a dead capture (uplink gone) survived for the rest of a boot.
    if ! alive "mic_udp play" || ! alive "dev/null"; then
        echo "!!! mic pair incomplete (player/capture), restarting $(date)"
        start_mic
        set_gains
    fi
    alive c220rtsp || { echo "!!! rtsp died, restarting $(date)"; start_server; }
    if [ $((tick % 6)) -eq 0 ]; then
        echo "alive $(date) uptime=$(cat /proc/uptime | cut -d' ' -f1) procs=$(ps | grep -v grep | grep -cE 'vid_probe|mic_udp|c220rtsp')"
        sync
    fi
done
