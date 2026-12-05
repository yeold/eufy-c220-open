# System Patterns

Last updated: 2026-11-01

## Flash / partition map
Authoritative source: the U-Boot env in `mtd0`, bytes at file offset 0x0:
`mtdparts=sfc_nor:64K(env),128K@64K(idblock),192K(uboot),704K(common),2752K(recovery),64K(DID),1856k(boot),1344k(rootfs),6656K(home),2176K(model),128K(log),192K(nvram),64K(misc),64K(config)`
Walking that sequentially lands exactly on 0x1000000, which corroborates the map
and matches the physical 128 Mbit NOR (`KH25L12833`) byte for byte — there is no
spare area beyond the last partition. See `hardware.md` for the chip details.

| mtd | name     | offset    | size     | contents |
|-----|----------|-----------|----------|----------|
| 0   | env      | 0x000000  | 64 KiB   | CRC32 hdr + U-Boot env text |
| 1   | idblock  | 0x010000  | 128 KiB  | `RKNS` Rockchip idblock, ECC'd, hashes |
| 2   | uboot    | 0x030000  | 192 KiB  | FIT: lzma U-Boot 2017.09 + FDT |
| 3   | common   | 0x060000  | 704 KiB  | SquashFS: `wpa_supplicant`, `wpa_cli` only |
| 4   | recovery | 0x110000  | 2752 KiB | FIT: kernel + FDT + ramdisk + resource |
| 5   | DID      | 0x3c0000  | 64 KiB   | Serial `<redacted-serial>`, DID `<redacted-did>`, `EU` |
| 6   | boot     | 0x3d0000  | 1856 KiB | FIT: kernel + FDT + resource |
| 7   | rootfs   | 0x5a0000  | 1344 KiB | SquashFS: read-only BusyBox/uClibc root, init |
| 8   | home     | 0x6f0000  | 6656 KiB | SquashFS: applications, libs, .ko, configs |
| 9   | model    | 0xd70000  | 2176 KiB | SquashFS: RKNN + motion tracker model data |
| 10  | log      | 0xf90000  | 128 KiB  | JFFS2: REAL factory logs + device identity |
| 11  | nvram    | 0xfb0000  | 192 KiB  | JFFS2 remnants (erased/rotated copies of `as_file`) |
| 12  | misc     | 0xfe0000  | 64 KiB   | erased, all 0xFF |
| 13  | config   | 0xff0000  | 64 KiB   | Header `34 bb 12 aa` + slot array: cloud URL, WiFi SSID/PSK, serial, room, version, timezone/`1415`, DID, LAN IP |

`sys_bootargs= root=/dev/mtdblock7 rootfstype=squashfs rk_dma_heap_cma=19M`
confirms mtd7 = rootfs is `/`.

## Boot chain
1. Rockchip BootROM -> `idblock` (mtd1) -> U-Boot.
2. U-Boot env `bootcmd=boot_fit`. `boot_fit` loads the FIT from the `boot`
   partition (falls back to `recovery`), verifies image hashes, then boots.
3. Signatures: every FIT configuration carries a `signature` node with
   `algo=sha256,rsa2048`, `key-name-hint=dev`, and `sign-images`... but
   **no signature byte blob is present** in any of the three FITs (max
   property length in each FDT is 32-51 bytes; an rsa2048 signature is 256).
   So only the `hash` nodes are actually checked.
   - uboot FIT signs `loadables,fdt` (no `padding`)
   - recovery FIT signs `fdt,kernel,ramdisk,multi` (`padding=pss`)
   - boot FIT signs `fdt,kernel,multi` (`padding=pss`)
4. U-Boot itself contains the strings `Verified-boot requires
   CONFIG_FIT_SIGNATURE enabled` and `Verified-boot: %d`, but has **no** RSA
   implementation strings (`rsa`, `pkcs`, `libtomcrypt`, `mbedtls` all absent).
   Conclusion: U-Boot is built without FIT signature verification.
   **Re-verified 2026-11-01** on the LZMA-decompressed payload
   (`lzma.decompress` of the `data-position 0x1200`/`data-size 0x1E9E3` slice;
   compressed hash `c87dd6cf…`, decompressed `8fec05bd…`, both match the FIT
   nodes): `RSA` occurs only inside two unrelated byte runs (`ATRSAKf`,
   `ATRSAKRy"`), and `pkcs`/`libtomcrypt`/`mbedtls`/`hash,rsa` occur **zero**
   times. The single `Verified-boot requires CONFIG_FIT_SIGNATURE enabled`
   string is the *feature-absent* branch of U-Boot's own code, so its presence
   is evidence **against** signature support, not for it.
   Caveat for future work: `rea` found **no xrefs** to either
   `Verified-boot` string at 0x2a366 / 0x2a5fb, because the raw-binary import
   of a headerless U-Boot payload does not recover those code paths. The
   conclusion rests on string/algorithm absence plus the FIT-byte analysis, not
   on following a call path.

## FIT layout convention
FIT images put the FDT at `data-position` 0x800 (recovery/boot) or use
in-header offsets; payloads follow. Property locations per FIT are recorded
below because they are needed to re-verify.

- uboot  @0x030000, totalsize 0x21C00, ts 2025-04-09 14:55:54 UTC
  - `uboot`: data-position 0x1200, data-size 0x1E9E3, lzma
  - `fdt`:   data-position 0x1FC00, data-size 0x1B84
- recovery @0x110000, totalsize 0x2A3E00, ts 2025-05-14 07:39:09 UTC
  - `fdt` 0x800/0x901B, `kernel` 0x9A00/0x174230,
    `ramdisk` 0x17DE00/0x113498, `resource` 0x291400/0x12600
- boot @0x3D0000, totalsize 0x1C0200, ts 2026-05-08 07:05:51 UTC
  - `fdt` 0x800/0x9003, `kernel` 0x9A00/0x1A3DB0, `resource` 0x1AD800/0x12600

Note the boot FIT carries a timestamp 2026-05-08, and the model/home SquashFS
build dates are 2026-06-01. The host clock is 2026-11-01, so these are all in
the past and the sequence is monotonic (U-Boot 2025-04 -> recovery 2025-05 ->
rootfs 2025-07-17 -> common 2025-07-18 -> boot FIT 2026-05-08 -> kernel banner
`#1 Fri May 8 2026` -> model/home SquashFS 2026-06). The earlier "treat
absolute clock claims as unreliable" note was written under an assumed 2025
"now" and is **withdrawn**.

### Verified hashes (all sha256, all recomputed OK)
`/images/*/hash` covers the compressed payload; `/images/uboot/digest` covers
the LZMA-decompressed U-Boot. Both match:
- uboot compressed -> `c87dd6cf...fc6915`, decompressed -> `8fec05bd...3d08f8`
- recovery fdt `ebc6ef17...`, kernel `69b59be7...`, ramdisk `cbf4b4b9...`,
  resource `048d5931...`
- boot fdt `6c28f85e...`, kernel `79c1ecfb...`, resource `428a3ee5...`

## Update paths (two, both trust-anchored differently)
1. **SD card**: `home/script/write_to_flash.sh`. Reads a filename list from
   `flash_info.txt`, then for each file calls
   `wolfssl_device 2 public_key.der <file> <file>.sig` and only on exit 0 runs
   `flashcp` to the matching `/dev/mtdblockN`. This is a real RSA check against
   a `public_key.der` that must be shipped on the SD card itself - the script
   never validates the key, so the trust anchor is attacker-chosen.
   **Verified 2026-11-01**: `public_key.der`, `wolfssl_device` **and**
   `sd_update_prepare` appear **nowhere** in the image (0 string hits, 0 files).
   All three come from the card, so the signature check is fully
   self-referential and the update path has no device-side trust anchor at all.
   This makes a **software-only firmware update** possible with no opening, no
   UART and no USB - implemented and verified offline in `tools/sdupdate/`
   (see that README).
2. **OTA**: `libota.so` (`EufyOta_VerifySplicePackage`,
   `EufyOta_CheckFileSha256`, `EufyOta_GetPartMd5sumByOffset`,
   `eufy_sha256_file_by_offset`). Note the mix: SHA-256 for file integrity,
   MD5 for per-part comparison.
   **Verified 2026-11-01 by disassembly**: `EufyOta_CheckFileSha256` computes
   the file digest via `eufy_sha256_file_by_offset`, hex-decodes the expected
   value via `EufyOta_Hex2Binary`, and compares them with a plain 32-byte
   `memcmp`. It is an **unkeyed integrity check, not an authenticity check** —
   anyone who can rewrite the package can rewrite the expected hash alongside
   it. `libota.so` imports no RSA/verify/X.509 symbol of its own (its only
   crypto dependencies are `EufyOta_*`/`eufy_sha256_file_by_offset` and an
   in-library MD5). Real signature verification, if any, must live in the
   caller (`baize_eufy`). Note on mbedTLS: `libeufysdk.so` **imports**
   `mbedtls_aes_*`/`mbedtls_sha*` but declares no `NEEDED` entry for any mbedTLS
   library, so those are unresolved at link time in this image; the only binary
   that actually links mbedTLS is `tools/webrtc_client`.
   **Do not describe the OTA path as "signed" without further work.**

### SD-card script hooks: unauthenticated root execution (confirmed, used)
`app.sh` runs, **before** any signature check and with no verification at all:
- `/mnt/sdcard/Factory/factory_config.sh` (only gated on
  `/mnt/sdcard/Factory/.ats_flag` existing), copied to `/tmp` and executed;
- `/mnt/sdcard/iq.sh` (`app.sh:101`): copied to `/tmp`, `chmod 777`, run `&`
  **as root, on every boot, with no signature check**.

`iq.sh` is the practical way to get a shell on stock firmware, since the kernel
console is absent (see `uart.md`). `tools/console-card/` builds a card around
it: `telnetd` on port 23 plus a G6 baseline written back to the card. Ordering
matters and is confirmed: `appfs.sh` is invoked in the **foreground**, so the
app (and its ~7 s of sleeps) is up before the `iq.sh` block at line 101 runs.

`write_to_flash.sh` uses `[[ -n "$FILE_NAME" ]]` in its `while read` loop with a
`#!/bin/sh` shebang. `bin/sh` is a BusyBox symlink; the `[[ ... ]]` builtin only
works if BusyBox has `ASH_BASH_COMPAT` enabled, which cannot be confirmed
statically. Flagging this as an unresolved portability question, **not** a proven
bug — if it fails, the loop still works because of the `||` fallback semantics
of `read`, so this may be harmless either way.

### Unquoted shell interpolation (concrete, verified)
`script/wificonnect.sh:29` reads
`if [ -z $wpaSupplicantExist]; then` — the missing space before `]` makes the
test `[ -z "$wpaSupplicantExist]"`-ish in effect and is a real defect, and more
broadly none of these tests quote the variable (`dhcp.sh:4`,
`wificonnect_c.sh:20`, `wificonnect.sh:37,49`, `wifiscan.sh:7`). Combined with
`wificonnect.sh:9` using `$ssid` unquoted, this is exactly the input shape that
BusyBox `ash` **CVE-2022-48174** (stack overflow, `ash.c:6030`, NVD: affected
"up to and including 1.36.1") is about. This build is busybox **1.36.1**, so the
version is in range — see `mithril-assessment.md`.

## Application IPC / crypto patterns
`baize_eufy` (0x4301B8 .text start 0x1BCF8, 7797 functions) is a single huge
uClibc C++ binary. Notable pattern recovered from `FUN_0019a0a8`
(`EUFY_IPC_EncFrame` in `EufySDK_API.c`, called with a mode selector):

- mode 2/3: RSA-wraps an ephemeral AES key. Builds a 16-byte random key via
  `FUN_0016fc50(buf,0x10)`, RSA-encrypts it into a 0x80 block, writes a
  1-byte flag at `out+0x80`, then appends the frame from input offset 0x80.
  On any failure it **silently downgrades**: sets the flag byte to 0 and
  copies the frame through in the clear.
- mode 4: prefixes the output with `snprintf("eufysecurity:%.16s:%.10s:", ...)`
  - the literal prefix `eufysecurity:` is a protocol fingerprint.
- mode 5/6: XOR-obfuscates the first 0x80 bytes with a global key
  (`DAT_00527568` / `DAT_0052758c`) via `FUN_00198aa4` ->
  `FUN_00140aac(buf, 0x80, buf, &len, key)`. Global is initially empty and the
  function logs `aeskey is null!`; the key is installed elsewhere.
- The 16-byte key generator `FUN_000e82b8` builds a key from a 10+ char string
  using `FUN_000e85dc/FUN_000e85ac(10000000,99999999)` for a random number and
  `FUN_000e8904` for a digit-sum - i.e. a **predictable, low-entropy** KDF, not
  a CSPRNG.

### `libeufysdk.so` key derivation (NEW 2026-11-01, partially resolved)
`libeufysdk.so` exports `getAesKey`, `getAesKeyNew`, `getAesKeyC`,
`getKeyStr`, `getKeyStrNew`, `getAesKeyInfoByPacketId`. Disassembly of
`getAesKey` @0x127a4 shows it:

- copies **65 bytes** (`memcpy(...,0x41)`) from the caller-supplied struct at
  `r0+0x53c9` — i.e. the key material is a **field in a larger context
  struct**, not a firmware constant;
- then walks it with a reciprocal-multiply sequence seeded by a 3-byte
  constant `0x04 0x01 0x06` written to `sp+4..sp+6`, using the multiplier
  `0xAAAAAAAB` (the classic divide-by-3 magic), building a **repeating-key
  XOR/transform** rather than real key expansion.

`getAesKeyC` @0x12b28 additionally loads a **48-byte alphabet table** from
`.rodata` — `abcdefghijklmnopqrstuvwxyz0123456789~_ABCDEFGHIJ` at **0x45a50**
(reached via the literal at 0x12c40 -> `0x32f08`, which resolves to 0x45a40;
the alphabet begins 0x10 bytes into that block). That is a hardcoded
base-encoding alphabet (lowercase, digits, `~`, `_`, uppercase), i.e. a
**firmware constant obfuscation table**, and it is the only occurrence of that
table in the library (`d.find` returns exactly one hit).

So the picture is now: key material comes from a per-session/context struct
(so it may well be per-device or per-connection), but the *transform* applied to
it is a hardcoded, reversible, divide-by-3-derived scheme with a constant
alphabet. **Still open**: where the caller populates the 65-byte field at
`+0x53c9`, which decides per-device vs. per-boot vs. constant. Do not claim the
key is a firmware constant; the earlier "installed elsewhere" note stands, now
narrowed to a specific struct offset.

## Auth / secrets handling
- `root` shadow entry (rootfs `/etc/shadow`) is
  `$1$CG4fBfiy$kDbHZgV96oSz1PKVUjXG.1` = MD5-crypt of **`rockchip`**
  (verified with `openssl passwd -1 -salt CG4fBfiy rockchip`).
  `busybox` in rootfs includes `telnetd`; `/etc/inittab` has the serial getty
  commented out but `::respawn:-/bin/sh` is live on console.
- `home/config/priv.key`: an unencrypted PKCS#8 RSA-2048 private key, and
  `home/config/cert.pem` is its matching self-signed cert
  (`C=CA, ST=CA, L=SZ, O=AK, OU=AK, CN=AK, emailAddress=anker@gmail.com`,
  valid 2021-07-13 -> 2022-07-13, so expired).
  **Pairing re-verified 2026-11-01**: `openssl x509 -pubkey` of the cert and
  `openssl pkey -pubout` of the key produce the identical digest
  `c78f025a23056963e539bbccf807997141844c6cd4b25d8e12d9b42c102fa3aa`, and the
  key is confirmed 2048-bit. So this is genuinely a shipped private key with its
  certificate, not two unrelated artifacts.
- The device ships `home/config/GoDaddyCA.crt` - actually the
  **Baltimore CyberTrust Root** - presumably as a fallback bundle.
- **Notable**: `libmbedx509.so.1` contains the upstream mbedTLS **test CA
  corpus** (keys, certs, and a DES-EDE3-CBC-encrypted test key with its
  passphrase) compiled into `.rodata`. These are public upstream fixtures, not
  vendor secrets — but any secret scanner will flag 14 hits there. Recorded so a
  future session does not mistake them for a real leak.

## Environment naming (useful for fielding questions)
`EufySDK_API.c`, `EufyCryptWrapper.c`, `zbar-0.10` (barcode/QR),
`libnanomsg` (IPC), `libunwind`, `libfdk-aac`, `llhttp`, `libzxdmc`,
`libzxavatar`, `libbaizecommon`, `libbaizemmc`. Third-party PID:
`cs2p2p_PPPP_QueryDID` (ThroughTek Kalay-style P2P).
Build path leaked in debug strings:
`/home/iotbuild/codingci/tools/jenkins_home/workspace/9474-cci-7043108-280183/env/platformV2/platform2_baize_appv2/`
