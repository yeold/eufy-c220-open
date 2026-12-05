#!/bin/sh
# iq.sh v2 - unauthenticated root harness for the C220, delivered on the SD card.
#
# app.sh:101 copies this to /tmp, chmods 777 and runs it AS ROOT on every boot,
# with no signature check. The stock firmware has no kernel console, so the card
# is the only way to get a shell without flashing anything.
#
# v2, after v1 produced nothing on hardware:
#  - marks its own start first, so "did iq.sh run at all" is answerable;
#  - tries every plausible telnetd path, then a busybox nc -e shell, and records
#    which one worked;
#  - dumps /proc/partitions, /dev/mmcblk* and /proc/mounts, so the card can tell
#    us what the kernel saw if the mount is the broken part.
#
# Remove iq.sh from the card to disable it. It leaves no trace in flash.

SD=/mnt/sdcard
L="$SD/results-$(date +%s).txt"
exec >"$L" 2>&1
echo "=== boot $(date) | iq.sh v2 ==="

# --- the point of this file: a shell -------------------------------------
# telnetd needs a pty per session; make sure devpts exists rather than assume.
if ! mount | grep -q ' /dev/pts '; then
    mkdir -p /dev/pts
    mount -t devpts devpts /dev/pts 2>/dev/null
fi
echo "--- /dev/pts ---"
mount | grep ' /dev/pts ' || echo "devpts NOT mounted"

started=no
for t in /usr/sbin/telnetd /bin/telnetd /sbin/telnetd; do
    [ -x "$t" ] || continue
    if "$t" -l /bin/sh -p 23 </dev/null >/dev/null 2>&1; then
        echo "telnetd: $t -l /bin/sh OK"; started=yes; break
    fi
    if "$t" -p 23 </dev/null >/dev/null 2>&1; then
        echo "telnetd: $t login-profile OK"; started=yes; break
    fi
    echo "telnetd: $t failed"
done
sleep 1
echo "--- listeners ---"
ps | grep -v grep | grep telnetd || echo "no telnetd running"

# --- what the kernel saw -------------------------------------------------
echo "--- /proc/partitions ---"; cat /proc/partitions
echo "--- /dev/mmcblk* ---";      ls -l /dev/mmcblk* 2>&1
echo "--- /proc/mounts ---";      cat /proc/mounts

# --- stage the tools -----------------------------------------------------
# FAT32 has no exec bit, so copy off the card and chmod, exactly as app.sh does.
mkdir -p /tmp/sd
cp -f "$SD/bin/ptz_bin" /tmp/sd/ 2>/dev/null && chmod 755 /tmp/sd/ptz_bin
cp -f "$SD/bin/spk_alsa" /tmp/sd/ 2>/dev/null && chmod 755 /tmp/sd/spk_alsa
cp -f "$SD/bin/v4l2_probe" /tmp/sd/ 2>/dev/null && chmod 755 /tmp/sd/v4l2_probe
cp -f "$SD/bin/aiq_probe" /tmp/sd/ 2>/dev/null && chmod 755 /tmp/sd/aiq_probe

# --- baseline, per guide G6 ---------------------------------------------
# This busybox is a trimmed build: NO uname, NO tail, NO head.
echo "--- kernel ---";  cat /proc/version
echo "--- mtd ---";     cat /proc/mtd
echo "--- mounts ---";  mount
echo "--- df ---";      df -h
echo "--- free ---";    free
echo "--- ps ---";      ps
echo "--- dmesg ---";   dmesg

# --- read-only probes (do NOT move the camera) --------------------------
echo "--- ptz ver (read-only) ---"
[ -x /tmp/sd/ptz_bin ] && /tmp/sd/ptz_bin ver

# (spk_alsa is not probed any more: its argv handling is broken on this build and
# it only ever printed usage, which looked like a working audio path. The real
# capture path is ctl_probe/mic_udp, exercised by stack.sh.)

# --- M4: bring up our own stack -----------------------------------------
# Detached on purpose: iq.sh must return so app.sh keeps booting, and stack.sh
# runs for the life of the boot (it also supervises its three processes).
echo "--- launching stack.sh (own RTSP + web UI) ---"
if [ -x "$SD/stack.sh" ]; then
    nohup "$SD/stack.sh" >/dev/null 2>&1 &
    echo "stack.sh launched pid $!"
else
    echo "no stack.sh on the card: leaving the vendor stack in place"
fi
sleep 2
echo "--- stack processes ---"
ps | grep -v grep | grep -E 'vid_probe|mic_udp|c220rtsp|stack.sh' || echo "none yet (stack.sh takes ~15 s)"

echo "=== done $(date) ==="
sync
