#!/usr/bin/env python3

import os
import socket
import struct
import sys
import threading
import time


FUSE_LOOKUP_OPCODE = 1
FUSE_OPEN_OPCODE = 14
FUSE_READ_OPCODE = 15
FUSE_SETXATTR_OPCODE = 21
FUSE_INIT_OPCODE = 26
FUSE_READDIRPLUS_OPCODE = 44
FUSE_RENAME2_OPCODE = 45

DEFAULT_FLAGS = 0xFE00607B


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


class ProbeServer:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.uid = os.getuid()
        self.gid = os.getgid()
        self.unique = 2

    def transact(self, opcode: int, nodeid: int, payload: bytes) -> tuple[int, bytes]:
        header = struct.pack(
            "<IIQQIIII",
            40 + len(payload),
            opcode,
            self.unique,
            nodeid,
            self.uid,
            self.gid,
            0,
            0,
        )
        current = self.unique
        self.unique += 1

        self.sock.sendall(header + payload)

        out_header = recv_exact(self.sock, 16)
        length, error, unique = struct.unpack("<IiQ", out_header)
        if unique != current:
            raise RuntimeError(f"unexpected reply unique {unique}, wanted {current}")
        payload = recv_exact(self.sock, length - 16)
        return error, payload

    def init(self) -> None:
        major = int(os.environ.get("FUSE_INIT_MAJOR", "7"))
        minor = int(os.environ.get("FUSE_INIT_MINOR", "23"))
        max_readahead = int(os.environ.get("FUSE_INIT_MAX_READAHEAD", "0"))
        flags = int(os.environ.get("FUSE_INIT_FLAGS", str(DEFAULT_FLAGS)), 0)

        payload = struct.pack("<IIII", major, minor, max_readahead, flags)
        error, reply = self.transact(FUSE_INIT_OPCODE, 0, payload)
        if error != 0:
            raise RuntimeError(f"INIT failed with error {error}")
        if len(reply) not in (24, 64):
            raise RuntimeError(f"unexpected INIT reply size {len(reply)}")

    def lookup(self, parent: int, name: str) -> int:
        error, payload = self.transact(FUSE_LOOKUP_OPCODE, parent, name.encode() + b"\x00")
        if error != 0:
            raise RuntimeError(f"LOOKUP {name} failed with error {error}")
        if len(payload) < 8:
            raise RuntimeError("short LOOKUP reply")
        return struct.unpack_from("<Q", payload, 0)[0]

    def readdirplus(self) -> None:
        payload = struct.pack("<QQIIQII", 0, 0, 4096, 0, 0, 0, 0)
        error, reply = self.transact(FUSE_READDIRPLUS_OPCODE, 1, payload)
        if error != 0:
            raise RuntimeError(f"READDIRPLUS failed with error {error}")
        if len(reply) == 0:
            raise RuntimeError("READDIRPLUS returned an empty payload")

    def setxattr_ext(self, ino: int) -> None:
        name = b"hello_ll_setxattr_name\x00"
        value = b"hello_ll_setxattr_value"
        payload = struct.pack("<IIII", len(value), 0, 0, 0) + name + value
        error, _ = self.transact(FUSE_SETXATTR_OPCODE, ino, payload)
        if error != 0:
            raise RuntimeError(f"SETXATTR failed with error {error}")

    def rename_exchange(self) -> None:
        payload = struct.pack("<QII", 1, 2, 0) + b"hello\x00world\x00"
        error, _ = self.transact(FUSE_RENAME2_OPCODE, 1, payload)
        if error != 0:
            raise RuntimeError(f"RENAME2 failed with error {error}")

        hello_ino = self.lookup(1, "hello")
        world_ino = self.lookup(1, "world")
        if hello_ino != 3 or world_ino != 2:
            raise RuntimeError(
                f"unexpected rename result: hello={hello_ino} world={world_ino}"
            )


def main() -> int:
    comm_fd = int(os.environ["_FUSE_COMMFD"])
    mon_fd = int(os.environ["_FUSE_MONFD"])

    t = threading.Thread(target=monitor_thread, args=(mon_fd,), daemon=True)
    t.start()

    sock = socket.socket(fileno=comm_fd)
    try:
        server = ProbeServer(sock)
        server.init()
        server.readdirplus()
        hello_ino = server.lookup(1, "hello")
        server.setxattr_ext(hello_ino)
        server.rename_exchange()
        time.sleep(0.25)
    finally:
        sock.close()

    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"protocol ops probe failed: {exc}", file=sys.stderr, flush=True)
        raise
