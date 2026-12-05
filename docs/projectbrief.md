# Project Brief

Last updated: 2026-11-01

## Goal
Reverse-engineer the firmware image `eufy_fw.bin` (an Anker/eufy **Indoor Cam
C220**, model T8418N) in `/home/user/repos/eufy-c220-open-dev/` well enough to document:
the flash layout, the boot chain, the update/verification path, the on-device
application stack, and any security-relevant weaknesses.

**Primary practical goal (stated 2026-11-01):** stream video and control the
speaker and PTZ **without the eufy mobile app**. Working plan and current
blockers live in `app-free-control.md`.

## Scope
- The **firmware analysis** here is static: no device was present during
  analysis and nothing in this repo was executed on hardware. The plan in
  `app-free-control.md` is written for the user's own device and marks which
  steps require it.
- Single input artifact: `eufy_fw.bin`
  - sha256 `ceb9bb1470a573f41173d83eb6a74b0400546c3bf08ba2fb30edb2e052eb3f57`
  - 16 777 488 bytes (0x1000110) - exactly 0x1000000 (16 MiB) of flash plus a
    272-byte appended trailer.
- Deliverable: this Memory Bank, plus the extracted tree
  `eufy_fw.bin.extracted/` produced by moria, plus the small tools in `tools/`
  and the SBOM artifacts in `reports/`.

## Non-goals
- Attacking or contacting any eufy cloud endpoint.
- Writing a full decompilation of the 4 MB application binary.
- Treating third-party scanner output as evidence without re-verification; see
  `mithril-assessment.md` for the standard applied.

## Superseded non-goal
"Building a modified/reflashed image" was originally listed as a non-goal. It is
**in scope now** by the user's request (app-free control), so `app-free-control.md`
covers rebuilding the `home` partition (mtd8). Everything else stays read-only:
do not modify `eufy_fw.bin` or `eufy_fw.bin.extracted/`, and work from copies.

## Known facts about the target
- SoC: Rockchip **RV1103B** (ARMv7, Cortex-A7 class; board `rv1103b-evb1`)
- Storage: SPI NOR (`sfc_nor`), 16 MiB, 14 MTD partitions
- **Flash chip (user-confirmed): `KH25L12833`**, 128 Mbit serial NOR, SOP-8
  208mil (KHIC/Mxtran, Macronix-compatible; = `MX25L12833F`). Capacity matches
  the image exactly: flash portion is 0x1000000 = 16,777,216 bytes. See
  `hardware.md`.
- Bootloader: U-Boot 2017.09 (Apr 09 2025), `bootcmd=boot_fit`
- Kernel: Linux **5.10.209**, uClibc-ng 1.0.50, hard-float ABI
- Application suite: eufy "baize" camera stack (`baize_eufy`, `ai_eufy`, ...)
