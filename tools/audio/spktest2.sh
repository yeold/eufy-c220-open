#!/bin/sh
# spktest2.sh - enable the speaker amp (tl_speaker.json: gpioSpeaker = 4) and
# exercise the playback path, logging to the card.
{
    echo "=== $(date) ==="
    echo "--- amp gpio 4 ---"
    [ -d /sys/class/gpio/gpio4 ] || echo 4 > /sys/class/gpio/export
    usleep 100000
    echo out > /sys/class/gpio/gpio4/direction
    echo 1 > /sys/class/gpio/gpio4/value
    echo "direction=$(cat /sys/class/gpio/gpio4/direction) value=$(cat /sys/class/gpio/gpio4/value)"
    echo "--- codec controls ---"
    /mnt/sdcard/ctl_probe set 52 1 >/dev/null 2>&1
    /mnt/sdcard/ctl_probe set 53 1 >/dev/null 2>&1
    /mnt/sdcard/ctl_probe set 50 25 >/dev/null 2>&1
    /mnt/sdcard/ctl_probe set 51 1 >/dev/null 2>&1
    echo "--- play (file) ---"
    /mnt/sdcard/bin/spk_alsa play /mnt/sdcard/tone.s16le
    echo "PLAY_RC=$?"
    echo "--- stream (stdin, the path the server uses) ---"
    cat /mnt/sdcard/tone.s16le | /mnt/sdcard/bin/spk_alsa stream
    echo "STREAM_RC=$?"
    echo "=== done $(date) ==="
} >/mnt/sdcard/spk4.log 2>&1
sync