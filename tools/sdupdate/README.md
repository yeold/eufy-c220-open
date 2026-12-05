# sdupdate — flash the camera from an SD card, no opening, no UART

This is the software-only firmware update path. `app.sh` on the camera checks
only for `/mnt/sdcard/update/version`, then runs
`/home/script/write_to_flash.sh`, which takes **everything it verifies against
from the card itself**.

## Why this works with no hardware access

From `write_to_flash.sh`, the complete list of things it reads off the SD card:

```
version            must differ from /home/version, else it exits 0 silently
flash_info.txt     one filename per line
<name>             the image to flash
<name>.sig         signature over <name>
public_key.der     the key the signature is verified against
wolfssl_device     the verifier binary itself
sd_update_prepare  write-protect toggler; must exit 0 for argument 0
```

Neither `wolfssl_device` nor `public_key.der` nor `sd_update_prepare` exists in
the firmware image (verified: 0 string hits, 0 files). So the "signature check"
is entirely self-referential — we supply the key **and** the verifier. The only
real constraints are:

1. the filename must match an mtd partition name (`home`, `boot`, …), because
   the script does `DEV_NODE=$(cat /proc/mtd | grep "\"$FLASH_DEVICE\"")`
2. the file must fit its partition, since `flashcp` writes the whole file
3. `version` must differ from `/home/version` or nothing happens

## Usage

```
# list partitions + sizes
./mksdupdate.sh /run/media/isac/CAM

# stage a new home partition (the realistic case)
./mksdupdate.sh /run/media/isac/CAM home=/tmp/home-new.sqfs

# verify the staged card WITHOUT a camera
./simulate_write_to_flash.sh /run/media/isac/CAM
```

`mksdupdate.sh` generates its own RSA-2048 keypair on first run
(`sign_priv.pem` / `public_key.der`, kept next to the script) and signs every
image with it. `simulate_write_to_flash.sh` replays `write_to_flash.sh`'s exact
control flow and reports what the camera would do at each step.

Verified end-to-end here (staged `/tmp/sdtest` with a real `home` image):

```
1. update/version exists                      OK
2. device '2.2.1.3' != card '9.9.9'           OK
3. flash_info.txt present                     OK
4. sd_update_prepare 0 -> 0                   OK
5. signature accepted for 'home'              OK
   home -> /dev/mtd8                           OK
   home is 6815744 bytes, fits partition       OK
RESULT: the camera would accept this card and flash all listed partitions.
```

And the verifier is not a rubber stamp: flipping a single byte in the image makes
it return 1, restoring the byte makes it return 0 again.

## Constraints that will bite

- **`flashcp` writes the whole file into the partition.** `write_to_flash.sh`
  builds the device node from a `/proc/mtd` grep, so a size mismatch either
  overruns or leaves stale bytes. `mksdupdate.sh` pads every image with `0xFF`
  (the NOR erased state) to the exact partition size.
- **Filename is the whole partition selection.** `FLASH_DEVICE=$(echo
  $FILE_NAME | cut -d '.' -f 1)` — so a file named `home` matches mtd8, but
  `home.sqfs` would still resolve to `home` because the cut takes field 1. Keep
  names simple: `home`, `boot`, `rootfs`.
- **The card must be removed afterwards.** `write_to_flash.sh` ends with
  `reboot`, and `app.sh` runs the update before anything else — so a card left
  in reflashes and reboots on *every* boot.
- **`version` must differ.** If it matches `/home/version` (`2.2.1.3` on this
  image) the script exits 0 without touching flash. Default `NEW_VERSION` is
  `9.9.9`.
- **THE BIG ONE — a bad `home` is not recoverable via SD.** `app.sh` lives *in*
  `/home` (`cd /home/script && sh app.sh`), and the recovery ramdisk's
  `RkLunch.sh` runs `/home/script/app.sh` too. If `/home` fails to mount,
  `S20linkmount` logs `"mount home error, skipping!"` and carries on, but
  **`app.sh` never runs, so the SD update never triggers — in normal or recovery
  mode.** The only routes back are UART, USB maskrom, or desoldering. See
  `verification.md`.

## Verifying a flash

`memory-bank/verification.md` has the full procedure: offline checks before
flashing, a two-stage flash (unmodified repack first, to isolate pipeline risk
from your changes), and a verification ladder using `/mnt/sdcard/iq.sh` as a
root test harness that writes results back to the card. PTZ and audio are
self-evidencing — motion and sound need no instrumentation.
- **There is no rollback.** Nothing verifies the result; if you flash a bad
  `home` the camera may not boot far enough to try again. Take a flash dump
  first (`memory-bank/hardware.md`).

## What to actually flash

For app-free control, `home` (mtd8) is the only partition you need. Measured:
the current SquashFS uses 6633 KiB of 6656 KiB, but dropping the five apps
`appfs/appfs.sh` already keeps disabled yields 4983 KiB — **1.6 MB of headroom**.
Repack with `-comp xz -b 131072` and repack as a normal user (the original uid/gid
is 1000/1000).

Do **not** flash `env`, `idblock`, `uboot` or `boot` casually — those are what
gets the device to boot at all, and a mistake there needs maskrom USB recovery.

## Files

```
mksdupdate.sh               stage a card (keys, verifier stand-in, images, sigs)
simulate_write_to_flash.sh  replay the camera's own update logic, no hardware
sign_priv.pem               generated on first run - your control key
public_key.der              its public half, copied to the card
```

> **`sign_priv.pem` is a key WE generated**, not a recovery. It exists only so
> the camera's signature check has something to verify against. It is unrelated
> to the vendor key found at `home/config/priv.key` in the firmware (which is
> expired and must not be reused — see
> `memory-bank/decisions/0001-scope-and-disclosure.md`). Do not commit
> `sign_priv.pem` anywhere public; it can sign images your camera will accept.
