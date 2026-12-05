#!/bin/sh
# psu.sh - verified power control for the Odroid Smart Power v1 (bench PSU).
#
# The hardware has NO absolute on/off command, only a toggle (0x82), so the
# resulting state is the parity of toggles sent. Every verb here therefore
# reads the state back instead of trusting a blind toggle:
#
#   psu.sh status         print on|off|unknown
#   psu.sh data           print the voltage/current/power readout
#   psu.sh on             reach "on"  (no-op if already on)
#   psu.sh off            reach "off" (no-op if already off)
#   psu.sh cycle          verified off -> gap -> on
#   psu.sh boot-capture   cycle with the UART listener already running;
#                         writes reports/boot-<timestamp>.txt
#
# Needs sudo: /dev/hidraw0 is root-only. The udev rule in
# /home/user/repos/smartpowercli/udev/ removes that requirement.
set -eu

SPC=${SPC:-/home/user/repos/smartpowercli/build/smartpowercli}
UART=${UART:-/dev/ttyACM0}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
REPORTS=$REPO/reports

# Seconds to let the camera discharge between off and on, and to let the
# boot chain print after power-on.
DISCHARGE_S=${DISCHARGE_S:-3}
BOOT_WAIT_S=${BOOT_WAIT_S:-25}

spc() { sudo -n "$SPC" "$@"; }

state() {
    out=$(spc status 2>/dev/null) || { echo unknown; return 0; }
    case "$out" in
        *"Power output:   on"*)  echo on  ;;
        *"Power output:   off"*) echo off ;;
        *)                       echo unknown ;;
    esac
}

# Nudge the output towards $1, re-reading after each toggle. Returns non-zero
# if the requested state could not be reached within $2 attempts.
reach() {
    want=$1; tries=${2:-3}
    i=0
    while [ "$i" -lt "$tries" ]; do
        [ "$(state)" = "$want" ] && return 0
        spc onoff >/dev/null || return 1
        i=$((i + 1))
        sleep 1
    done
    [ "$(state)" = "$want" ]
}

cycle() {
    reach off 3 || { echo "psu: could not reach OFF" >&2; return 1; }
    sleep "$DISCHARGE_S"
    reach on 3  || { echo "psu: could not reach ON" >&2; return 1; }
    # status says on; data proves the load is really drawing
    spc data || return 1
}

case "${1:-}" in
    status) echo "$(state)" ;;
    data)   spc data ;;
    on)     reach on 3 && echo "on" ;;
    off)    reach off 3 && echo "off" ;;
    cycle)  cycle ;;
    listen)
        # Listen-only capture: for events we do not trigger ourselves, such as
        # the board's spontaneous reset after the vendor stack dies.
        #   psu.sh listen [seconds] [outfile]
        [ -r "$UART" ] || { echo "psu: $UART not readable" >&2; exit 1; }
        mkdir -p "$REPORTS"
        secs=${2:-60}
        out=${3:-$REPORTS/uart-$(date +%Y%m%d-%H%M%S).txt}
        stty -F "$UART" 115200 cs8 -cstopb -parenb raw -echo
        cat "$UART" >"$out" &
        listener=$!
        sleep "$secs"
        kill "$listener" 2>/dev/null || true
        wait "$listener" 2>/dev/null || true
        echo "capture: $out ($(wc -c <"$out") bytes)"
        ;;
    boot-capture)
        [ -r "$UART" ] || { echo "psu: $UART not readable" >&2; exit 1; }
        mkdir -p "$REPORTS"
        ts=$(date +%Y%m%d-%H%M%S)
        out=$REPORTS/boot-$ts.txt
        # raw 115200 8N1, listener first so nothing before power-on is missed
        stty -F "$UART" 115200 cs8 -cstopb -parenb raw -echo
        cat "$UART" >"$out" &
        listener=$!
        sleep 1
        cycle || { kill "$listener" 2>/dev/null || true; exit 1; }
        sleep "$BOOT_WAIT_S"
        kill "$listener" 2>/dev/null || true
        wait "$listener" 2>/dev/null || true
        echo "capture: $out ($(wc -c <"$out") bytes)"
        sha256sum "$out"
        ;;
    *)
        echo "usage: $0 status|data|on|off|cycle|boot-capture" >&2
        exit 2
        ;;
esac
