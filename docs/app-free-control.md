# App-free control plan (C220 / T8418N)

Last updated: 2026-11-28

Goal: stream video and drive the speaker + PTZ on the eufy Indoor Cam C220
without the mobile app. Everything here is derived from the image
(`sha256 ceb9bb14…`) and marked with how it was established.

## What the device actually is (confirmed)
`strings app/baize_eufy` contains the literal `Indoor Cam C220`, and the build
path carries `env/T8418/`. Model is `T8418`/`T8418N`. PTZ is real: the image
ships `ko/motor_drv.ko` plus `config/tl_motor.json` with two axes
(horizontal 0-352 deg, vertical 0-75 deg, 11377 steps/deg).

## Capability matrix — and why there is no RTSP shortcut

| Path | Verdict | Evidence |
|---|---|---|
| RTSP / ONVIF server | **does not exist** | `rtsp=0` in every library; the only RTSP strings are llhttp's parser error table and the `rtsp://%s/live%d` URL the camera *consumes* for its NAS feature |
| Local HTTP setup API | **does not exist** | no listen-side setup endpoints; `/hub/get_bind_qrcode` etc. are cloud RPC paths |
| HomeKit direct | **absent here** | `VideoMgr_StartHomeKitLive` exists but HAP/mDNS pairing is not in this build |
| UART console local shell | **yes, privileged** | kernel cmdline `console=ttyFIQ0` on `serial@20540000`; `/etc/inittab` has `::respawn:-/bin/sh` **active** and the serial getty commented out; root password is `rockchip` |
| SD-card factory hook | **yes, unauthenticated** | `factory_config.sh` runs if `/mnt/sdcard/Factory/.ats_flag` exists, with no signature check |
| SD-card code drop | **yes, unauthenticated** | `app.sh` runs `/mnt/sdcard/iq.sh` as root, with no signature check |
| Cloud P2P (the app's path) | works, but needs an account | `cs2p2p` (ThroughTek Kalay) is **statically linked** into `baize_eufy`, with `p2p_license`/`push_license`/`ndt_license` embedded |

So video is available in exactly three ways: the cloud P2P path, UART +
`baize_eufy`'s own functions, or replacing/reconfiguring the app. There is no
"just point VLC at it" option on stock firmware.

## The reframe: verified boot is hash-only, so `home` is replaceable

This is the key that makes app-free control tractable, and it was established in
session one and re-confirmed: no FIT carries signature bytes (max property
length 32-51 bytes vs 256 for an RSA-2048 signature), U-Boot has no RSA code
(`pkcs`/`libtomcrypt`/`mbedtls` = 0 occurrences in the decompressed payload),
and only the `hash` nodes are checked. Consequences:

- You can rebuild `home` (mtd8) and the hashes will still verify because you
  recompute them; nothing else validates it.
- `rootfs` is SquashFS on NOR, so it cannot be edited in place — but it does not
  need to be. `app.sh` (in `home/script/`) already boots `/home/appfs/appfs.sh`
  and `/mnt/sdcard/iq.sh` as root, so `home` is the only partition that must
  change.

**Size constraint, measured:** `home` is 6656 KiB and the current SquashFS uses
6633 KiB — **23 KiB headroom**. There is no room to "add" anything as-is. Space
must be freed, and there are clean sources: `app/ai_eufy`,
`app/record_eufy`, `app/embdb_eufy`, `tools/push_muxer_baize` and
`tools/webrtc_client` are **never started** (every launch line for them in
`appfs/appfs.sh` is commented out).

**Actual repack measured 2026-11-01** (`mksquashfs -comp xz -b 131072`):

| image | bytes_used | headroom |
|---|---|---|
| original | 6 792 026 (6633 KiB) | **23.2 KiB** |
| plain repack (no changes) | 6 792 427 | 22.8 KiB |
| repack minus those 5 apps | 5 103 089 (4983 KiB) | **1672 KiB (1.6 MB)** |

So the earlier "~3.9 MB freed" estimate was wrong — it counted the apps' raw
file sizes, but they were already xz-compressed. **The real gain is ~1.6 MB.**
That is still plenty for a small helper, and the plain repack is faithful to
within 401 bytes, so repacking itself is safe.

Repack rules that matter (verified by round-trip):
- match the original header: SquashFS **4.0**, `-comp xz`, `-b 131072`, and
  note the original has `flags=0x00c0` (duplicate-check + NFS export) with
  xattrs on — a modern `mksquashfs` default run reproduced that exactly.
- the original uid/gid is **1000/1000** throughout; extract and repack as a
  regular user so ids are preserved (root would write 0/0).
- round-trip verified: `unsquashfs` of the repack is byte-identical content to
  the original tree (`diff -rq` clean, 115 files).

Do not repack `home` with SquashFS **4.0 with xattrs forcibly disabled** or with
a different compressor/block size — the kernel mounts only what it was
configured for, and a mismatch fails at mount, not at build.

## PTZ: `motor_drv.ko` has a clean ioctl interface

`/dev/motor` is opened by `baize_eufy`; the shipped error strings name the
commands: `MOTOR_DRV_CMD_INIT`, `_GO`, `_STOP`, `_GET_STATUS`,
`_POSITION_GET`, `_GET_VERSION`, plus
`NR_MOTOR_DRV_CMD_GET_RUNING_REMAIN_TIME`.

Command encoding, read out of `motor_ioctl` in the module (not guessed):

- `motor_ioctl` first masks `(cmd >> 8) & 0xff` and rejects anything that is not
  **`0x6d`** ('m') — that is the ioctl *type*.
- It then switches on the low byte (`cmd & 0xff`) as the subcommand, with cases
  for `1, 2, 4, 6, 8` and `99`. So the ioctl numbers are `0x6d01` … `0x6d63`.
- Subcommand 1 does a `_copy_from_user` of **0x5c = 92 bytes** and then calls
  `motor_gpio_init` on 8 GPIOs — i.e. it is **INIT**, taking the motor config
  (matching the 8 GPIO numbers in `tl_motor.json`: 72-75 and 68-71).
- Subcommand 2 does `_copy_to_user` — **POSITION_GET**.
- Subcommand 8 (`0x6d08`) reads two ints from userspace and computes the
  remaining time for both axes — **GET_RUNNING_REMAIN_TIME**.
- Subcommand 2/4/6 also touch the timer and `motor_disable/enable` — GO/STOP.

**Honest caveat:** the exact struct layout of the GO payload could not be
recovered from the `.ko`, because its literal pools are relocation slots that
are only fixed up at load time (resolving them in the file yields indexes, not
addresses). It must be read either from `baize_eufy`'s `MOTOR_DRV_CMD_GO`
caller or by live experimentation on an unlocked device.

**Fallback with no reverse engineering:** the motors are plain GPIO steppers,
and `tl_motor.json` names them (`gpioBlack/Yellow/Brown/Blue` = 68-75). If the
kernel exposes `/sys/class/gpio` (gpiolib is present; `gpiochip` appears 47×),
you can step them from a shell loop with `echo N > /sys/class/gpio/export` and
`/sys/class/gpio/gpioN/value`. Crude, but it needs no compiler and no ioctl
struct.

## Speaker: needs RK MPI, not a shell tool

There is **no** `aplay`/`tinyplay`/`amixer` and no ALSA library anywhere in the
rootfs. The device has `snd_pcm`/`snd_soc` (the RV1103B `acodec@20e20000`,
`rockchip,rv1103b-codec`), but the vendor drives it through **Rockchip MPI**
(`librockit.so`, `/dev/mpi`):

- `RK_MPI_AO_SetVolume`, `RK_MPI_AO_SetMute`, `RK_MPI_AI_SetVolume`,
  `RK_MPI_AI_SetMute` are all exported.
- Talkback and playback live in `baize_eufy`:
  `AudioMgr_SwitchTalkback`, `AudioMgr_RecvTalkbackData`,
  `_audio_mgr_push_spk_play_task`, `P2P_CmdStartSpk`, `P2P_CmdSetSpkMute`,
  `P2P_CmdPlayLullaby`, `P2P_CmdSetRingToneVolume`.

So a bare "play this wav" from shell is not available. Reaching the speaker
means either driving MPI from a small helper or posting the right command into
`baize_eufy`'s existing audio manager.

## Recommended route, in order

0. **Dump and verify the flash first** (`hardware.md`). Either maskrom +
   `rkdeveloptool rl`, or an in-circuit clip with the SoC held in reset. Verify
   `sha256(fw[0:0x1000000]) = 178694425edbc9f1…f45092`. This makes everything
   below reversible.
   *Optional*: the SD update path in `tools/sdupdate/` needs no opening at all,
   but a dump is still the only way back from a bad partition.
1. **Open the UART (TXD/RXD/GND on `serial@20540000`, 115200 8N1) — as a boot
   monitor, not a shell.** Verified on hardware 2026-11-28: you get the full
   U-Boot log, then silence, because the stock kernel has no console driver
   (`uart.md`). It still tells you *whether* the device boots and *which* stage
   failed, which is most of the debugging value.
   For an actual root shell, use the unauthenticated boot hooks instead — the
   SD-card `iq.sh` (`app.sh:101`, root, unsigned, every boot) optionally
   enabling busybox `telnetd`. The `/etc/inittab` `::respawn:-/bin/sh` entry and
   the fallback password `root`/`rockchip` only matter once a console exists
   (e.g. after flashing, or in recovery, whose kernel *does* have the driver).
2. **Establish network access you control.** Boot logs show the camera
   associating to a WPA2 network, so with the console you can confirm `wlan0` is
   up, reach the box over the LAN, and start a shell listener for comfort.
3. **Prove PTZ and speaker with the existing daemon first.** Before modifying
   anything, drive PTZ through `system_call_daemon` / `baize_eufy`'s own paths
   (it is already listening on a `/tmp/dbus-*` socket and will `system()` /
   `popen()` commands), or experiment against `/dev/motor` directly.
4. **Build the first `home` image only after that works:** keep
   `baize_eufy` (it owns the encoder and the audio manager), drop
   `ai_eufy`/`record_eufy`/`embdb_eufy`/`push_muxer_baize`/`webrtc_client`,
   add a small init hook in `appfs.sh`. Measured headroom after dropping those:
   **1.6 MB** (not 3.9 MB — the raw sizes were already xz-compressed).
5. **For real RTSP, plan on replacing `baize_eufy`** (or interposing on it) —
   the encoder is `librockit`/MPI, video nodes `/dev/video0-3` + `/dev/mpi`, so
   a minimal H.264 sender is feasible, but this is the largest remaining piece
   of work and is not a configuration change.

## Watchdog / behaviour traps

- `appfs/guard.sh` loops every **300 s** and kills any of
  `baize_eufy ai_eufy record_eufy embdb_eufy push_muxer_baize webrtc_client
  resource_scheduler` whose **PSS exceeds 8192 KB** (`MONITOR_DB_LIMIT`). It
  logs "two baize_eufy running" but **does not respawn** anything, so killing
  `baize_eufy` stays killed until reboot. Any replacement you add must stay
  under 8 MB PSS or be named something else.
- `app.sh` runs the SD update path **before** `appfs.sh`, and it `reboot`s on
  success. So a card that still contains an `update/` directory will reflash
  and reboot on every boot — remove it after flashing.
- `iq.sh` and `factory_config.sh` are copied to `/tmp` and executed last, so
  they are the last word at boot — the natural place for a first test hook.

## Legal/ethical note

`decision 0001` still applies unchanged: this is analysis for a device the user
owns. Do not use the recovered cloud token or AWS key id, and do not contact
eufy endpoints.

## Open questions

- Exact `MOTOR_DRV_CMD_GO` struct layout (read from `baize_eufy`, or on device).
- Whether the UART pads are populated on the retail C220 PCB (very likely, but
  unverified — nothing here proves the connector exists).
- Whether `baize_eufy` will run correctly if the SD card is absent (it expects
  `/mnt/sdcard` paths in several places).
- Whether the four unused apps can be deleted without `baize_eufy` complaining
  at startup.
- Whether an OTP `secure_boot` bit is burned (decides if maskrom recovery will
  accept a stock `idblock`). Hardware facts are in `hardware.md`.
