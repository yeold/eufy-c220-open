# Progress

Last updated: 2026-12-05

## Changelog

### 2026-12-05 - the recordings page shows the free space left on the card
- `/api/record` gained `free` and `total` (bytes, `statfs` on the recording
  directory), and the page prints `14.7 GB free of 15.9 GB (8% used)` under the
  clip totals, turning amber below 1 GB.
- The clip totals alone cannot answer "how much room is left": the recorder
  prunes by clip *count* (48 clips of up to 32 MB each), and the card also holds
  the binaries, the logs and the mp4 cache. Measured on the camera the two
  figures agree - 15.9 GB total, ~1.2 GB of clips, df saying 1.2G used.
- `usage()` is on the recorder and tested against a temp dir and a path that does
  not exist (0/0 there, so the page cannot invent a card).
- Verified on the camera: `14.7 GB free of 15.9 GB (8% used)`, matching df.

### 2026-12-05 - recordings can be deleted from the page
- `DELETE /record/seg-000NN.h264` removes the segment and its muxed copy (so a
  deleted clip does not stay playable out of `.mp4/`). 204 on success.
- Two guards, both tested: the name must be exactly `seg-NNNNN.h264` (the
  endpoint takes a name from the caller and it is the only thing between a
  request and the filesystem), and the segment the recorder still has open is
  refused with 409, because unlinking an open file keeps the blocks until
  rotation and silently drops what is buffered. DELETE is not reachable from a
  cross-site page the way the GET controls are - a form or an `<img>` cannot
  send the method.
- The page grows a red `delete` per clip with a confirm; on success it reloads
  the list, so the totals follow.
- The row needed layout work for this: with five items it overflowed a phone
  (the grid column was `1fr`, whose automatic minimum is min-content, so it
  refused to shrink - `minmax(0,1fr)` fixed it) and the timestamp collapsed to
  an ellipsis. Below 560px the timestamp now takes its own line.
- Verified on the camera: 48 -> 47 clips, 204, a `.mp4` name rejected with 400;
  47 delete buttons render and nothing overflows at 390px.

### 2026-12-05 - web UI split: recordings get their own page
The live page had grown a recordings card that listed every segment on the card
(48 clips, 1.2 GB after two days), which pushed the camera controls off the first
screen and re-rendered the whole list on every open.

- `/` is now live-only: stream, talk, mic/speaker, night mode, PTZ, status line
  (which now also carries `rec on|off`).
- `/recordings` (new `recordings.go`) holds the recording switch, a refresh, the
  totals and the clip list - newest first, capped at 300 rows with the true count,
  play / download per clip. `play` still hits `/record/seg-*.mp4`, muxed on
  demand; measured on the camera: 8.5 s clip, readyState 4, ~1 s to mux.
- Both pages share `uiCSS` and a `Live | Recordings` nav; `main.go` gained one
  `servePage(cardPath, embedded)` helper, so each page can still be overridden
  from the card (`/mnt/sdcard/ui.html`, `/mnt/sdcard/recordings.html`).
- Fixed while in there: `/api/status` never carried `daynight` or `recording`,
  although the page read both - the night select and the recording button sat on
  their defaults for ever. They are in the status document now (and so in the HA
  state too, which merges it); the recorder gained `isEnabled()` so the 3-second
  status poll does not list the card directory.
- Verified in a browser against both a stubbed server and the camera; the stub
  harness is committed as `PREVIEW=1 go test -run TestPreview ./...`.
- Deployed: `/mnt/sdcard/bin/c220rtsp` (tftp, md5 c97334...), old copy replaced.

### 2026-12-05 - night vision no longer flaps: the fix is a probe, not a threshold
Symptom: in the dark the IR-cut filter and IR LEDs cycled on and off, all night.

Root cause, from vid.log itself: every "-> day" line carried a mean luma of
119-131 and every "-> night" line 16-23. The rule compared both modes against
one 35/60 window, but the two modes are not lit the same way - night mode is lit
by the IR LEDs it just switched on, and AE normalises whatever it is given, so a
night-mode reading sits near the AE target no matter how dark the room is. Each
switch therefore argued for the other state: night reads 126 (>60) -> day, day
reads 21 (<35) -> night. 16 lines in one evening, a switch every ~1.6 s; the
headless replay of the old rule produces 1800-4500 switches/hour.

Fix (tools/video/dn_logic.h, included by vid_probe.c):
- day->night keeps the day-mode reading, which is honest: our LEDs are off in
  day mode and AE has run out of headroom (21 < 35), dwell raised to 3.2 s.
- night->day never uses the night-mode reading. It *probes*: IR LEDs off, take
  the mean of a frame two integrations later (80 ms, so it is fully unlit),
  compare that instead. With the gain still held from the IR-lit frame the
  sample is roughly "share of the light that is not ours" x target - monotone
  in real daylight and no longer feeding back into what it measures.
  Two agreeing probes at least 30 s apart, after a 60 s cool-off; probe spacing
  backs off 30 s -> 4 min, so a dark night costs ~15 probes and ~45 ms of
  unlit frames per hour.

Verification:
- Host test `tools/video/test_dn_logic.sh` replays recorded scenes (dark, dawn,
  dusk, forced-night-then-auto) through the same header. RED on the old rule
  (1800 switches/hour), green now; the forced scenario catches the cool-off bug
  found on hardware (a forced night did not reset the probe clock, so putting
  the UI back to auto returned to day 60 s early).
- On hardware in daylight: forced night at +0 s, auto at +6 s, back to day at
  +134 s via `(probe luma 119)` - the cool-off held and the probe path fired.
  Text in the log now names the reason: `(dark|bright|probe|forced luma N)`.
- Still unverified: a real dark night. The probe reading when the room is dark
  (expected single digits) is the number DN_PROBE_HIGH=50 gets tuned from, and
  `dn probe: leds off, lit mean=N` / `dn probe: unlit mean=N` now log
  unconditionally at ~2 lines/hour.

Deployed as /mnt/sdcard/bin/vid_probe (tftp pull, md5 checked, previous binary
kept as vid_probe.old).

### 2026-12-05 (later) - the extracted tree goes in too, also via LFS
Asked for after the first pass, so `eufy_fw.bin.extracted/` is now tracked the
same way: `.gitattributes` gains `eufy_fw.bin.extracted/** filter=lfs ...`, and
`.gitignore` ends with `!eufy_fw.bin.extracted/` + `!eufy_fw.bin.extracted/**`
because the earlier `*.extracted/` rule did not just exclude the top directory -
moria recurses into itself, so 91 files sat inside nested `*.extracted/` dirs and
were being silently ignored (plus `*.pem` fixtures and `*.bin` payloads).
Verified before committing: `git check-ignore` reports 0 ignored paths anywhere
under the tree.

Tree as committed: 313 files - 311 LFS pointers, 300 of those files being
symlinks (1-line blobs, `bin/ash -> busybox` fan-out), 2 zero-byte
`.ats_disable` markers, 0 large regular blobs. 46 MB of new LFS objects,
~63 MB total for a fresh clone.

### 2026-12-05 - firmware image tracked via LFS; `video` merged into `main`
- `eufy_fw.bin` is now in the repository through **Git LFS**
  (`.gitattributes`: `eufy_fw.bin filter=lfs diff=lfs merge=lfs -text`), so a
  clone carries the exact image the analysis was done on. `.gitignore` keeps
  `*.bin` ignored and re-includes only this one file. Verified: staged object is
  a 3-line LFS pointer, `git lfs ls-files` shows `ceb9bb1470 * eufy_fw.bin`.
- `eufy_fw.bin.extracted/` was left untracked at first (46 MB of derived data,
  313 files, reproducible with `moria -e -A eufy_fw.bin`) and added by request
  later the same day - see the entry above.
- **Consequence**: the remote now holds the credential-bearing image as well as
  the memory bank. `origin` is a private self-hosted server
  (`sshgit.example.org:2222`); the rule from decision 0001 (never push to a public
  remote) now applies to the firmware image too, not just the notes.
- `main` fast-forwarded over the whole `video` branch (68 commits, no conflicts)
  and is the working branch from here on; `video` is left in place, fully merged.
- README "Getting the firmware image" and techContext's repo layout updated to
  match.

### 2026-11-29 - H.264 out of the MPI encoder; the "struct mismatch" is falsified
`tools/video/venc_probe` now produces a real H.264 stream, verified off-device
(`00 00 00 01 67`, ffprobe: High 1280x720, `ffmpeg -f null -` decodes clean,
4930 bytes over 10 frames).

- **The struct was fine all along.** `VENC_CHN_ATTR_S` is 136 bytes and
  `librockit.so`'s `venc_chn_create2` reads the same field offsets the vendored
  header defines; the ring-buffer size it logs is computed from our width/height.
- **The real failure was CMA exhaustion.** With `baize_eufy` alive `CmaFree` is
  0 kB, so `MB_CreatePool` fails and MPP reports it as
  `ioctl fd 18 ... errno 14` + `VCODEC_CHAN_CREATE channel 1 failed`. `fd 18`
  turned out to be a `/dmabuf:vmpi` fd, not the venc node.
- **`MB_POOL` 0 is valid** (`MB_INVALID_POOLID` is 0xffffffff), so the old `!pool`
  test aborted a working pool; the "SIGSEGV inside CreateChn" was the library's
  exit destructors on that early return.
- **`GetStream` writes through `stream.pstPack`** — supply a `VENC_PACK_S[8]`.
- New: `tools/console-card/tftp_recv.py` (pull artefacts off the camera) and
  `tools/video/bench-venc.sh` (kill -> encode -> sync -> pull, logged to the
  card). The camera resets ~40-90 s after the vendor stack dies, which is why the
  run must be one script and SD writes need `sync`.

### 2026-11-29 - root shell on hardware, capture + 3A + night vision; VENC blocked
Big step: the camera is now fully drivable from the SD card, with nothing written
to flash. Details in **`own-stack-handoff.md`** (operational crib sheet) and
**`own-stack-plan.md`** (design + all evidence tables).

- **Root shell over the LAN.** The v1 card produced nothing because the boot
  script's `mount -t vfat` never landed; the fix was to let the camera format the
  card itself (its own mkdosfs + `/label` + `/video`), after which `iq.sh` runs
  and `telnetd` answers on :23 as uid=0. The camera's format kept our GPT table
  intact, so GPT was exonerated.
- **PSU is scriptable.** `sudo -n` is passwordless here; wrote `tools/psu/psu.sh`
  (toggle-safe on/off/cycle + UART boot capture) and confirmed the camera boots
  from a verified power cycle.
- **PTZ**: read-only ioctls work (`ver` 1.3.4, `pos`, `status`) but `GO` is
  refused (`-16 EBUSY`, `motor is in reset process`) while `baize_eufy` owns
  `/dev/motor`. Reloading `motor_drv` under a live app oopses the kernel, so
  driving the motor underneath the app is a dead end — hence "replace the app".
- **Two real bugs in our own ARM tools**, both found on hardware: `_start` read
  `argc` after the compiler's `push` (every verb printed usage), and `mmap`'s
  return was tested as `s < 0`. Also: no libgcc (`/` needs a hand-written
  divide), `VIDIOC_STREAMON` needs a pointer, and uClibc exports
  `__uClibc_main`, not `__libc_start_main`.
- **Capture works**: `tools/video/v4l2_probe` — V4L2 *multi-planar* on
  `/dev/video7` (rkisp_mainpath), NV12 2304x1296, 4,478,976 bytes/frame.
- **3A works**: `tools/video/aiq_probe` starts librkaiq standalone once the
  sensor's media entity name is right (`m00_b_os03b10 4-003c`, found with the new
  `media_enum`); AE raised mean luma 32 -> 67.
- **Night vision works**: IR-cut is two latching coils (gpio2 = night pulse,
  gpio1 = day pulse) and the IR LEDs are gpio64. With IR on and the filter out,
  the same scene reads mean **228** instead of 32.
- **H.264 was thought blocked** by a `VENC_CHN_ATTR_S` layout mismatch. That was
  wrong — see the 2026-11-29 entry above; the encoder works.
- New tooling: `tools/console-card/devsh.sh` (telnet runner) and
  `tftp_serve.py` (LAN delivery; note host firewalld blocks udp/69 by default),
  plus `tools/video/{mpi_probe,mpi_vi,media_enum,v4l2_probe,aiq_probe,venc_probe}`.

### 2026-11-28 (4) - bench PSU connected; three CLI bugs found before use
User connected a USB-controlled power supply (Odroid Smart Power v1) controllable
via `/home/user/repos/smartpowercli`. Wrote `memory-bank/power-control.md`.

**Two blockers, both host-side, both needing one root action:**

1. **No SD card inserted.** No `mmcblk*` exists at all, so `stage-card.sh` has
   nothing to write to. (The script correctly refuses non-vfat targets, so it
   cannot damage anything meanwhile.)
2. **`/dev/hidraw0` is `crw------- root root`.** `isac` is not root and
   `sudo -n` reports a password is required, so the PSU cannot be opened at all.
   udev rule supplied in `power-control.md`.

**PSU identified despite a misleading name.** It enumerates as
`04d8:003f Microchip "Simple HID Device Demo"` → `/dev/hidraw0`, not as an Odroid
VID/PID, so nothing in `lsusb` says "Odroid". The `1608:0182`/`1608:0186`
"Inside Out Networks" entries are **hubs**, not serial ports — there is still no
`/dev/ttyUSB*`; the only console remains the J-Link's `ttyACM0`.

**The protocol has no absolute on/off, only a toggle (`0x82`).** So the
resulting state is the *parity* of toggles sent, and a blind single `onoff` can
turn the camera off instead of on. A verified off→on helper sketch is in
`power-control.md`.

**Three upstream CLI bugs, reproduced with `strace`, not inferred:**
- `open_device()` returns **1** on failure while callers test `fd < 0`. Since 1
  is **stdout**, the command byte is written to stdout and then stdout is
  **closed**: observed `write(1, "\201\0\0\0", 4)` then `close(1)`. All later
  output dies with `EBADF` — including the `Data:` report.
- **It exits 0 even when the device cannot be opened.** Confirmed against the
  real `/dev/hidraw0` (EACCES): exit code 0. Automation must not trust `$?`.
- Cosmetic but real: the argc-error message prints `argv[1]` (device path) where
  it means the command; and four `strncpy`s into 12-byte buffers are not
  NUL-terminated if a field ever fills.

The CLI is built (`build/smartpowercli`, gcc rc 0) and otherwise untouched — the
bugs are recorded, not patched, since it is the user's separate repo.

**Silver lining:** power is now scriptable, so the "listen on UART, cycle power,
keep the boot log" primitive becomes automatable for every future flash test —
once the udev rule exists.

### 2026-11-28 (3) - built `tools/console-card/`: root shell via the SD hook
Since the stock firmware has no kernel console, the shell that guideline G1
depends on has to come from elsewhere. `app.sh:101` supplies it: it copies
`/mnt/sdcard/iq.sh` to `/tmp`, chmods 777 and runs it **as root, on every boot,
with no signature check**. Built a card around that.

**New: `tools/console-card/`**
- `iq.sh` - starts busybox `telnetd` on port 23, stages the ARM tools, and
  writes a G6 baseline (`/proc/version`, `/proc/mtd`, `mount`, `df`, `free`,
  `ps`, `dmesg`, `ptz_bin ver`, `spk_alsa probe`) to the card.
- `stage-card.sh` - copies `iq.sh` + `ptz_bin` + `spk_alsa` to a FAT32 card.
  Refuses unless the target is a real **vfat mount** and not a system path, and
  never formats or touches a block device.
- `check_script_cmds.py` - verifies every command a script calls actually
  exists on the device.
- `README.md` - the evidence table and the risks.

**Two real bugs caught before the camera ever saw the script:**
1. **This busybox has no `uname`, no `tail`, no `head`.** The first draft used
   all three; they'd have failed silently at boot. Replaced with
   `cat /proc/version` and a whole `dmesg` dump. Found by checking the applet
   name table, not by assuming a full busybox.
2. The checker itself had false positives on `$(( ))` and `|` inside quoted
   strings. Fixed, then regression-tested both directions: it catches injected
   `uname`/`tail`/bogus commands, and does not flag arithmetic, assignments,
   `$( )`, backticks, or quoted pipes.

**Verified offline** (in `README.md`, with the method for each): `telnetd` is in
the applet name table of a 120-applet build (its *help* strings are absent only
because `CONFIG_FEATURE_*_HELP` is off); `login`/`getty` also present;
`root`/`rockchip` reproduces the shipped shadow hash exactly; inittab's
`mount -a` (which mounts `devpts` from fstab) precedes `rcS`, so ptys exist
before `iq.sh` runs; `appfs.sh` is called in the foreground so `iq.sh` starts
after the app is up; no bashisms (`[[ ]]`, arrays, `function`, `local`).
`ptz_bin`/`spk_alsa` are ARM EABI5 static.

**Safety choices:** no `update/version` and no `Factory/.ats_flag` on the card,
so the flash path and `factory_config.sh` cannot trigger. `ptz_bin init`/`go` are
deliberately **not** run at boot — they move the camera; only the read-only
`ver` and `spk_alsa probe` run automatically.

As a regression test the checker also passes all six shipped scripts clean
(`app.sh`, `appfs.sh`, `guard.sh`, `wificonnect.sh`, `S21appinit`, `rcS`).

**Not yet run on hardware.** One power cycle proves or disproves it.

### 2026-11-28 (2) - HARDWARE: UART captured, but the camera has no kernel console
Camera powered up with a listener already running. **The full pre-Linux boot
chain came through cleanly, then output stops dead at `Starting kernel ...` and
never resumes** — no kernel log, no prompt, no echo to a written `\r`.

Capture preserved: `reports/c220-boot-log-20261128-2109.txt`, 2318 bytes,
sha256 `bc08f2b9e83b094dd14064e1700775cff62bf362672ca9922a2780053c4b42d3`.

**Root cause: the boot kernel has no console at all.** Verified three ways:
1. Boot DTB `0x3d0000-fit/fdt`: `/serial@20540000 -> status = "disabled"`, while
   `/fiq-debugger` is `okay` with `rockchip,serial-id = 0`. Same in the recovery
   DTB.
2. Boot kernel byte occurrences: `ttyFIQ` **0**, `fiq_debugger` **0**,
   `fiq-debugger` **0**, `rockchip,fiq-debugger` **0**. The 8250 driver *is*
   present (`serial8250` 38, `ttyS%d` 1) but its DT node is disabled and
   `console=` names `ttyFIQ0`.
3. `console=ttyFIQ0 earlycon=uart8250,...` in `/chosen`, and `earlycon` has no
   `keep_bootcon`, so the early console dies exactly at handoff.

**The recovery kernel is different** — it *does* carry the driver: `ttyFIQ` 3,
`fiq_debugger` 8, `fiq-debugger` 7. The vendor compiled the console out of
production only.

This **falsifies** the runbook's central claim ("you get the kernel console and
the root shell, which is the part that matters"). U-Boot is the only thing that
talks, and it is deliberately non-interactive: `bootdelay=0`, and the device
prints `Cmd interface: disabled`.

**Live confirmations of previously static findings** (free and welcome):
- `## Verified-boot: 0` — verified boot really is off, printed by the device.
- `FIT: no signed, no conf required` — the device's own words for the
  hash-only/no-signature conclusion.
- `JEDEC id bytes: c2, 20, 18` — exactly what `hardware.md` predicted for
  `KH25L12833` (Macronix-compatible).
- `total 16 MiB`, `sfc cmd=03H(6BH-x4)` (quad read), `DRAM: 64 MiB`.
- U-Boot digests `c87dd6cfbc…` / `8fec05bd71…` match the statically recorded
  values, as do the kernel/fdt `sha256+ OK` checks.

**Camera is fully alive despite the silent console:** ICMP answers on
`192.168.1.50`, MAC `90:bf:d9:ad:3d:e0` = DID `<redacted-did>` carved from the
config partition.

**Consequence for the plan:** "get a shell over UART" (guideline G1) is not
available as written. The cheapest live-shell route is now the **SD-card
`iq.sh` hook** (`app.sh:101`, copied to `/tmp`, chmod 777, run as root every
boot, no signature), optionally combined with enabling busybox **`telnetd`**
(the applet ships; `app.sh:97` has `#telnetd &` commented out) for an
interactive shell over the LAN.

Also corrected: `uart.md` throughout (new "Hardware result" section at the top,
short-version table, the false shell promise, the closed reachability log, the
silence-diagnosis table) and the console section of the guide.

**Method note worth keeping:** `grep -c` on a raw kernel image counts matching
*lines*, not occurrences, and gives nonsense. Use `data.count(needle)`.

### 2026-11-28 (1) - first hardware contact: serial bridge silent, camera unpowered
The user attached a USB serial bridge as `/dev/ttyACM0`. Host side worked
perfectly, **zero bytes in ~25 s across six baud rates**. Resolution: **the
camera was simply not powered** (user confirmed), which the ARP `INCOMPLETE`
check had already suggested.

**One correction found by inspecting rather than assuming:** the bridge is not a
CP2102/CH340. `udevadm info` identifies it as a SEGGER **J-Link OB**
(`1366:0105`, serial `000440276656`), which is why it is `/dev/ttyACM0`
(CDC-ACM) and not `/dev/ttyUSB0`. Its VCOM is byte-transparent and usable.
`JLinkExe`/`JLinkGDBServer` are **not installed**, so the probe cannot be
queried from this host. (`/usr/bin/jlink` on PATH is the unrelated Java tool — a
real trap for anyone grepping for "jlink".)

Reachability evidence, all run: `stty` 115200 8N1 raw OK; read-only listen 6 s
→ 0 bytes; one bare `\r` then 4 s → 0 bytes; `TIOCMGET` → `DTR RTS CTS` with
caller-set lines honoured; 5 s with DTR+RTS asserted → 0 bytes; baud sweep
9600 / 57600 / 115200 / 921600 / 1.5 M / 3 M → **0 bytes at every rate**. The
zero-at-every-baud result **ruled out baud mismatch** (wrong baud gives garbage,
not silence).

### 2026-11-01 (final4) - working procedure guide for UART + firmware testing
Wrote `guides/c220-uart-and-fw-testing.md`: the runbook tying together `uart.md`
(parameters) and `verification.md` (ladder) into an ordered procedure with
guidelines, bench setup, image build, staged flash, rollback and a results
template.

Eight guidelines, each encoding a constraint discovered earlier:
- **G1 get a shell before flashing** — a bad `home` is not SD-recoverable,
  because `app.sh` lives in `/home` and the recovery ramdisk's `RkLunch.sh` also
  runs `/home/script/app.sh`.
- G2 never connect adapter VCC; G3 keep the original image on the card;
  G4 prove the repack pipeline with an unmodified image first (priced honestly
  as diagnostic, not protective); G5 never flash the boot chain without a dump;
  G6 capture a baseline; G7 the card is a root test harness via `iq.sh`;
  G8 distrust every "should work".
- Rollback section covers four escalating cases, from "image mounts but app is
  broken" (`flashcp` the original) to "no console, no boot" (maskrom).

**A real bug was caught by executing the guide's own commands**: the initial
`dd ... bs=1024 skip=1776` carve is wrong, because `0x6f0000` = 7274496 is *not*
a multiple of 1024. It silently produced a file with no valid SquashFS
superblock. Fixed to `bs=1 skip=$((0x6f0000))` and added
`unsquashfs -s home-orig.sqfs` as the check that catches it.

Every host-side command in the guide was run: carve, extract, repack,
`diff -rq` pipeline proof (clean), the SquashFS header shape check, card staging
and simulation (camera would accept the card), and `sh -n` on the `iq.sh`
snippet. Only the on-device steps are unexecuted.

### 2026-11-01 (final3) - repo initialised, video branch started
Created a git repository in `/home/user/repos/eufy-c220-open-dev` and opened a `video`
branch for the remaining work.

- **`.gitignore` is deliberate, not boilerplate.** It excludes `eufy_fw.bin`
  (17 MB), `eufy_fw.bin.extracted/` (46 MB), the generated
  `tools/sdupdate/sign_priv.pem` + `public_key.der`, all `*.pem`/`*.der`/`*.key`,
  scratch dumps and built binaries. Verified with `git check-ignore` that all
  seven sensitive/large paths are ignored.
- **`README.md` carries the disclosure warning at the top**, because the memory
  bank records real device credentials verbatim by decision 0001 — the repo must
  not go to a public remote.
- `main` = 34 tracked files, no binaries, no firmware, no keys.
- `video` = `main` + `memory-bank/video-plan.md`: the evidence base for video
  work, including the capture/encode symbol list, the `/dev/video0-3` +
  `/dev/mpi` nodes, the app's known encoder settings, and the discovery that
  `/home/tools/webrtc_client` is a **full shipped WebRTC stack (ICE, DTLS-SRTP,
  SDP)** whose launch line `appfs.sh` has commented out.
- Recorded the constraint that matters most for a streamer: `guard.sh` kills any
  process over 8 MB PSS every 300 s and does not respawn — and it watches the
  name `webrtc_client`, so a custom streamer must not use that name.

### 2026-11-01 (final2) - ALSA playback tool: speaker closed out
Built `tools/audio/spk_alsa` — the working speaker playback path, replacing the
MPI approach that was stuck on an unrecoverable vendor struct.

**Why ALSA:** the kernel DTB describes the audio hardware as an ordinary ASoC
`simple-audio-card` (`/acodec-sound`, `rv1103b-acodec`, i2s, mclk-fs 256, codec
`rockchip,rv1103b-codec` at `acodec@20e20000`), so the kernel exposes a standard
ALSA PCM node. Driving it needs only ioctl numbers — no `librockit`, no
`MB_BLK`.

- `spk_alsa.c`: **4.2 KB freestanding static ARM binary**, 0 NEEDED, 0
  PT_INTERP. Verbs: `probe`, `tone [secs]` (generates a ~290 Hz wave internally,
  needs no file), `play <file.s16le>`.
- **Constants verified against the authoritative header**, not guessed:
  `verify_alsa_constants.py` parses `/usr/include/sound/asound.h` and confirms
  all 7 ioctl numbers (`PVERSION 0x80044100`, `HW_PARAMS 0xc25c4111`,
  `PREPARE 0x4140`, `START 0x4142`, `DROP 0x4143`, `DRAIN 0x4144`,
  `WRITEI_FRAMES 0x400c4150`) and all 15 param indices (ACCESS..TICK_TIME).
- **Caught a real derivation error**: I first assumed `SAMPLE_BITS = 3` (compact
  enum); it is actually **8**, which shifts every interval index. Sizes were
  right, indices were not. Fixed by parsing the header instead of deriving.
- Struct layout cross-checked by compiling for 32-bit ARM: `sizeof = 0x25c =
  604`, offsets `intervals=260, rmask=512, fifo_size=536` — identical to the
  header's layout. (Host reports 608 only from 64-bit `reserved[]` alignment.)
- Build gotcha recorded: `-fno-builtin -ffreestanding` is **required**, else gcc
  rewrites the struct-clear loop and string helper into `memset`/`strlen` calls
  that do not exist under `-nostdlib`.

**Unverified** (no ARM execution, no camera): whether the node is
`pcmC0D0p` vs another card index, and whether the codec accepts 16 kHz mono
S16_LE. `spk_alsa probe` answers the first; `HW_PARAMS` failure means change the
rate.

`spk_bin` (MPI) is retained for its working volume/mute path and as
documentation of the recovered MPI interface.

### 2026-11-01 (final) - software-only firmware update proven + speaker tool
Two deliverables: an SD-card update path that needs **no camera opening**, and a
speaker tool.

**Software-only firmware update — DONE, and it is the answer to "no opening".**
Built `tools/sdupdate/`:
- Established that `write_to_flash.sh` takes *everything* it verifies against
  from the SD card: `wolfssl_device` (the verifier), `public_key.der` (the key),
  `sd_update_prepare`. None of the three exist anywhere in the firmware (0 string
  hits, 0 files), so the signature check is fully self-referential.
- `mksdupdate.sh` generates an RSA-2048 keypair, ships a shell stand-in for
  `wolfssl_device` with the same CLI/exit contract, pads images with `0xFF` to
  the exact partition size, signs them, and writes `flash_info.txt` + `version`.
- `simulate_write_to_flash.sh` replays `write_to_flash.sh`'s real control flow
  offline. Staged a genuine `home` image and got **all checks OK**: version gate,
  `sd_update_prepare`, signature accepted, `home -> /dev/mtd8`, size fits.
- Confirmed the verifier is not a rubber stamp: one flipped byte → rc 1,
  restored → rc 0.
- Documented the traps that would silently fail: `version` must differ from
  `/home/version`, filename must match an mtd name, `flashcp` writes the whole
  file, and a card left in reflashes on **every** boot.

**Speaker tool.** Built `tools/audio/spk_bin` (6 KB) and solved the linking
problem that looked blocking:
- `RK_MPI_AO_*` lives in `librockit.so`, so this **cannot** be freestanding like
  `ptz_bin` — MPI is not a syscall.
- Solution: link the **device's own** `librockit.so` + `libc.so.0` by absolute
  path with `-nostdlib -nostartfiles` and
  `--dynamic-linker=/lib/ld-uClibc.so.0`. The host never needs a uClibc sysroot.
- Verified: `INTERP = /lib/ld-uClibc.so.0`, `NEEDED = librockit.so, libc.so.0`,
  7 `R_ARM_JUMP_SLOT` entries for MPI, and **0 unresolved symbols** against the
  device libraries.
- Recovered the MPI call shapes from `baize_eufy` call sites
  (`RK_MPI_SYS_Init`, `AO_SetVolume(chn,vol)` @0x20f22c, `AO_SetMute` @0x20f2dc,
  `AO_EnableChn` @0x20f844, `AO_DisableChn` @0x20f89c).
- **Honest limitation**: `play` does not make sound. Pushing PCM needs
  `RK_MPI_AO_SendFrame` with a vendor `MB_BLK`/`AUDIO_FRAME` struct whose layout
  is internal to librockit and is not recoverable the way the motor ioctls were.
  Recorded three routes forward, and the best one is **bypass MPI entirely** and
  drive `/dev/snd/pcmC0D0p` with ALSA `SNDRV_PCM_IOCTL_*`, which the DTB shows is
  a plain `simple-audio-card` (`rv1103b-acodec`, i2s, mclk-fs 256).

### 2026-11-01 (later still) - tools installed, PTZ tool built, home repack proven
User asked to install the tools and "try the tricks". No camera or serial
adapter is attached, so all hardware routes are prepared-but-untested; the
software routes were actually exercised.

**Installed**: `rkdeveloptool 1.32`, `flashrom 1.8.0` (lands in `/usr/sbin`,
not on PATH), `cross-arm-gcc13 13.5`. Details in `tooling-setup.md`.
`rkdeveloptool ld` correctly reports "not found any devices!"; `flashrom -L`
shows `ch341a_spi` available.

**Built a real PTZ tool** (`tools/ptz/`, full write-up in its README):
- Recovered the ioctl protocol from **both** ends. `motor_drv.ko` masks
  `(cmd>>8)&0xff` and rejects anything but `0x6d`; `baize_eufy`'s PAL layer
  gives the actual numbers: INIT `0x6d01`, POSITION_GET `0x6d02`, GO `0x6d03`,
  STOP `0x6d05`, GET_STATUS `0x6d06`, REMAIN_TIME `0x6d08` (**never called by
  the app**), GET_VERSION `0x6d63`.
- **Solved the struct layout** that was the open question last session. At
  `0x21b6ac` the app swaps eight GPIO words across two memory windows
  (`+0x40<->+0x50`, `+0x44<->+0x54`), and INIT copies 92 bytes from `+0x38`.
  Therefore payload `int[7..10]` = H GPIOs 72,73,74,75 and `int[11..14]` =
  V GPIOs 68,69,70,71 — which matches `tl_motor.json` exactly, confirming it.
- GO payload is 16 bytes; `int[2]` is a speed field the app clamps to `>= 10`.
- Shipped as a **2.8 KB freestanding ARM static binary**: `-nostdlib
  -nostartfiles`, raw `svc 0`, **0** NEEDED, **0** PT_INTERP. This is the only
  way to run on the camera from a glibc-only host.
- Two build traps fixed: `-lgcc` drags in `raise()` via `__aeabi_idivmod`
  (removed all integer division, using a `umull` constant verified exact over
  the full 32-bit range), and `_start` cannot `return` (exit via `exit_group`).
- `verify_protocol.py` passes all checks, including a live `ioctl()` on a
  regular fd returning `ENOTTY`, which proves cmd/arg pass through intact.

**Proved the `home` repack path end to end** (the thing that makes the SD drop
possible):
- Extracted mtd8, repacked with `-comp xz -b 131072`: faithful to **401 bytes**
  (`6792427` vs `6792026`), `diff -rq` round-trip clean, 115 files.
- Dropping the five apps `appfs.sh` already keeps disabled yields
  `5103089` bytes → **1672 KiB (1.6 MB) headroom**, and the result extracts
  cleanly with only `baize_eufy`, `log_eufy`, `resource_scheduler`,
  `system_call_daemon`, `t8418n_sn` left in `app/`.
- **Corrected an earlier estimate**: the previously-recorded "~3.9 MB freed" was
  wrong — it summed raw file sizes that were already xz-compressed. Real gain is
  ~1.6 MB. Original uid/gid is 1000/1000, so repack as a normal user.

Nothing was written to the camera or to `eufy_fw.bin`; all experiments ran in
`/tmp/home-test`.

### 2026-11-01 (later still) - hardware identified: RV1103B + KH25L12833
User supplied the MCU and flash part. Wrote `hardware.md`.

- **Flash ID corrected**: `KH23L12833` has zero public footprint, but
  `KH25L12833` is a real part and matches perfectly — **128 Mbit (16 MiB)**
  serial NOR, SOP-8 208mil, KHIC/Mxtran (`KH25L12833F6760ver10.pdf`), equivalent
  to Macronix `MX25L12833F`. The `2`/`5` is almost certainly a transcription
  slip. Capacity cross-check: the firmware's flash portion is exactly
  `0x1000000` = 16,777,216 bytes, and the MTD map ends exactly there.
- Recovered a **reference hash** for verifying any chip dump:
  `sha256(fw[0:0x1000000]) = 178694425edbc9f16ca8b9eaca772b861797590b1ace7541ba3a5d39ddf45092`
  (distinct from the whole-file `ceb9bb14…` because of the 272-byte trailer).
- **Recovery story improved**: BootROM reads the `idblock` at `0x010000`; if it
  is blank the SoC falls to USB download, and this U-Boot build contains
  `enter rockusb/bootrom download mode`, `Enter rockusb failed, fallback to
  bootrom`, `enter Rockusb!`, `rbrom`, `boot mode: loader`. So maskrom →
  `rkdeveloptool` → rewrite idblock is a real un-brick path. Unverified caveat:
  if an OTP `secure_boot` bit is burned, maskrom will reject an unsigned
  idblock. OTP state is not in the image (no meaningful `otp`/`efuse` strings).
- **Flash controller found in the kernel DTB**: `/spi@20d40000/flash@0`,
  `compatible = "jedec,spi-nor"`, `spi-max-frequency = 75000000`,
  `spi-rx-bus-width = 4` (quad read), `rockchip,normal-rates =
  [400000000, 0, 400000000]`, under a Rockchip `fspi` controller. Quad mode and
  75 MHz make naive in-circuit clip reads unreliable — hold the SoC in reset or
  lift the chip.
- Host tooling gap recorded: no `flashrom`, `rkdeveloptool`, or `upgrade_tool`
  installed (`lsusb` and `screen` are present). Maskrom enumerates as
  `2207:110c`.

### 2026-11-01 (later) - target confirmed, app-free control plan
User confirmed the model is the **eufy Indoor Cam C220 (T8418N)** and stated the
real objective: stream video + control speaker and PTZ **without the app**.
Wrote `app-free-control.md`.

Findings that change the approach:
- **No RTSP and no ONVIF server.** Every library reports zero RTSP symbols; the
  `Invalid method for RTSP/x.x request` string is llhttp's parser error table
  (it sits among the HTTP/ICE ones), and `rtsp://%s/live%d` is a URL the camera
  *consumes* for its NAS feature. This retracts an intermediate hypothesis.
- **No local HTTP/setup API** either: `/hub/get_bind_qrcode` and friends are
  cloud RPC paths, not listeners.
- Video is therefore cloud-P2P only on stock firmware; `cs2p2p` (ThroughTek
  Kalay) is **statically linked** into `baize_eufy` with `p2p_license`
  embedded, so there is no addressable client library to reuse offline.
- **`home` (mtd8) is the rebuildable lever**: verified boot is hash-only, and
  `app.sh` already runs `/mnt/sdcard/iq.sh` and (gated) `factory_config.sh` as
  root with no signature. Measured constraint: `home` has only **23 KiB**
  headroom, but five apps (`ai_eufy`, `record_eufy`, `embdb_eufy`,
  `push_muxer_baize`, `webrtc_client`) are **already disabled** in
  `appfs/appfs.sh`; dropping them was later measured to free **1.6 MB** (the
  original estimate of 3.9 MB wrongly summed already-compressed size).
- **PTZ ioctl scheme recovered**: `motor_ioctl` masks `(cmd>>8)&0xff` and
  requires **`0x6d`**, switching on the low byte (cases 1,2,4,6,8,99); subcmd 1
  is INIT (`_copy_from_user`, 92 bytes, then 8 `motor_gpio_init` calls), 2 is
  POSITION_GET (`_copy_to_user`), 8 is GET_RUNNING_REMAIN_TIME. Device is
  `/dev/motor`. Surfaces are GPIO 68-75, matching `tl_motor.json`.
- **Speaker has no shell tool**: no `aplay`/`tinyplay`/`amixer`/ALSA in the
  rootfs; the codec (`rockchip,rv1103b-codec`, `acodec@20e20000`) is driven
  through Rockchip MPI (`librockit.so`, `/dev/mpi`, `RK_MPI_AO_SetVolume`/
  `_SetMute`) and `baize_eufy`'s audio manager.
- Other privileged paths confirmed: UART console `ttyFIQ0` on `serial@20540000`
  with `::respawn:-/bin/sh` live in `/etc/inittab`; `/tmp` is tmpfs with no
  `noexec`, so scripts run from it; `flashcp` exists at `/usr/bin/flashcp`.

Corrected a stale note: `guard.sh` has **no** 20-thread limit and does not
respawn killed processes; it only kills on PSS > 8192 KB every 300 s.

### 2026-11-01 - mithril 0.4.0 assessment + three open questions resolved
Ran `mithril 0.4.0` over the image and tree, then verified every claim by hand.
Full write-up in `memory-bank/mithril-assessment.md`.

**Verified as correct** (independent re-check): SBOM for linux_kernel 5.10.209,
busybox 1.36.1, uClibc 1.0.50, U-Boot 2017.09, wpa_supplicant 2.9,
mbed TLS 2.25.0; the root md5crypt hash (`openssl passwd -1` reproduces it);
"FIT has signature nodes but nothing `required`" — agrees with our
hash-only-verified-boot conclusion.

**Defects found in mithril's output** (all reproduced, not inferred):
- `--secrets` returns **0 findings** for the JFFS2 `log` partition, which
  actually contains the WiFi PSK and the AWS access key id. Cause: the content
  engine's "text-ish" gate samples only the first 512 bytes of each 4096-byte
  block and skips the whole block when that sample looks binary; `eufy.db`'s
  leading NUL padding makes block 0 look binary, so the scanner jumps from 0 to
  0x1000 and steps over a plaintext key at 0x1598. Minimal reproducer confirmed.
  A user rule with the same anchor does not help — the gate is upstream of rules.
- Reproducing that gate over the whole tree: **14.1% of bytes scanned**
  (19.3 MB of 136.8 MB); `baize_eufy` only 17.3%, `embdb_eufy` 7.5%.
- 14 of its 17 `--secrets` hits are the **mbedTLS test CA corpus** inside
  `libmbedx509.so.1`, proven via that library's symbol table
  (`mbedtls_test_ca_key_*_pem` etc. as GLOBAL OBJECTs in `.rodata`).
- `--keys` reports nothing even though the image ships a private key + matching
  cert; the pass only inspects public keys, so it cannot see this.
- `uboot-console-interruptible` on `bootdelay=0` is backwards: per U-Boot's
  `doc/README.autoboot`, 0 is only interruptible with
  `CONFIG_ZERO_BOOTDELAY_CHECK`, so 0 is the hardened value.
- `--kernel-cves-full` reports **4,366 "applicable"** kernel CVEs; that is a
  version-range match, not a verdict. Confirmed mithril has no config evidence
  here (no IKCFG, no kallsyms — the two apparent token-table hits are identity
  sequences 0..255, false positives; only 3 of 28 gate symbols appear as byte
  runs). Kernel CVE status is **unresolved**, not 4,366 holes.

**Open questions resolved:**
1. Environment CRC **solved**: `fw[0:4]` is `crc32(fw[4:0x10000])` =
   `0x030a2f86` stored **little-endian** (so the bytes read `86 2f 0a 03`).
   The CRC covers the whole 64 KiB partition minus the 4-byte header, NUL
   padding included. Previous note was a byte-order misread.
2. The "future-dated" timestamps question **withdrawn**: the host clock is
   2026-11-01, so every timestamp in the image is in the past and the whole
   sequence is internally consistent.
3. `libeufysdk.so` key handling narrowed: `getAesKey`@0x127a4 copies a 65-byte
   field from the caller's context struct at `+0x53c9` (so key material is
   per-context, not a firmware constant), then applies a hardcoded
   divide-by-3-derived repeating transform; `getAesKeyC` uses a hardcoded
   48-byte alphabet `abcdefghijklmnopqrstuvwxyz0123456789~_ABCDEFGHIJ` from
   `.rodata` at **0x45a50**.

**Still unknown**: the mtd13 trailing `78 dd 56 cc` (exhaustively tested against
crc32 of every prefix length, adler32, sum32, CRC-32C, CRC-32K — no match).

**New artifacts**: `tools/fdtparse.py` (working FDT parser, dtc substitute),
`tools/fit/*-fit.fdt` (the three FIT structures carved from the partitions),
`reports/mithril-sbom.{cdx,spdx}.json`, `memory-bank/mithril-assessment.md`.

**New security finding worth escalating**: busybox **1.36.1** is in range for
`CVE-2022-48174` (stack overflow in `ash.c:6030`, NVD: affected "up to and
including 1.36.1"). `bin/sh` is that `ash`, every shipped script runs under it,
and several of them interpolate unquoted variables (`wificonnect.sh:29` is even
missing the space before `]`; `wificonnect.sh:9` uses `$ssid` unquoted).
Separately, `wificonnect.sh:36` / `wificonnect_c.sh:36` pipe a live
wpa_supplicant log stream (influenced by nearby 802.11 frames) into `awk` as
root — an attacker-influenced-input precedent in the same scripts, though `awk`
is a different code path from the `ash` bug. Neither is a proven exploit: no
attacker path to the shell itself is established. Still the first component CVE
here with both a present binary and a plausible input path.

**Update-path fact corrected**: `public_key.der` and `wolfssl_device` are
**not in the image at all** — the SD update path's trust anchor is supplied
entirely by the SD card. And `libota.so`'s `EufyOta_CheckFileSha256` is a
plain 32-byte `memcmp` of an unkeyed digest, so the OTA path must not be
described as "signed" without further work.

### 2025-11-01 - session zero: full first-pass static analysis
- Created the Memory Bank (did not exist).
- Identified target: eufy (Anker) security camera on Rockchip RV1103B,
  16 MiB SPI NOR, Linux 5.10.209, uClibc-ng, SquashFS 4.0 + JFFS2.
- Decoded the 14-partition MTD map from the U-Boot env; verified it sums to
  exactly 0x1000000.
- Ran binwalk 3.1.0, `moria -A -E`, `moria -e -A`; produced
  `eufy_fw.bin.extracted/` (46 MB, 1 benign jffs2 gzip diagnostic).
- Hand-parsed all three FIT DTBs (dtc unavailable) and recorded every
  data-position/data-size.
- Recomputed all 8 FIT sha256 hashes: **all verify**.
- Established FIT RSA signatures are absent from the image and RSA is not
  compiled into U-Boot: hash-only verified boot.
- Cracked root MD5-crypt password -> `rockchip`.
- Recovered an unencrypted RSA-2048 private key + matching (expired) cert from
  `home/config/`.
- Recovered real factory/device data from the JFFS2 `log` partition: serial,
  DID, WiFi SSID/PSK, room name, LAN IP, static AWS-key S3 URL, account token.
- Decompiled `EUFY_IPC_EncFrame` in `baize_eufy` via REA; found a fail-open
  crypto downgrade and a weak key generator.
- Documented two unexplained checksums and a 272-byte appended trailer as open
  questions rather than guessing.

## Current status
Layout, boot chain and app-stack are understood, and the target is confirmed as
the **Indoor Cam C220 (T8418N)**. The user's actual goal — video streaming plus
speaker and PTZ control without the app — is now scoped in
`app-free-control.md`: no RTSP/ONVIF/local-API exists, so the route is UART
console first, then a rebuilt `home` partition (hash-only verified boot permits
it). PTZ has a recovered ioctl interface and a working static binary; the
speaker's MPI volume/mute path is built but PCM playback should be done via ALSA
(`/dev/snd/pcmC0D0p`) rather than MPI.

**Hardware status (2026-11-28): UART is proven, but there is no kernel console.**
The boot chain is confirmed working on hardware and the full U-Boot log is
captured (`reports/c220-boot-log-*.txt`), including live confirmation of
`Verified-boot: 0`, `FIT: no signed, no conf required`, and the JEDEC ID
`c2 20 18`. But `/serial@20540000` is `disabled` in the boot DTB and the boot
kernel has **no** `fiq_debugger`/`ttyFIQ` driver, so `console=ttyFIQ0` goes
nowhere and Linux is silent. **A UART shell requires flashing.** The live-shell
route is the SD-card `iq.sh` hook (+ optionally enabling busybox `telnetd`).

## What works (verified)
- Partition carving by hand from the env string -> 14 named regions.
- moria extraction of: 3 FITs, 4 SquashFS, 1 JFFS2 (with nested gzip/tar),
  1 CPIO ramdisk, 3 DTBs.
- FIT image hash verification (Python `hashlib` over the recorded ranges),
  including the U-Boot LZMA payload and its decompressed digest.
- `openssl` public-half comparison proving `priv.key` matches `cert.pem`
  (digest `c78f025a…2fa3aa` from both sides).
- `openssl passwd -1` confirming `rockchip` for the root hash.
- REA: `search`, `xrefs`, `function` against the ARM ELF; `raw-binary` import
  for the headerless decompressed U-Boot.
- `tools/fdtparse.py` parses all three FIT structures and the kernel DTBs.
- `mithril` SBOM/CVE join (`--fetch-db --with-kernel-feed` mirror installed);
  SBOM artifacts written to `reports/`.
- Reproducing mithril's text-ish gate to quantify its coverage (14.1%).

## What's left to build / verify
- **Video without the app.** No RTSP server exists; options are (a) cloud P2P,
  (b) drive `librockit`/MPI + `/dev/video*` from a helper, or (c) replace
  `baize_eufy`. Option (b) is the realistic target; (c) is the largest job.
- **Speaker playback from a helper** — needs MPI `AO` plus the codec, since no
  CLI tool ships.
- **`MOTOR_DRV_CMD_GO` struct layout** — recover from `baize_eufy`'s caller, or
  determine empirically on a device with the UART console.
- **Kernel CVE surface**: blocked on a `.config`, `/proc/config.gz`, or hardware.
  Neither IKCFG nor kallsyms exists in this kernel image, so 31 curated checks
  stay undetermined and `--kernel-cves-full` output is noise.
- **OTA authenticity**: follow `EufyOta_VerifySplicePackage` /
  `EufyOta_CheckOtaPackage` and its caller in `baize_eufy`. `libota.so` itself
  only does unkeyed SHA-256/MD5.
- **Where the 65-byte key at context `+0x53c9` comes from** (per-device?
  per-session? derived from DID?).
- mtd13 trailing `78 dd 56 cc` — still unexplained.
- `recovery_app` (in the recovery ramdisk) — not yet analyzed.
- `libzxdmc.so` signaling auth flow.
- Re-verify the "no RSA signature" conclusion on hardware if it becomes
  available (raw-binary analysis cannot follow the U-Boot code paths).

## Known issues / caveats
- **The stock firmware has NO kernel console.** `/serial@20540000` is
  `status = "disabled"` in the boot DTB and the boot kernel lacks the
  `fiq_debugger`/`ttyFIQ` driver, so `console=ttyFIQ0` writes to nothing. UART
  gives the U-Boot log and then silence. This is by design, not a fault. The
  recovery kernel *does* have the driver — do not assume the two behave alike.
- **`bootdelay=0` and `Cmd interface: disabled`** mean U-Boot is non-interactive
  on stock firmware too. There is no console anywhere until something is flashed.
- **The bench serial bridge is a J-Link OB, not a CP2102/CH340.** It is
  `/dev/ttyACM0`, not `/dev/ttyUSB0`. Do not look for `JLinkExe`/
  `JLinkGDBServer` here — they are not installed, and `/usr/bin/jlink` is the
  unrelated Java linker.
- **`grep -c` on a raw kernel/binary image counts matching lines, not
  occurrences.** It produced meaningless numbers here; use
  `data.count(needle)` in Python when counting strings in a binary.
- The camera's LAN address is `192.168.1.50`, MAC `90:bf:d9:ad:3d:e0`. An ARP
  `INCOMPLETE` there means "not powered", and is the fastest power check.
- `dmesg` is not readable as a normal user on this host (`Operationen inte
  tillåten`), so USB enumeration messages were read from sysfs instead.
- `moria` reports `error:decompress` on 5 jffs2 gzip fragments; cosmetic.
- `file(1)` mislabels the decompressed ARM kernels as `Tower/XP rel 3 object`.
- **Do not trust a zero from `mithril --secrets`** on this image: only 14.1% of
  bytes get scanned, and the JFFS2 credential partition is skipped entirely.
  See `mithril-assessment.md`.
- `mithril --boot` on the raw `eufy_fw.bin` finds nothing (it keys on the
  `uboot-env.txt` basename and an FDT at offset 0). Point it at the extracted
  tree, or at `tools/fit/*-fit.fdt` for the FIT posture.
- `crypt` Python module is unavailable; use the `openssl passwd` CLI.
- Host clock is 2026-11-01; timestamps in the image are all in the past.

## Evolution of decisions
- Initially expected the FIT `sign-images` fields to mean verified boot was
  active. Evidence (no 256-byte signature property anywhere; no RSA symbols in
  U-Boot; U-Boot's own "requires CONFIG_FIT_SIGNATURE enabled" string present
  in a build that lacks the code) reversed that. Recorded in systemPatterns.md.
- Initially recorded the image's 2026 timestamps as suspicious "future" dates.
  Withdrawn this session once the host clock (2026-11-01) was checked.
- Initially described the env header CRC as over an "unidentified range".
  Corrected: it is `crc32(env[4:])`, little-endian — a byte-order misread.
- Initially treated `libmbedx509.so.1`'s embedded PEM/DER keys as possible
  vendor key material. Proven to be the upstream mbedTLS test corpus; must not
  be reported as a leak.
- Initially treated `mithril` as an authoritative scanner. Now scoped: useful
  for SBOM/CVE joining, unreliable for secrets on binary/slotted data.
## M5 - talk-back (2026-11-30)

Two-way audio works end to end: browser mic -> G.711 mu-law -> server resamples to
16 kHz -> `mic_udp play 8000` (its own process, blocking writes) -> codec.

The blocker was a hardware rate quirk, not routing: the codec consumes twice the
`hw_params` rate, so ALSA's accounting runs at half the real rate and refuses
writes that match the real content rate. Non-blocking writes therefore dropped
audio (choppy, with a delay that grew), pacing the writes made the loop deliver one
period per two (half speed), and mono content at the nominal rate played an octave
high. Splitting playback into its own process lets the writes block, which paces
them correctly and cannot drop audio. Capture runs separately and gets its 32 ms
periods back from that split.

Earlier in the same effort: the SAI digital loopback defaulted ON (numids 15/23)
and mixed playback into capture, and the browser's echo cancellation was gutting
the user's own voice once the talk-back latency exceeded what it could align.

## M6 - recording, PTZ homing, and a publishable package (2026-12-01)

The camera left the bench today: it is installed in its final position and runs from
mains, so the bench PSU can no longer power-cycle it and recovery from a hard hang is
a physical unplug. Nothing else changed for it - the SD card brought the entire stack
back unaided after the move (verified: `state=streaming`, uptime 111 s, WiFi -50 dBm,
binary md5 matching the repo, recording off, 48 clips on the card).

**Recording.** It was starting on every boot because `main.go` called
`rec.setEnabled(true)`; HA reported the camera as recording permanently. Now off
unless `-record` is passed. The other half of the request - browsing recordings from
the web UI - needed an MP4 muxer, because the recorder writes Annex-B and the camera
has no ffmpeg, gst, or `tail`/`head`, and browsers do not decode raw Annex-B. `mp4.go`
muxes a segment on first request into `/mnt/sdcard/rec/.mp4/` and serves it with range
support; `ffmpeg -f null -` decodes the result cleanly at 15/1 fps.

Two muxer bugs, both from reading the container spec carelessly: `tkhd`/`mvhd`
durations are in the **movie** timescale (1000), not the media timescale (750/1
`r_frame_rate`, 3874123788 frames), and `stts` was having its version/flags stripped
twice by passing an already-built box through `fullBox`.

**PTZ homing and parking.** Startup homing parked at mid but the GO was issued while
the driver was still stepping into the stop (`h_state=1 v_state=1 h_pos=2`), which
buzzes the head against the limit. The vendor's `TL_MotorResetSync` *sleeps*
`(limit+10)/pps` instead of polling, and that is the fix: `homeTimeout` 70 -> 30 s
plus a dwell before the park move. Then, because a camera that has been aimed at a
room wants that view back after a power cut rather than the middle of its travel,
`GET /api/ptz?cmd=savepark` records the position in `/mnt/sdcard/ptz.park` and homing
parks there; absent or unparsable means mid travel. Verified by parking to a hand-
written 1200/300 and reading back exactly that.

**Talk-back chop, second cushion.** The 400 ms FIFO lead was not the whole story.
`talk.debug` showed the input path was clean (10-11 writes per 2 s, 240 ms worst gap,
zero over 400 ms), and `/proc/asound/card0/pcm0p/sub0/status` showed RUNNING/XRUN
alternation at ~2:1: the playback PCM was underrunning. It now asks for `period*16`
(~256 ms of real slack, since the codec drains at twice the hw_params rate), with x8/x4
fallbacks; the status poll then held RUNNING for the whole tone.

**Publishable package.** The working repo cannot be published - `memory-bank/` records
the recovered credentials verbatim and `reports/` holds bench dumps, room photos and
voice samples - so `tools/release/make_release.py` assembles the release from an
allow-list and applies a redaction table. It refuses to emit a package while a
forbidden pattern survives, and the scan runs *last*, over everything including the
generated register, because the first draft shipped the verbatim secret strings inside
the very document that recorded hiding them. The table itself moved to a git-ignored
JSON file for the same reason. Output: `tools/release/dist/eufy-c220-open-0.1.0.tar.gz`
(376 KB, 152 files, sha256 `88f9b3be...`) plus a single-commit `git bundle` to push.
Verified by extracting it and building from it alone: `go build`/`go test`, the ptz and
audio freestanding builds, both protocol verifiers, and an independent text + `strings`
scan.

Open: the framing is still mid travel (aim, then `savepark`); HA `internal_url` is
`goblin.example.internal` while the certificate only covers `cave.example.host`, so TLS
verification fails; the licence (MIT) and the decision to publish are the user's.

## M7 - turnkey card, and a build that needs no firmware (2026-12-05)

The release was publishable but not *usable*: nothing in it built a camera in one
step, the README described the project instead of installing it, and the one tool
that needs Rockchip's libraries could not be built without the extracted vendor
firmware - which is deliberately not shipped. All three are gone.

**Linking against stubs instead of the vendor's .so files.** `vid_probe` imports
19 symbols from `librkaiq.so`, `librockit.so` and uClibc's `libc.so.0`. With no
extracted firmware, `tools/video/build.sh` now generates empty shared objects
that carry the real SONAMEs and define exactly those imports, so the link
produces the same `NEEDED` entries and the same `R_ARM_JUMP_SLOT` table, and the
camera's `ld-uClibc` resolves them against the real libraries at run time. Two
things the first attempt got wrong and the fix for each: passing
`--unresolved-symbols=ignore-all` without a stub leaves *no* relocations at all
(the calls become jumps to address 0), and a stub built with the host `cc` is
x86-64, which the ARM linker cannot read - it has to be built by the same cross
compiler. Data imports cannot be stubbed with a function, so the script detects
them (`readelf -s`, `UND` + `OBJECT`) and refuses instead of emitting something
that would fault on the camera.

Verified on the camera, not on faith: the stub-built `vid_probe`
(md5 `aa2208e4...`) was pushed to `/tmp` by TFTP, resolved all three libraries
through the device's loader and ran. The safe invocation is `vid_probe - 0 BAD`,
which fails the size parse before it touches AIQ or VENC; the real binary behaves
identically, including the pre-existing segfault on that exit path (it returns 1
from `real_main` and then crashes inside uClibc's exit, in both builds - found
while comparing them, not caused by the stub link). A careless `1x2` "invalid"
size was a valid one and started a second producer against a full CMA pool; the
running stack survived it, but that was luck, not a test design.

**`make-card.sh`** builds all five device tools and stages the card in one
command, with `--wifi`, `--mqtt`, `--no-build` and `--console-only`. It assumes
no distribution and installs nothing: it compiles a one-line probe with the
project's real flags to decide whether a cross compiler is usable at all, so a
soft-float gcc with a promising name is rejected instead of producing a broken
binary. Candidate names are tried in order and anything else goes in `CC=`. The
missing-tools message names tools, not package managers, and README.md carries a
table of what each one is for and what packages usually provide it.

**`stage-card.sh` now refuses an incomplete card.** It used to copy whatever
happened to exist, so staging before building produced a card that boots, starts
telnet, and has no video forty seconds later. It now fails with the list of
missing tools, takes `--console-only` for the old behaviour, prints the md5 of
everything staged, and checks `iq.sh` *and* `stack.sh` against the device's
120-applet busybox - skipping that check with an explicit message (exit 3) when
no firmware tree is around, which is the normal case for a release package.

**The public README is an installation guide now**: prerequisites per
distribution, the one command, first boot, finding the camera, the endpoints,
`savepark`, WiFi with rollback, optional auth token and Home Assistant, updating
a running camera over TFTP and `restack.sh`, and a symptom/cause troubleshooting
table. `make_release.py` gained `ROOT_SCRIPTS` so `make-card.sh` (with its exec
bit) is copied into the package root rather than silently omitted.

Proven from the artifact, not the source tree: `/tmp/rel8` was extracted to a
fresh directory, and the whole turnkey path ran there with `FW` unset - every
tool built, every binary was ARM EABI5, the busybox check skipped itself, and the
staged `vid_probe` md5 matched the binary that was run on the camera.
