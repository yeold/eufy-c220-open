# Product Context

Last updated: 2026-11-01

## What the device is
A eufy (Anker) **Indoor Cam C220**, model `T8418N` (confirmed: the binary
contains the literal `Indoor Cam C220` and the build path
`…/env/T8418/rk_sdk_rv1103B/eufy_security/…`). Evidence:

- `/home/app/baize_eufy` links `libeufysdk.so`, `libzxavatar.so`, `libsmartIr.so`
- Cloud hosts: `security-app{,-eu,-ci,-qa}.eufylife.com`,
  `security-app-cn-qa.anker-in.com`, `webrtc-signal-eu.eufylife.com`
- Sensor models in `/home/ko`: `os03b10`, `sc3338` (two camera variants)
- `app/t8418n_sn` - serial-number utility; confirms the T8418N model.
- `config/embdb_eufy.ini` has `is_batt=1` -> battery variant
- `home/version`: `main=2.2.1.3`
- PTZ: `ko/motor_drv.ko` + `config/tl_motor.json` (H 0-352 deg, V 0-75 deg,
  11377 steps/deg, 8 GPIOs)

## How it is meant to work
1. U-Boot `boot_fit` loads a FIT image from the `boot` MTD partition.
2. Kernel 5.10 mounts SquashFS `rootfs` (read-only) as `/`.
3. `/home` (mutable SquashFS, 6.5 MB) holds apps, kernel modules, configs.
4. `script/app.sh` runs first at boot: loads kernel modules, pokes SoC
   registers via `io -4`, brings up WiFi (atbm6012b), then launches
   `appfs/appfs.sh`.
5. `appfs.sh` starts `system_call_daemon`, `baize_eufy` (main), `log_eufy`,
   `guard.sh` (a 300 s watchdog loop), `resource_scheduler`.
6. Video: 2304x1296 @ 15 fps, H.264, ~1-2 Mbps. On-device AI
   (`librockiva`, `rknpu.ko`, `motion_tracker_rv1103b.dat`) + audio event
   detection (`rkaudio_model_sed_bcd.rknn`).
7. Connectivity: Webrtc signal channels plus a P2P stack
   ("PPP"/cs2p2p protocol family strings) for app live view.

## User-facing constraints that shape the design
- Low RAM: `guard.sh` runs every 300 s and kills any of `baize_eufy ai_eufy
  record_eufy embdb_eufy push_muxer_baize webrtc_client resource_scheduler`
  whose PSS exceeds 8192 KB. It logs a second `baize_eufy` but does **not**
  respawn anything, so a killed process stays dead until reboot.
- Battery: `is_batt=1`, low-power wake paths exist
  (`chn[%d] WakeUpData not found`).
- Field update via microSD (`/mnt/sdcard/update`) or cloud OTA. Both paths have
  a weak or absent authenticity anchor; see `systemPatterns.md`.
- **No RTSP, no ONVIF, no local HTTP setup API.** Video reaches clients only
  over the cloud P2P path (ThroughTek Kalay `cs2p2p`, statically linked into
  `baize_eufy`). App-free access therefore means UART, the SD-card hooks, or
  replacing the app — but verified boot is hash-only, so `home` is rebuildable.
  See `app-free-control.md`.
- Confirmed model: the binary contains the literal `Indoor Cam C220` and the
  build path `env/T8418/`, so `T8418N` is the model designator (this closes the
  earlier "presumed" question).

## UX goals (inferred, not stated by vendor)
- Zero-touch pairing (QR / BLE) - logs show `BIND_MmcPubQrcodeState`.
- Fast live-view start over P2P.
- Local storage on SD card; recordings are `.zxvideo` with JPEG thumbs.
