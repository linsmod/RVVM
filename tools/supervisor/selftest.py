#!/usr/bin/env python3
"""supervisor selftest - identity, isolation, path safety and the guest gate.

Runs a throwaway daemon against a *test* release tree (never the tree a user's
daemon is serving). The default suite stays under 10 s: identity/auth, inspect,
name rules, volume browser and lifecycle. `--full` adds the exhaustive guest
checks (two cores, one ssh session, ~13 s).

Usage:
    python tools/supervisor/selftest.py --release <test release tree>
    python tools/supervisor/selftest.py --release <tree> --full
"""

import argparse
import concurrent.futures
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
SUPERVISOR = os.path.join(HERE, "supervisor.py")
US = os.path.join(HERE, "us.py")
KEY_REL = os.path.join("supervisor", "id_ed25519")
TOKEN_REL = os.path.join("supervisor", "token")
KNOWN_HOSTS = "NUL" if os.name == "nt" else "/dev/null"


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    return 0 if ok else 1


def part(text, tag):
    """One section of the batched ssh transcript, delimited by @@TAG@@."""
    marker = "@@%s@@" % tag
    return text.split(marker, 1)[1].split("@@", 1)[0] if marker in text else ""


def mark(label, started):
    print("time %-16s %.1fs" % (label, time.time() - started))


def api(token, method, path, body=None, port=7912, timeout=120):
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path),
                                 method=method)
    if token:
        req.add_header("Authorization", "Bearer " + token)
    data = None
    if body is not None:
        data = json.dumps(body).encode("utf-8")
        req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, data, timeout=timeout) as r:
            raw = r.read()
            return r.status, (json.loads(raw) if raw else {})
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, (json.loads(raw) if raw else {})
        except ValueError:
            return e.code, {}


def wait_up(port, proc, timeout=15):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            code, _ = api("", "GET", "/api/health", port=port, timeout=2)
            if code in (200, 401):
                return True
        except (urllib.error.URLError, OSError):
            pass
        time.sleep(0.1)
    return False


def ssh_command(key, port, command):
    return ["ssh", "-i", key, "-p", str(port),
            "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=" + KNOWN_HOSTS,
            "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=10",
            "root@127.0.0.1", command]


def run_ssh(key, port, command, timeout=60):
    return subprocess.run(ssh_command(key, port, command),
                          capture_output=True, text=True, timeout=timeout)


def no_host_paths(obj):
    text = json.dumps(obj)
    bad = re.search(r"[A-Za-z]:[\\/]", text) or "github_repos" in text or \
        "linswin" in text
    return not bad


def check_volume_browser(token, daemon_port, ref, dname, fails):
    """Read-only /fs checks, shared by the fast and full suites."""
    code, vols = api(token, "GET", "/api/volumes", port=daemon_port)
    vol = {v["name"]: v for v in (vols.get("volumes") or [])}.get(dname)
    fails += check(code == 200 and vol is not None and vol.get("locked"),
                   "volumes lists %s as locked" % dname)
    code, fs = api(token, "GET", "/api/instances/%s/fs" % ref,
                   port=daemon_port)
    fails += check(code == 200 and any(
        e.get("name") == "probe" for e in fs.get("entries", [])),
        "volume browser lists probe (got %s %s)" % (code, fs))
    code, file_data = api(token, "GET",
                          "/api/instances/%s/fs/file?path=probe" % ref,
                          port=daemon_port)
    fails += check(code == 200 and "hello" in file_data.get("text", ""),
                   "volume browser reads probe (got %s %s)" % (code, file_data))
    for bad_path in ("../", "/etc/passwd", "C:/Windows", "a/../../b"):
        code, _ = api(token, "GET", "/api/instances/%s/fs?path=%s"
                      % (ref, urllib.parse.quote(bad_path, safe="")),
                      port=daemon_port)
        fails += check(code == 400,
                       "volume browser rejects %r with 400 (got %s)"
                       % (bad_path, code))
    fails += check(no_host_paths(fs) and no_host_paths(file_data),
                   "volume browser returns no host paths")

    # The volume is addressable on its own, not just through the row above.
    code, vfs = api(token, "GET", "/api/volumes/%s/fs" % dname,
                    port=daemon_port)
    fails += check(code == 200 and any(
        e.get("name") == "probe" for e in vfs.get("entries", [])),
        "volume-scoped fs lists probe (got %s %s)" % (code, vfs))
    code, vfile = api(token, "GET",
                      "/api/volumes/%s/fs/file?path=probe" % dname,
                      port=daemon_port)
    fails += check(code == 200 and "hello" in vfile.get("text", ""),
                   "volume-scoped fs reads probe (got %s %s)"
                   % (code, vfile))
    code, stat = api(token, "GET",
                     "/api/volumes/%s/stat?path=probe" % dname,
                     port=daemon_port)
    fails += check(code == 200 and stat.get("size") == 5 and
                   stat.get("file_id"),
                   "volume stat reports size/file_id (got %s %s)"
                   % (code, stat))
    code, chunk = api(token, "GET",
                      "/api/volumes/%s/fs/file?path=probe&offset=1&limit=3"
                      % dname, port=daemon_port)
    fails += check(code == 200 and chunk.get("text") == "ell" and
                   chunk.get("next") == 4 and not chunk.get("reset"),
                   "volume cursor read is offset-based (got %s %s)"
                   % (code, chunk))
    code, tl = api(token, "GET",
                   "/api/instances/%s/tail?path=probe&follow=0&tail=5"
                   % ref, port=daemon_port)
    fails += check(code == 200 and "hello" in tl.get("text", ""),
                   "instance tail reads through the volume (got %s %s)"
                   % (code, tl))
    cli = subprocess.run(
        [sys.executable, os.path.join(HERE, "us.py"),
         "--url", "http://127.0.0.1:%d" % daemon_port, "--token", token,
         "tail", ref, "probe", "-n", "2"],
        capture_output=True, text=True)
    fails += check(cli.returncode == 0 and "hello" in cli.stdout,
                   "us tail <ref> prints the file (%r)" % cli.stdout.strip())
    code, _ = api(token, "GET",
                  "/api/volumes/%s/fs?path=%s"
                  % (dname, urllib.parse.quote("../x", safe="")),
                  port=daemon_port)
    fails += check(code == 400,
                   "volume-scoped fs rejects ../x with 400 (got %s)" % code)
    fails += check(no_host_paths(vfs) and no_host_paths(vfile) and
                   no_host_paths(stat),
                   "volume-scoped responses carry no host paths")

    # The write half: PUT ships raw bytes, the same read API sees them back.
    # Clients deploy into volumes without ever learning a host path.
    put_url = ("http://127.0.0.1:%d/api/volumes/%s/fs/file?%s"
               % (daemon_port, dname,
                  urllib.parse.urlencode({"path": "probe-put"})))
    put_req = urllib.request.Request(put_url, data=b"put-bytes",
                                     method="PUT")
    put_req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(put_req, timeout=30) as r:
            json.loads(r.read() or b"{}")
        code, back = api(token, "GET",
                         "/api/volumes/%s/fs/file?path=probe-put" % dname,
                         port=daemon_port)
        fails += check(code == 200 and back.get("text") == "put-bytes",
                       "volume PUT writes and reads back (got %s %s)"
                       % (code, back))
    except urllib.error.HTTPError as e:
        fails += check(False, "volume PUT accepted (got %s)" % e.code)
    bad_put = urllib.request.Request(
        "http://127.0.0.1:%d/api/volumes/%s/fs/file?%s"
        % (daemon_port, dname,
           urllib.parse.urlencode({"path": "../escape"})),
        data=b"x", method="PUT")
    bad_put.add_header("Authorization", "Bearer " + token)
    try:
        urllib.request.urlopen(bad_put, timeout=30)
        fails += check(False, "volume PUT rejects ../escape")
    except urllib.error.HTTPError as e:
        fails += check(e.code == 400,
                       "volume PUT rejects ../escape with 400 (got %s)"
                       % e.code)

    # Batch write: one archive request deploys a whole tree under ?path=.
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for arc, data in (("pkg/a.txt", b"alpha"),
                          ("pkg/sub/b.bin", b"\x00\x01\x02")):
            info = tarfile.TarInfo(arc)
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
    arc_req = urllib.request.Request(
        "http://127.0.0.1:%d/api/volumes/%s/fs/archive?%s"
        % (daemon_port, dname,
           urllib.parse.urlencode({"path": "deploy"})),
        data=buf.getvalue(), method="PUT")
    arc_req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(arc_req, timeout=30) as r:
            arc_data = json.loads(r.read() or b"{}")
        code, afile = api(token, "GET",
                          "/api/volumes/%s/fs/file?path=deploy/pkg/a.txt"
                          % dname, port=daemon_port)
        fails += check(code == 200 and arc_data.get("files") == 2 and
                       afile.get("text") == "alpha",
                       "volume archive PUT unpacks a tree (got %s %s %s)"
                       % (code, arc_data, afile))
    except urllib.error.HTTPError as e:
        fails += check(False, "volume archive PUT accepted (got %s)" % e.code)

    # Member names are all validated before the first write: an archive whose
    # second member escapes must leave nothing behind, not even the first.
    evil = io.BytesIO()
    with tarfile.open(fileobj=evil, mode="w:gz") as tf:
        for arc, data in (("ok.txt", b"fine"), ("../evil.txt", b"evil")):
            info = tarfile.TarInfo(arc)
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
    evil_req = urllib.request.Request(
        "http://127.0.0.1:%d/api/volumes/%s/fs/archive?%s"
        % (daemon_port, dname,
           urllib.parse.urlencode({"path": "deploy2"})),
        data=evil.getvalue(), method="PUT")
    evil_req.add_header("Authorization", "Bearer " + token)
    try:
        urllib.request.urlopen(evil_req, timeout=30)
        fails += check(False, "volume archive rejects a ../ member")
    except urllib.error.HTTPError as e:
        code, esc = api(token, "GET",
                        "/api/volumes/%s/fs/file?path=deploy2/ok.txt" % dname,
                        port=daemon_port)
        fails += check(e.code == 400 and code == 404,
                       "volume archive rejects ../ member whole "
                       "(got %s, ok.txt %s)" % (e.code, code))

    # File-level delete: deploy cleanup without touching the whole volume.
    code, _ = api(token, "DELETE",
                  "/api/volumes/%s/fs/file?path=probe-put" % dname,
                  port=daemon_port)
    fails += check(code == 200,
                   "volume file DELETE removes probe-put (got %s)" % code)
    code, _ = api(token, "GET",
                  "/api/volumes/%s/fs/file?path=probe-put" % dname,
                  port=daemon_port)
    fails += check(code == 404,
                   "deleted file reads back 404 (got %s)" % code)
    code, _ = api(token, "DELETE",
                  "/api/volumes/%s/fs/file?path=" % dname,
                  port=daemon_port)
    fails += check(code == 400,
                   "volume file DELETE refuses the volume root (got %s)"
                   % code)

    # The CLI half: `us volume put -r` packs a directory, `volume delete`
    # removes one file - no host paths cross the wire either way.
    cli_dir = tempfile.mkdtemp(prefix="us-put-")
    try:
        with open(os.path.join(cli_dir, "tool.bin"), "wb") as f:
            f.write(b"cli-archive")
        cli = subprocess.run(
            [sys.executable, os.path.join(HERE, "us.py"),
             "--url", "http://127.0.0.1:%d" % daemon_port, "--token", token,
             "volume", "put", dname, cli_dir, "cli-out", "-r"],
            capture_output=True, text=True)
        code, cfile = api(token, "GET",
                          "/api/volumes/%s/fs/file?path=cli-out/tool.bin"
                          % dname, port=daemon_port)
        fails += check(cli.returncode == 0 and code == 200 and
                       cfile.get("text") == "cli-archive",
                       "us volume put -r ships a directory (rc=%s got %s %s)"
                       % (cli.returncode, code, cfile))
        cli = subprocess.run(
            [sys.executable, os.path.join(HERE, "us.py"),
             "--url", "http://127.0.0.1:%d" % daemon_port, "--token", token,
             "volume", "delete", dname, "cli-out/tool.bin"],
            capture_output=True, text=True)
        fails += check(cli.returncode == 0,
                       "us volume delete removes a file (rc=%s %r)"
                       % (cli.returncode, cli.stdout.strip()))
    finally:
        shutil.rmtree(cli_dir, ignore_errors=True)


def read_sse(token, daemon_port, path, want, timeout=10):
    """Collect SSE events until want(events), the server closes, or timeout."""
    req = urllib.request.Request(
        "http://127.0.0.1:%d%s" % (daemon_port, path))
    req.add_header("Authorization", "Bearer " + token)
    req.add_header("Accept", "text/event-stream")
    events = []
    event, data = None, []
    with urllib.request.urlopen(req, timeout=timeout + 5) as r:
        for raw in r:
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            if line:
                field, _, value = line.partition(":")
                if value.startswith(" "):
                    value = value[1:]
                if field == "event":
                    event = value
                elif field == "data":
                    data.append(value)
                continue
            if event and data:
                events.append((event, json.loads("\n".join(data))))
                if want(events):
                    return events
            event, data = None, []
    return events


def _append_after(path, text, delay):
    time.sleep(delay)
    with open(path, "a", encoding="ascii", newline="\n") as f:
        f.write(text)


def _delete_volume_after(token, daemon_port, path, delay):
    time.sleep(delay)
    try:
        api(token, "DELETE", path + "?yes=1", port=daemon_port)
    except (urllib.error.URLError, OSError):
        pass


def unit_checks(release, fails):
    """Diagnostics that need no daemon and no guest.

    A core that leaves before it registers must be reported as 'dead' together
    with its exit code: that number is what tells a host-side termination apart
    from a guest failure (see core_exit_hint)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("rvvm_supervisor", SUPERVISOR)
    sup = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sup)

    probe = sup.Supervisor.__new__(sup.Supervisor)
    probe.release = release
    probe.grace = 25
    probe.ready_present = lambda port: False

    proc = subprocess.Popen([sys.executable, "-c", "import sys; sys.exit(7)"])
    started = time.time()
    outcome, pid, rc = probe.wait_ready(1, started, proc)
    proc.wait(timeout=5)
    fails += check(outcome == "dead" and rc == 7 and pid is None,
                   "an early exit is 'dead' with its exit code (got %s/%s/%s)"
                   % (outcome, pid, rc))
    fails += check(time.time() - started < 5,
                   "the dead verdict is immediate, not the 25s grace")
    hint = sup.core_exit_hint(7)
    fails += check("7" in hint and "logs" in hint,
                   "the hint names the exit code and the log (%r)" % hint)
    if os.name == "nt":
        fails += check("ACCESS_DENIED" in sup.core_exit_hint(5),
                       "exit code 5 is reported as a host-side denial")
    return fails


def main():
    t0 = time.time()
    ap = argparse.ArgumentParser(description="supervisor selftest")
    ap.add_argument("--release", required=True,
                    help="test release tree (rvvm_ash + bundle/), not a user's")
    ap.add_argument("--daemon-port", type=int, default=7912)
    ap.add_argument("--full", action="store_true",
                    help="also run the exhaustive guest checks (~13s)")
    ap.add_argument("--token", default=None,
                    help="explicit token; otherwise read the generated file")
    ap.add_argument("--probe", action="store_true",
                    help="accepted so a test run is marked as one; the suite "
                         "already uses its own temp DB, data root and port, so "
                         "this changes nothing")
    args = ap.parse_args()

    release = os.path.abspath(args.release)
    exe = os.path.join(release, "rvvm_ash_x86_64.exe")
    if not os.path.isfile(exe):
        exe = os.path.join(release, "rvvm_ash")
    bundle = os.path.join(release, "bundle")
    if not os.path.isfile(exe) or not os.path.isdir(bundle):
        print("FAIL release %s is not a test tree with rvvm_ash + bundle/"
              % release)
        return 2

    tmp = tempfile.mkdtemp(prefix="rvvm-sup-selftest-")
    db = os.path.join(tmp, "sup.db")
    data_root = os.path.join(tmp, "data")
    out = os.path.join(tmp, "daemon.out")
    err = os.path.join(tmp, "daemon.err")
    hostdir = os.path.join(tmp, "hostdir")
    os.makedirs(hostdir)
    with open(os.path.join(hostdir, "marker.txt"), "w", encoding="ascii") as f:
        f.write("HOSTFS-MARKER")

    fails = 0
    fails = unit_checks(release, fails)
    mark("unit checks", t0)
    proc = None
    items = []
    try:
        logf = open(out, "wb")
        errf = open(err, "wb")
        proc = subprocess.Popen(
            [sys.executable, SUPERVISOR, "--release", release, "--db", db,
             "--bind", "127.0.0.1:%d" % args.daemon_port,
             "--data-root", data_root],
            cwd=HERE, stdout=logf, stderr=errf)
        if not wait_up(args.daemon_port, proc):
            print("FAIL daemon did not answer")
            return 1
        mark("daemon up", t0)

        code, _ = api("", "GET", "/api/health", port=args.daemon_port)
        fails += check(code == 401, "health without token is 401 (got %s)" % code)
        code, _ = api("", "GET", "/api/doctor", port=args.daemon_port)
        fails += check(code == 401, "doctor without token is 401 (got %s)" % code)

        token = args.token
        if not token:
            try:
                with open(os.path.join(data_root, TOKEN_REL), "r",
                          encoding="utf-8") as f:
                    token = f.read().strip()
            except OSError:
                token = ""
        fails += check(bool(token), "daemon has a token")
        if not token:
            return 1

        # The CLI must find this token from the data root on its own: that is
        # the bug where a published release tree changed which token `us`
        # picked and the customer's flow died with 401.
        env = os.environ.copy()
        for key in ("US_TOKEN", "SUPERVISOR_TOKEN", "US_TOKEN_FILE"):
            env.pop(key, None)
        cli = subprocess.run(
            [sys.executable, US, "--url", "http://127.0.0.1:%d" % args.daemon_port,
             "--data-root", data_root, "doctor"],
            cwd=HERE, env=env, capture_output=True, text=True, timeout=30)
        fails += check(cli.returncode == 0 and "doctor  : OK" in cli.stdout,
                       "us discovers the data-root token without --token "
                       "(rc=%s, %s)" % (cli.returncode, cli.stderr.strip()[:160]))

        for asset in ("/app.js", "/style.css"):
            try:
                with urllib.request.urlopen(
                        "http://127.0.0.1:%d%s" % (args.daemon_port, asset),
                        timeout=10) as r:
                    code, body = r.status, r.read()
            except urllib.error.HTTPError as e:
                code, body = e.code, b""
            fails += check(code == 200 and bool(body),
                           "%s is served (got %s)" % (asset, code))

        for bad_body in ({}, {"name": "bad name"}, {"name": "-leading"},
                         {"name": "7910"}, {"name": "ok", "port": 7910}):
            code, body = api(token, "POST", "/api/instances", bad_body,
                             port=args.daemon_port)
            fails += check(code == 400,
                           "create rejects %r with 400 (got %s)"
                           % (bad_body, code))
            if bad_body == {}:
                fails += check(body.get("code") == "invalid_name" and
                               bool(body.get("hint")),
                               "missing name has code/hint (got %s)" % body)
        cli = subprocess.run([sys.executable, os.path.join(HERE, "us.py"),
                              "start"], capture_output=True, text=True)
        fails += check(cli.returncode != 0,
                       "us start without a name fails (got %d)" % cli.returncode)

        code, health = api(token, "GET", "/api/health", port=args.daemon_port)
        fails += check(code == 200, "health with token is 200 (got %s)" % code)
        fails += check(no_host_paths(health), "health has no host paths")
        fails += check("endpoint" not in json.dumps(health),
                       "health has no registry endpoint")

        code, doc = api(token, "GET", "/api/doctor", port=args.daemon_port)
        fails += check(code == 200 and doc.get("ok") and
                       {c.get("id") for c in doc.get("checks", [])} ==
                       {"release", "data", "instances"},
                       "doctor reports release/data/instances (got %s %s)"
                       % (code, doc))
        fails += check(no_host_paths(doc), "doctor has no host paths")
        cli = subprocess.run([sys.executable, os.path.join(HERE, "us.py"),
                              "--url", "http://127.0.0.1:%d" % args.daemon_port,
                              "--token", token, "doctor"],
                             capture_output=True, text=True)
        fails += check(cli.returncode == 0 and "doctor  : OK" in cli.stdout,
                       "us doctor reports OK (rc=%d, stderr=%s)"
                       % (cli.returncode, cli.stderr.strip()))
        fails += check("release" in cli.stdout and "token" in cli.stdout,
                       "us doctor lists release/token checks")

        labels = ("selftest", "selftest-2") if args.full else ("selftest",)
        with concurrent.futures.ThreadPoolExecutor(max_workers=len(labels)) as pool:
            results = list(pool.map(
                lambda name: api(token, "POST", "/api/instances",
                                 {"name": name, "data": name},
                                 port=args.daemon_port), labels))
        for label, (code, body) in zip(labels, results):
            ok = code == 200 and body.get("actual") == "running" and \
                bool(body.get("uuid")) and body.get("name") == label and \
                "pid" not in body
            fails += check(ok, "instance %s starts with uuid, no pid (got %s %s)"
                           % (label, code, body))
            if ok:
                items.append(body)
        if len(items) != len(labels):
            for item in items:
                api(token, "DELETE", "/api/instances/%s" % item["uuid"],
                    port=args.daemon_port)
            with open(err, "r", encoding="utf-8", errors="replace") as f:
                print(f.read()[-4000:])
            return 1
        mark("instances up", t0)

        code, dup = api(token, "POST", "/api/instances",
                        {"name": labels[0]}, port=args.daemon_port)
        fails += check(code == 409 and dup.get("code") == "name_taken" and
                       bool(dup.get("hint")),
                       "duplicate name has code/hint (got %s %s)" % (code, dup))

        ref1 = items[0]["uuid"]
        ref2 = items[1]["uuid"] if len(items) > 1 else None
        code, live = api(token, "POST", "/api/instances/%s/start" % ref1, {},
                         port=args.daemon_port)
        fails += check(code == 409 and live.get("code") == "already_running",
                       "restarting a live instance is 409 (got %s %s)"
                       % (code, live))
        p1 = items[0]["port"]
        p2 = items[1]["port"] if len(items) > 1 else p1
        try:
            code, listing = api(token, "GET", "/api/instances",
                                port=args.daemon_port)
            fails += check(code == 200,
                           "instances with token is 200 (got %s)" % code)
            fails += check(no_host_paths(listing), "instances has no host paths")
            insts = {i.get("uuid"): i
                     for i in (listing.get("instances") or [])}

            def rootfs_of(ref):
                code, field = api(
                    token, "GET",
                    "/api/instances/%s/inspect?fields=rootfs" % ref,
                    port=args.daemon_port)
                return field.get("rootfs", "") if code == 200 else ""

            for ref in [r for r in (ref1, ref2) if r]:
                inst = insts.get(ref, {})
                fails += check(
                    "endpoint" not in json.dumps(inst.get("registry", {})),
                    "registry %s has no endpoint" % ref[:8])
                fails += check(
                    not any(sep in str(inst.get("rootfs", ""))
                            for sep in ("/", "\\")),
                    "rootfs %s is a basename" % ref[:8])
                fails += check(inst.get("stage") == "done",
                               "instance %s stage is done (got %s)"
                               % (ref[:8], inst.get("stage")))

            code, st = api(token, "GET", "/api/instances/%s/inspect?fields=stage"
                           % ref1, port=args.daemon_port)
            fails += check(code == 200 and st.get("stage") == "done",
                           "inspect exposes stage (got %s %s)" % (code, st))

            dname = insts.get(ref1, {}).get("data") or ""
            rootfs_name = rootfs_of(ref1)
            fails += check(bool(dname) and not any(
                sep in dname for sep in ("/", "\\")),
                "data is a name, not a host path (%s)" % dname)
            fails += check(dname.startswith("selftest-") and
                           len(dname) > len("selftest-"),
                           "data directory is label-uuid (%s)" % dname)

            code, full = api(token, "GET", "/api/instances/%s/inspect" % ref1,
                             port=args.daemon_port)
            fails += check(code == 200 and full.get("uuid") == ref1 and
                           full.get("name") == "selftest" and
                           "port" in full and "actual" in full and
                           not any(k in full for k in ("pid", "rootfs", "registry")),
                           "inspect default hides ephemeral diagnostics "
                           "(got %s %s)" % (code, full))
            code, diag = api(
                token, "GET",
                "/api/instances/%s/inspect?fields=pid,rootfs" % ref1,
                port=args.daemon_port)
            fails += check(code == 200 and "pid" in diag and
                           bool(diag.get("rootfs")),
                           "inspect exposes pid/rootfs only when asked "
                           "(got %s %s)" % (code, diag))
            code, subset = api(
                token, "GET",
                "/api/instances/%s/inspect?fields=uuid,name" % ref1,
                port=args.daemon_port)
            fails += check(code == 200 and set(subset) == {"uuid", "name"},
                           "inspect returns only requested fields (%s %s)"
                           % (code, subset))
            code, _ = api(token, "GET",
                          "/api/instances/%d/inspect" % p1,
                          port=args.daemon_port)
            fails += check(code == 400, "a port is not a reference (got %s)" % code)
            env = dict(os.environ,
                       US_URL="http://127.0.0.1:%d" % args.daemon_port,
                       US_TOKEN=token)
            cli = subprocess.run(
                [sys.executable, os.path.join(HERE, "us.py"), "inspect",
                 ref1, "uuid", "name"],
                capture_output=True, text=True, env=env)
            try:
                shown = json.loads(cli.stdout)
            except ValueError:
                shown = {}
            fails += check(cli.returncode == 0 and set(shown) == {"uuid", "name"}
                           and shown.get("uuid") == ref1,
                           "us inspect returns only requested fields (%r)"
                           % cli.stdout.strip())
            cli = subprocess.run(
                [sys.executable, os.path.join(HERE, "us.py"), "restart",
                 "no-such-instance"], capture_output=True, text=True, env=env)
            fails += check(cli.returncode != 0 and "404" in cli.stderr,
                           "us restart addresses instances by ref (%r)"
                           % cli.stderr.strip())

            if ref2:
                code, renamed = api(token, "PATCH",
                                    "/api/instances/%s" % ref2,
                                    {"name": "renamed-selftest"},
                                    port=args.daemon_port)
                fails += check(code == 200 and
                               renamed.get("name") == "renamed-selftest",
                               "rename changes the name (got %s %s)"
                               % (code, renamed))
                code, listing = api(token, "GET", "/api/instances",
                                    port=args.daemon_port)
                names = {i.get("label") for i in listing.get("instances", [])}
                fails += check("renamed-selftest" in names,
                               "renamed instance is listed by its new name")
                code, _ = api(token, "PATCH", "/api/instances/%s" % ref1,
                              {"name": "renamed-selftest"},
                              port=args.daemon_port)
                fails += check(code == 409,
                               "rename rejects a duplicate name (got %s)" % code)
            code, _ = api(token, "PATCH", "/api/instances/%s" % ref1,
                          {"name": "bad name"}, port=args.daemon_port)
            fails += check(code == 400, "rename rejects an invalid name (got %s)" % code)

            if args.full:
                command = "".join([
                    "echo @@READY@@; "
                    "test -f /run/vpsessiond/%d.ready; echo OWN=$?; " % p1,
                    "test -f /run/vpsessiond/%d.ready; echo OTHER=$?; " % p2,
                    "test -f /run/vpsessiond/auth.pub; echo AUTH=$?; ",
                    "echo @@PERSIST@@; mount | grep ' on /persist '; ",
                    "echo hello > /persist/probe; cat /persist/probe; ",
                    "echo @@MODES@@; chmod 700 /etc/hostname; ",
                    "touch /run/vpsessiond/selftest-hostfs; ",
                    "chmod 600 /run/vpsessiond/selftest-hostfs; ",
                    "test ! -e /rootfs.modes; echo NOMODES=$?; ",
                    "test ! -e /.ash.lock; echo NOLOCK=$?; ",
                    "echo @@HOSTFS@@; mkdir -p /hostdir; ",
                    "mount -t hostfs '%s' /hostdir; echo RC=$?; "
                    % hostdir.replace("\\", "/"),
                    "rmdir /hostdir 2>/dev/null; ",
                    "echo @@STATFS@@; stat -f /; stat -f /run/vpsessiond; ",
                    "echo @@INODE@@; stat -c '%i %d' /etc/hostname; "
                    "ls -i /etc/hostname; ",
                    "echo @@UPTIME@@; cat /proc/uptime; date +%s; ",
                    "grep '^btime ' /proc/stat; ",
                    "echo @@IDENTITY@@; uname -a; head -1 /proc/mounts",
                ])
                key = os.path.join(data_root, KEY_REL)
                r = run_ssh(key, p1, command)
                sections = {tag: part(r.stdout, tag) for tag in (
                    "READY", "PERSIST", "MODES", "HOSTFS", "STATFS", "INODE",
                    "UPTIME", "IDENTITY")}
                ready, persist, modes = (
                    sections[t] for t in ("READY", "PERSIST", "MODES"))
                hostfs, statfs = sections["HOSTFS"], sections["STATFS"]
                inode, uptime, identity = (
                    sections[t] for t in ("INODE", "UPTIME", "IDENTITY"))
                fails += check("OWN=0" in ready, "instance sees its own marker")
                if ref2:
                    fails += check("OTHER=1" in ready,
                                   "instance cannot see the other's marker")
                fails += check("AUTH=0" in ready, "instance has its own auth.pub")
                fails += check(" on /persist " in persist,
                               "instance has a /persist mount")
                fails += check("hello" in persist,
                               "instance writes its durable directory")
                fails += check("NOMODES=0" in modes, "guest / has no rootfs.modes")
                fails += check("NOLOCK=0" in modes, "guest / has no .ash.lock")
                if rootfs_name:
                    rootfs = os.path.join(release, "runtime", "roots",
                                          rootfs_name)
                    fails += check(os.path.isfile(rootfs + ".modes"),
                                   "mode store lives beside the rootfs")
                    fails += check(os.path.isfile(rootfs + ".lock"),
                                   "rootfs lock lives beside the rootfs")
                    try:
                        with open(rootfs + ".modes", "r", encoding="utf-8",
                                  errors="replace") as f:
                            mode_store = f.read()
                    except OSError:
                        mode_store = ""
                    run_dir = os.path.join(release, "runtime", "run", str(p1))
                    fails += check(run_dir not in mode_store and
                                   run_dir.replace("\\", "/") not in mode_store,
                                   "hostfs chmod is not persisted")
                fails += check(re.search(r"RC=([1-9]\d*)", hostfs) is not None,
                               "guest hostfs is denied by default (%r)"
                               % hostfs.strip())
                fails += check("Total: 262144" in statfs and
                               "Free: 196608" in statfs,
                               "root statfs is the synthetic 1 GiB budget")
                fails += check("Total: 16384" in statfs and
                               "Free: 12288" in statfs,
                               "hostfs statfs is the synthetic 64 MiB budget")
                fails += check("255012694" not in statfs and
                               "7131305" not in statfs,
                               "statfs has no host inode/usage numbers")
                numbers = [line.split() for line in inode.strip().splitlines()]
                guest_ino = int(numbers[0][0]) if numbers and numbers[0] else 0
                guest_dev = int(numbers[0][1]) if len(numbers[0]) > 1 else 0
                dir_ino = int(numbers[1][0]) if len(numbers) > 1 else 0
                fails += check(guest_dev == 1,
                               "stat device is the fixed guest dev 0:1 (%d)"
                               % guest_dev)
                fails += check(guest_ino != 0 and guest_ino == dir_ino,
                               "stat and getdents agree on the guest inode")
                if rootfs_name:
                    host_file = os.path.join(release, "runtime", "roots",
                                             rootfs_name, "etc", "hostname")
                    try:
                        host_ino = os.stat(host_file).st_ino
                    except OSError:
                        host_ino = None
                    fails += check(host_ino is None or guest_ino != host_ino,
                                   "guest inode is not the host st_ino")
                lines = uptime.strip().splitlines()
                try:
                    up = float(lines[0].split()[0])
                    now = int(lines[1])
                    btime = int(lines[2].split()[1])
                except (IndexError, ValueError):
                    up, now, btime = -1, 0, 0
                fails += check(0 <= up < 600,
                               "guest uptime is the run's, not the host's (%s)"
                               % up)
                fails += check(abs((now - up) - btime) <= 5,
                               "btime is now - guest uptime (%d vs %d)"
                               % (btime, now - int(up)))
                fails += check("RVVM userland" in identity and
                               "dirty" not in identity and
                               "git-g" not in identity,
                               "uname carries no host build commit/dirty")
                fails += check("Generated by the guest kernel" in identity and
                               "VirtPass host" not in identity,
                               "/proc/mounts header is guest-facing")
            else:
                # The fast suite tests the API, not the guest: put the probe
                # in the volume from the host side instead of opening ssh.
                with open(os.path.join(data_root, "volumes", dname, "probe"),
                          "w", encoding="ascii") as f:
                    f.write("hello")
            check_volume_browser(token, args.daemon_port, ref1, dname, fails)
            code, _ = api(token, "DELETE", "/api/volumes/%s?yes=1" % dname,
                          port=args.daemon_port)
            fails += check(code == 409,
                           "volume rm refuses an attached volume (got %s)" % code)
            mark("guest checks", t0)
            api(token, "POST", "/api/instances/%s/stop" % ref1, {},
                port=args.daemon_port)
            code, reused = api(token, "POST", "/api/instances",
                               {"name": "selftest"}, port=args.daemon_port)
            fails += check(code == 409 and reused.get("code") == "name_reused",
                           "a stopped name is not reused silently (got %s %s)"
                           % (code, reused))
        finally:
            api(token, "DELETE", "/api/instances/%s" % ref1,
                port=args.daemon_port)
            if ref2:
                api(token, "DELETE", "/api/instances/%s?purge=1" % ref2,
                    port=args.daemon_port)

        for ref in [r for r in (ref1, ref2) if r]:
            name = rootfs_of(ref)
            if not name:
                continue
            base = os.path.join(release, "runtime", "roots", name)
            for suffix in (".modes", ".lock"):
                fails += check(not os.path.exists(base + suffix),
                               "rm removed %s%s" % (name, suffix))

        kept_names = set()
        for ref in [r for r in (ref1, ref2) if r]:
            dname = insts.get(ref, {}).get("data") or ""
            if not dname:
                continue
            exists = os.path.isdir(os.path.join(data_root, "volumes", dname))
            if ref == ref2:
                fails += check(not exists,
                               "rm --purge deleted the durable directory %s"
                               % dname)
            else:
                kept_names.add(dname)
                fails += check(exists, "rm kept the durable directory %s" % dname)

        code, dry = api(token, "POST", "/api/prune", {"yes": False},
                        port=args.daemon_port)
        fails += check(code == 200 and
                       set(dry.get("volumes") or []) == kept_names,
                       "prune (dry run) lists the kept volumes (%s)"
                       % (sorted(dry.get("volumes") or []),))

        # A row deleted earlier leaves its directory behind; `us volume rm` is
        # the targeted handle, and it must not claim success while a lock holds.
        orphan = "orphan-" + os.urandom(4).hex()
        odir = os.path.join(data_root, "volumes", orphan)
        os.makedirs(odir)
        with open(os.path.join(odir, "held.log"), "w", encoding="ascii") as f:
            f.write("held")
        with open(os.path.join(odir, "free.txt"), "w", encoding="ascii") as f:
            f.write("free")
        code, dryv = api(token, "DELETE", "/api/volumes/%s" % orphan,
                         port=args.daemon_port)
        fails += check(code == 200 and dryv.get("dry_run") and
                       not dryv.get("removed") and os.path.isdir(odir),
                       "volume rm without --yes is a dry run (got %s %s)"
                       % (code, dryv))
        cli = subprocess.run(
            [sys.executable, os.path.join(HERE, "us.py"), "volume", "rm",
             orphan], capture_output=True, text=True, env=env)
        fails += check(cli.returncode == 0 and "dry run" in cli.stdout,
                       "us volume rm dry run says so (%r)"
                       % cli.stdout.strip())
        # Volume-scoped reads and a live stream: no instance row exists.
        with open(os.path.join(odir, "run.log"), "w", encoding="ascii",
                  newline="\n") as f:
            f.write("l1\nl2\nl3\n")
        code, chunk = api(token, "GET",
                          "/api/volumes/%s/fs/file?path=free.txt"
                          "&offset=1&limit=2" % orphan, port=args.daemon_port)
        fails += check(code == 200 and chunk.get("text") == "re" and
                       chunk.get("next") == 3 and not chunk.get("reset"),
                       "volume cursor read is offset-based (got %s %s)"
                       % (code, chunk))
        code, stat = api(token, "GET",
                         "/api/volumes/%s/stat?path=run.log" % orphan,
                         port=args.daemon_port)
        fails += check(code == 200 and stat.get("size") == 9 and
                       stat.get("file_id"),
                       "volume stat reports size/file_id (got %s %s)"
                       % (code, stat))
        code, past = api(token, "GET",
                         "/api/volumes/%s/fs/file?path=run.log&offset=99"
                         % orphan, port=args.daemon_port)
        fails += check(code == 200 and past.get("reset") is True and
                       "l1" in past.get("text", ""),
                       "cursor past EOF resets to the start (got %s %s)"
                       % (code, past))
        code, last = api(token, "GET",
                         "/api/volumes/%s/tail?path=run.log"
                         "&follow=0&tail=2" % orphan, port=args.daemon_port)
        fails += check(code == 200 and last.get("text") == "l2\nl3\n" and
                       last.get("offset") == 3,
                       "tail=N returns the last lines and their offset "
                       "(got %s %s)" % (code, last))
        runlog = os.path.join(odir, "run.log")
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as ex:
            ex.submit(_append_after, runlog, "l4\n", 1.0)
            events = read_sse(
                token, args.daemon_port,
                "/api/volumes/%s/tail?path=run.log&follow=1&offset=9"
                "&timeout=8" % orphan,
                lambda evs: any("l4" in (p.get("text") or "")
                                for _, p in evs))
        fails += check(any("l4" in (p.get("text") or "") for _, p in events),
                       "SSE tail follows an append (%s)" % (events,))
        held = open(os.path.join(odir, "held.log"), "rb")
        try:
            code, res = api(token, "DELETE", "/api/volumes/%s?yes=1" % orphan,
                            port=args.daemon_port)
            if os.name == "nt":
                fails += check(code == 200 and res.get("removed") is False and
                               "held.log" in (res.get("blocked") or []) and
                               os.path.isdir(odir),
                               "volume rm names the file that blocks it "
                               "(got %s %s)" % (code, res))
            else:
                fails += check(code == 200 and res.get("removed") is True,
                               "volume rm deletes an idle volume (got %s %s)"
                               % (code, res))
        finally:
            held.close()
        if os.path.isdir(odir):
            code, res = api(token, "DELETE", "/api/volumes/%s?yes=1" % orphan,
                            port=args.daemon_port)
        fails += check(code == 200 and res.get("removed") is True and
                       not os.path.exists(odir),
                       "volume rm removes the volume once it is free "
                       "(got %s %s)" % (code, res))

        # A live stream must not hold the volume: deleting it ends the stream
        # with `gone` instead of failing the delete.
        orphan2 = "orphan2-" + os.urandom(4).hex()
        odir2 = os.path.join(data_root, "volumes", orphan2)
        os.makedirs(odir2)
        with open(os.path.join(odir2, "run.log"), "w", encoding="ascii",
                  newline="\n") as f:
            f.write("x\n")
        events = []
        try:
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as ex:
                ex.submit(_delete_volume_after, token, args.daemon_port,
                          "/api/volumes/%s" % orphan2, 1.0)
                events = read_sse(
                    token, args.daemon_port,
                    "/api/volumes/%s/tail?path=run.log&follow=1&offset=2"
                    "&timeout=8" % orphan2,
                    lambda evs: any(kind == "gone" for kind, _ in evs))
        except urllib.error.HTTPError as e:
            events = [("http", {"error": "HTTP %d" % e.code})]
        fails += check(any(kind == "gone" for kind, _ in events) and
                       not os.path.exists(odir2),
                       "a live stream does not block rm; it ends with gone "
                       "(%s)" % (events,))

        code, _ = api(token, "POST", "/api/prune", {"yes": True},
                      port=args.daemon_port)
        left = [n for n in kept_names
                if os.path.exists(os.path.join(data_root, "volumes", n))]
        fails += check(code == 200 and not left,
                       "prune --yes deleted them (%s)" % (left,))
        mark("cleanup", t0)
    finally:
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(tmp, ignore_errors=True)

    print("=== %s: supervisor selftest%s (%d failure(s), %.1fs) ==="
          % ("PASS" if fails == 0 else "FAIL",
             " --full" if args.full else "", fails, time.time() - t0))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
