#!/usr/bin/env python3
"""Runtime entry point for an installed RVVM dist snapshot.

Build and publish logic live in Makefile / tools/publish-TEST.py. This script
only locates its own install root, validates the dist layout, and starts the
supervisor plus the local cloud adapter with a single static token.
"""

import argparse
import os
import socket
import subprocess
import sys
from pathlib import Path

DEFAULT_TOKEN = "sk-test"
DEFAULT_BIND = "127.0.0.1:7911"
DEFAULT_API_BIND = "127.0.0.1:8800"


def split_bind(value):
    host, port = value.rsplit(":", 1)
    return host or "127.0.0.1", int(port)


def port_open(value):
    host, port = split_bind(value)
    sock = socket.socket()
    sock.settimeout(0.2)
    try:
        return sock.connect_ex((host, port)) == 0
    finally:
        sock.close()


def check_root(root):
    errors = []
    has_core = (root / "rvvm_ash_x86_64.exe").is_file() or \
        (root / "rvvm_ash").is_file()
    if not has_core:
        errors.append("rvvm_ash is missing")
    for name in ("rootfs.tar.gz", "system.tar.gz", "apps.tar.gz"):
        if not (root / "bundle" / name).is_file():
            errors.append("bundle/" + name + " is missing")
    for rel in ("tools/supervisor/supervisor.py", "tools/us_adapter.py",
                "tools/start_service.py"):
        if not (root / rel).is_file():
            errors.append(rel + " is missing")
    return errors


def commands(root, token, supervisor_bind, api_bind):
    return [
        [
            sys.executable, str(root / "tools" / "supervisor" / "supervisor.py"),
            "--release", str(root),
            "--bind", supervisor_bind,
            "--token", token,
        ],
        [
            sys.executable, str(root / "tools" / "us_adapter.py"),
            "--bind", api_bind,
            "--token", token,
            "--supervisor-url", "http://" + supervisor_bind,
        ],
    ]


def spawn(cmd, log_path, root):
    flags = 0
    kwargs = {}
    if os.name == "nt":
        flags = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0) | \
            getattr(subprocess, "DETACHED_PROCESS", 0)
    else:
        kwargs["start_new_session"] = True
    with open(log_path, "ab", buffering=0) as log:
        proc = subprocess.Popen(
            cmd, cwd=str(root), stdin=subprocess.DEVNULL,
            stdout=log, stderr=subprocess.STDOUT,
            creationflags=flags, close_fds=True, **kwargs)
    return proc.pid


def main():
    default_root = Path(__file__).resolve().parent.parent
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--root", default=str(default_root),
                   help="install root (default: parent of tools/)")
    p.add_argument("--token", default=os.environ.get("RVVM_TOKEN") or
                   os.environ.get("US_TOKEN") or DEFAULT_TOKEN)
    p.add_argument("--supervisor-bind", default=DEFAULT_BIND)
    p.add_argument("--api-bind", default=DEFAULT_API_BIND)
    p.add_argument("--probe", action="store_true",
                   help="validate layout and print the plan without starting")
    args = p.parse_args()

    root = Path(args.root).resolve()
    errors = check_root(root)
    if errors:
        print("start_service: invalid install root %s" % root, file=sys.stderr)
        for item in errors:
            print("  - " + item, file=sys.stderr)
        return 2

    planned = commands(root, args.token, args.supervisor_bind, args.api_bind)
    if args.probe:
        print("root      : %s" % root)
        print("token     : %s" % args.token)
        print("supervisor: http://%s" % args.supervisor_bind)
        print("cloud API : http://%s" % args.api_bind)
        print("skill URL : http://%s/SKILL.md" % args.supervisor_bind)
        for cmd in planned:
            print("run       : %s" % " ".join(cmd))
        return 0

    for label, bind in (("supervisor", args.supervisor_bind),
                        ("cloud API", args.api_bind)):
        if port_open(bind):
            print("start_service: %s already listening on %s; skipped" %
                  (label, bind), file=sys.stderr)

    if not port_open(args.supervisor_bind):
        pid = spawn(planned[0], root / "supervisor.log", root)
        print("supervisor started (pid %d), log %s" %
              (pid, root / "supervisor.log"))
    if not port_open(args.api_bind):
        pid = spawn(planned[1], root / "adapter.log", root)
        print("cloud adapter started (pid %d), log %s" %
              (pid, root / "adapter.log"))
    print("token     : %s" % args.token)
    print("skill URL : http://%s/SKILL.md" % args.supervisor_bind)
    return 0


if __name__ == "__main__":
    sys.exit(main())
