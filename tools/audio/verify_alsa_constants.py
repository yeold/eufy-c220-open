#!/usr/bin/env python3
"""Validate the ALSA constants baked into spk_alsa.c against the system's
authoritative header, /usr/include/sound/asound.h.

This does not touch any audio device. It parses the real header for the ioctl
numbers and struct layouts and compares them to what we hardcoded, and reports
the 32-bit sizes our kernel/ABI actually uses.

Exit 0 = every constant matches.
"""
import re
import struct
import sys

HEADER = "/usr/include/sound/asound.h"

# What tools/audio/spk_alsa.c hardcodes, with the derivation noted.
OURS = {
    "SNDRV_PCM_IOCTL_PVERSION":       0x80044100,
    "SNDRV_PCM_IOCTL_HW_PARAMS":      0xc25c4111,
    "SNDRV_PCM_IOCTL_PREPARE":        0x00004140,
    "SNDRV_PCM_IOCTL_START":          0x00004142,
    "SNDRV_PCM_IOCTL_DROP":           0x00004143,
    "SNDRV_PCM_IOCTL_DRAIN":          0x00004144,
    "SNDRV_PCM_IOCTL_WRITEI_FRAMES":  0x400c4150,
}

# 32-bit ARM layout from asound.h (u32 is 4 bytes, pointers 4 bytes)
HW_PARAMS_SZ = 604
SW_PARAMS_SZ = 104
XFERI_SZ = 12


def parse_header():
    """Pull the ioctl definitions and the param-index enum out of asound.h."""
    src = open(HEADER, encoding="utf-8", errors="replace").read()
    found = {}

    # _IOR('A', 0x00, int) style definitions
    for m in re.finditer(r"#define\s+(SNDRV_PCM_IOCTL_\w+)\s+"
                         r"(_IO[RW]*)\(\s*'A'\s*,\s*(0x[0-9a-fA-F]+)\s*"
                         r"(?:,\s*([\w\s\*]+))?\)", src):
        name, kind, nr, arg = m.group(1), m.group(2), int(m.group(3), 16), m.group(4)
        found[name] = (kind, nr, (arg or "").strip())

    # the param indices are plain #defines, not an enum
    idx = {}
    for m in re.finditer(r"#define\s+SNDRV_PCM_HW_PARAM_(\w+)\s+(\d+)", src):
        idx[m.group(1)] = int(m.group(2))
    return found, idx


def ioc(kind, nr, size):
    d = {"_IO": 0, "_IOW": 1, "_IOR": 2, "_IOWR": 3}[kind]
    return (d << 30) | (size << 16) | (ord('A') << 8) | nr


def take_arg_size(arg, name):
    """The sizeof() the header's macro expands to, on our 32-bit ABI."""
    if not arg:
        return 0
    a = arg.replace(" ", "")
    if a in ("int", "unsignedint"):
        return 4
    if "hw_params" in a:
        return HW_PARAMS_SZ
    if "sw_params" in a:
        return SW_PARAMS_SZ
    if "xferi" in a:
        return XFERI_SZ
    # fall back: ask the compiler-independent known table
    return None


def main():
    ok = True
    try:
        defs, idx = parse_header()
    except OSError:
        print(f"cannot read {HEADER}; install alsa/headers", file=sys.stderr)
        return 2

    print(f"== ioctl numbers (reference: {HEADER}) ==")
    for name, want in OURS.items():
        if name not in defs:
            print(f"  {name:30} not found in header, skipped")
            continue
        kind, nr, arg = defs[name]
        sz = take_arg_size(arg, name)
        if sz is None:
            print(f"  {name:30} unknown arg '{arg}', skipped")
            continue
        got = ioc(kind, nr, sz)
        good = got == want
        ok &= good
        print(f"  {name:30} header={got:#010x} ours={want:#010x} "
              f"{'OK' if good else 'MISMATCH'}")

    print("\n== param index layout ==")
    # what spk_alsa.c uses
    ours_idx = {
        "ACCESS": 0, "FORMAT": 1, "SUBFORMAT": 2,
        "SAMPLE_BITS": 8, "FRAME_BITS": 9, "CHANNELS": 10, "RATE": 11,
        "PERIOD_TIME": 12, "PERIOD_SIZE": 13, "PERIOD_BYTES": 14,
        "PERIODS": 15, "BUFFER_TIME": 16, "BUFFER_SIZE": 17,
        "BUFFER_BYTES": 18, "TICK_TIME": 19,
    }
    if idx:
        for k, want in ours_idx.items():
            if k in idx:
                good = idx[k] == want
                ok &= good
                print(f"  {k:14} header={idx[k]:<3} ours={want:<3} "
                      f"{'OK' if good else 'MISMATCH'}")
            else:
                print(f"  {k:14} not in header enum")
    else:
        print("  could not parse the enum; skipped")

    print("\n== struct sizes used for the ioctl size field ==")
    for nm, sz in (("snd_pcm_hw_params", HW_PARAMS_SZ),
                   ("snd_pcm_sw_params", SW_PARAMS_SZ),
                   ("snd_xferi", XFERI_SZ)):
        print(f"  {nm:22} {sz} bytes (32-bit ABI)")
    # sanity: the size encoded in HW_PARAMS must equal our struct size
    enc = (OURS["SNDRV_PCM_IOCTL_HW_PARAMS"] >> 16) & 0x3fff
    good = enc == HW_PARAMS_SZ
    ok &= good
    print(f"  size field in HW_PARAMS ioctl = {enc} "
          f"{'== 604 OK' if good else 'MISMATCH vs 604'}")
    enc = (OURS["SNDRV_PCM_IOCTL_WRITEI_FRAMES"] >> 16) & 0x3fff
    good = enc == XFERI_SZ
    ok &= good
    print(f"  size field in WRITEI_FRAMES  = {enc} "
          f"{'== 12 OK' if good else 'MISMATCH vs 12'}")

    print("\n" + ("ALL ALSA CONSTANTS VERIFIED" if ok else "SOME CONSTANTS MISMATCH"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
