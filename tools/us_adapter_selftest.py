#!/usr/bin/env python3
"""Self-test for tools/us_adapter.py: CLI -> adapter -> mock supervisor."""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from us_adapter import DEFAULT_TOKEN, CloudAdapter  # noqa: E402


def payload(ok, data=None, error=None, request_id=""):
    return {
        "ok": ok,
        "data": data,
        "error": error,
        "request_id": request_id,
    }


class MockSupervisorHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def send_json(self, status, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def ok(self, data):
        self.send_json(200, data)

    def error(self, status, message, code):
        self.send_json(status, {"error": message, "code": code,
                                "hint": "mock supervisor hint"})

    def body(self):
        size = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(size) if size else b"{}"
        try:
            return json.loads(raw)
        except ValueError:
            return {}

    def dispatch(self, method):
        path = urllib.parse.urlparse(self.path).path
        if self.headers.get("Authorization") != "Bearer " + DEFAULT_TOKEN:
            return self.error(401, "unauthorized", "unauthorized")
        if path == "/api/health":
            return self.ok({"version": "mock", "release": "test"})
        if path == "/api/instances" and method == "GET":
            return self.ok({"instances": [{
                "name": "demo",
                "uuid": "11111111-2222-3333-4444-555555555555",
                "actual": "running",
            }]})
        if path == "/api/instances" and method == "POST":
            body = self.body()
            return self.ok({"name": body.get("name", "demo"),
                            "uuid": "uuid-1", "actual": "running"})
        parts = path.strip("/").split("/")
        if len(parts) == 4 and parts[:2] == ["api", "instances"]:
            ref, action = parts[2], parts[3]
            if ref == "missing":
                return self.error(404, "instance not found", "not_found")
            if action == "inspect":
                return self.ok({"name": ref, "actual": "running"})
            if action == "exec":
                return self.ok({"stdout": "ok\n", "stderr": "", "exit": 0})
            if action in ("start", "stop"):
                self.server.calls.append((action, ref))
                return self.ok({"name": ref, "uuid": "uuid-1",
                                "actual": "running" if action == "start"
                                else "stopped"})
        return self.error(404, "no route", "not_found")

    def do_GET(self):
        self.dispatch("GET")

    def do_POST(self):
        self.dispatch("POST")


class MockSupervisor(ThreadingHTTPServer):
    def __init__(self, address, handler):
        super().__init__(address, handler)
        self.calls = []


def run_cli(base_env, args):
    env = os.environ.copy()
    env.pop("US_TOKEN", None)
    env.pop("US_API_URL", None)
    env.update(base_env)
    return subprocess.run(
        [sys.executable, str(ROOT / "tools" / "us.py")] + args,
        cwd=str(ROOT), env=env, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE)


def parse_json(proc):
    return json.loads(proc.stdout.decode("utf-8", "replace"))


def main():
    p = argparse.ArgumentParser(prog="us_adapter_selftest")
    p.add_argument("--probe", action="store_true",
                   help="run the CLI -> adapter -> mock supervisor suite")
    p.parse_args()

    checks = [0, 0]

    def check(name, ok, detail=""):
        checks[0] += 1
        if not ok:
            checks[1] += 1
            print("FAIL %s%s" % (name, (" -- " + detail) if detail else ""))

    supervisor = MockSupervisor(("127.0.0.1", 0), MockSupervisorHandler)
    adapter = CloudAdapter("127.0.0.1:0",
                           "http://127.0.0.1:%d" % supervisor.server_port,
                           DEFAULT_TOKEN, DEFAULT_TOKEN)
    threads = [
        threading.Thread(target=supervisor.serve_forever, daemon=True),
        threading.Thread(target=adapter.serve_forever, daemon=True),
    ]
    for thread in threads:
        thread.start()
    started = time.monotonic()
    try:
        with tempfile.TemporaryDirectory(prefix="us-adapter-selftest-") as tmp:
            env = {
                "US_API_URL": "http://127.0.0.1:%d" % adapter.server_port,
                "US_HOME": str(Path(tmp) / "home"),
            }

            proc = run_cli(env, ["--json", "list"])
            data = parse_json(proc)
            check("adapter list", proc.returncode == 0 and
                  data.get("ok") is True and
                  len(data["data"]["instances"]) == 1,
                  proc.stderr.decode("utf-8", "replace"))

            proc = run_cli(env, ["--json", "inspect", "demo"])
            data = parse_json(proc)
            check("adapter inspect", proc.returncode == 0 and
                  data["data"]["instance"]["name"] == "demo",
                  json.dumps(data))

            proc = run_cli(env, ["--json", "exec", "demo", "echo", "ok"])
            data = parse_json(proc)
            check("adapter exec", proc.returncode == 0 and
                  data["data"]["stdout"] == "ok\n" and
                  data["data"]["exit"] == 0,
                  json.dumps(data))

            supervisor.calls.clear()
            proc = run_cli(env, ["--json", "restart", "demo"])
            data = parse_json(proc)
            check("adapter restart running instance",
                  proc.returncode == 0 and
                  data["data"].get("actual") == "running" and
                  ("stop", "demo") in supervisor.calls and
                  ("start", "demo") in supervisor.calls,
                  json.dumps(data) + " calls=" + repr(supervisor.calls))

            proc = run_cli(env, ["--json", "health"])
            data = parse_json(proc)
            check("adapter health", proc.returncode == 0 and
                  data["data"]["supervisor"]["version"] == "mock",
                  json.dumps(data))

            proc = run_cli(env, ["--json", "inspect", "missing"])
            data = parse_json(proc)
            check("adapter 404 mapping", proc.returncode == 5 and
                  data["error"]["code"] == "INSTANCE_NOT_FOUND",
                  json.dumps(data))

            proc = run_cli(dict(env, US_TOKEN="bad"),
                           ["--json", "health"])
            data = parse_json(proc)
            check("adapter auth mapping", proc.returncode == 3 and
                  data["error"]["code"] == "AUTH_EXPIRED",
                  json.dumps(data))

            base = "http://127.0.0.1:%d" % adapter.server_port
            with urllib.request.urlopen(base + "/SKILL.md") as response:
                served = response.read()
            expected = (ROOT / "skills" / "userland-vm" / "SKILL.md").read_bytes()
            check("skill md direct URL", served == expected)

            probe_md = b"# skill probe\n"
            request = urllib.request.Request(
                base + "/SKILL.md", data=probe_md, method="PUT")
            with urllib.request.urlopen(request) as response:
                response.read()
            with urllib.request.urlopen(base + "/SKILL.md") as response:
                check("skill md URL update", response.read() == probe_md)
    finally:
        adapter.shutdown()
        supervisor.shutdown()
        adapter.server_close()
        supervisor.server_close()

    elapsed = time.monotonic() - started
    if checks[1]:
        print("FAIL: %d/%d checks failed (%.2fs)" %
              (checks[1], checks[0], elapsed))
        return 1
    print("PASS: %d checks (%.2fs)" % (checks[0], elapsed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
