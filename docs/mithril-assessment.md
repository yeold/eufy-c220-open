# mithril 0.4.0 assessment of `eufy_fw.bin`

Last updated: 2026-11-01

Scope: what `mithril 0.4.0` (installed at `~/.local/bin/mithril`) actually
produced for this image, which of its claims were **independently verified**,
which were **wrong**, and what it missed. Every claim below was re-checked by
hand with `python3`, `openssl`, `readelf`, `objdump`, or `rea`; nothing here is
copied from mithril's output unverified.

CVE mirror: `mithril --fetch-db --with-kernel-feed` was run, installing to
`~/.local/share/mithril/` (osv-index.mdb 164 MB, nvd-index.json, kev.json,
epss.txt, kernel-cve-index.json).

## Headline

mithril is useful here for **SBOM + CVE joining**, and it independently
reproduced several facts the Memory Bank already had. But its `--secrets` pass
**missed every credential that matters in this image**, and its `--keys` pass
reported nothing on an image that ships a private key. Both are explainable, and
the explanation matters more than the score.

## Verified correct

| Finding | mithril | Independent check |
|---|---|---|
| SBOM: linux_kernel 5.10.209 | yes | `strings` on decompressed zImage -> `Linux version 5.10.209 ... #1 Fri May 8 15:05:02 CST 2026` |
| SBOM: busybox 1.36.1 | yes | `BusyBox v1.36.1 (2025-07-17 12:15:18 UTC)` |
| SBOM: uClibc 1.0.50 | yes | `libuClibc-1.0.50.so` / `ld-uClibc-1.0.50.so` present |
| SBOM: U-Boot 2017.09 | yes | banner in decompressed U-Boot |
| SBOM: wpa_supplicant 2.9 | yes | `wpa_supplicant v2.9` in mtd3 payload |
| SBOM: mbed TLS 2.25.0 | yes | `mbed TLS 2.25.0` in `libmbedcrypto.so.6` |
| root md5crypt hash | validated | `openssl passwd -1 -salt CG4fBfiy rockchip` reproduces it exactly |
| FIT has `signature` nodes but nothing `required` | `fit-signature-not-enforced` (medium) | FIT parse confirms `algo=sha256,rsa2048`, `key-name-hint=dev`, `sign-images`, and **no** `required` property and **no** signature bytes |
| `home/config/priv.key` is a PEM private key | structural | `openssl pkey -text` -> RSA-2048 |

The FIT "not enforced" verdict agrees with the Memory Bank's stronger
conclusion (hash-only verification) and is reached from the same evidence.

## Wrong or misleading

1. **`--keys` reports nothing, on an image that ships a private key.**
   `home/config/priv.key` is an unencrypted PKCS#8 RSA-2048 key and
   `home/config/cert.pem` is its own certificate — verified by hashing both
   public halves, which are identical:
   `SHA256(cert pubkey) == SHA256(priv.key pubkey) == c78f025a23056963...`.
   mithril's `--keys` pass only inspects *public* keys (cert/SSH/pubkey blobs)
   for weakness; a PEM/`PRIVATE KEY` file is the `--secrets` pass's job, and
   it did report the file — but as an isolated structural key hit, not as
   "the key that matches the shipped certificate".
2. **14 of the 17 `--secrets` hits are mbedTLS test fixtures, not secrets.**
   Everything attributed to `lib/libmbedx509.so.1@<offset>` (8 PEM + 6 DER) is
   the upstream mbedTLS *test CA corpus* compiled into the library. Proven by
   the symbol table: those offsets carry `mbedtls_test_ca_key_ec_pem`,
   `mbedtls_test_ca_key_rsa_pem`, `mbedtls_test_ca_crt_*` as `GLOBAL OBJECT`
   symbols in `.rodata`. At `104380` the extracted text even contains
   `Proc-Type: 4,ENCRYPTED` / `DEK-Info: DES-EDE3-CBC,...` — the mbedTLS test
   passphrase fixture. These are **not** vendor key material and must not be
   reported as a leak. Of the remaining 3 hits, two are the same root md5crypt
   hash in two shadows, so the pass produced exactly **two** genuine findings.
3. **`uboot-console-interruptible` (medium) is a misjudgement here.**
   mithril flags `bootdelay=0` because the rule is `bootdelay >= 0`. Per
   U-Boot's `doc/README.autoboot`, a `bootdelay` of 0 is only interruptible if
   `CONFIG_ZERO_BOOTDELAY_CHECK` is defined; otherwise 0 is the *hardened*
   setting (negative is the other way to disable the check). Presenting
   `bootdelay=0` as an open console is backwards for a production image.

## Missed (the important part)

### "0 licenses" is literally true and compliance-relevant

mithril reports **0 licenses across 313 files**, and that is correct by its own
rule: no `LICENSE`, `COPYING`, `NOTICE`, `COPYRIGHT` or
`SPDX-License-Identifier` file exists anywhere in the extracted tree
(`find` returns nothing, `grep -rl 'SPDX-License-Identifier'` returns nothing).

But the image is unambiguously GPL-bearing: `bin/busybox` contains
`BusyBox is copyrighted by many authors between 1998-2015. / Licensed under
GPLv2. See source distribution for detailed copyright notices.` and the kernel
is Linux 5.10.209. No license text, no written offer, no source reference ships
in the image — the only pointer is that one BusyBox string. Worth recording as a
compliance observation, not a security one.

### The credential-bearing partition is not scanned at all

`--secrets` returns **0 secrets across 49 files** for
`eufy_fw.bin.extracted/0xf90000-jffs2/`, yet that tree contains the WiFi PSK
`<redacted-wifi-psk>` and the AWS access key id `<redacted-aws-key-id>` (both verified
present by `grep`, the key at offset `0x1598` of `eufy.db`).

Root cause, confirmed by reading `src/engine.cpp` and reproducing it:

- The content engine's "text-ish" gate samples only the **first 512 bytes** of
  each 4096-byte block and, if that sample looks binary, skips the **entire
  4096-byte block** (and, when consecutive blocks look binary, whole ranges).
- `eufy.db` is a fixed-slot structure with NUL padding, so the gate's 512-byte
  sample at offset 0 is mostly zeros, the block is judged non-textish, and the
  scan jumps to 0x1000 — stepping straight over a plaintext AWS key at 0x1598.

Minimal reproducer (kept as evidence, not in the tree):
a file of 512 NUL bytes followed by
`X-Amz-Credential=<redacted-aws-key-id>/...` yields **0 secrets**; move the same
string into the first 512 bytes and it is reported. A user-defined rule with the
same anchor+regex does not help, because the gate is upstream of the rule engine.

### Coverage is low across the whole image

Reproducing the gate arithmetic over the extracted tree: **19,284,551 of
136,819,594 bytes were scanned (14.1%)**. Whole-file coverage for the binaries
that matter:

| file | coverage |
|---|---|
| `app/baize_eufy` (4.3 MB) | 17.3% |
| decompressed kernel | 13.5% |
| `app/ai_eufy` | 10.9% |
| `wpa_supplicant` | 11.6% |
| `app/embdb_eufy` | 7.5% |

So "0 secrets / 6 components / 81 CVEs across 313 files" is a true statement
about what was *scanned*, and a misleading one about what was *present*.

### Boot pass needs moria's filenames to engage

`mithril --boot eufy_fw.bin` on the raw 16 MB image reports "no boot artifacts
found": the env parser only fires when the basename is exactly `uboot-env.txt`,
and the FIT analyzer needs an FDT at offset 0. That is a documented
moria-then-mithril workflow, not a bug — but it means pointing mithril at the
firmware alone silently yields nothing for the boot pass.

A related trap found while verifying: the extracted `0x3d0000-fit/fdt` and
`0x110000-fit/fdt` are the **kernel** DTBs, not the FIT structures, so they carry
no `/images` node and mithril reports no FIT posture for them. The FIT
structures had to be carved manually from the image (see `tools/fit/`), after
which the pass works and agrees with the Memory Bank.

## Kernel CVEs: 4,366 "applicable" is a version match, not a verdict

`--kernel-cves-full` lists **4,366 applicable** kernel CVEs and 31
"config unknown". The 4,366 are simply the kernel.org feed entries whose
affected range covers 5.10.209 — mithril has no config evidence, so it cannot
gate them. Confirmed that the config gate really has nothing to work with:

- No `IKCFG_ST` / `CONFIG_IKCONFIG` in the decompressed kernel.
- No kallsyms token table: the two apparent hits at `0x246818`/`0x248018` are
  identity sequences `(0,1,2,...,255)`, i.e. false positives, not
  `kallsyms_token_index`.
- None of mithril's built-in-only gate symbols exist (`io_uring_create`,
  `bpf_prog_load`, `create_user_ns`, `cgroup_attach_task`, `key_alloc`). Of 28
  sampled gate symbols only 3 appear as byte runs (`packet_rcv`, `key_alloc`,
  `keyring_alloc`), and with kallsyms absent these are incidental string
  matches, not symbol-table evidence.
- The shipped `.ko` set (`rga3`, `rknpu`, `mpp_vcodec`, `video_rkcif`,
  `video_rkisp`, `rockit`, sensor drivers) proves nothing about any gated
  subsystem.

So the honest reading: **kernel CVE status is unresolved**, not "4,366 holes".
Of the 16 KEV-listed entries, 7 are among the 31 curated config-gated checks
(Dirty Pipe, CVE-2021-22555, CVE-2024-1086, CVE-2022-0185, CVE-2022-2586,
CVE-2023-0386, CVE-2021-22600) and would need a config or a live target.

On the 2,313 entries with 2026 CVE ids: mithril's kernel feed is
*branch-aware* (per `docs/cve-join.md`, a fix backported into a later 5.10.x is
not reported for an earlier one), so an in-range entry does mean the fix is
absent from 5.10.209. The build string (`#1 Fri May 8 15:05:02 CST 2026`) does
not exempt them. The problem is not the dates — it is that **none of the 4,366
have been filtered by whether the vulnerable subsystem is compiled in**, so the
list describes kernel.org's backlog for this version, not this device's attack
surface. The top-EPSS entry (`CVE-2026-31431`, EPSS 0.981) is still
unverified for exactly that reason.

## Component CVEs worth acting on

81 total after the join. The ones that are real *for this build* rather than
CPE-range speculation, by component:

- **busybox 1.36.1** — 7. `CVE-2022-48174` (9.8) is **not** an awk bug: NVD
  describes a stack overflow in `ash.c:6030`, CWE-787 out-of-bounds write, with
  affected configuration "busybox up to **and including 1.36.1**". So this
  build is squarely in range, and it is an `ash` bug — and `ash` is what every
  `#!/bin/sh` script here runs on (`bin/sh` -> `busybox`). The reachable-shape
  concern is real but the input path is different from what a naive reading
  suggests: `script/wificonnect.sh:36` and `wificonnect_c.sh:36` pipe a live
  wpa_supplicant log stream (content influenced by nearby 802.11 frames) into
  `awk`, which is *not* `ash`; the `ash` exposure instead comes from every
  script that interpolates device-supplied strings unquoted — e.g.
  `write_to_flash.sh`'s `if [ -z $wpaSupplicantExist]` style constructs in
  `wificonnect.sh:29`, which is missing a space before `]`. Treat this as a
  live, unpatched `ash` CVE with several unquoted-interpolation call sites, and
  as the strongest component finding in the set.
- **wpa_supplicant 2.9** — 7. `CVE-2022-23303/23304` (9.8) are SAE
  (WPA3) bugs; `CVE-2023-52160` requires a WPA-Enterprise client config.
  The WiFi country/managed network setup decides whether any apply.
- **mbed TLS 2.25.0** — 26. 2.25 is old and unmaintained upstream. Note
  precisely **who uses it**: only `tools/webrtc_client` links
  `libmbedtls`/`libmbedcrypto`/`libmbedx509` (`readelf -d` on every binary in
  `app/`, `lib/`, `tools/`). `libeufysdk.so` imports `mbedtls_aes_*` and
  `mbedtls_sha*` symbols but has **no** `NEEDED` entry for any mbedTLS library
  (only `libc.so.0`, `ld-uClibc.so.1`), so in this image those calls are
  unresolved/stubbed — the crypto that actually runs lives in `webrtc_client`.
  This narrows the mbedTLS CVE exposure to the WebRTC signalling path.
- **u-boot 2017.09** — 40, all of which need specific `CONFIG_` features,
  image formats, or an accessible console to matter. This image has no RSA in
  U-Boot (independently reconfirmed: the decompressed payload contains
  `RSA` only inside two unrelated byte runs, zero `pkcs`/`libtomcrypt`/
  `mbedtls` strings, and one `Verified-boot requires CONFIG_FIT_SIGNATURE
  enabled` string that is the *"feature absent"* branch of U-Boot's own code).
- **uClibc 1.0.50** — 1 (`CVE-2016-6264`, 9.8, `iconv` stack overflow on
  malformed input).

## Reusable commands

```
mithril --fetch-db --with-kernel-feed          # once, networked
mithril -C out/ eufy_fw.bin.extracted/          # SBOM + CVE + boot + keys
mithril --kernel-cves-full --component-cves-full -j eufy_fw.bin.extracted/
mithril --boot tools/fit/boot-fit.fdt         # only after carving the FIT
mithril --rules extra.json --secrets DIR        # does NOT bypass the text gate
```

## Bottom line

Use mithril for the SBOM/CVE join and as a second opinion. Do **not** trust a
zero from `--secrets` on a slotted/binary-partition image, and do not quote
its `--keys` result as "no leaked keys" here — the shipped private key and the
config-partition credentials were all verified by hand because mithril could not
see them.
