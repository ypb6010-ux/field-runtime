# SPDX-FileCopyrightText: 2026 ypb6010-ux
# SPDX-License-Identifier: MPL-2.0
"""Loopback CLI and two simultaneous Modbus simulator sessions."""

from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

from control_runtime_smoke import free_port


def connect(port):
    limit = time.monotonic() + 5
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=2)
        except ConnectionRefusedError:
            if time.monotonic() >= limit:
                raise
            time.sleep(0.05)


def read_register(peer):
    peer.sendall(struct.pack(">HHHBBHH", 17, 0, 6, 1, 3, 0, 1))
    with peer.makefile("rb") as stream:
        tx, protocol, length, unit = struct.unpack(">HHHB", stream.read(7))
        assert (tx, protocol, length, unit) == (17, 0, 5, 1)
        assert stream.read(4)[:2] == b"\x03\x02"


def run(exe, directory):
    for args in [("12x",), ("65536",), ("1502", "127.0.0.1", "-5")]:
        rejected = subprocess.run([str(exe), *args], cwd=directory,
                                  capture_output=True, timeout=5)
        assert rejected.returncode != 0 and b"ports" in rejected.stderr
    modbus, opc = free_port(), free_port()
    process = subprocess.Popen([str(exe), str(modbus), "127.0.0.1", str(opc)],
                               cwd=directory, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        with connect(modbus) as first, connect(modbus) as second:
            read_register(second)    # first stays idle and must not block the second
            read_register(first)
    finally:
        process.terminate()
        process.wait(timeout=5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="console-dataservice-smoke-") as directory:
        run(Path(sys.argv[1]).resolve(strict=True), directory)
    print("PASS: invalid port handling and independent Modbus simulator sessions")
