# Changelog

## 0.3.1 — a build that assumes nothing about your distribution

Added
- `make-card.sh` states its requirements instead of guessing at them. It installs
  nothing, names no package manager, and checks up front: `python3`, `findmnt`,
  `file`, `md5sum`, `go`, and a cross compiler.
- The cross compiler is validated rather than assumed. A compiler is only
  accepted if it can build an ARMv7 hard-float object with
  `-march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16`; candidates are tried
  in order (`arm-linux-gnueabihf-gcc`, `arm-suse-linux-gnueabi-gcc`,
  `${CROSS_COMPILE}gcc`) and anything else is passed with `CC=`. A soft-float gcc
  that happens to be named right is rejected with that reason.

Changed
- The README's requirements are a table of tools and the packages they usually
  live in, not a list of install commands per distribution.
- Dropped the macOS claim: staging wants `findmnt` (util-linux) and `md5sum`
  (coreutils), which a stock macOS does not have. Linux, or WSL, is what the
  script is tested on.
- `tools/audio/build_mic.sh` derives `readelf` from `CC` instead of hardcoding
  `arm-none-eabi-readelf`, which few distributions ship.
- `tools/ptz/README.md` and the UART notes no longer tell you which `zypper`
  command to run.

Known bad
- Same as 0.3.0.

## 0.3.0 — one command to a working card, and a build that needs no firmware

Everything below runs on the assembled camera (T8418N, RV1103B), which boots the
whole stack from the SD card with no vendor app involved.

Added
- **`make-card.sh`** — build every device tool and stage a bootable card in one
  command: `./make-card.sh /run/media/$USER/CARD`. `--wifi` writes `wifi.conf`,
  `--mqtt` writes the broker config, `--no-build` reuses what is built,
  `--console-only` stages just the root shell.
- **The README is now an installation guide**, not a summary: what to install,
  the one command, first boot, finding the camera, the web/RTSP/snapshot
  endpoints, `savepark`, WiFi with rollback, optional password and Home
  Assistant, updating a running camera, and a symptom/cause troubleshooting
  table.
- `vid_probe` **builds without the vendor firmware.** With no extracted tree,
  `tools/video/build.sh` generates empty stub shared objects carrying the real
  SONAMEs and defining exactly the symbols the tool imports. The resulting
  binary has the same `NEEDED` entries and the same 19 `R_ARM_JUMP_SLOT`
  relocations as the one linked against `librockit.so`/`librkaiq.so`, and it was
  run on the camera to prove the device's `ld-uClibc` binds them. The release
  package is therefore buildable from source alone.
- `stage-card.sh` refuses to stage a full card while a required tool is missing,
  and prints an md5 of everything it wrote.

Changed
- `stage-card.sh` takes `--console-only` for the shell-only card (the old
  behaviour), and copies `vid_probe`/`mic_udp`/`c220rtsp` explicitly instead of
  quietly skipping whatever had not been built.
- `tools/console-card/README.md` no longer claims the hook is unproven on
  hardware, and documents what a full card contains.

Known bad
- The stub link cannot check the vendor ABI and refuses data-symbol imports;
  with `FW=` set, the real libraries are used and that check still happens.
- PTZ homing relies on a fixed dwell, not a stall report from the driver.
- No `qemu-arm` on the build host: ARM code is only ever exercised on the camera.

## 0.2.0 — night vision, and recordings that behave like recordings

Everything below runs on a bench camera (T8418N, RV1103B) with the vendor
application stopped and the stack started from the SD card by `iq.sh`.

Added since 0.1.0
- **Night vision.** The IR-cut filter and the IR LEDs are plain GPIOs, driven
  automatically. `day → night` follows the day-mode luma; `night → day` never
  believes the night-mode reading, because night mode is lit by the LEDs it just
  switched on and the AE normalises whatever light it gets. It probes instead:
  LEDs off, one unlit frame, two agreeing probes after a cool-off. The rule is a
  pure state machine (`tools/video/dn_logic.h`) with a host test that replays
  dark, dawn, dusk and forced-night scenes.
- **Recordings on their own page** (`/recordings`), because the list had grown to
  48 clips and buried the camera controls. Play (muxed to MP4 on demand),
  download, delete, and the free space left on the card.
- `DELETE /record/<segment>` with the guards that matter: the name must be exactly
  `seg-NNNNN.h264`, and the segment the recorder still has open is refused.
- `/api/status` carries `daynight` and `recording`, so the UI switches follow the
  camera instead of sitting on their defaults.
- `PREVIEW=1 go test -run TestPreview ./...` serves both pages with a stubbed API,
  so layout work needs no camera.

Fixed during the work that led here
- The IR-cut filter cycled on and off every ~1.6 s in the dark: one 35/60 luma
  window was applied to both directions, and each switch argued for the other
  state. Root cause and the probe that replaced it are in `docs/` and the tool's
  README.
- A forced night (the UI's override) did not restart the probe cool-off, so
  putting it back to `auto` returned to day a minute too early.
- The recordings row overflowed a phone viewport once it had five items (a grid
  column whose automatic minimum is min-content), and the timestamp collapsed to
  an ellipsis; below 560 px it takes its own line.
- Talk-back was choppy because the playback PCM had only `period*4` (~60 ms of
  real slack) while the codec drains at twice the `hw_params` rate; the player
  now asks for `period*16`, and `c220rtsp` holds a 400 ms lead before opening the
  FIFO.
- `c220rtsp` homes both PTZ axes at startup and parks them at half travel, so a
  boot after a power cut no longer points the camera at the ceiling.
- Recording started enabled on every boot; it is now off unless asked for.
- Segments are recorded as Annex-B H.264, which no browser decodes; they are
  muxed to MP4 on request and cached beside the recording.

Known bad
- PTZ homing relies on a fixed dwell, not a stall report from the driver.
- A few access units per recorded clip fail to decode (capture side, not the
  MP4 conversion).
- No `qemu-arm` on the build host: ARM code is only ever exercised on the camera.
- Native-resolution stills are implemented in the producer but not exposed.
- A full dark night with the new night-vision rule has not been observed end to
  end at the time of this package; the daylight and replay tests pass, the probe
  thresholds are a measured guess.

## 0.1.0 — first public package

Everything below runs on a bench camera (T8418N, RV1103B) with the vendor
application stopped and the stack started from the SD card by `iq.sh`.

Added
- `tools/console-card/`: SD-card staging, the `iq.sh` boot hook, `stack.sh`
  supervisor (survives power cycles, feeds the watchdog), TFTP helpers, and
  WiFi-from-SD with rollback.
- `tools/rtsp/`: `c220rtsp` — H.264 RTSP server, WebRTC playback with G.711
  audio, web UI, snapshots, recording with in-browser MP4 playback, MQTT
  discovery and the PTZ/day-night/volume REST API.
- `tools/video/`: `vid_probe` (VENC producer, optional 180° rotation for an
  inverted mount), AIQ/MPI/V4L2 probe tools, bench scripts.
- `tools/audio/`: `mic_udp` (capture + playback through the codec, half-duplex
  gating), `spk_alsa`, `ctl_probe`, `spk_bin`, and constant verifiers.
- `tools/ptz/`: `ptz_bin` — pan/tilt through `/dev/motor`, protocol notes from
  the driver disassembly, and the verifier.
- `tools/ha/`: `c220_talk` Home Assistant component — media player for TTS and
  WAV, plus a push-to-talk card that streams from the browser/companion mic.
- `tools/sdupdate/`: SD-card firmware update builder and an offline simulator.
- `docs/`: the working notes behind all of it (flash map, boot chain, UART,
  verification ladder, findings, decisions).

Fixed during the work that led here
- Talk-back was choppy because the playback PCM had only `period*4` (~60 ms of
  real slack) while the codec drains at twice the `hw_params` rate; the player
  now asks for `period*16`, and `c220rtsp` holds a 400 ms lead before opening the
  FIFO.
- `c220rtsp` homes both PTZ axes at startup and parks them at half travel, so a
  boot after a power cut no longer points the camera at the ceiling.
- Recording started enabled on every boot; it is now off unless asked for.
- Segments are recorded as Annex-B H.264, which no browser decodes; they are
  muxed to MP4 on request and cached beside the recording.

Known bad
- PTZ homing relies on a fixed dwell, not a stall report from the driver.
- A few access units per recorded clip fail to decode (capture side, not the
  MP4 conversion).
- No `qemu-arm` on the build host: ARM code is only ever exercised on the camera.
- Native-resolution stills are implemented in the producer but not exposed.
