# Handoff: own camera stack (RTSP + web UI)

Goal: replace `baize_eufy` with our own stack that serves an RTSP stream and a
web UI, delivered **only** on the SD card. Pull the card, next boot is stock.
Nothing has ever been written to flash.

## State as of 2026-12-01 (read this first)

Everything below is live on the camera, now **installed in its final position and
running from mains** (no bench PSU any more, so recovery from a hard hang means
unplugging it). It survives cold power cycles by itself: the SD card boots the
stack, `stack.sh` supervises it, and the watchdog is fed from there. `192.168.1.50`,
telnet :23, HTTP :8080, RTSP :8554, WiFi -50 dBm. Branch `video`.

| piece | state | notes |
|---|---|---|
| root shell on device | works | `iq.sh` on the card -> telnetd :23, uid 0 |
| H.264 1280x720 over RTSP | works | `ffprobe -rtsp_transport tcp rtsp://192.168.1.50:8554/cam0` |
| Web UI (stream, PTZ, mic, snapshots, recording, auth) | works | `http://192.168.1.50:8080/` (live) and `/recordings` (clips: play/download/delete, own page); HTTPS :8443 for browser mic |
| audio uplink (camera -> browser) | works | G.711 mu-law 8k, `-27..-30 dBFS` room level |
| **talk-back (browser -> speaker)** | **works** | correct pitch, no chop, no delay; half-duplex via `/tmp/talk.flag` (uplink silenced while talking) |
| PTZ | **works** | `ptz_bin init` then `go <axis> <steps> <speed>`; 11.377 steps/deg; jitters above ~100 pps, so the API defaults to 80 pps |
| day/night | **automatic, no flapping** | day->night on the day-mode luma (<35 for 3.2 s); night->day only from an IR-LEDs-off probe (2 agreeing probes, 60 s cool-off); forced `day`/`night` via `/mnt/sdcard/daynight`. Rule in `tools/video/dn_logic.h`, host test `tools/video/test_dn_logic.sh` |
| snapshots / recording / auth token | works | `/snapshot.jpg`, `/record/*.h264`, token in `/mnt/sdcard/auth.token` |
| recording | **off by default**, browsable | `-record` flag; segments are Annex-B, `/record/<name>.mp4` muxes on request into `/mnt/sdcard/rec/.mp4/` |
| PTZ homing + park | works | homes both axes, then parks at `/mnt/sdcard/ptz.park` if present, else mid travel |
| public release package | built, verified | `tools/release/make_release.py` -> `tools/release/dist/` (see below) |

### What changed since 2026-11-30

- **Recording is off by default.** HA was reporting the camera as recording on every
  boot because `main.go` called `rec.setEnabled(true)`. Now `-record` (default false).
  Segments stay raw Annex-B on the card; `/record/<name>.mp4` muxes one on first
  request into `/mnt/sdcard/rec/.mp4/` and then serves it with range support, because
  no browser plays raw Annex-B and the camera has no ffmpeg/gst to convert it. The
  muxer is hand-rolled in `mp4.go` (uniform 15 fps, `stts`-only, no ctts) and tested
  against a real segment; two bugs worth remembering: `tkhd`/`mvhd` durations are in
  **movie** timescale (1000) and `fullBox` already writes version/flags for `stts`.
- **PTZ homes and parks.** Startup used to leave the head wherever the last cut left
  it (`h_state=1 v_state=1 h_pos=2`); it now homes both axes and parks. The vendor's
  `TL_MotorResetSync` sleeps `(limit+10)/pps` instead of polling, and that matters:
  GO issued while the driver is still stepping into the stop buzzes the head against
  it. Verified: `homing h=2001 v=425 -> origin, waiting 5.5s -> parked h_pos=2002
  v_pos=426`. The park target is `/mnt/sdcard/ptz.park` when it exists
  (`GET /api/ptz?cmd=savepark` writes the current position), otherwise mid travel.
- **Talk-back chop was two separate cushions, not the network.** Telemetry in
  `talk.debug` showed 10-11 writes per 2 s with a 240 ms max gap, so the input was
  fine; `/proc/asound/card0/pcm0p/sub0/status` showed RUNNING/XRUN alternation. Fixed
  by giving the playback PCM `period*16` (~256 ms real slack, since the codec drains
  at twice the hw rate) plus a 400 ms lead before `c220rtsp` opens the talk FIFO.
- **The public release package exists.** `tools/release/make_release.py` assembles a
  publishable subset from an allow-list, applies the redaction table, derives
  `REDACTIONS.md` from the rules that fired, and refuses to emit while any forbidden
  pattern survives. The rule table is a git-ignored JSON file
  (`tools/release/redactions.json`) because a sanitizer that embeds its patterns ships
  the secrets inside the package whose job is to hide them.

### Open at handoff

- The camera is pointing at the *new* room but the framing is still mid travel: aim it
  with the PTZ pad, then `curl "http://192.168.1.50:8080/api/ptz?cmd=savepark"`.
- Home Assistant `internal_url` is `https://goblin.example.internal`, which the
  certificate does not cover (SAN is `cave.example.host`), so TLS fetches verify-fail.
  Needs a cert for the internal name, or plain HTTP internally.
- The release package needs a licence decision (MIT is in place) and a decision to
  publish: push the tarball/bundle, never this history.
- Home Assistant integration is deliberately last per the user's ordering.

### The audio rate trap (this cost a whole day - do not "fix" it casually)

The codec consumes **twice** the sample rate `hw_params` is given: ask for 8 kHz and
it really runs 16 kHz, ask 16 kHz and it runs 32 kHz. Everything else follows:

- Content must be `2 x PB_RATE`. `stack.sh` uses `PB_RATE=8000` (what the player
  opens) and `TALK_RATE=16000` (what the server produces). A 440 Hz tone then
  measures 440 Hz in and out. 8000 content plays an octave high, 32000 an octave low.
- Because the real consumption is double, ALSA's accounting runs at half the real
  rate: it calls the buffer full and refuses writes. In one thread that is
  unresolvable - non-blocking writes DROP audio (chop + a delay that grows),
  blocking writes stall capture, and pacing the writes on top of the capture read
  makes the loop run at half speed ("slow motion").
- **So playback has its own process.** `mic_udp play 8000` blocks on writes and is
  paced perfectly by ALSA; `mic_udp 127.0.0.1:5001 0 /dev/null 8000` does capture
  only (its playback open fails with EBUSY, which is intended) and gets its
  preferred 256-frame / 32 ms periods, which is where the low latency comes from.
- **Order is everything, and it is now enforced, not slept through.** `start_mic`
  starts the player and then *polls* until `mic_udp play` exists in `ps` before it
  starts capture; if the player is not there after 5 s it kills both and retries the
  pair (3 attempts). The old version relied on a bare `sleep 2`, and the copy on the
  card did not even have that: on a cold boot both processes started back to back,
  capture won the PCM, the player died with `pb: open failed rc=-16` and talk-back
  was silently missing with no error anywhere except `play.log`.
- **The supervisor checks the player separately.** `alive mic_udp` is true when only
  capture runs, so a dead player used to go unnoticed until the next reboot.

Card drift is a real failure mode: `stack.sh` on the card was 250 bytes behind the
repo for exactly this reason. **Always deploy `stack.sh` together with the binaries**
and md5 both ends; the running supervisor keeps its old inode until the next boot,
so a fixed script plus a reboot is the only honest test (or run
`/mnt/sdcard/bin/restack.sh`, which kills the old supervisor and everything of ours
before launching the new script).

- **The capture direction does NOT double** - only playback does. Measured:
  `/proc/asound/card0/pcm0c/sub0/status` advances 8032 frames/s at hw_params 8000, and
  a raw dump of a 1 kHz loopback tone contains that tone at that rate. A decimation
  experiment (step = 2*g_rate/8000) made the uplink play an octave high and was
  reverted; the earlier loopback reading that suggested it (460 Hz) was comparing the
  speaker's 16 kHz content against the 8 kHz capture.
- **The mic signal is dominated by a ~400 Hz buzz** (69% of the energy, ~-30 dBFS room
  level) that survives speaker-amp-off and `motor_drv` unloaded, and comes back after a
  fresh module load, so it is not the stepper either. That is the "garbled mic":
  speech rides on top of a loud tone. Open question - acoustic source vs coupling into
  the mic front end.
- **Mic mixer writes only land when the capture stream is (re)opened.** Writing 37/38/39
  while capture runs reads back the new value but changes nothing (my A/B gain tests
  were meaningless until the pair was restarted); `stack.sh`'s order - open capture,
  then `set_gains` - is what makes them stick.
- **The supervisor checks both mic instances by name.** `alive mic_udp` is satisfied by
  the player, so a dead capture (uplink gone) survived a whole boot. `start_mic` also
  `rm -f /tmp/talk.flag`, because a stale half-duplex flag would mute the uplink.
- **Never start `stack.sh` by hand on a live stack.** It starts a second `vid_probe`
  (which then fails on CMA) and a second mic pair. `restack.sh` is the supported way:
  it kills the supervisor and our processes first, then relaunches `stack.sh`.

Two related facts: `spk_alsa` rejects 16 kHz (`hw_params -22`) but accepts 8 kHz, and
the UI is served from `/mnt/sdcard/ui.html` when that file exists (falling back to
the embedded copy), so page edits are a 5 KB upload - but a stale card copy will
silently shadow your change.

**Verifying talk-back without ears** (the only measurable proof, and the way to tell
"player is running" from "player is actually moving samples"):

```sh
ffmpeg -f lavfi -i "sine=frequency=440:duration=8:sample_rate=16000" -ac 1 -f mulaw tone8.mulaw
curl -s -H 'Content-Type: audio/basic' --data-binary @tone8.mulaw http://192.168.1.50:8080/api/talk
# on the camera, while that POST is in flight:
cat /proc/asound/card0/pcm0p/sub0/status   # owner_pid = mic_udp play, state RUNNING,
                                           # delay ~1000, hw_ptr advancing
```

`POST /api/talk` used to panic (`makeslice: cap out of range`, empty reply to curl)
because `speaker.inRate` was only set by the WebRTC path; it now defaults to 8000.
That bug did not affect browser talk-back, only the curl path.

### The uplink must be paced, and that was the "glitchy" audio

`c220rtsp` timestamps audio RTP packets from their **arrival time**, so the sender's
packet pattern *is* the audio timeline. `mic_udp` used to `sendto()` once per capture
read; a read returns a handful of samples, so the camera was emitting 16-24 byte
datagrams every 2-3 ms (ffprobe on the RTSP audio showed `pts` steps of 2 ms and
16/24-byte packets). That is heard as glitchy/jittery audio even when the samples are
perfect.

Encoded bytes now go into a small ring and are released as exactly **160 bytes every
20 ms** (resync after a stall). ffprobe then shows 160-byte packets at 0.020 s intervals
and a 5 s capture yields 40000 samples with a varying envelope. If the audio ever
sounds "choppy" again, check `ffprobe -show_packets` on the audio track first.

### Half-duplex talk-back (done)

With playback in its own process the camera's mic is live while the speaker plays,
so the talker hears themselves. Fixed without touching capture pacing:

- The **player cannot own the mute decision**: ALSA's doubled-rate accounting accepts
  a burst far faster than the DAC drains it, so "time since the last write" is not
  "audio still playing" (measuring it that way dropped the mute after ~350 ms of an
  8 s clip, and the uplink howled through the rest of it).
- The **server owns it** (`extras.go`): after each FIFO write it sets
  `busyUntil = now + played_length/real_rate` and a 100 ms goroutine creates/removes
  `/tmp/talk.flag`. The capture process checks that file once per tick and uploads
  mu-law silence (`0xFF`) instead of the echo.
- A stale flag would mute the uplink forever, so `c220rtsp` removes it at startup and
  `stack.sh`'s `start_mic` does `rm -f /tmp/talk.flag` before restarting the pair.

Verified on a cold-booted camera: during an 8 s POST to `/api/talk` the RTSP audio
measures **-91 dBFS (digital silence)**, 25 s later it is back to -30 dBFS room noise,
and `rtsp.log` shows `talk: half-duplex on` / `off`.

### Supervisor: two ways it lost the stack

- **Two supervisors can run at once.** `restack.sh` matched the supervisor with
  `ps | grep '{stack.sh}'`; busybox ps sometimes prints the plain argv instead, so the
  kill missed and a second `stack.sh` started, both restarting each other's children.
  `stack.sh` now takes a singleton lock (`/tmp/stack.pid` + `/proc/<pid>/cmdline`) and
  `restack.sh` matches on the command line with awk.
- **Never count processes with `ps | grep -c` over telnet.** The pty is narrow, the ps
  line wraps, and one process counts as two — the first singleton check did exactly
  that and every supervisor refused to start, leaving a boot with the stock vendor
  stack, telnet, and no video at all.
- **Name the two mic instances explicitly.** `alive mic_udp` is satisfied by the
  player, so a dead capture (uplink gone) survived for a whole boot. The supervisor
  now checks `mic_udp play` and `0 /dev/null` separately, and `mic_udp` reopens its
  capture stream on read errors instead of exiting.


### PTZ: it works, and the three ways it silently did nothing

`tools/ptz/motor_drv_re.md` has the full field-by-field disassembly. The short version:

- **GO is `{axis, homing-flag, speed, signed relative steps}`.** The old code put the
  speed in int[1]; int[1] only feeds a homing-direction byte that is read solely while
  the homing flag is set. With int[2] = 0 the driver computes a period of 0, the
  hrtimer returns `HRTIMER_NORESTART`, and exactly **one** pulse is emitted per GO —
  which looks like "accepted, nothing moves".
- **INIT is a straight 92-byte copy over the driver's config, fields interleaved
  per axis**: 0/1 = H/V travel limit in steps, 2/3 = H/V maxPps, 4/5 = min-move
  deadband, 6/7 = warm-up region (milli-steps), 8..11 = homing bounds, 12/13 = extra
  pulses after a reversal, **14..21 = the eight coil GPIOs interleaved H,V**
  (72,68,73,69,74,70,75,71), 22 = moveMode. The old layout left seven of those eight
  slots zero, so the driver drove GPIO 0, and INIT still returned 0 because every
  `motor_gpio_init` result is discarded.
- **The position unit is 11.377 steps per degree** (tl_motor.json `stepsPerDegree`
  11377 is milli-steps): 352 deg = 4004, 75 deg = 853, which are the two travel limits
  to pass in INIT. GO steps are **relative** and the counter is clamped to
  `[0, limit]`, so a negative move at position 0 is silently dropped.

Measured on the assembled camera 2026-11-30: `go 0 200 10` walked `h_pos` 0 → 200,
`go 0 -1500 10` walked 3937 → 2437, and the `right` button through the API
(300 steps, speed 10) walked 2437 → 2737. User-observed: smooth at 80 pps, **jitters
or stalls at the driver's 200 pps cap**, so `apiPTZ` now defaults to 10 (80 pps) and
accepts `&steps=` (default 300 = 26 deg) and `&speed=`.

The vendor's own payload is now known too (`tools/ptz/vendor_motor_payloads.md`, read
out of `baize_eufy`): INIT `{4004,853, 800,800, 11377,11377, 11377,11377, 0,0,
4004,853, 0,0, 72,68,73,69,74,70,75,71, 1}` and GO `{axis, 0, speed%, relative delta}`
with speed clamped `>=10` and a default of 100 (800 pps, capped to 200). Two fields we
had zeroed do matter and are now set: the deadband `int[4]/int[5]` and
`limitMaxAngle` `int[10]/int[11]`. The app also **mirrors the head**: it swaps
windings 1 and 3 when `in_voltage0_raw` sits in one of its "reverse" bands, and this
unit reads **914** (inside 879-946), so the app would send `72,68,75,71,74,70,73,69`.
Both orders turn smoothly — the swap only mirrors the positive direction — so the
direction convention is handled in `apiPTZ`, not in the payload.

Homing (`0x6d06`, `ptz_bin home`) is still untested and still dangerous: it drives
past zero until the mechanism stalls, and until it does, GO on that axis is refused.


### Deploying to the card (the traps that ate the most time)

1. `./tools/console-card/devsh.sh '<cmd>'` closes its telnet session after **6 s**.
   Anything longer must run detached, and it needs `</dev/null` or the shell is
   killed when the pty closes:
   `nohup sh -c "<cmd>; md5sum ... > /mnt/sdcard/x.done" </dev/null >/dev/null 2>&1 &`
   then poll for the marker file.
2. The host `tftpd` is `tools/console-card/tftp_serve.py`. It now negotiates
   `blksize` - use `tftp -b 8192 -g -l <dst> -r <name> 192.168.1.10 69`. Without it
   the 512-byte lockstep crawls at ~6 KB/s. It serves one thread per request, but
   busybox tftp still sometimes drops the last blocks of a multi-block file, so
   **always md5 both ends**.
3. `sudo firewall-cmd --add-port=69/udp --timeout=3600` — the timeout keeps expiring
   mid-session, after which every transfer silently fails. Re-add it before blaming
   the camera.
4. A 12 MB `c220rtsp` push takes ~5 minutes. `ui.html` and the small tools take
   seconds.
5. After replacing a binary, the *running* process keeps the old inode: kill it and
   let `stack.sh` restart it, then verify by behaviour (e.g. the served page or a log
   line only the new build prints), not by md5 of the file.

## M1 solved: the MPI encoder emits H.264

`tools/video/venc_probe` now writes a real Annex-B stream; pulled off the card and
checked on the host:

```
00000000: 0000 0001 6764 1028 ac1b 1aa0 ...   # SPS, profile High, 1280x720
ffprobe: codec_name=h264 profile=High width=1280 height=720
ffmpeg -i venc.h264 -f null -   -> decodes with no errors
encoded bytes: 4930 over 10 frames
```

### What the blocker actually was

Not the struct. `VENC_CHN_ATTR_S` is 136 bytes and the vendored layout matches the
device library exactly:

- `venc_chn_create2` (`0x3cf8c`) `memcmp`s and `memcpy`s **136** bytes of the
  attr; `venc_chn_create` (`0x41364`) then reads `u32MaxPicWidth`/`u32PicWidth`/
  `u32PicHeight`/`u32VirWidth` from offsets 4/32/36/40 and the GOP mode from
  offset 120 — i.e. exactly
  `VENC_ATTR_S{80} + VENC_RC_ATTR_S{40} + VENC_GOP_ATTR_S{16}`.
- A 1280x720 run logs `ma_encode_create: ringbuf buf_size 1384448`, which is
  derived from *our* width/height — the fields were being read correctly all along.

Three separate things produced the misleading symptoms:

1. **No CMA.** With `baize_eufy` alive, `CmaFree: 0 kB` (18168/19456 kB in use),
   `MB_CreatePool` returns `0xffffffff`, and the MPP ring-buffer allocation fails.
   That surfaces as `mpp_vcodec: ioctl fd 18 ... errno 14` followed by
   `VCODEC_CHAN_CREATE channel 1 failed` — an allocation failure wearing an
   ioctl error's clothes. Kill the vendor stack and the same code path succeeds.
   (`fd 18` was a `/dmabuf:vmpi` fd by the way, not `/dev/mpi/venc`; the log tag
   `mpp_vcodec` is just the wrapper's name.)
2. **`MB_POOL` id 0 is valid.** Only `MB_INVALID_POOLID` (`0xffffffff`) is a
   failure. The old `if (!pool)` test aborted a good pool, and the "SIGSEGV inside
   `VENC_CreateChn`" reported earlier was the library's *exit-time* destructors
   crashing on that early `return 1` — not the encoder at all.
3. **`GetStream` needs a pack array.** The library writes pack 0 through
   `stream.pstPack`; with the struct zeroed that is a store to address 0 and a
   clean SIGSEGV. Set `st.pstPack = packs` (a `VENC_PACK_S[8]`) before each call.

Also: frame count was parsed as a single character, so `10` meant one frame.

### Working recipe (proved on hardware)

```sh
# on the host, once per session
firewall-cmd --add-port=69/udp --timeout=1800
python3 tools/console-card/tftp_recv.py ~/pull 69

# on the camera: the vendor app must die first (it owns all the CMA)
sh /mnt/sdcard/bench-venc.sh 10 192.168.1.10
```

`tools/video/bench-venc.sh` does kill -> encode -> `sync` -> tftp put, logging to
`/mnt/sdcard/bench.log`. It has to be one script because the camera **resets on
its own ~40-90 s after the vendor stack dies** (watchdog). Consequences:

- `/tmp` is gone after that reset; keep `venc_probe` and the bench script in
  `/mnt/sdcard` (and in `/mnt/sdcard/bin`, which `iq.sh` stages into `/tmp/sd`).
- SD writes need `sync(36)` before the reset or the stream is lost — a completed
  2970-byte run disappeared this way.
- Interactive multi-line sessions lose their output at the reset; log to the card.

Next: explain the reset (M4 is exactly "kill the vendor stack and stay up").

## M2 first step solved: one process drives AIQ + capture + encode

`tools/video/vid_probe` does the whole path in a single process and produces a
playable stream. Proved on hardware 2026-11-29 (app killed, day mode):

```
aiq: sysctl_init -> 0x500990, prepare rc=0, start rc=0
S_FMT: grown 1280x720 NV12, bpl0=1280, 2 buffers   <- rkisp_mainpath DOES scale
settle: done after 121 frames, mean=108            <- AE converged
frames captured: 30, encoded: 30, bytes: 328497
ffprobe: h264 High 1280x720, nb_read_frames=30, ffmpeg -f null - : clean
```

Four things cost the time, all measured rather than inferred:

1. **`VENC_PACK_S.u32Offset` is not a read offset.** Read `u32Len` bytes from
   `data + 0`; on frames 0..2 the pack's mb block starts with `00 00 00 01`
   while `data + u32Offset` is stale zeros, and the block size equals `u32Len`.
   Using the offset appended 19 AUs of garbage after the first real frame (the
   frontend then saw a stream with exactly one frame).
2. **`u32TimeRef` is a timestamp in ms.** Sending frames every ~40 ms while the
   reference advanced by 1 per frame made rate control drop everything after
   the first frame (`pack present, len==offset, zero bytes`). Pass monotonic ms.
3. **AE/AWB only converge once frames flow.** Sleeping before `STREAMON` does
   nothing: 8 s of sleep still gave frame 0 a luma mean of 16, while one second
   of streaming took the same scene to 106. Discard frames after `STREAMON`
   (vid_probe's settle window) instead of warming up before it.
4. **A magenta image was the IR-cut filter, not AWB.** A filter left out (from
   earlier night-mode experiments) survives reboots and tints the whole frame
   magenta, highlights included (specular U/V 145/151 vs 128 neutral). Filter
   in: U/V 122/135, image normal. `bench-vid.sh ... day` pulses gpio1 first.

CMA is the hard budget: CmaTotal 19456 kB, and with the app dead the pipeline
lands at ~16948 kB allocated (AIQ 5364 + 2 capture buffers 2716 + pool 2704 +
encoder ring/stream 4384). 3 capture buffers + 3 pool blocks was already enough
to make `VENC_StartRecvFrame` fail with `RK_ERR_NOMEM` (0xA004800C); 2+2 fits.
Native 2304x1296 will not fit this way — that needs RGA (librga.so is on the
device) or a smarter buffer path.

### M2 done: MPEG-TS over UDP, end to end

`tools/video/ts_mux.c` is a hand-written H.264-in-MPEG-TS muxer (PAT/PMT/PES/PCR,
no libc, no allocation) and `vid_probe` now takes `udp HOST:PORT` as its 7th
argument. Verified 2026-11-29, both halves separately:

- host, `tools/video/ts_test.c` muxes a recorded Annex-B file: ffprobe reports
  h264 1280x720 and 30 distinct PTS values 40 ms apart, decode clean.
- on the camera, 300 frames to `udp://192.168.1.10:5000`; the host recorded
  the stream with `ffmpeg -i udp://0.0.0.0:5000 ... udp_capture.ts` and ffprobe
  reports h264 1280x720, **225 frames**, `ffmpeg -f null -` decode clean.

Watchdog feeding is implemented in `vid_probe` (opens `/dev/watchdog`, writes one
byte per captured frame) and is now **verified**: after killing the leftover
shell feeder, a continuous run (`frames = 0`) reported
`watchdog fd=4 (we feed it)` and streamed for over 10 minutes with no reset, one
continuous boot (`uptime` 1638 s at the end, same boot throughout). ffprobe on a
35 s capture: 503 frames, H.264 1280x720, decode clean. Mid-stream joins log
"non-existing PPS 0 referenced" until the next IDR — expected, not a fault.

### M3: RTSP + status page run on the camera

Proved 2026-11-29 with `tools/rtsp/bench-rtsp.sh` (kills the vendor stack, day
mode, then producer -> 127.0.0.1:5000 and server):

```
ffprobe -rtsp_transport tcp rtsp://192.168.1.50:8554/cam0
  codec_name=h264 width=1280 height=720
ffmpeg -i rtsp://... -t 6 -c copy  ->  1.17 MB, 878 AUs, "decode clean"
http://192.168.1.50:8080/         ->  state: streaming, AUs in 1566, RTP out 2599
```

The decoded frame is a real, correctly exposed, correctly coloured picture — so
AIQ, day mode, VENC, TS, RTSP and the web page all work together.

**Pacing: fixed (2026-11-30).** The captured packets used to span only ~0.04 s of
PTS while carrying 878 AUs, so a player got the backlog in a burst instead of a
15 fps stream. Two causes, both now gone:

- the demuxer threw the PES PTS away, and `rtph264.Encoder` does not advance its
  own timestamps, so every AU was stamped at the same instant;
- the replacement stamp came from *arrival* time, which is only as smooth as the
  encode path - an IDR takes longer, so there was a ~110 ms gap at every keyframe
  followed by a ~23 ms catch-up frame (measured with `ffprobe -show_packets`).

Now the demuxer returns the PTS (90 kHz) with the AU, `ptsClock` rebases it to a
monotonic RTP timestamp (a producer restart adds an offset instead of jumping
backwards) and the wall clock that goes with it is passed to
`WritePacketRTPWithNTP`, so RTCP sender reports map RTP to NTP correctly and A/V
sync does not drift. The same PTS delta drives the WebRTC sample duration.

Measured after the change: 4026 AUs, **1** outside the 20..200 ms window (the
first frame), frame intervals 66-67 ms, audio 20 ms; `ffmpeg -c copy` records 8 s
with no non-monotonic DTS. `/api/status` exposes `pacing_aus` / `pacing_out` and
`rtsp.log` prints a summary once a minute.

Two dependency facts worth keeping:

- **`gortsplib@latest` is a trap.** v4.16.3 on GitHub is a 5-file stub (no
  code), so `go get` succeeds and every symbol is then undefined. Pin
  **v4.15.0**, which is the real 45-file module.
- The v4 handler contract is `(*base.Response, *ServerStream, error)` for
  Describe/Setup and `(*base.Response, error)` for Play; `rtph264.Encoder.Encode`
  wants bare NAL units, not an Annex-B access unit.

### Audio: wired end to end, but the mic cannot be opened yet

The RTSP server now advertises a second media (G.711 mu-law, 8 kHz mono) and
`tools/audio/mic_udp.c` is built to feed it, one 160-byte datagram per 20 ms.
The SDP is live and correct:

```
ffprobe rtsp://192.168.1.50:8554/cam0
  index=0 codec_name=h264     1280x720      (video)
  index=1 codec_name=pcm_mulaw sample_rate=8000 channels=1   (audio)
```

**Capture is the blocker.** `/dev/snd/pcmC0D0c` (card `rv1103b-acodec`) exists and
`/proc/asound/card0/pcm0c/sub0/hw_params` while the *vendor app* runs reads:

```
access: RW_INTERLEAVED   format: S16_LE   channels: 2
rate: 16000 (16000/1)    period_size: 256  buffer_size: 4096
```

but our own HW_PARAMS is refused with EINVAL for every combination we swept
(s16le/s32le/s24le x 1-2 ch x 48000/44100/16000/8000 x 256/1024/4096) as soon as
`baize_eufy` is dead. Two ALSA facts established on the way:

- `struct snd_interval` is **12 bytes** (four 1-bit flags, not four u32). With the
  24-byte version the ioctl's SIZE field is wrong and the kernel answers ENOTTY
  (-25); that was the first failure and is fixed in `mic_udp.c`.
- Beyond that the answer is EINVAL, which here means the codec's capture route is
  not powered: the vendor app sets the ASoC mixer controls (ADC mux, capture
  volume, mic bias) and the driver refuses hw_params with the ADC down.

Progress since: `tools/audio/ctl_probe.c` now speaks the control interface.
Two ABI sizes were *probed* on hardware rather than assumed (a wrong size is
ENOTTY and never reaches the handler): `ELEM_LIST` wants 72 bytes, `ELEM_READ`/
`ELEM_WRITE` want **712** (not the classic 580). With those:

    ctl_probe list            -> 54 controls, values readable
    ctl_probe dump  <file>    -> 38448-byte snapshot (54 x 712)
    ctl_probe replay <file>   -> ok=54 failed=0 after the app is killed
    ctl_probe set <numid> <v> -> single control write

The relevant controls are ADC ALC/ADC Digital volumes, `ADC MICBIAS Voltage`,
`ADC Main MICBIAS` (48) and **`ADC MIC Left Switch` (49)**, which reads 0 once the
app dies. Flipping 48/49 and even replaying the whole snapshot still leaves
HW_PARAMS failing with EINVAL, so the switch alone is not the whole route: the
AUX/ADC path most likely needs the DAI clocked too (a playback stream open) or a
DAPM sequence the app drives through its own opens rather than through controls.

**Solved, and the cause was ours.** `hw_apply()` zeroed `snd_pcm_hw_params` and
then constrained four intervals, leaving the rest at 0..0 - which is *empty*, so
the kernel rejected every request with EINVAL. ALSA's own `hw_params_any()` leaves
unconstrained parameters wide open (masks all-ones, intervals 0..UINT_MAX). With
that fixed, on a normal boot with the app killed:

```
pb: HW_PARAMS rc=0   PREPARE rc=0   START rc=-32 (-EBUSY, harmless: silence
                                      is written, the stream is what clocks the DAI)
mic: capture OK fmt=2 ch=1 rate=16000 period=1024   START rc=0
mic: done, datagrams=221
```

So the codec never needed the vendor app; `spk_alsa` had never actually opened a
stream (its argv handling is broken and it only printed usage), which is why the
speaker "worked" on paper but nothing was ever heard.

End-to-end, in the RTSP stream: 5 s capture = 40000 samples at 8 kHz, both tracks
present. But the level is **-54.5 dBFS (peak 72)** i.e. the mic path is open and
sampling noise, not sound: `ADC Main MICBIAS` (48) and `ADC MIC Left Switch` (49)
read 0, and ELEM_WRITE on 37/38/39/48/49 returns 0 while the value reads back
unchanged, so those writes are not landing (read-only or volatile controls, or
gated on DAPM power state).

**SOLVED - audio works.** Two more ABI facts, both found by read-back rather than
by guessing:

- `ELEM_INFO` on this kernel wants its own size (probed); it reports 37/38/39 as
  INTEGER (max 3 / 31 / 255) and 47/48/49 as ENUMERATED, all READ|WRITE.
- `snd_ctl_elem_value` puts the value array at offset **72**, not 68: 64-byte id,
  the indirect word, one padding word, then 160 u32 (total 712). At offset 68
  every control *looked* like "0/195" and every write was accepted while the
  control kept its old value.

Measured levels through the RTSP stream (8 kHz mono capture, ffmpeg wav):

| settings | result |
|---|---|
| defaults after the app dies (digital vol 0) | silence, peak 0 |
| snapshot replay (vol 195, MICBIAS 1) | peak 428, -48.6 dBFS (noise) |
| vol 255, ALC 31, gain 3, MIC switch 1 | peak 32124, -5.2 dBFS - clipping |
| **vol 225, ALC 20, gain 2, MIC switch 0, MICBIAS 1** | **peak 6908, -27.9 dBFS** |

So the live mic is `ADC MIC Left Switch == 0` (setting it to 1 silences the
path), MICBIAS 1, gain 2, ALC 20, digital volume 225. `bench-rtsp.sh` applies
those *after* the mic process has capture open, because values written before the
stream exists do not survive DAPM power-up.

End state: `audio packets out: 2002` on the status page, and one ffmpeg capture
of `rtsp://192.168.1.50:8554/cam0` yields video 1280x720 plus 32009 audio
samples in 4 s at -27.9 dBFS.

Note: `mic_udp` must be pushed with `sync`; an un-synced copy was truncated to 0
bytes by a reset and cost a confusing round of debugging.

## M4 done: the camera is ours from power-on

`tools/console-card/stack.sh` runs from `iq.sh` (which `app.sh` executes as root on
every boot) and needs no human:

1. kill the vendor stack -> frees all CMA, releases ISP/VENC/motor/codec
2. kill `resource_scheduler` and start the producer **immediately** - it is the
   only watchdog feeder and the WDT is nowayout, so this is the one ordering that
   matters (there is a ~35 s window)
3. day mode (IR-cut in)
4. producer -> 8 s -> mic -> apply gains (they must come after capture is open)
   -> RTSP server, all detached, logging to the card
5. supervisor loop restarts any of the three; a producer restart also re-applies
   the mic gains

Verified 2026-11-29 by pulling the power and touching nothing:

```
boot -> stack.sh start 18:58:38 -> vendor killed -> CMA 0 kB -> producer 18:58:42
     -> mic 18:58:50 -> gains 18:58:52 -> rtsp 18:58:52
status page: state=streaming, 634 AUs, 2106 audio packets (70 s after power-on)
```
and after **10.6 minutes** on that same boot (uptime 636 s, no reset):
`9223 AUs, 19201 video RTP packets, 31174 audio packets`, audio still -25.3 dBFS.

Removing `iq.sh` (or `stack.sh`) from the card returns the next boot to stock.

**Re-verified 2026-11-30 after a real PSU cycle** (`tools/psu/psu.sh cycle`, nothing
touched): telnet up at 15 s, `stack.log` clean (no "player did not take the PCM"),
`ps` shows `mic_udp play 8000` (pid owning `pcm0p`), the capture instance, `vid_probe`
and `c220rtsp`; `ffprobe` on the RTSP URL returns h264 1280x720 + pcm_mulaw 8000; a
3 s POST to `/api/talk` puts `pcm0p` in `state: RUNNING` with `hw_ptr` advancing.
That is the cold-boot regression from the day before closed out.

## Reproduction recipes (all verified on hardware today)

Host side, once per session:
```sh
cd ~/repos/eufy-c220-open
./tools/psu/psu.sh status                 # on|off
./tools/psu/psu.sh cycle                  # verified off -> gap -> on
./tools/psu/psu.sh boot-capture           # UART listener + cycle -> reports/boot-*.txt
nc -z -w3 192.168.1.50 23                # shell up? (telnet comes back ~30-40 s after power-on)
```

Talking to the device (telnetd has **no** login prompt):
```sh
tools/console-card/devsh.sh 'cat /proc/mtd' 'ls /dev/sd*'   # helper, strips pty echo
# or raw:  printf 'cmd\n' | nc -q2 192.168.1.50 23
```

Deploying a freshly built binary (device has `tftp` only; no nc/wget/base64):
```sh
sudo firewall-cmd --add-port=69/udp --timeout=900      # host firewall blocks it otherwise
(cd ~/.hermes/cache/scratch/tftp && sudo python3 ~/repos/eufy-c220-open/tools/console-card/tftp_serve.py . 69 &)
# on device:  tftp -g -l /tmp/tool -r tool 192.168.1.10 69 && chmod 755 /tmp/tool
```
`/tmp` is tmpfs: everything is wiped by a reboot. The card copy survives, and
`iq.sh` stages `/mnt/sdcard/bin/*` into `/tmp/sd` at boot.

Taking the camera over (the vendor app is supervised):
```sh
killall -9 post_chk guard.sh system_call_daemon baize_eufy
sleep 2; killall -9 baize_eufy          # it really does come back once otherwise
```
Then, in the same session (it will not stay dead forever):
```sh
/tmp/sd/aiq_probe 30 "m00_b_os03b10 4-003c" /home     # AIQ, runs N seconds
/tmp/sd/v4l2_probe /dev/video7 5 /mnt/sdcard/x.nv12   # captures + prints luma stats
```
`v4l2_probe` needs the app dead, or `S_FMT`/`REQBUFS` return EBUSY.

Night mode (measured):
```sh
echo 1 > /sys/class/gpio/gpio64/value                  # IR LEDs on
echo 1 > /sys/class/gpio/gpio2/value; usleep 200000    # pulse A: filter out (night)
echo 0 > /sys/class/gpio/gpio2/value
# day: pulse gpio1 the same way, then gpio64=0.  Keep pulses 100-300 ms.
```
Frame means observed: day-mode dark room 32, IR night 228.

## Tool inventory (all in repo, all on the card)

```
tools/psu/psu.sh                 verified PSU control + UART boot capture
tools/console-card/iq.sh         root boot hook: shell + tool staging (+ later: the stack)
tools/console-card/devsh.sh      run commands over telnet
tools/console-card/restack.sh    restart OUR stack from scratch (new script, no reboot)
tools/console-card/tftp_serve.py one-file TFTP server (read-only, push to camera)
tools/console-card/tftp_recv.py  TFTP WRQ receiver (pull artefacts off the camera)
tools/console-card/stage-card.sh stage a FAT32 card (refuses non-vfat, never formats)
tools/console-card/check_script_cmds.py  proves a script's commands exist on the device
tools/video/mpi_probe.c          smallest librockit client (SYS_Init/Exit)
tools/video/mpi_vi.c             VI bring-up: vi GetDevAttr/SetDevAttr/EnableChn all rc=0,
                                 EnableChn -> BUSY (VI is a dead end; use V4L2)
tools/video/media_enum.c         media controller entity dump (how the sensor name was found)
tools/video/v4l2_probe.c         WORKING NV12 capture (multi-planar V4L2)
tools/video/aiq_probe.c          WORKING standalone 3A
tools/video/venc_probe.c         WORKING H.264 via MPI VENC (needs app dead + pstPack array)
tools/video/vid_probe.c          WORKING full pipeline in one process: AIQ + V4L2 + VENC
tools/video/bench-vid.sh         one-shot kill->AIQ+capture+encode->pull run (day/night, tunables)
tools/video/build.sh             builds every tool, picking libs from its undefined symbols
tools/video/include/             42 rockit MPI headers + rkaiq sysctl header (public luckfox tree)
```

Build (cross toolchain, no libc sysroot needed):
```sh
C=arm-suse-linux-gnueabi-gcc
FW=~/repos/eufy-c220-open/eufy_fw.bin.extracted
$C -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 -O2 -Wall -Wextra \
   -fno-builtin -ffreestanding -nostdlib -nostartfiles -Iinclude \
   -Wl,--dynamic-linker=/lib/ld-uClibc.so.0 -Wl,--build-id=none \
   -Wl,-rpath-link=$FW/0x5a0000-squashfs/lib:$FW/0x6f0000-squashfs/lib -e _start \
   -o tool tool.c $FW/0x6f0000-squashfs/lib/librockit.so $FW/0x5a0000-squashfs/lib/libc.so.0
```
For tools that need librkaiq, substitute `librkaiq.so` and use the
`__uClibc_main` entry (see `aiq_probe.c`).

## Gotchas that cost time today

- **Freestanding ARM traps**: `_start` must be `naked` (see tools/ptz fix); a mean
  with `/` pulls in `__aeabi_uidiv`; `mmap` returns a pointer, so `< 0` is wrong
  (use `>= -4095`); `VIDIOC_STREAMON` takes a *pointer* to the type.
- **uClibc has no `__libc_start_main`** — it exports `__uClibc_main`.
- **AIQ needs the full media entity name** `m00_b_os03b10 4-003c`, not
  `os03b10`; a wrong name segfaults instead of failing cleanly. Error callbacks
  must be non-NULL.
- **Killing the vendor stack reboots the board ~40-90 s later.** Measured
  repeatedly: the encode itself takes ~5 s, then the reset lands. Consequences:
  log to the SD card, `sync()` before finishing, and keep tools on the card
  (`/tmp` is wiped). This reset is the same sequence M4 needs, so it has to be
  explained before boot integration.
- **`MB_POOL` id 0 is a valid pool.** Test `pool == MB_INVALID_POOLID`
  (`0xffffffff`), never `!pool`. An early `return` from `real_main` also crashes
  in the library's exit destructors, which is easy to misread as a bug in
  whichever call preceded it.
- **`VENC_GetStream` writes through `stream.pstPack`.** Supply a
  `VENC_PACK_S[N]` array and point `pstPack` at it, or the library stores to
  address 0. Same for any other MPI call that returns a pack list.
- **The vendor app respawns** unless `post_chk`, `guard.sh`, `system_call_daemon`
  are killed as well, and even then it can come back once shortly after boot.
- **The board only picks up the card at boot**, and `/etc/iqfiles` is a dangling
  symlink; the only IQ file is `/home/os03b10_default_default.bin`.
- `PTZ go` is refused while the app lives (`motor is in reset process`), and
  `rmmod motor_drv` under a live app oopses the kernel.

## The reset is the hardware watchdog — solved (was M4's blocker)

Measured 2026-11-29, two runs, both with UART listening and a 5 s monitor logging
to the card (`tools/video/bench-reset.sh`, `tools/psu/psu.sh listen`):

| run | what was killed | result |
|---|---|---|
| `app` | post_chk, system_call_daemon, baize_eufy (**guard.sh and resource_scheduler left alive**) | board reset ~35 s later; UART captured a full boot; `cru_glbrst_st is 0xbd0` |
| `feed` | resource_scheduler taken over by us, then the same app kills | **survived 180 s and kept running**; UART logged 0 bytes (no boot at all) |

- `cru_glbrst_st` is the CRU's latched reset-source register: every power-on
  capture in `reports/` reads `0x0`, the spontaneous reset reads `0xbd0`. It was
  not a power event and not a power-cycle.
- The kernel says it outright at the moment we take the fd over:
  `[ 244.708913] watchdog: watchdog0: watchdog did not stop!` — the WDT is
  nowayout: closing/releasing the device does **not** stop the timer.
- So the sequence is: `/tmp/resource_scheduler` is the only feeder of
  `/dev/watchdog`; when the app dies the feeder stays alive but stops writing
  (it supervises the app's heartbeat), the timer keeps counting, and the SoC
  resets. Nothing in dmesg faults before the reset; guard.sh is irrelevant
  (run 1 kept it alive and still reset).

M4 recipe, proved in run 2: kill `resource_scheduler` and open `/dev/watchdog`
yourself, writing at least once a second (`exec 3>/dev/watchdog; while :; do
echo -n . >&3; sleep 1; done` kept the board up). Caveat: that `exec` leaks into
every subshell of the script — the monitor's "wdt holder" line shows several
pids because of the inherited fd, so the real stack must own the fd explicitly
and not hand it to children.

`reports/reset-probe-feed-20261129.log` holds the full monitor log of the
successful run; `reports/uart-reset-20261129.txt` the UART of the failing one.

### Rotation: the camera hangs upside down

`vid_probe` takes an extra argument, `argv[8] = "r"`, and `stack.sh` passes it: the frame
is rotated 180 degrees **during the copy into the encoder buffer** (Y rows reversed,
UV row order reversed, U/V untouched), so there is no extra allocation and everything
downstream - RTSP, recordings, `/snapshot.jpg`, the day/night luma estimate - is already
the right way up. `ROT=0` at the top of `stack.sh` gives the raw orientation back.

The controls follow the picture: a 180-degree mount also swaps both PTZ axes, so
`c220rtsp -rot180` negates the sign of every pan/tilt press in `apiPTZ` (one multiplier,
not duplicate cases). `/api/status` reports `rot180`. `stack.sh` derives both flags from
one variable, `ROT` (`1` = inverted mount, the default; `0` = upright), so the picture and
the controls cannot disagree. Verified after a restack: `up` now sends `steps=-20` and
`left` sends `steps=+20`, with the position counter following each press.

Why not flip in the ISP: this board's V4L2 path exposes no usable flip control.
`librkaiq` does export `rk_aiq_uapi2_setMirrorFlip`, but its disassembly drives the BTNR
module and stores a flag on a BTNR attribute, not an ISP mirror/flip, and its signature
is not in the headers we have.

Cost: none measurable - the stream still runs 15.2 AUs/s with the rotation on (the copy
already existed; the transform is in place of `memcpy`).

### WiFi from the card (`wifi.sh`)

`/mnt/sdcard/wifi.conf` (key=value) or `/mnt/sdcard/wpa_supplicant.conf` (Pi syntax, used
verbatim) is applied on every boot by `bin/wifi.sh apply`, launched detached from
`stack.sh` once the vendor app is dead. No file = the vendor config keeps running.

Verified on hardware: applied the card copy in ~7 s, generated from `wifi.conf` in ~10 s
(both back on the same IP), a deliberately wrong password rolled back to
`wifi.last-good` in ~45 s, and a PSU power cycle came back with `wifi from the card` in
`stack.log` and `associated: ssid=... ip=192.168.1.50` in `wifi.log`.

Two gotchas, both cost a test cycle: `pmf=1` must be in the **global** section (inside
`network={}` this wpa_supplicant build answers "unknown network field 'pmf'" and the
whole file fails to parse), and the interface has to be dropped and re-raised
(`0.0.0.0`/down/up) before a new config is applied or the atbm driver keeps the old
association.

## High-res stills: capture works, the wiring does not (2026-11-30)

A native 2304x1296 still is possible only with the encoder *out of the process*.
Measured: with `vid_probe` at 2304x1296 and 2 capture + 2 pool buffers, CMA ends at
16612 kB allocated and `MB_CreatePool(4478976)` returns `0xffffffff` - AIQ 5.3 MB +
2 x 4.37 MB capture + 4.4 MB pool = 18.5 MB against 19.4 MB total, and in practice the
pool allocation lands at 21 MB.

So `vid_probe` grew a snapshot mode: `argv[8] = "s"` skips VENC/pool entirely and writes
the settled frame to `/mnt/sdcard/snap.nv12`. Verified on hardware:

    vid_probe - 1 2304x1296 2 2 4 - s
    S_FMT granted 2304x1296 NV12, 2 buffers, STREAMON ok
    settle: done after 60 frames, mean=105
    hires: wrote 4478976 bytes        (= 2304*1296*1.5 exactly)

Wiring it to `/snapshot.jpg?hires=1` was **reverted**: the supervisor has to kill
`vid_probe` (the only watchdog feeder) to free CMA, run the still, then restart it. The
first request worked end to end (a 2304x1296 JPEG came back), the second one took the
board down - the still either hung or failed after the producer was gone, and ~35 s
without a watchdog write resets the SoC. It also takes ~20 s, not the 2-4 s that was
assumed, because of the 10 s supervisor tick plus the AE settle window plus the JPEG
encode.

If this is picked up again, the shape that would be safe: a dedicated still tool that
opens `/dev/watchdog` **before** anything else and feeds it while running, a bounded
wait (busybox has no `timeout`, so use a background pid + `kill -0`), a busy guard so two
requests never overlap, and only then the endpoint.

## Open issue: the ~400 Hz tone on the mic (2026-11-30)

The uplink carries a steady tone (measured at 400 Hz with a 20-sample period) at about
-30 dBFS, 85-97% of the signal energy. A tone played through the camera's own speaker
at full volume does **not** appear in the uplink, so the capsule is not delivering
usable acoustic audio at all; what we capture is a clean sine, i.e. electrical pickup or
capsule self-oscillation.

Ruled out, one at a time: speaker amplifier (gpio4 off), ILS DAC (control 52 = Off),
`motor_drv` unloaded, AGC on/off, MICBIAS 47 = 2/4, mono vs stereo capture (stereo
opens but every read returns EINVAL), 8 kHz vs 16 kHz hw_params, ADC HPF (40 = 0/1),
and any rate mismatch (capture measures 8032 frames/s at hw_params 8000).

**The vendor app has the same tone and filters it in software.** Booting stock and
dumping the controls *while it streams* shows a different operating point than its idle
state: 15=1 and 23=1 (both SAI SDI0 loopback switches ON), 52=0 and 53=0 (DAC off while
streaming), 38=17, 39=195 - and the capture PCM is RW_INTERLEAVED, S16_LE, **2 ch,
16000 Hz, period 256** (idle it was mono 8 kHz MMAP). Running our `mic_udp` with those
same values (loopback on, DAC off, 38=17, 39=195) and the notch bypassed still gives a
400 Hz tone at **96%** of the energy (rms 135, i.e. 20 dB quieter than our settings). So
the tone is in the ADC output no matter who owns the codec; the user confirms the stock
app's mic sounds clean, which means baize_eufy removes it in its own DSP. Our uplink
must do the same - that is what the notch + high-pass are for, not a workaround for a
config bug.

Mitigation deployed in `mic_udp` (`argv[8] = "n"` bypasses it): a Q10 fixed-point 400 Hz
notch (f0=400, Q=2) plus a 200 Hz high-pass. Verified offline against the same integer
math: 400 Hz -31 dB, 1 kHz -0.2 dB, 2 kHz 0 dB. With it the 400 Hz disappears from the
top bins; what remains is a smaller ~325 Hz component plus mains hum, so a wider or
tracking filter may still be needed if the tone drifts.

Separately: the playback stream can sit in XRUN and needs PREPARE+START to re-arm -
`mic_udp` now treats `x.result == 0` (call accepted, zero frames moved) as a kick
condition, because the old code counted that as a successful write.

Next probes: replace/swap the mic capsule (the only remaining hardware variable), or
resurrect the vendor app and listen to its own live view to confirm whether the capsule
works at all.

## Next steps (in the order they are worth doing)

1. ~~**Half-duplex for talk-back.**~~ Done - the server owns `/tmp/talk.flag` and
   the capture process sends silence while it exists (see the half-duplex section).
   Verified: -91 dBFS uplink during talk, -30 dBFS after.
2. **PTZ: done, with two loose ends.** Motion is verified in both directions and the
   position counter matches the step count. Left: pin down which physical direction
   is positive per axis (a `right` press moves the head — record which way, and flip
   the sign in `apiPTZ` if it feels inverted in the UI), and stay away from `home`
   until someone is willing to let it stall. Above ~100 pps the mechanism jitters,
   which is why the API defaults to 80.
3. ~~**`ctl_probe set` still unproven on the card.**~~ Verified: `ctl_probe list`
   reads back 37=2, 38=20, 39=225, 48=1, 49=0, 52=2, 53=2, 54=0 after boot, i.e.
   `stack.sh`'s `set_gains` really lands (50 reads 25 because `setSpeakerVolume("25")`
   in `c220rtsp` writes it after `stack.sh` set 30 - both are audible).
4. **Native 2304x1296** needs RGA in the path (CMA is 19456 kB; ~17 MB is used at
   720p, so this is a sizing question before a code question).
5. ~~Home Assistant integration.~~ Done: `tools/rtsp/ha.go` + `mqtt.go` publish MQTT
   discovery for PTZ buttons, day/night select, recording switch, mic/speaker volume
   and health sensors; config is `/mnt/sdcard/mqtt.json` (absent = integration off).
   Verified against mosquitto on the bench host and from the camera over WiFi:
   retained discovery, retained state + 30 s heartbeat (immediate republish after a
   command), last will `offline` on an ungraceful kill, a switch command, and a QoS 1
   publish being PUBACKed. `home` is refused on purpose (no limit switches). The
   camera entity itself is added once in the HA UI (Generic camera: RTSP URL plus
   `/snapshot.jpg`), because HA's MQTT camera can only show images pushed on a timer.
   Talk-back over HA is still not possible without a notify/media_player path.

6. ~~**Talk-back from Home Assistant.**~~ Done: `POST /api/talk` now accepts RIFF/WAVE
   (decoded, mixed to mono, box-filtered to 8 kHz, mu-law encoded in `talk.go`,
   unit-tested), `?url=` to have the camera fetch the audio, and `?stop=1` to drop it
   and clear half-duplex at once. HA has no MQTT path for audio, so `tools/ha/`
   ships a `c220_talk` custom component: a `media_player` that downloads the media
   (ffmpeg converts MP3 in the HA container), posts it, maps volume to the DAC
   LINEOUT control, and exposes stop. Verified against the real camera through
   Home Assistant 2026.11.3's own package: WAV and MP3 `play_media`, volume 0.5 -> 15
   (visible in the MQTT state document), stop returning the microphone, and the
   camera-side URL fallback. The entity itself was not exercised inside a running HA
   instance - only its HTTP paths.

## Open questions (historical)

1. ~~Why the device resets ~40-90 s after the vendor stack dies~~ — answered
   above: the watchdog, unfed once the app's heartbeat stops. Still open: what
   exactly resource_scheduler watches (app pid? its own IPC?) and whether the
   WDT timeouts (first/second stage) are both ~40 s.
2. ~~Whether the producer can run AIQ and V4L2 in one process~~ — yes, see
   `vid_probe` above.
3. RTSP transport choice: settled on TCP-interleaved RTP.
4. Day/night: automatic, see the luma estimator in `vid_probe`.

## Housekeeping

- Repo state: `tools/video/`, `tools/psu/`, `tools/console-card/` are untracked;
  `memory-bank/own-stack-plan.md`, `power-control.md` untracked; several memory
  bank docs modified. Nothing committed yet.
- The card currently carries `/mnt/sdcard/bin/venc_probe` and
  `/mnt/sdcard/bench-venc.sh` (pushed over tftp, survives reboots), plus
  `venc.h264` and `bench.log` from the last run. `/mnt/sdcard/bin` is still
  missing `v4l2_probe`/`aiq_probe`, so `iq.sh` cannot stage them yet — re-run
  `stage-card.sh` next time the card is in the PC, or tftp them across too.