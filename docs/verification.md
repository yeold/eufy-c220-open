# Verifying functionality after flashing

Last updated: 2026-11-01

How to confirm a flash actually worked, using **no UART and no case opening** —
and the one failure mode that cannot be recovered that way.

## Read this first: the recovery limitation

This is the most important thing on the page, and it is worse than I implied in
`app-free-control.md`.

`RkLunch.sh` runs the app like this:

```sh
cd /home/script && sh app.sh && cd -
```

and the **recovery ramdisk's** `RkLunch.sh` does the same thing:

```sh
mount -t jffs2 /dev/block/by-name/nvram /home/nvram
mount -t squashfs /dev/block/by-name/common /wbin
/home/script/app.sh
```

Consequences:

1. `/home` is mounted at boot by `S20linkmount` on the **rootfs** partition
   (`mount_part home /home squashfs`). If that mount fails, the script only logs
   `"mount home error, skipping!"` and continues booting.
2. `app.sh` lives **in `/home`**. So does `write_to_flash.sh`. So if `/home` will
   not mount, `cd /home/script` fails, `app.sh` never runs, and
   **the SD-card update never triggers.**
3. **Recovery mode has the same dependency** — its `RkLunch.sh` also runs
   `/home/script/app.sh` from the same broken `/home`.

So: **a `home` image that cannot be mounted is not recoverable via SD card, in
normal or recovery mode.** The only routes back are UART, USB maskrom, or
desoldering the flash (`hardware.md`).

This does *not* mean don't flash. It means:

- a **valid, mountable** SquashFS is the only thing standing between you and a
  working device — so verify the image offline before it ever leaves the host
- do **not** flash `env` / `idblock` / `uboot` / `boot` without a dump; those are
  in the actual boot chain

Mitigation that makes this safe: **flash in two stages** (below).

## Stage 0 — verify offline, before touching the camera

Nothing here needs hardware. If any of these fail, do not flash.

```sh
# 1. does the image mount and extract cleanly?
unsquashfs -s home-new.sqfs
unsquashfs -d /tmp/check home-new.sqfs && echo "extract OK: $(find /tmp/check -type f | wc -l) files"

# 2. is it the right shape?
#    SquashFS 4.0, xz, block 131072, uid/gid 1000/1000, fits 6656 KiB
python3 - <<'EOF'
import struct
d=open('home-new.sqfs','rb').read(96)
print('version', struct.unpack('<HH',d[28:32]))
print('comp   ', struct.unpack('<H',d[20:22])[0], '(4 = xz)')
print('block  ', struct.unpack('<I',d[12:16])[0])
print('used   ', struct.unpack('<Q',d[40:48])[0], 'of', 6656*1024)
EOF

# 3. is the card acceptable to the camera's own script?
./tools/sdupdate/simulate_write_to_flash.sh /path/to/sd

# 4. does the injected payload actually work?
python3 tools/ptz/verify_protocol.py
python3 tools/audio/verify_alsa_constants.py
```

The one thing stage 0 **cannot** prove is that the device's kernel mounts your
image. It was built by a modern `mksquashfs` (4.7.5) against a kernel from 2026;
the format is stable, but this is the residual risk.

## Stage 1 — flash a functionally identical image first

This is the trick that de-risks everything: **prove the repack pipeline before
proving your change.**

`/tmp/home-test/home-new.sqfs` is the *unmodified* `home` re-packed — it differs
from the original by 401 bytes of metadata and nothing else. Flash that first.

| outcome | meaning |
|---|---|
| boots and behaves normally | repack pipeline proven; proceed to stage 2 |
| does not boot | your repack is incompatible — and you are now bricked, because home is unmountable |

**What stage 1 actually buys you.** To be precise: stage 1 and stage 2 carry the
**same** brick risk, because both replace `/home` with a repacked SquashFS. Stage
1's value is purely **diagnostic** — if it fails you know the cause is the
repack pipeline, not the apps you removed or the hook you added. It reduces
*confusion*, not risk.

It also has one concrete benefit: a repack of the **untouched** tree can be
compared against the original, so you can prove the pipeline before trusting it
with changes. Do that comparison before flashing:

```sh
# the repack of an untouched tree must extract to identical content
unsquashfs -d /tmp/a original-home.sqfs
unsquashfs -d /tmp/b home-new.sqfs
diff -rq /tmp/a /tmp/b && echo "pipeline reproduces the original exactly"
```

(Measured when this was built: 401-byte size delta, `diff -rq` clean, 115 files.)

If you want the risk to actually be near-zero, take a flash dump first
(`hardware.md`). That is the only thing that converts "unmountable home" from a
brick into an inconvenience.

## Using the SD card as the test harness

You have no shell, so the tools need something to run them. `app.sh` gives you
exactly that:

```sh
if [ -f "/mnt/sdcard/iq.sh" ]; then
    cp /mnt/sdcard/iq.sh /tmp/iq.sh
    chmod 777 /tmp/iq.sh
    /tmp/iq.sh &
fi
```

`iq.sh` runs **as root, on every boot, with no signature check**. So the card is
both the flash vehicle and the test harness, and results come back on the card.

### The boot sequence to use

**Boot 1** — flash:

```
sd/update/     version, flash_info.txt, home, home.sig,
               public_key.der, wolfssl_device, sd_update_prepare
```

Insert, power on. The camera flashes `home` and reboots. **Nothing to observe
except that it flashes and reboots** — the real checks are boot 2.

**Between boots** — on your computer, delete `sd/update/` but keep `iq.sh` and
the tools. If you skip this, the card reflashes and reboots forever, because
`update/version` (`9.9.9`) never equals `/home/version` (`2.2.1.3`).

**Boot 2** — test:

```
sd/iq.sh
sd/lib/ptz_bin          (or wherever you put it)
sd/lib/spk_alsa
```

with `iq.sh` roughly:

```sh
#!/bin/sh
L=/mnt/sdcard/results.txt
exec > $L 2>&1
echo "=== boot $(date) ==="
mount   | grep -E 'home|model|log|nvram'     # did home mount at all?
cat /proc/mtd | head -20
echo "--- uname ok? ---"
uname -a
echo "--- ptz ---"
/tmp/ptz_bin ver
/tmp/ptz_bin init
/tmp/ptz_bin status
echo "--- audio ---"
/tmp/spk_alsa probe
sync
```

Power on, wait ~60 s, power off, pull the card, read `results.txt`.

## The verification ladder (observable without a shell)

Work down this list; the first failure tells you where the problem is.

| # | what to check | how | if it fails |
|---|---|---|---|
| 1 | did it boot at all? | LED (red gpio 65 / blue gpio 66 per `tl_led.json`); does it appear on the LAN (`ping`, `arp -a`); does your router show it | kernel/boot chain problem — not caused by a `home` flash, so something else went wrong |
| 2 | did `/home` mount? | `results.txt` from `iq.sh` shows `home` in `mount` output | **unmountable home** — needs UART/USB recovery |
| 3 | does the app run? | `ps` output in `results.txt` shows `baize_eufy`; camera reachable in the eufy app again | app started from `home` did not launch |
| 4 | is PTZ alive? | `ptz_bin ver` → expect `1.3.4`; then `init`, `status`, `go 0 50` and **watch the camera physically move** | ioctl or driver problem; protocol constants are verified so suspect the driver state |
| 5 | is audio alive? | `spk_alsa probe` → PVERSION; `spk_alsa tone 3` and **listen** | wrong PCM node or unsupported rate |
| 6 | did the space reclaim work? | `df` / `mount` in `results.txt`; `unsquashfs -s` says 4983 KiB | repack silently used different options |

PTZ and audio are **self-evidencing**: motion and sound need no instrumentation.

## What "success" looks like, concretely

After stage 2 + boot 2:

- the camera comes up and is visible on the LAN as before
- `results.txt` shows `/home` mounted as squashfs, all 14 mtd partitions present
- `ps` shows `baize_eufy` running (so `app.sh` completed)
- `ptz_bin ver` returns `1.3.4`
- `ptz_bin go 0 50` visibly moves the camera
- `spk_alsa tone 3` audibly beeps

Anything less is a partial result; check the ladder for which rung failed.

## Failure triage

| symptom | most likely cause | route out |
|---|---|---|
| no boot, no LED, no network | flashed something outside `home`, or `home` unmountable | UART (cheapest), then USB maskrom |
| boots, no app, `home` not in mount | SquashFS incompatible with this kernel | UART shell → `flashcp` a good image over mtd8 |
| boots, app runs, PTZ fails | motor driver state or `baize_eufy` holding the device | via `iq.sh`, stop `baize_eufy` then retry |
| boots, app runs, no sound | wrong PCM card index or unsupported rate | edit `RATE` / `DEV` in `spk_alsa.c`, rebuild, reflash |
| reflash loop every boot | `update/` still on the card | remove `update/` from the card |

## Advice

If you can get the UART pads connected **first**, do it. It costs one USB-TTL
adapter and it converts every row of the failure table above from "needs
maskrom" into "type a command". Given that `home` is a single point of failure
for both normal *and* recovery boot, that is worth more than the two-stage
flash trick.
