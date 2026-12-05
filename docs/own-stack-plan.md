# Own stack: replace baize_eufy with RTSP + web UI

Last updated: 2026-11-29
Status: **planned, not started.** Decision taken by the user: the vendor app is
disposable; the target is our own stack serving an RTSP stream plus a small web
UI. Nothing here is flashed — the whole stack is delivered on the SD card via the
`iq.sh` root hook, so pulling the card restores stock behaviour.

## Why replace instead of coexist

Measuring on hardware 2026-11-29 settled this:

- `/dev/motor` is owned end-to-end by `baize_eufy` (fd 141, plus raw fds on the
  motor GPIO value files). Every `GO` is refused with `-16 EBUSY` and
  `dmesg: "motor is in reset process, please wait!"` — that flag lives in
  `motor_drv`'s state, set by the app's PTZ handshake (see
  `motor_ioctl+0x100`). No third party can move the motor past it.
- Clearing the flag (`rmmod motor_drv; insmod`) lets `GO` through the guard but
  then faults inside the driver's GPIO path (task killed with SIGSEGV, camera
  rebooted). So poking the motor under a live app is not a path.
- The app also owns the encoder (`/dev/mpi/venc` x2, `/dev/mpi/vvi`) and the ISP
  (3A/`librkaiq` runs in-process), so video has the same ownership problem.

Coexistence would mean asking the app to move the motor and to hand over frames;
replacing it is less work and matches what the user wants.

## Target architecture

```
  sensor os03b10
      |
  rkisp (video_rkisp, video7 = rkisp_mainpath)
      |
  [producer]  C, librockit MPI:  RK_MPI_VI_* -> RK_MPI_VENC_* (H.264)
      |         writes Annex-B access units into a shared ring / unix socket
      v
  [server]    Go, static ARM:  RTSP (gortsplib) + HTTP web UI
      |
   LAN:  rtsp://192.168.1.50:8554/cam0   and   http://192.168.1.50:8080/
```

Boot sequence, all from `iq.sh` (runs as root after `appfs.sh`):

```
killall guard.sh            # 8 MB PSS reaper: would kill the Go server
killall baize_eufy          # releases motor, VENC, VI, ISP
# keep resource_scheduler: it is the process feeding /dev/watchdog
start producer; start server
```

Constraints that shape the design:

- **guard.sh kills any process with PSS > 8 MB every 300 s and does not
  respawn.** A Go binary is 10-20 MB RSS, so guard.sh has to go — it is started
  at `appfs.sh:57-58`, after which `iq.sh` runs, so killing it from `iq.sh` works.
- **`resource_scheduler` is the only feeder of `/dev/watchdog`, and the WDT is
  nowayout.** Keeping it alive is *not* enough: with the app dead it stops
  writing and the SoC resets ~35 s later (measured; `cru_glbrst_st 0xbd0` on the
  next boot, `watchdog0: watchdog did not stop!` in dmesg). Our stack must take
  the fd over itself — kill `resource_scheduler`, open `/dev/watchdog`, write
  ≥1/s, and keep that fd away from children. Verified: 180 s up with the app
  dead and no reboot. See `own-stack-handoff.md`.
- `/tmp` is tmpfs and `/` is read-only squashfs: everything we run lives in
  `/tmp` (copied from the card by `iq.sh`) and is re-deployed on every boot.
- The card must stay inserted, since it is also the delivery mechanism.

## M1 results so far (hardware, 2026-11-29)

Headers: `tools/video/include/` now holds the 42 public rockit MPI headers from
the luckfox-pico tree (same 2025 lineage as the camera's library,
`rockit version: git-432e70d13`, built 2025-03-04). `mpi_probe` proves the
runtime loads in our process (`SYS_Init rc=0`); `mpi_vi` adds VI.

Measured struct sizes as compiled by the device ABI: `VI_DEV_ATTR_S` 64,
`VI_CHN_ATTR_S` 136, `VIDEO_FRAME_INFO_S` 80, `VI_ISP_OPT_S` 76.

What the device accepted (app **dead**, fresh boot):

```
SYS_Init                       rc=0
VI_GetDevAttr(0)               rc=0xa0088007  RK_ERR_NOT_CONFIG   <- correct, and
                                                                     proves the
                                                                     layout reads right
VI_SetDevAttr(0)               rc=0
VI_EnableDev(0)                rc=0
VI_SetDevBindPipe(0 -> pipe0)  rc=0
VI_SetChnAttr(pipe0, chn, mainpath) rc=0   (driver logs Maxwidth 2304)
VI_EnableChn(pipe0, chn)       rc=0xa0088012  RK_ERR_BUSY   (every chn tried)
```

With the app **alive**, `VI_SetChnAttr`/`VI_EnableChn` both return 0 (the app's
pipe is up) but `VI_GetChnFrame` returns `0xa008800e` = `RK_ERR_BUF_EMPTY` for
mainpath/bypasspath, and `RK_ERR_BUSY` for selfpath.

So: the structs are right, channels can be created, but **no frames arrive**.
Two readings, both consistent with the vendor docs ("VI needs RKAIQ initialised
in advance"):

- with the app alive its AIQ drives the ISP into *its* pipe, and our extra
  channel is never fed;
- with the app dead we own the dev but nothing starts the ISP/3A, so the pipe
  never streams and `EnableChn` reports BUSY.

Next experiments, in order:
1. `RK_MPI_VI_SetDevBindPipe` with `bUserStartPipe = RK_TRUE` (the pipe may be
   ours to start), plus any `StartPipe`-style call in the API.
2. Look for IQ/AIQ assets on the device (`/oem/etc/iqfiles`, `os03b10.json` or
   similar) and for `librkaiq` entry points, so we can start 3A ourselves.
3. Bypass VI entirely for capture: `video7` (`rkisp_mainpath`) is an ordinary
   V4L2 node — plain V4L2 capture of NV12 needs no MPI structs at all; only the
   encoder would then need `RK_MPI_VENC_*`.

### Experiment 1 result: `bUserStartPipe` does NOT unblock it

```
VI_SetDevBindPipe(bUserStartPipe[0]=TRUE)  rc=0
VI_CreatePipe(pipe0)                       rc=0
VI_StartPipe(pipe0)                        rc=0
VI_SetChnAttr(pipe0, chn0, mainpath)       rc=0
VI_EnableChn(pipe0, chn0)                  rc=0xa0088012  RK_ERR_BUSY   (still)
```

So the pipe can be created and started by us, and the channel attributes are
accepted, but `EnableChn` stays BUSY. Clean state was verified first:
`VI_GetDevAttr` returned `RK_ERR_NOT_CONFIG` (nothing had configured the dev),
and `baize_eufy` plus its supervisors were killed.

### Experiment 2 recon: AIQ is available, IQ data is present

- `/etc/iqfiles -> ../oem/usr/share/iqfiles`, and that directory does **not**
  exist in the image — so the usual `iqfiles` path is a dead end.
- But the compiled tuning file ships at `/home/os03b10_default_default.bin`
  (in mtd8, so path `/home/os03b10_default_default.bin` on the device).
- `/home/lib/librkaiq.so` exports the standard AIQ uapi2 surface: 547 `rk_aiq_*`
  symbols including `rk_aiq_uapi2_sysctl_init/prepare/start/stop/deinit` and
  `rk_aiq_uapi2_camgroup_*`, plus `ae/awb/af` registration.
- `video_rkisp.ko` + `os03b10.ko` are loaded; `/dev/video13`
  (rkisp-statistics) and `/dev/video14` (rkisp-input-params) exist, which is
  exactly what AIQ needs to run 3A.

Implication: starting 3A ourselves is possible (init with sensor name
`os03b10` and iq dir `/home`, then prepare/start), but it means vendoring the
`rk_aiq_user_api2_*.h` headers and getting the init/teardown order right — a
bigger piece of work than VI itself.

### Experiment 3 result: V4L2 mplane capture WORKS

`tools/video/v4l2_probe.c` (hand-declared V4L2 ABI, static, 0 NEEDED/0 INTERP):

```
QUERYCAP   rkisp_v9 / rkisp_mainpath   caps=0x84201000
G_FMT      2304x1296 NV12 planes=1
S_FMT      2304x1296 NV12 -> size0=4478976 bpl0=2304
REQBUFS    3 buffers
QUERYBUF/QBUF  ok, mmap ok (len=4478976, offsets 0 / 4481024 / 8962048)
STREAMON   0
first frame: idx=0 seq=0 used=4478976
frames captured: 8
```

A full NV12 frame (2304*1296*1.5 = 4,478,976 bytes) was written to the card;
a later run left 4,235,264 bytes, i.e. `bytesused` can be smaller than the
buffer. Pixels are not yet verified as a real image — that needs the card in the
PC and `ffmpeg -f rawvideo -pix_fmt nv12 -s 2304x1296`.

Four real bugs were found and fixed while getting there, all worth remembering:

1. **The node is multi-planar only.** `caps=0x84201000` sets
   `V4L2_CAP_VIDEO_CAPTURE_MPLANE (0x1000)` and not `..._CAPTURE (0x1)`.
   Single-planar `G_FMT`/`S_FMT`/`REQBUFS` all return `EINVAL (-22)`; everything
   must use type 9, `v4l2_pix_format_mplane` and a plane array
   (`v4l2_buffer.m.planes`, `length = num_planes`).
2. **`mmap` returns a pointer, not an errno-first int.** A valid mapping landed
   at `0xa6b02000`, which is negative when cast to `s32`, so a `< 0` test
   reported "mmap FAILED" on success. Compare against `>= (unsigned long)-4095`.
3. **`VIDIOC_STREAMON` takes a pointer to the buffer type** (`_IOW('V',18,int)`),
   not the value; passing 0 by value gives `EINVAL`.
4. **No libgcc in a `-nostdlib` build**: computing a mean with `/` pulls in
   `__aeabi_uidiv`. Use a shift/subtract divide (same trap as `tools/ptz`).

Caveat that matters for M4: this capture inherited an ISP that `baize_eufy` had
already started and configured. It proves the V4L2 path works and that our own
process can own the node once the app is gone, but it does **not** prove a cold
bring-up — with the app never running, something still has to start the ISP
(the AIQ question above).

Also observed: one of the kill/restart cycles ended in a spontaneous reboot
(uptime back to 0). Not yet explained — candidate causes are the watchdog or an
ISP/driver fault after STREAMOFF+close with the app dead. M4 must understand
this, because "stop the app and run ours" is exactly that sequence.

### Experiment 2b: AIQ bring-up (in progress)

Public assets found in the luckfox-pico tree, `..._rkaiq_rv1106_arm-rockchip830-linux-uclibcgnueabihf/`
(same CPU family and `arm-rockchip830-linux-uclibcgnueabihf` toolchain family as
this device): 465 AIQ headers, `bin/rkaiq_3A_server`, `bin/rkisp_demo`,
`rkisp_demo/` source, and `isp_iqfiles/`.

Device facts that matter:

- `/lib` **does** have `libstdc++.so.6.0.25` and `libgcc_s.so.1`, so the prebuilt
  `rkaiq_3A_server` (NEEDED: librkaiq.so, libstdc++.so.6, libgcc_s.so.1, libc.so.0)
  can in principle run — it just needs `LD_LIBRARY_PATH=/home/lib`.
- `librkaiq.so` in `/home/lib` needs only `libc.so.0`; the C++ runtime is linked in.
- `/dev/media0`, `/dev/media1` and 5 `v4l-subdev*` nodes exist, so AIQ's media
  discovery has something to walk.
- The 3A server's IQ path is compiled in as `/etc/iqfiles/`, and that symlink
  points at `/oem/usr/share/iqfiles`, which does not exist. The only tuning file
  on the device is `/home/os03b10_default_default.bin`.

Our `tools/video/aiq_probe.c` (freestanding, links the device's librkaiq):

```
aiq: init sensor=os03b10 iqdir=/home
Segmentation fault
```

Three things were learned fixing the obvious suspects, none of which fixed it:

1. `rk_aiq_uapi2_sysctl_init` really takes 4 args and returns the ctx pointer
   (verified in the device's own disassembly: `strd r3, r2, [r7,#4]` stores
   err_cb/metas_cb, `str r1,[r7,#28]` stores iq_dir, `mov r6,r0` keeps the name).
2. The error/metas callbacks must not be NULL — AIQ calls err_cb on its error
   paths, so a NULL turns "sensor not found" into a crash. They are non-NULL now.
3. `_start` was replaced with a call into `__uClibc_main` (uClibc does not export
   `__libc_start_main`; `__uClibc_main` is the exported equivalent) so TLS and
   constructors run before librkaiq is touched. Still crashes.

Bug worth remembering: **`rk_aiq_uapi2_sysctl_getBindedSnsEntNmByVd` does not
take `(video_index, out_buffer)`.** The vendor 3A server calls it with a
device/entity **name string** in r0 (see `rkaiq_get_media_info` at 0x115d8).
Calling it with an int segfaults instantly.

Next two moves, in order:
1. Enumerate `/dev/media0` entities (`MEDIA_IOC_ENUM_ENTITIES`) to get the exact
   sensor entity name (`os03b10` alone may be wrong — it is usually something
   like `m00_b_os03b10 4-0036`) and retry `sysctl_init` with it.
2. Or run the vendor `rkaiq_3A_server` itself (it discovers the name via media),
   dealing with its hard-coded `/etc/iqfiles/` by bind-mounting a tmpfs over
   `/etc` or by putting the IQ bin where it can find it.

### Experiment 2c: AIQ WORKS standalone

Move 1 was enough — the sensor entity name was the whole problem.

`tools/video/media_enum` (new, hand-declared media ABI) walks `/dev/media0`:

```
DEVICE_INFO  driver=rkcif model=rkcif-mipi-lvds
  [29] type=0x20000 pads=12 links=77 name=rockchip-mipi-csi2
  [42] type=0x20000 pads=2  links=1  name=rockchip-csi2-dphy1
  [47] type=0x20001 pads=1  links=1  name=m00_b_os03b10 4-003c
```

`0x20001` is `MEDIA_ENT_F_CAM_SENSOR`. The name AIQ wants is the **full entity
name**, `m00_b_os03b10 4-003c` — not `os03b10`. Passing the short name is what
segfaulted: AIQ dereferences the lookup result without a NULL check.

With the full name, `aiq_probe` runs clean end to end:

```
aiq: init sensor=m00_b_os03b10 4-003c iqdir=/home
aiq: sysctl_init -> 0x170a050
aiq: prepare rc=0
aiq: start rc=0
aiq: running 3s (AE needs a couple of seconds to converge)
aiq: stop rc=0
aiq: done            (exit 0)
```

And AE is doing its job — same scene, same tool, capture with AIQ running vs not:

| | luma mean | min | max |
|---|---|---|---|
| AIQ stopped | 32 | 31 | 36 |
| AIQ running (after ~8 s) | **67** | 33 | 236 |

Two more bugs fixed on the way:

- **The process crashed on exit**, after a successful stop+deinit (`pool items
  are still in use`, then SIGSEGV in the exit path). `_start` goes through
  `__uClibc_main`, whose exit runs handlers with AIQ's threads still around.
  The tool now ends with `exit_group` instead of returning, and exits 0.
- `media_enum` originally re-sent `MEDIA_ENT_ID_FLAG_NEXT` with id 0 every
  iteration, so it returned entity [1] forever. The flag must be applied to the
  *last returned* id to advance.

Open point: frame rate. Even with AIQ running, a 10-frame request returned 1
frame per ~10 s in a dim room. Long exposure in low light is the likely cause
(mean rose to 67, which is what a long exposure looks like), but it must be
measured in good light before anyone concludes the pipeline is slow.

### Night vision: IR-cut + IR LEDs are plain GPIOs (solved)

The dark image had nothing to do with AE being broken — the scene simply had no
light: `/home/config/tl_ircut.json` and `tl_irled.json` describe the hardware,

```
tl_ircut.json   gpioIrcutA = 2   gpioIrcutB = 1     (latching filter, two coils)
tl_irled.json   gpioIrled  = 64
tl_led.json     gpioLedRed = 65  gpioLedBlue = 66
```

and `/sys/class/gpio` on the device exposes bases 0/32/64, so the numbers are
global: `gpio2`/`gpio1` are the IR-cut coils, `gpio64` is the IR LED rail. All of
them are already exported (owned by `baize_eufy`) and stay writable after the app
is killed.

Measured, with the app dead, `gpio64=1`, and a 200 ms pulse on one coil:

| action | frame means (3 frames) | interpretation |
|---|---|---|
| pulse **gpio2** (A) | 122, 228, 228 | filter **removed** -> night/IR mode |
| pulse **gpio1** (B) | 32, 48, 48 | filter **inserted** -> day mode |

So: `A (gpio2)` = night, `B (gpio1)` = day, `gpio64=1` = IR LEDs on. With the
filter out and the LEDs on, the same scene that read mean 32 reads **228** — a
normal, well-exposed IR image, and frames arrive promptly instead of one per ten
seconds (that slowness was long exposure in the dark, not a broken pipeline).

Practical night-mode sequence (all from the card, nothing flashed):

```sh
echo 1 > /sys/class/gpio/gpio64/value                 # IR LEDs on
echo 1 > /sys/class/gpio/gpio2/value; usleep 200000;  # pulse A: filter out
echo 0 > /sys/class/gpio/gpio2/value
# day mode: pulse gpio1 the same way, and drop gpio64 to 0
```

Keep the pulse short (100-300 ms): these are latching solenoids, and holding a
coil energised heats it.


Everything needed now ships on the card: `/mnt/sdcard/bin/{aiq_probe,
v4l2_probe,ptz_bin,spk_alsa}`, staged by `iq.sh` into `/tmp/sd` at boot.

### M2 first step: VENC — solved (H.264 out of the MPI encoder)

There is no V4L2 M2M encoder node on this device (only `stream_cif_*`,
`rkisp_*`, `rkcif_*`), so NV12 -> H.264 has to go through `/dev/mpi/venc` via
librockit. `tools/video/venc_probe.c` encodes a synthetic gradient frame and
writes Annex-B; it now succeeds and was verified outside the camera:

```
00000000: 0000 0001 6764 1028 ...          # SPS, High profile, 1280x720
ffprobe: codec_name=h264 profile=High width=1280 height=720
ffmpeg -i venc.h264 -f null -              # decodes with no errors
encoded bytes: 4930 over 10 frames
```

The earlier "suspected `VENC_CHN_ATTR_S` mismatch" was wrong. The 136-byte layout
is correct: `venc_chn_create2` (`librockit.so` @ 0x3cf8c) memcmp/memcpy's 136
bytes at attr+0; `venc_chn_create` (@ 0x41364) reads widths/strides from
+4/+8/+32/+36/+40/+44 and the GOP mode from +120; and the ring-buffer size it
logs (1384448 for 1280x720) is derived from our width/height.

What actually blocked it, three independent things:

1. **CMA exhaustion.** With `baize_eufy` alive `CmaFree` is 0 kB (18168/19456 kB
   held), `MB_CreatePool` returns `0xffffffff` and MPP's ring-buffer allocation
   fails. The library then reports `mpp_vcodec: ioctl fd 18 ... errno 14` and
   `VCODEC_CHAN_CREATE channel 1 failed` — an allocation failure that looks like
   an ioctl/ABI error. `fd 18` is a `/dmabuf:vmpi` fd, not `/dev/mpi/venc`.
2. **`MB_POOL` 0 is valid**; only `MB_INVALID_POOLID` (0xffffffff) is failure.
   The old `!pool` check aborted a working pool, and the crash that used to be
   attributed to `VENC_CreateChn` was the library's exit destructors running on
   that early return.
3. **`GetStream` needs a caller-owned pack array**: it stores pack 0 through
   `stream.pstPack`; zeroed, that is a write to address 0.

The app must be dead to get the CMA, and the board then resets on its own after
~40-90 s, so the run is a single script (`tools/video/bench-venc.sh`) that kills,
encodes, `sync`s and tftp-pushes the result while logging to the card.

Next for M1/M2: feed `v4l2_probe`'s captured NV12 buffers into this channel
(AIQ + V4L2 in one process, VENC bound to the capture), and chase the reset.

## Milestones

**M1 — prove MPI capture+encode in our own process.**
A `vid_probe` C tool: `RK_MPI_SYS_Init`, VI dev/chn attr for the sensor, VENC
H.264 channel, `RK_MPI_SYS_Bind(VI, VENC)`, `RK_MPI_VENC_GetStream` for ~100
frames, write Annex-B to `/mnt/sdcard/m1.h264`. Verify on the host with
`ffprobe` (expect 2304x1296 H.264, ~15 fps).
Exit criteria: ffprobe reports the stream and a decoded frame looks like a
picture, not noise. Run it first with `baize_eufy` alive (does VI allow a second
client?) and, if that fails, with the app killed.

*This is the hard part*: the RK MPI attr structs are large and the app is
stripped, so the layouts have to be recovered from `baize_eufy`'s call sites
(binary is stripped: 0 symbols, 112 `RK_MPI_*` dynamic imports). `librockit.so`
in `0x5a0000-squashfs/lib` is the same library we link against, so the ABI is
whatever the app uses — that is the source of truth.

**M2 — producer loop + local transport.**
Same code as M1 but continuous, with a ring buffer; first output MPEG-TS over
UDP (`ffplay udp://@:5000`) because it is ~100 lines and proves the pipeline end
to end without a server.

**M3 — RTSP server + web UI.**
Go binary (`GOOS=linux GOARCH=arm GOARM=7`) with gortsplib: one H.264 stream,
TCP-interleaved RTP so no extra ports/NAT. Serve a small HTTP page that shows the
status and the `rtsp://` URL, plus a snapshot (JPEG via RGA/VENC or a periodic
H.264 still decode is a later refinement). Browser-playable video (HLS or
WebRTC) is M5.

**M4 — boot integration. DONE (2026-11-29).**
`iq.sh` -> `stack.sh`: kills the vendor stack, takes the watchdog, day mode, then
producer + mic + gains + RTSP server, supervised. Verified by power-cycling and
touching nothing, then soaking 10.6 minutes on one boot (no reset, 9223 video AUs,
31174 audio packets, -25 dBFS).
Verify: power-cycle → `ffplay rtsp://192.168.1.50:8554/cam0` works with no
manual steps, and the camera survives a 10-minute soak (no watchdog reset, no
guard kill).

*M4's blocker is gone: the "40-90 s reset" is the hardware watchdog, nowayout,
fed only by `resource_scheduler` as long as the app's heartbeat lives. Proven
survivable: kill `resource_scheduler`, open `/dev/watchdog` ourselves, write
≥1/s, then kill the app — 180 s with no reset and zero UART output. So the boot
script must own the watchdog fd before it kills anything, and must not leak that
fd to children. Details and the failing control run are in
`own-stack-handoff.md`.*

**M2 — first step done.** `tools/video/vid_probe` runs AIQ + V4L2 + VENC in one
process: 30/30 frames, H.264 High 1280x720, decodes clean, AE settled before
the first encoded frame. What is left of M2 is making it continuous (ring buffer,
no per-run kill) and putting MPEG-TS/UDP in front of it as the first transport.

**M5 — browser video + polish.**
HLS (fragmented MP4 written to tmpfs, served by the same HTTP server) or WebRTC.
HLS is far simpler and good enough for a web UI; WebRTC is the "click and watch"
option but needs ICE/DTLS work — the shipped `webrtc_client` is a cloud-signalling
client, not reusable as a local server.

## Open questions / risks

- **Does VI allow a second process while `baize_eufy` runs?** Untested. If yes we
  can develop M1 without killing the app.
- **ISP/3A without the app.** `librkaiq` runs inside `baize_eufy`; killing it
  freezes exposure/white balance at the last values. Options: run the RK AIQ
  sample ourselves, or accept a frozen-but-usable image, or keep a minimal
  process that only runs 3A.
- **Encoder channel numbers.** `baize_eufy` creates VENC channels; if we keep it
  alive we must pick free ones. If we kill it, none are in use.
- **`RK_MPI_SYS_Init` standalone** — does it need `rockit`'s earlier init from
  the app (CMA pool, mpp service)? `rockit.ko`/`mpp_vcodec`/`rk_dvbm` are loaded
  by the app's `insmod_ko.sh`, not by our tool; we may need to insmod them
  ourselves if we ever boot without `appfs.sh`.
- **Audio** stays on the ALSA path (`tools/audio`), which is independent of the
  video work.

## Reusable pieces already in the repo

- `tools/console-card/iq.sh` — root boot hook (shell on 23, tool staging).
- `tools/console-card/devsh.sh` — send commands over telnet.
- `tools/console-card/tftp_serve.py` — push newly built binaries over the LAN
  (device has busybox `tftp` only; host firewalld blocks udp/69 by default).
- `tools/psu/psu.sh` — verified power control + UART boot capture.
- `tools/audio/` — the dynamic-linking recipe for a device-library-linked
  binary (`-nostdlib -nostartfiles --dynamic-linker=/lib/ld-uClibc.so.0`), which
  is exactly what a librockit client needs.
## PTZ: SOLVED (2026-11-29)

No endstops - four coil GPIOs per axis (72-75 / 68-71) on a bipolar stepper, hrtimer
stepped, software angle limits. The kernel oops was our own payload bug: GO reads
four 32-bit words (axis, speed byte, int, signed steps) while ptz_bin wrote bytes.
Also: ioctl 0x6d06 is HOMING, not status (it drives past zero and needs the
mechanism to stall; on a stripped camera it wedges the axis at -16 until the module
is reloaded via rmmod+insmod /home/ko/motor_drv.ko). Verified end to end through the
web UI after a power cycle, no kernel faults.

## 24/7 hardening: day/night + log hygiene (2026-11-29, revised 2026-12-05)

vid_probe drives the IR-cut filter itself and polls /mnt/sdcard/daynight so the web
UI controls it without IPC. The first rule (one 35/60 luma window for both
directions) alternated day/night every ~0.8 s in the dark - night mode is lit by the
IR LEDs it just turned on, and AE normalises whatever light it gets, so a night-mode
reading is not an ambient reading. The rule now lives in tools/video/dn_logic.h:
day->night uses the honest day-mode reading, and night->day only believes a probe
taken with the IR LEDs off, two agreeing probes at least 30 s apart after a 60 s
cool-off. See progress.md 2026-12-05 and the "day/night" row in own-stack-handoff.md.
Per-frame diagnostics are behind argv[9]=="v": 9-minute soak, 13284 AUs, 46709 audio
packets, vid.log 6177 bytes before and after (was 5 MB/hour). stack.sh rotates one
previous generation of each log at boot.

## Next feature: Home Assistant integration (planned, not started)

MQTT with HA discovery from c220rtsp; config in /mnt/sdcard/mqtt.json. Entities:
camera (RTSP + /snapshot.jpg), switch recording, select day/night, number volumes,
button PTZ, sensors uptime/AUs/viewers, binary_sensor streaming. Command topic takes
JSON. Talk-back is out of scope for the first pass (HA has no generic audio push).

## Speaker: status at 2026-11-29

Digital path proven with the codec SAI loopback: 440 Hz Goertzel energy median 2.5 vs
peaks 11.9-22.8 during a POSTed tone. PA set On (52=2), VCM 2, LINEOUT 30, HPMIX 2,
Audio Mux Path0. Nothing audible on the stripped unit -> the analogue stage
(LINEOUT -> PA -> speaker) is the open question, and the assembly is not mounted.
