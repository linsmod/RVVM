#!/usr/bin/env python3
"""Minimal local cloud API adapter for `tools/us.py`.

Single static token, no tenant/project system. Maps the customer-facing /v1/*
contract onto the existing supervisor HTTP API. Defaults:
  bind             127.0.0.1:8800
  cloud token      sk-test
  supervisor API   http://127.0.0.1:7911
"""

import argparse
import importlib.util
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BIND = "127.0.0.1:8800"
DEFAULT_TOKEN = "sk-test"
DEFAULT_SUPERVISOR_URL = "http://127.0.0.1:7911"


class ProxyError(Exception):
    def __init__(self, status, code, message, hint=""):
        super().__init__(message)
        self.status = status
        self.code = code
        self.message = message
        self.hint = hint


def default_supervisor_token():
    path = ROOT / "tools" / "supervisor" / "us.py"
    try:
        spec = importlib.util.spec_from_file_location("supervisor_us_client", str(path))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module.token_value()
    except Exception:
        return ""


def envelope(ok, command, data, error, request_id):
    return {
        "ok": ok,
        "command": command,
        "data": data,
        "error": error,
        "request_id": request_id,
    }


def map_supervisor_error(status, payload, path):
    if not isinstance(payload, dict):
        payload = {}
    code = payload.get("code")
    message = payload.get("error") or payload.get("message") or \
        "supervisor request failed"
    hint = payload.get("hint") or ""
    if status == 400:
        return 400, "BAD_REQUEST", message, hint
    if status == 404:
        if "/volumes/" in path and "/fs" in path:
            return 404, "VOLUME_FILE_NOT_FOUND", message, hint
        return 404, "INSTANCE_NOT_FOUND", message, hint
    if status in (401, 403, 500, 502, 503, 504):
        return 503, "SERVICE_UNAVAILABLE", \
            "cloud backend cannot reach supervisor", \
            "check supervisor token, address and daemon health; " + hint
    if status == 409:
        return 409, "INSTANCE_NOT_READY", message, hint
    return 502, "CLOUD_API_ERROR", message, hint


def make_handler():
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def token(self):
            value = self.headers.get("Authorization", "")
            return value[7:] if value.startswith("Bearer ") else ""

        def query(self):
            return urllib.parse.parse_qs(
                urllib.parse.urlparse(self.path).query)

        def one(self, key, default=""):
            return self.query().get(key, [default])[0]

        def send_json(self, status, obj):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("X-Request-ID", self.rid())
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def ok(self, command, data):
            self.send_json(200, envelope(
                True, command, data, None, self.rid()))

        def error(self, status, code, message, hint=""):
            self.send_json(status, envelope(
                False, self.command_name, None,
                {"code": code, "message": message, "hint": hint},
                self.rid()))

        def raw_body(self):
            size = int(self.headers.get("Content-Length") or 0)
            return self.rfile.read(size) if size else b""

        def json_body(self):
            raw = self.raw_body()
            try:
                return json.loads(raw or b"{}")
            except ValueError:
                return {}

        def authed(self):
            if self.token() == self.server.cloud_token:
                return
            raise ProxyError(401, "AUTH_EXPIRED",
                             "token invalid or expired",
                             "run `us auth <TOKEN>`")

        def proxy(self, method, path, body=None, raw_body=False,
                  raw_reply=False, stream=False):
            headers = {
                "Accept": "text/event-stream" if stream else "application/json",
                "X-Request-ID": self.rid(),
            }
            if self.server.supervisor_token:
                headers["Authorization"] = \
                    "Bearer " + self.server.supervisor_token
            data = None
            if raw_body:
                headers["Content-Type"] = "application/octet-stream"
                data = body
            elif body is not None:
                headers["Content-Type"] = "application/json"
                data = json.dumps(body, ensure_ascii=False).encode("utf-8")
            req = urllib.request.Request(
                self.server.supervisor_url + path, data=data,
                method=method, headers=headers)
            try:
                response = urllib.request.urlopen(
                    req, timeout=300 if raw_body else 120)
            except urllib.error.HTTPError as e:
                detail = e.read().decode("utf-8", "replace")
                try:
                    payload = json.loads(detail)
                except ValueError:
                    payload = {"message": detail}
                status, code, message, hint = map_supervisor_error(
                    e.code, payload, path)
                raise ProxyError(status, code, message, hint)
            except urllib.error.URLError as e:
                raise ProxyError(503, "SERVICE_UNAVAILABLE",
                                 "supervisor unreachable: %s" % e.reason,
                                 "check supervisor address and daemon health")

            if stream:
                return response
            with response:
                header_id = response.headers.get("X-Request-ID")
                if header_id:
                    self.rid_value = header_id
                if raw_reply:
                    return response.read()
                payload = json.loads(response.read() or b"{}")
                return payload

        def rid(self):
            value = getattr(self, "rid_value", None)
            if value:
                return value
            return self.headers.get("X-Request-ID") or uuid.uuid4().hex

        def ref_path(self, ref, suffix=""):
            return "/api/instances/" + urllib.parse.quote(ref, safe="") + suffix

        def volume_path(self, name, suffix=""):
            return "/api/volumes/" + urllib.parse.quote(name, safe="") + suffix

        def current_skill(self):
            body = getattr(self.server, "skill_body", b"")
            if body:
                return body
            path = ROOT / "skills" / "userland-vm" / "SKILL.md"
            return path.read_bytes() if path.is_file() else b""

        def send_skill(self):
            body = self.current_skill()
            self.send_response(200)
            self.send_header("Content-Type", "text/markdown; charset=utf-8")
            self.send_header("X-Request-ID", self.rid())
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def receive_skill(self):
            body = self.raw_body()
            self.server.skill_body = body
            self.send_response(200)
            self.send_header("X-Request-ID", self.rid())
            self.send_header("Content-Length", "0")
            self.end_headers()

        def dispatch(self, method):
            self.command_name = "request"
            self.rid_value = None
            path = urllib.parse.urlparse(self.path).path
            parts = path.strip("/").split("/")
            try:
                if path == "/v1/auth" and method == "POST":
                    self.command_name = "auth"
                    body = self.json_body()
                    if body.get("token") == self.server.cloud_token:
                        return self.ok("auth", {"status": "logged_in"})
                    raise ProxyError(401, "AUTH_EXPIRED",
                                     "token rejected", "use the configured token")
                if path == "/SKILL.md":
                    if method == "GET":
                        return self.send_skill()
                    if method == "PUT":
                        return self.receive_skill()
                self.authed()

                if path == "/v1/health" and method == "GET":
                    self.command_name = "health"
                    payload = self.proxy("GET", "/api/health")
                    return self.ok("health", {
                        "status": "ok", "supervisor": payload,
                    })

                if path == "/v1/instances":
                    if method == "GET":
                        self.command_name = "list"
                        payload = self.proxy("GET", "/api/instances")
                        return self.ok("list", {
                            "instances": payload.get("instances") or [],
                        })
                    if method == "POST":
                        self.command_name = "start"
                        body = self.json_body()
                        payload = self.proxy("POST", "/api/instances", body)
                        return self.ok("start", {
                            "name": payload.get("name"),
                            "uuid": payload.get("uuid"),
                            "actual": payload.get("actual"),
                            "data": payload.get("data"),
                        })

                if len(parts) >= 3 and parts[:2] == ["v1", "instances"]:
                    ref = parts[2]
                    action = parts[3] if len(parts) >= 4 else ""
                    if not action and method == "GET":
                        self.command_name = "inspect"
                        suffix = "/inspect"
                        fields = self.one("fields")
                        if fields:
                            suffix += "?fields=" + urllib.parse.quote(fields, safe="")
                        payload = self.proxy("GET", self.ref_path(ref, suffix))
                        return self.ok("inspect", {"instance": payload})
                    if action == "restart" and method == "POST":
                        self.command_name = "restart"
                        self.proxy("POST", self.ref_path(ref, "/stop"), {})
                        payload = self.proxy(
                            "POST", self.ref_path(ref, "/start"), {})
                        return self.ok("restart", {
                            "name": payload.get("name") or ref,
                            "uuid": payload.get("uuid"),
                            "actual": payload.get("actual"),
                        })
                    if action == "stop" and method == "POST":
                        self.command_name = "stop"
                        payload = self.proxy(
                            "POST", self.ref_path(ref, "/stop"), {})
                        return self.ok("stop", {
                            "name": payload.get("name") or ref,
                            "uuid": payload.get("uuid"),
                            "actual": payload.get("actual"),
                        })
                    if action == "exec" and method == "POST":
                        self.command_name = "exec"
                        body = self.json_body()
                        payload = self.proxy(
                            "POST", self.ref_path(ref, "/exec"),
                            {"cmd": body.get("cmd", "")})
                        return self.ok("exec", {
                            "stdout": payload.get("stdout", ""),
                            "stderr": payload.get("stderr", ""),
                            "exit": payload.get("exit", 0),
                        })
                    if action == "logs" and method == "GET":
                        self.command_name = "logs"
                        payload = self.proxy("GET", self.ref_path(
                            ref, "/log?tail=" + urllib.parse.quote(
                                self.one("tail", "50"))))
                        return self.ok("logs", {
                            "lines": payload.get("log") or [],
                        })
                    if action == "tail" and method == "GET":
                        self.command_name = "tail"
                        return self.tail(ref)
                    if action == "files" and method == "GET":
                        self.command_name = "cat"
                        payload = self.proxy("GET", self.ref_path(
                            ref, "/fs/file?path=" + urllib.parse.quote(
                                self.one("path", "run.sh"), safe="")))
                        return self.ok("cat", {
                            "path": self.one("path", "run.sh"),
                            "text": payload.get("text", ""),
                            "truncated": bool(payload.get("truncated")),
                            "binary": bool(payload.get("binary")),
                        })

                if len(parts) >= 4 and parts[:2] == ["v1", "volumes"]:
                    name = parts[2]
                    action = parts[4] if len(parts) >= 5 and \
                        parts[3] == "files" else parts[3]
                    blob_path = self.one("path", "file.bin")
                    quoted = urllib.parse.quote(blob_path, safe="")
                    if action == "files" and method == "GET":
                        self.command_name = "volume ls"
                        payload = self.proxy("GET", self.volume_path(
                            name, "/fs?path=" + urllib.parse.quote(
                                self.one("path", ""), safe="")))
                        return self.ok("volume ls", {
                            "entries": payload.get("entries") or [],
                        })
                    if action == "raw" and method == "GET":
                        self.command_name = "volume get"
                        blob = self.proxy("GET", self.volume_path(
                            name, "/fs/raw?path=" + quoted), raw_reply=True)
                        return self.send_raw(blob)
                    if action == "raw" and method == "PUT":
                        self.command_name = "volume put"
                        blob = self.raw_body()
                        payload = self.proxy("PUT", self.volume_path(
                            name, "/fs/file?path=" + quoted),
                            blob, raw_body=True)
                        return self.ok("volume put", {
                            "path": blob_path,
                            "size": payload.get("size", len(blob)),
                        })
                    if action == "files" and method == "DELETE":
                        self.command_name = "volume delete"
                        self.proxy("DELETE", self.volume_path(
                            name, "/fs/file?path=" + quoted))
                        return self.ok("volume delete", {"path": blob_path})

                raise ProxyError(404, "CLOUD_API_ERROR", "no route",
                                 "check the us command and arguments")
            except ProxyError as e:
                self.error(e.status, e.code, e.message, e.hint)

        def tail(self, ref):
            path = self.one("path", "run.log")
            params = {"path": path, "follow": self.one("follow", "0")}
            tail = self.one("tail")
            offset = self.one("offset")
            if offset:
                params["offset"] = offset
            elif tail:
                params["tail"] = tail
            suffix = "/tail?" + urllib.parse.urlencode(params)
            if self.one("follow") == "1":
                return self.tail_stream(self.proxy(
                    "GET", self.ref_path(ref, suffix), stream=True))
            payload = self.proxy("GET", self.ref_path(ref, suffix))
            return self.ok("tail", {
                "text": payload.get("text", ""),
                "next": payload.get("next"),
            })

        def tail_stream(self, response):
            with response:
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("X-Request-ID", self.rid())
                self.end_headers()
                event, lines = None, []
                for raw in response:
                    line = raw.decode("utf-8", "replace").rstrip("\r\n")
                    if not line:
                        if event and lines:
                            try:
                                payload = json.loads("\n".join(lines))
                            except ValueError:
                                payload = {}
                            data = payload.get("data", payload) \
                                if isinstance(payload, dict) else {}
                            body = json.dumps(envelope(
                                True, "tail", data, None, self.rid()),
                                ensure_ascii=False)
                            self.wfile.write(
                                ("event: %s\ndata: %s\n\n" %
                                 (event, body)).encode("utf-8"))
                            self.wfile.flush()
                        event, lines = None, []
                        continue
                    if line.startswith(":"):
                        continue
                    field, _, value = line.partition(":")
                    if value.startswith(" "):
                        value = value[1:]
                    if field == "event":
                        event = value
                    elif field == "data":
                        lines.append(value)

        def send_raw(self, blob):
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("X-Request-ID", self.rid())
            self.send_header("Content-Length", str(len(blob)))
            self.end_headers()
            self.wfile.write(blob)

        def do_GET(self):
            self.dispatch("GET")

        def do_POST(self):
            self.dispatch("POST")

        def do_PUT(self):
            self.dispatch("PUT")

        def do_DELETE(self):
            self.dispatch("DELETE")

    return Handler


class CloudAdapter(ThreadingHTTPServer):
    def __init__(self, bind, supervisor_url, supervisor_token, cloud_token):
        host, port = bind.rsplit(":", 1)
        super().__init__((host, int(port)), make_handler())
        self.supervisor_url = supervisor_url.rstrip("/")
        self.supervisor_token = supervisor_token
        self.cloud_token = cloud_token
        self.skill_body = b""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bind", default=DEFAULT_BIND)
    p.add_argument("--token", default=DEFAULT_TOKEN)
    p.add_argument("--supervisor-url", default=os.environ.get(
        "US_SUPERVISOR_URL", DEFAULT_SUPERVISOR_URL))
    p.add_argument("--supervisor-token", default=None)
    a = p.parse_args()
    sup_token = a.supervisor_token
    if sup_token is None:
        sup_token = default_supervisor_token()
    server = CloudAdapter(a.bind, a.supervisor_url, sup_token, a.token)
    print("cloud adapter on http://%s -> %s (token %s)" % (
        a.bind, a.supervisor_url,
        "sk-..." if a.token else "none"))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
