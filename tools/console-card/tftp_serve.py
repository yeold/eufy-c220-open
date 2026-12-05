#!/usr/bin/env python3
"""Minimal read-only TFTP server, for pushing files to the camera.

The camera's busybox has a tftp *client* but no nc/wget/base64, and its rootfs
is read-only, so the LAN is the only way to drop a freshly built binary into
/tmp without pulling the SD card out of the device.

Usage:
    sudo ./tftp_serve.py <dir> [port]        # serve files from <dir>

Then on the device:
    tftp -g -l /tmp/ptz_new -r ptz_bin 192.168.1.10   (busybox syntax)
    # or: tftp -g 192.168.1.10 -r ptz_bin -l /tmp/ptz_new

Read-only by design: only RRQ is implemented, paths are confined to <dir>,
and nothing is ever written to the filesystem being served from.
"""
import os
import socket
import threading
import struct
import sys
import time

BLOCK = 512
OP_RRQ, OP_DATA, OP_ACK, OP_ERROR = 1, 3, 4, 5


def serve_one(root, request, addr, sock):
    # Each transfer gets its OWN socket bound to an ephemeral port (see main):
    # several threads calling recvfrom on the shared port-69 socket steal each
    # other's ACKs, and one abandoned transfer then breaks every later one.
    # request: opcode(2) filename 0 mode 0 [opt 0 val 0]...
    parts = request[2:].split(b"\x00")
    name = parts[0].decode("utf-8", "replace")
    safe = os.path.basename(name)
    path = os.path.join(root, safe)
    if not os.path.isfile(path):
        sock.sendto(struct.pack("!HH", OP_ERROR, 1) + b"not found\x00", addr)
        print(f"  {addr[0]}: RRQ {name!r} -> not found", flush=True)
        return

    data = open(path, "rb").read()

    # RFC 2348 blksize: without it every 512-byte block costs a round trip and a
    # 12 MB binary crawls at ~6 KB/s. busybox tftp mode is parts[1], options follow.
    opts = {}
    i = 2
    while i + 1 < len(parts) and parts[i]:
        opts[parts[i].decode("utf-8", "replace").lower()] = parts[i + 1].decode("utf-8", "replace")
        i += 2
    blk = BLOCK
    if "blksize" in opts:
        try:
            blk = max(512, min(65464, int(opts["blksize"])))
        except ValueError:
            blk = BLOCK

    if "blksize" in opts:
        oack = struct.pack("!H", 6) + b"blksize\x00" + str(blk).encode() + b"\x00"
        for _ in range(5):
            sock.sendto(oack, addr)
            try:
                ack, _ = sock.recvfrom(1024)
            except socket.timeout:
                continue
            if len(ack) >= 4 and struct.unpack("!HH", ack[:4]) == (OP_ACK, 0):
                break

    blocks = [data[i:i + blk] for i in range(0, len(data), blk)] or [b""]
    if len(data) % blk == 0:
        blocks.append(b"")

    print(f"  {addr[0]}: RRQ {name!r} ({len(data)} bytes, {len(blocks)} blocks of {blk})", flush=True)
    for n, chunk in enumerate(blocks, start=1):
        pkt = struct.pack("!HH", OP_DATA, n & 0xFFFF) + chunk
        # 200 attempts: one lost ACK must not truncate a transfer (it did, silently,
        # turning a 4.9 MB file into 215 KB on the device)
        for attempt in range(200):
            sock.sendto(pkt, addr)
            try:
                ack, _ = sock.recvfrom(1024)
            except socket.timeout:
                continue
            if len(ack) >= 4 and struct.unpack("!HH", ack[:4]) == (OP_ACK, n & 0xFFFF):
                if n % 2000 == 0:
                    print(f"  {addr[0]}: block {n}/{len(blocks)}", flush=True)
                break
        else:
            print(f"  {addr[0]}: no ACK for block {n}, giving up", flush=True)
            return
    print(f"  {addr[0]}: {name!r} sent", flush=True)


def main(argv):
    root = os.path.abspath(argv[1] if len(argv) > 1 else ".")
    port = int(argv[2]) if len(argv) > 2 else 69
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", port))
    print(f"tftp: serving {root} on udp/{port}", flush=True)
    while True:
        req, addr = sock.recvfrom(2048)
        if len(req) < 4 or struct.unpack("!H", req[:2])[0] != OP_RRQ:
            continue
        try:
            # A transfer socket per request, on an ephemeral port. Two threads
            # recvfrom-ing the same socket steal each other's ACKs, so one
            # abandoned transfer silently breaks every transfer after it.
            tsock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            tsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            tsock.bind(("0.0.0.0", 0))
            tsock.settimeout(2.0)
            # one thread per transfer: a single abandoned request must not block
            # the queue (200 retries of a dead client is minutes of silence)
            threading.Thread(target=serve_one, args=(root, req, addr, tsock),
                             daemon=True).start()
            continue
        except Exception as exc:  # keep serving
            print(f"  {addr[0]}: error {exc}", flush=True)


if __name__ == "__main__":
    main(sys.argv)
