# Hardware reference: RV1103B + KH25L12833

Last updated: 2026-11-28

User-supplied hardware identification: MCU **Rockchip RV1103B**, flash
**"KH23L12833"**. These confirm the software analysis and add a decision the
firmware alone could not answer: *how to recover from a bad flash.*

## The flash controller (from the kernel DTB)

The NOR is on **`/spi@20d40000/flash@0`**, not on the chip-select the name might
suggest:

```
compatible            "jedec,spi-nor"        generic -> probed by JEDEC RDID
spi-max-frequency     75000000   (75 MHz)
spi-rx-bus-width      4          (quad read)
spi-tx-bus-width      1
rockchip,normal-rates [400000000, 0, 400000000]
```

Practical consequences:

- The controller is a Rockchip **fspi**; the device is generic
  `jedec,spi-nor`, so the kernel identifies the chip from its JEDEC ID (KHIC
  parts are Macronix-compatible, so expect `C2 20 18`). If you ever swap in a
  different vendor's 128 Mbit part and it fails to probe, the JEDEC ID is why.
- **Quad read is enabled in hardware.** That makes an in-circuit clip read
  *more* likely to collide with the live SoC than a single-I/O part would be —
  hold the SoC in reset (or lift the chip) rather than reading it while the
  board runs.
- An external programmer must be clocked far below 75 MHz; anything over ~10 MHz
  with clip leads is unreliable.
- There is also a `pinctrl/psram_spi` node, i.e. PSRAM shares SPI-family pins on
  this SoC family — another reason not to poke the bus while powered.

## The flash part

`KH23L12833` returns no search hits; **`KH25L12833`** does, and it matches the
image exactly. The `2`/`5` reading is almost certainly a transcription slip —
worth confirming against the top marking on the chip itself.

- `KH25L12833F` — **128 Mbit serial NOR**, "configured as 16,777,216 x 8"
  (Mxtran KHIC datasheet `KH25L12833F6760ver10.pdf`).
- Package `SOP-8 208mil`, part `KH25L12833FM2I-10G` (KHIC/港宏, sold via LCSC).
  KHIC parts are Macronix-compatible clones; the equivalent Macronix part is
  `MX25L12833F`.
- **This matches our image precisely:** the firmware's flash portion is
  `0x1000000` = **16,777,216 bytes**, exactly 16 MiB, and the 14-partition MTD
  map ends exactly at `0x1000000`. So the image fills the whole chip with zero
  spare. The extra 272 bytes in `eufy_fw.bin` are the vendor packer's
  `-Configuration-` trailer and are **not** on the chip.

Chip identity for a dump verification:

```
capacity            16777216 bytes (128 Mbit, 16 MiB)
sha256(flash 0..0x1000000) = 178694425edbc9f16ca8b9eaca772b861797590b1ace7541ba3a5d39ddf45092
sha256(whole eufy_fw.bin)  = ceb9bb1470a573f41173d83eb6a74b0400546c3bf08ba2fb30edb2e052eb3f57
```

A dump of the chip should equal the **first** of those. If it equals the second,
the trailer was included (a file-level artifact, not flash).

## Why this hardware matters: the recovery story improves

The firmware said verified boot is hash-only (no FIT signature bytes, no RSA in
U-Boot). The hardware picture makes that stronger and safer to work with:

- **BootROM reads the `idblock` at `0x010000` (mtd1, 128 KiB).** If that region
  is blank/unreadable, the SoC cannot boot from flash and falls through to its
  **USB download path**.
- U-Boot itself proves that path exists in this very build — its strings include
  `enter rockusb/bootrom download mode`, `Enter bootrom download...`,
  `Enter rockusb failed, fallback to bootrom...`, `enter Rockusb!`,
  `boot mode: loader`, `rbrom`, and the env `setenv preboot; download`.
- So on this generation **a brick is usually recoverable** via USB:
  maskrom mode → `rkdeveloptool`/`upgrade_tool` → rewrite `idblock`. Rockchip's
  maskrom is in mask ROM and is not disabled by this firmware (it is what the
  fallback strings refer to).
- A cheap **SOIC-8 clip** works on this package, so you can take a verified
  full-chip dump before touching anything. That dump is the safety net that
  makes SD-card iteration risk-free.

**One scenario is unrecoverable and worth knowing:** if an OTP/eFuse bit
(`secure_boot`) is burned, BootROM will refuse an unsigned idblock and the USB
path stops helping. We could **not** determine OTP state offline — it lives in
SoC eFuses, not in this image (grep for `otp`/`efuse` in the U-Boot payload
finds nothing meaningful). Treat it as unknown until tested on hardware.

## In-circuit reading caveat (important, and a real gotcha)

Reading the NOR **in-circuit** with a clip often fails, because the SoC's SPI
controller holds the bus (it is actively booting from it). Symptoms are garbage
or inconsistent IDs. Options, in order of preference:

1. **Read in-circuit with the board held in reset** (pull RESET low), so the SoC
   releases the SPI pins.
2. **Lift the chip** (`SOIC-8` hot-air is easy) and read it in a socket/programmer.
3. **Read via the SoC instead of the chip**: boot the SoC into maskrom and use
   `rkdeveloptool rl <start> <count> dump.bin` — this avoids desoldering
   entirely and uses the SoC's own controller.

Also note the chip is **3.3 V** class parts; do not feed 5 V logic to it, and
use a 3V3 programmer setting.

## Host tooling status (this machine)

Not installed, and needed for the hardware routes:

```
flashrom            -        (clip / external programmer route)
rkdeveloptool       -        (USB maskrom route — the recommended one)
upgrade_tool        -        (Rockchip OEM equivalent)
lsusb               /usr/bin/lsusb   (present, for verifying maskrom VID:PID)
screen              /usr/bin/screen  (present; usable as a serial terminal)
```

Maskrom shows up as USB `2207:110c` (RK3xxx/RV11xx family); that is how you
confirm you are in maskrom rather than normal boot.

## Revised recommendation

Given hardware access, the order in `app-free-control.md` gets one step in front
of it:

0. **Dump the chip first and verify the sha256 above.** Either in-circuit with
   reset held, or via maskrom + `rkdeveloptool rl`. Store the dump somewhere
   safe; it makes everything after this reversible.
1. Attach the UART (`serial@20540000`, 115200 8N1) — **it gives you the U-Boot
   boot log but NOT a shell**: `/serial@20540000` is `disabled` in the boot DTB
   and the boot kernel has no `fiq_debugger`/`ttyFIQ` driver (verified on
   hardware 2026-11-28, `uart.md`). For a root shell use the SD-card `iq.sh`
   hook instead (`app.sh:101`, root, unsigned, every boot), optionally enabling
   busybox `telnetd`.
2. Prove PTZ (`/dev/motor`, ioctl type `0x6d`) and the audio path against the
   running `baize_eufy` **before** writing anything.
3. Only then rebuild `home` (mtd8) — 23 KiB headroom as shipped, or **1.6 MB**
   measured after dropping the five apps `appfs.sh` keeps disabled. Stage it
   with `tools/sdupdate/mksdupdate.sh`. Note the SD path needs no opening at
   all, so steps 0-2 are optional if you only want to flash `home`.
4. If a write goes wrong, recover by maskrom + idblock rewrite, or by restoring
   the dump with the clip.

## Open questions

- Confirm the chip marking is `KH25L12833` and not genuinely `KH23L12833`
  (the latter has no public footprint; the former matches capacity exactly).
- Whether the `spi-max-frequency` of 75 MHz can be lowered from the U-Boot env /
  DTB, which would make in-circuit dump-and-compare cycles much safer.
- Is `secure_boot` burned in OTP? Unknown offline; determines whether maskrom
  recovery will accept a stock idblock.
- Are the UART pads populated on this PCB revision?
