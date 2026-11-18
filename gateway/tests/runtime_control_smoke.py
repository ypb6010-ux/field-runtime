# SPDX-FileCopyrightText: 2026 ypb6010-ux
# SPDX-License-Identifier: MPL-2.0
"""Loopback-only integration: python gateway/tests/runtime_control_smoke.py <field_gateway>."""

import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def listener(port=0):
    sock = socket.socket()
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", port))
    sock.listen()
    sock.settimeout(5)
    return sock


def free_port():
    with listener() as sock:
        return sock.getsockname()[1]


def connect(port):
    end = time.monotonic() + 5
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=2)
        except ConnectionRefusedError:
            if time.monotonic() >= end:
                raise
            time.sleep(0.025)


def recv_exact(sock, size):
    out = bytearray()
    while len(out) < size:
        part = sock.recv(size - len(out))
        assert part, "unexpected EOF"
        out.extend(part)
    return bytes(out)


def command(sock, line):
    sock.sendall(line.encode() + b"\n")
    response = bytearray()
    while (part := recv_exact(sock, 1)) != b"\n":
        response.extend(part)
    return json.loads(response)


def read_register(sock, unit_id):
    sock.sendall(struct.pack(">HHHBBHH", 1, 0, 6, unit_id, 3, 0, 1))
    header = recv_exact(sock, 7)
    tx, protocol, length, response_unit = struct.unpack(">HHHB", header)
    assert (tx, protocol, response_unit) == (1, 0, unit_id)
    return recv_exact(sock, length - 1)


def recv_mqtt(sock):
    packet = recv_exact(sock, 1)[0]
    length, factor = 0, 1
    while True:
        byte = recv_exact(sock, 1)[0]
        length += (byte & 127) * factor
        if not byte & 128:
            return packet, recv_exact(sock, length)
        factor *= 128
        assert factor <= 128**3


def check_mqtt_command(sock, packet_id, word):
    topic = b"test/command/actor/target/same_request"
    body = struct.pack(">H", len(topic)) + topic + struct.pack(">HH", packet_id, word)
    sock.sendall(bytes([0x32, len(body)]) + body)
    got_puback, got_result = False, False
    while not (got_puback and got_result):
        packet, body = recv_mqtt(sock)
        if packet == 0x40:
            assert body == struct.pack(">H", packet_id)
            got_puback = True
        else:
            assert packet == 0x32
            topic_len = int.from_bytes(body[:2], "big")
            assert body[2:2 + topic_len] == b"test/control_ack/actor/target/same_request"
            assert body[4 + topic_len:] == b"ok", body
            sock.sendall(b"\x40\x02" + body[2 + topic_len:4 + topic_len])
            got_result = True


def handshake(sock):
    sock.settimeout(5)
    assert recv_mqtt(sock)[0] == 0x10
    sock.sendall(b"\x20\x02\x00\x00")
    packet, subscription = recv_mqtt(sock)
    assert packet == 0x82 and b"test/command/+/+/+" in subscription
    sock.sendall(b"\x90\x03" + subscription[:2] + b"\x01")


def test_gateway(exe, directory):
    control_port, modbus_port, late_port = free_port(), free_port(), free_port()
    retry_port = free_port()
    with listener() as broker:
        mqtt_port = broker.getsockname()[1]
        config = f"""
[meta]
project = "runtime_control_smoke"
[control]
listen_address = "127.0.0.1"
listen_port = {control_port}
max_connections = 2
auth_token = "local-smoke-test"
[northbound.mqtt]
enable = true
host = "127.0.0.1"
port = {mqtt_port}
topic_prefix = "test"
command_topic_prefix = "test/command"
[[transport]]
id = "local"
kind = "modbus_tcp_server"
listen_address = "127.0.0.1"
listen_port = {modbus_port}
slave_id = 7
[[transport.listen_ranges]]
table = "HR"
range = [0, 2]
[[transport]]
id = "late"
kind = "modbus_tcp_client"
host = "127.0.0.1"
port = {late_port}
reconnect_interval_ms = 0
[[transport]]
id = "retry"
kind = "modbus_tcp_client"
host = "127.0.0.1"
port = {retry_port}
reconnect_interval_ms = 50
[[device]]
id = "test-device"
[[device_route]]
id = "test-route"
device = "test-device"
protocol = "modbus_tcp"
transport = "local"
writable = true
active = true
[[control_target]]
id = "target"
device = "test-device"
route = "test-route"
protocol = "modbus_tcp"
endpoint = "local"
resource = "HR"
offset = 0
width = 1
"""
        path = directory / "gateway.toml"
        path.write_text(config, encoding="utf-8")
        with (directory / "gateway-output.txt").open("w+b") as output:
            proc = subprocess.Popen([str(exe), str(path)], cwd=directory, stdout=output, stderr=output)
            try:
                with connect(control_port) as first, connect(control_port) as second:
                    assert command(second, "status")["control_socket"]["active_connections"] == 2
                    with connect(control_port) as excess:
                        try:
                            assert excess.recv(1) == b""
                        except ConnectionResetError:
                            pass
                    status = command(first, "status")["control_socket"]
                    assert status == {"active_connections": 2, "max_connections": 2,
                                      "rejected_connections": 1}, status
                    assert command(first, "reconnect late")["error"] == "unauthorized"
                    assert command(first, "auth local-smoke-test")["ok"]
                    assert command(first, "reconnect local")["error"] == "reconnect unsupported"
                    with listener(late_port) as peer:
                        assert command(first, "reconnect late")["accepted"]
                        accepted, _ = peer.accept()
                        accepted.close()
                    second.shutdown(socket.SHUT_WR)
                    deadline = time.monotonic() + 2
                    while command(first, "status")["control_socket"]["active_connections"] == 2:
                        assert time.monotonic() < deadline
                        time.sleep(0.025)
                    with connect(control_port) as refreshed:
                        assert command(refreshed, "status")["control_socket"]["active_connections"] == 2
                with listener(retry_port) as peer:
                    accepted, _ = peer.accept()
                    accepted.close()
                with connect(modbus_port) as modbus:
                    assert read_register(modbus, 6) == b"\x83\x0b"
                    with broker.accept()[0] as client:
                        handshake(client)
                        check_mqtt_command(client, 1, 0x1234)
                        check_mqtt_command(client, 2, 0x4321)
                    assert read_register(modbus, 7) == b"\x03\x02\x12\x34"
                    with broker.accept()[0] as client:
                        handshake(client)
                        check_mqtt_command(client, 3, 0x5678)
                    assert read_register(modbus, 7) == b"\x03\x02\x12\x34"
            except BaseException:
                output.seek(0)
                print(output.read().decode(errors="replace"), file=sys.stderr)
                raise
            finally:
                proc.terminate()
                proc.wait(timeout=5)

        path.write_text(config.replace("max_connections = 2", "max_connections = 0"),
                        encoding="utf-8")
        invalid = subprocess.run([str(exe), str(path)], cwd=directory, capture_output=True, timeout=5)
        assert invalid.returncode != 0 and b"max_connections" in invalid.stderr
        path.write_text(config.replace("reconnect_interval_ms = 0",
            'reconnect_interval_ms = 0\n[transport.scheduler]\nkind = "credit"\nmax_inflight = 2',
            1), encoding="utf-8")
        invalid = subprocess.run([str(exe), str(path)], cwd=directory, capture_output=True, timeout=5)
        assert invalid.returncode != 0 and b"max_inflight = 1" in invalid.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="gateway-control-smoke-") as temporary:
        test_gateway(Path(sys.argv[1]).resolve(strict=True), Path(temporary))
    print("PASS: connection cap, slot reuse, TCP manual/automatic reconnect, Unit ID, MQTT deduplication")
