# Video work — plan and evidence

Last updated: 2026-11-01
Branch: `video`

Goal: get a video stream off the eufy C220 without the mobile app. This document
is the starting evidence base, so the branch does not begin from a blank page.

## Where the pixels are

Everything needed to capture and encode is exported by `librockit.so`. The
vendor binary drives them through Rockchip MPI; we can call the same functions
using the dynamic-linking recipe already proven in `tools/audio/build.sh`.

### Capture / encode pipeline (exported symbols, verified present)

```
RK_MPI_SYS_Init                RK_MPI_SYS_Exit
RK_MPI_MB_*                    media buffers (CreatePool, GetMB, Handle2VirAddr,
                               Handle2Fd, ReleaseMB, GetSize, GetOffset …)
RK_MPI_VI_SetDevAttr           RK_MPI_VI_SetChnAttr / GetChnAttr
RK_MPI_VI_EnableChn            RK_MPI_VI_DisableChn
RK_MPI_VENC_CreateChn          RK_MPI_VENC_DestroyChn
RK_MPI_VENC_SetChnAttr
RK_MPI_VENC_StartRecvFrame     RK_MPI_VENC_StopRecvFrame
RK_MPI_VENC_SendFrame
RK_MPI_VENC_GetStream          RK_MPI_VENC_ReleaseStream
```

408 `RK_MPI_*` symbols are exported in total, so the surface is large but the
path is the standard Rockchip VI → VENC → GetStream loop.

### Device nodes

`librockit.so` references:

```
/dev/video0 /dev/video1 /dev/video2 /dev/video3
/dev/mpi     /dev/media        /dev/char
```

Older RK MPI releases talk to the kernel through `RK_MPI_SYS_Init` without
touching `/dev/mpi` directly, so the MPIs may be enough on their own. That is the
first thing to determine on hardware.

### Known encoder settings (from the app, not guessed)

- 2304x1296 @ 15 fps, H.264, ~1-2 Mbps (recorded in `memory-bank/productContext.md`)
- `librkaiq.so` (ISP tuning), `librockchip_mpp.so` (MPP), `rga3.ko` (2D accel),
  `mpp_vcodec.ko` (encoder kernel side)

## The biggest find: the camera already ships a WebRTC stack

`/home/tools/webrtc_client` (752 KB) is a complete WebRTC implementation. Strings
confirm ICE, DTLS-SRTP and SDP handling:

```
webrtc_event_gather_local_sdp
WEBRTC:ice-gathering-done
WEBRTC:ice-connected            "hole-punching process was successful"
WEBRTC:ice-failed
WEBRTC:ice-dtls-handshake-done
mbedtls_ssl_conf_dtls_srtp_protection_profiles
mbedtls_ssl_get_dtls_srtp_negotiation_result
```

This matters: **`appfs.sh` has its launch line commented out**, so the binary is
shipped but idle. Options it opens up, in increasing effort:

1. **Drive the shipped `webrtc_client`** — it already knows how to take encoded
   frames and put them on a peer connection. If its CLI/config can be made to
   point at a local signalling endpoint we control, the whole encoder problem is
   avoided.
2. **Reuse only its libraries** — `libmbedtls`/`libmbedx509` are the only things
   in the image that link DTLS-SRTP, and they are already extracted.
3. **Ignore it** and write a plain RTP/RTSP sender from `RK_MPI_VENC_GetStream`.

Option 1 is worth investigating first: it is the only path that reuses shipped,
working, hardware-tuned code.

## Transport options, realistically ranked

| approach | effort | notes |
|---|---|---|
| Run `webrtc_client`, point it at local signalling | ? | needs its config/CLI understood; reuses everything |
| H.264 over RTP → `ffplay`/VLC | medium | needs SPS/PPS extraction and packetisation (RFC 6184) |
| Raw H.264 Annex-B file (`VENC_GetStream` → file) | **lowest** | no networking; proves capture+encode works |
| RTSP server on device | high | no RTSP exists today; would be new code |
| MPEG-TS over UDP | medium | simple, VLC-friendly, no RTSP handshake |

**Recommended order**: prove `VENC_GetStream` → file first. That validates
capture, encoder config and buffer handling with no network variables at all.
Only then add a transport.

## Practical constraints

- **`guard.sh` kills any process over 8 MB PSS** every 300 s, and does not
  respawn. A streamer must stay under that or be named something it does not
  watch (`baize_eufy ai_eufy record_eufy embdb_eufy push_muxer_baize
  webrtc_client resource_scheduler` are the watched names — so **do not name the
  binary `webrtc_client`**).
- `baize_eufy` owns the encoder channels while running. Expect contention; test
  with it stopped, or use a separate VENC channel number.
- `home` (mtd8) has ~1.6 MB headroom after dropping the five disabled apps, and
  the SD-card update path in `tools/sdupdate/` is already verified. A streamer
  of a few hundred KB fits comfortably.
- No `qemu-arm` on the host, so **none of this can be tested here**. Every step
  needs the device.

## Open questions

- Can `webrtc_client` be driven without the eufy cloud signalling server? What
  are its CLI arguments and config file?
- Which `/dev/videoN` is the ISP main path, and does VI need `rkaiq` running
  first (3A / tuning)?
- Does `RK_MPI_SYS_Init` work standalone, or does it require `baize_eufy`'s
  earlier initialisation (MPP service, CMA pool)?
- What VENC channel numbers are free while `baize_eufy` runs?
- Does the platform have a hardware H.264 encoder available to a second process,
  or is it exclusive?

## First tasks on this branch

1. Read `webrtc_client`'s CLI/config (strings, `getopt` usage) to judge option 1.
2. Recover the `RK_MPI_VI_*` / `RK_MPI_VENC_*` argument shapes from
   `baize_eufy` call sites, same method used for the motor ioctls and AO calls.
3. Build a minimal `vid_dump` that inits MPI, creates one VENC channel at a low
   resolution, grabs N frames and writes Annex-B to a file.
4. Only after that works: pick a transport.
