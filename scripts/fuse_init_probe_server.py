#!/usr/bin/env python3

import os
import socket
import struct
import sys
import threading
import time


FUSE_INIT_OPCODE = 26
DEFAULT_FLAGS = 0xFE00007B


def recv_exact(sock: socket.socket, length: int) -> bytes:
    chunks = []
    remaining = length
    while remaining > 0:
        chunk = sock.recv(remaining)
        if not chunk:
            raise EOFError("unexpected EOF")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def monitor_thread(mon_fd: int) -> None:
    mon_sock = socket.socket(fileno=mon_fd)
    try:
        while True:
            data = mon_sock.recv(64)
            if not data:
                return
            if data.startswith(b"mount"):
                mon_sock.sendall(struct.pack("<i", 0))
            elif data.startswith(b"unmount"):
                return
    finally:
        mon_sock.close()


def main() -> int:
    comm_fd = int(os.environ["_FUSE_COMMFD"])
    mon_fd = int(os.environ["_FUSE_MONFD"])
    major = int(os.environ.get("FUSE_INIT_MAJOR", "7"))
    minor = int(os.environ.get("FUSE_INIT_MINOR", "23"))
    max_readahead = int(os.environ.get("FUSE_INIT_MAX_READAHEAD", "0"))
    flags = int(os.environ.get("FUSE_INIT_FLAGS", str(DEFAULT_FLAGS)), 0)

    t = threading.Thread(target=monitor_thread, args=(mon_fd,), daemon=True)
    t.start()

    sock = socket.socket(fileno=comm_fd)
    try:
        uid = os.getuid()
        gid = os.getgid()
        in_header = struct.pack(
            "<IIQQIIII",
            56,
            FUSE_INIT_OPCODE,
            2,
            0,
            uid,
            gid,
            0,
            0,
        )
        init_in = struct.pack("<IIII", major, minor, max_readahead, flags)
        sock.sendall(in_header + init_in)

        out_header = recv_exact(sock, 16)
        length, error, unique = struct.unpack("<IiQ", out_header)
        payload = recv_exact(sock, length - 16)

        print(
            f"probe reply len={length} error={error} unique={unique} payload={len(payload)}",
            flush=True,
        )

        time.sleep(1.0)
    finally:
        sock.close()

    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"probe server failed: {exc}", file=sys.stderr, flush=True)
        raise
