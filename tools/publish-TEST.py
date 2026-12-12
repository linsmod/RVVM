#!/usr/bin/env python3
"""publish-TEST.py - publish a versioned, verifiable Win32 TEST snapshot of RVVM.

This is the release half of the pipeline. build_virtpass.ps1 compiles and leaves
artifacts in a mutable release tree; this script turns them into an immutable
snapshot under dist/TEST/userland_vm-<version>/, records what is in it, verifies it, and
moves a small current.json pointer. A rollback only moves that pointer back.
The snapshot also carries tools/supervisor/ (daemon, CLI and web): a host
binary alone would not deliver supervisor fixes to the customer.

Why a separate step:
  - the build tree is mutable: relinks replace exes, packers rewrite tarballs,
    and in this repo dist/ is even used as a runtime directory (runtime/rootfs
    and stray .err/.out logs). A publish has to be a fixed point.
  - the host resolves bundle/ next to its own exe, so the snapshot must keep
    the flat-binaries + bundle/ layout rather than collect loose files.

TEST environment:
  On this machine the build is driven from outside the agent sandbox with
  `qcmd exec`, because the injected tsbx.dll kills MSYS2 cc1.exe at startup.
  That is a property of the caller, not of this script: everything below is
  plain subprocess/pathlib/tarfile and runs on Windows, Linux and macOS.

Usage:
    python tools/publish-TEST.py                       # build + publish (default)
    python tools/publish-TEST.py --no-build            # publish an existing tree
    python tools/publish-TEST.py --version v0.7-test1  # override the version
    python tools/publish-TEST.py --build-dir <dir>     # source build tree
    python tools/publish-TEST.py --dest <dir>          # publish root
    python tools/publish-TEST.py --list
    python tools/publish-TEST.py --verify <version>
    python tools/publish-TEST.py --rollback <version>
    python tools/publish-TEST.py --probe               # self-test, no build, no real dist
    python tools/publish-TEST.py --replace             # allow overwriting a snapshot
"""

import argparse
import datetime
import hashlib
import io
import json
import os
import posixpath
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import urllib.error
import urllib.request
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
DEFAULT_DEST = REPO / "dist" / "TEST"
DEFAULT_BUILD_DIR = "release.windows.x86_64"
BUNDLE_NAMES = ("rootfs.tar.gz", "system.tar.gz", "apps.tar.gz")
HOST_PREFIXES = ("rvvm_", "vp_")
EXE_SUFFIXES = {".exe", ""}
SNAPSHOT_PREFIX = "userland_vm-"
DEFAULT_SKILL_URL = "http://127.0.0.1:8800/SKILL.md"
CLIENT_TOOL_NAMES = ("us.py", "us_adapter.py", "us.cmd", "us",
                     "start_service.py")


def snapshot_name(version):
    """Directory name for a version; current.json keeps the bare version."""
    if version.startswith(SNAPSHOT_PREFIX):
        return version
    return SNAPSHOT_PREFIX + version


def resolve_snapshot(dest, version):
    """Accept a bare version, a prefixed dir name, or 'latest'."""
    for name in (version, snapshot_name(version)):
        path = dest / name
        if path.is_dir():
            return path
    return dest / snapshot_name(version)


def snapshot_dir_name(dest, version):
    """Actual on-disk dir name for a version (prefixed, or legacy bare)."""
    for name in (snapshot_name(version), version):
        if (dest / name).is_dir():
            return name
    return snapshot_name(version)


def die(msg):
    sys.stderr.write("publish-TEST: %s\n" % msg)
    raise SystemExit(1)


def now_iso():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_checked(cmd, cwd):
    print("[RUN] %s" % " ".join(str(c) for c in cmd))
    proc = subprocess.run([str(c) for c in cmd], cwd=str(cwd))
    if proc.returncode != 0:
        die("command failed (exit %d): %s" % (proc.returncode, " ".join(str(c) for c in cmd)))


def find_make(explicit=None):
    if explicit:
        return explicit
    for name in ("mingw32-make", "make", "gmake"):
        found = shutil.which(name)
        if found:
            return found
    for candidate in (
        r"C:\msys64\mingw64\bin\mingw32-make.exe",
        r"C:\msys64\usr\bin\make.exe",
        r"D:\msys64\mingw64\bin\mingw32-make.exe",
    ):
        if Path(candidate).is_file():
            return candidate
    die("make not found; pass --make <path>")


def query_version(make_exe):
    """Ask the Makefile for VERSION instead of reimplementing its git logic."""
    cmd = [make_exe, "-s", "--eval=print-version: ; @echo $(VERSION)", "print-version"]
    proc = subprocess.run([str(c) for c in cmd], cwd=str(REPO), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
    if proc.returncode != 0 or not lines:
        die("could not read VERSION from Makefile: %s" % (lines[-1] if lines else "no output"))
    return lines[-1]


def git_info():
    def git(*args):
        try:
            proc = subprocess.run(["git"] + list(args), cwd=str(REPO), text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            return proc.stdout.strip() if proc.returncode == 0 else ""
        except OSError:
            return ""

    return git("rev-parse", "HEAD"), bool(git("status", "--porcelain"))


def resolve_build_dir(arg):
    path = Path(arg)
    return path if path.is_absolute() else REPO / path


def do_build(build_dir_arg, jobs, make_exe):
    """make dist already pulls in bin, pack-apps, pack-system and fetch-rootfs."""
    run_checked([make_exe, "-j%d" % jobs, "BUILDDIR=%s" % build_dir_arg,
                 "dist", "GUEST_DEBUG=0"], REPO)
    build_dir = resolve_build_dir(build_dir_arg)
    sdk = build_dir / "guest-sdk"
    cache = build_dir / "bundle" / ".apkcache"
    run_checked([sys.executable, str(HERE / "pack_sdk.py"),
                 "--out", str(sdk), "--cache", str(cache)], REPO)


# ---------------------------------------------------------------------------
# Default rootfs for a bare `rvvm_user_x86_64.exe`
#
# rvvm_user does not read bundle/: its default prefix is ./runtime/rootfs, a
# plain directory the *host* materializes (vp_bundle_mount in vp_bundle.c).
# A published snapshot therefore has to carry that tree itself, or the exe
# boots into "Failed to open ELF /bin/busybox". The materialization below
# mirrors the C code: rootfs.tar.gz, then system.tar.gz over it, then every
# apps/<id>.vapp unpacked to data/app/<id>. Archive symlinks become copies of
# their target - Windows cannot create them and the C extractor does the same.
# ---------------------------------------------------------------------------

BUNDLE_INITTAB = (
    "# Written by the VirtPass host at install time (handover.md, Step 2).\n"
    "#\n"
    "# The archive ships Alpine's inittab, whose sysinit is /sbin/openrc - a\n"
    "# package the minirootfs does not contain - so it never reaches a shell.\n"
    "# This one runs a shell on the run's own console instead: a userland guest\n"
    "# has exactly one terminal, which the core answers as /dev/console and as\n"
    "# every /dev/ttyN (so it works whatever tty an inittab names).\n"
    "tty1::respawn:/bin/sh\n"
)


def _norm_tar_name(name):
    while name.startswith("./"):
        name = name[2:]
    return name


def _resolve_link(name, linkname, members, hardlink):
    """Map a tar link member to the archive member holding its content."""
    if hardlink or linkname.startswith("/"):
        target = posixpath.normpath(linkname.lstrip("/"))
    else:
        target = posixpath.normpath(
            posixpath.join(posixpath.dirname(name), linkname))
    seen = set()
    while target in members and target not in seen:
        seen.add(target)
        m = members[target]
        if not (m.issym() or m.islnk()):
            break
        if m.islnk():
            target = posixpath.normpath(m.linkname.lstrip("/"))
        elif m.linkname.startswith("/"):
            target = m.linkname.lstrip("/")
        else:
            target = posixpath.normpath(
                posixpath.join(posixpath.dirname(target), m.linkname))
    return target


def extract_layer(tar_path, dest):
    """Extract one bundle layer into dest. Returns (link, target) pairs for
    archive links materialized as hardlinks - the caller re-creates them in
    the snapshot so the ~335 busybox applet links do not become 335 copies."""
    hardlinks = []
    with tarfile.open(str(tar_path), "r:gz") as tar:
        members = {}
        order = []
        for m in tar.getmembers():
            name = _norm_tar_name(m.name)
            if not name or name == ".":
                continue
            members[name] = m
            order.append(name)
        for name in order:
            if members[name].isdir():
                (dest / name).mkdir(parents=True, exist_ok=True)
        payloads = {}
        links = []
        for name in order:
            m = members[name]
            if m.isfile():
                f = tar.extractfile(m)
                payload = f.read() if f else b""
                payloads[name] = payload
                path = dest / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(payload)
            elif m.issym() or m.islnk():
                links.append((name, m))
        for name, m in links:
            target = _resolve_link(name, m.linkname, members, m.islnk())
            path = dest / name
            path.parent.mkdir(parents=True, exist_ok=True)
            # The C extractor materializes archive links as hardlinks where
            # the filesystem allows it (a minirootfs has ~335 applet links to
            # busybox; copying each would waste hundreds of MB). Same volume
            # here, so os.link works; anything else falls back to a copy.
            target_path = dest / target
            if target_path.is_file():
                try:
                    os.link(str(target_path), str(path))
                    hardlinks.append((name, target))
                    continue
                except OSError:
                    pass
            payload = payloads.get(target)
            if payload is None:
                tm = members.get(target)
                if tm is not None and tm.isfile():
                    f = tar.extractfile(tm)
                    payload = f.read() if f else b""
            if payload is None:
                continue
            path.write_bytes(payload)
    return hardlinks


def install_vapp(app_id, blob, app_root, data_root):
    """Unpack one <id>.vapp (a zip) the way vp_app_install does:
    meta.json + files/** land in data/app/<id>, an empty data/data/<id>
    is created, and the id joins data/system/packages.list."""
    app_dir = app_root / app_id
    with zipfile.ZipFile(io.BytesIO(blob)) as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            rel = info.filename
            if rel == "meta.json":
                out = app_dir / "meta.json"
            elif rel.startswith("files/") and len(rel) > len("files/"):
                out = app_dir / rel[len("files/"):]
            else:
                continue
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(zf.read(info))
    (data_root / app_id).mkdir(parents=True, exist_ok=True)
    listing = app_root.parent / "system" / "packages.list"
    listing.parent.mkdir(parents=True, exist_ok=True)
    known = listing.read_text(encoding="utf-8").splitlines() \
        if listing.is_file() else []
    if app_id not in known:
        with open(listing, "a", encoding="utf-8", newline="\n") as fh:
            fh.write(app_id + "\n")


def provision_apps(apps_tar, dest):
    app_root = dest / "data" / "app"
    data_root = dest / "data" / "data"
    with tarfile.open(str(apps_tar), "r:gz") as tar:
        for m in tar.getmembers():
            name = _norm_tar_name(m.name)
            if (not name.startswith("apps/") or not name.endswith(".vapp")
                    or not m.isfile()):
                continue
            app_id = name[len("apps/"):-len(".vapp")]
            f = tar.extractfile(m)
            if f:
                install_vapp(app_id, f.read(), app_root, data_root)


def write_bundle_stamp(dest, stamp, archive):
    """The .vp/<stamp> file vp_bundle_mount checks before re-extracting:
    'size=<bytes>\\nmtime=<epoch>\\n' of the archive it was built from."""
    st = archive.stat()
    vp_dir = dest / ".vp"
    vp_dir.mkdir(exist_ok=True)
    (vp_dir / stamp).write_text(
        "size=%d\nmtime=%d\n" % (st.st_size, int(st.st_mtime)),
        encoding="utf-8")


def materialize_rootfs(bundle_dir, dest):
    """Build <dest> as the guest rootfs from the bundle archives, the same
    tree vp_bundle_mount would write next to a host exe."""
    rootfs_tar = bundle_dir / "rootfs.tar.gz"
    system_tar = bundle_dir / "system.tar.gz"
    apps_tar = bundle_dir / "apps.tar.gz"
    links = extract_layer(rootfs_tar, dest)
    if system_tar.is_file():
        links += extract_layer(system_tar, dest)
        write_bundle_stamp(dest, "system", system_tar)
    if apps_tar.is_file():
        provision_apps(apps_tar, dest)
        write_bundle_stamp(dest, "apps", apps_tar)
    # Same extras the C mount writes: dev/pts for devpts, inittab only when
    # the archive did not ship one.
    (dest / "dev" / "pts").mkdir(parents=True, exist_ok=True)
    if not (dest / "etc" / "inittab").is_file():
        (dest / "etc").mkdir(parents=True, exist_ok=True)
        (dest / "etc" / "inittab").write_text(BUNDLE_INITTAB, encoding="utf-8")
    write_bundle_stamp(dest, "install", rootfs_tar)
    return links


def rootfs_entries(build_dir):
    """Materialize the default rootfs into a temp dir and return it as
    (tmp, entries, hardlinks): entries are (rel, src) under runtime/rootfs/,
    hardlinks are (rel, target_rel) pairs to recreate with os.link at stage
    time. Caller keeps the temp dir alive until staging is done."""
    tmp = tempfile.TemporaryDirectory(prefix="rvvm-rootfs-")
    root = Path(tmp.name) / "rootfs"
    links = materialize_rootfs(build_dir / "bundle", root)
    prefix = "runtime/rootfs/"
    entries = []
    for path in sorted(root.rglob("*")):
        if path.is_file():
            entries.append((prefix + path.relative_to(root).as_posix(), path))
    hardlinks = [(prefix + link, prefix + target) for link, target in links]
    return tmp, entries, hardlinks


def collect_entries(build_dir):
    """Whitelist release files. Never copy dist/ wholesale: it is a runtime dir."""
    if not build_dir.is_dir():
        die("build tree not found: %s" % build_dir)

    entries = []
    for path in sorted(build_dir.iterdir()):
        if not path.is_file():
            continue
        is_host = (path.name.startswith(HOST_PREFIXES)
                   and path.suffix.lower() in EXE_SUFFIXES)
        if is_host or path.suffix.lower() == ".dll":
            entries.append((path.name, path))

    hosts = [rel for rel, _ in entries if rel.startswith(HOST_PREFIXES)]
    if not hosts:
        die("no host binaries found in %s" % build_dir)

    bundle = build_dir / "bundle"
    for name in BUNDLE_NAMES:
        path = bundle / name
        if not path.is_file() or path.stat().st_size == 0:
            die("missing or empty bundle file: %s" % path)
        entries.append(("bundle/" + name, path))

    sdk = build_dir / "guest-sdk"
    if not sdk.is_dir():
        die("guest-sdk not found: %s (run the build or pass --no-build after pack_sdk.py)" % sdk)
    for path in sorted(sdk.rglob("*")):
        if path.is_file():
            entries.append(("guest-sdk/" + path.relative_to(sdk).as_posix(), path))

    # The supervisor is a shipped tool, not build debris: its daemon/CLI/web
    # files are what the customer runs to start and drive instances. Without
    # them a TEST snapshot would carry a fixed core but not the fix itself.
    sup = HERE / "supervisor"
    sup_suffixes = {".py", ".ps1", ".cmd", ".js", ".css", ".html"}
    for path in sorted(sup.rglob("*")):
        if path.is_file() and path.suffix.lower() in sup_suffixes:
            entries.append(("tools/supervisor/" + path.relative_to(sup).as_posix(), path))

    # Customer CLI and its local adapter are shipped tools. The wrappers let
    # customers type `us` once tools/ is on PATH; the adapter is the local
    # cloud endpoint that maps /v1/* onto the supervisor API.
    for name in CLIENT_TOOL_NAMES:
        path = HERE / name
        if path.is_file():
            entries.append(("tools/" + name, path))

    # Runtime entry point: the .bat is only a shim; tools/start_service.py
    # owns install-root discovery, validation and daemon startup.
    launcher = HERE / "StartService.bat"
    if launcher.is_file():
        entries.append(("StartService.bat", launcher))

    # Agent skills shipped next to the tools they document (e.g. the
    # userland-vm skill that drives the supervisor daemon).
    skill_root = REPO / "skills"
    if skill_root.is_dir():
        for path in sorted(skill_root.rglob("*")):
            if path.is_file():
                entries.append(("skills/" + path.relative_to(skill_root).as_posix(), path))

    return entries


def build_manifest(version, version_source, build_dir, entries):
    files = []
    for rel, src in entries:
        files.append({"path": rel, "size": src.stat().st_size, "sha256": sha256_file(src)})
    files.sort(key=lambda item: item["path"])
    commit, dirty = git_info()
    return {
        "env": "TEST",
        "version": version,
        "version_source": version_source,
        "git_commit": commit,
        "git_dirty": dirty,
        "created_at": now_iso(),
        "build_tree": build_dir.name,
        "files": files,
    }


def stage(snapshot, entries, hardlinks=None):
    link_targets = dict(hardlinks or [])
    for rel, src in entries:
        if rel in link_targets:
            continue
        dst = snapshot / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(str(src), str(dst))
    for rel, target in link_targets.items():
        dst = snapshot / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.link(str(snapshot / target), str(dst))
        except OSError:
            shutil.copy2(str(snapshot / target), str(dst))


def write_snapshot(snapshot, entries, manifest, hardlinks=None):
    snapshot.mkdir(parents=True, exist_ok=True)
    stage(snapshot, entries, hardlinks)
    (snapshot / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    (snapshot / "SHA256SUMS").write_text(
        "".join("%s  %s\n" % (item["sha256"], item["path"]) for item in manifest["files"]),
        encoding="utf-8")


def verify_snapshot(snapshot):
    """Return (ok, errors). Checks sizes, hashes, checksum file and tar readability."""
    errors = []
    manifest_path = snapshot / "manifest.json"
    if not manifest_path.is_file():
        return False, ["missing manifest.json"]
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (ValueError, OSError) as exc:
        return False, ["manifest.json unreadable: %s" % exc]

    for item in manifest.get("files", []):
        rel = item.get("path", "")
        path = snapshot / rel
        if not path.is_file():
            errors.append("missing %s" % rel)
            continue
        size = path.stat().st_size
        if size != item.get("size"):
            errors.append("size mismatch %s (%d != %s)" % (rel, size, item.get("size")))
        digest = sha256_file(path)
        if digest != item.get("sha256"):
            errors.append("sha256 mismatch %s" % rel)

    sums_path = snapshot / "SHA256SUMS"
    if not sums_path.is_file():
        errors.append("missing SHA256SUMS")
    else:
        expected = ["%s  %s" % (item.get("sha256"), item.get("path"))
                    for item in manifest.get("files", [])]
        actual = [line.rstrip("\r\n") for line in
                  sums_path.read_text(encoding="utf-8").splitlines() if line.strip()]
        if sorted(actual) != sorted(expected):
            errors.append("SHA256SUMS does not match manifest.json")

    for name in BUNDLE_NAMES:
        path = snapshot / "bundle" / name
        if path.is_file():
            try:
                with tarfile.open(str(path), "r:gz") as tar:
                    tar.getmembers()
            except (tarfile.TarError, OSError) as exc:
                errors.append("bundle tar unreadable %s: %s" % (name, exc))

    return not errors, errors


def read_current(dest):
    path = dest / "current.json"
    if not path.is_file():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (ValueError, OSError):
        return None


def update_latest(dest, version):
    """Keep dist/TEST/latest pointing at the current snapshot.

    Uses a symlink where permitted and a directory junction on Windows
    (junctions need no privilege). A real directory named 'latest' is left
    alone rather than destroyed.
    """
    name = snapshot_dir_name(dest, version)
    if not (dest / name).is_dir():
        return
    link = dest / "latest"
    is_junction = getattr(link, "is_junction", None)
    if link.is_symlink() or (is_junction and is_junction()):
        link.unlink()
    elif link.exists():
        return
    try:
        os.symlink(name, str(link), target_is_directory=True)
    except OSError:
        if os.name != "nt":
            raise
        subprocess.run(["cmd", "/c", "mklink", "/J", str(link),
                        str((dest / name).resolve())], check=True)


def snapshot_is_dirty(snapshot):
    try:
        manifest = json.loads((snapshot / "manifest.json").read_text(encoding="utf-8"))
    except (ValueError, OSError):
        return False
    return bool(manifest.get("git_dirty"))


def set_current(dest, version, move_latest=True, skill_url=None):
    dest.mkdir(parents=True, exist_ok=True)
    data = {"env": "TEST", "version": version, "updated_at": now_iso()}
    if skill_url:
        data["skill_url"] = skill_url
    tmp = dest / "current.json.tmp"
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(str(tmp), str(dest / "current.json"))
    if move_latest:
        update_latest(dest, version)


def list_versions(dest):
    if not dest.is_dir():
        return []
    return sorted(p.name for p in dest.iterdir()
                  if p.is_dir() and not p.name.startswith(".") and p.name != "latest")


class SkillPublishError(Exception):
    pass


class SkillEndpointHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_PUT(self):
        size = int(self.headers.get("Content-Length") or 0)
        self.server.skill_body = self.rfile.read(size) if size else b""
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_GET(self):
        body = getattr(self.server, "skill_body", b"")
        self.send_response(200)
        self.send_header("Content-Type", "text/markdown; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def publish_skill_md(url, version):
    """PUT the single customer Skill MD to a direct URL, then GET to verify."""
    if not url:
        return None
    src = REPO / "skills" / "userland-vm" / "SKILL.md"
    if not src.is_file():
        raise SkillPublishError("customer skill missing: %s" % src)
    body = src.read_bytes()

    def request(method, data=None):
        req = urllib.request.Request(url, data=data, method=method)
        req.add_header("X-Skill-Name", "userland-vm")
        req.add_header("X-Skill-Version", version)
        if method == "PUT":
            req.add_header("Content-Type", "text/markdown; charset=utf-8")
        return urllib.request.urlopen(req, timeout=30)

    try:
        with request("PUT", body) as response:
            if response.status >= 300:
                raise SkillPublishError(
                    "PUT %s returned HTTP %d" % (url, response.status))
    except urllib.error.HTTPError as e:
        raise SkillPublishError("PUT %s failed: HTTP %d" % (url, e.code))
    except urllib.error.URLError as e:
        raise SkillPublishError("PUT %s failed: %s" % (url, e.reason))

    try:
        with request("GET") as response:
            fetched = response.read()
    except urllib.error.HTTPError as e:
        raise SkillPublishError("GET %s failed: HTTP %d" % (url, e.code))
    except urllib.error.URLError as e:
        raise SkillPublishError("GET %s failed: %s" % (url, e.reason))
    if fetched != body:
        raise SkillPublishError("GET %s content mismatch" % url)
    return url


def check(name, ok, detail=None):
    if ok:
        print("PASS %s" % name)
        return True
    suffix = " - " + "; ".join(str(d) for d in detail) if detail else ""
    print("FAIL %s%s" % (name, suffix))
    return False


def probe():
    """Full stage/manifest/verify/rollback cycle on fake artifacts in a temp dir."""
    failures = 0

    def expect(name, ok, detail=None):
        nonlocal failures
        if not check(name, ok, detail):
            failures += 1

    with tempfile.TemporaryDirectory(prefix="publish-test-probe-") as td:
        root = Path(td)
        src = root / "build"
        dest = root / "TEST"
        src.mkdir()
        (src / "rvvm_winhost_x86_64.exe").write_bytes(b"MZ fake host\n")
        (src / "rvvm_user_x86_64.exe").write_bytes(b"fake user\n")
        (src / "vp_x86_64.exe").write_bytes(b"fake vp\n")
        (src / "libgcc_s_seh-1.dll").write_bytes(b"fake dll\n")
        (src / "librvvm.a").write_bytes(b"must not be collected\n")
        (src / "dist").mkdir()
        (src / "dist" / "user-runtime.log").write_text("must not be collected\n", encoding="utf-8")

        bundle = src / "bundle"
        bundle.mkdir()
        for name in BUNDLE_NAMES:
            with tarfile.open(str(bundle / name), "w:gz") as tar:
                info = tarfile.TarInfo("marker")
                payload = name.encode("utf-8")
                info.size = len(payload)
                tar.addfile(info, io.BytesIO(payload))

        sdk = src / "guest-sdk" / "usr" / "include"
        sdk.mkdir(parents=True)
        (sdk / "curl.h").write_text("/* fake header */\n", encoding="utf-8")

        entries = collect_entries(src)
        rels = [rel for rel, _ in entries]
        expect("probe: host binaries collected", any(r.startswith("rvvm_") for r in rels))
        expect("probe: DLL collected", any(r.endswith(".dll") for r in rels))
        expect("probe: static library excluded", all("librvvm.a" not in r for r in rels))
        expect("probe: dist runtime junk excluded", all("user-runtime.log" not in r for r in rels))
        expect("probe: guest-sdk collected", any(r.startswith("guest-sdk/") for r in rels))
        expect("probe: supervisor tools collected",
               "tools/supervisor/supervisor.py" in rels and
               "tools/supervisor/us.py" in rels and
               "tools/supervisor/web/app.js" in rels)
        expect("probe: client CLI and adapter collected",
               "tools/us.py" in rels and "tools/us_adapter.py" in rels and
               "tools/us.cmd" in rels and "tools/us" in rels and
               "tools/start_service.py" in rels and
               "StartService.bat" in rels)
        has_skill = (REPO / "skills").is_dir()
        expect("probe: skills collected",
               any(r.startswith("skills/") for r in rels) == has_skill)

        skill_url = None
        endpoint = ThreadingHTTPServer(("127.0.0.1", 0), SkillEndpointHandler)
        thread = threading.Thread(target=endpoint.serve_forever, daemon=True)
        thread.start()
        try:
            skill_url = "http://127.0.0.1:%d/SKILL.md" % endpoint.server_port
            published = publish_skill_md(skill_url, "v0.0-probe")
            expect("probe: skill md published to URL",
                   published == skill_url and
                   endpoint.skill_body ==
                   (REPO / "skills" / "userland-vm" / "SKILL.md").read_bytes())
            skill_url = published
        except SkillPublishError as e:
            expect("probe: skill md published to URL", False, str(e))
        finally:
            endpoint.shutdown()
            endpoint.server_close()

        rf_tmp = root / "rf"
        materialize_rootfs(bundle, rf_tmp)
        expect("probe: default rootfs materialized",
               (rf_tmp / "marker").is_file() and
               (rf_tmp / ".vp" / "install").is_file() and
               (rf_tmp / "dev" / "pts").is_dir())

        v1 = "v0.0-probe"
        snap = dest / snapshot_name(v1)
        write_snapshot(snap, entries, build_manifest(v1, "override", src, entries))
        ok, errors = verify_snapshot(snap)
        expect("probe: fresh snapshot verifies", ok, errors)
        set_current(dest, v1, skill_url=skill_url)
        expect("probe: current set", read_current(dest)["version"] == v1)
        expect("probe: current records skill url",
               read_current(dest).get("skill_url") == skill_url)
        expect("probe: list finds snapshot", snapshot_name(v1) in list_versions(dest))
        latest = dest / "latest"
        expect("probe: latest pointer created",
               latest.is_symlink() or latest.exists())

        victim = snap / "rvvm_winhost_x86_64.exe"
        victim.write_bytes(b"corrupted\n")
        ok, errors = verify_snapshot(snap)
        expect("probe: corruption detected", not ok and any("sha256" in e for e in errors), errors)
        stage(snap, [(rel, path) for rel, path in entries if rel == "rvvm_winhost_x86_64.exe"])
        ok, errors = verify_snapshot(snap)
        expect("probe: restored snapshot verifies", ok, errors)

        v2 = "v0.0-probe-2"
        snap2 = dest / snapshot_name(v2)
        write_snapshot(snap2, entries, build_manifest(v2, "override", src, entries))
        set_current(dest, v2)
        expect("probe: current advanced", read_current(dest)["version"] == v2)
        set_current(dest, v1)
        expect("probe: rollback works", read_current(dest)["version"] == v1)

        latest_before = os.path.realpath(str(dest / "latest"))
        set_current(dest, "v0.0-probe-dirty", move_latest=False)
        expect("probe: skipped latest move keeps pointer",
               os.path.realpath(str(dest / "latest")) == latest_before)

    print("probe: %d failure(s)" % failures)
    return 0 if failures == 0 else 1


def publish(args):
    make_exe = find_make(args.make)
    if args.version:
        version, source = args.version, "override"
    else:
        version, source = query_version(make_exe), "make"

    if not args.no_build:
        do_build(args.build_dir, args.jobs, make_exe)

    build_dir = resolve_build_dir(args.build_dir)
    entries = collect_entries(build_dir)
    dest = Path(args.dest)
    snapshot = dest / snapshot_name(version)
    if snapshot.exists() and not args.replace:
        die("snapshot already exists: %s (pass --replace to overwrite)" % snapshot)
    if snapshot.exists():
        shutil.rmtree(str(snapshot))

    # The default rootfs rvvm_user boots from: materialized from this
    # snapshot's own bundle, kept in a temp dir until staging copies it.
    tmp, rootfs, rootfs_links = rootfs_entries(build_dir)
    try:
        entries += rootfs
        manifest = build_manifest(version, source, build_dir, entries)
        write_snapshot(snapshot, entries, manifest, rootfs_links)
    finally:
        tmp.cleanup()
    ok, errors = verify_snapshot(snapshot)
    if not ok:
        die("snapshot failed verification: %s" % "; ".join(errors))

    skill_url = None
    if args.skill_url and not args.no_skill_upload:
        try:
            skill_url = publish_skill_md(args.skill_url, version)
        except SkillPublishError as e:
            die("skill URL publish failed: %s" % e)

    dirty = bool(manifest.get("git_dirty"))
    set_current(dest, version, move_latest=not dirty, skill_url=skill_url)
    if dirty:
        print("[PUBLISH] warning: git tree dirty; current.json updated but "
              "latest left pointing at the previous snapshot")

    total = sum(item["size"] for item in manifest["files"])
    print("[PUBLISH] env=TEST version=%s files=%d bytes=%d" %
          (version, len(manifest["files"]), total))
    print("[PUBLISH] snapshot: %s" % snapshot)
    print("[PUBLISH] current:  %s -> %s" % (dest / "current.json", version))
    if skill_url:
        print("[PUBLISH] skill:    %s" % skill_url)
    return 0


def main():
    parser = argparse.ArgumentParser(description="Publish a versioned TEST snapshot of RVVM.")
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--probe", action="store_true", help="self-test with fake artifacts")
    action.add_argument("--list", action="store_true", help="list snapshots and current pointer")
    action.add_argument("--verify", metavar="VERSION", help="verify one snapshot")
    action.add_argument("--rollback", metavar="VERSION", help="point current at an older snapshot")
    parser.add_argument("--version", metavar="VERSION", help="override VERSION from the Makefile")
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR, help="source build tree")
    parser.add_argument("--dest", default=str(DEFAULT_DEST), help="publish root")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="make parallel jobs")
    parser.add_argument("--make", help="make executable (auto-detected by default)")
    parser.add_argument("--no-build", action="store_true", help="skip build, publish existing tree")
    parser.add_argument("--replace", action="store_true", help="overwrite an existing snapshot")
    parser.add_argument("--skill-url", default=os.environ.get(
        "US_SKILL_URL", DEFAULT_SKILL_URL),
        help="PUT the customer Skill MD to this direct URL "
             "(default http://127.0.0.1:8800/SKILL.md)")
    parser.add_argument("--no-skill-upload", action="store_true",
                        help="skip uploading the Skill MD to the URL endpoint")
    args = parser.parse_args()

    if args.probe:
        return probe()

    dest = Path(args.dest)
    if args.list:
        current = read_current(dest)
        active = current.get("version") if current else "(none)"
        print("current: %s" % active)
        active_names = {active, snapshot_name(active)} if active != "(none)" else set()
        for name in list_versions(dest):
            print("%s %s" % ("*" if name in active_names else " ", name))
        return 0

    if args.verify:
        snapshot = resolve_snapshot(dest, args.verify)
        if not snapshot.is_dir():
            die("snapshot not found: %s" % snapshot)
        ok, errors = verify_snapshot(snapshot)
        check("verify %s" % args.verify, ok, errors)
        return 0 if ok else 1

    if args.rollback:
        snapshot = resolve_snapshot(dest, args.rollback)
        if not snapshot.is_dir():
            die("snapshot not found: %s" % snapshot)
        version = snapshot.name[len(SNAPSHOT_PREFIX):] if snapshot.name.startswith(SNAPSHOT_PREFIX) else snapshot.name
        dirty = snapshot_is_dirty(snapshot)
        set_current(dest, version, move_latest=not dirty)
        if dirty:
            print("[PUBLISH] warning: target snapshot %s is dirty; "
                  "latest left pointing at the previous snapshot" % snapshot.name)
        print("[PUBLISH] current:  %s -> %s" % (dest / "current.json", version))
        return 0

    return publish(args)


if __name__ == "__main__":
    sys.exit(main())
