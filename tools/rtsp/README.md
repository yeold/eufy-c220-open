# c220rtsp — RTSP + web UI (M3)

Go server that republishes the camera's MPEG-TS producer as RTSP, with a small
status page and web UI. State: **running on the assembled camera** - RTSP, HTTP,
snapshots, recording, talk-back and PTZ are all verified on hardware.

```
producer (tools/video/vid_probe, C)      this server (Go, static ARM)
  AIQ + V4L2 + VENC  ->  MPEG-TS/UDP  ->  TS demux -> RTP/H.264 -> RTSP :8554
                                          status page     -> HTTP  :8080
```

## Dependency, and why it is pinned

`github.com/bluenviron/gortsplib/v4@v4.15.0`, **not** `@latest`. Version
4.16.3 published on GitHub contains only a stub (`gortsplib.go`, `go.mod`,
`LICENSE`, `README.md` — 5 files, no code), so `go get ...@latest` succeeds and
then every symbol is missing. 4.15.0 has the real 45-file module. If the project
moves again, check the module contents before trusting a version.

The v4 API used here was read off the module's own `server_test.go`, not from
memory: handler methods are

```go
OnDescribe(...) (*base.Response, *ServerStream, error)
OnSetup(...)    (*base.Response, *ServerStream, error)
OnPlay(...)     (*base.Response, error)
```

and the stream is `&gortsplib.ServerStream{Server: srv, Desc: desc}` +
`Initialize()`. `rtph264.Encoder.Encode` takes `[][]byte` of **bare NAL units**
(no start codes), so `splitNALs` strips Annex-B framing first.

## Build

```sh
cd tools/rtsp
GOOS=linux GOARCH=arm GOARM=7 CGO_ENABLED=0 go build -trimpath \
    -ldflags='-s -w' -o c220rtsp .
```

Result: static ELF ARM EABI5 (10.5 MB unstripped; `-s -w` cuts it substantially,
which matters because it goes over TFTP at 512 bytes per packet).

## Run and test (verified on hardware)

On the camera, with `/mnt/sdcard/bin/c220rtsp`:

```sh
# producer -> the server on the camera itself (no LAN hop needed)
# the trailing "r" rotates 180 degrees (see Rotation below); drop it for raw
# -rot180 inverts the PTZ axes to match that rotation - pass both or neither
/mnt/sdcard/bin/vid_probe - 0 1280x720 2 2 8 127.0.0.1:5000 r &
/mnt/sdcard/bin/c220rtsp -ts :5000 -rtsp :8554 -http :8080 -ptz -rot180
# then on the host:
ffprobe rtsp://192.168.1.50:8554/cam0
ffplay  rtsp://192.168.1.50:8554/cam0
curl http://192.168.1.50:8080/
```

Notes that will bite:

- The server only becomes ready once SPS+PPS have arrived (first IDR), because
  `format.H264` needs them before `CreateEncoder`. Until then `/` reports
  "waiting for SPS/PPS" and DESCRIBE returns 404.
- The producer must own `/dev/watchdog` for runs longer than ~35 s, i.e. kill
  `resource_scheduler` first (`bench-vid.sh ... wdt=yes` does it), otherwise the
  board resets mid-stream.
- The producer writes to the SD card when given a filename; pass `-` for
  "UDP only" to avoid filling the card on a long soak.
- Nothing here keeps the vendor app alive: the vendor stack must be dead to free
  the CMA the encoder needs.

## Browser UI (M5)

Two pages, same look and the same auth, because the recordings list grows without
bound and buried the camera controls:

| page | what is on it |
|---|---|
| `http://<camera>:8080/` | live WebRTC stream with sound, mic gains, night mode, speaker volume, PTZ pad; the status line carries the recording state |
| `http://<camera>:8080/recordings` | recording switch, refresh, clips, free space on the card; per clip: play (muxes MP4 on demand) / download / delete |

Both pages share one CSS block (`uiCSS` in `ui.go`) and carry a `Live | Recordings`
nav, so adding a third page means one `servePage()` call, not a copy of the layout.

- **Playback is WebRTC, not HLS.** The mic is G.711 mu-law, which browsers speak
  natively only in WebRTC; HLS/MP4 would need an AAC encoder in the path. One
  `POST /api/offer` with an SDP offer returns the answer; the server attaches the
  viewer's two tracks to the live stream (`webrtc.go`).
- **The encoder must be Constrained Baseline** (`u32Profile = 66`) and the H264
  capability must carry `profile-level-id=42e01f;packetization-mode=1`, or the
  browser negotiates a profile it will not decode. Video packets go out with the
  negotiated payload type, so the track capability has to match what is registered.
- SPS/PPS are prepended to every keyframe: the VENC only emits them at the head of
  the stream, and the browser needs them in-band.
- **Each page is served from the card when present** - `/mnt/sdcard/ui.html` and
  `/mnt/sdcard/recordings.html` - falling back to the copy embedded in the binary,
  so page edits cost a 5 KB upload instead of a 12 MB binary push.
- `<video>` starts muted so autoplay is allowed; sound comes from a separate
  `Audio` element started inside the Start click (a user gesture).
- `PREVIEW=1 go test -run TestPreview ./...` serves both pages on
  `127.0.0.1:18080` with stubbed API responses, so a layout change can be checked in
  a browser with no camera on the desk (skipped otherwise: it holds the port).

API:

| endpoint | effect |
|---|---|
| `POST /api/offer` (body = SDP offer) | returns SDP answer, attaches a viewer |
| `GET /api/controls?mic.vol=225&mic.alc=20&mic.gain=2&spk.vol=25` | writes ALSA controls 37/38/39/48/49/50/51 via `ctl_probe` |
| `GET /api/ptz?cmd=up|down|left|right|stop|pos|savepark&steps=300&speed=10` | moves the head; 501 without `-ptz`. `steps` are 11.377/deg, `speed` is a percentage of 800 pps (driver caps at 200; above ~100 the mechanism jitters). `home` drives the axis into its stop (~5 s, see below) and the driver answers GO with EBUSY until it settles |
| `GET /api/status` | JSON counters, uptime, viewer count, plus `daynight` and `recording` - the UI polls this, so the two switches stay in step with the camera |

### PTZ: works (superseded notes - see `tools/ptz/README.md` and `motor_drv_re.md`)

The payload notes below were the first, incomplete reading. Motion only worked after a
full re-disassembly of `motor_drv.ko`, which corrected three things:

- **GO is `{axis, homing-flag, speed, signed RELATIVE steps}`.** The speed is a 32-bit
  percentage in `int[2]` (`pps = speed * INIT.maxPps / 100`, driver-capped at 200); our
  old payload put it in `int[1]`, which only feeds a homing-direction byte, so
  `int[2] == 0` made the hrtimer period zero - one pulse per GO and no motion, with a
  0 return code.
- **INIT's coil GPIOs are `int[14..21]`, interleaved H,V** (72,68,73,69,74,70,75,71),
  not `int[7..14]`; the old layout left seven of eight slots zero and the driver drove
  GPIO 0 without complaining. `int[0]/int[1]` are the H/V travel limits in steps, not a
  motor count/index.
- **The position unit is 11.377 steps per degree** (352 deg = 4004, 75 deg = 853), the
  counter is clamped to `[0, limit]`, and moves past the limit are silently dropped.

Measured on the assembled camera: `go 0 200 10` walked `h_pos` 0 -> 200, `go 0 -1500 10`
walked 3937 -> 2437, and the UI's `right` (300 steps at 80 pps) walked 2437 -> 2737.
Above ~100 pps the mechanism jitters, so `/api/ptz` defaults to 80 pps and takes
`&steps=` (default 300 = 26 deg) and `&speed=`.

**No endstops**, and homing is now measured rather than feared. `home` (ioctl 6) sets
`target = -(limit+10)` at the homing speed scale (800 pps), so the counter clamps at zero
long before the mechanism stops: the coils keep pushing into the stop for
`(limit+10)/800` s afterwards (~5 s horizontal, ~1.1 s vertical). `TL_MotorResetSync` in
`baize_eufy` does no polling at all, it just `usleep()`s that time out — which is why
sending a GO inside the window is the mistake, not homing itself. On the assembled camera
a full sweep reads `h 2001 -> 0` in about 2 s, and once the dwell is honoured the park
lands on the step it asked for (`go 0 2002`, `go 1 426` -> `h_pos=2002 v_pos=426`).

`c220rtsp -ptz` therefore homes both axes at startup and parks them
(`-ptzhome=false` to skip); the position at boot is otherwise wherever the last power cut
left the head, which for an inverted mount means staring at the ceiling.

The rest position is half travel by default, but a camera that has been aimed at a room
wants *that* view back after a power cut: `GET /api/ptz?cmd=savepark` records the current
position in `/mnt/sdcard/ptz.park`, and the next homing run parks there instead. Delete the
file to go back to mid travel. Out-of-range or unparsable contents are ignored with a log
line rather than trusted, since a bad target would drive the head into a stop.

## Rotation (the camera hangs upside down)

The assembled camera is mounted inverted, so the producer rotates 180 degrees. It is a
plain flag, `argv[8] = "r"`, and `stack.sh` passes it in `start_producer`; set `ROT=0` at
the top of `stack.sh` for the raw orientation.

**The controls follow the picture.** A 180-degree mount also swaps both PTZ axes: the
operator's "up" is the mechanism's down. So `c220rtsp -rot180` negates the sign of every
pan/tilt press in `apiPTZ` - one multiplier, not a second set of cases, so the two mount
orientations cannot drift apart. The UI, the HTTP API and Home Assistant all get the same
directions, and `/api/status` reports `"rot180": true|false` so a client can tell which
way it is configured. `stack.sh` derives both flags from one variable (`ROT`), because
setting the picture and the controls in two places is how one of them ends up wrong.

Where it happens: in `vid_probe`, replacing the `memcpy` into the encoder media buffer -
Y rows reversed, UV row order reversed, U/V untouched. Two things follow from that
placement:

- no extra buffer and no extra pass over memory (CMA is the scarce resource here), and
  the stream still runs 15.2 AUs/s with it on;
- everything downstream is already correct - RTSP, recordings, `/snapshot.jpg`, and the
  day/night luma estimate, which now reads the same buffer as the encoder.

Why not in the ISP: this board's V4L2 path exposes no usable flip control. `librkaiq`
does export `rk_aiq_uapi2_setMirrorFlip`, but its code drives the BTNR module (stores a
flag on a BTNR attribute) rather than an ISP mirror/flip, and its signature is not in
the headers available here. The 180-degree transform was the reliable option.

## Pacing: RTP timestamps come from the PES PTS

`rtph264.Encoder` does not advance its own timestamps, and arrival time is only as
smooth as the encode path (an IDR takes longer, which used to show up as a ~110 ms gap
at every keyframe followed by a ~23 ms catch-up frame - visible as stutter in a player).
So the demuxer returns the PES PTS with each access unit and `ptsClock` turns it into:

- a monotonic 90 kHz RTP timestamp (a producer restart adds an offset instead of
  jumping backwards, which would make players drop the session);
- the wall clock that belongs to it, passed to `WritePacketRTPWithNTP` so RTCP sender
  reports map RTP to NTP and audio/video do not drift apart.

The same PTS delta is the WebRTC sample duration, so the browser UI gets the same
pacing as RTSP. Measured on the camera: 4026 AUs with **1** frame outside 20..200 ms
(the first one), intervals 66-67 ms, `ffmpeg -c copy` records without non-monotonic
DTS. `/api/status` reports `pacing_aus` and `pacing_out`; `rtsp.log` prints a summary
once a minute.

## Day/night (24/7 hardening)

The IR-cut filter is a latching solenoid on two GPIO pulses - `gpio1` = filter in
(day, IR LEDs off), `gpio2` = filter out (night, IR LEDs on), `gpio64` = IR LED
power. A filter left out reads as a strong chroma cast, so the state has to follow
the light level.

`vid_probe` now owns that decision (it already computes mean luma):

- `/mnt/sdcard/daynight` holds `auto` (default), `day` or `night`; the web UI writes
  it via `GET /api/daynight?mode=...`. The producer polls it, so there is no IPC.
- auto switches to night below mean luma **35** and back to day above **60**, with
  ~5 s of dwell (5 consecutive 250 ms ticks), so a cloud or headlights cannot flap
  the solenoid.
- every switch logs one line: `day/night -> night (mean luma 21)`.

Log volume, measured: the producer used to print a per-frame diagnostic line
(`f123 seq=... packs=...`) plus an image dump every 8th frame - **5 MB/hour** on the
card. Both are now behind `argv[9]=="v"`; a 9-minute soak logged **zero bytes** of
new output (6177 bytes before and after), and `stack.sh` keeps one previous
generation of `stack.log vid.log rtsp.log mic.log ctl.log` at boot.

Caveat: with the camera in pieces the visual day/night check is meaningless (no
filter in the optical path, IR LEDs detached). Verify after reassembly by forcing
`/api/daynight?mode=day` and checking `UAVG/VAVG` are near 128/128 with
`ffmpeg -vf signalstats`, then `mode=night` and checking the IR LEDs light the scene.

## Snapshots, recording, talk-back, auth

| endpoint | what it does |
|---|---|
| `GET /snapshot.jpg` | touches `snap.req`; `vid_probe` writes the current NV12 frame, the server converts it to JPEG (stdlib) |
| `POST /api/talk?stream=1` | raw mu-law at 8 kHz, played as it arrives (push-to-talk); a plain `POST /api/talk` still buffers a WAV body |
| `GET /api/record?on=1` | recording state, segment list, and `free`/`total` bytes on the card (`statfs` on the recording directory) |
| `GET /record/seg-000NN.h264` | download a segment (raw Annex-B) |
| `GET /record/seg-000NN.mp4` | same segment muxed for playback (cached) |
| `DELETE /record/seg-000NN.h264` | delete the clip and its muxed copy; 204, 400 for a name that is not a segment, 409 for the segment the recorder still has open (unlinking that would throw away what is buffered and free the blocks only at rotation) |
| `POST /api/offer` | WebRTC offer; now also carries a recvonly audio m-line for talk-back |

**Snapshots** need no encoder on the device: `vid_probe` drops `snap.nv12` +
`snap.dim` when `/mnt/sdcard/snap.req` exists (one shot per request) and the server
does NV12 -> RGB -> `image/jpeg`. Verified: 1280x720 JPEG, ~115 KB. The frame comes
from the same buffer the encoder is fed, so a rotated build (below) snapshots upright
too - writing it from the raw capture buffer left `/snapshot.jpg` inverted while the
stream was correct.

The endpoint is a `snapshotter` with one mutex and an in-memory copy of the last JPEG
(5 s freshness window), because two callers made the naive version unusable: every
request asked for a new frame and read the 2.7 MB NV12 buffer while the next request
was rewriting it, and each call re-encoded 1280x720 in pure Go with float math. With
a handful of parallel requests - exactly what Home Assistant does when several
dashboards poll a still image - the camera stalled for minutes and returned no
response at all. Now a request inside the window is served from memory, an older one
triggers exactly one capture, and a failed capture returns the previous frame rather
than 503. Measured: 12 polls at 2 s intervals all 200, 40-60 ms cached, 0.8-1.6 s when
a capture is due; 5 concurrent requests (cold cache) all 200 in ~1.6 s. `HEAD` returns
the headers without taking a capture.

**Recording** writes Annex-B segments to `/mnt/sdcard/rec/seg-NNNNN.h264`, rotating
at 32 MB and keeping 48 (about 1.5 GB). Segments are AU-based, not raw TS, because
a raw-TS cut starts mid-GOP and is unplayable (`non-existing PPS 0 referenced`);
the recorder drops AUs until the next keyframe whenever it opens a file. Verified:
download + `ffprobe` -> h264 1280x720, decodes to a frame.

Recording is **off unless asked for** (`-record` at launch, or the UI button, or the
Home Assistant switch). It used to start enabled on every boot, which filled the card
and made Home Assistant report the camera as recording with nobody having asked.

**Playback in the browser** is `/record/<name>.mp4`: no browser decodes the raw
Annex-B segments, so that URL muxes the segment into a plain MP4 (moov first, one
`avc1` track, samples as 4-byte-length NALs, in-band SPS/PPS dropped because they
live in `avcC`) and caches it in `/mnt/sdcard/rec/.mp4/`. The cache is pruned with
its segments. Per-access-unit timestamps are not stored, so sample deltas are
uniform at 15 fps - within ~1.5 % of the producer's 15.2 AU/s, which is invisible
when scrubbing. Verified end to end: 19 MB segment muxed in ~8 s on the camera,
served with range support (`206`), `ffprobe` reads 2326 frames / 155 s, and the
browser's `<video>` plays it (1280x720, no decode error). Recordings are
**video only** - the uplink is G.711 mu-law, which MP4 cannot carry and browsers
will not play.

Old segments are not pristine: a few access units per clip fail to decode
(`corrupted macroblock`, 1-17 error lines in files of 600-8800 frames). That
predates the muxer - decoding the raw `.h264` through ffmpeg shows the identical
errors at the identical macroblocks - so it comes from the capture side, not from
the MP4 conversion.

**Auth**: if `/mnt/sdcard/auth.token` exists, every HTTP endpoint (UI included)
requires basic auth `cam:<token>`. No token file = open on the LAN, as before.
RTSP is still unauthenticated - it is a LAN-only endpoint for now.

**Native-resolution stills** exist in the producer but are *not* wired to the web API:
`vid_probe ... - s` (argv[8] = `s`) skips VENC and writes one settled 2304x1296 NV12
frame, which is the only way that size fits - AIQ 5.3 MB + 2 capture buffers 8.7 MB +
the 4.4 MB encoder pool is 18.5 MB against 19.4 MB of CMA. Verified on hardware
(`hires: wrote 4478976 bytes` = 2304*1296*1.5 exactly). It is dev-only because the
supervisor would have to stop the producer - the only watchdog feeder - for ~20 s; the
write-up of what went wrong is in `memory-bank/own-stack-handoff.md`.

### Talk-back: works, but only over HTTPS

Playback now runs. Three separate faults had to be fixed, all measured on hardware:

1. **`mic_udp` held `/dev/snd/pcmC0D0p`** to keep the DAI clocked and never closed
   it; a second open of that PCM blocks forever (that is why `spk_alsa` hung). It is
   now the single owner of the codec and plays whatever arrives on `/tmp/spk`, a
   FIFO it creates, in place of its old silence.
2. **The amp is `gpioSpeaker = 4`** (`config/tl_speaker.json`), not a mixer control.
   `stack.sh` exports it out/high at boot; that is the hiss you hear with silence.
3. **The playback stream never re-triggered after XRUN.** `WRITEI_FRAMES` returned 0
   and `/proc/asound/card0/pcm0p/sub0/status` sat at `XRUN` with
   `hw_ptr == appl_ptr == 4096` and `avail` never dropping. Recovery needs
   **PREPARE *and* START** (PREPARE alone leaves the DMA idle), and writes must be
   period-sized (1024 frames); writing a whole 4096-frame buffer in one call left it
   idle as well. After the fix: `state: RUNNING`, `avail` 2312, `delay` 1784.

Feeding `/mnt/sdcard/tone.s16le` into `/tmp/spk` plays it (no `/api/talk` needed).

**Half-duplex.** As soon as playback and capture live in separate processes, the
camera's mic is live while the speaker plays and the talker hears themselves. The
server owns the mute: after each FIFO write it sets `busyUntil = now +
played_length / real_rate`, and a 100 ms goroutine creates or removes `/tmp/talk.flag`.
`mic_udp`'s capture process checks that file every tick and uploads mu-law silence
(`0xFF`) while it exists. The flag is removed at startup and by `stack.sh`, because a
stale flag would mute the uplink until the next boot. Measured: uplink -91 dBFS during
an 8 s POST, -30 dBFS again afterwards.

**The browser needs HTTPS:** `navigator.mediaDevices` is undefined on a plain
`http://<lan-ip>` page, because `getUserMedia` requires a secure context - the Talk
button fails with "Cannot read properties of undefined (reading 'getUserMedia')".
The server therefore generates a self-signed cert (`/mnt/sdcard/ui.crt`, `ui.key`,
10 years, CN c220-camera) on first start and listens on **:8443** as well as :8080.
Talk from `https://<camera>:8443/`; accept the cert warning once.

For clients that cannot do WebRTC, `POST /api/talk` takes a raw G.711 mu-law body
and plays it through the same path (this is how the chain is verified with curl).
It used to panic with `makeslice: cap out of range` because `speaker.inRate` was only
ever set by the WebRTC path; it now defaults to 8000.

It also takes a **RIFF/WAVE** body (any rate, mono or stereo, 8/16/24/32-bit or
float), which is what Home Assistant's TTS and `media_player` pipelines produce.
The camera decodes it, mixes to mono, box-filters down to 8 kHz and mu-law encodes
it (`talk.go`, unit-tested in `talk_test.go` against tones at 8/16/22.05/44.1 kHz).
`POST /api/talk?url=<http url>` lets the camera fetch the audio itself, and
`GET /api/talk?stop=1` drops the queue and clears the half-duplex flag at once.
The answer is `{"ok":true,"bytes":<mu-law>,"format":"wav 44100 Hz","ms":<len>}`.

Home Assistant cannot push audio to an MQTT entity, so the speaker is exposed there
through a small custom component (`tools/ha/`) whose `media_player` posts to this
endpoint - that is what makes `tts.speak` work.

Note the capture direction does **not** double: `/proc/asound/.../pcm0c/sub0/status`
advances 8032 frames/s at hw_params 8000, so the ADC delivers what you ask for. A
decimation experiment there made the uplink play an octave high and was reverted.
What the mic does pick up is a strong ~400 Hz buzz (69% of the signal energy) that
survives the speaker amp being off and `motor_drv` being unloaded - see the handoff's
open questions.

### Codec reference (RV1103B ACodec)

From the Rockchip RV ACodec guide, the controls that matter here:

| numid | control | meaning |
|---|---|---|
| 52 | DAC Control Manually | None(0) / Off(1) / **On(2)** - the peripheral PA switch while the AO stream stays open. `1` is silence. |
| 53 | DAC VCM Manually | On powers the DAC common mode |
| 50 | DAC LINEOUT Volume | 0..30, 0 dB at 26, +6 dB at 30 |
| 51 | DAC HPMIX Volume | 1 = 0 dB, 2 = +6 dB (0 disabled) |
| 54 | Audio Mux Select | Path0 = play from ACodec Lineout / record from ACodec Mic (the default we want) |

`stack.sh` sets 52=2, 53=2, 50=30, 51=2, 54=0 and drives `gpioSpeaker` 4 as well
(`config/tl_speaker.json`), because the vendor's `pa-ctl-gpios` may not be wired on
this board.

### How far the speaker path is proven

With the PA switched On (`52=2`), VCM On (`53=2`), LINEOUT 30, HPMIX 2 and Audio Mux
Select Path0, nothing is audible on the bench unit - but that is a hardware
question, not a code one. The codec's own SAI loopback proves the digital side:

```
ctl 11 = 1     # SAI SDI0 Loopback I2S LR Channel Sel -> L:LP (playback on the left)
ctl 15 = 1     # SDI0 Loopback I2S LR Switch
ctl 23 = 1     # SDI0 Loopback Switch
POST /api/talk with 3 s of 440 Hz mu-law, capture RTSP audio meanwhile
```

Goertzel energy at 440 Hz over 1 s windows: median **2.5**, peaks **11.9 / 13.0 /
22.8** in the windows that overlap the tone. So the SAI transmits what we hand it and
the codec's loopback returns it - the PCM/DAC path is correct end to end.

What is left is analogue: LINEOUT -> PA -> speaker. On the stripped bench unit the
amplifier/speaker assembly is not mounted, which is consistent with "hiss earlier,
nothing now". Re-check after reassembly; if it is still silent then, scope the PA
input (it may be wired to the HPMIX/HP output rather than LINEOUT, or its enable is
the DT's `pa-ctl-gpios` on a different pin than tl_speaker.json's gpio 4).

Remember to set `ctl 11 = 0` afterwards, or the captured mic audio becomes the
playback loopback.

## Home Assistant over MQTT (implemented)

The camera shows up in HA as one device, and nothing on the HA side is YAML.
Everything is discovery-driven and retained, so HA rebuilds the entities after its
own restart; the state topic is retained too, and a last-will marks the device
unavailable if the camera reboots.

**Config.** Write `/mnt/sdcard/mqtt.json` (the repo has
`tools/console-card/mqtt.json.example`); with no file the integration stays off and
the camera behaves exactly as before:

```json
{
  "host": "192.168.1.30",
  "port": 1883,
  "user": "",
  "pass": "",
  "prefix": "c220",
  "node": "c220",
  "discovery": "homeassistant",
  "interval": 30,
  "url": "http://192.168.1.50:8080/"
}
```

`url` is the camera's own UI (the device's "visit" link) - it is not derived from
`host`, which is the broker. `node` names the topics and the `unique_id`s
(`c220/<node>/...`), so two cameras on one broker need different nodes.

**Entities** (all discovery payloads, all retained):

| entity | topics |
| --- | --- |
| `button` PTZ left/right/up/down/stop | `c220/<node>/ptz`, payload is the motion |
| `select` day/night | `c220/<node>/set/daynight`, payload `auto`/`day`/`night` |
| `switch` recording | `c220/<node>/set/recording`, payload `ON`/`OFF` |
| `number` microphone volume | `c220/<node>/set/mic_volume`, 0..255 (codec numid 39) |
| `number` speaker volume | `c220/<node>/set/speaker_volume`, 0..30 (DAC LINEOUT) |
| `binary_sensor` streaming | state topic |
| `sensor` uptime / viewers / AUs / off-pace frames | state topic |

State is one retained JSON document on `c220/<node>/state`
(`daynight`, `recording`, `mic_volume`, `speaker_volume`, `streaming`, `uptime_s`,
`viewers`, `access_units`, `pacing_out`, ...), republished every `interval` seconds
and immediately after any command, so a press shows up in HA without waiting for the
heartbeat.

**The camera entity is added in the HA UI**, not by discovery: Settings -> Devices &
services -> Add integration -> Generic camera, with
`rtsp://<camera>:8554/cam0` and still image `http://<camera>:8080/snapshot.jpg`.
HA's MQTT camera platform can only display an image the device pushes to a topic on
a timer, and a still is taken on request here - pushing 180 KB every 30 s to satisfy
an entity would be worse than one line in the UI.

**Not exposed:** `home`. Homing has no limit switches (it stalls the mechanism and
leaves the axis `EBUSY` until the motor module is reloaded), so it stays a CLI
operation and an MQTT `home` payload is refused with a log line.

**Talk-back is still absent:** HA has no way to push audio to a custom MQTT entity;
the realistic route is a notify/`media_player` over HTTP, which is separate work.

The client is `mqtt.go` (hand-written MQTT 3.1.1: CONNECT with last will, QoS 0
PUBLISH, SUBSCRIBE, PINGREQ - no TLS, no QoS 2) and `ha.go` (discovery payloads and
command routing). It is tested against mosquitto both on the bench host and over
WiFi from the camera, including the last-will going `offline` on an ungraceful
reboot, a `ON/OFF` switch command, and a `QoS 1` publish being acknowledged.

### The feedback loop (fixed 2026-11-29)

Two independent paths made talk-back loop:

1. **Digital.** The codec's SAI SDI0 loopback switches (numid 15 and 23) default to
   ON, which mixes the playback stream straight into the capture stream - so the
   speaker signal was being streamed back out. `stack.sh` now sets both to 0 at boot
   (turn them on only for the loopback diagnostics above).
2. **Acoustic.** The camera's microphone hears its own speaker. `mic_udp` is now
   half-duplex: it sets a hold counter whenever talk-back bytes arrive on `/tmp/spk`
   and, while holding, sends mu-law silence (0xFF) instead of the mic samples.
   Measured while playing a 3 s tone: uplink drops from -29 dBFS to **-90 dBFS**
   (true digital silence) and returns to -29 dBFS afterwards.

Half-duplex is the right behaviour for an intercom anyway: you cannot listen and
talk at the same time, and any echo canceller would need a reference signal we do
not have.
