# tools/video - capture, encode, and the day/night rule

`vid_probe` is the producer the camera actually runs: one process owning AIQ (3A),
V4L2 capture through the ISP, and the Rockchip MPI encoder, emitting H.264
Annex-B to stdout / UDP / a file. Everything else in this directory is a bring-up
probe that proved one stage of that pipeline in isolation (`aiq_probe`,
`v4l2_probe`, `venc_probe`, `mpi_probe`, `mpi_vi`, `media_enum`, `ts_test`); the
history and the measurements behind them are in `memory-bank/video-plan.md` and
`memory-bank/progress.md`.

## Build

```
./build.sh vid_probe        # one tool;  ./build.sh  for all of them
```

Needs `arm-suse-linux-gnueabi-gcc` (or `CC=`). The link is `-nostdlib`, so
nothing here may call libc except through the device's own `libc.so.0`.

With the extracted firmware at `FW=...` (default: the working copy's own tree)
the tools link against the real `librockit.so` / `librkaiq.so`. **Without it they
still build**: `build.sh` generates empty stub shared objects with the right
SONAMEs that define exactly the symbols the tool imports, so the link produces
the same `NEEDED` entries and the same 19 `R_ARM_JUMP_SLOT` relocations, and the
device's `ld-uClibc` binds them to the real libraries at run time.

What that costs: the vendor ABI is no longer checked at link time, and an import
of a *data* object (not a function) cannot be stubbed at all — `build.sh` says so
and stops rather than emitting a binary that would fault on the camera. That is
why the release package can build every tool from source alone.

Three files in this directory are not device tools and `build.sh` skips them:
`ts_mux.c` is a module the probe `#include`s, and `ts_test.c` / `dn_logic_test.c`
are host tests that include `<stdio.h>`.

## Host-side tests

```
./test_dn_logic.sh                       # day/night rule, replayed scenes
gcc -O2 -o /tmp/ts_test ts_test.c        # muxer check
/tmp/ts_test vid.h264 /tmp/out.ts && ffprobe /tmp/out.ts
```

`ts_test.c` muxes an Annex-B file to MPEG-TS at 25 fps, so the muxer can be
verified with `ffprobe` without a camera.

## Run

```
vid_probe [outfile] [frames] [WxH] [nbufs] [pool] [warmup] [udp ip:port] [r|s] [v]
```

The installed stack runs
`vid_probe - 0 1280x720 2 2 8 127.0.0.1:5000 r` - `-` for stdout, `0` frames for
"until killed", `r` to rotate 180 degrees for the upside-down mount. `s` is
snapshot mode, `v` turns on the per-frame diagnostics (off by default: they cost
5 MB/hour).

## Day/night

The filter is a latching solenoid on two GPIOs, so it has to follow the light
level instead of being pinned at boot, and the IR LEDs on `gpio64` are what makes
that hard: in the dark the camera's own light is most of what it sees.

The rule lives in `dn_logic.h` - a pure state machine, no I/O - and
`vid_probe.c` only executes its decisions:

- **day -> night** uses the day-mode mean luma (our LEDs are off there, so it is
  an honest ambient reading): `< 35` for 3.2 s. In the dark AE runs out of
  headroom and the reading sits at ~21.
- **night -> day** never uses the night-mode reading. It probes: LEDs off, sample
  the mean of a frame two integrations later, compare that. Two agreeing probes
  after a 60 s cool-off, spacing backing off 30 s -> 4 min.
- `/mnt/sdcard/daynight` holds `auto`, `day` or `night`; the web UI writes it. A
  forced `night` still owes the cool-off before probing.

Why it is not a threshold: measured on the device, the same room reads ~21 in day
mode and ~126 in night mode with the LEDs on, because AE normalises whatever light
it gets. One shared window made the camera alternate every ~1.6 s all night.

Test it on the host, no camera needed:

```
./test_dn_logic.sh
```

It replays recorded scenes (dark, dawn, dusk, forced-night-then-auto) through the
same header and asserts the number of IR-cut switches. On the old rule it fails
with 1800-4500 switches/hour.

On the camera, `vid.log` carries one line per switch - `day/night -> night (dark
luma 21)`, the reason is `dark`, `bright`, `probe` or `forced` - plus, while in
night mode, `dn probe: leds off, lit mean=N` and `dn probe: unlit mean=N`. Those
two numbers are what `DN_PROBE_HIGH` (50) is tuned from.
