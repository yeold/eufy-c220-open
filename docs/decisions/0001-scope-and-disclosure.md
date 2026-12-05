# 0001 - Scope of analysis and handling of recovered secrets

Last updated: 2026-11-01

## Context
Static analysis of `eufy_fw.bin` recovered material that would be sensitive if it
belonged to a live deployment:
- WiFi SSID `<redacted-ssid>` and PSK `<redacted-wifi-psk>`
- Device serial `<redacted-serial>`, DID/UID `<redacted-did>`
- Room name `<room>`, LAN IP `192.168.1.50`
- A pre-signed S3 URL containing AWS access key id `<redacted-aws-key-id>`,
  a signed-URL signature, and a 64-hex account/device token pair
- An unencrypted RSA-2048 private key plus its (expired) certificate
- Root MD5-crypt password hash, cracked to `rockchip`

## Options considered
1. **Omit all recovered values.** Safest, but destroys the value of the analysis:
   the point is to prove *what leaks from a shipped firmware image*.
2. **Record verbatim in the Memory Bank.** Preserves reproducibility; the
   credential material is already public in the firmware itself.
3. **Record with redaction markers and a note.**
4. **Record verbatim but never reuse.** Selected.

## Decision
Record the findings verbatim, because they are already contained in a firmware
image distributed to every owner of this product - the leak is the vendor's, not
something this analysis created. Two hard rules:

- **Do not use** any recovered credential, key, or token against any service,
  device, or account. No network requests to eufylife.com, no AWS calls, no
  WiFi association attempts.
- **Do not copy** the private key or password hash into any other repository,
  ticket, or paste.

## Consequences
- The Memory Bank is now itself sensitive. It must not be pushed to a public
  remote.
- If this analysis is later shared, the secret-bearing sections should be
  redacted first, and the redaction itself documented.
- The MD5-crypt crack (`rockchip`) and the shipped private key are worth
  reporting to Anker as a vulnerability disclosure, independently of this repo.

## Amendment 2026-11-01
This working directory is **not** a git repository (`git status` reports
"not a git archive"), so there is no local history or remote that could leak the
material. That reduces the risk but does not change the rules above.

Two additions from the second session:

- The WiFi PSK `<redacted-wifi-psk>` and AWS access key id
  `<redacted-aws-key-id>` live in the **mtd13 `config` partition**, not only in
  the mtd10 JFFS2 log partition as originally recorded. Both were confirmed in
  `fw[0xff0088:]` (SSID), `fw[0xff00c8:]` (PSK) and `fw[0xff0a08:]` (DID), and
  in `eufy.db`/`eufy-back.db`.
- `libmbedx509.so.1` contains the upstream mbedTLS **test CA corpus** including
  a DES-EDE3-CBC-encrypted test key. These are public upstream fixtures with no
  confidentiality value and must **not** be treated as leaked vendor material,
  nor reported as such to the vendor.

## Amendment 2026-12-05 - the firmware is now in the repository
This working directory *is* a git repository now, and the input artifact plus the
tree extracted from it are committed to it through Git LFS (`eufy_fw.bin`,
`eufy_fw.bin.extracted/`; see `.gitattributes`). That does not relax anything
above, it extends the same rule:

- **The remote must stay private.** `origin` is `sshgit.example.org:2222` (the
  owner's own server). The "never a public remote" rule now covers the 63 MB of
  firmware bytes, not just the notes - a public mirror of this repo would
  republish the WiFi PSK, the DID, the signed S3 URL and the shipped RSA key.
- **It is not a contradiction of "do not copy the private key".** The key was
  already inside `eufy_fw.bin` before this commit; LFS only moves the same bytes
  into the same repo. The rule still forbids copying them anywhere else.
- The release packaging allow-list already excludes both paths, so the published
  package is unchanged.
