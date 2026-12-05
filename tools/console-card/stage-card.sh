#!/bin/sh
# stage-card.sh - put iq.sh + the ARM tools on a FAT32 SD card for the C220.
#
# Usage:  ./stage-card.sh [--console-only] /run/media/$USER/CARD
#         (or run ./make-card.sh <card> from the repo root: it builds first)
#
# Deliberately does NOT format, partition, or write any block device. It only
# copies files into an already-mounted FAT32 filesystem, because the firmware
# mounts /dev/mmcblk1p1 as vfat and cannot read anything else.
#
# It refuses to run unless the target really is a vfat mount, so a typo like
# "/home/user" cannot scatter files into your home directory.
#
# --console-only stages only the shell hook (iq.sh) and the probes it runs, not
# the camera stack - the "just give me a root shell" card.

set -e

SRC_DIR=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$SRC_DIR/../.." && pwd)

CONSOLE_ONLY=0
DEST=""
for a in "$@"; do
    case "$a" in
    --console-only) CONSOLE_ONLY=1 ;;
    -h|--help)
        echo "usage: $0 [--console-only] <mountpoint-of-fat32-card>" >&2
        exit 0 ;;
    -*) echo "unknown option: $a" >&2; exit 2 ;;
    *)  if [ -n "$DEST" ]; then echo "one path only" >&2; exit 2; fi
        DEST=$a ;;
    esac
done

if [ -z "$DEST" ]; then
    echo "usage: $0 [--console-only] <mountpoint-of-fat32-card>" >&2
    echo "  find it with: lsblk -o NAME,SIZE,FSTYPE,MOUNTPOINT" >&2
    echo "  or run ./make-card.sh <card> from the repo root, which builds first" >&2
    exit 2
fi
[ -d "$DEST" ] || { echo "not a directory: $DEST" >&2; exit 2; }

# --- safety gate: must be an actual vfat mount ---------------------------
FSTYPE=$(findmnt -no FSTYPE --target "$DEST" 2>/dev/null || true)
if [ "$FSTYPE" != "vfat" ]; then
    echo "refusing: $DEST is fstype '${FSTYPE:-unknown}', not vfat." >&2
    echo "the camera mounts /dev/mmcblk1p1 as vfat; format the card FAT32 first." >&2
    exit 1
fi
case "$DEST" in
    /|/home|/boot|/usr|/var|/etc)
        echo "refusing: $DEST is a system path" >&2; exit 1 ;;
esac
# mounted read-only? then the copy would fail halfway.
# Match "ro" as a whole comma-separated option: a bare \bro\b also matches the
# "ro" in "errors=remount-ro", which udisks puts on every writable vfat mount.
OPTS=$(findmnt -no OPTIONS --target "$DEST")
case ",$OPTS," in
    *,ro,*) echo "refusing: $DEST is mounted read-only" >&2; exit 1 ;;
esac

# --- are the tools there? -------------------------------------------------
# A card missing any of these boots, starts the shell, and then has no video -
# and the failure only shows up 40 s later on the camera. Refuse to make one.
missing=""
if [ "$CONSOLE_ONLY" = 0 ]; then
    [ -f "$REPO/tools/ptz/ptz_bin" ]     || missing="$missing tools/ptz/ptz_bin"
    [ -f "$REPO/tools/audio/mic_udp" ]   || missing="$missing tools/audio/mic_udp"
    [ -f "$REPO/tools/video/vid_probe" ] || missing="$missing tools/video/vid_probe"
    [ -f "$REPO/tools/rtsp/c220rtsp" ]   || missing="$missing tools/rtsp/c220rtsp"
    if [ -n "$missing" ]; then
        echo "refusing: not built yet:$missing" >&2
        echo "  run ./make-card.sh $DEST      (builds everything, then stages)" >&2
        echo "  or add --console-only for a shell-only card" >&2
        exit 1
    fi
else
    [ -f "$REPO/tools/ptz/ptz_bin" ] || missing="$missing tools/ptz/ptz_bin"
    if [ -n "$missing" ]; then
        echo "refusing: not built yet:$missing" >&2
        echo "  run ./tools/ptz/build.sh" >&2
        exit 1
    fi
fi

echo "staging to $DEST (vfat, ok)"

# --- tools --------------------------------------------------------------
mkdir -p "$DEST/bin"
cp -f "$REPO/tools/ptz/ptz_bin" "$DEST/bin/"
[ -f "$REPO/tools/audio/spk_alsa" ] && cp -f "$REPO/tools/audio/spk_alsa" "$DEST/bin/"
[ -f "$REPO/tools/audio/ctl_probe" ] && cp -f "$REPO/tools/audio/ctl_probe" "$DEST/bin/"
# video tools: the bring-up probes when they happen to be built, plus the producer
for b in v4l2_probe aiq_probe vid_probe; do
    [ -f "$REPO/tools/video/$b" ] && cp -f "$REPO/tools/video/$b" "$DEST/bin/"
done
[ -f "$REPO/tools/audio/mic_udp" ] && cp -f "$REPO/tools/audio/mic_udp" "$DEST/bin/"
[ -f "$REPO/tools/rtsp/c220rtsp" ] && cp -f "$REPO/tools/rtsp/c220rtsp" "$DEST/bin/"

# iq.sh must be at the card root: app.sh looks at exactly /mnt/sdcard/iq.sh
cp -f "$SRC_DIR/iq.sh" "$DEST/iq.sh"
# stack.sh is what iq.sh launches; the device path /mnt/sdcard/stack.sh is fixed
cp -f "$SRC_DIR/stack.sh" "$DEST/stack.sh"
# restack.sh restarts OUR stack from scratch on the running camera, so a changed
# stack.sh/mic pairing can be tested without a reboot
cp -f "$SRC_DIR/restack.sh" "$DEST/bin/restack.sh"
# wifi.sh applies /mnt/sdcard/wifi.conf (or wpa_supplicant.conf) on every boot;
# stack.sh runs it detached once the vendor app is dead
cp -f "$SRC_DIR/wifi.sh" "$DEST/bin/wifi.sh"

# --- verify -------------------------------------------------------------
echo "--- staged ---"
ls -l "$DEST/iq.sh" "$DEST/bin/ptz_bin"
for b in vid_probe mic_udp c220rtsp; do
    [ -f "$DEST/bin/$b" ] && ls -l "$DEST/bin/$b"
done

echo "--- ARM binaries sanity ---"
for f in "$DEST"/bin/*; do
    b=$(basename "$f")
    case "$b" in
    *.sh) continue ;;
    esac
    if file "$f" | grep -q 'ARM, EABI5'; then
        echo "  ok   $b (ARM EABI5)"
    else
        echo "  FAIL $b is not an ARM EABI5 binary" >&2
        exit 1
    fi
done

echo "--- iq.sh syntax ---"
sh -n "$DEST/iq.sh" && echo "  ok   sh -n"

echo "--- commands exist on the camera (trimmed 120-applet busybox) ---"
rc=0
python3 "$SRC_DIR/check_script_cmds.py" "$DEST/iq.sh" "$DEST/stack.sh" || rc=$?
case "$rc" in
0) : ;;
3) echo "  SKIP: no extracted firmware, so the scripts were NOT checked against" >&2
   echo "        the device busybox. C220_FW=<tree> enables the check. iq.sh and" >&2
   echo "        stack.sh only use applets this project has already exercised." >&2 ;;
*) echo "  FAIL a script calls something the camera does not have" >&2
   echo "  (this is the check that catches uname/tail/head being absent)" >&2
   exit 1 ;;
esac

# FAT doesn't fsync as readily as ext; make the writes durable before unplugging
sync
echo
echo "md5 (compare after any later tftp push):"
(cd "$DEST" && md5sum iq.sh stack.sh bin/* 2>/dev/null) | sed 's/^/  /'
echo
echo "done. Insert the card into the camera, power-cycle it, then open"
echo "  http://<camera>:8080/     (root shell, while iq.sh is on the card: telnet <camera>)"
echo "  if that fails, read $DEST/results-*.txt - the boot hook writes it either way"
