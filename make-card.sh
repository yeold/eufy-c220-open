#!/bin/sh
# make-card.sh - one command from a fresh clone to a card the camera boots.
#
#   ./make-card.sh /run/media/$USER/CARD
#   ./make-card.sh --wifi MySSID /run/media/$USER/CARD
#   ./make-card.sh --no-build /run/media/$USER/CARD     # tools already built
#
# It builds every device tool (cross-compiled for the RV1103B), stages them onto
# an already-mounted FAT32 card, and prints what to do next. It never formats,
# partitions or writes a block device: the card must be FAT32 and mounted
# already, because the firmware mounts /dev/mmcblk1p1 as vfat.
#
# Nothing here touches the camera's flash. The card is the whole installation:
# pull it and the next boot is stock.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
CARD=""
DO_BUILD=1
CONSOLE_ONLY=0
WIFI_SSID=""
WIFI_PSK=""
MQTT_HOST=""

die() { echo "make-card: $*" >&2; exit 1; }

usage() {
    cat <<'EOM'
usage: ./make-card.sh [options] <mountpoint-of-fat32-card>

  --wifi SSID          write wifi.conf so the camera joins that network
  --wifi-pass PSK      passphrase (otherwise you are prompted; prefer this over
                       putting it in the shell history)
  --mqtt HOST[:PORT]   copy the MQTT/Home Assistant example, pointing at HOST
  --no-build           skip the build and stage whatever is already built
  --console-only       stage only the shell hook (no camera stack)
  -h, --help           this text

Find the card with:  lsblk -o NAME,SIZE,FSTYPE,MOUNTPOINT
EOM
}

while [ $# -gt 0 ]; do
    case "$1" in
    --wifi)        [ $# -ge 2 ] || die "--wifi needs an SSID"; WIFI_SSID=$2; shift 2 ;;
    --wifi-pass)   [ $# -ge 2 ] || die "--wifi-pass needs a passphrase"; WIFI_PSK=$2; shift 2 ;;
    --mqtt)        [ $# -ge 2 ] || die "--mqtt needs a host"; MQTT_HOST=$2; shift 2 ;;
    --no-build)    DO_BUILD=0; shift ;;
    --console-only) CONSOLE_ONLY=1; shift ;;
    -h|--help)     usage; exit 0 ;;
    -*)            echo "make-card: unknown option $1" >&2; usage >&2; exit 2 ;;
    *)             [ -z "$CARD" ] || die "only one card path, not '$CARD' and '$1'"
                   CARD=$1; shift ;;
    esac
done
[ -n "$CARD" ] || { usage >&2; exit 2; }

# --- what the build needs --------------------------------------------------
# This script installs nothing and assumes no distribution. It looks for the
# tools it needs, on PATH or named explicitly, and stops with the list of what is
# missing. README.md says what each one is for and what a suitable package is
# called; installing them stays the operator's job.
need() { command -v "$1" >/dev/null 2>&1; }

TMPD=$(mktemp -d "${TMPDIR:-/tmp}/c220cc.XXXXXX")
trap 'rm -rf "$TMPD"' EXIT INT TERM

# A cross compiler is only the right one if it targets what the camera is:
# ARMv7, hard float. Distributions name the same compiler differently, and some
# gcc-*-gnueabi packages default to soft float, so every candidate is tried with
# the real flags instead of being trusted by its name.
cc_works() {
    printf 'int c220(void) { return 0; }\n' > "$TMPD/probe.c" || return 1
    "$1" -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
        -c -o "$TMPD/probe.o" "$TMPD/probe.c" >/dev/null 2>&1
}

pick_cc() {
    if [ -n "${CC:-}" ]; then
        if cc_works "$CC"; then echo "$CC"; return 0; fi
        echo "make-card: CC=$CC cannot build armv7 hard-float objects" >&2
        return 1
    fi
    for c in arm-linux-gnueabihf-gcc arm-suse-linux-gnueabi-gcc; do
        if need "$c" && cc_works "$c"; then echo "$c"; return 0; fi
    done
    if [ -n "${CROSS_COMPILE:-}" ] && cc_works "${CROSS_COMPILE}gcc"; then
        echo "${CROSS_COMPILE}gcc"; return 0
    fi
    return 1
}

missing=""
for t in python3 findmnt file md5sum; do
    need "$t" || missing="$missing $t"
done
if [ -n "$missing" ]; then
    die "missing tools:$missing
  staging needs python3, util-linux findmnt, file(1) and md5sum.
  See README.md, Requirements."
fi

if [ "$DO_BUILD" = 1 ]; then
    need go || die "missing tool: go
  c220rtsp is a Go program for linux/arm. See README.md, Requirements."
    CC_BIN=$(pick_cc) || die "no usable ARM cross compiler found.
  wanted: a gcc that targets armv7 hard float, either on PATH under one of the
  names the script knows, or named with CC=/path/to/gcc.
  See README.md, Requirements."
    export CC="$CC_BIN"
    echo "make-card: using $CC_BIN"
fi

# --- build -----------------------------------------------------------------
build() {
    echo
    echo "== $1"
    shift
    "$@" || die "build step failed: $*"
}

if [ "$DO_BUILD" = 1 ] && [ "$CONSOLE_ONLY" = 0 ]; then
    build "ptz_bin (PTZ over /dev/motor ioctls)" ./tools/ptz/build.sh
    build "mic_udp, ctl_probe, spk_alsa (freestanding, raw syscalls)" \
        ./tools/audio/build_mic.sh
    build "vid_probe (AIQ + V4L2 + VENC producer)" ./tools/video/build.sh vid_probe
    build "c220rtsp (RTSP + web UI + recording, static ARM)" \
        sh -c 'cd tools/rtsp && GOOS=linux GOARCH=arm GOARM=7 CGO_ENABLED=0 go build -o c220rtsp .'
elif [ "$DO_BUILD" = 1 ]; then
    build "ptz_bin (the shell hook probes it)" ./tools/ptz/build.sh
    build "spk_alsa (the shell hook probes it)" ./tools/audio/build_mic.sh
fi

# --- optional configuration ------------------------------------------------
# Written before staging so stage-card.sh copies the files in one pass and the
# card is complete when the script returns.
CONF=$(mktemp -d "${TMPDIR:-/tmp}/c220conf.XXXXXX")
trap 'rm -rf "$CONF" "$TMPD"' EXIT INT TERM

if [ -n "$WIFI_SSID" ]; then
    if [ -z "$WIFI_PSK" ] && [ -t 0 ]; then
        printf 'WiFi passphrase for %s: ' "$WIFI_SSID"
        stty -echo 2>/dev/null || true
        read -r WIFI_PSK
        stty echo 2>/dev/null || true
        echo
    fi
    {
        echo "# written by make-card.sh - the camera joins this network on boot."
        echo "# key=value, read by /mnt/sdcard/bin/wifi.sh; wpa_supplicant.conf wins"
        echo "# if both exist. Comment a line out with #."
        if [ -n "${COUNTRY:-}" ]; then echo "country=$COUNTRY"; fi
        echo "ssid=$WIFI_SSID"
        if [ -n "$WIFI_PSK" ]; then echo "psk=$WIFI_PSK"; fi
    } > "$CONF/wifi.conf"
    if [ -z "$WIFI_PSK" ]; then
        echo "make-card: wifi.conf has no passphrase - open network"
    fi
fi

if [ -n "$MQTT_HOST" ]; then
    case "$MQTT_HOST" in
    *:*) H=${MQTT_HOST%:*}; P=${MQTT_HOST##*:} ;;
    *)   H=$MQTT_HOST; P=1883 ;;
    esac
    cat > "$CONF/mqtt.json" <<EOM
{
  "host": "$H",
  "port": $P,
  "user": "",
  "pass": "",
  "prefix": "c220",
  "node": "c220",
  "discovery": "homeassistant",
  "interval": 30,
  "url": ""
}
EOM
    echo "make-card: mqtt.json written for $H:$P - fill in user/pass and \"url\""
    echo "           (\"node\" must be unique per camera on one broker)"
fi

# --- stage -----------------------------------------------------------------
echo
set -- "$CARD"
[ "$CONSOLE_ONLY" = 1 ] && set -- --console-only "$CARD"
"$HERE/tools/console-card/stage-card.sh" "$@" || die "staging failed"

if [ -d "$CARD" ]; then
    for f in wifi.conf mqtt.json; do
        [ -f "$CONF/$f" ] || continue
        cp -f "$CONF/$f" "$CARD/$f"
        echo "  staged $f"
    done
    sync
fi

cat <<'EOM'

Next:
  1. Eject the card, put it back in the camera, power it up.
     The card is the installation - nothing was written to flash.
  2. Wait ~40 s. Find the camera on your LAN (hostname eufy-*, or the address
     it got from DHCP; `ip neigh` and the router's client list both work).
  3. Open http://<camera>:8080/ for the live view, PTZ, snapshots and sound,
     and rtsp://<camera>:8554/cam0 for RTSP (VLC, Home Assistant, frigate...).
  4. No web UI? Read the newest results-*.txt and stack.log on the card - the
     boot hook writes what it saw there whether or not the stack came up.

Port 23 (telnet, root, no password) is open while iq.sh is on the card. Delete
iq.sh to remove the shell and keep the stack, or pull the card for stock.
EOM
