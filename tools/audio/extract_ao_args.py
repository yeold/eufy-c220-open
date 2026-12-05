#!/usr/bin/env python3
"""Extract how baze_eufy calls the Rockchip MPI AO API, so a speaker helper can
be written against the real argument shapes instead of guessed ones.

We have librockit.so's exported symbols but not Rockchip's headers. The call
sites in baize_eufy give us: how many args, which are immediates, and the string
literals each call is logged with.
"""
import re
import subprocess
import sys

BIN = ("/home/user/repos/eufy-c220-open-dev/eufy_fw.bin.extracted/0x6f0000-squashfs"
       "/app/baize_eufy")

WANT = [
    "RK_MPI_SYS_Init", "RK_MPI_SYS_Exit",
    "RK_MPI_AO_SetVolume", "RK_MPI_AO_GetVolume", "RK_MPI_AO_SetMute",
    "RK_MPI_AO_SetChnAttr", "RK_MPI_AO_EnableChn", "RK_MPI_AO_DisableChn",
    "RK_MPI_AO_SendFrame", "RK_MPI_AO_WaitEos", "RK_MPI_AO_ClearChnBuf",
    "RK_MPI_AO_QueryFileStatus", "RK_MPI_AO_SetTrackMode",
]

INS_RE = re.compile(r"^\s*([0-9a-f]+):\s+[0-9a-f]+\s+(\S+)\s*(.*)$")


def main():
    dis = subprocess.run(["objdump", "-d", "-j", ".text", BIN],
                         capture_output=True, text=True).stdout
    lines = dis.splitlines()

    calls = {}
    for i, ln in enumerate(lines):
        m = re.search(r"bl\s+[0-9a-f]+\s+<(\w+)", ln)
        if not m or m.group(1) not in WANT:
            continue
        name = m.group(1)
        addr = int(ln.split(":")[0], 16)
        ctx = []
        for k in range(max(0, i - 14), i):
            mm = INS_RE.match(lines[k])
            if mm:
                ctx.append(f"{mm.group(2)} {mm.group(3).split('@')[0].strip()}")
        calls.setdefault(name, []).append((addr, ctx))

    found = {k: v for k, v in calls.items()}
    missing = [w for w in WANT if w not in found]

    print(f"requested {len(WANT)} MPI symbols, found call sites for {len(found)}\n")
    for name in WANT:
        if name not in calls:
            print(f"### {name}: NO CALL SITE")
            continue
        sites = calls[name]
        print(f"### {name}  ({len(sites)} site(s))")
        for addr, ctx in sites[:2]:
            argsetup = [c for c in ctx
                        if re.match(r"mov[swt]?e?q?s?\s+r[0-3],", c)]
            print(f"  @{addr:#08x}")
            for c in argsetup[-6:]:
                print(f"      {c}")
        print()

    # who logs AO failures?
    print("### AO-related log strings in the binary")
    d = open(BIN, "rb").read()
    for m in re.finditer(rb"[ -~]{6,}", d):
        s = m.group()
        if b"AO_" in s or b"Ao_" in s or b"ao_set" in s or b"SetVolume" in s:
            try:
                print("   ", s.decode("ascii")[:100])
            except UnicodeDecodeError:
                pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
