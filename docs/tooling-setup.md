# Hardware / host tooling setup

Last updated: 2026-11-28

What was installed on this host, what it is for, and what each tool can and
cannot do without the camera physically attached.

## Installed 2026-11-01

```
rkdeveloptool 1.32   (openSUSE Main OSS)  -> USB maskrom / loader protocol
flashrom 1.8.0       (openSUSE Main OSS)  -> external SPI programmer (ch341a etc.)
cross-arm-gcc13 13.5 (openSUSE Main OSS)  -> arm-suse-linux-gnueabi-gcc
```

Already present: `mksquashfs` / `unsquashfs` 4.7.5, `openssl`, `lsusb`,
`screen`, `python3`, `rea`, `moria`, `mithril`.

`flashrom` lands in `/usr/sbin`, which is **not** on the default user PATH here —
call it as `/usr/sbin/flashrom` or add `/usr/sbin`.

## Verified behaviour without hardware

```
$ rkdeveloptool ld
not found any devices!          # correct: no camera attached

$ /usr/sbin/flashrom -L | grep -c ch341a_spi
1                               # ch341a programmer available
```

Supported flashrom programmers relevant to this job: `ch341a_spi`,
`serprog`, `ft2232_spi`, `buspirate_spi`, `dediprog`, plus `internal`,
`linux_mtd` and `linux_spi` (the last two are useful *on the camera itself*).

## What each route needs

### 1. USB maskrom (recommended, no desoldering)
Needs: the camera booted with its `idblock` unreadable (or reset held), so
BootROM falls to USB download.

- Device appears as USB `2207:110c`.
- `rkdeveloptool ld` then lists it (1 loader / 1 maskrom device).
- Bulk read: `rkdeveloptool rl <start_sector> <sector_count> dump.bin`
  (sectors are 512 bytes, so the full 16 MiB chip is
  `rl 0 32768 dump.bin`).
- Flash ID check: `rkdeveloptool rid` — expect a Macronix-compatible JEDEC ID
  (`C2 20 18` for a 128 Mbit MX25L/KH25L-class part).

**Caveat:** if an OTP `secure_boot` bit is burned, maskrom will refuse an
unsigned loader/idblock. Unknown offline — see `hardware.md`.

### 2. External programmer / clip (ch341a + SOIC-8)
Needs: `flashrom -p ch341a_spi`. On this **3.3 V** part, confirm the programmer
is in 3V3 mode (many ch341a boards ship with 5 V on the SPI lines and will
damage the chip).

- `flashrom -p ch341a_spi -r dump.bin` should report the chip as
  `MX25L12833F/KH25L12833F` or a compatible 128 Mbit device.
- Drop to a low SPI clock (`-p ch341a_spi:...,spispeed=...` where supported, or
  use `serprog:dev=/dev/ttyUSB0,spispeed=100k`) — 75 MHz quad mode in-system
  makes long clip leads unreliable.
- Read it with the SoC held in **reset**, otherwise the live SoC fights for the
  bus.
- `flashrom -p internal` works *on the camera* via `linux_mtd`/`linux_spi`,
  which is the no-extra-hardware fallback once you have a shell.

### 3. SD card (no hardware at all, but blind)
Needs: a FAT32 card only. The two unauthenticated boot hooks (`iq.sh`, and
`Factory/factory_config.sh` gated on `.ats_flag`) run **as root with no
signature**, so this route needs no shell and no opening — it is also the
practical way to *get* a shell (see `app-free-control.md`). Safest only
**after** a verified dump.

## Verify any dump against these

```
capacity                   16 777 216 bytes (128 Mbit)
sha256(flash 0..0x1000000) 178694425edbc9f16ca8b9eaca772b861797590b1ace7541ba3a5d39ddf45092
sha256(whole eufy_fw.bin)  ceb9bb1470a573f41173d83eb6a74b0400546c3bf08ba2fb30edb2e052eb3f57
```

A dump matching the **first** hash is a byte-exact copy of the chip. A dump
matching the second means the 272-byte `-Configuration-` packer trailer was
included — that trailer is not on the chip.

## Cross-compiler reality check

`arm-suse-linux-gnueabi-gcc` is a **glibc** toolchain and the camera is
**uClibc**. A normal dynamic ARM build would carry
`PT_INTERP /lib/ld-linux-armhf.so.3`, which does not exist on the device.

Verified working alternative: build **freestanding static** with
`-nostdlib -nostartfiles -static` and raw `svc 0` syscalls. `tools/ptz/build.sh`
does exactly this and produces a 2.8 KB binary with **0** NEEDED entries and
**0** PT_INTERP. This sidesteps the libc mismatch entirely for small tools.

One trap: linking `-lgcc` fails, because `__aeabi_idivmod` pulls in `raise()`
(i.e. libc). Avoid integer division in freestanding code, or provide your own
helper — `tools/ptz/ptz_bin.c` uses a `umull` magic constant instead.

## Not installed / not possible here

- `qemu-arm` / `qemu-arm-static`: absent, so **no ARM execution at all** on this
  host. Every ARM artifact is verified statically only.
- No uClibc cross-toolchain packaged for openSUSE; freestanding is the way.
- No udev rules for the camera: if `rkdeveloptool` reports a permissions error
  as non-root, either run it with `sudo` or add a `2207:` udev rule.
