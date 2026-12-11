#!/usr/bin/env python3
"""us - the userland supervisor's thin CLI.

Talks only to the daemon's HTTP API (see docs/design-userland-supervisor.md):
never touches the database, never spawns a core itself. Standard library only.

    us list
    us start NAME [--data DATA_NAME]
    us inspect <name|uuid> [FIELD ...]
    us rename <name|uuid> NAME
    us restart <name|uuid>
    us stop <name|uuid>
    us rm <name|uuid> [--purge]
    us logs <name|uuid> [-n N]
    us cat <name|uuid> [PATH]       print a file from /persist (default run.sh)
    us tail <name|uuid> [PATH] [-n N] [-f]   follow a file from /persist
    us exec <name|uuid> <command...>
    us volumes
    us volume ls <name> [PATH]      list a volume that has no instance row
    us volume cat <name> [PATH]     print a file from a volume
    us volume stat <name> [PATH]
    us volume tail <name> [PATH] [-n N] [-f]
    us volume get <name> PATH [-o FILE]
    us volume put <name> <local-file|DIR> [REMOTE-PATH] [-r]   upload into the volume (-r packs a dir as tar.gz)
    us volume rm <name> [--yes]     delete one idle durable volume
    us volume delete <name> PATH    delete one file (or empty dir) in a volume
    us prune [--yes]
    us health
    us doctor                      只读体检：连接、token、release、数据根、实例状态

Ports are allocated by the daemon and shown as information only. Every
operation takes a name or a uuid; a port number is never an instance reference.
A core PID and its per-start rootfs directory are diagnostics, not identity:
they are absent from default views; ask `us inspect REF pid rootfs` when needed.

Endpoint/token: --url/--token/--token-file/--data-root flags, then US_URL /
US_TOKEN / US_TOKEN_FILE / SUPERVISOR_TOKEN / US_DATA_ROOT, then
<data-root>/supervisor/token, then the newest
release.*/runtime/supervisor/token for an older daemon, then
http://127.0.0.1:7911. Credentials live in the data root so publishing a new
release tree does not change them. The daemon requires a token: loopback is
not an authentication boundary (a guest shares the host's network stack).
"""

import argparse
import io
import json
import os
import re
import sys
import tarfile
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_URL = "http://127.0.0.1:7911"
NAME_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,62}")


def valid_name(name):
    return NAME_RE.fullmatch(name) is not None and name[-1] not in ".-" \
        and not name.isdigit()


def ref_path(ref, suffix=""):
    """One instance-scoped API path. The reference is a name or a uuid."""
    if not ref or (ref.isdigit() and len(ref) <= 5):
        die("an instance reference must be a name or uuid, not a port: %r" % ref)
    return "/api/instances/" + urllib.parse.quote(ref, safe="") + suffix


# Set by main() from the flags; call() is used by every command, so keeping
# the options here avoids threading them through seven signatures.
OPTS = {"url": None, "token": None, "token_file": None, "data_root": None}


def parse_globals(argv):
    """Pull --url/--token/--token-file/--data-root (and = spellings) out of
    argv, wherever they appear, and return the command and its own arguments."""
    rest = []
    i = 0
    while i < len(argv):
        a = argv[i]
        key = None
        if a in ("--url", "--token", "--token-file", "--data-root") and i + 1 < len(argv):
            key, val = a[2:].replace("-", "_"), argv[i + 1]
            i += 2
        elif a.startswith("--url="):
            key, val = "url", a.split("=", 1)[1]
            i += 1
        elif a.startswith("--token-file="):
            key, val = "token_file", a.split("=", 1)[1]
            i += 1
        elif a.startswith("--token="):
            key, val = "token", a.split("=", 1)[1]
            i += 1
        elif a.startswith("--data-root="):
            key, val = "data_root", a.split("=", 1)[1]
            i += 1
        else:
            rest.append(a)
            i += 1
            continue
        OPTS[key] = val
    return rest


def default_data_root():
    """Mirror supervisor.py's default so CLI and daemon pick the same stable
    credential path. It is deliberately a small duplicate: the CLI is a thin
    API client and imports no daemon internals."""
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    else:
        base = os.environ.get("XDG_DATA_HOME") or os.path.join(
            os.path.expanduser("~"), ".local", "share")
    return os.path.join(base, "rvvm-supervisor")


def default_token_file():
    """Pick the daemon's token: explicit path, then the stable data-root copy,
    then the old release-local copy for a daemon that predates the migration.
    The release-local fallback is sorted by mtime only because that is what an
    old daemon used; it is no longer the primary source."""
    path = OPTS["token_file"] or os.environ.get("US_TOKEN_FILE")
    if path:
        return path
    data_root = OPTS["data_root"] or os.environ.get("US_DATA_ROOT") or \
        default_data_root()
    stable = os.path.join(data_root, "supervisor", "token")
    if os.path.isfile(stable):
        return stable
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(os.path.dirname(here))
    candidates = []
    try:
        for name in os.listdir(repo):
            if not name.startswith("release."):
                continue
            full = os.path.join(repo, name, "runtime", "supervisor", "token")
            if os.path.isfile(full):
                candidates.append(full)
    except OSError:
        return None
    if not candidates:
        return None
    return max(candidates, key=os.path.getmtime)


def token_value():
    token = OPTS["token"] or os.environ.get("US_TOKEN") or \
        os.environ.get("SUPERVISOR_TOKEN")
    if token:
        return token
    path = default_token_file()
    if not path:
        return ""
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.read().strip()
    except OSError:
        return ""


def token_source_label(path):
    """Name the token source without printing a token or a host path."""
    if not path:
        return "--token-file"
    norm = path.replace("\\", "/")
    if "/runtime/supervisor/token" in norm:
        return "<release>/runtime/supervisor/token"
    if norm.endswith("/supervisor/token"):
        return "<data-root>/supervisor/token"
    return os.path.basename(path)


def die(msg):
    print("us: " + msg, file=sys.stderr)
    sys.exit(1)


def report_start_failure(data, ref, stream=sys.stdout):
    """A start that came back 200 but did not come up carries its own reason.

    Printing just "instance X: failed" throws away the daemon's answer - the
    core's exit code and what it suggests - which is the difference between
    "look at the log" and "something outside the guest ended it"."""
    failure = data.get("failure") or {}
    print("instance %s: %s" % (ref, failure.get("message") or data.get("actual")),
          file=stream)
    if failure.get("hint"):
        print("  -> %s" % failure["hint"], file=stream)


class UsError(Exception):
    """An API/transport failure that callers may want to report themselves."""


def _base_url():
    return (OPTS["url"] or os.environ.get("US_URL") or
            DEFAULT_URL).rstrip("/")


def _error_text(e):
    """Read one HTTPError body and turn it into the daemon's code+hint text."""
    detail = e.read().decode("utf-8", "replace")
    try:
        payload = json.loads(detail)
    except (ValueError, AttributeError):
        return "%d %s" % (e.code, detail)
    text = "%d %s" % (e.code, payload.get("error", detail))
    if payload.get("code"):
        text += " [%s]" % payload["code"]
    if payload.get("hint"):
        text += "\n  -> " + payload["hint"]
    return text


def try_call(method, path, body=None):
    """One HTTP round-trip; raises UsError instead of exiting.

    us doctor uses this so an unreachable daemon becomes a reported check
    rather than a CLI crash. Every other command goes through call()."""
    url = _base_url()
    token = token_value()
    req = urllib.request.Request(url + path, method=method)
    if token:
        req.add_header("Authorization", "Bearer " + token)
    data = None
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, data, timeout=120) as r:
            payload = r.read()
            return r.status, (json.loads(payload) if payload else {})
    except urllib.error.HTTPError as e:
        raise UsError(_error_text(e))
    except urllib.error.URLError as e:
        raise UsError("daemon unreachable at %s (%s)" % (url, e.reason))


def call_raw(path):
    """GET bytes (file download); errors carry the daemon's code+hint."""
    url = _base_url()
    req = urllib.request.Request(url + path)
    token = token_value()
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            return r.read()
    except urllib.error.HTTPError as e:
        raise UsError(_error_text(e))
    except urllib.error.URLError as e:
        raise UsError("daemon unreachable at %s (%s)" % (url, e.reason))


def put_raw(path, blob):
    """PUT raw bytes (file upload); errors carry the daemon's code+hint."""
    url = _base_url()
    req = urllib.request.Request(url + path, data=blob, method="PUT")
    req.add_header("Content-Type", "application/octet-stream")
    token = token_value()
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=300) as r:
            payload = r.read()
            return r.status, (json.loads(payload) if payload else {})
    except urllib.error.HTTPError as e:
        raise UsError(_error_text(e))
    except urllib.error.URLError as e:
        raise UsError("daemon unreachable at %s (%s)" % (url, e.reason))


def sse_events(path):
    """Yield (event, payload) from the daemon's SSE log stream.

    Each connection is short by design (the server ends it after `timeout`);
    the caller reconnects with its cursor, so the tail survives restarts."""
    url = _base_url() + path
    req = urllib.request.Request(url)
    token = token_value()
    if token:
        req.add_header("Authorization", "Bearer " + token)
    req.add_header("Accept", "text/event-stream")
    try:
        with urllib.request.urlopen(req, timeout=45) as r:
            event, data = None, []
            for raw in r:
                line = raw.decode("utf-8", "replace").rstrip("\r\n")
                if not line:
                    if event and data:
                        yield event, json.loads("\n".join(data))
                    event, data = None, []
                    continue
                if line.startswith(":"):
                    continue
                field, _, value = line.partition(":")
                if value.startswith(" "):
                    value = value[1:]
                if field == "event":
                    event = value
                elif field == "data":
                    data.append(value)
    except urllib.error.HTTPError as e:
        raise UsError(_error_text(e))
    except urllib.error.URLError as e:
        raise UsError("daemon unreachable at %s (%s)" % (_base_url(), e.reason))


def call(method, path, body=None):
    """The normal command path: a failed request exits non-zero."""
    try:
        return try_call(method, path, body)
    except UsError as e:
        die(str(e))


def cmd_list(_):
    _, data = call("GET", "/api/instances")
    inst = data.get("instances", [])
    if not inst:
        print("no instances")
        return
    print("%-12s %-9s %-8s %-4s %-34s %-6s %-20s %s" %
          ("NAME", "ACTUAL", "DESIRED", "TCP", "UUID", "PORT", "STARTED", "DATA"))
    for i in inst:
        print("%-12s %-9s %-8s %-4s %-34s %-6d %-20s %s" % (
            i.get("label") or "-",
            i["actual"], i["desired"],
            "yes" if i.get("tcp") else "no",
            i.get("uuid") or "-",
            i["port"],
            i.get("started_at") or "-",
            i.get("data") or "-"))


def cmd_start(rest):
    p = argparse.ArgumentParser(prog="us start", add_help=False)
    p.add_argument("--data", metavar="NAME",
                   help="give this instance a durable directory "
                        "(<data-root>/volumes/<NAME>-<uuid>), mounted at /persist")
    p.add_argument("name", help="instance name (also the guest hostname)")
    a = p.parse_args(rest)
    if not valid_name(a.name):
        die("invalid name %r (use 1-63 chars: letters, digits, . _ -; "
            "not all digits)" % a.name)
    _, data = call("POST", "/api/instances",
                   {"name": a.name, "data": a.data})
    if data.get("actual") != "running":
        report_start_failure(data, a.name)
        sys.exit(1)
    # Print the identity first: callers confirm the uuid instead of a port.
    print(json.dumps({k: data.get(k) for k in
                      ("name", "uuid", "port", "actual", "data")},
                     ensure_ascii=False))


def cmd_inspect(rest):
    p = argparse.ArgumentParser(prog="us inspect", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("fields", nargs="*", help="only return these fields")
    a = p.parse_args(rest)
    suffix = "?fields=" + ",".join(a.fields) if a.fields else ""
    _, data = call("GET", ref_path(a.ref, "/inspect" + suffix))
    print(json.dumps(data, ensure_ascii=False))


def cmd_rename(rest):
    p = argparse.ArgumentParser(prog="us rename", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("name")
    a = p.parse_args(rest)
    if not valid_name(a.name):
        die("invalid name %r (use 1-63 chars: letters, digits, . _ -)" % a.name)
    _, data = call("PATCH", ref_path(a.ref), {"name": a.name})
    print("renamed: %s -> %s" % (a.ref, data["name"]))


def cmd_restart(rest):
    p = argparse.ArgumentParser(prog="us restart", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    a = p.parse_args(rest)
    _, data = call("POST", ref_path(a.ref, "/start"), {})
    if data.get("actual") != "running":
        report_start_failure(data, a.ref, sys.stderr)
        sys.exit(1)
    print(json.dumps({k: data.get(k) for k in
                      ("name", "uuid", "port", "actual", "data")},
                     ensure_ascii=False))


def cmd_stop(rest):
    p = argparse.ArgumentParser(prog="us stop", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    a = p.parse_args(rest)
    _, data = call("POST", ref_path(a.ref, "/stop"), {})
    print("stopped: %s" % (data.get("name") or a.ref))


def cmd_rm(rest):
    p = argparse.ArgumentParser(prog="us rm", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("--purge", action="store_true",
                   help="also delete the instance's durable directory "
                        "(the default is to keep it)")
    a = p.parse_args(rest)
    _, data = call("DELETE", ref_path(a.ref) +
                   ("?purge=1" if a.purge else ""))
    kept = data.get("data")
    purged = bool(data.get("purged"))
    print("removed: %s (uuid %s)" % (data.get("name") or a.ref,
                                     data.get("uuid") or "?"))
    if purged:
        print("data purged")
        return
    if kept is None:
        return  # the instance never had a durable directory
    if not a.purge:
        if kept:
            print("data kept: %s" % kept)
            print("  `us volume rm %s --yes` deletes it" % kept)
        return
    # A purge that lost to a lock must not look like one that worked.
    blocked = data.get("blocked") or []
    print("data NOT purged: %s is still in use%s"
          % (kept or "the volume",
             (" (" + ", ".join(blocked[:6]) + ")" if blocked else "")))
    if len(blocked) > 6:
        print("  and %d more blocked path(s)" % (len(blocked) - 6))
    print("  stop what holds them, then: us volume rm %s --yes"
          % (kept or "NAME"))
    sys.exit(1)


def cmd_volumes(_):
    _, data = call("GET", "/api/volumes")
    vols = data.get("volumes", [])
    if not vols:
        print("no volumes")
        return
    print("%-40s %-10s %-6s %s" % ("NAME", "BYTES", "PORT", "STATE"))
    for v in vols:
        print("%-40s %-10d %-6s %s" % (
            v["name"], v.get("bytes", 0),
            v.get("port") if v.get("port") is not None else "-",
            "locked" if v.get("locked") else "idle"))


def cmd_logs(rest):
    p = argparse.ArgumentParser(prog="us logs", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("-n", type=int, default=50)
    a = p.parse_args(rest)
    _, data = call("GET", ref_path(a.ref, "/log?tail=%d" % a.n))
    for line in data.get("log", []):
        print(line)


def cmd_exec(rest):
    p = argparse.ArgumentParser(prog="us exec", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("cmd", nargs=argparse.REMAINDER)
    a = p.parse_args(rest)
    if not a.cmd:
        die("a command is required")
    _, data = call("POST", ref_path(a.ref, "/exec"),
                   {"cmd": " ".join(a.cmd)})
    out = data.get("stdout", "")
    err = data.get("stderr", "")
    if out:
        print(out, end="" if out.endswith("\n") else "\n")
    if err:
        print(err, end="" if err.endswith("\n") else "\n", file=sys.stderr)
    sys.exit(data.get("exit", 0))


def cmd_prune(rest):
    p = argparse.ArgumentParser(prog="us prune", add_help=False)
    p.add_argument("--yes", action="store_true",
                   help="delete what is listed (default is a dry run)")
    a = p.parse_args(rest)
    _, data = call("POST", "/api/prune", {"yes": a.yes})
    roots = data.get("roots") or []
    runs = data.get("runs") or []
    vols = data.get("volumes") or []
    if not (roots or runs or vols):
        print("nothing to prune")
        return
    for name in roots:
        print("rootfs  %s" % name)
    for name in runs:
        print("run     %s" % name)
    for name in vols:
        print("volume  %s" % name)
    if not a.yes:
        print("dry run; nothing was deleted. `us prune --yes` removes the"
              " volumes above, which are guest data.")
        return
    failed = data.get("failed") or []
    print("pruned: %d rootfs, %d run, %d volume(s)"
          % (len(roots), len(runs), len(vols) - len(
              [f for f in failed if f.get("kind") == "volume"])))
    if failed:
        print("NOT removed (still in use):")
        for item in failed:
            blocked = item.get("blocked") or []
            print("  %-6s %s%s" % (item.get("kind"), item.get("name"),
                                   (" (" + ", ".join(blocked[:6]) + ")")
                                   if blocked else ""))
        print("  stop what holds them, then run `us prune --yes` again")
        sys.exit(1)


def volume_api(name, suffix=""):
    return "/api/volumes/" + urllib.parse.quote(name, safe="") + suffix


def print_text(data, path):
    if data.get("binary"):
        die("%s is binary; use `us volume get` or the web DATA page" % path)
    text = data.get("text", "")
    if data.get("truncated"):
        print("... (preview truncated; use `us volume get` for the whole file)",
              file=sys.stderr)
    sys.stdout.write(text)
    if text and not text.endswith("\n"):
        sys.stdout.write("\n")


def tail_volume(name, path, offset, lines, follow):
    if not follow:
        query = {"path": path, "follow": 0}
        if offset is not None:
            query["offset"] = offset
        elif lines:
            query["tail"] = lines
        _, data = call("GET", volume_api(
            name, "/tail?" + urllib.parse.urlencode(query)))
        sys.stdout.write(data.get("text") or "")
        return
    cursor, ident, first = offset, None, True
    if follow and cursor is None and lines == 0:
        # tail -n 0 means "only what is appended from now": start at EOF.
        _, st = call("GET", volume_api(
            name, "/stat?" + urllib.parse.urlencode({"path": path})))
        cursor = st.get("size") or 0
    while True:
        params = {"path": path, "follow": 1, "timeout": 20,
                  "limit": 262144}
        if first and offset is None and lines:
            params["tail"] = lines
        elif cursor is not None:
            params["offset"] = cursor
        if ident:
            params["file_id"] = ident
        first = False
        try:
            for event, payload in sse_events(volume_api(
                    name, "/tail?" + urllib.parse.urlencode(params))):
                if event == "gone":
                    print("\nus: %s" % payload.get("reason", "volume is gone"),
                          file=sys.stderr)
                    return
                if event == "reset":
                    print("\nus: log rotated or truncated; following from the"
                          " start", file=sys.stderr)
                text = payload.get("text") or ""
                if text:
                    sys.stdout.write(text)
                    sys.stdout.flush()
                ident = payload.get("file_id") or ident
                cursor = payload.get("next", cursor)
        except KeyboardInterrupt:
            return
        except BrokenPipeError:
            return
        except UsError as e:
            die(str(e))
        if cursor is None:
            cursor = 0


def cmd_volume_rm(rest):
    p = argparse.ArgumentParser(prog="us volume rm", add_help=False)
    p.add_argument("name", help="volume name as shown by `us volumes`")
    p.add_argument("--yes", action="store_true",
                   help="actually delete it (default is a dry run)")
    a = p.parse_args(rest)
    path = volume_api(a.name, "?yes=1" if a.yes else "")
    _, data = call("DELETE", path)
    size = data.get("bytes") or 0
    if data.get("dry_run"):
        print("volume %s: %d bytes" % (a.name, size))
        print("dry run; nothing was deleted. `us volume rm %s --yes` deletes"
              " it, and it is guest data." % a.name)
        return
    if data.get("removed"):
        print("removed volume: %s (%d bytes freed)" % (a.name, size))
        return
    blocked = data.get("blocked") or []
    print("volume NOT removed: %s is still in use%s"
          % (a.name, (" (" + ", ".join(blocked[:6]) + ")") if blocked else ""))
    if len(blocked) > 6:
        print("  and %d more blocked path(s)" % (len(blocked) - 6))
    print("  stop what holds them, then run it again")
    sys.exit(1)


def cmd_volume_ls(rest):
    p = argparse.ArgumentParser(prog="us volume ls", add_help=False)
    p.add_argument("name", help="volume name as shown by `us volumes`")
    p.add_argument("path", nargs="?", default="")
    a = p.parse_args(rest)
    _, data = call("GET", volume_api(
        a.name, "/fs?" + urllib.parse.urlencode({"path": a.path})))
    entries = data.get("entries") or []
    for e in entries:
        print("%-4s %10d  %s" % (e.get("type"), e.get("size") or 0,
                                e.get("path")))


def cmd_volume_cat(rest):
    p = argparse.ArgumentParser(prog="us volume cat", add_help=False)
    p.add_argument("name")
    p.add_argument("path", nargs="?", default="run.sh")
    a = p.parse_args(rest)
    _, data = call("GET", volume_api(
        a.name, "/fs/file?" + urllib.parse.urlencode({"path": a.path})))
    print_text(data, a.path)


def cmd_volume_stat(rest):
    p = argparse.ArgumentParser(prog="us volume stat", add_help=False)
    p.add_argument("name")
    p.add_argument("path", nargs="?", default="")
    a = p.parse_args(rest)
    _, data = call("GET", volume_api(
        a.name, "/stat?" + urllib.parse.urlencode({"path": a.path})))
    print(json.dumps(data, ensure_ascii=False))


def cmd_volume_tail(rest):
    p = argparse.ArgumentParser(prog="us volume tail", add_help=False)
    p.add_argument("name", help="volume name as shown by `us volumes`")
    p.add_argument("path", nargs="?", default="run.log")
    p.add_argument("-n", type=int, default=200,
                   help="last N lines before following (default 200)")
    p.add_argument("--offset", type=int, default=None,
                   help="start at this byte offset instead of the tail")
    p.add_argument("-f", "--follow", action="store_true",
                   help="keep reading as the file grows (Ctrl+C to stop)")
    a = p.parse_args(rest)
    tail_volume(a.name, a.path, a.offset, a.n, a.follow)


def cmd_volume_get(rest):
    p = argparse.ArgumentParser(prog="us volume get", add_help=False)
    p.add_argument("name")
    p.add_argument("path")
    p.add_argument("-o", "--output", metavar="FILE",
                   help="write here instead of stdout")
    a = p.parse_args(rest)
    try:
        blob = call_raw(volume_api(
            a.name, "/fs/raw?" + urllib.parse.urlencode({"path": a.path})))
    except UsError as e:
        die(str(e))
    if a.output:
        with open(a.output, "wb") as f:
            f.write(blob)
        print("wrote %s (%d bytes)" % (a.output, len(blob)))
    else:
        sys.stdout.buffer.write(blob)


def pack_dir(local):
    """tar.gz a directory for PUT /fs/archive; member names are relative to
    local with forward slashes, matching what the daemon extracts."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for root, dirs, files in os.walk(local):
            dirs.sort()
            for name in sorted(files):
                full = os.path.join(root, name)
                if not os.path.isfile(full) or os.path.islink(full):
                    continue
                arc = os.path.relpath(full, local).replace(os.sep, "/")
                tf.add(full, arcname=arc, recursive=False)
    return buf.getvalue()


def cmd_volume_put(rest):
    p = argparse.ArgumentParser(prog="us volume put", add_help=False)
    p.add_argument("name", help="volume name as shown by `us volumes`")
    p.add_argument("local", help="host file or directory to upload")
    p.add_argument("remote", nargs="?",
                   help="path inside the volume (default: the file's name)")
    p.add_argument("-r", "--recursive", action="store_true",
                   help="pack a directory as tar.gz and upload it in one request")
    a = p.parse_args(rest)
    remote = a.remote or os.path.basename(os.path.normpath(a.local))
    if os.path.isdir(a.local):
        if not a.recursive:
            die("%s is a directory; pass -r to upload it as an archive" % a.local)
        blob = pack_dir(a.local)
        suffix = "/fs/archive?" + urllib.parse.urlencode({"path": remote})
    else:
        try:
            with open(a.local, "rb") as f:
                blob = f.read()
        except OSError as e:
            die("cannot read %s: %s" % (a.local, e))
        suffix = "/fs/file?" + urllib.parse.urlencode({"path": remote})
    try:
        _, data = put_raw(volume_api(a.name, suffix), blob)
    except UsError as e:
        die(str(e))
    if os.path.isdir(a.local):
        print("wrote %s -> %s (%d files, %d bytes)"
              % (a.local, remote, data.get("files", 0), data.get("bytes", 0)))
    else:
        print("wrote %s -> %s (%d bytes)"
              % (a.local, remote, data.get("size", len(blob))))


def cmd_volume_delete(rest):
    p = argparse.ArgumentParser(prog="us volume delete", add_help=False)
    p.add_argument("name", help="volume name as shown by `us volumes`")
    p.add_argument("path", help="file (or empty directory) inside the volume")
    a = p.parse_args(rest)
    _, data = call("DELETE", volume_api(
        a.name, "/fs/file?" + urllib.parse.urlencode({"path": a.path})))
    print("deleted %s" % data.get("path", a.path))


VOLUME_COMMANDS = {"rm": cmd_volume_rm, "ls": cmd_volume_ls,
                   "cat": cmd_volume_cat, "stat": cmd_volume_stat,
                   "tail": cmd_volume_tail, "get": cmd_volume_get,
                   "put": cmd_volume_put, "delete": cmd_volume_delete}


def cmd_volume(rest):
    if not rest or rest[0] in ("-h", "--help"):
        print("usage: us volume ls|cat|stat|tail|get|put|delete|rm ...")
        return
    action, args = rest[0], rest[1:]
    fn = VOLUME_COMMANDS.get(action)
    if not fn:
        die("unknown volume action '%s' (try: %s)"
            % (action, ", ".join(sorted(VOLUME_COMMANDS))))
    fn(args)


def cmd_tail(rest):
    """Instance-shaped convenience: resolve the row to its volume name."""
    p = argparse.ArgumentParser(prog="us tail", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("path", nargs="?", default="run.log")
    p.add_argument("-n", type=int, default=200)
    p.add_argument("--offset", type=int, default=None)
    p.add_argument("-f", "--follow", action="store_true")
    a = p.parse_args(rest)
    _, info = call("GET", ref_path(a.ref, "/inspect?fields=data"))
    name = info.get("data")
    if not name:
        die("instance %s has no data volume; nothing to tail" % a.ref)
    tail_volume(name, a.path, a.offset, a.n, a.follow)


def cmd_health(_):
    _, data = call("GET", "/api/health")
    print("daemon  : %s" % data.get("version"))
    print("release : %s" % data.get("release"))
    cores = data.get("cores", {})
    print("cores   : %s" % (", ".join(
        "%s(pid %s, %s)" % (p, v.get("pid", "?"),
                            "alive" if v.get("alive") else "dead")
        for p, v in sorted(cores.items(), key=lambda kv: int(kv[0]))) or "none"))


def cmd_cat(rest):
    p = argparse.ArgumentParser(prog="us cat", add_help=False)
    p.add_argument("ref", help="instance name or uuid")
    p.add_argument("path", nargs="?", default="run.sh",
                   help="path inside /persist (default: run.sh)")
    a = p.parse_args(rest)
    query = urllib.parse.urlencode({"path": a.path})
    _, data = call("GET", ref_path(a.ref, "/fs/file?" + query))
    if data.get("binary"):
        die("%s is binary; use the web DATA page to download it" % a.path)
    text = data.get("text", "")
    if data.get("truncated"):
        print("... (preview truncated)", file=sys.stderr)
    sys.stdout.write(text)
    if text and not text.endswith("\n"):
        sys.stdout.write("\n")


def cmd_doctor(_):
    """Report problems and their next step; never print the token itself."""
    url = (OPTS["url"] or os.environ.get("US_URL") or DEFAULT_URL).rstrip("/")
    print("daemon  : %s" % url)
    token = token_value()
    explicit = bool(OPTS["token"] or os.environ.get("US_TOKEN") or
                    os.environ.get("SUPERVISOR_TOKEN"))
    if token:
        if explicit:
            source = "显式指定"
        else:
            source = token_source_label(default_token_file())
        print("token   : 已提供（%s）；值不显示" % source)
    else:
        print("token   : 缺失 -> 用 --token、--token-file 或 US_TOKEN")
    try:
        _, data = try_call("GET", "/api/doctor")
    except UsError as e:
        print("检查    : FAIL daemon 不可达 -> %s" % e)
        print("修法    : 先启动 daemon，例如 "
              "python tools/supervisor/supervisor.py --bind 127.0.0.1:7911")
        sys.exit(1)
    labels = {"ok": "OK", "warn": "注意", "fail": "失败"}
    bad = False
    for c in data.get("checks", []):
        status = c.get("status", "?")
        bad = bad or status == "fail"
        print("%-9s %-4s %s" % (c.get("id", "?"),
                                labels.get(status, status), c.get("title", "")))
        if c.get("detail"):
            print("          %s" % c["detail"])
        if c.get("hint"):
            print("          -> %s" % c["hint"])
    summary = data.get("summary") or {}
    print("summary : %d instance(s), %d volume(s), %.1f MiB"
          % (summary.get("instances", 0), summary.get("volumes", 0),
             (summary.get("bytes", 0) or 0) / 1048576.0))
    if bad or not data.get("ok", True):
        print("doctor  : 存在问题；按上面的修法处理后再跑 us doctor")
        sys.exit(1)
    print("doctor  : OK")


COMMANDS = {
    "list": cmd_list,
    "start": cmd_start,
    "inspect": cmd_inspect,
    "rename": cmd_rename,
    "restart": cmd_restart,
    "stop": cmd_stop,
    "rm": cmd_rm,
    "logs": cmd_logs,
    "cat": cmd_cat,
    "tail": cmd_tail,
    "exec": cmd_exec,
    "volumes": cmd_volumes,
    "volume": cmd_volume,
    "prune": cmd_prune,
    "health": cmd_health,
    "doctor": cmd_doctor,
}


def main():
    rest = parse_globals(sys.argv[1:])
    if not rest or rest[0] in ("-h", "--help"):
        print(__doc__.strip())
        sys.exit(0 if rest else 2)
    cmd = rest[0]
    if cmd not in COMMANDS:
        die("unknown command '%s' (try: %s)" % (cmd, ", ".join(COMMANDS)))
    COMMANDS[cmd](rest[1:])


if __name__ == "__main__":
    main()
