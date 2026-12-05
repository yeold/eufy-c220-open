Security and disclosure
=======================

This repository is interoperability work on a device the author owns. It
publishes *findings* about the vendor firmware, not the firmware, and not
anything that could be used against somebody else's camera.

Reporting
---------

If you find a problem in these tools — a crash, a way to make a camera reboot,
a path that writes outside the SD card, anything that could damage hardware —
open an issue describing the version (see `CHANGELOG.md`), the tool, and what
you observed. Hardware-damaging paths get fixed first and the issue may stay
private until a fix ships.

Vulnerabilities in the *vendor* product should go to Anker/eufy, not here. Some
are described below because they are already in the shipped image and every
owner should know; none of them were reported by way of exploiting anybody's
device.

What was found in the shipped firmware
--------------------------------------

Recording these is the point of the analysis: they are present in an image
distributed to every owner of this camera model, not created by this work.

- A **root MD5-crypt password hash** in `/etc/passwd`, cracked to a short
  dictionary word. Whatever else is true, unauthenticated physical access plus a
  web-searchable password is not a security boundary.
- An **unencrypted RSA-2048 private key** and its certificate, shipped in the
  filesystem.
- A **WiFi PSK, device serial, DID and a pre-signed S3 URL containing an AWS
  access key id** in the `config` (mtd13) and JFFS2 log (mtd10) partitions.
- The device's own update script takes **both the signing key and the verifier
  from the SD card**, which is what makes the update path in `tools/sdupdate/`
  possible — and means the signature check protects nothing against local access.

Two rules this project follows, and asks you to follow:

1. **Do not use** a recovered credential, key or token against any service,
   device or account.
2. **Do not contact** eufy/Anker cloud endpoints with them.

The vendor's mbedTLS build also contains the upstream **test CA corpus**,
including an encrypted test key. Those are public upstream fixtures, not leaked
vendor material, and should not be reported as such.

What was redacted for this release
----------------------------------

The working repository keeps the recovered values verbatim (that is what makes
the analysis checkable); this package does not. `tools/release/make_release.py`
applies a fixed table and **fails the build** if a forbidden pattern survives.
`REDACTIONS.md` lists every rule and every hit, so a reader can tell exactly what
was replaced.

Nothing else was altered: code, comments and analysis text are as written. Where
a document discusses the leaked PSK, it now discusses a placeholder in the same
sentence — the finding is intact, the value is not.
