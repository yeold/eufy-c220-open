#!/usr/bin/env python3
"""Check that every command a device script calls actually exists on the camera.

The camera's rootfs is a trimmed 118-applet busybox with a very incomplete set of
symlinks. `uname`, `tail` and `head` are simply NOT there, so a script that calls
them fails at runtime with "not found" and the operator finds out only by reading
a log on an SD card.

Usage: python3 check_script_cmds.py <script.sh> [more.sh]

Reads the applet name table out of the shipped busybox and the command symlinks
in the extracted rootfs, then flags any command the script invokes that is
neither a builtin, a symlinked tool, nor an in-script function.
"""
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# The extracted firmware is not published (it is the vendor's), so the release
# package has no tree to check against. C220_FW points this at one; without it
# the check cannot run and says so instead of failing the staging.
FW = os.environ.get('C220_FW') or os.path.join(REPO, 'eufy_fw.bin.extracted')
ROOTFS = os.path.join(FW, '0x5a0000-squashfs')
HOME = os.path.join(FW, '0x6f0000-squashfs')
COMMON = os.path.join(FW, '0x60000-squashfs')
BUSYBOX = os.path.join(ROOTFS, 'bin', 'busybox')
EXIT_UNVERIFIABLE = 3

# POSIX sh / busybox-ash keywords and builtins: not looked up on PATH.
BUILTINS = {
    'if', 'then', 'else', 'elif', 'fi', 'for', 'while', 'until', 'do', 'done',
    'case', 'esac', 'in', 'function', 'return', 'exit', 'break', 'continue',
    'local', 'export', 'readonly', 'unset', 'shift', 'set', 'trap', 'eval',
    'exec', 'source', '.', ':', 'true', 'false', 'test', '[', ']', 'echo',
    'printf', 'read', 'cd', 'pwd', 'umask', 'wait', 'times', 'type', 'ulimit',
    'command', 'let', 'getopts', 'alias', 'unalias', 'hash', 'jobs', 'fg', 'bg',
    'kill', 'sleep', 'sh', 'ash', 'busybox',
}


def busybox_applets():
    """Return the set of applet names compiled into this busybox."""
    data = open(BUSYBOX, 'rb').read()
    start = data.find(b'\x00ascii\x00')
    if start < 0:
        raise SystemExit('could not locate the applet name table')
    chunk = data[start:start + 3000]
    names = set()
    for n in chunk.split(b'\x00'):
        if not n or len(n) > 24:
            continue
        try:
            s = n.decode('ascii')
        except UnicodeDecodeError:
            continue
        if s.replace('-', '').isalpha():
            names.add(s)
    return names


def rootfs_tools():
    """Return every command name available on the device.

    Covers the rootfs tool dirs and the /home partition, because app.sh puts
    /home/tools on PATH (iwpriv, and wificonnect.sh lives in /home/script).
    """
    found = set()
    for base, dirs in ((ROOTFS, ('bin', 'sbin', 'usr/bin', 'usr/sbin')),
                       (HOME, ('tools', 'script', 'app', 'appfs')),
                       # mtd3 "common" mounts at /wbin; holds wpa_supplicant
                       (COMMON, ('', 'bin', 'sbin', 'usr/bin', 'usr/sbin'))):
        for d in dirs:
            p = os.path.join(base, d)
            if not os.path.isdir(p):
                continue
            for e in os.listdir(p):
                found.add(e)
    return found


def script_commands(path):
    """Yield (lineno, command) for each command position in the script."""
    funcs = set()
    text = open(path, encoding='utf-8', errors='replace').read().splitlines()
    # first pass: names defined as functions, so we don't flag them
    for line in text:
        m = re.match(r'^\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(\)\s*\{?', line)
        if m:
            funcs.add(m.group(1))
        m = re.match(r'^\s*function\s+([A-Za-z_][A-Za-z0-9_]*)', line)
        if m:
            funcs.add(m.group(1))

    for i, line in enumerate(text, 1):
        s = line.strip()
        if not s or s.startswith('#'):
            continue
        # strip comments that are not inside quotes (crude but adequate here)
        s = re.sub(r'\s+#.*$', '', s)
        # Blank out quoted spans so a '|' or '(' inside a string is not mistaken
        # for a command separator ("... | iq.sh v1 ===" produced a false hit).
        s = re.sub(r"'[^']*'", "''", s)
        s = re.sub(r'"[^"]*"', '""', s)
        # Blank out arithmetic/command substitutions: "$((attempt + 1))" was
        # being split on '(' and reported as a missing command named "attempt".
        s = re.sub(r'\$\(\([^)]*\)\)', '$ARITH', s)
        s = re.sub(r'\$\([^)]*\)', '$SUB', s)
        s = re.sub(r'`[^`]*`', '$BT', s)
        # A bare assignment is not a command invocation.
        s = re.sub(r'^\s*[A-Za-z_][A-Za-z0-9_]*=', 'ASSIGN=', s)
        # command positions: start of line, and after ; && || | ( { !
        for seg in re.split(r'(?:;|&&|\|\||\||\()\s*', s):
            seg = seg.strip().lstrip('{!').strip()
            if not seg:
                continue
            word = seg.split()[0]
            word = word.strip('"\'')
            if not word or word in BUILTINS or word in funcs:
                continue
            if re.match(r'^[A-Za-z_][A-Za-z0-9_./-]*$', word):
                yield i, word


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    if not os.path.exists(BUSYBOX):
        print(f'SKIP: no extracted firmware at {FW} - cannot check the scripts '
              f'against the device busybox. Set C220_FW=<tree> to enable it.',
              file=sys.stderr)
        return EXIT_UNVERIFIABLE
    applets = busybox_applets()
    tools = rootfs_tools()
    known = applets | tools

    bad = 0
    for script in sys.argv[1:]:
        if not os.path.isfile(script):
            raise SystemExit(f'no such script: {script}')
        for lineno, cmd in script_commands(script):
            base = os.path.basename(cmd)
            if base in known:
                continue
            # absolute path into a directory that exists on the device?
            if cmd.startswith('/'):
                rel = cmd.lstrip('/')
                if os.path.exists(os.path.join(ROOTFS, rel)):
                    continue
            print(f'{script}:{lineno}: MISSING on device: {cmd}', file=sys.stderr)
            bad += 1

    if bad:
        print(f'\n{bad} missing command(s) - these would fail at runtime.',
              file=sys.stderr)
        return 1
    print(f'OK: every command exists on the device '
          f'({len(applets)} applets, {len(tools)} tool entries)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
