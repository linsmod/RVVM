#!/usr/bin/env python3
"""Self-test for tools/us.py using an in-process mock cloud API.

No real cloud, supervisor or guest is involved. --probe is the default mode.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from functools import partial
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VALID_TOKENS = {"sk-test", "sk-forbidden", "sk-service"}


def make_envelope(command, data=None, error=None, request_id=""):
    return {
        "ok": error is None,
        "command": command,
        "data": data,
        "error": error,
        "request_id": request_id,
    }


class MockHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def rid(self):
        return self.headers.get("X-Request-ID", "")

    def token(self):
        value = self.headers.get("Authorization", "")
        return value[7:] if value.startswith("Bearer ") else ""

    def send_json(self, status, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("X-Request-ID", self.rid())
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def ok(self, command, data):
        self.send_json(200, make_envelope(command, data, None, self.rid()))

    def error(self, command, status, code, message, hint=""):
        self.send_json(status, make_envelope(
            command, None,
            {"code": code, "message": message, "hint": hint},
            self.rid()))

    def authed(self, command):
        token = self.token()
        if token in VALID_TOKENS:
            return True
        self.error(command, 401, "AUTH_EXPIRED",
                   "token expired or invalid", "run `us auth <TOKEN>`")
        return False

    def body_json(self):
        size = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(size) if size else b"{}"
        try:
            return json.loads(raw)
        except ValueError:
            return {}

    def query(self):
        return urllib.parse.parse_qs(
            urllib.parse.urlparse(self.path).query)

    def one(self, key, default=""):
        return self.query().get(key, [default])[0]

    def do_POST(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/v1/auth":
            body = self.body_json()
            if body.get("token") == "sk-test":
                return self.ok("auth", {"status": "logged_in"})
            return self.error("auth", 401, "AUTH_EXPIRED",
                              "token rejected", "use sk-test with the mock")
        if not self.authed("request"):
            return
        parts = path.strip("/").split("/")
        if parts[:2] == ["v1", "instances"] and len(parts) == 2:
            body = self.body_json()
            return self.ok("start", {
                "name": body.get("name") or "demo",
                "uuid": "11111111-2222-3333-4444-555555555555",
                "actual": "running",
            })
        if len(parts) == 4 and parts[:2] == ["v1", "instances"]:
            ref = parts[2]
            action = parts[3]
            if ref == "missing":
                return self.error(action, 404, "INSTANCE_NOT_FOUND",
                                  "instance not found", "run `us list`")
            if action == "exec":
                return self.ok("exec", {
                    "stdout": "Linux demo\n",
                    "stderr": "",
                    "exit": 3,
                })
            return self.ok(action, {
                "name": ref,
                "uuid": "11111111-2222-3333-4444-555555555555",
                "actual": "running" if action == "restart" else "stopped",
            })
        return self.error("request", 404, "CLOUD_API_ERROR", "no route")

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/v1/auth":
            return self.error("auth", 404, "CLOUD_API_ERROR", "no route")
        if not self.authed("request"):
            return
        token = self.token()
        parts = path.strip("/").split("/")
        if path == "/v1/health":
            if token == "sk-forbidden":
                return self.error("health", 403, "PERMISSION_DENIED",
                                  "no permission", "ask for instance access")
            if token == "sk-service":
                return self.error("health", 503, "SERVICE_UNAVAILABLE",
                                  "cloud temporary failure", "retry later")
            return self.ok("health", {"status": "ok"})
        if path == "/v1/instances":
            return self.ok("list", {"instances": [{
                "name": "demo",
                "uuid": "11111111-2222-3333-4444-555555555555",
                "actual": "running",
                "data": "demo-volume",
            }]})
        if len(parts) == 3 and parts[:2] == ["v1", "instances"]:
            ref = parts[2]
            if ref == "missing":
                return self.error("inspect", 404, "INSTANCE_NOT_FOUND",
                                  "instance not found", "run `us list`")
            return self.ok("inspect", {"instance": {
                "name": ref,
                "uuid": "11111111-2222-3333-4444-555555555555",
                "actual": "running",
            }})
        if len(parts) == 4 and parts[:2] == ["v1", "instances"]:
            ref, action = parts[2], parts[3]
            if ref == "missing":
                return self.error(action, 404, "INSTANCE_NOT_FOUND",
                                  "instance not found", "run `us list`")
            if action == "logs":
                return self.ok("logs", {"lines": ["one", "two"]})
            if action == "tail":
                return self.ok("tail", {
                    "text": "line1\nline2\n",
                    "next": 12,
                })
            if action == "files":
                return self.ok("cat", {
                    "path": self.one("path", "run.sh"),
                    "text": "echo hello\n",
                    "truncated": False,
                    "binary": False,
                })
        if len(parts) >= 4 and parts[:2] == ["v1", "volumes"]:
            name = parts[2]
            action = parts[4] if len(parts) >= 5 and parts[3] == "files" \
                else parts[3]
            blob_path = self.one("path", "file.bin")
            if action == "files" and len(parts) == 4:
                return self.ok("volume ls", {"entries": [{
                    "type": "file", "size": 5, "path": blob_path,
                }]})
            if action == "raw":
                if self.command == "PUT":
                    size = int(self.headers.get("Content-Length") or 0)
                    blob = self.rfile.read(size) if size else b""
                    self.server.blobs[(name, blob_path)] = blob
                    return self.ok("volume put", {
                        "path": blob_path, "size": len(blob),
                    })
                blob = self.server.blobs.get((name, blob_path))
                if blob is None:
                    return self.error("volume get", 404,
                                      "VOLUME_FILE_NOT_FOUND",
                                      "volume file not found",
                                      "run `us volume ls <name>`")
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("X-Request-ID", self.rid())
                self.send_header("Content-Length", str(len(blob)))
                self.end_headers()
                self.wfile.write(blob)
                return
        return self.error("request", 404, "CLOUD_API_ERROR", "no route")

    def do_PUT(self):
        self.do_GET()

    def do_DELETE(self):
        path = urllib.parse.urlparse(self.path).path
        if not self.authed("request"):
            return
        parts = path.strip("/").split("/")
        if len(parts) == 4 and parts[:2] == ["v1", "volumes"] \
                and parts[3] == "files":
            key = (parts[2], self.one("path", "file.bin"))
            if key not in self.server.blobs:
                return self.error("volume delete", 404,
                                  "VOLUME_FILE_NOT_FOUND",
                                  "volume file not found",
                                  "run `us volume ls <name>`")
            del self.server.blobs[key]
            return self.ok("volume delete", {"path": key[1]})
        return self.error("request", 404, "CLOUD_API_ERROR", "no route")


class MockCloud(ThreadingHTTPServer):
    def __init__(self):
        super().__init__(("127.0.0.1", 0), MockHandler)
        self.blobs = {}


def run_cli(base_env, args):
    env = os.environ.copy()
    env.pop("US_TOKEN", None)
    env.pop("US_API_URL", None)
    env.update(base_env)
    return subprocess.run(
        [sys.executable, str(ROOT / "tools" / "us.py")] + args,
        cwd=str(ROOT), env=env, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)


def decode(proc):
    return proc.stdout.decode("utf-8", "replace")


def parse_json(proc):
    return json.loads(decode(proc))


def main():
    p = argparse.ArgumentParser(prog="us_selftest")
    p.add_argument("--probe", action="store_true",
                   help="run the mock-cloud contract suite (default)")
    p.parse_args()

    checks = [0, 0]

    def check(name, ok, detail=""):
        checks[0] += 1
        if ok:
            return
        checks[1] += 1
        print("FAIL %s%s" % (name, (" -- " + detail) if detail else ""))

    server = MockCloud()
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    started = time.monotonic()
    try:
        base = "http://127.0.0.1:%d" % server.server_port
        with tempfile.TemporaryDirectory(prefix="us-selftest-") as tmp:
            home = Path(tmp) / "home"
            home.mkdir()
            env = {"US_API_URL": base, "US_HOME": str(home)}

            proc = run_cli(env, ["auth", "sk-test"])
            token_file = home / "token"
            check("auth exit 0", proc.returncode == 0,
                  decode(proc) + proc.stderr.decode("utf-8", "replace"))
            check("auth stores token", token_file.is_file() and
                  "sk-test" in token_file.read_text(encoding="utf-8"))

            proc = run_cli(env, ["--json", "list"])
            payload = parse_json(proc)
            check("list exit 0", proc.returncode == 0, str(proc.returncode))
            check("list envelope", payload.get("ok") is True and
                  payload.get("command") == "list" and
                  payload.get("error") is None)
            check("list request_id", bool(re.fullmatch(
                r"[0-9a-f]{32}", payload.get("request_id") or "")))

            proc = run_cli(env, ["--json", "inspect", "demo"])
            payload = parse_json(proc)
            check("inspect data", payload.get("ok") is True and
                  payload["data"]["instance"]["name"] == "demo")

            proc = run_cli(env, ["--json", "exec", "demo", "uname", "-a"])
            payload = parse_json(proc)
            check("exec exit 0", proc.returncode == 0, str(proc.returncode))
            check("exec remote exit in data",
                  payload["data"].get("exit") == 3,
                  json.dumps(payload.get("data")))

            proc = run_cli(dict(env, US_TOKEN="bad"),
                           ["--json", "health"])
            payload = parse_json(proc)
            check("bad token exit 3", proc.returncode == 3,
                  str(proc.returncode))
            check("bad token code",
                  payload["error"]["code"] == "AUTH_EXPIRED",
                  json.dumps(payload.get("error")))

            proc = run_cli(dict(env, US_TOKEN="sk-forbidden"),
                           ["--json", "health"])
            payload = parse_json(proc)
            check("forbidden exit 4", proc.returncode == 4,
                  str(proc.returncode))
            check("forbidden code",
                  payload["error"]["code"] == "PERMISSION_DENIED",
                  json.dumps(payload.get("error")))

            proc = run_cli(dict(env, US_TOKEN="sk-service"),
                           ["--json", "health"])
            payload = parse_json(proc)
            check("service failure exit 6", proc.returncode == 6,
                  str(proc.returncode))
            check("service failure code",
                  payload["error"]["code"] == "SERVICE_UNAVAILABLE",
                  json.dumps(payload.get("error")))

            proc = run_cli(env, ["--json", "inspect", "missing"])
            payload = parse_json(proc)
            check("not found exit 5", proc.returncode == 5,
                  str(proc.returncode))
            check("not found code",
                  payload["error"]["code"] == "INSTANCE_NOT_FOUND",
                  json.dumps(payload.get("error")))

            proc = run_cli(env, ["--json", "inspect"])
            payload = parse_json(proc)
            check("argument error exit 2", proc.returncode == 2,
                  str(proc.returncode))
            check("argument error code",
                  payload["error"]["code"] == "BAD_REQUEST",
                  json.dumps(payload.get("error")))

            upload = Path(tmp) / "upload.bin"
            upload.write_bytes(b"hello")
            proc = run_cli(env, ["--json", "volume", "put",
                                 "vol", str(upload), "remote.bin"])
            payload = parse_json(proc)
            check("volume put", proc.returncode == 0 and
                  payload["data"].get("size") == 5,
                  decode(proc) + proc.stderr.decode("utf-8", "replace"))

            downloaded = Path(tmp) / "downloaded.bin"
            proc = run_cli(env, ["volume", "get", "vol", "remote.bin",
                                 "-o", str(downloaded)])
            check("volume get", proc.returncode == 0 and
                  downloaded.read_bytes() == b"hello",
                  proc.stderr.decode("utf-8", "replace"))

            proc = run_cli(env, ["--json", "volume", "delete",
                                 "vol", "remote.bin"])
            payload = parse_json(proc)
            check("volume delete", proc.returncode == 0 and
                  payload["data"].get("path") == "remote.bin",
                  decode(proc) + proc.stderr.decode("utf-8", "replace"))

            proc = run_cli(env, ["list"])
            check("human output has no envelope",
                  proc.returncode == 0 and not decode(proc).startswith("{"),
                  decode(proc))

            proc = run_cli(env, ["--json", "auth", "--logout"])
            payload = parse_json(proc)
            check("logout", proc.returncode == 0 and
                  payload["data"].get("status") == "logged_out" and
                  not token_file.exists(),
                  decode(proc) + proc.stderr.decode("utf-8", "replace"))
    finally:
        server.shutdown()
        server.server_close()

    elapsed = time.monotonic() - started
    if checks[1]:
        print("FAIL: %d/%d checks failed (%.2fs)" %
              (checks[1], checks[0], elapsed))
        return 1
    print("PASS: %d checks (%.2fs)" % (checks[0], elapsed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
