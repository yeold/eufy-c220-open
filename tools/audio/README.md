# audio — app-free speaker control for the eufy C220

Two tools, two strategies:

| tool | approach | state |
|---|---|---|
| **`spk_alsa`** | drive `/dev/snd/pcmC0D0p` directly, no libraries | **preferred** — volume, tone, PCM playback |
| `spk_bin` | Rockchip MPI via `librockit.so` | volume/mute work; PCM push unfinished |

Start with `spk_alsa`. It is freestanding (4.2 KB, zero dependencies) and
sidesteps the whole uClibc-linking problem. `spk_bin` is kept because its
MPI volume/mute path works and it documents the recovered MPI interface.

## The audio path that actually runs: `mic_udp` (both directions)

`stack.sh` runs **two** `mic_udp` processes, and the split is not an accident:

```
mic_udp play 8000                                    # owns pcmC0D0p, plays /tmp/spk
mic_udp 127.0.0.1:5001 0 /dev/null 8000              # capture only -> UDP to c220rtsp
```

- **Only the playback direction doubles.** Measured with `/proc/asound/card0/pcm0c/sub0/status`:
  the capture stream advances **8032 frames/s** while `hw_params` says 8000, and a raw
  dump of a 1 kHz SAI-loopback tone contains that 1 kHz tone at that rate. So the ADC
  delivers samples at the rate you ask for; decimating them (a wrong fix tried on
  2026-11-30) dropped every second sample and made the uplink play an **octave high**.
  `step` still exists for capture at 16/32 kHz but must stay 1 at 8 kHz.
  (An earlier loopback measurement suggested the opposite - it was comparing the
  speaker's 16 kHz content against an 8 kHz capture and misreading the result.)
- **Playback must own the PCM first.** `start_mic` starts the player, polls `ps` for
  `mic_udp play`, and only then starts capture; if capture wins, the player dies with
  `pb: open failed rc=-16` and talk-back is silently gone. The supervisor checks both
  instances by name (`mic_udp play` vs `0 /dev/null`) because a plain `mic_udp` match
  is satisfied by the player alone.
- **Send audio at exactly one 160-byte packet per 20 ms.** `c220rtsp` stamps audio RTP
  packets from their arrival time, so whatever pattern `sendto()` uses *is* the audio
  timeline; one datagram per capture read gave 16-24 byte packets every 2-3 ms and
  sounded glitchy. Encoded bytes now go through a small ring and leave 160 B / 20 ms.
- **Half-duplex** is `/tmp/talk.flag`, owned by `c220rtsp` (it knows how many bytes it
  queued): while it exists the capture process uploads mu-law silence (`0xFF`)
  instead of the speaker's echo. The player cannot make that decision - ALSA accepts a
  burst far faster than the DAC drains it, so "time since the last write" is not
  "audio still playing".
- **The playback buffer has to be deep, or talk-back chops.** `hw_apply` sizes the
  buffer as `period * 4` (256 frames = 128 ms of accounting), but this codec drains
  the playback stream at twice the rate `hw_params` is given, so the real slack is
  about 60 ms and the stream underruns on any hiccup. Symptom: the words sound
  right but cut out regularly. Measured by sampling
  `/proc/asound/card0/pcm0p/sub0/status` during talk-back - `RUNNING` and `XRUN`
  alternated on nearly every 100 ms sample. The player now asks for `period * 16`
  (4096 frames, falling back to x8/x4 if the HAL refuses); the same sampling then
  shows one transition into `RUNNING`, `RUNNING` for the whole clip, and `XRUN` only
  after the audio stops. Latency is paid for it: `c220rtsp` also holds a 400 ms lead
  before opening `/tmp/spk` (`talkLeadMS`), which is what absorbs jitter instead of
  the DAC going silent.
- **Capture recovers instead of dying**: a read error (EBUSY after the playback side
  reconfigures the shared codec) triggers a cap_open() retry loop rather than exit.

### Measuring it (no ears required)

```sh
# uplink level, ~-30 dBFS in a quiet room, -91 dBFS while talk-back is active
ffmpeg -rtsp_transport tcp -i rtsp://192.168.1.50:8554/cam0 -map 0:a:0 -t 3 \
       -c:a pcm_mulaw -f wav out.wav -y
ffmpeg -i out.wav -af volumedetect -f null -          # mean/max volume

# pitch/rate check through the SAI loopback (11/15/23 = 1, restore to 0 after!)
/mnt/sdcard/ctl_probe set 11 1; /mnt/sdcard/ctl_probe set 15 1
/mnt/sdcard/ctl_probe set 23 1
# play a known tone: POST it to /api/talk, or cat it into /tmp/spk. The uplink is
# muted while /api/talk is playing, so either remove the flag in a loop or use the
# FIFO directly. Expect the tone's own frequency back, not half of it.
```

The test is only valid while something is actually playing: with the loopback on and
no playback, the uplink is digital silence by construction.

## `spk_alsa` — the working playback path

Key insight: the kernel DTB describes the audio hardware as an ordinary ASoC
`simple-audio-card` — `/acodec-sound`, name `rv1103b-acodec`, format `i2s`,
`mclk-fs 256`, over `rockchip,rv1103b-codec` at `acodec@20e20000`. So the kernel
exposes a **standard ALSA PCM node**, and driving it needs only ioctl numbers —
no vendor structs, no shared library.

```
./build_alsa.sh                    # -> ./spk_alsa
python3 verify_alsa_constants.py   # validates every constant
```

```
/tmp/spk_alsa probe       # open the node, read PVERSION
/tmp/spk_alsa tone 3      # 3 s of ~290 Hz, generated internally
/tmp/spk_alsa play f.pcm  # raw 16000 Hz mono s16le
```

Make a PCM file with:
```
sox input.wav -c 1 -r 16000 -t raw -e signed -b 16 out.pcm
```

### How the constants were validated without hardware

`verify_alsa_constants.py` parses `/usr/include/sound/asound.h` and confirms
**all 7 ioctl numbers** and **all 15 param indices** match what `spk_alsa.c`
hardcodes, including that `SAMPLE_BITS` is `8` (assuming a compact enum shifts
every interval index — I got that wrong on the first pass).

Struct layout was cross-checked by compiling the C struct for 32-bit ARM:
`sizeof = 0x25c = 604`, offsets `intervals=260, rmask=512, fifo_size=536`,
identical to the header. (The host reports 608 only because `reserved[]` aligns
to 8 on 64-bit.)

Unverified: whether the node is `pcmC0D0p` (vs another card index) and whether
the codec accepts 16 kHz mono. `probe` answers the first in one command.

## `spk_bin` (MPI) — build problem and why it links dynamically

Unlike `tools/ptz` (zero dependencies), this one *must* call into
`librockit.so` — MPI is not a syscall. But the host has only a glibc
cross-compiler and the camera is uClibc, so a normal build fails:
`cannot find crt1.o`, `cannot find -lc`.

Working recipe (`build.sh`):

```
arm-suse-linux-gnueabi-gcc -nostdlib -nostartfiles \
  -Wl,--dynamic-linker=/lib/ld-uClibc.so.0 \
  -Wl,-rpath-link=<device>/lib \
  -o spk_bin spk_bin.c <device>/lib/librockit.so <device>/lib/libc.so.0
```

Passing the device's `.so` files by absolute path means the linker never looks
for a uClibc sysroot, and `--dynamic-linker` sets `PT_INTERP` to the loader that
actually exists on the camera. Result (verified):

```
interpreter /lib/ld-uClibc.so.0
NEEDED      librockit.so, libc.so.0
R_ARM_JUMP_SLOT for RK_MPI_*: 7   (all resolve against the device libs)
size        6088 bytes
```

We never call uClibc stdio — `_start` does not run `__uClibc_main`, so stdio init
cannot be assumed. All output is raw `write(2)`. `libc.so.0` is still loaded
because `librockit.so` needs it, and the dynamic loader initialises it normally.

Verified: **0 unresolved symbols** across `librockit.so` + `libc.so.0`.

## Recovered MPI interface

From `baize_eufy` call sites (see `extract_ao_args.py`):

| call | signature | site |
|---|---|---|
| `RK_MPI_SYS_Init` | `(void)` | `0x211d04` |
| `RK_MPI_AO_SetVolume` | `(chn, vol)` | `0x20f22c` |
| `RK_MPI_AO_SetMute` | `(chn, enable, attr)` — attr passed as `0` | `0x20f2dc` |
| `RK_MPI_AO_EnableChn` | `(chn)` | `0x20f844` |
| `RK_MPI_AO_DisableChn` | `(chn)` | `0x20f89c` |
| `RK_MPI_AO_ClearChnBuf` | `(chn, all)` — called as `(1, 1)` | `0x204db4` |
| `RK_MPI_AO_GetVolume` | `(chn, *vol)` | exported, not called by the app |
| `RK_MPI_AO_SendFrame` | frame push | `0x20f994`, `0x20fb7c` |

Audio path from the kernel DTB: `/acodec-sound` is a `simple-audio-card` named
`rv1103b-acodec`, `format = i2s`, `mclk-fs = 256`, codec
`rockchip,rv1103b-codec` at `acodec@20e20000`. ALSA exposes it as `hw:0,0`.

## Usage on the device

```
/tmp/spk_bin init        # SYS_Init
/tmp/spk_bin vol 80      # AO_SetVolume(0, 80), then GetVolume to confirm
/tmp/spk_bin mute 1      # AO_SetMute(0, 1, NULL)
/tmp/spk_bin mute 0
/tmp/spk_bin off         # ClearChnBuf + DisableChn + mute
/tmp/spk_bin play f.pcm  # currently: opens, SYS_Init, SetVolume, EnableChn,
                         # reads the file to report its size, then tears down
```

Note this needs `LD_LIBRARY_PATH` to include `/home/lib` (or wherever
`librockit.so` lives) if the loader cannot find it — `librockit.so` is in
`/home/lib` on the stock image, which is **not** a default search path for
`ld-uClibc`. If `spk_bin` fails to start, that is the first thing to check.

## Unfinished: playback through MPI (superseded by the ALSA tool)

`spk_bin`'s `play` deliberately stops short of making sound. Pushing PCM needs
`RK_MPI_AO_SendFrame`, which takes a Rockchip **MB_BLK** (media buffer) and an
`AUDIO_FRAME`-shaped struct. Those are vendor C structs we do not have, and they
cannot be recovered from the binary the way the motor ioctl numbers were,
because they are *pointers to structs whose layout is only used inside
librockit*. Getting it wrong produces either silence or a crash inside the
library, not a clean error.

**That limitation is why `spk_alsa` exists** (see below) — it bypasses MPI
entirely. `spk_bin` is kept because its volume/mute calls work and because it
documents the recovered MPI interface.

## spk_alsa — the working playback path

`spk_alsa.c` plays audio straight to the ALSA PCM device. No librockit, no
vendor structs, no shared library: a **4.2 KB freestanding static ARM binary**
with zero `NEEDED` entries and no `PT_INTERP`.

Key insight: the DTB says the codec is an ordinary ASoC `simple-audio-card`
(`rv1103b-acodec`, i2s, mclk-fs 256 over `rockchip,rv1103b-codec`), which means
the kernel exposes a standard ALSA PCM node at `/dev/snd/pcmC0D0p`. Driving that
needs only ioctl numbers, and those are derivable and checkable.

```
./build_alsa.sh            # -> ./spk_alsa  (4228 bytes, static, no INTERP)
python3 verify_alsa_constants.py   # checks every constant vs the real header
```

### How the constants were validated without the device

`verify_alsa_constants.py` parses the system's authoritative
`/usr/include/sound/asound.h` and compares:

- **all 7 ioctl numbers** — `PVERSION 0x80044100`, `HW_PARAMS 0xc25c4111`,
  `PREPARE 0x00004140`, `START 0x00004142`, `DROP 0x00004143`,
  `DRAIN 0x00004144`, `WRITEI_FRAMES 0x400c4150` — **all match**
- **all 15 param indices** (ACCESS..TICK_TIME) — **all match**, including that
  `SAMPLE_BITS` is **8**, not 3 (an easy mistake: I got this wrong first and the
  indices shift if you assume a compact enum)
- **struct sizes on the 32-bit ABI** — `snd_pcm_hw_params` = 604,
  `snd_pcm_sw_params` = 104, `snd_xferi` = 12, `snd_mask` = 32,
  `snd_interval` = 12

`spk_alsa.c`'s own struct was cross-checked by compiling it for 32-bit ARM: the
object file reports `sizeof(my_hw) = 0x25c = 604` and offsets
`intervals=260, rmask=512, fifo_size=536`, identical to the header's layout.
(The host's native `sizeof` is 608 only because `reserved[]` aligns to 8 on
64-bit; every offset up to `rmask` is the same.)

### Usage on the device

```
/tmp/spk_alsa probe        # open /dev/snd/pcmC0D0p, read PVERSION
/tmp/spk_alsa tone 3       # 3 s of ~290 Hz, generated internally (no file)
/tmp/spk_alsa play f.pcm   # raw: 16000 Hz, mono, signed 16-bit LE
```

`tone` is the important one: it needs no input file, so it isolates "does the
ALSA path work at all" from "is my PCM file correct".

To make a file for `play`:

```
sox input.wav -c 1 -r 16000 -t raw -e signed -b 16 out.pcm
```

Hardcoded defaults are `RATE 16000`, `CHANNELS 1`, `S16_LE`, period 1024 frames,
4 periods. These were chosen as safe minimums, **not** read from the hardware:
the codec's real supported rates are unknown. If `HW_PARAMS` fails, that is the
first thing to change (try 8000 or 48000, or widen the rate interval).

### Still unverified

Nothing has run on ARM. Specifically unknown:
- whether `/dev/snd/pcmC0D0p` is the right node (a different card index would
  make it `pcmC1D0p`)
- whether the codec accepts 16 kHz mono S16_LE
- whether `WRITEI_FRAMES` exists in this kernel build (there is a plain
  `write()` fallback in the code, but **that fallback is capitalisation-only
  correct if the driver is in a started state** — if `ioctl` fails it may need
  `START` first)

`probe` exists precisely to answer the first question with one command.


## What is verified vs not

Verified statically:
- the ELF has the right interpreter and NEEDED entries, all symbols resolve
- argument shapes and arity of the 8 MPI calls
- the codec is a simple-audio-card on `rv1103b-acodec`

**Not** verified: nothing has run on ARM (no `qemu-arm`, no camera). The
`SetVolume`/`SetMute` call signatures are inferred from ARM calling convention
plus the app's call sites, not from vendor headers.

NOTE (2026-11-29): `spk_alsa play` does **not** work on this board - it blocks
forever opening `/dev/snd/pcmC0D0p`, and even after `mic_udp` was made the single
owner of the codec the DAC never triggers (status stays XRUN, `avail` never drops).
Earlier notes here claiming playback works were based on the usage text that
`argv`-broken builds printed. The vendor app uses Rockchip MPI AO
(`RK_MPI_AO_*`), which is the path to try next.

`mic_udp` builds with `./build_mic.sh` (it had no build script, which is how an
edited source kept shipping an old binary).

## spk_ao: playback through Rockchip MPI (the vendor's path)

`spk_ao.c` (+ `build_ao.sh`) drives `RK_MPI_AO_*` instead of raw ALSA, because the
vendor app never touches ALSA and the ALSA path leaves the DAC silent on this board
while the SAI loopback proves the data is on the wire. It builds as a 6.4 KB dynamic
ARM binary against the device's `librockit.so` + `libc.so.0`, as `spk_bin.c` does.

Status 2026-11-30 - it gets most of the way and then fails at the last call:

```
SYS_Init          -> 0
AO_SetPubAttr     -> 0     (AIO_ATTR_S: 1ch, 16 kHz, S16 mono, 4 frames, 1024 pt)
AO_Enable         -> 0
AO_SetChnAttr     -> 0     (AUDIO_CHN_ATTR_RATE, 16000)
AO_SetVolume      -> 0
AO_SetMute(0)     -> 0
AO_EnableChn      -> -1    <- fails here
```

`AO_SendFrame` is implemented on top of `RK_MPI_MB_CreatePool`/`GetMB`/`Handle2VirAddr`
(the video path's buffer API, which is what `spk_bin.c` was missing), so only the
channel-enable is blocking. The AIO_ATTR_S values and the call order are guesses -
the next step is the same treatment PTZ got: disassemble `baize_eufy` around its
`RK_MPI_AO_*` call sites and copy the real attribute struct and sequence.

Also note: the card-name/channel-count arguments added for the sweep did not reach
the binary (it printed `card="" chnCnt=1` for every variant), so argv handling in
spk_ao still needs checking before those results mean anything.

### spk_ao: what the vendor actually does (recovered 2026-11-30)

From `baize_eufy` 0x20ef80-0x20f994 (all AO calls live in that one function):

- `AIO_ATTR_S` at `sp+16`, memset 0x94, filled as:
  `soundCard.channels = 2`, `soundCard.sampleRate = enSamplerate = <config>`,
  `soundCard.bitWidth = enBitwidth = <bytes>-1` (2 -> AUDIO_BIT_WIDTH_16),
  `enSoundmode = channels-1` (mono 0 / stereo 1),
  `u32EXFlag = 0`, `u32FrmNum = 4`, `u32PtNumPerFrm = 1024`, `u32ChnCnt = 2`.
- **`u8CardName` is the literal `"hw:0,0"`** - built with `snprintf(dst, 63, "%s",
  "hw:0,0")` at 0x20efb8. This is the one that mattered: with any other name
  (empty, "rv1103b-acodec", "rv1103bacodec") `RK_MPI_AO_EnableChn` returns **-1**;
  with `"hw:0,0"` it returns **0**.
- Order: `SetPubAttr -> Enable -> SetVolume -> SetMute -> EnableChn`; the vendor
  **never calls `AO_SetChnAttr`**.
- Each frame: `RK_MPI_SYS_CreateMB(&mb, &MB_EXT_CONFIG_S{.u64Size})`, copy, then
  `AO_SendFrame(dev, chn, &frame, timeout)` and `RK_MPI_SYS_Free(mb)` - not
  `MB_CreatePool`/`GetMB`, which is what spk_bin.c had guessed.

Also: **in this dynamically-linked binary `argc`/`argv` never reach `_start`** (the
loader's stack is not the kernel's); every invocation saw `argc=1` and silently used
defaults, which made an entire afternoon of "attribute sweeps" meaningless. `spk_ao`
now parses `/proc/self/cmdline` instead.

Where it stops: with `"hw:0,0"` + stereo 16 kHz the channel enables, stdin reads
work (2048 bytes/frame), `SYS_CreateMB` is reached - but `/proc/asound/card0/pcm0p`
stays `state: SETUP` and no frame is ever accepted; the process ends without the
per-frame error print, so the next step is to instrument `AO_SendFrame` itself
(and to test whether AO needs the AI device enabled too - the vendor app always has
the microphone open when it plays).
