#!/bin/sh
# spktest.sh - exercise the playback path the way the server uses it, and log
# everything to the card so a dropped telnet session cannot hide the result.
{
    echo "=== $(date) ==="
    echo "--- controls ---"
    /mnt/sdcard/ctl_probe set 52 1
    /mnt/sdcard/ctl_probe set 53 1
    /mnt/sdcard/ctl_probe set 50 25
    /mnt/sdcard/ctl_probe set 51 1
    echo "--- play (file) ---"
    /mnt/sdcard/bin/spk_alsa play /mnt/sdcard/tone.s16le
    echo "PLAY_RC=$?"
    echo "--- stream (stdin, what the server pipes) ---"
    cat /mnt/sdcard/tone.s16le | /mnt/sdcard/bin/spk_alsa stream
    echo "STREAM_RC=$?"
    echo "=== done $(date) ==="
} >/mnt/sdcard/spk3.log 2>&1
sync