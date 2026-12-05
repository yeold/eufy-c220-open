# release — building the public package

The working repository is **not** publishable: `memory-bank/` records the
credentials recovered from the vendor firmware verbatim, and `reports/` holds
bench dumps, room photos and voice samples. The public package is therefore
built from an allow-list, never by deleting things and hoping.

```sh
./tools/release/make_release.py --version 0.3.1          # -> dist/eufy-c220-open-0.3.1{,.tar.gz,.sha256}
```

What it does:

1. Copies `guides/`, `tools/` and `memory-bank/` (republished as `docs/`),
   skipping build output, local state and the private rule table. Build output is
   recognised by content, not by name: anything starting `\x7fELF` is skipped, so
   a binary that was committed to the working tree (`tools/audio/spk_ao`) cannot
   ride along.
2. Applies the redaction table, replacing recovered device material and the
   author's network with placeholders.
3. Writes `REDACTIONS.md` from the rules that actually fired, so the register
   cannot drift from reality.
4. Scans the assembled tree for forbidden patterns and **refuses to emit a
   package if any survived** - the check runs after every file exists, including
   the register.
5. Writes the tarball and its sha256.

The documents in this directory (`README.md`, `LICENSE`, `SECURITY.md`,
`CHANGELOG.md`) are written for the package *root* and copied there; they are not
also copied to `tools/release/`, where their relative links would not resolve.

The rule table is `tools/release/redactions.json`, which is git-ignored because
it contains the values being removed; `redactions.example.json` documents the
shape. Keeping it out of the script matters: a sanitizer that embeds its own
patterns ships the secrets inside the package whose job is to hide them.

## Publishing

Push the package, not the repository's history - the history still contains the
unredacted notes. The package is also kept as its own one-commit repository
(`../eufy-c220-open`, with a `.bundle` beside it), so publishing is a
`git remote add` and a push:

```sh
tar xzf eufy-c220-open-0.3.1.tar.gz
cd eufy-c220-open-0.3.1
git init -b main --object-format=sha256 && git add -A \
    && git commit -m "eufy-c220-open 0.3.1"
git remote add origin git@github.com:example/eufy-c220-open.git
git push -u origin main
```

The public GitHub repository is a **SHA-256** repository (that is what the
server advertises), and a SHA-1 history cannot be pushed into it - git stops
with "the receiving side does not support the repository's hashing algorithm".
There is no conversion, so the package repository has to be created with
`--object-format=sha256` from the start. `git fast-export | git fast-import`
re-creates an existing SHA-1 repository as SHA-256 with the same tree and the
same metadata (the commit id necessarily changes).

Verify the artifact before publishing:

```sh
sha256sum -c eufy-c220-open-0.3.1.tar.gz.sha256
tar xzf eufy-c220-open-0.3.1.tar.gz && cd eufy-c220-open-0.3.1
(cd tools/rtsp && go test ./...) && ./tools/ptz/build.sh && ./tools/audio/build_mic.sh \
    && ./tools/video/test_dn_logic.sh
```

`tools/video/build.sh` and `tools/audio/build.sh` need the extracted vendor
firmware for headers and libraries; they fail with an explicit message when `FW`
does not point at it. That is expected inside a release package - the tree is
deliberately not shipped there, only in the private repository (via Git LFS) -
and it is the reason those two tools' build scripts are not in the quickstart.
