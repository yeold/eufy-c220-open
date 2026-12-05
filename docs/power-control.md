# Bench power control: Odroid Smart Power v1

Last updated: 2026-11-29
Status: **working.** `sudo -n` is now passwordless on this machine, so the PSU
is controllable: camera is powered **on** (5.010 V, ~0.076 A drawn) as of
2026-11-29 12:2x. The udev rule is still not installed, so every command needs
`sudo -n` (or install the rule to drop it). Upstream CLI bugs below were fixed
in `smartpowercli` commit `6e6e314` ("Fix device I/O and finish the CLI"):
`sp_open()` now returns `-errno`, and main exits non-zero on failure.

## Hardware

Connected 2026-11-28. USB tree (buried behind two hub levels):

```
Bus 001 Dev 011  1608:0182  Inside Out Networks [hex]   <- hub (2 port)
  Dev 012       1608:0186  hub (7 port)
    Dev 014     1366:0105  SEGGER J-Link OB        -> /dev/ttyACM0  (camera UART)
    Dev 016     04d8:003f  Microchip "Simple HID Device Demo"
                                                    -> /dev/hidraw0 (the PSU)
```

The PSU presents as a **generic Microchip HID demo device** (`04d8:003f`), not as
an Odroid VID/PID. That is why nothing in `lsusb` says "Odroid" — identify it by
`/dev/hidraw0` and its `ID_MODEL=Simple_HID_Device_Demo`, not by name.

Note `1608:0182`/`1608:0186` are **hubs**, not serial ports — there is still no
`/dev/ttyUSB*` on this machine. The only console is the J-Link's `ttyACM0`.

## Permissions

```
crw-------. 1 root root 244, 0 /dev/hidraw0
sudo -n true   -> rc 0   (passwordless, verified 2026-11-29)
```

`isac` still cannot open `/dev/hidraw0` directly, so **run everything as
`sudo -n`** (the CLI now exits 2 with a clear message instead of writing to
stdout and exiting 0). To drop the `sudo`: install the udev rule:

```
# /etc/udev/rules.d/60-odroid-smartpower.rules
KERNEL=="hidraw*", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="003f", MODE="0660", TAG+="uaccess", SYMLINK+="smartpower"
```

Verified the attributes actually match this device:

```
$ udevadm info -a -n /dev/hidraw0 | grep -A1 KERNEL==
    KERNEL=="hidraw0"  ATTRS{idProduct}=="003f"  ATTRS{idVendor}=="04d8"
$ cat /sys/class/hidraw/hidraw0/device/uevent
HID_ID=0003:000004D8:0000003F
HID_NAME=Microchip Technology Inc. Simple HID Device Demo
```

Then `sudo udevadm control --reload && sudo udevadm trigger`, replug.
`TAG+="uaccess"` grants the logged-in seat without a group. The `SYMLINK` gives
**`/dev/smartpower`**, which survives hidraw renumbering — worth using, because
the PSU hangs off two hub levels and `hidrawN` is not stable. (Untested here —
needs root once.)

## Protocol, and the toggle trap

```c
REQUEST_DATA      0x37   // read V, A, W, Wh
REQUEST_STARTSTOP 0x80   // toggle data logging
REQUEST_STATUS    0x81   // read {logging, on/off}
REQUEST_ONOFF     0x82   // TOGGLE power
REQUEST_VERSION   0x83
```

**There is no absolute "set on" or "set off" command.** `0x82` is a toggle, so
the resulting state depends on the *parity* of how many times it has been sent:

```
1x onoff -> OFF      2x -> ON      3x -> OFF
```

Consequences for automating a boot capture:

- **Never** issue one blind `onoff` as "turn it on". You may be turning it off.
- To reach a known state: read `status`, then toggle only if needed — but
  `status` is itself racy (see below), so **verify by reading `data` and
  checking voltage**, not by trusting the toggle.
- A power cycle is *at least two* toggles with a gap; the camera needs time to
  discharge, otherwise it may not see a real power-on reset.

## Bugs in the upstream CLI — **all fixed in commit `6e6e314`**

Kept for context, because any script written before that commit relied on
working around them, and the toggle trap below is a property of the *hardware*
firmware (V3.1), not of the CLI.

### 1. (was) `open_device()` returned `1` on failure — and `1` is stdout

Now `sp_open()` returns a negative errno and `main` prints the reason to stderr
and exits `2`. Confirmed 2026-11-29: running without permission prints
"Permission denied. Install udev/... or run with sudo." and exits 2.

### 2. (was) it always exited 0, even when nothing happened

Now non-zero on device/IO error. Still verify with `status`/`data` in scripts —
the device can answer nonsense and the CLI will faithfully report it.

```c
int fd = open(device_path, O_RDWR);
if (fd < 0) { ...; return 1; }   // caller checks `fd < 0`, never triggers
```

Observed with `/dev/hidraw0` (permission denied):

```
write(1, "\201\0\0\0", 4) = 4    <- the command byte 0x81 went to STDOUT
close(1)                   = 0    <- stdout CLOSED
```

So on any open failure the tool **writes the raw command byte into stdout and
closes fd 1**. Everything printed afterwards is silently lost ("Data:" output
went to a closed descriptor, `EBADF`).

### 2. It always exits 0, even when nothing happened

Same trace, `echo $?` → **0**. Unattended scripts cannot distinguish success
from "device not plugged in". Any wrapper must verify with `data`, not `$?`.

### 3. Two more, visible by reading:

- Argument-count error does `fprintf(stderr, ... argv[1])` — prints the *device
  path* where it means the command, so the message is misleading.
- `strncpy` into 12/12/12/12-byte buffers from offsets `buf[2..6]`,
  `buf[10..14]`, `buf[17..22]`, `buf[24..30]` — none NUL-terminated if the device
  returns a full-width field. Currently benign because the fields are 5/5/6/7
  chars, but it is one firmware revision away from reading past the buffer into
  `atof`.

**Do not "fix" these in the upstream repo without the user asking** — they are
recorded so that any script written here does the right thing regardless: always
read `status`/`data` back, never rely on exit codes.

## How to use it safely from a script

Because of the toggle trap, use it like this (needs `sudo -n` until the udev
rule is installed; output strings verified against the current CLI):

```sh
SPC=/home/user/repos/smartpowercli/build/smartpowercli
spc() { sudo -n "$SPC" "$@"; }

psu_state() {           # echo "on" or "off", or "unknown"
    out=$(spc status 2>/dev/null) || { echo unknown; return 1; }
    case "$out" in
        *"Power output:   on"*)  echo on  ;;
        *"Power output:   off"*) echo off ;;
        *)                      echo unknown ;;
    esac
}

psu_cycle() {           # one real OFF -> ON cycle
    want_off=1
    for _ in 1 2 3; do
        [ "$(psu_state)" = off ] && { want_off=0; break; }
        spc onoff; sleep 2
    done
    # if we never reached off, something is wrong - do not proceed blind
    [ "$want_off" = 1 ] && return 1
    sleep 3                       # let the camera discharge
    for _ in 1 2 3; do
        [ "$(psu_state)" = on ] && return 0
        spc onoff; sleep 2
    done
    return 1
}
```

This is a sketch, not shipped code — it is here so the next session does not
re-trip the toggle trap. It **verifies with `status`** even though the CLI now
exits non-zero on I/O errors, because a successful toggle says nothing about
the state you actually landed in.

## Open questions

- Does `/dev/hidraw0` survive a power cycle of the *hub*, or renumber? The PSU
  is behind two hubs; if anything re-enumerates, the hidraw index can change.
  Prefer a udev `SYMLINK+="smartpower"` with the rule above.
- Is `status` reliable while the load is switching, or does it lag? Unverified
  (could not open the device).
- Does the PSU's `data` readout show the camera's actual draw (a few hundred mA
  when booted, near zero when off)? **Answered 2026-11-29: yes** — powering the
  camera on gives 5.010 V / ~0.076 A (~0.427 W) steady, and `n/a` for
  current/power while off. So `data` is a usable "is it actually powered"
  check alongside `status`.
