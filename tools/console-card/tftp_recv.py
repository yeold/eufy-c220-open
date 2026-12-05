#!/usr/bin/env python3
"""Minimal TFTP *receive* server (WRQ only), for pulling files off the camera.

The camera's busybox has a tftp client with -p (put) but no nc/wget, and there
is no other way to get a binary artefact off the device without pulling the SD
card. tftp_serve.py is deliberately read-only; this script is the write side and
exists only to receive files into a scratch directory.

Usage:
    python3 tftp_recv.py <dir> [port]
    # then on the device:
    tftp -p -l /mnt/sdcard/venc.h264 -r venc.h264 192.168.1.10 69

Writes are confined to <dir>: the request name is reduced to its basename.
"""
import os
import socket
import struct
import sys

BLOCK = 512
OP_RRQ, OP_WRQ, OP_DATA, OP_ACK, OP_ERROR = 1, 2, 3, 4, 5


def recv_one(root, request, addr, sock):
    parts = request[2:].split(b"\x00")
    name = parts[0].decode("utf-8", "replace")
    safe = os.path.basename(name) or "upload.bin"
    if not safe or safe in (".", ".."):
        sock.sendto(struct.pack("!HH", OP_ERROR, 1) + b"bad name\x00", addr)
        return
    path = os.path.join(root, safe)
    print(f"  {addr[0]}: WRQ {name!r}", flush=True)
    # ACK block 0 opens the transfer
    sock.sendto(struct.pack("!HH", OP_ACK, 0), addr)
    buf = bytearray()
    expected = 1
    while True:
        pkt, src = sock.recvfrom(BLOCK + 4)
        if src != addr:
            continue
        if len(pkt) < 4:
            continue
        op, blk = struct.unpack("!HH", pkt[:4])
        print(f"  dbg: op={op} blk={blk} len={len(pkt)-4}", flush=True)
        if op == OP_ERROR:
            print(f"  {addr[0]}: client error {pkt[4:]!r}", flush=True)
            return
        if op != OP_DATA:
            continue
        if blk != (expected & 0xFFFF):
            # duplicate: re-ack the previous block
            sock.sendto(struct.pack("!HH", OP_ACK, (blk) & 0xFFFF), addr)
            continue
        chunk = pkt[4:]
        buf += chunk
        sock.sendto(struct.pack("!HH", OP_ACK, blk), addr)
        expected += 1
        if len(chunk) < BLOCK:
            break
    with open(path, "wb") as fh:
        fh.write(buf)
    print(f"  {addr[0]}: wrote {path} ({len(buf)} bytes)", flush=True)


def main(argv):
    root = os.path.abspath(argv[1] if len(argv) > 1 else ".")
    port = int(argv[2]) if len(argv) > 2 else 69
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", port))
    print(f"tftp-recv: receiving into {root} on udp/{port}", flush=True)
    while True:
        req, addr = sock.recvfrom(2048)
        if len(req) < 4:
            continue
        op = struct.unpack("!H", req[:2])[0]
        if op != OP_WRQ:
            sock.sendto(struct.pack("!HH", OP_ERROR, 2) + b"read only\x00", addr)
            continue
        try:
            recv_one(root, req, addr, sock)
        except Exception as exc:
            print(f"  {addr[0]}: error {exc}", flush=True)


if __name__ == "__main__":
    main(sys.argv)
