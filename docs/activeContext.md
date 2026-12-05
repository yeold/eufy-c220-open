# Active Context

Last updated: 2026-12-01

> **The section below is history.** For the current state read
> **`own-stack-handoff.md`** - "State as of 2026-12-01" at the top, then "What
> changed since 2026-11-30" and "Open at handoff". Short version:
>
> - The stack runs from power-on out of the SD card only: H.264 over RTSP, a web UI
>   with stream + PTZ + mic + snapshots + recording + auth, working two-way audio,
>   MQTT discovery for HA. Nothing is written to flash; pull the card to get stock.
> - **The camera is installed, no longer on the bench PSU.** It runs from mains, so
>   recovery from a hard hang is a physical unplug. It boots and supervises itself.
> - **Talk-back works.** The codec consumes twice the `hw_params` rate; playback is
>   its own process with a `period*16` buffer, and content is `2 x PB_RATE`. Read the
>   audio section before touching rates.
> - **PTZ homes and parks** at `/mnt/sdcard/ptz.park` when set, else mid travel.
> - **Recording is off by default** and browsable as MP4 from the web UI.
> - A **public release package** can be built: `tools/release/make_release.py`
>   (`tools/release/PACKAGING.md`); output in `tools/release/dist/`.
> - Next: aim the camera and `savepark`; then Home Assistant integration (user wants
>   it last), the HA certificate/internal_url mismatch, and the publish decision.

## Historical state (2026-11-28)

## Current focus
**Blocked on two host-side permissions, not on the camera.**

The camera side is ready: `tools/console-card/` is built and staged-ready. But
nothing can be powered or flashed until two things are fixed, both needing one
root action from the user:

1. **No SD card is inserted** (no `mmcblk*` exists), so the card cannot be
   written.
2. **`/dev/hidraw0` is `root:root 0600`**, so `isac` cannot talk to the new PSU,
   and `sudo` wants a password. Power cycling is not available yet. See
   `power-control.md` for the udev rule.

**The PSU is an Odroid Smart Power v1 and it has no "set on/off" command — only
a toggle (`0x82`).** Its upstream CLI also exits **0 on failure** and writes the
command byte to **stdout**. Both are proven with strace and recorded in
`power-control.md`; any automation must verify state by reading `status`/`data`,
never by exit code.

UART is proven working but only delivers the U-Boot log — the stock kernel has no
console driver (`/serial@20540000` is `disabled` and the kernel lacks
`fiq_debugger`/`ttyFIQ`). So the shell G1 depends on now comes from the firmware's
own unauthenticated hook: `app.sh:101` runs `/mnt/sdcard/iq.sh` as **root, on
every boot, no signature**. `iq.sh` starts busybox `telnetd` on port 23 and
writes a G6 baseline back to the card.

**Not yet run on hardware.** One power cycle proves it.

**Root cause of the silent console, verified three ways:** the boot DTB has
`/serial@20540000 -> status = "disabled"` while `/fiq-debugger` is `okay`, and
the boot kernel contains **no** `fiq_debugger`/`ttyFIQ` driver (`ttyFIQ` 0,
`fiq_debugger` 0, `fiq-debugger` 0 byte occurrences, vs 3/8/7 in the *recovery*
kernel). `console=ttyFIQ0` therefore points at a device that does not exist, and
non-`keep_bootcon` `earlycon` is torn down at handoff. U-Boot is the only thing
that talks, and it is deliberately non-interactive (`bootdelay=0`,
`Cmd interface: disabled`).

This **falsifies** the runbook's central promise that UART yields a root shell.
The replacement route for a live shell is the SD-card `iq.sh` hook (root,
unsigned, every boot, no opening) — now implemented as
`tools/console-card/`.

## What was done this session
0. **Built `tools/console-card/`** (see `progress.md` for the full evidence
   table): `iq.sh` (telnetd + G6 baseline), `stage-card.sh` (vfat-gated card
   staging, never formats), `check_script_cmds.py` (proves every command a
   script calls exists on the device), `README.md`. Two real bugs found before
   the camera saw them: **this busybox has no `uname`/`tail`/`head`**, and the
   checker itself false-positived on `$(( ))` and quoted pipes.
1. Read the whole Memory Bank (six core files + `uart.md`, `hardware.md`,
   `verification.md`, `tooling-setup.md`, the C220 guide).
2. Identified the bench bridge from sysfs/udev: it is a SEGGER **J-Link OB**
   (`1366:0105`), which is why it is `/dev/ttyACM0` and not `ttyUSB0`.
3. Confirmed the camera was simply **unpowered** (ARP `INCOMPLETE`), then ran a
   10-minute listener and asked the user to power it up.
4. **Captured the full boot chain** to `reports/c220-boot-log-20261128-2109.txt`
   (2318 bytes, sha256 `bc08f2b9…42d3`). It confirmed live: `Verified-boot: 0`,
   `FIT: no signed, no conf required`, `JEDEC id bytes: c2, 20, 18`,
   `total 16 MiB`, quad-read `6BH-x4`, `DRAM: 64 MiB`, and the U-Boot digests
   `c87dd6cfbc…`/`8fec05bd71…` — all matching the static analysis.
5. Confirmed the camera is genuinely running despite the silent console: it
   answers ICMP on `192.168.1.50`, MAC `90:bf:d9:ad:3d:e0` = DID
   `<redacted-did>` from the config partition.
6. Diagnosed the console absence and verified it against both kernels and both
   DTBs (details above).
7. Corrected `uart.md` throughout (new "Hardware result" section, fixed short
   version table, fixed the "you will get a shell" claim, closed the
   reachability log, updated the symptom table), and the guide's console
   section.

## Active decisions
- **Stop treating `ttyFIQ0` as a shell.** It does not exist in the boot kernel.
  Do not spend more bench time on UART beyond confirming the boot log.
- **UART is still worth having**, but as a *boot observability* channel (does
  the device boot, which MTD fails, did the FIT verify), not as a shell.
- **For a root shell without opening the camera: the SD-card `iq.sh` hook —
  now built.** `app.sh:101` copies `/mnt/sdcard/iq.sh` to `/tmp`, chmods 777,
  runs it as root on every boot, with no signature. `tools/console-card/` is the
  implementation.
- **Always validate a device script with `check_script_cmds.py` before shipping
  it.** The busybox is a trimmed 120-applet build; a valid-looking script can
  still call something that does not exist.
- **Do not make the test hook move the hardware.** `ptz_bin init`/`go` are
  excluded from `iq.sh`; only read-only probes (`ver`, `spk_alsa probe`) run
  automatically.
- All prior decisions stand (freestanding builds, SD-card update, G1 replaced by
  the above).

## Next steps
**Everything below is gated on two one-time root actions from the user.**

0. **Unblock the host** (needs root once, interactive):
   - Insert a FAT32 SD card.
   - Add `/etc/udev/rules.d/60-odroid-smartpower.rules`:
     ```
     KERNEL=="hidraw*", ATTRS{idVendor}=="04d8", ATTRS{idProduct}=="003f", MODE="0660", TAG+="uaccess"
     ```
     then `sudo udevadm control --reload && sudo udevadm trigger`, replug the PSU.
1. **Confirm the PSU talks and can actually switch power.** Read `data` first
   (voltage/current) — it doubles as proof the camera is drawing power. Then
   read `status` and do a verified off→on cycle. `power-control.md` has the
   toggle-trap-safe helper sketch.
2. **Make the card and try it.** `tools/console-card/README.md`:
   ```sh
   ./tools/console-card/stage-card.sh /run/media/$USER/CARD   # must be FAT32
   ```
   Insert, power-cycle (verified, not blind), wait ~30 s,
   `telnet 192.168.1.50`. If telnet fails, read `results-*.txt` on the card.
3. **Capture the baseline** from `results-*.txt` (already automated in
   `iq.sh`): `/proc/version`, `/proc/mtd`, `mount`, `df -h`, `free`, `ps`,
   `dmesg`. This is guide G6.
4. Then the tool tests that were always planned, now over telnet:
   `ptz_bin ver` (expect `1.3.4`) → `init` → `status` → `go 0 50`;
   `spk_alsa probe` → `tone 3`.
5. Only after those: consider `home` repack/flash. G1's spirit still applies —
   `home` is still not SD-recoverable if unmountable — but now there *is* a
   shell to roll back from.

**Now that power is scriptable**, a UART capture across a power cycle becomes
automatable: start the listener, cycle power with verification, and keep the
boot log. That is the reusable primitive for every future flash test.

Video work and the analysis leftovers are unchanged and still blocked on step 4.

## Open questions
- **Does `telnetd -l /bin/sh` work on this build?** `-l` is gated behind
  `CONFIG_FEATURE_TELNETD` options in some versions; `iq.sh` retries without it
  and falls back to the `root`/`rockchip` login. One boot settles it.
- Does the extra listening socket bother `guard.sh` or the P2P stack? Unlikely,
  unverified.
- **Does the recovery kernel's console work?** It *has* `fiq_debugger` (3/8/7
  hits) but its DTB also has `/serial@20540000` disabled. Now moot for getting a
  shell (the card works), but still open for recovery debugging.
- Unchanged: mtd13 trailing `78 dd 56 cc`; the 272-byte `-Configuration-`
  trailer; `CONFIG_ZERO_BOOTDELAY_CHECK`; the `+0x53c9` key field; OTP
  `secure_boot` state.

## Important patterns and preferences
- **Verify, never relay** — this session's own Memory Bank claim ("you will get
  the kernel console and the root shell") was false, and only hardware found it.
  A confident static inference is still an inference.
- **"Silence" has more than one cause.** Unpowered target and a compiled-out
  console produce the identical symptom. Check power *and* check the DTB/kernel
  before blaming wiring.
- Ask the cheapest disambiguating question first: "is it even powered?" was
  available all along and settled it in one step.

## Learnings and project insights
- **A toggle is not a setter.** The PSU protocol has no "power on"/"power off",
  only `0x82` toggle, so the result depends on the parity of commands sent. Any
  automation written against it must read state back and act, never fire one
  blind toggle — and must treat "cycle" as at least two toggles with a gap.
- **Exit codes are a trust boundary.** `smartpowercli` returns 0 on total
  failure and writes its command byte to **stdout** (because `open_device()`
  returns `1`, and `1` is stdout). A script that trusts `$?` would report
  success while the camera never lost power — the classic way an automated test
  silently tests nothing.
- **Check permissions before believing a device is broken.** `lsusb` showed the
  PSU plainly; it still could not be opened, because hidraw is `0600 root`. The
  failure mode is identical to "not plugged in" *and* to "CLI bug", which is
  exactly why the exit code being 0 was so dangerous.
- **A trimmed busybox is a silent failure surface.** `uname`, `tail` and `head`
  are simply absent from this 120-applet build. A script can be valid `sh`, pass
  `sh -n`, and still fail on the device. Validate command *existence*, not just
  syntax — `check_script_cmds.py` exists because of this.
- **Absent help strings do not mean an absent applet.** This build has
  `CONFIG_FEATURE_*_HELP` off, so `telnetd` has no usage text yet is fully
  compiled in. The applet *name table* is the authoritative source.
- **A `console=` argument proves nothing.** It is a request to the kernel, not a
  capability. `console=ttyFIQ0` with no `ttyFIQ` driver and a `disabled` DT node
  fails silently and completely — no error, no fallback to `ttyS`.
- **Count bytes, not grep lines, in a binary.** `grep -c` on a raw kernel image
  counts matching *lines* and gives useless numbers. Use `data.count(needle)`.
- **The vendor compiled the console out of production but not out of recovery**
  (`ttyFIQ` 0 vs 3). That asymmetry is a lever for later work.
- **The best test harness was already in the firmware.** `iq.sh` has been an
  unauthenticated root hook all along; the blocker was never capability, it was
  noticing it.
- **A device that is silent on serial can still be fully alive.** ICMP + the MAC
  matching the config-partition DID proved it in seconds.

