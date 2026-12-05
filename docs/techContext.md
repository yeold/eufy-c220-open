# Tech Context

Last updated: 2026-11-01

## Target platform
| Property | Value |
|---|---|
| SoC | Rockchip RV1103B, ARMv7 (EABI5, hard-float) |
| Board DTB | `rockchip,rv1103b-evb1-v10-spi-nor` |
| Bootloader | U-Boot 2017.09 (2025-04-09), `arm-rockchip831-linux-uclibcgnueabihf-gcc` 8.3.0 |
| Kernel | Linux 5.10.209, crosstool-NG 1.24.0 v1.0.50 |
| libc | uClibc-ng 1.0.50 (`/lib/ld-uClibc.so.0`) |
| Filesystems | SquashFS 4.0 (xz), JFFS2 (little-endian, on NOR) |
| WiFi | atbm6012b (`oem/usr/ko/atbm6012b.ko`), `wpa_supplicant` in mtd3 |
| ISP/VPU | `librkaiq.so`, `librockit.so`, `mpp_vcodec.ko`, `rga3.ko` |
| NPU | `rknpu.ko`, `librknnmrt.so`, `librockiva.so` |

## Tooling available in this environment
- `binwalk 3.1.0` at `/usr/bin/binwalk`
- `moria` at `/home/user/.local/bin/moria`, version **0.3.0**
- `rea 6.8.0` at `/home/user/.local/bin/rea` (Ghidra 12.1.4 provider)
- `mithril` at `/home/user/.local/bin/mithril`, version **0.4.0** (source at
  `/home/user/repos/mithril`). CVE mirror installed at
  `~/.local/share/mithril/` via `mithril --fetch-db --with-kernel-feed`.
  See `mithril-assessment.md` before trusting a zero from it.
- `rkdeveloptool` 1.32 - Rockchip USB maskrom/loader. `rkdeveloptool ld`,
  `rl <sector> <count> <file>`, `rid`, `rd`.
- **Bench PSU: Odroid Smart Power v1** on `/dev/hidraw0` (`04d8:003f` Microchip
  HID demo; *not* an Odroid VID). CLI at
  `/home/user/repos/smartpowercli` (`build/smartpowercli`, built from source
  with plain `gcc`). **Currently unopenable by `isac`** (`0600 root`) and its
  exit code is meaningless — see `power-control.md` before scripting it. There
  is only a **toggle** (`0x82`), no absolute on/off.
- `flashrom` 1.8.0 at **`/usr/sbin/flashrom`** (not on the default PATH).
  `ch341a_spi`, `serprog`, `ft2232_spi`, plus `linux_mtd`/`linux_spi` for
  on-device reads.
- `cross-arm-gcc13` 13.5 -> **`arm-suse-linux-gnueabi-gcc`** (glibc target; see
  the freestanding note below).
- `mksquashfs` / `unsquashfs` 4.7.5 - used to repack `home` (mtd8).
- `python3` (no third-party crypto libs; no `crypt` module - use `openssl` CLI)
- `openssl` CLI (used for PEM parsing, modulus compare, MD5-crypt)
- `python3` stdlib `lzma` (FIT U-Boot payload), `zlib` (crc32 checks)
- **Cross-compiling for the camera**: two working strategies, pick by need.
  1. **Freestanding static** when you only need syscalls: `-nostdlib
     -nostartfiles -static` + raw `svc 0`. `tools/ptz/build.sh` is the template
     (2.8 KB, 0 NEEDED, 0 PT_INTERP). Do not link `-lgcc`:
     `__aeabi_idivmod` pulls in `raise()`.
  2. **Dynamic against the device's own libs** when you must call into
     `librockit.so`/`libeufysdk.so` (i.e. MPI): link the extracted `.so` files by
     absolute path with `-nostdlib -nostartfiles` and
     `-Wl,--dynamic-linker=/lib/ld-uClibc.so.0`. `tools/audio/build.sh` is the
     template. Never call uClibc stdio — `_start` does not run `__uClibc_main`,
     so use raw `write(2)`.
  In both cases the host needs no uClibc toolchain or sysroot.
- **Not installed**: `dtc`, `fdtget`, `fdtdump`, `unblob`
  - Work around with `tools/fdtparse.py` (in this repo) - hand-rolled FDT
    parser. Note the header field order after `boot_cpuid_phys` is
    `size_dt_strings` **then** `size_dt_struct`; getting this backwards
    silently truncates the node tree.

## Repo layout (this working directory)
This is a git repository; all work happens on `main` (the `video` branch was
merged into it, video work continues there - `memory-bank/video-plan.md`).

- `eufy_fw.bin` - the input artifact (read-only, **tracked via Git LFS** so a
  clone carries the exact image; see `.gitattributes`)
- `eufy_fw.bin.extracted/` - moria output (read-only, **tracked via Git LFS**
  too: 313 files, 46 MB, mostly symlinks into busybox plus ELF/squashfs/jffs2
  content). Regenerate with `moria -e -A eufy_fw.bin` if you would rather
  extract than clone.
- `tools/fdtparse.py` - minimal FDT parser (dtc substitute)
- `tools/fit/*-fit.fdt` - the three FIT structures carved from the image at
  their `totalsize` boundary (`uboot` @0x30000, `recovery` @0x110000,
  `boot` @0x3d0000). Needed because moria emits the embedded **kernel** DTBs,
  not the FIT wrappers.
- `reports/mithril-sbom.{cdx,spdx}.json` - SBOM artifacts from mithril
- `tools/ptz/` - `ptz_bin.c` + `build.sh` (freestanding ARM PTZ tool for
  `/dev/motor`), `ptz.sh` wrapper, `verify_protocol.py`, `README.md`
- `tools/sdupdate/` - `mksdupdate.sh` (stage an SD card: keys, verifier
  stand-in, padded images, signatures), `simulate_write_to_flash.sh` (replay the
  camera's update logic offline), `README.md`. This is the **software-only
  firmware update path** - no opening, no UART, no USB.
- `tools/audio/` - `spk_alsa.c` + `build_alsa.sh` (**preferred**: freestanding
  static ALSA playback via `/dev/snd/pcmC0D0p`), `verify_alsa_constants.py`
  (validates ioctl numbers/param indices against
  `/usr/include/sound/asound.h`), plus `spk_bin.c` + `build.sh` (dynamic
  `librockit.so` MPI tool, volume/mute only), `extract_ao_args.py`, `README.md`
- `memory-bank/tooling-setup.md` - installed host tools and the freestanding
  build strategy
- `tools/console-card/` - **get a shell on stock firmware without flashing**:
  `iq.sh` (starts `telnetd` + writes a G6 baseline), `stage-card.sh` (copies to a
  FAT32 card, refuses non-vfat targets), `check_script_cmds.py` (proves every
  command a script calls exists on the device), `README.md`. Built on the
  unauthenticated `app.sh:101` `iq.sh` hook.

## Recommended workflow for this image
1. `binwalk eufy_fw.bin` for a first signature sweep.
2. `moria -A -E eufy_fw.bin` for entropy + nested findings (fast, 0.14 s).
3. `moria -e -A eufy_fw.bin` to materialize `eufy_fw.bin.extracted/`.
   It emits one spurious `error:decompress` on jffs2 gzip fragments
   (offsets 0xf926bc etc.) - harmless, the 5 real log tarballs extract fine.
4. Carve the FIT structures with `tools/` (or by hand) before running
   `mithril --boot`; see mithril-assessment.md.
5. Manual carve by partition table (see `tools/carve.py` when created) because
   moria names outputs by offset (`0x6f0000-squashfs`) not by partition name.
6. `rea` for the ELF binaries. Working invocations:
   - `rea search <elf> --pattern "<text>" --kind strings --format json`
     -> returns `normalized_result: [{address, value}]`
   - `rea xrefs <elf> --address 0xADDR --format toon`
   - `rea function <elf> 0xADDR --format json`
     -> `normalized_result.{procedure,pseudocode,callees,referenced_strings,...}`
   - Note: `rea function` takes address as a **positional** arg; `--address`
     is rejected there (it is valid for `xrefs`). `rea search` takes
     `--pattern`. Getting these wrong costs a round trip.
   - For a **raw/headerless** payload (e.g. the decompressed U-Boot), pass
     `--target-format raw-binary --architecture arm --entry-point 0x0`.
     Without these, `rea` rejects it with `unsupported binary format`.

## Environment gotchas
- **The device busybox is a trimmed 120-applet build, and symlinks are missing.**
  `uname`, `tail` and `head` are **not compiled in** and have no symlink in the
  rootfs — a script calling them fails at runtime with `not found`. `dmesg`,
  `cat`, `sed`, `tr`, `cut`, `awk`, `grep`, `ps`, `free`, `df`, `mount` and
  `telnetd` *are* present. Check with `tools/console-card/check_script_cmds.py`
  before shipping any script to the device; it parses the applet name table out
  of the shipped `busybox` plus the `/home` and `/wbin` partitions.
  Do **not** infer "applet missing" from absent help strings: this build has
  `CONFIG_FEATURE_*_HELP` off, so real applets have no usage text.
- **The flash chip is a plain 16 MiB SOP-8 NOR.** `KH25L12833` (128 Mbit,
  KHIC/Mxtran, Macronix-compatible `MX25L12833F`). The image's flash portion is
  exactly `0x1000000` bytes and the MTD map ends exactly there, with no spare
  area. It hangs off `/spi@20d40000/flash@0` (`jedec,spi-nor`) at 75 MHz with
  **quad read** enabled, so in-circuit clip reads collide with the live SoC —
  hold reset or lift the chip. See `hardware.md`.
- **The image is 272 bytes larger than the flash.** `eufy_fw.bin` =
  0x1000110 bytes. Bytes 0x1000000..0x100010F are an appended trailer starting
  with the ASCII string `-Configuration-` then a u32 `0x60`, then zeros, ending
  `...00 ff`. It is *not* part of mtd13. Truncate to 0x1000000 before any
  hash/CRC reasoning about flash contents.
- **One resolved, one unexplained checksum.**
  - Byte 0x000000..0x000003 of the env partition is `86 2f 0a 03`.
    **RESOLVED 2026-11-01**: it is `crc32(env[4:0x10000])` =
    `0x030a2f86`, stored **little-endian** (so the bytes read big-endian).
    Verified: `zlib.crc32(fw[4:0x10000]) & 0xffffffff == 0x030a2f86` and
    `struct.unpack('<I', fw[0:4])[0]` equals it exactly. The earlier "not
    identified" note was a byte-order misread: the check CRC covers the whole
    64 KiB partition minus its 4-byte header, *including* the trailing NUL
    padding, not just the text.
  - Last 4 bytes of mtd13 (`cfg[-4:]`) are `78 dd 56 cc`. Still **unexplained**.
    Not `crc32` of any prefix length (exhaustively brute-forced over every
    length), not on a `0x40`/`0x80`-aligned grid from several start offsets,
    not `adler32`, not `sum32`, and no match against CRC-32C (Castagnoli) or
    CRC-32K with either init/xorout convention. mtd13 is a header (`34 bb 12 aa`)
    plus slots of NUL-padded strings — note the starting offsets are only
    partially `0x40`-aligned (`0x08`, `0x88`, `0xc8`, `0x408`, `0xa08` align,
    but `0x424`, `0x464`, `0x1a`, `0x1c` do not), so it is **not** a uniform
    fixed-stride array; the last used slot ends at `0xa268`, then `0xFF`
    padding. Treat as an open question.
- **Host clock is 2026-11-01**, so the previously-suspected "future-dated"
  timestamps are in the past, not the future. Re-checked:
  U-Boot FIT 2025-04-09, recovery FIT 2025-05-14, `rootfs` 2025-07-17,
  `common` 2025-07-18, boot FIT 2026-05-08, kernel banner
  `#1 Fri May 8 15:05:02 CST 2026`, `home`+`model` 2026-06-01. The sequence is
  monotonic and matches the expected build order (bootloader -> recovery ->
  rootfs/home images -> boot FIT -> kernel -> model data), so there is no
  longer any reason to call the timestamps unreliable; the earlier note was
  written assuming a 2025 "now".
- **`moria` emits the kernel DTBs, not the FIT wrappers.** `0x3d0000-fit/fdt`
  and `0x110000-fit/fdt` are `/chosen`-bearing kernel device trees with no
  `/images` node; the FIT structure lives at the partition start with
  `totalsize` 0x600 (boot, uboot) or 0x800 (recovery). Carve from the image
  (see `tools/fit/`) before reading FIT properties or running `--boot`.
- Locale is Swedish: `ls`/`file` output is in Swedish and some messages read
  `Filen eller katalogen finns inte`. Harmless.
- `file(1)` misidentifies the decompressed ARM kernels as
  `Tower/XP rel 3 object`. Ignore it; `strings | grep "Linux version"` works.
- **`mithril --boot` on the raw image finds nothing.** The env parser dispatches
  on the basename being exactly `uboot-env.txt`, and the FIT/DTS parser needs an
  FDT at offset 0. Run it against the extracted tree, or against
  `tools/fit/*-fit.fdt` for FIT posture. Its `--secrets` pass also skips most of
  this image (14.1% of bytes); see `mithril-assessment.md` before trusting a
  zero.
- **`rea` on a headerless payload needs load arguments.** For the decompressed
  U-Boot, pass `--target-format raw-binary --architecture arm --entry-point 0x0`;
  without them `rea` fails with `unsupported binary format`. With them, string
  search works but xrefs to string data can come back empty because the raw
  import does not recover the code paths that reference them.
- **ARM literal-pool arithmetic bites.** For `ldr Rt,[pc,#imm]` the effective
  address is `Align(instruction_addr + 8, 4) + imm`, not
  `instruction_addr + 8 + imm`. Getting this wrong points at the wrong
  `.rodata` and yields nonsense (e.g. log format strings instead of key tables).

## Constraints
- Everything here is static. Do not attempt to run the ARM binaries natively;
  `qemu-arm` / `qemu-arm-static` are **not installed**, so no emulation either.
- Never write into `eufy_fw.bin` or `eufy_fw.bin.extracted/`; treat the
  extracted tree as read-only derived data.
