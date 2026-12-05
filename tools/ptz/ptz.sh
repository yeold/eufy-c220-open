#!/bin/sh
# ptz - drive the eufy C220 pan/tilt motors without the app.
#
# Runs the freestanding ARM binary built alongside this script (ptz_bin).
# Static, no libc, no PT_INTERP, so it works on the device's uClibc rootfs.
#
# Recovered from baize_eufy (PAL layer) + motor_drv.ko:
#   0x6d01 INIT          in : 92-byte config, 8 GPIOs at offsets 0x38..0x54
#   0x6d02 POSITION_GET  out: position
#   0x6d03 GO            in : 16 bytes {axis, ?, speed>=10, ?}
#   0x6d05 STOP          none
#   0x6d06 HOME          in : axis 0=h 1=v 2=both - drives into the stop
#   0x6d08 REMAIN_TIME   in/out: int
#   0x6d63 GET_VERSION   out: 4 bytes (1,3,4)
#
# Usage: ptz init | pos | stop | status | ver | home <0|1|2> | go <axis 0|1> <steps> [speed]

BIN="${PTZ_BIN:-$(dirname "$0")/ptz_bin}"

case "$1" in
    init)   "$BIN" init ;;
    pos)    "$BIN" pos ;;
    stop)   "$BIN" stop ;;
    status) "$BIN" status ;;
    ver)    "$BIN" ver ;;
    home)   "$BIN" home "${2:-2}" ;;
    go)     "$BIN" go "$2" "$3" "${4:-10}" ;;
    *)      echo "usage: ptz init|pos|stop|status|ver|home <0|1|2>|go <axis 0|1> <steps> [speed]" ;;
esac
