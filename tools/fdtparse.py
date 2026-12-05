#!/usr/bin/env python3
"""Minimal FDT parser.

dtc / fdtget / fdtdump are NOT installed in this environment, so this script is
the working substitute. It parses the flattened device tree at offset 0 of a
file and prints the node tree with every property. Large or non-printable
properties are shown as a byte count instead of a value.

Usage: python3 tools/fdtparse.py <fdt-file> [more-fdt-files...]
"""
import struct
import sys


def parse(d):
    """Return a list of [path, nodename, {prop: bytes}] in depth-first order."""
    # Header field order after boot_cpuid_phys is: size_dt_strings, size_dt_struct.
    magic, tot, off_s, off_st, off_m, ver, lcv, boot, sz_s, sz_st = \
        struct.unpack('>10I', d[:40])
    if magic != 0xd00dfeed:
        raise SystemExit(f'not an FDT: magic {magic:#x}')
    if off_s + sz_st > len(d) or off_st + sz_s > len(d):
        raise SystemExit(f'FDT header exceeds file: {len(d)} bytes')
    c = d[off_s:off_s + sz_st]
    strings = d[off_st:off_st + sz_s]
    p = 0
    stack = []
    nodes = []
    while p + 4 <= len(c):
        tok = struct.unpack('>I', c[p:p + 4])[0]
        p += 4
        if tok == 1:                                   # FDT_BEGIN_NODE
            e = c.index(b'\0', p)
            name = c[p:e].decode('latin-1')
            p = (e + 1 + 3) & ~3
            stack.append(name)
            path = '/' + '/'.join([s for s in stack if s])
            nodes.append([path, name, {}])
        elif tok == 2:                                 # FDT_END_NODE
            stack.pop()
        elif tok == 3:                                 # FDT_PROP
            ln, noff = struct.unpack('>II', c[p:p + 8])
            p += 8
            val = c[p:p + ln]
            p = (p + ln + 3) & ~3
            nm = strings[noff:strings.index(b'\0', noff)].decode('latin-1')
            nodes[-1][2][nm] = val
        elif tok == 4:                                 # FDT_NOP
            pass
        elif tok == 9:                                 # FDT_END
            break
    return nodes


def show(v):
    """Render a property value for humans."""
    if len(v) > 48:
        return f'<{len(v)} bytes>'
    s = v.rstrip(b'\0')
    if s and all(32 <= b < 127 for b in s):
        return repr(s.decode('ascii'))
    if len(v) >= 4 and len(v) % 4 == 0:
        return str([struct.unpack('>I', v[i:i + 4])[0] for i in range(0, len(v), 4)])
    return v.hex()


def main(argv):
    for f in argv[1:]:
        print(f'### {f}')
        for path, _name, props in parse(open(f, 'rb').read()):
            print(path)
            for k, v in props.items():
                print(f'    {k}: {show(v)}')
        print()


if __name__ == '__main__':
    main(sys.argv)
