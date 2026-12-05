# ptz — app-free pan/tilt control for the eufy C220

A 2.8 KB freestanding ARM binary that drives `/dev/motor` directly, rebuilt from
static analysis of `motor_drv.ko` and `baize_eufy`. No libc, no interpreter, no
dynamic dependencies — so it runs on the camera's uClibc rootfs even though we
have no uClibc toolchain here.

## Build

```
./build.sh              # -> ./ptz_bin  (2.8 KB, static, no PT_INTERP)
```

Needs a gcc that targets armv7 hard float: `arm-linux-gnueabihf-gcc`,
`arm-suse-linux-gnueabi-gcc`, or whatever yours is called via `CC=`. The full
list of build requirements is in `tools/release/README.md`.

Why `-nostdlib`: the host has only a glibc cross-compiler, and the device has
only uClibc. A glibc-linked ARM binary would carry
`PT_INTERP /lib/ld-linux-armhf.so.3`, which does not exist on the camera. This
binary issues raw `svc 0` syscalls instead, so it depends on nothing.

Two build gotchas that cost time:
- `-lgcc` fails: libgcc's `__aeabi_idivmod` pulls in `raise()`, i.e. libc.
  Fixed by removing all integer division — `div10_()` uses a `umull` magic
  constant (`0xCCCCCCCD >> 35`, verified exact over the full 32-bit range).
- `_start` cannot `return`; `lr` is not a valid return address at process entry.
  It exits via `exit_group` (r7=248).

## The recovered protocol

`motor_ioctl` in `motor_drv.ko` masks `(cmd >> 8) & 0xff`, rejects anything that
is not `0x6d`, then switches on the low byte.

| cmd | name | direction | payload |
|---|---|---|---|
| `0x6d01` | INIT | in | **92 bytes** (0x5c) |
| `0x6d02` | POSITION_GET | out | position |
| `0x6d03` | GO | in | **16 bytes** |
| `0x6d05` | STOP | — | none (`r2=0`) |
| `0x6d06` | GET_STATUS | out | status |
| `0x6d08` | RUNNING_REMAIN_TIME | in/out | int — **never called by `baize_eufy`** |
| `0x6d63` | GET_VERSION | out | 4 bytes → `1.3.4` |

### INIT payload layout (the part that was hard)

`baize_eufy` builds a config struct at `sp+0x10`, then at `0x21b6ac` copies:

```
str ip,[r3,#0x40]  /  str r0,[r3,#0x50]     swap  (+0x40) <-> (+0x50)
str r1,[r3,#0x44]  /  str r2,[r3,#0x54]     swap  (+0x44) <-> (+0x54)
```

and INIT then copies memory `+0x38 … +0x38+0x5c` (92 bytes). So the payload's
ints 7..14 are eight GPIO numbers grouped as four per axis:

```
payload int[7..10]  = 72, 73, 74, 75   horizontal
payload int[11..14] = 68, 69, 70, 71   vertical
```

Those match `config/tl_motor.json`'s `gpioBlack/Yellow/Brown/Blue` exactly
(H: 72,73,74,75  V: 68,69,70,71), which is the cross-check that confirms the
layout. The 8-init/8-swap structure is consistent with the driver calling
`motor_gpio_init()` eight times (offsets +0x38,+0x40,+0x48,+0x50 and
+0x3c,+0x44,+0x4c,+0x54).

### GO payload

16 bytes; `baize_eufy` at `0x21bb2c` loads `int[2]`, clamps it to `>= 10`, stores
it back, then issues the ioctl. So byte[2] is a speed/rate field.

```
byte[0] = axis      0 = horizontal, 1 = vertical
byte[2] = speed     clamped to >= 10 by the app
```

**Unverified:** bytes [1] and [3..15] are zero-filled by this tool. The app's
source for byte[1] and the true meaning of the field at `int[3]` were not
recovered. If `go` does nothing on hardware, this is the first thing to revisit.

## Usage on the device

```
# from a root shell (UART console, or the /mnt/sdcard/iq.sh hook)
chmod +x /tmp/ptz_bin
/tmp/ptz_bin ver          # expect 1.3.4
/tmp/ptz_bin init         # initialise GPIOs from the embedded config
/tmp/ptz_bin status
/tmp/ptz_bin pos
/tmp/ptz_bin go 0 50      # horizontal, speed 50
/tmp/ptz_bin stop
```

Or via `ptz.sh`, which wraps the same thing.

## Verification done here (no camera)

`python3 verify_protocol.py` — all checks pass:

- every command encodes as type `0x6d` with a subcmd the driver actually
  dispatches (1,2,3,5,6,8,99)
- INIT payload is exactly 92 bytes and the GPIOs land at int[7..14]
- GO speed clamps to >= 10 as the app does
- a live `ioctl()` on a regular fd returns `-1/ENOTTY`, proving the cmd/arg pass
  through the kernel intact

Also verified: `div10_` is exact for all 32-bit inputs, formatting round-trips
against `str()`, and the ELF has **0** NEEDED entries and **0** PT_INTERP.

## What is NOT verified

- Nothing has run on ARM. There is no `qemu-arm` here and no camera attached.
- Whether `MOTOR_DRV_CMD_GO` interprets the speed byte at position 2 (inferred
  from the clamp, not proven).
- Whether `init_cfg[0]`/`[1]` (motor count/index) should be 1/1 — chosen from
  the driver's "invalid motor index!" check and the two-axis JSON, not observed.
- If `baize_eufy` is running, it holds `/dev/motor` open. The driver serialises
  ioctls, so this should coexist, but PTZ may fight the app's own logic. Test
  with `baize_eufy` stopped if behaviour looks odd.

## Fallback that needs no reverse engineering

The motors are plain GPIO steppers. If the ioctls misbehave, `/sys/class/gpio`
lets you step them from a shell loop once you know the pin mapping (68-75).
Cruder, but it depends on no recovered struct at all.

## CORRECTION (full re-disassembly, see `motor_drv_re.md`)

Three claims above are wrong and were the reason nothing moved on hardware:

1. **GPIOs are at INIT int[14..21], not int[7..14]**, and they are interleaved
   per winding: `+0x38 H72, +0x3c V68, +0x40 H73, +0x44 V69, +0x48 H74,
   +0x4c V70, +0x50 H75, +0x54 V71`. The driver `_copy_from_user`s the 92
   bytes straight onto `g_motor_status`, so `payload[k] == *(int*)(base+4k)`;
   per-axis fields are int pairs (axis 0 at `+off`, axis 1 at `+off+4`).
   The old layout left seven of the eight real GPIO slots at 0, so the driver
   drove GPIO 0 and the motor could not turn — while `INIT` still returned 0,
   because `motor_ioctl` ignores every `motor_gpio_init()` result.
2. **GO speed is `int[2]` (a 32-bit percentage), not a byte at `[2]`/`[1]`.**
   `pps = min(int[2] * INIT_int[2] / 100, 200)`; `period_ns = 1e9 / pps`.
   If either factor is 0 the period is 0, `motor_timer_fn` returns 0, the
   hrtimer is **not** re-armed and exactly one pulse is emitted per GO call.
   The old payload put the speed in `int[1]`, whose low byte only feeds the
   homing-direction flag `+0x5d`, leaving `int[2] == 0`.
3. **`int[0]`/`int[1]` are the per-axis travel limits in steps**, not a motor
   count/index. They clamp the position counter and gate motion: `position==0`
   silently refuses negative moves, `position>=limit` silently refuses positive
   ones (`motor_ioctl` still returns 0). `int[22]` is `moveMode`.

`0x6d06` is HOME (not GET_STATUS); `0x6d02` returns `{0x5f,0x60,0,0,pos_h,pos_v}`
where the two bytes are the coil-output-enable flags, and `0x6d04` (20 bytes,
absolute dual-axis move) was missed entirely.
