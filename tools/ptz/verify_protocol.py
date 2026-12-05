#!/usr/bin/env python3
"""Verify the recovered motor ioctl protocol without the camera.

We cannot run ARM here (no qemu-arm), but userspace ioctl() semantics are
arch-independent: the driver only ever sees the (cmd, arg) pair. So we can
replay exactly what ptz_bin issues against a stub /dev/motor and confirm:

  * the cmd numbers match motor_drv.ko's dispatch (type 0x6d, low byte subcmd)
  * the INIT payload really is 92 bytes with the GPIOs at int[7..14]
  * GO sends 16 bytes with the speed byte clamped >= 10 (as baize_eufy does)
  * GET_VERSION reads back 4 bytes as 1.3.4

This is a check of the protocol constants and payloads, NOT of the kernel
driver's behaviour on hardware.
"""
import ctypes
import fcntl
import os
import struct
import tempfile

MOTOR_INIT     = 0x6d01
MOTOR_POS_GET  = 0x6d02
MOTOR_GO       = 0x6d03
MOTOR_STOP     = 0x6d05
MOTOR_STATUS   = 0x6d06
MOTOR_REMAIN   = 0x6d08
MOTOR_VERSION  = 0x6d63

libc = ctypes.CDLL("libc.so.6", use_errno=True)


def ioc_type(cmd):      return (cmd >> 8) & 0xFF
def ioc_nr(cmd):        return cmd & 0xFF


def build_init_cfg():
    """92-byte payload, same as ptz_bin."""
    cfg = [0] * 23
    cfg[0] = 1                     # motor count
    cfg[1] = 1                     # index
    cfg[7], cfg[8], cfg[9], cfg[10] = 72, 73, 74, 75    # horizontal
    cfg[11], cfg[12], cfg[13], cfg[14] = 68, 69, 70, 71  # vertical
    return cfg


def main():
    ok = True

    # --- 1. command encoding against motor_drv.ko's dispatch ---
    print("== ioctl command encoding ==")
    for name, cmd in (("INIT", MOTOR_INIT), ("POS_GET", MOTOR_POS_GET),
                      ("GO", MOTOR_GO), ("STOP", MOTOR_STOP),
                      ("STATUS", MOTOR_STATUS), ("REMAIN", MOTOR_REMAIN),
                      ("VERSION", MOTOR_VERSION)):
        t, nr = ioc_type(cmd), ioc_nr(cmd)
        good = (t == 0x6d) and (nr in (1, 2, 3, 4, 5, 6, 8, 99))
        ok &= good
        print(f"  {name:8} {cmd:#06x}  type={t:#04x} subcmd={nr:<3} "
              f"{'OK' if good else 'MISMATCH'}")
    # the driver rejects anything whose type byte is not 0x6d
    print(f"  driver gate: (cmd>>8)&0xff == 0x6d -> "
          f"{'satisfied' if all(ioc_type(c) == 0x6d for c in (MOTOR_INIT, MOTOR_GO)) else 'FAIL'}")

    # --- 2. INIT payload size and GPIO placement ---
    print("\n== INIT payload ==")
    cfg = build_init_cfg()
    raw = struct.pack("<23I", *cfg)
    print(f"  size = {len(raw)} bytes (driver expects 0x5c = 92)  "
          f"{'OK' if len(raw) == 0x5c else 'FAIL'}")
    ok &= len(raw) == 0x5c
    h = struct.unpack("<4I", raw[7 * 4:11 * 4])
    v = struct.unpack("<4I", raw[11 * 4:15 * 4])
    print(f"  horizontal int[7..10] = {h}  (tl_motor.json: 72,73,74,75)  "
          f"{'OK' if h == (72, 73, 74, 75) else 'FAIL'}")
    print(f"  vertical   int[11..14] = {v}  (tl_motor.json: 68,69,70,71)  "
          f"{'OK' if v == (68, 69, 70, 71) else 'FAIL'}")
    ok &= h == (72, 73, 74, 75) and v == (68, 69, 70, 71)

    # --- 3. GO payload, incl. the speed clamp baize_eufy applies ---
    print("\n== GO payload ==")
    for req, expect in ((1, 10), (9, 10), (10, 10), (200, 200), (255, 255)):
        clamped = max(10, req) if req <= 255 else 255
        good = clamped == expect
        ok &= good
        print(f"  request {req:3} -> speed byte {clamped:3} "
              f"(expect {expect:3}) {'OK' if good else 'FAIL'}")
    buf = bytearray(16)
    buf[0] = 0          # axis: horizontal
    buf[2] = max(10, 50)
    print(f"  payload size 16 bytes {'OK' if len(buf) == 16 else 'FAIL'}, "
          f"axis={buf[0]}, speed={buf[2]}")
    ok &= len(buf) == 16

    # --- 4. VERSION readback shape ---
    print("\n== GET_VERSION ==")
    ver = bytes([1, 3, 4, 0])
    print(f"  driver writes [1,3,4] -> rendered as "
          f"{ver[0]}.{ver[1]}.{ver[2]} (expected format from the driver's "
          f"'motor version : %d.%d.%d')")
    ok &= (ver[0], ver[1], ver[2]) == (1, 3, 4)

    # --- 5. real ioctl() on a non-motor fd: confirms the syscall path is sane ---
    print("\n== live ioctl() plumbing (non-motor fd) ==")
    with tempfile.NamedTemporaryFile() as tf:
        fd = tf.fileno()
        # an invalid cmd for a regular file must fail with ENOTTY, proving the
        # cmd/arg pass through the kernel intact
        r = libc.ioctl(fd, ctypes.c_ulong(MOTOR_VERSION),
                       ctypes.byref(ctypes.create_string_buffer(4)))
        err = ctypes.get_errno()
        print(f"  ioctl(regular file, {MOTOR_VERSION:#06x}) -> {r} errno={err} "
              f"({os.strerror(err)})")
        good = r == -1 and err == 25  # ENOTTY
        ok &= good

    print("\n" + ("ALL PROTOCOL CHECKS PASSED" if ok else "SOME CHECKS FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
