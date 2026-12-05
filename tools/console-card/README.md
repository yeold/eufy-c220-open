# console-card — the boot hook, and the card that replaces the vendor app

Last updated: 2026-12-05
Status: **running on the camera.** The hook, `stack.sh`, the audio pairing and
the WiFi-from-card path are all exercised on hardware every boot; the assembled
camera has been running the whole stack from the card since 2026-12-01.

The one-command path is `./make-card.sh <card>` in the repo root (build
everything, then stage). `stage-card.sh` can also be run on its own, and
`--console-only` stages just the shell hook and the probes it runs instead of
the whole stack.

## Why this exists

The stock firmware has **no kernel console**. UART gives you the U-Boot boot log
and then silence, because `/serial@20540000` is `status = "disabled"` in the boot
DTB and the boot kernel has no `fiq_debugger`/`ttyFIQ` driver. Verified on
hardware 2026-11-28; see `memory-bank/uart.md`.

So "get a shell before you flash anything" (guide G1) cannot be satisfied over
UART. This card satisfies it a different way: `app.sh:101` runs
`/mnt/sdcard/iq.sh` **as root, on every boot, with no signature check**. That is
an unauthenticated root execution primitive shipped in the firmware.

Nothing is written to flash. Pull the card, and the next boot is stock again.

## Make the card

```sh
lsblk -o NAME,SIZE,FSTYPE,MOUNTPOINT     # find the card, note its mountpoint
./make-card.sh /run/media/$USER/CARD     # or ../../make-card.sh from here
```

The card must be **FAT32** — the camera does `fsck_msdos -y /dev/mmcblk1p1` then
`mount -t vfat`. The script refuses to write anywhere that is not a real vfat
mount, so a wrong path cannot scatter files into your home directory. It never
formats, partitions, or touches a block device.

It also refuses to stage a full card while one of the four tools the stack needs
is missing (`vid_probe`, `mic_udp`, `c220rtsp`, `ptz_bin`): that card would boot,
give you a shell, and then have no video, forty seconds later. Build first
(`./make-card.sh` does), or pass `--console-only` for a shell-only card.

Result:

```
iq.sh                 -> /mnt/sdcard/iq.sh        run by the stock app.sh, as root
stack.sh              -> /mnt/sdcard/stack.sh     the stack the hook launches
bin/vid_probe         -> ARM EABI5, dynamic: librkaiq, librockit, libc.so.0
bin/c220rtsp          -> ARM EABI5, static (Go)
bin/mic_udp           -> ARM EABI5, static (freestanding)
bin/ptz_bin           -> ARM EABI5, static (freestanding)
bin/{restack,wifi}.sh -> helpers, run with sh
```

## Use it

1. Insert the card, power-cycle the camera.
2. Wait ~30 s (telnetd starts only after `appfs.sh` finishes its sleeps).
3. `telnet 192.168.1.50`

`telnetd` is started with `-l /bin/sh`, so there is **no login prompt**. If this
build rejects `-l`, iq.sh retries without it and you get the normal login:
`root` / `rockchip` (the shadow hash reproduces that password; verified with
`openssl passwd -1`).

If telnet does not answer, the same baseline is written to
`results-<epoch>.txt` on the card — `cat /proc/mtd`, `mount`, `df`, `free`,
`ps`, `dmesg`, plus `ptz_bin ver` and `spk_alsa probe`.

## The stack the card boots: `stack.sh` + `restack.sh`

`iq.sh` is the way in; `stack.sh` is what actually replaces the vendor app. On every
boot `iq.sh` launches it detached and it takes the camera over without a human:

1. kill the vendor stack (`post_chk`, `guard.sh`, `system_call_daemon`,
   `baize_eufy`) to free the CMA the encoder needs, and release ISP/VENC/motor/codec;
2. kill `resource_scheduler` and start `vid_probe` **immediately** - it is the only
   feeder of `/dev/watchdog` and the WDT is nowayout (~35 s);
3. day mode (IR-cut in);
4. producer -> 8 s -> mic pair (player first, then capture) -> mic gains -> `c220rtsp`;
   the producer is started with the `r` flag and `c220rtsp` with `-rot180` (rotate 180
   degrees for the inverted mount *and* invert the PTZ axes to match, see
   `tools/rtsp/README.md`). Both come from one variable, `ROT` at the top of `stack.sh`:
   `ROT=1` = inverted mount (default), `ROT=0` = upright, controls un-inverted. Set it in
   one place on purpose - the picture and the controls have to agree;
5. supervise all four and re-apply mic gains after any mic restart.

Rules the supervisor learned the hard way (all cost a bench session):

- **Never `ps | grep -c` to count processes over telnet.** The pty wraps long lines and
  one process counts twice; the first singleton check built on that refused to start on
  every boot, leaving a stock camera with telnet and no video.
- **The singleton lock is a pidfile**: `/tmp/stack.pid` plus a `/proc/<pid>/cmdline`
  check. Two supervisors restart each other's children forever.
- **Name the two mic instances explicitly** (`mic_udp play` vs `0 /dev/null`); a plain
  `mic_udp` match is satisfied by the player, so a dead capture goes unnoticed.
- **Anything that stops `vid_probe` must restart it within seconds.** It owns
  `/dev/watchdog` and the WDT is nowayout (~35 s), so a hung or failed second instance
  is a reboot, not a degraded stream. A request path that kills the producer to free CMA
  (a native-resolution still, say) needs its own watchdog feeder, a bounded run and a
  busy guard before it can live in this loop - the earlier attempt took the board down
  on the second request.
- **Do not start `stack.sh` by hand while the stack is running.** It kills the vendor
  stack and starts a second `vid_probe` (which then fails with NOMEM) and a second mic
  pair. Use `restack.sh`, which kills the supervisor and every process of ours first,
  then relaunches `stack.sh`:

```sh
nohup sh /mnt/sdcard/bin/restack.sh </dev/null >/dev/null 2>&1 &   # log: restack.log
```

Deploying a changed `stack.sh` needs a reboot or a restack: the running supervisor keeps
its old inode. Always md5 both ends after a tftp push - busybox `tftp` has silently
truncated multi-block files here more than once.

## WiFi from the card: `wifi.conf` / `wpa_supplicant.conf`

Raspberry-Pi style: drop a text file on the card and the camera joins that network. No
app, no BLE handshake, no case opening. `stack.sh` runs `bin/wifi.sh apply` detached on
every boot, once the vendor app is dead so nothing fights over `wlan0`.

Two formats, checked in this order:

```sh
# /mnt/sdcard/wpa_supplicant.conf - wpa_supplicant syntax, used almost verbatim;
# a file copied from a Raspberry Pi works as-is
ctrl_interface=/var/run/wpa_supplicant
update_config=1
pmf=1
network={
    ssid="<redacted-ssid>"
    psk="secret"
    key_mgmt=SAE WPA-PSK
}
```

```sh
# /mnt/sdcard/wifi.conf - key=value, quicker to type
country=SE
ssid=<redacted-ssid>
psk=secret
# hidden=1                  AP does not broadcast
# static=192.168.1.50/24    without this line: DHCP
# gateway=192.168.1.1
# dns=192.168.1.1
```

With neither file present nothing happens and the vendor's config keeps running. The
value `wpa_supplicant.conf` is generated from `wifi.conf` with `key_mgmt=SAE WPA-PSK`
and `pmf=1`, which is what this AP needs (it negotiates WPA3-SAE).

To change networks without a reboot: edit the file, then `sh /mnt/sdcard/bin/wifi.sh
apply` over telnet. `wifi.sh status` prints the association, `wifi.sh scan` lists APs,
and `wifi.sh save` copies the *running* config to `/mnt/sdcard/wpa_supplicant.conf` so
you start from something that is known to work.

## Home Assistant: `mqtt.json`

`c220rtsp` publishes MQTT discovery for Home Assistant when `/mnt/sdcard/mqtt.json`
exists; with no file nothing is attempted and the camera behaves as before. Copy
`mqtt.json.example` from this directory and fill in the broker:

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

`node` must be unique per camera on one broker. `url` is the camera's own UI for the
device card's "visit" link - it is not derived from `host`. Restart `c220rtsp` (or
reboot) after editing; the file is read once at start. The camera entity itself is
added once in the HA UI as a Generic camera (`rtsp://<cam>:8554/cam0` +
`http://<cam>:8080/snapshot.jpg`); everything else is discovered.

`mqtt.json` can hold broker credentials in plaintext, exactly like `wifi.conf`. The card
is FAT32, so `chmod` is ignored and the file is readable by anything that mounts it -
keep it off the repo and out of backups, and use a dedicated broker user with publish
rights only on `c220/#` and `homeassistant/#` rather than an admin account.

## Things that bit during bring-up

- **`pmf=1` must be global, not inside `network={}`.** This build rejects it there
  (`unknown network field 'pmf'`), the whole file fails to parse, and the result is a
  silent 30 s of no association.
- **Reset the interface before re-applying** (`ifconfig wlan0 0.0.0.0/down/up`). The
  atbm driver keeps the old association otherwise, exactly as the vendor's own
  `wificonnect.sh` assumes.
- **The clock is wrong early in the boot** (no RTC before NTP), so `wifi.log`
  timestamps on the first entries read ~2 h behind reality. The line order is right.

Locked-out recovery: the config lives on the card, so pull it, fix the file, boot again.
`apply` also protects against a typo by itself - it saves the working config to
`/mnt/sdcard/wifi.last-good` and, if the new one has not associated within 30 s, puts it
back and restarts `wpa_supplicant`. A wrong password therefore costs ~45 s, not a
ladder and a screwdriver. A file with no `network={}` block, or no `ssid=`, is refused
before anything is touched.

## What it checks, and what it deliberately does not

Verified offline before shipping:

| claim | how |
|---|---|
| `telnetd` is compiled into this busybox | present in the **applet name table** of `bin/busybox` (a 120-applet build); `usr/sbin/telnetd` is a busybox symlink. The applet's *help* strings are absent, which is only `CONFIG_FEATURE_*_HELP` being off — not a missing applet. |
| `login`/`getty` exist for the fallback | both in the applet table and linked in `bin/` and `sbin/` |
| `root`/`rockchip` works | `openssl passwd -1 -salt CG4fBfiy rockchip` reproduces the shipped hash exactly |
| `devpts` is mounted before iq.sh runs | inittab's `:::sysinit:/bin/mount -a` precedes `rcS`; fstab has a `devpts` line. iq.sh also mounts it defensively. |
| iq.sh runs after the app starts | `appfs.sh` is invoked in the foreground, so its ~7 s of sleeps complete before line 101 |
| no bashisms that busybox ash might reject | iq.sh uses no `[[ ]]`, no arrays, no `function`, no `local` |
| **every command iq.sh calls exists** | `check_script_cmds.py`, run automatically by `stage-card.sh`. This caught a real bug: this busybox has **no `uname`, no `tail`, no `head`**, and the first draft called all three. |
| the camera will not reflash from this card | no `update/version`; no `Factory/.ats_flag` |
| the card's missing exec bits are harmless | `app.sh` does `chmod 777 /tmp/iq.sh` itself, after copying |

### `check_script_cmds.py`

A trimmed busybox is the trap here: a script can be perfectly valid `sh` and
still fail on the device because the applet was compiled out. The checker parses
the applet name table out of the shipped `busybox`, collects every tool in the
rootfs, `/home` and the `/wbin` (mtd3) partitions, and flags any command a
script invokes that cannot resolve.

```sh
python3 check_script_cmds.py iq.sh                    # one script
python3 check_script_cmds.py ../../eufy_fw.bin.extracted/0x6f0000-squashfs/script/*.sh
```

It is regression-tested both ways: it catches injected `uname`/`tail`/bogus
commands, and it does **not** false-positive on `$(( ))`, bare assignments,
`$( )`/backticks, or a `|` inside a quoted string.

**`ptz_bin init` and `go` are intentionally not run at boot.** They move the
camera. `ver` is a read-only `GET_VERSION` ioctl, and `spk_alsa probe` only opens
the PCM node. A boot hook should not make the device do things.

## Risks

- **It starts a root telnet daemon on the LAN with no password.** That is the
  point, but it is a real exposure. Remove `iq.sh` from the card when done.
- There is **no `update/` directory** and this script never creates one, so the
  flash path cannot trigger by accident. Do not add one while testing.
- An open port 23 may be flagged by your own network. It is the user's own device
  on their own LAN (`decisions/0001-scope-and-disclosure.md`).

## Removing it

```sh
rm /path/to/card/iq.sh
sync
```

The camera leaves no trace: iq.sh runs from `/tmp` (tmpfs), so it vanishes on
reboot.
