# C220 — working procedure: UART + testing modified firmware

Last updated: 2026-11-28
Status: **Part 1 (UART) has now been executed on hardware, 2026-11-28** — U-Boot
output captured, but Linux is silent because the boot kernel has no console
driver (see `memory-bank/uart.md`). The rest of the procedure (flashing, the
verification ladder) is still **unexecuted** and derived from static analysis of
`eufy_fw.bin` unless a line says otherwise. Treat those parts as a careful plan,
not a verified runbook.

This is the working procedure. `memory-bank/uart.md` has the UART background and
`memory-bank/verification.md` has the verification ladder; this document is the
order to do things in and the rules to follow while doing it.

---

# Part 0 — Guidelines

## G1. Get a shell before you flash anything — **but UART will not give you one**

This is the governing rule; everything else is cheaper once it holds.

**Correction (hardware, 2026-11-28): on stock firmware UART gives you the U-Boot
log and then nothing.** `/serial@20540000` is `status = "disabled"` in the boot
DTB and the boot kernel has no `fiq_debugger`/`ttyFIQ` driver, so
`console=ttyFIQ0` points at a device that does not exist. See the "Hardware
result" section of `memory-bank/uart.md`. So the shell this rule depends on has
to come from somewhere else:

- **Cheapest: the SD-card `iq.sh` hook.** `app.sh:101` copies
  `/mnt/sdcard/iq.sh` to `/tmp`, chmods it 777 and runs it **as root, on every
  boot, with no signature**. It needs no opening and no flash.
- **Interactive: enable busybox `telnetd` from `iq.sh`.** The applet ships and
  `app.sh:97` has `#telnetd &` commented out, which suggests it was used during
  development. Gives a shell over the LAN instead of log files.

A bad `home` image is **not recoverable via SD card**. `app.sh` lives in
`/home`, `RkLunch.sh` runs `cd /home/script && sh app.sh`, and the **recovery
ramdisk's** `RkLunch.sh` also runs `/home/script/app.sh`. If `/home` will not
mount, `S20linkmount` logs `"mount home error, skipping!"`, boots on, and the
update path never triggers — in normal *or* recovery mode.

So: establish a shell **via the card**, confirm it works, and keep a card that
can run `flashcp` before flashing anything. If you cannot get a shell at all,
you have no rollback and should not flash `home`.

## G2. Never connect the adapter's VCC

GND, TX, RX only. This removes the most common way people destroy a board, and
there is no upside — the camera powers itself.

## G3. Change one thing at a time, and keep a known-good image

Two independent risks: (a) the repack pipeline produces an image the kernel
cannot mount, (b) the content change breaks the apps. Prove (a) before touching
(b) — see G4.

Always keep the **original `home` image** on the SD card under another filename.
That is your rollback.

## G4. Prove the pipeline with an unmodified repack first

Repack the **untouched** tree, verify it extracts to identical content, and flash
that before flashing your modified image.

Honest pricing: this step carries the **same brick risk** as flashing your change,
because both replace `/home`. Its value is **diagnostic** — if it fails you know
the cause is the pipeline, not your edits. It reduces confusion, not risk. Only a
flash dump (or the console) actually reduces risk.

## G5. Never flash the boot chain casually

`env`, `idblock`, `uboot`, `boot` are in the actual boot path. A mistake there is
not recoverable by SD, console, or anything short of USB maskrom. Touch them
only with a verified dump in hand.

## G6. Write down the baseline before you change it

Before flashing, capture `cat /proc/mtd`, `mount`, `uname -a`, `ps`, `df -h`,
`free`. When the modified image misbehaves you need something to diff against,
and you will not remember.

## G7. The card is a test harness, not just a delivery vehicle

`app.sh` runs `/mnt/sdcard/iq.sh` as root, unsigned, on every boot. Use it to run
tests and write results back to the card. **Always `sync` before pulling the
card**, and always remove `update/` after a successful flash or the camera
reflashes and reboots forever.

## G8. Distrust every "should work" in this document

No ARM code from this project has ever run. The constants are verified, the
struct layouts are verified, the script logic is verified — the *device behaviour*
is not. A failure is more informative than the plan.

---

# Part 1 — Bench setup

## 1.1 What to buy

| item | spec | notes |
|---|---|---|
| USB-TTL adapter | **CP2102** or **CH340**, **3.3 V** | see warning below |
| jumper wires | dupont, ideally with a pogo or JST end | |
| multimeter | continuity + DC volts | for finding ground and TX |
| SD card | FAT32, small (≤32 GB) | the update path reads vfat |
| switchable PSU | **Odroid Smart Power v1** (bench, present) | `/dev/hidraw0`, CLI in `~/repos/smartpowercli`. **Toggle only** — see `memory-bank/power-control.md` before scripting it |

**Adapter warning.** Prefer CP2102/CH340 over FT232RL: FT232RL can be a
**3.3 V-only** part whose IO cannot tolerate being back-driven by the target.
Many **CH340 boards output 5 V on VCC** unless jumpered — check before trusting
it, and see G2 (you should not connect VCC anyway).

Never apply 5 V to a 3.3 V IO pin.

**On this bench the console is a J-Link OB VCOM (`/dev/ttyACM0`)**, not a
CP2102 (`/dev/ttyUSB0`), and it works — the full U-Boot log was captured
2026-11-28. Expect it to stop at `Starting kernel ...`: the stock kernel has no
console driver. Use `tools/console-card/` for a shell instead.

**On this bench the PSU is the camera's power source**, so "power-cycle" is a
scripted action, not a plug. It has **no absolute on/off command** — only a
toggle — and its CLI exits 0 even on failure. Both traps are documented in
`memory-bank/power-control.md`; a verified helper sketch lives there.

## 1.2 Console parameters

| parameter | value | source |
|---|---|---|
| UART | **UART0**, base `0x20540000` | `fiq-debugger` + `earlycon=uart8250,mmio32,0x20540000` |
| Baud | **115200 8N1** | `rockchip,baudrate = 115200` |
| Pins | **GPIO0_A5 / GPIO0_A6** (bank0 pins 5, 6), **mux 0** | `fiq-debugger` `pinctrl-0 = <23>` → `uart0m0-xfer-pins_fix` |
| Console device | `/dev/console` → `ttyFIQ0` — **driver absent from boot kernel** | `console=` in `/chosen` |
| Login | root shell via `/etc/inittab`, **unreachable on stock firmware** | `::respawn:-/bin/sh` |
| What you actually get | **U-Boot boot log only** (verified 2026-11-28) | hardware capture |

The mux-0 detail matters: the DTB also contains a plain `uart0m0-xfer-pins` group
at **mux 1**, which is a *different* pinmux. The console uses mux 0.

## 1.3 The RV1103B trap

Rockchip's own `rkbin` release notes (`RV1103B_EN.md`, 2025-10-10):

> "Weak pull up UART0M0 RX to prevent it from being switched to JTAG."

On this SoC family **UART0_M0 shares pins with JTAG**. If RX floats, the pins may
select JTAG and the console goes **completely silent** — not garbage, nothing.

If you get silence: add a **10 kΩ pull-up from RX to 3.3 V**, or hold RX high. Do
not leave RX disconnected, and do not put a series resistor on it.

## 1.4 Finding the pads

The firmware cannot tell you where they are, or whether they are broken out.

1. Open the camera base and inspect the main board.
2. Look for an unpopulated 4-pin header, or 3–4 exposed pads near the SoC.
   Silkscreen candidates: `UART`, `TX RX GND`, `J1`, `DEBUG`.
3. **Confirm ground first** with a multimeter on continuity: a candidate pad to a
   shield, a large plane, or a capacitor's negative terminal.
4. **Find TX without a scope**: UART TX idles at 3.3 V and is pulled low ~30% of
   the time at 115200 while booting, so a multimeter's DC average reads
   **slightly lower** on TX than on a truly idle-high pin. Crude but often
   decisive.
5. Do not trust a **C210** pinout without checking: C210 and C220 share a manual
   (`T8418N/T8419N`) but may not share board layout.

## 1.5 Wiring

```
camera TX  --------> adapter RX
camera RX  <-------- adapter TX
camera GND --------- adapter GND
                    adapter VCC: NOT CONNECTED
```

Cross TX/RX. Ground is mandatory. No VCC.

## 1.6 Opening the console

`screen` is installed on this host; `picocom`/`minicom` are not.

```sh
lsusb                       # adapter enumerated?
ls /dev/ttyUSB* /dev/ttyACM*   # ttyUSB* for CP2102/CH340; ttyACM* for a CDC bridge
screen /dev/ttyACM0 115200  # this bench: a J-Link OB VCOM, not a CP2102
```

**On the current bench the console is `/dev/ttyACM0`, not `/dev/ttyUSB0`** — the
connected bridge is a SEGGER J-Link OB (CDC-ACM). It works: the full U-Boot boot
log was captured on 2026-11-28 (`reports/c220-boot-log-*.txt`). **But expect the
log to stop at `Starting kernel ...` and never resume** — the stock kernel has no
console driver. See the "Hardware result" section of `memory-bank/uart.md` and
guideline G1 above; use the SD-card `iq.sh` hook for a shell instead.

`bootdelay=0`, so there is no U-Boot window — you will not get a prompt. On stock
firmware you will not get a kernel prompt either: the console is compiled out, so
expect the U-Boot log then silence. Treat the UART as a boot **observability**
channel (did it boot, which MTD failed, did the FIT verify), not a shell.

If you see a login prompt instead, use `root` / `rockchip`.

## 1.7 Sanity checks once you have a shell

Do this **before** flashing anything. It is your baseline (G6).

```sh
cat /proc/mtd                  # expect 14 partitions, per systemPatterns.md
mount | grep -E 'home|model|log|nvram'
uname -a
df -h
free
ps | head -30                  # baize_eufy should be running
dmesg | tail -40
```

Keep the output:

```sh
cat /proc/mtd > /mnt/sdcard/baseline-mtd.txt
mount        > /mnt/sdcard/baseline-mount.txt
ps           > /mnt/sdcard/baseline-ps.txt
sync
```

**If these checks fail, stop.** Do not flash a device that is not in a known-good
state — you lose the ability to tell your change apart from a pre-existing fault.

---

# Part 2 — Prepare the modified firmware

## 2.1 Build the two images

```sh
mkdir -p /tmp/fw && cd /tmp/fw
# 1. unmodified repack — proves the pipeline (G4)
#    home is mtd8 starting at 0x6f0000 = 7274496 bytes, which is NOT a multiple
#    of 1024, so carve with bs=1 (or use dd iflag=skip_bytes).
dd if=/path/to/eufy_fw.bin of=home-orig.sqfs bs=1 skip=$((0x6f0000)) \
   count=$((6656*1024)) status=none
unsquashfs -d root home-orig.sqfs
mksquashfs root home-plain.sqfs -comp xz -b 131072 -noappend -no-progress

# 2. modified: drop the apps appfs.sh already keeps disabled
cp -a root root-mod
rm -f root-mod/app/ai_eufy root-mod/app/record_eufy root-mod/app/embdb_eufy \
      root-mod/tools/push_muxer_baize root-mod/tools/webrtc_client
mksquashfs root-mod home-mod.sqfs -comp xz -b 131072 -noappend -no-progress
```

Measured: original 6633 KiB of 6656 KiB; after dropping those five apps,
4983 KiB — **1.6 MB free**.

Verify the carve before trusting it (this is the check that catches a bad offset):

```sh
unsquashfs -s home-orig.sqfs     # must report SQUASHFS 4:0, xz, block 131072
```

A wrong offset gives `FATAL ERROR: Can't find a valid SQUASHFS superblock`.

## 2.2 Verify offline — all of this must pass

```sh
# the plain repack must reproduce the original exactly
unsquashfs -d /tmp/a home-orig.sqfs
unsquashfs -d /tmp/b home-plain.sqfs
diff -rq /tmp/a /tmp/b && echo "pipeline reproduces the original exactly"

# the modified image must be mountable and correctly shaped
unsquashfs -s home-mod.sqfs
unsquashfs -d /tmp/c home-mod.sqfs && echo "extracts: $(find /tmp/c -type f | wc -l) files"

python3 - <<'EOF'
import struct
d=open('home-mod.sqfs','rb').read(96)
print('version  ', struct.unpack('<HH',d[28:32]), '(want (4, 0))')
print('compress ', struct.unpack('<H',d[20:22])[0], '(want 4 = xz)')
print('block    ', struct.unpack('<I',d[12:16])[0], '(want 131072)')
used=struct.unpack('<Q',d[40:48])[0]
print('used     ', used, 'of', 6656*1024,
      '-> fits' if used<=6656*1024 else '-> TOO BIG')
EOF
```

This cannot prove that **this kernel** mounts the image. That residual risk is
exactly why G1 exists.

## 2.3 Stage the cards

**Card A — plain repack (stage 1):**

```sh
./tools/sdupdate/mksdupdate.sh /mnt/sdcard home=/tmp/fw/home-plain.sqfs
./tools/sdupdate/simulate_write_to_flash.sh /mnt/sdcard
```

**Card B — modified image + test harness (stage 2):**

```sh
cp /tmp/fw/home-orig.sqfs /mnt/sdcard/home-orig.sqfs          # rollback (G3)
./tools/sdupdate/mksdupdate.sh /mnt/sdcard home=/tmp/fw/home-mod.sqfs
./tools/sdupdate/simulate_write_to_flash.sh /mnt/sdcard

mkdir -p /mnt/sdcard/bin
cp tools/ptz/ptz_bin tools/audio/spk_alsa /mnt/sdcard/bin/
```

`iq.sh` on the card (runs as root, every boot, unsigned):

```sh
#!/bin/sh
L=/mnt/sdcard/results-$(date +%s).txt
exec > $L 2>&1
echo "=== boot $(date) ==="
uname -a
echo "--- mounts ---"; mount
echo "--- mtd ---";    cat /proc/mtd
echo "--- df ---";     df -h
echo "--- ps ---";     ps
echo "--- ptz ---"
/mnt/sdcard/bin/ptz_bin ver
/mnt/sdcard/bin/ptz_bin init
/mnt/sdcard/bin/ptz_bin status
echo "--- audio ---"
/mnt/sdcard/bin/spk_alsa probe
sync
```

`iq.sh` is copied to `/tmp` and run from there, so reference the binaries by
their `/mnt/sdcard/bin/...` path (or copy them to `/tmp` inside the script).

---

# Part 3 — Test procedure

## 3.1 Stage 1 — plain repack, console open

Insert **Card A**, power on, **watch the console**.

| console shows | meaning |
|---|---|
| `mount -t squashfs /dev/mtdblock8 /home` then `succeed in mounting` | pipeline works; continue |
| `mount home error, skipping!` | **stop.** Repack incompatible. Recover from the console: `flashcp /mnt/sdcard/home-orig.sqfs /dev/mtdblock8` |
| boot stops earlier | not a `home` problem; investigate before continuing |

Then confirm the device is functionally normal, not merely booted:

```sh
mount | grep home        # squashfs from /dev/mtdblock8
ps | grep baize_eufy     # app running
```

and from outside: is it reachable in the eufy app / on the LAN?

Remove `update/` from the card before the next boot (G7).

## 3.2 Stage 2 — modified image

Insert **Card B**, power on, watch the console through flash and reboot. On the
next boot `iq.sh` writes `results-<epoch>.txt` to the card.

## 3.3 The verification ladder

Work down; the first failure localises the problem.

| # | check | command | expected | if it fails |
|---|---|---|---|---|
| 1 | boots at all | console | kernel log appears | not a `home` issue — recheck Part 1 |
| 2 | `/home` mounts | `mount \| grep home` | squashfs on `/dev/mtdblock8` | **unmountable** → console `flashcp` the original |
| 3 | app runs | `ps \| grep baize_eufy` | PID present | `app.sh` did not complete — check `dmesg` |
| 4 | space reclaimed | `unsquashfs -s` / `df` | 4983 KiB used | repack used different options |
| 5 | PTZ alive | `ptz_bin ver` | `1.3.4` | driver state; retry after `killall baize_eufy` |
| 6 | PTZ moves | `ptz_bin init` then `go 0 50` | camera physically moves | `GO` payload bytes [1],[3..15] are unverified — revisit |
| 7 | audio node | `spk_alsa probe` | opens, PVERSION prints | wrong `/dev/snd/pcmC?D0p` index |
| 8 | audio plays | `spk_alsa tone 3` | audible ~290 Hz | `HW_PARAMS` failed → change `RATE` (try 8000/48000), rebuild |

Steps 6 and 8 are **self-evidencing**: motion and sound need no instrumentation.
Trust your eyes and ears over any log.

## 3.4 Rollback procedures

In increasing order of badness.

**A. Image mounts but the app is broken** — from the console:

```sh
flashcp /mnt/sdcard/home-orig.sqfs /dev/mtdblock8
reboot
```

**B. Image does not mount** (`mount home error, skipping!`) — you are here
because G1 was followed:

```sh
ls /mnt/sdcard/home-orig.sqfs           # confirm rollback image is present
flashcp /mnt/sdcard/home-orig.sqfs /dev/mtdblock8
reboot
```

If `/mnt/sdcard` is not mounted either:

```sh
mkdir -p /mnt/sdcard
mount -t vfat /dev/mmcblk1p1 /mnt/sdcard
```

**C. No console, no boot** — USB maskrom (`memory-bank/hardware.md`):

```sh
rkdeveloptool ld                    # expect a 2207:110c device
rkdeveloptool rl 0 32768 dump.bin   # read the whole chip
rkdeveloptool wl <sector> <file>    # write idblock/uboot/boot back as needed
```

**D. Console works but the device is otherwise dead** — A and B still apply.
That is the best-case failure, and the reason for G1.

---

# Part 4 — Recording results

Keep it terse but complete; you will not remember which image was which.

```
Date:
Image sha256:      (of the .sqfs flashed)
Stage:             1 (plain) | 2 (modified)
Flash outcome:     flashed+rebooted | refused (version match / sig / size)
Boot 1 key lines:  (mount result, any errors)
Boot 2 key lines:
Results file:      results-<epoch>.txt
Ladder 1..8:       pass/fail + notes
Deviations:        (what you had to change — these are the useful bits)
```

Anything that contradicts this document belongs in `memory-bank/`. The
assumptions here are the thing most likely to be wrong.

---

# Appendix — quick reference

```
UART          UART0, 0x20540000, 115200 8N1, GPIO0_A5/A6 mux 0
Console       ttyFIQ0 -> /dev/console: NO DRIVER in boot kernel (U-Boot log only)
Shell         via /mnt/sdcard/iq.sh (root, unsigned, every boot) + telnetd
Recovery pw   root / rockchip
home          mtd8, 6656 KiB, SquashFS 4.0 xz block 131072, uid/gid 1000
Card trigger  /mnt/sdcard/update/version  (must differ from /home/version 2.2.1.3)
Test hook     /mnt/sdcard/iq.sh  (root, unsigned, every boot)
Rollback      flashcp /mnt/sdcard/home-orig.sqfs /dev/mtdblock8
Maskrom       rkdeveloptool ld / rl 0 32768 dump.bin
Dump check    sha256(fw[0:0x1000000]) = 178694425edbc9f1...f45092
```
