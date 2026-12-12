#!/usr/bin/env python3
"""us - cloud client CLI for instances, commands, logs and volumes.

Public commands (use --json for automation):

    us auth [TOKEN] | --logout
    us list
    us inspect <ref> [FIELD ...]
    us start NAME [--data NAME]
    us restart <ref>
    us stop <ref>
    us exec <ref> <command...>
    us logs <ref> [-n N]
    us tail <ref> <path> [-n N] [-f]
    us cat <ref> [PATH]
    us volume ls <name> [PATH]
    us volume get <name> PATH [-o FILE]
    us volume put <name> LOCAL [REMOTE]
    us volume delete <name> PATH
    us health

Instance references are names or uuids. Ports are observations, not addresses.
Cloud login and platform configuration are managed outside this help.
"""

import argparse
import base64
import getpass
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request
import uuid
from pathlib import Path

HELP = __doc__ or ""

EXIT_OK = 0
DEFAULT_API_URL = "http://127.0.0.1:8800"
DEFAULT_TOKEN = "sk-test"
CODE_EXIT = {
    "BAD_REQUEST": 2,
    "AUTH_EXPIRED": 3,
    "PERMISSION_DENIED": 4,
    "INSTANCE_NOT_FOUND": 5,
    "INSTANCE_NOT_READY": 5,
    "VOLUME_FILE_NOT_FOUND": 5,
    "SERVICE_UNAVAILABLE": 6,
    "CLOUD_API_ERROR": 7,
}

STATE = {
    "command": "",
    "json": False,
    "request_id": uuid.uuid4().hex,
    "api_url": None,
    "client": None,
}


class CliError(Exception):
    def __init__(self, code, message, hint="", exit_code=None):
        super().__init__(message)
        self.code = code
        self.message = message
        self.hint = hint
        self.exit_code = exit_code if exit_code is not None else \
            CODE_EXIT.get(code, 7)


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise CliError("BAD_REQUEST", message, "see `us --help`", 2)


def quote(value):
    return urllib.parse.quote(str(value), safe="")


def query(**kwargs):
    return urllib.parse.urlencode(
        {k: v for k, v in kwargs.items() if v is not None})


def home_dir():
    return Path(os.environ.get("US_HOME") or
                (Path.home() / ".us"))


def load_config():
    path = home_dir() / "config.json"
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def api_url():
    if STATE["api_url"]:
        return STATE["api_url"].rstrip("/")
    env = os.environ.get("US_API_URL")
    if env:
        return env.rstrip("/")
    url = load_config().get("api_url")
    if url:
        return str(url).rstrip("/")
    return DEFAULT_API_URL


def token_path():
    return home_dir() / "token"


def read_token():
    env = os.environ.get("US_TOKEN")
    if env:
        return env.strip()
    try:
        with open(token_path(), "r", encoding="utf-8") as f:
            return f.read().strip() or DEFAULT_TOKEN
    except OSError:
        return DEFAULT_TOKEN


def save_token(token):
    path = token_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(token.strip() + "\n")
    try:
        os.chmod(str(path), 0o600)
    except OSError:
        pass


def set_request_id(value):
    if value:
        STATE["request_id"] = str(value)


def error_from_payload(payload, path, default_status=200):
    if not isinstance(payload, dict):
        payload = {}
    err = payload.get("error")
    if isinstance(err, dict):
        code = err.get("code")
        message = err.get("message") or err.get("error") or "cloud API error"
        hint = err.get("hint") or ""
    else:
        code = payload.get("code")
        message = payload.get("message") or (err if isinstance(err, str) else "")
        hint = payload.get("hint") or ""
    if not message:
        message = "cloud API error"

    if code in CODE_EXIT:
        return CliError(code, message, hint)
    if default_status == 401:
        return CliError("AUTH_EXPIRED", message, hint, 3)
    if default_status == 403:
        return CliError("PERMISSION_DENIED", message, hint, 4)
    if default_status == 404:
        if "/volumes/" in path and ("files" in path or "raw" in path):
            return CliError("VOLUME_FILE_NOT_FOUND", message, hint, 5)
        return CliError("INSTANCE_NOT_FOUND", message, hint, 5)
    if default_status == 409:
        return CliError("INSTANCE_NOT_READY", message, hint, 5)
    if default_status in (503, 504):
        return CliError("SERVICE_UNAVAILABLE", message, hint, 6)
    if default_status == 400:
        return CliError("BAD_REQUEST", message, hint, 2)
    return CliError("CLOUD_API_ERROR", message, hint, 7)


def envelope(ok, data, error):
    return {
        "ok": ok,
        "command": STATE["command"],
        "data": data,
        "error": error,
        "request_id": STATE["request_id"],
    }


def human_json(data):
    print(json.dumps(data, ensure_ascii=False, indent=2))


def human_list(data):
    items = data.get("instances") or []
    if not items:
        print("no instances")
        return
    print("%-16s %-12s %-10s %s" % ("NAME", "UUID", "STATE", "DATA"))
    for item in items:
        print("%-16s %-12s %-10s %s" % (
            item.get("name") or item.get("label") or "-",
            (item.get("uuid") or "-")[:12],
            item.get("actual") or item.get("state") or "-",
            item.get("data") or "-"))


def human_exec(data):
    out = data.get("stdout") or ""
    err = data.get("stderr") or ""
    if out:
        print(out, end="" if out.endswith("\n") else "\n")
    if err:
        print(err, end="" if err.endswith("\n") else "\n", file=sys.stderr)
    if data.get("exit"):
        print("remote exit: %s" % data["exit"], file=sys.stderr)


def human_logs(data):
    for line in data.get("lines") or []:
        print(line)


def human_tail(data):
    text = data.get("text") or ""
    if text:
        print(text, end="" if text.endswith("\n") else "\n")


def human_cat(data):
    if data.get("binary"):
        print("binary file; use `us volume get`", file=sys.stderr)
        return
    text = data.get("text") or ""
    print(text, end="" if text.endswith("\n") else "\n")


def human_volume_ls(data):
    for entry in data.get("entries") or []:
        print("%-5s %10s %s" % (entry.get("type") or "-",
                                entry.get("size", "-"),
                                entry.get("path") or "-"))


def human_health(data):
    print("cloud: %s" % (data.get("status") or "-"))


HUMAN = {
    "list": human_list,
    "exec": human_exec,
    "logs": human_logs,
    "tail": human_tail,
    "cat": human_cat,
    "volume ls": human_volume_ls,
    "health": human_health,
}


def emit(data):
    if STATE["json"]:
        print(json.dumps(envelope(True, data, None), ensure_ascii=False))
        return
    HUMAN.get(STATE["command"], human_json)(data)


def fail(err):
    payload = envelope(False, None, {
        "code": err.code,
        "message": err.message,
        "hint": err.hint,
    })
    if STATE["json"]:
        print(json.dumps(payload, ensure_ascii=False))
    else:
        print("us: %s" % err.message, file=sys.stderr)
        if err.hint:
            print("  -> %s" % err.hint, file=sys.stderr)


class Client:
    def __init__(self):
        self.base = api_url()
        self.token = read_token()

    def headers(self):
        headers = {
            "Accept": "application/json",
            "X-Request-ID": STATE["request_id"],
        }
        if self.token and STATE["command"] != "auth":
            headers["Authorization"] = "Bearer " + self.token
        return headers

    def request(self, method, path, body=None, raw=False, timeout=120):
        headers = self.headers()
        data = None
        if raw:
            headers["Content-Type"] = "application/octet-stream"
            data = body
        elif body is not None:
            headers["Content-Type"] = "application/json"
            data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        req = urllib.request.Request(self.base + path, data=data,
                                     method=method, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                set_request_id(r.headers.get("X-Request-ID"))
                if raw:
                    return r.read()
                payload = json.loads(r.read() or b"{}")
        except urllib.error.HTTPError as e:
            set_request_id(e.headers.get("X-Request-ID"))
            detail = e.read().decode("utf-8", "replace")
            try:
                payload = json.loads(detail)
            except ValueError:
                payload = {"message": detail}
            raise error_from_payload(payload, path, e.code)
        except urllib.error.URLError as e:
            raise CliError("SERVICE_UNAVAILABLE",
                           "cloud API unreachable: %s" % e.reason,
                           "check US_API_URL or platform config", 6)

        if isinstance(payload, dict):
            set_request_id(payload.get("request_id"))
            if payload.get("ok") is False:
                raise error_from_payload(payload, path)
            if "data" in payload:
                return payload["data"]
        return payload

    def sse(self, path, timeout=45):
        req = urllib.request.Request(self.base + path, headers=self.headers())
        req.add_header("Accept", "text/event-stream")
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                set_request_id(r.headers.get("X-Request-ID"))
                event, lines = None, []
                for raw in r:
                    line = raw.decode("utf-8", "replace").rstrip("\r\n")
                    if not line:
                        if event == "error" and lines:
                            text = "\n".join(lines)
                            try:
                                payload = json.loads(text)
                            except ValueError:
                                payload = {"message": text}
                            raise error_from_payload(payload, path)
                        if event and lines:
                            try:
                                yield json.loads("\n".join(lines))
                            except ValueError:
                                pass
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
        except urllib.error.HTTPError as e:
            set_request_id(e.headers.get("X-Request-ID"))
            detail = e.read().decode("utf-8", "replace")
            try:
                payload = json.loads(detail)
            except ValueError:
                payload = {"message": detail}
            raise error_from_payload(payload, path, e.code)
        except urllib.error.URLError as e:
            raise CliError("SERVICE_UNAVAILABLE",
                           "cloud API unreachable: %s" % e.reason,
                           "check US_API_URL or platform config", 6)


def client():
    if STATE["client"] is None:
        STATE["client"] = Client()
    return STATE["client"]


def cmd_auth(args):
    if args and args[0] in ("--logout", "logout"):
        try:
            token_path().unlink()
        except OSError:
            pass
        return {"status": "logged_out"}
    p = Parser(prog="us auth", add_help=False)
    p.add_argument("token", nargs="?")
    a = p.parse_args(args)
    token = a.token
    if not token:
        try:
            token = getpass.getpass("Token: ").strip()
        except (EOFError, KeyboardInterrupt):
            raise CliError("BAD_REQUEST", "token input cancelled",
                           "use `us auth <TOKEN>`", 2)
    if not token:
        raise CliError("BAD_REQUEST", "a token is required",
                       "use `us auth <TOKEN>`", 2)
    client().request("POST", "/v1/auth", {"token": token})
    save_token(token)
    return {"status": "logged_in"}


def cmd_list(_):
    return client().request("GET", "/v1/instances")


def cmd_inspect(args):
    p = Parser(prog="us inspect", add_help=False)
    p.add_argument("ref")
    p.add_argument("fields", nargs="*")
    a = p.parse_args(args)
    path = "/v1/instances/" + quote(a.ref)
    if a.fields:
        path += "?" + query(fields=",".join(a.fields))
    return client().request("GET", path)


def cmd_start(args):
    p = Parser(prog="us start", add_help=False)
    p.add_argument("name")
    p.add_argument("--data", metavar="NAME")
    a = p.parse_args(args)
    return client().request("POST", "/v1/instances",
                            {"name": a.name, "data": a.data})


def cmd_restart(args):
    p = Parser(prog="us restart", add_help=False)
    p.add_argument("ref")
    a = p.parse_args(args)
    return client().request("POST",
                            "/v1/instances/%s/restart" % quote(a.ref), {})


def cmd_stop(args):
    p = Parser(prog="us stop", add_help=False)
    p.add_argument("ref")
    a = p.parse_args(args)
    return client().request("POST",
                            "/v1/instances/%s/stop" % quote(a.ref), {})


def cmd_exec(args):
    p = Parser(prog="us exec", add_help=False)
    p.add_argument("ref")
    p.add_argument("cmd", nargs=argparse.REMAINDER)
    a = p.parse_args(args)
    if not a.cmd:
        raise CliError("BAD_REQUEST", "a command is required",
                       "use `us exec <ref> <command...>`", 2)
    return client().request("POST",
                            "/v1/instances/%s/exec" % quote(a.ref),
                            {"cmd": " ".join(a.cmd)})


def cmd_logs(args):
    p = Parser(prog="us logs", add_help=False)
    p.add_argument("ref")
    p.add_argument("-n", type=int, default=50)
    a = p.parse_args(args)
    return client().request("GET", "/v1/instances/%s/logs?%s" % (
        quote(a.ref), query(tail=a.n)))


def cmd_tail(args):
    p = Parser(prog="us tail", add_help=False)
    p.add_argument("ref")
    p.add_argument("path", nargs="?", default="run.log")
    p.add_argument("-n", type=int, default=200)
    p.add_argument("--offset", type=int)
    p.add_argument("-f", "--follow", action="store_true")
    a = p.parse_args(args)
    path = "/v1/instances/%s/tail?%s" % (quote(a.ref), query(
        path=a.path, n=a.n, offset=a.offset,
        follow=1 if a.follow else 0))
    if not a.follow:
        return client().request("GET", path)
    for event in client().sse(path):
        payload = event.get("data", event) if isinstance(event, dict) else {}
        emit(payload)
    return None


def cmd_cat(args):
    p = Parser(prog="us cat", add_help=False)
    p.add_argument("ref")
    p.add_argument("path", nargs="?", default="run.sh")
    a = p.parse_args(args)
    return client().request("GET", "/v1/instances/%s/files?%s" % (
        quote(a.ref), query(path=a.path)))


def cmd_volume_ls(args):
    p = Parser(prog="us volume ls", add_help=False)
    p.add_argument("name")
    p.add_argument("path", nargs="?", default="")
    a = p.parse_args(args)
    return client().request("GET", "/v1/volumes/%s/files?%s" % (
        quote(a.name), query(path=a.path)))


def cmd_volume_get(args):
    p = Parser(prog="us volume get", add_help=False)
    p.add_argument("name")
    p.add_argument("path")
    p.add_argument("-o", "--output", metavar="FILE")
    a = p.parse_args(args)
    url = "/v1/volumes/%s/files/raw?%s" % (quote(a.name), query(path=a.path))
    blob = client().request("GET", url, raw=True)
    if STATE["json"]:
        return {"path": a.path, "size": len(blob),
                "base64": base64.b64encode(blob).decode("ascii")}
    if a.output:
        with open(a.output, "wb") as f:
            f.write(blob)
        print("wrote %s (%d bytes)" % (a.output, len(blob)))
        return None
    sys.stdout.buffer.write(blob)
    sys.stdout.buffer.flush()
    return None


def cmd_volume_put(args):
    p = Parser(prog="us volume put", add_help=False)
    p.add_argument("name")
    p.add_argument("local")
    p.add_argument("remote", nargs="?")
    a = p.parse_args(args)
    if os.path.isdir(a.local):
        raise CliError("BAD_REQUEST", "%s is a directory" % a.local,
                       "upload one file at a time", 2)
    try:
        with open(a.local, "rb") as f:
            blob = f.read()
    except OSError as e:
        raise CliError("BAD_REQUEST", "cannot read %s: %s" % (a.local, e),
                       "check the local file path", 2)
    remote = a.remote or os.path.basename(os.path.normpath(a.local))
    url = "/v1/volumes/%s/files/raw?%s" % (quote(a.name), query(path=remote))
    client().request("PUT", url, blob, raw=True, timeout=300)
    return {"path": remote, "size": len(blob)}


def cmd_volume_delete(args):
    p = Parser(prog="us volume delete", add_help=False)
    p.add_argument("name")
    p.add_argument("path")
    a = p.parse_args(args)
    client().request("DELETE", "/v1/volumes/%s/files?%s" % (
        quote(a.name), query(path=a.path)))
    return {"path": a.path}


VOLUME_COMMANDS = {
    "ls": cmd_volume_ls,
    "get": cmd_volume_get,
    "put": cmd_volume_put,
    "delete": cmd_volume_delete,
}


def cmd_volume(args):
    if not args:
        raise CliError("BAD_REQUEST", "a volume action is required",
                       "use `us volume ls|get|put|delete`", 2)
    action = args[0]
    fn = VOLUME_COMMANDS.get(action)
    if not fn:
        raise CliError("BAD_REQUEST", "unknown volume action %r" % action,
                       "use `us volume ls|get|put|delete`", 2)
    STATE["command"] = "volume " + action
    return fn(args[1:])


def cmd_health(_):
    return client().request("GET", "/v1/health")


COMMANDS = {
    "auth": cmd_auth,
    "list": cmd_list,
    "inspect": cmd_inspect,
    "start": cmd_start,
    "restart": cmd_restart,
    "stop": cmd_stop,
    "exec": cmd_exec,
    "logs": cmd_logs,
    "tail": cmd_tail,
    "cat": cmd_cat,
    "volume": cmd_volume,
    "health": cmd_health,
}


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if not argv:
        print(HELP.strip())
        return 2
    if "-h" in argv or "--help" in argv:
        print(HELP.strip())
        return 0
    rest = []
    for arg in argv:
        if arg == "--json":
            STATE["json"] = True
        elif arg.startswith("--api-url="):
            STATE["api_url"] = arg.split("=", 1)[1]
        else:
            rest.append(arg)
    if not rest:
        print(HELP.strip())
        return 2
    cmd = rest[0]
    if cmd not in COMMANDS:
        raise CliError("BAD_REQUEST", "unknown command %r" % cmd,
                       "see `us --help`", 2)
    STATE["command"] = cmd
    result = COMMANDS[cmd](rest[1:])
    if result is not None:
        emit(result)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except CliError as exc:
        fail(exc)
        sys.exit(exc.exit_code)
    except KeyboardInterrupt:
        sys.exit(130)
