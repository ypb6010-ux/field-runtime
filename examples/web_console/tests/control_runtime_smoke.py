# SPDX-FileCopyrightText: 2026 ypb6010-ux
# SPDX-License-Identifier: MPL-2.0
"""Exercise Web control APIs using a temporary DB and loopback endpoints."""

from contextlib import closing
import http.client
import base64
import hashlib
import json
import os
from pathlib import Path
import secrets
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def request(port, method, endpoint, body=None, token=None, extra_headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    headers = {"Content-Type": "application/json", **(extra_headers or {})}
    if token:
        headers["Authorization"] = "Bearer " + token
    try:
        conn.request(method, "/api/v1" + endpoint, json.dumps(body) if body else None, headers)
        response = conn.getresponse()
        return response.status, json.loads(response.read())
    finally:
        conn.close()


def ws_status(port, query):
    with socket.create_connection(("127.0.0.1", port), timeout=4) as peer:
        key = base64.b64encode(secrets.token_bytes(16)).decode("ascii")
        peer.sendall(
            (f"GET /ws/stream?{query} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
             f"Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
             "Sec-WebSocket-Version: 13\r\n\r\n").encode("ascii"))
        with peer.makefile("rb") as response:
            return int(response.readline().split()[1])


def test_backend(exe, www, directory):
    db = directory / "legacy test.db"
    password = secrets.token_hex(16)
    legacy_password = secrets.token_hex(16)
    with closing(sqlite3.connect(db)) as conn, conn:
        conn.execute("""CREATE TABLE modbus_servers(
            id TEXT PRIMARY KEY, name TEXT NOT NULL, listen_address TEXT NOT NULL,
            listen_port INTEGER NOT NULL, max_clients INTEGER NOT NULL,
            range_start INTEGER NOT NULL, range_count INTEGER NOT NULL,
            enabled INTEGER NOT NULL)""")
        conn.execute("INSERT INTO modbus_servers VALUES('saved','old','127.0.0.1',15532,17,19,23,0)")
        schema = Path(__file__).resolve().parents[1] / "backend/db/schema.sql"
        conn.executescript(schema.read_text(encoding="utf-8"))
        salt = secrets.token_bytes(16)
        digest = hashlib.pbkdf2_hmac("sha256", password.encode(), salt, 210000).hex()
        conn.execute("INSERT INTO users(username,password_hash,role_id) VALUES(?,?,'admin')",
                     ("admin", f"pbkdf2_sha256$210000${salt.hex()}${digest}"))
        conn.execute("INSERT INTO users(username,password_hash,role_id) VALUES(?,?,'viewer')",
                     ("legacy", hashlib.md5(legacy_password.encode()).hexdigest()))
        conn.executemany("INSERT INTO samples(dp_id,ts,value_num,value_text) VALUES(?,?,?,'')",
                         [("history-fixture", 100, 10), ("history-fixture", 200, 20),
                          ("history-fixture", 300, 30), ("history-fixture", 300, 40),
                          ("unrelated-fixture", 400, 50)])
    plc_port = free_port()
    port = free_port()
    Path(str(db) + ".runtime.toml").write_text(f"""
[meta]
project = "web-control-smoke"
[[transport]]
id = "local-plc-test"
kind = "modbus_tcp_client"
host = "127.0.0.1"
port = {plc_port}
reconnect_interval_ms = 0
""", encoding="utf-8")
    with (directory / "backend.txt").open("w+b") as output:
        env = {**os.environ, "FIELD_CONSOLE_ADMIN_PASSWORD": password}
        proc = subprocess.Popen([str(exe), str(db), str(port), str(www)],
                                env=env, cwd=directory, stdout=output, stderr=output)
        try:
            deadline = time.monotonic() + 8
            last = None
            while True:
                try:
                    status, body = request(port, "GET", "/system/health")
                    if status == 200:
                        break
                    last = (status, body)
                except (OSError, http.client.HTTPException) as error:
                    last = str(error)
                assert time.monotonic() < deadline and proc.poll() is None, (
                    f"backend not ready: rc={proc.poll()}, last={last}")
                time.sleep(0.05)
            status, _ = request(port, "POST", "/control/transports/reconnect",
                                {"transport_id": "local-plc-test"})
            assert status == 401
            status, login = request(port, "POST", "/auth/login",
                                    {"username": "admin", "password": password})
            assert status == 200
            token = login["data"]["accessToken"]
            history = "/data/history?id=history-fixture&from=0&to=500&size=2"
            status, page = request(port, "GET", history, token=token)
            assert status == 200 and page["data"]["total"] == 4
            assert page["data"]["hasMore"] is True
            assert [row["value_num"] for row in page["data"]["rows"]] == [40, 30]
            status, page = request(port, "GET", history + "&include_total=false", token=token)
            assert status == 200 and "total" not in page["data"] and page["data"]["hasMore"] is True
            assert len(page["data"]["rows"]) == 2
            status, page = request(port, "GET", history + "&include_total=false&page=1", token=token)
            assert status == 200 and "total" not in page["data"] and page["data"]["hasMore"] is False
            assert [row["value_num"] for row in page["data"]["rows"]] == [20, 10]
            status, page = request(port, "GET", history + "&include_total=false&page=2", token=token)
            assert status == 200 and page["data"]["rows"] == [] and page["data"]["hasMore"] is False
            status, ticket = request(port, "POST", "/auth/ws-ticket", token=token)
            assert status == 200
            assert ws_status(port, "ticket=" + ticket["data"]["ticket"]) == 101
            assert ws_status(port, "ticket=" + ticket["data"]["ticket"]) == 401
            assert ws_status(port, "token=" + token) == 401
            with closing(sqlite3.connect(db)) as conn:
                user_id, digest = conn.execute("SELECT id,password_hash FROM users WHERE username='legacy'").fetchone()
                assert digest.startswith("pbkdf2_md5$")
            status, legacy_login = request(port, "POST", "/auth/login",
                {"username": "legacy", "password": legacy_password})
            assert status == 200, legacy_login
            with closing(sqlite3.connect(db)) as conn:
                assert conn.execute("SELECT password_hash FROM users WHERE username='legacy'").fetchone()[0].startswith("pbkdf2_sha256$")
            status, _ = request(port, "PUT", f"/users/{user_id}/password",
                {"password": secrets.token_hex(16)}, token)
            assert status == 400
            status, _ = request(port, "PUT", f"/users/{user_id}/password",
                {"password": secrets.token_hex(16), "current_password": password}, token)
            assert status == 200
            status, _ = request(port, "GET", "/auth/me", token=legacy_login["data"]["accessToken"])
            assert status == 401
            status, runtime = request(port, "GET", "/control/runtime", token=token)
            assert status == 200 and set(runtime["data"]["logging"]) == {
                "dropped", "audit_dropped", "sink_failures"}
            status, old = request(port, "GET", "/control/config", token=token)
            assert status == 200
            draft = old["data"]
            server = draft["servers"][0]
            assert server["slave_id"] == 1 and server["max_clients"] == 17 and not server["enabled"]
            server["slave_id"] = 255
            status, saved = request(port, "PUT", "/control/config", draft, token)
            assert status == 428
            initial = {"If-Match": draft["revision"]}
            status, saved = request(port, "PUT", "/control/config", draft, token, initial)
            assert status == 200 and saved["data"]["servers"][0] == server, saved
            status, _ = request(port, "PUT", "/control/config", draft, token, initial)
            assert status == 409
            fresh = {"If-Match": saved["data"]["revision"]}
            emptied = {key: [] if isinstance(value, list) else value for key, value in draft.items()}
            status, _ = request(port, "PUT", "/control/config", emptied, token, fresh)
            assert status == 409
            server["slave_id"] = 256
            status, _ = request(port, "PUT", "/control/config", draft, token, fresh)
            assert status == 400
            status, current = request(port, "GET", "/control/config", token=token)
            assert status == 200 and current["data"]["revision"] == fresh["If-Match"]
            status, denied = request(port, "POST", "/control/transports/reconnect",
                                     {"transport_id": "unknown"}, token)
            assert status == 400 and denied["message"] == "unknown transport"
            with socket.socket() as plc:
                plc.bind(("127.0.0.1", plc_port))
                plc.listen()
                plc.settimeout(5)
                status, accepted = request(port, "POST", "/control/transports/reconnect",
                                           {"transport_id": "local-plc-test"}, token)
                assert status == 202 and accepted["data"]["accepted"] is True
                connection, _ = plc.accept()
                connection.close()
            status, applied = request(port, "POST", "/config/apply", token=token)
            assert status == 200 and applied["data"]["versionRecorded"], applied
            status, cfg = request(port, "GET", "/config/status", token=token)
            assert status == 200 and not cfg["data"]["draftDirty"], cfg
        except BaseException:
            output.seek(0)
            print(output.read().decode(errors="replace"), file=sys.stderr)
            raise
        finally:
            proc.terminate()
            proc.wait(timeout=5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="web-control-smoke-") as directory:
        test_backend(Path(sys.argv[1]).resolve(strict=True),
                     Path(sys.argv[2]).resolve(strict=True), Path(directory))
    print("PASS: history pagination, DB migration, draft revisions/rollback, WS tickets, password step-up and reconnect")
