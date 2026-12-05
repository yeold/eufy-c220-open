#!/usr/bin/env python3
"""make_release.py - build the public release tarball.

The working repository is deliberately not publishable: the memory bank records
the device credentials recovered from the vendor firmware verbatim, and reports/
holds bench dumps, room photos and voice samples. This script assembles a clean
tree from an explicit allow-list, applies a redaction table, refuses to emit a
package that still matches a forbidden pattern, and writes a tarball plus its
sha256.

    ./tools/release/make_release.py --version 0.1.0 --out /tmp/release

The redaction is *documented*, not silent: SECURITY.md in the package says what
was replaced and why, because a reader has to be able to tell the difference
between "the firmware leaks a PSK" and "we redacted a PSK".
"""

from __future__ import annotations

import argparse
import json
import hashlib
import os
import re
import shutil
import sys
import tarfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent

# Top-level directories/files copied into the package. Anything not listed is
# excluded on purpose - reports/ (personal + device artefacts), the vendor
# firmware and its extracted tree, and .git (whose history contains the secrets
# this script removes from the working tree).
INCLUDE_DIRS = ["guides", "tools"]
# memory-bank/ is republished under a neutral name with the secrets redacted.
DOC_SRC = "memory-bank"
DOC_DST = "docs"
# Not republished: how the package itself was built. A reader of docs/ wants the
# camera, not our release log, and that log names paths and digests of a tree
# they do not have.
DOC_SKIP = {"release-notes.md"}
# Written for the package root: the repo's own README carries the private
# warning, these are the publishable versions.
ROOT_FILES = ["README.md", "LICENSE", "SECURITY.md", "CHANGELOG.md"]
# Executable entry points that live at the repo root and are copied as-is, with
# the exec bit. make-card.sh is the turnkey path the README leads with, so it has
# to be present or the first instruction in the package fails.
ROOT_SCRIPTS = ["make-card.sh"]

# Files that are build output or local state, even inside an included directory.
SKIP_NAMES = {".DS_Store", "__pycache__"}
SKIP_SUFFIXES = {".pyc", ".o", ".swp", ".pem", ".der", ".key", ".crt", ".h264", ".ts",
                 ".nv12", ".jpg", ".png", ".wav", ".raw", ".bag"}
# Built binaries and other artefacts reproduced by the build.sh next to them.
SKIP_TOOLS = {
    "tools/ptz/ptz_bin", "tools/audio/spk_alsa", "tools/audio/spk_bin", "tools/audio/mic_udp",
    "tools/audio/ctl_probe", "tools/video/vid_probe", "tools/video/venc_probe",
    "tools/video/v4l2_probe", "tools/video/aiq_probe", "tools/video/mpi_probe",
    "tools/video/mpi_vi", "tools/video/media_enum", "tools/video/ts_test",
    "tools/rtsp/c220rtsp", "tools/console-card/c220_talk-*.tar.gz",
}

# Ordered exactly as written; each is applied once to the original text, so one
# rule's output can never feed another rule.
# Each rule is (pattern, replacement, public label or None). A rule that removes a
# secret must carry a label: the register is published, so spelling the value out
# there would put it back - the register says what was hidden, not what it was.
# The rule table is *data*, and it lives in a file that is never published: it
# holds the very values it removes, so keeping it in this script would have
# shipped the secrets inside the package whose job is to hide them.
# tools/release/redactions.json is git-ignored; redactions.example.json shows the
# shape. Override with C220_RELEASE_RULES when releasing from another checkout.
RULES_FILE = Path(os.environ.get("C220_RELEASE_RULES", REPO / "tools/release/redactions.json"))


def load_rules(path: Path) -> tuple[list, list]:
    if not path.exists():
        raise SystemExit(
            f"missing rule table: {path}\n"
            "It is private (git-ignored) because it contains the values being redacted.\n"
            "Copy tools/release/redactions.example.json to it and fill in the real table."
        )
    cfg = json.loads(path.read_text())
    rules = [(r["pattern"], r["replacement"], r.get("label")) for r in cfg["redactions"]]
    return rules, list(cfg["forbidden"])


def build_rules(rules):
    """Compile the redaction table into one alternation, order preserved."""
    parts, repls = [], []
    for pattern, replacement, *_label in rules:
        parts.append(f"(?P<r{len(repls)}>{pattern})")
        repls.append(replacement)
    combined = re.compile("|".join(parts), re.M)
    return combined, repls


def redact(text: str, rx, repls, tally: dict) -> tuple[str, int]:
    count = 0

    def sub(m: re.Match) -> str:
        nonlocal count
        count += 1
        for i, repl in enumerate(repls):
            if m.group(f"r{i}") is not None:
                tally[i] = tally.get(i, 0) + 1
                return repl
        return m.group(0)

    return rx.sub(sub, text), count


def wanted(rel: Path) -> bool:
    name = rel.name
    if name in SKIP_NAMES or rel.suffix in SKIP_SUFFIXES:
        return False
    if str(rel) in SKIP_TOOLS:
        return False
    if str(rel).startswith("tools/release/dist"):
        return False
    # The documents in tools/release/ are written for the package *root* and are
    # copied there by ROOT_FILES. A second copy under tools/release/ would carry
    # the same text with its relative links resolved from the wrong directory
    # (guides/... and tools/... both break), so it is not copied.
    if str(rel) in {"tools/release/README.md", "tools/release/LICENSE",
                    "tools/release/CHANGELOG.md", "tools/release/SECURITY.md"}:
        return False
    # The private rule table holds the values being removed; the shipped example
    # documents its shape without them.
    if rel.name == "redactions.json":
        return False
    return True


def is_elf(path: Path) -> bool:
    """Build output, whatever its name: the build.sh beside it reproduces it.

    Needed because a binary can be *tracked* (tools/audio/spk_ao was committed
    early on) and a name list alone then ships a 10 KB ARM executable that nobody
    can use on another machine.
    """
    try:
        with path.open("rb") as fh:
            return fh.read(4) == b"\x7fELF"
    except OSError:
        return True  # unreadable: not something to publish


def copy_tree(dst: Path, rx, repls, tally: dict) -> tuple[int, int]:
    """Copy the allow-list into dst, redacting text files. Returns (files, hits)."""
    files, hits = 0, 0
    for d in INCLUDE_DIRS:
        src_dir = REPO / d
        for dirpath, dirnames, filenames in os.walk(src_dir):
            dirnames[:] = [x for x in dirnames if x not in SKIP_NAMES]
            for fn in sorted(filenames):
                src = Path(dirpath) / fn
                rel = src.relative_to(REPO)
                if not wanted(rel) or is_elf(src):
                    continue
                out = dst / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                try:
                    text = src.read_text()
                except (UnicodeDecodeError, ValueError):
                    shutil.copy2(src, out)  # binary (FDT blobs, keys-as-data)
                    files += 1
                    continue
                new, n = redact(text, rx, repls, tally)
                out.write_text(new)
                out.chmod(src.stat().st_mode | 0o644)
                hits += n
                files += 1

    # memory-bank -> docs, redacted
    for src in sorted((REPO / DOC_SRC).rglob("*.md")):
        rel = src.relative_to(REPO / DOC_SRC)
        if rel.name in DOC_SKIP:
            continue
        out = dst / DOC_DST / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        new, n = redact(src.read_text(), rx, repls, tally)
        out.write_text(new)
        hits += n
        files += 1

    for name in ROOT_FILES:
        src = HERE / name
        if not src.exists():
            continue
        new, n = redact(src.read_text(), rx, repls, tally)
        (dst / name).write_text(new)
        hits += n
        files += 1

    for name in ROOT_SCRIPTS:
        src = REPO / name
        if not src.exists():
            raise SystemExit(f"missing root script: {src}")
        new, n = redact(src.read_text(), rx, repls, tally)
        out = dst / name
        out.write_text(new)
        out.chmod(0o755)
        hits += n
        files += 1
    return files, hits


def check(dst: Path, forbidden) -> list[str]:
    """Fail-closed scan of the assembled tree."""
    problems = []
    for path in dst.rglob("*"):
        if not path.is_file():
            continue
        try:
            text = path.read_text()
        except UnicodeDecodeError:
            continue
        for pat in forbidden:
            for m in re.finditer(pat, text, re.I):
                line = text[: m.start()].count("\n") + 1
                problems.append(f"{path.relative_to(dst)}:{line}: {pat} -> {m.group(0)!r}")
    return problems


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", default="0.1.0")
    ap.add_argument("--out", default=str(REPO / "tools/release/dist"))
    args = ap.parse_args()

    rules, forbidden = load_rules(RULES_FILE)
    rx, repls = build_rules(rules)
    out_dir = Path(args.out).resolve()
    pkg = out_dir / f"eufy-c220-open-{args.version}"
    if pkg.exists():
        shutil.rmtree(pkg)
    pkg.mkdir(parents=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    tally: dict[int, int] = {}
    files, hits = copy_tree(pkg, rx, repls, tally)
    print(f"copied {files} files, {hits} redactions applied")

    # The register is published too, and the scan covers it: deriving it from the
    # real hit counts is also what keeps it honest about what fired.
    write_register(pkg, tally, rules)

    problems = check(pkg, forbidden)
    if problems:
        print(f"\nREFUSING to publish: {len(problems)} forbidden match(es)", file=sys.stderr)
        for p in problems[:40]:
            print("  " + p, file=sys.stderr)
        return 1

    write_tarball(pkg, files)
    return 0


def write_register(pkg: Path, tally: dict, rules) -> None:
    lines = ["# Redaction register", "",
             "Generated by `tools/release/make_release.py` — every rule the packager applied and",
             "how many times it fired. `0` means the rule is in the table but this tree never",
             "contained that value; the rule stays so a future file cannot reintroduce it.", "",
             "| rule | replacement | hits |", "|---|---|---|"]
    for i, rule in enumerate(rules):
        pattern, replacement = rule[0], rule[1]
        # A rule that hides a secret publishes its label, never the pattern: the
        # register ships in the package, so writing the value here would undo it.
        shown = rule[2] if len(rule) > 2 else pattern.replace("|", "\\|")
        lines.append(f"| {shown} | `{replacement}` | {tally.get(i, 0)} |")
    lines += ["", "Forbidden patterns are scanned after redaction and abort the build, so a package",
              "that exists has none of them left. `SECURITY.md` explains why each value is",
              "sensitive; `docs/decisions/0001-scope-and-disclosure.md` is the original decision", "to record them verbatim in the private working copy.", ""]
    (pkg / "REDACTIONS.md").write_text("\n".join(lines))


def write_tarball(pkg: Path, files: int) -> Path:
    out_dir = pkg.parent
    tarball = out_dir / f"{pkg.name}.tar.gz"
    with tarfile.open(tarball, "w:gz") as tf:
        tf.add(pkg, arcname=pkg.name)
    digest = hashlib.sha256(tarball.read_bytes()).hexdigest()
    (out_dir / f"{pkg.name}.tar.gz.sha256").write_text(f"{digest}  {tarball.name}\n")
    print(f"\n{tarball}\n{digest}  {tarball.name}")
    print(f"{files} files, {sum(1 for _ in pkg.rglob('*') if _.is_file())} entries")
    return tarball


if __name__ == "__main__":
    sys.exit(main())
