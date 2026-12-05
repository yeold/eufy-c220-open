# eufy-c220-open

App-free control of the **eufy Indoor Cam C220 (T8418N)** — a Rockchip RV1103B
camera whose stock firmware only speaks to the eufy app and cloud. Everything
here was derived from static analysis of a firmware image the author owns: no
vendor credentials are used, no eufy/Anker endpoints are contacted, and the
vendor app is not involved at any point.

The camera boots from its SD card into our own stack: an H.264/RTSP server with a
web UI, a two-way audio path, PTZ, MQTT discovery for Home Assistant, and
recording you can browse in the browser.

**Status: working on real hardware.** Each tool's README states separately what
is verified on the bench and what is not; the honesty section at the bottom
matters more than the feature list.

## What it does

| capability | how |
|---|---|
| Boot takeover | `iq.sh` on the SD card is executed as root by the stock `app.sh`; it starts `stack.sh`, which supervises everything and survives cold power cycles |
| Video | `vid_probe` drives the Rockchip VENC and streams MPEG-TS to `c220rtsp`, which repackages to RTSP (`rtsp://<camera>:8554/cam0`) and WebRTC |
| Web UI | `http://<camera>:8080/` live view, audio, talk-back, PTZ, night mode, snapshots; `/recordings` is its own page for the clips |
| Night vision | IR-cut filter and IR LEDs on plain GPIOs. Automatic day/night: day→night from the day-mode luma, night→day only from a probe taken with the LEDs **off**, so the camera cannot chase its own light |
| Talk-back | `mic_udp` plays G.711 through the codec while the uplink is muted (half-duplex); the HA component posts WAV and the camera resamples |
| Microphone | 8 kHz mu-law uplink straight into the RTSP/WebRTC audio track |
| PTZ | `ptz_bin` drives `/dev/motor` ioctls directly — pan/tilt, plus homing and parking at a remembered position on startup |
| Home Assistant | MQTT discovery (`ha.go`/`mqtt.go`) exports PTZ, day/night, recording, volumes and health; `tools/ha/` adds the `c220_talk` media player |
| Recording | 32 MB Annex-B segments on the SD card, rotated and pruned by count, listed on their own page with play (muxed to MP4 on demand), download, delete and the free space left on the card |
| WiFi | `/mnt/sdcard/wifi.conf`, applied at boot with rollback if it fails to associate |
| Firmware updates | `tools/sdupdate/` builds an SD-card update the stock updater accepts — no case opening, no UART, no USB |

Nothing is written to the camera's flash. The SD card *is* the installation:
pull it (or delete `iq.sh`) and the next boot is stock again, with the vendor app
and its cloud account exactly as they were.

Three of the binaries are freestanding: `ptz_bin` (3 KB), `spk_alsa` (4 KB) and
`mic_udp` (8 KB) are built with `-nostdlib` and issue raw `svc 0` syscalls,
because the camera is uClibc while the build host is glibc, and shipping a
uClibc sysroot is not worth it.

## What you need

Hardware: the camera, its SD card and a card reader. The card must be **FAT32**
and at least 8 GB if you want room for recordings; the card the camera came with
is already right.

Build host: Linux x86-64, or WSL. `make-card.sh` installs nothing and assumes no
distribution: it looks for the tools below and stops with a list of what is
missing. Install them however your system does that.

| tool | used for | usually packaged as |
|---|---|---|
| gcc for **armv7 hard float** | every C tool (`ptz_bin`, `mic_udp`, `ctl_probe`, `spk_alsa`, `vid_probe`) | `arm-linux-gnueabihf-gcc`, `cross-arm-gcc13` / `arm-suse-linux-gnueabi-gcc` |
| Go 1.22 or newer | `c220rtsp` (`GOOS=linux GOARCH=arm GOARM=7`, no cgo) | `go`, `golang` |
| Python 3.9 or newer | SD-card staging checks | `python3` |
| util-linux `findmnt` | proving the target really is a mounted vfat card | `util-linux` |
| `file` | checking that what was built is an ARM EABI5 binary | `file` |
| coreutils `md5sum` | the checksums printed after staging | `coreutils` |
| POSIX `sh`, `cp`, `sed`, `grep`, `ls`, `tar` | everywhere | base system |

The compiler has to target ARMv7 **hard float**: `make-card.sh` compiles a
one-line probe with `-march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16`
and rejects a compiler that cannot. Distributions name the same compiler
differently, so it tries `arm-linux-gnueabihf-gcc`, then
`arm-suse-linux-gnueabi-gcc`, then `${CROSS_COMPILE}gcc`; anything else has to
be named explicitly:

```sh
CC=/opt/arm/bin/arm-none-linux-gnueabihf-gcc ./make-card.sh /run/media/$USER/CARD
```

You do **not** need the vendor firmware to build this. The tools that talk to
Rockchip's own libraries (`vid_probe`, and the optional MPI probes) are linked
against generated stubs when no extracted firmware is present; see
[the note in tools/video/README.md](tools/video/README.md).

## Turnkey: from a fresh clone to a running camera

### 1. Get the code and put the card in

```sh
git clone https://github.com/example/eufy-c220-open.git
cd eufy-c220-open
lsblk -o NAME,SIZE,FSTYPE,MOUNTPOINT     # find the card and its mountpoint
```

A card that has been in the camera already has the right single FAT32 partition;
it mounts by itself. If you are using a fresh card, create one FAT32 partition
and format it (`mkfs.vfat -F 32 /dev/sdX1`) — this project never formats
anything for you.

### 2. Build everything and stage the card, in one command

```sh
./make-card.sh /run/media/$USER/CARD
```

That builds `ptz_bin`, `mic_udp`, `ctl_probe`, `spk_alsa`, `vid_probe` and
`c220rtsp`, stages them plus the boot hook onto the card, and prints the md5 of
every file it wrote. Useful variations:

```sh
./make-card.sh --wifi MyNetwork /run/media/$USER/CARD   # also write wifi.conf
./make-card.sh --mqtt 192.168.1.30 /run/media/$USER/CARD  # MQTT/HA config
./make-card.sh --no-build /run/media/$USER/CARD         # tools already built
./make-card.sh --console-only /run/media/$USER/CARD     # shell hook only
```

It refuses to write anywhere that is not a mounted, writable vfat filesystem, and
it refuses to make a card while a required binary is missing — a card that boots
without video is a 40-second wait followed by a confusing debug session.

The first build downloads Go modules, so it needs network once. After that it
works offline.

### 3. Boot the camera with the card in it

Eject, put the card back, plug the camera in. On the next boot the stock
`app.sh` runs `/mnt/sdcard/iq.sh` as root; that starts `stack.sh`, which kills
the vendor app and its supervisors and brings up video, audio and the web UI.
Give it **about 40 seconds**: the vendor app has to finish its own start-up
sleeps before the hook runs.

### 4. Find it on the network

The camera takes a DHCP address — check your router's client list, or:

```sh
ip neigh | grep -i -E 'eufy|90:bf'      # the C220's MAC starts 90:bf:d9
nmap -sn 192.168.1.0/24                  # if you have nmap
```

### 5. Open it

| what | where |
|---|---|
| live view, PTZ, snapshots, talk-back, night mode | `http://<camera>:8080/` |
| recordings (play, download, delete, free space) | `http://<camera>:8080/recordings` |
| still image | `http://<camera>:8080/snapshot.jpg` |
| RTSP | `rtsp://<camera>:8554/cam0` |
| status JSON | `http://<camera>:8080/api/status` |
| root shell (while `iq.sh` is on the card) | `telnet <camera>` (port 23, no password) |

RTSP works in VLC, `ffplay`, Home Assistant, Frigate, go2rtc and anything else
that speaks plain RTSP; the audio track is G.711.

### 6. Aim it, then tell it where "home" is

Move the camera with the PTZ pad, then:

```sh
curl 'http://<camera>:8080/api/ptz?cmd=savepark'
```

The position is stored in `/mnt/sdcard/ptz.park` and the camera returns to it
after every power cut instead of parking at mid travel. Without that call it
still homes, then parks in the middle of its travel range.

The default assumes the camera is mounted **upside down**, which is how it sits
on its own base on a shelf (`ROT=1` in `stack.sh`: the picture is rotated 180°
and the PTZ axes inverted). Mounted upright, set `ROT=0` at the top of
`/mnt/sdcard/stack.sh` and reboot — the picture and the controls are switched by
that one variable on purpose.

## Joining your WiFi

The camera's own network config belongs to the vendor app, so ours is a file on
the card. Either pass `--wifi` to `make-card.sh`, or write it now:

```sh
# /mnt/sdcard/wifi.conf
country=SE
ssid=MyNetwork
psk=secret-phrase
# hidden=1                    access point does not broadcast
# static=192.168.1.50/24      otherwise DHCP
# gateway=192.168.1.1
# dns=192.168.1.1
```

A `wpa_supplicant.conf` on the card is used instead when present (Raspberry Pi
syntax, copied from a Pi works as-is), which is the way to use WPA3-SAE or
enterprise settings. `stack.sh` applies the file on every boot, once the vendor
app is dead so nothing fights over `wlan0`.

A wrong passphrase costs ~45 seconds, not a screwdriver: `wifi.sh` keeps the last
working configuration in `wifi.last-good` and rolls back if the new one has not
associated after 30 s. The card also stops being reachable when it fails — pull
it, fix the file, boot again.

## Optional hardening and integrations

- **Password for the web UI and the API** — create `/mnt/sdcard/auth.token`
  containing a password; the UI then wants HTTP basic auth (user `cam`).
  Recording, talk-back, snapshot and the WebRTC offer are all behind it.
- **Home Assistant** — put an `mqtt.json` on the card (copy
  `tools/console-card/mqtt.json.example`, or use `make-card.sh --mqtt HOST`).
  The camera then publishes its own discovery topics; add the camera entity once
  in HA as a Generic camera (`rtsp://<cam>:8554/cam0` +
  `http://<cam>:8080/snapshot.jpg`) and everything else appears by itself. The
  `c220_talk` media player is in `tools/ha/`.
- **Recording** — off by default. Turn it on from the web UI; clips land in
  `/mnt/sdcard/rec`, 32 MB each, pruned by count, and the recordings page shows
  how much room is left on the card.

## Updating a camera that is already running

Push the new binary and restart the stack without rebooting:

```sh
# on the build host: serve the file the camera can fetch
sudo ./tools/console-card/tftp_serve.py ./tools/rtsp
# on the camera, over telnet
cd /mnt/sdcard/bin && tftp -g -r c220rtsp -l /tmp/c220rtsp 192.168.1.10
md5sum /tmp/c220rtsp          # must match the build host, or the transfer lied
cp /tmp/c220rtsp /mnt/sdcard/bin/ && sync
nohup sh /mnt/sdcard/bin/restack.sh </dev/null >/dev/null 2>&1 &
```

`restack.sh` stops the supervisor and every process of ours, then starts the
stack again; `stack.log`, `vid.log`, `rtsp.log`, `mic.log` and `play.log` on the
card say what happened. Do not run `stack.sh` by hand while the stack is
running — it would start a second producer, which fails with no CMA left.

## Troubleshooting

| symptom | look at |
|---|---|
| nothing on port 8080 after ~60 s | newest `results-*.txt` on the card: it records the mount, the partitions and whether `stack.sh` was launched, whether or not the stack came up |
| the card is not written / "not vfat" | the partition has to be FAT32; `lsblk -f` shows what it really is |
| video but no sound, or the mic is dead | `mic.log` and `play.log`; the codec consumes twice the `hw_params` rate, so the rates in `stack.sh` are load-bearing (`PB_RATE=8000`, `TALK_RATE=16000`) |
| stream stops after ~35 s and the camera reboots | `vid_probe` died; it is the only feeder of `/dev/watchdog` and the watchdog is *nowayout* on this SoC. `vid.log` has the last words |
| PTZ moves the wrong way | `ROT` in `stack.sh` disagrees with how the camera is mounted |
| WiFi does not come back | `wifi.log`, then pull the card — `wifi.last-good` is the last configuration that associated |
| it will not boot at all | remove the card: the stock firmware boots as if none of this existed. If it also fails without the card, the problem is not ours |

Do not put an `update/` directory on the card while debugging: that is the
firmware-update path, and `tools/sdupdate/` is the only thing that should ever
write one.

## How the takeover works, in one paragraph

The stock firmware's `/home/.../app.sh` executes `/mnt/sdcard/iq.sh` as root on
every boot with no signature check — that is the entry point this project uses.
`iq.sh` starts `telnetd` (so you have a way in when something goes wrong) and
launches `stack.sh`, which kills the vendor app and its supervisors to free the
CMA the encoder needs, keeps `/dev/watchdog` fed from the video producer, sets
day mode, then brings up the producer, the two audio processes and `c220rtsp`,
and supervises all four for the life of the boot. The details and the
order-of-operations traps are in
[`tools/console-card/README.md`](tools/console-card/README.md).

## What ends up on the card

```
iq.sh                    boot hook run by the stock app.sh
stack.sh                 brings up and supervises our stack
wifi.conf                optional: join this network on boot
wpa_supplicant.conf      optional: same, Raspberry Pi syntax (wins over wifi.conf)
mqtt.json                optional: MQTT / Home Assistant discovery
auth.token               optional: password for the web UI and API
daynight                 auto | day | night  (written by the web UI)
ptz.park                 remembered PTZ position, written by /api/ptz?cmd=savepark
bin/vid_probe            producer: AIQ + V4L2 + VENC  -> MPEG-TS on :5000
bin/c220rtsp             RTSP :8554, HTTP :8080, recordings, MQTT
bin/mic_udp              capture and playback for the audio path
bin/ptz_bin, bin/*.sh    PTZ ioctls, restack, wifi helpers
rec/                     recordings, 32 MB segments (only if enabled)
```

## Layout

```
make-card.sh              build everything and stage a card (start here)
docs/                     analysis notes: flash map, boot chain, UART, findings
guides/                   ordered runbook for UART, flashing and testing
tools/
  console-card/           SD-card staging, boot hook, tftp helpers, wifi from SD
  rtsp/                   c220rtsp: RTSP + WebRTC + web UI + recording + MQTT
  video/                  vid_probe (VENC producer), probe tools, bench scripts
  audio/                  mic_udp, spk_alsa, ctl_probe, spk_bin
  ptz/                    ptz_bin, protocol notes, verifier
  ha/                     c220_talk custom component (media player + PTT card)
  sdupdate/               SD-card firmware update builder + offline simulator
  psu/                    bench PSU control (Odroid Smart Power)
  release/                packaging script and the documents in this root
```

## Verification without hardware

```sh
python3 tools/ptz/verify_protocol.py            # ioctl numbers + struct layout
python3 tools/audio/verify_alsa_constants.py    # ALSA constants vs the kernel headers
./tools/video/test_dn_logic.sh                  # day/night rule, replayed scenes
(cd tools/rtsp && go test ./...)                # segment names, delete guards, muxer
(cd tools/rtsp && PREVIEW=1 go test -run TestPreview ./...)   # both pages, stubbed API
./tools/sdupdate/simulate_write_to_flash.sh /path/to/sd
```

## Status / honesty

The findings were derived statically from the firmware image, the vendor
binaries and the kernel modules, and are now backed by a running stack on the
bench. What is *not* solid:

- PTZ homing drives each axis into a mechanical stop and relies on a fixed dwell,
  because the driver never reports the stall. It is measured, not guaranteed.
- Native-resolution (2304x1296) stills exist in the producer but are not wired to
  the web API: they need ~19 MB of the 19.4 MB CMA pool and the producer has to
  stop for ~20 s.
- ARM binaries are never run on the build host (no `qemu-arm` here), so every
  tool is meant to be pushed by TFTP and md5-checked at both ends.
- Building `vid_probe` without the vendor firmware links against generated stubs.
  The result has the same dynamic dependencies and the same import table as the
  binary linked against the real libraries, and it was exercised on the camera,
  but no link can check the vendor ABI for you: if a Rockchip signature changes,
  the stub build will not notice until the camera runs it.
- Recordings are video only (the uplink is G.711, which MP4 cannot carry), and a
  few access units per clip fail to decode — that is on the capture side, not the
  MP4 conversion.
- The night-vision rule is replayed in `test_dn_logic.sh` and exercised on the
  camera in daylight (a forced night returns to day through the probe). A whole
  night at real low light is the one thing a bench cannot fake, so the probe
  thresholds are still a measured guess rather than a filed observation.

## Legal and safety

This is interoperability work on a device the author owns: analysis of firmware
shipped to every owner of the product, in order to run that device without the
vendor's cloud. It contains **no vendor code or firmware images**, and no
credentials — see [`SECURITY.md`](SECURITY.md) for what was redacted and for the
vulnerabilities found in the shipped image.

The card starts a root telnet daemon with no password on port 23. That is what
makes recovery possible, and it is a real exposure: delete `iq.sh` from the card
once you are done debugging if the camera is somewhere you do not fully trust, or
keep the network it is on isolated.

Do not use anything here to access a device or account you do not own. A crash,
a wedge or a bricked camera is your own; the guide's recovery ladder is the only
thing standing between you and a UART session on a dead board.

## License

MIT — see [`LICENSE`](LICENSE).
