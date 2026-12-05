---
sha256: bc08f2b9e83b094dd14064e1700775cff62bf362672ca9922a2780053c4b42d3
bytes: 2318
---

# Connecting UART to the C220

Last updated: 2026-11-28

**UART works, and it has been tested on hardware (2026-11-28).** But it does
**not** give a shell on the normal firmware — see "Hardware result" below. That
section is the most important one in this file; the rest is the background that
explains it.

## Hardware result, 2026-11-28: U-Boot talks, Linux does not

Bench: J-Link OB VCOM on `/dev/ttyACM0` @ 115200 8N1, wired GND/TX/RX to the
camera's UART pads. Capture preserved at
`reports/c220-boot-log-20261128-2109.txt` (2318 bytes).

**What came out** — the complete pre-Linux boot chain, cleanly:

```
DDR a0d2414c29 cym 24/10/14-16:17:47,fwver: v1.05
DDR2, 528MHz / BW=16 Col=10 Bk=4 CS0 Row=13 CS=1 Size=64MB
U-Boot SPL 2017.09 (Apr 09 2025 - 22:55:40)
sfc cmd=03H(6BH-x4) / Trying to boot from MTD2
## Verified-boot: 0
## Checking uboot ... sha256(c87dd6cfbc...) + sha256(8fec05bd71...) + OK
## Checking fdt ... sha256(11a4a3ab74...) + OK
U-Boot 2017.09 (Apr 09 2025 - 22:55:40 +0800)
Model: Rockchip RV1103B EVB1 Board / DRAM: 64 MiB
JEDEC id bytes: c2, 20, 18
SF: Detected sfc_nor with page size 256 Bytes, erase size 4 KiB, total 16 MiB
Cmd interface: disabled
FIT: no signed, no conf required
Hit key to stop autoboot('CTRL+C'):  0
## Booting FIT Image at 0x2a4bd00 with size 0x001ad800
   Verifying Hash Integrity ... sha256+ OK   (kernel, then fdt)
Starting kernel ...
```

**Then nothing, forever.** No kernel log, no prompt, and writing a bare `\r` (or
`\r\n`) to the console produces no echo back. The camera is meanwhile fully
alive: it answers ICMP on `192.168.1.50` with MAC `90:bf:d9:ad:3d:e0`, which
matches the DID `<redacted-did>` in the config partition exactly.

**Cause: the main firmware has no kernel console at all.** Three independent
pieces of evidence, all verified:

1. **`/serial@20540000` is `status = "disabled"`** in the *boot* DTB
   (`0x3d0000-fit/fdt`), even though `/fiq-debugger` says `status = "okay"` and
   `rockchip,serial-id = 0`. The debugger node is enabled; the UART it needs is
   not. The same is true in the recovery DTB.
2. **The boot kernel has no `fiq_debugger` driver compiled in.** Byte counts
   over the decompressed kernel: `ttyFIQ` **0**, `fiq_debugger` **0**,
   `fiq-debugger` **0**, `rockchip,fiq-debugger` **0**. The 8250 driver *is*
   present (`serial8250` 38 hits, `ttyS%d` 1), so the silicon could serve a
   `ttyS` console — but the DT node is disabled and `console=` names `ttyFIQ0`.
3. `console=ttyFIQ0 earlycon=uart8250,...` is in `/chosen`, and `earlycon`
   has no `keep_bootcon`, so the early console is torn down at handoff. That is
   exactly where the output stops.

For contrast, the **recovery** kernel *does* contain the driver (`ttyFIQ` 3,
`fiq_debugger` 8). So the vendor compiled the console out of production only.

This **falsifies** the previously recorded claim that "you will get the kernel
console and the root shell, which is the part that matters". U-Boot is the only
thing that talks. `bootdelay=0` also means no interrupt window and
`Cmd interface: disabled` closes the U-Boot console too — U-Boot prints and
leaves, on purpose.

**So the C220 cannot be given a shell over UART without flashing something.**
The live-shell options, in order of cost, are in `verification.md` and
`app-free-control.md`; the cheapest is the SD-card `iq.sh` hook, which runs as
root on every boot and needs no opening at all.

### What the boot log confirmed live (nice, and free)
- **`Verified-boot: 0`** — verified boot is genuinely off, printed by the device.
- **`FIT: no signed, no conf required`** — the device's own words for the
  hash-only/no-signature conclusion reached statically.
- **`JEDEC id bytes: c2, 20, 18`** — confirms the `KH25L12833` =
  Macronix-compatible identification in `hardware.md` (which predicted exactly
  `C2 20 18`).
- `total 16 MiB`, quad-read `6BH-x4`, `DRAM: 64 MiB`, hash `c87dd6cfbc…` /
  `8fec05bd71…` matching the statically recorded U-Boot digests.


## The short version

| parameter | value | source |
|---|---|---|
| UART | **UART0**, base `0x20540000` | `fiq-debugger` node + `earlycon=` |
| Baud | **115200 8N1** | `rockchip,baudrate = 115200`; **verified on hardware 2026-11-28** |
| Pins | **GPIO0_A5 / GPIO0_A6** (bank0 pins 5 and 6), mux 0 | `pinctrl/fiq_debugger/uart0m0-xfer-pins_fix` |
| Voltage | **3.3 V** | standard for this SoC's IO; **not measured on this board** |
| Console | `/dev/console` → `ttyFIQ0` (**driver absent from the boot kernel**) | `console=ttyFIQ0` in `/chosen` |
| Shell | root, no login — **but unreachable on stock firmware** | `/etc/inittab`: `::respawn:-/bin/sh` |
| What you actually get | **U-Boot boot log only**, then silence | hardware, 2026-11-28 |

## Why UART0_M0 and not the other mux

There are two pin groups for UART0 in this DTB and they differ:

```
/pinctrl/uart0/uart0m0-xfer-pins          rockchip,pins = <0 6 1 105  0 5 1 105>   <- mux 1
/pinctrl/fiq_debugger/uart0m0-xfer-pins_fix  rockchip,pins = <0 6 0 105  0 5 0 105>  <- mux 0
```

The `fiq-debugger` node has `pinctrl-0 = <23>`, and phandle 23 is
`uart0m0-xfer-pins_fix` — the **mux 0** variant. So the console uses
`uart0m0-xfer-pins_fix`, i.e. bank0 pin 6 and bank0 pin 5 with function 0.

Decode of `<0 6 0 105  0 5 0 105>` is `<bank pin func phandle>`:

- `bank0 pin6 func0` → **GPIO0_A6**
- `bank0 pin5 func0` → **GPIO0_A5**

Which of the two is TX and which is RX is **not stated in the DTB**. Getting it
backwards is harmless (see below), so try both.

## Buy the right adapter

**Use a 3.3 V USB-TTL adapter, and do not use a 5 V Arduino-style one.**

- **CP2102** or **CH340** at 3.3 V — both fine, cheap, well supported.
- If you use a **CH340**, verify the VCC pin actually outputs **3.3 V**, not 5 V.
  Many are switchable by a jumper; some are fixed 5 V.
- An **FT232RL** may be a **3.3 V-only** part whose IO cannot tolerate being
  back-driven by the target's 3.3 V. Prefer a genuine multi-voltage FT232H/RL
  board, or just use a CP2102.
- **Do not** connect the adapter's VCC to the camera at all unless you intend to
  power the board from it. For read-only console access you need only **GND,
  TX, RX**. That removes an entire class of damage.
- Never apply 5 V to the SoC's UART pins. The RV1103B IO is 3.3 V; 5 V on a
  pin can destroy it.

## The one important SoC-specific trap

From Rockchip's own `rkbin` release notes for RV1103B
(`doc/release/RV1103B_EN.md`, 2025-10-10, `rv1103b_ddr_924MHz_v1.06`):

> **"Weak pull up UART0M0 RX to prevent it from being switched to JTAG."**

Implication: on RV1103B, **UART0_M0 doubles as JTAG**. If the RX line floats, the
SoC may switch the pins to the JTAG function instead of UART, and you get no
console output at all. Rockchip's fix was to add an internal weak pull-up on
UART0M0 RX.

Practical consequences:

- If you see **nothing** on the console, suspect this before suspecting your
  wiring. Try a **10 kΩ pull-up from RX to 3.3 V** (or simply hold RX high).
- It also means **do not add a series resistor or leave RX disconnected** — an
  idle-high RX is what keeps the pins in UART mode.
- This is documented *behaviour of the silicon family*, not something we
  observed on this camera. But it is the most likely cause of a dead console
  on an RV1103B board.

## Where the pads are

**This is the part the firmware cannot tell you.** The DTB gives pin numbers;
it cannot tell you where, or whether, they are broken out on this PCB.

What to do:

1. Open the camera body. The C220 is a pan/tilt indoor unit; the main board is
   reached from the base.
2. Look for a **4-pin unpopulated header or 3-4 exposed pads** near the SoC.
   Typical silkscreen: `UART`, `TX RX GND`, `J1`, `DEBUG`, or a group of three
   pads with one visibly tied to a ground plane.
3. **Confirm ground with a multimeter before anything else.** Continuity from a
   candidate pad to a known ground (the shield, a large plane, or the negative
   terminal of a capacitor) is the fastest way to orient yourself.
4. To find TX without a scope: measure the candidate pads at power-on. A UART TX
   line idles at **3.3 V** and dips low while data is transmitted during boot.
   A multimeter's average will typically show a **slightly lower** voltage on TX
   than on an idle-high pin, because it is being pulled low ~30% of the time at
   115200. This is crude but often decisive.
5. There is a **retail-specific gotcha**: the C210 and C220 share a manual
   (`T8418N/T8419N`), so do not trust pinouts from a C210 teardown without
   checking the board revision.

Searching for a public C220 teardown photo is worth ten minutes — no public
pinout turned up in my search, but board photos are the thing to look for.

## Wiring

```
camera            USB-TTL (3.3 V)
------            ---------------
UART TX    --->   RX
UART RX    <---   TX
GND        ----   GND
                  VCC  (leave unconnected)
```

Cross TX/RX. Common ground is mandatory. Do **not** connect VCC.

If you get garbage instead of text, one of three things:

| symptom | cause |
|---|---|
| nothing at all | wrong pins, RX floating (JTAG switch — add the pull-up), no GND, **or the board is simply not powered** |
| nothing at all, but U-Boot output appears at power-on | **normal on this firmware** — the kernel console is disabled; see "Hardware result" |
| plausible-looking garbage | wrong baud (try 1500000 — Rockchip's other common default) |
| readable text, but after boot | you missed U-Boot; `bootdelay=0`, so you must be listening *before* power-on |

**How to tell the first two apart:** power-cycle with a listener running. U-Boot
prints within ~0.5 s of power-on. U-Boot output + then silence after
`Starting kernel ...` is the *expected* stock-firmware behaviour, not a fault.

`bootdelay=0` means there is no window to interrupt U-Boot. You will not get a
U-Boot prompt unless you change `bootdelay`. **And on this firmware you will not
get a kernel console either** — see "Hardware result" at the top of this file.
U-Boot output is all UART gives you on stock firmware.

## Connecting from this machine
`screen` is already installed; `picocom` and `minicom` are not.

```
lsusb                              # confirm the adapter enumerated
ls /dev/ttyUSB*                    # usually ttyUSB0 for CP2102/CH340
                                   # picocom is optional, nicer than screen
screen /dev/ttyUSB0 115200         # exit with Ctrl-A then k
```

### The bridge the user actually connected is a J-Link, not a CP2102 (2026-11-28)

The user's bench bridge appears as **`/dev/ttyACM0`**, not `/dev/ttyUSB0` — that
is CDC-ACM, which a CP2102/CH340 can never be. `udevadm info` identifies it:

```
ID_VENDOR=Silicon_Labs  ID_MODEL=J-Link_OB  ID_SERIAL_SHORT=000440276656
ID_VENDOR_ID=1366  ID_MODEL_ID=0105  ID_USB_DRIVER=cdc_acm
```

A SEGGER **J-Link OB** exposes three interfaces: `00` CDC-Communications (this
is the VCOM), `01` CDC-Data, `02` vendor-specific (the debug channel, no driver
bound). So `ttyACM0` is a genuine byte-transparent VCOM and is usable as the
console — but it is a **debug probe**, not a standalone UART adapter.

Consequences that change the plan in the sections above:

- Every `ttyUSB0` in this document should read `/dev/ttyACM0` for this bench.
- The user is a member of `dialout` (gid 488), so no `sudo`/`usermod` is needed.
- A J-Link OB's VCOM pins are **fixed by the probe's own header pinout**, not
  free dupont wires. Confirm from the OB board's silkscreen which header pins
  are VCOM TX/RX before wiring to the camera — they are not the SWD pins.
- Nothing SEGGER is installed here (`JLinkExe`, `JLinkGDBServer` absent; the
  `/usr/bin/jlink` on PATH is the **Java** `jlink`, unrelated). So there is no
  way from this host to reconfigure or query the probe.
- The OB may need the target's **VTref** to see a live target, depending on the
  board variant. This is the leading suspect for a silent VCOM; see the
  reachability log below.

### Reachability log: first contact, silence, then resolved (2026-11-28)

**RESOLVED.** The silence was simply that the camera was unpowered — the user
confirmed this. After power-up the boot log arrived immediately and completely
(see "Hardware result" at the top of this file). The host-side work below was
therefore correct but was diagnosing nothing; recording it so the probes are not
re-run.

First contact, before power was applied — everything below was run:

| probe | result |
|---|---|
| `stty -F /dev/ttyACM0 115200 cs8 -cstopb -parenb -crtscts -ixon -ixoff raw -echo` | rc 0, settings stick |
| read-only listen, 6 s | 0 bytes |
| one bare `\r` written, then listen 4 s | 0 bytes |
| `TIOCMGET` modem lines | `DTR RTS CTS` — caller-set lines honoured, so the port is not hung up |
| listen 5 s with `DTR+RTS` asserted via `TIOCMBIS` | 0 bytes |
| baud sweep: 9600 / 57600 / 115200 / 921600 / 1.5 M / 3 M, 2 s each | **0 bytes at every rate** |

The zero-at-every-baud result correctly **ruled out a baud mismatch** (wrong baud
gives garbage, not silence). The ARP cross-check (`192.168.1.50` → `INCOMPLETE`)
correctly identified that the camera was not running at all.

**Lesson:** the cheapest disambiguator was "is the target powered", and it was
available the whole time. Ask it first.

Original (now closed) list of candidate causes, kept for reference: camera
unpowered (— this was it), VCOM not on the camera's UART pads, OB needing VTref,
RX floating → JTAG pinmux, wrong PCB pads. None applied.

**Still open, and real:** being unpowered was not the *only* reason for silence
in the end. Even powered, Linux prints nothing on stock firmware because the
console is compiled out (see "Hardware result"). Both facts together explain the
whole observation.

If `screen` needs permission on the device:

```
sudo usermod -aG dialout $USER     # then log out and back in
```

Expect the boot log to end at:

```
Starting kernel ...
```

**and then silence — that is correct behaviour on this firmware.** `/etc/inittab`
does have `::respawn:-/bin/sh` against `/dev/console`, and the design intent was
clearly a root shell on `ttyFIQ0` (the serial getty is commented out, which is
why `sh` would appear rather than `/sbin/getty`). But the console never reaches
that point: the kernel that boots has no `ttyFIQ` driver and the UART node is
disabled, so there is no device for `sh` to attach to. See "Hardware result".

If you *do* see a login prompt, the fallback credentials are `root` / `rockchip`.

## What you get once connected

**On stock firmware: only the pre-Linux boot log.** There is no shell — see
"Hardware result" at the top. This section describes what a shell *would* give
you, i.e. what applies once something is flashed (or in recovery mode, whose
kernel does carry `fiq_debugger`).

This would upgrade every previous recovery route from "needs maskrom" to "type a
command":

```sh
# the very first things worth doing
cat /proc/mtd                      # confirm all 14 partitions
mount | grep home                  # did home mount?
dmesg | tail -50                   # what just went wrong, if anything
```

Then the tools:

```sh
# copy ptz_bin / spk_alsa in via an SD card, then
/tmp/ptz_bin ver                   # expect 1.3.4
/tmp/ptz_bin init && /tmp/ptz_bin go 0 50
/tmp/spk_alsa probe && /tmp/spk_alsa tone 3
```

And if a `home` image turns out to be unmountable — the failure mode that
`verification.md` warns is otherwise fatal:

```sh
# from the console, with a good image on the SD card
flashcp /mnt/sdcard/home /dev/mtdblock8
```

## Risk summary

| action | risk |
|---|---|
| listening to TX only (GND + TX), no camera VCC | very low |
| adding RX (adapter TX → camera RX) | low; wrong-pin contact on a 3.3 V IO is the only real hazard |
| **connecting adapter VCC** | **skip this** — main way people kill boards |
| poking a pad that turns out to be a power rail | real; check ground and idle voltage first |

The single most valuable precaution is also the simplest: **ground first, then
RX/TX only, never VCC.**
