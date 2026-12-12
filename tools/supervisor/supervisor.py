#!/usr/bin/env python3
"""userland supervisor daemon - manage N userland cores on one machine.

Python 3.9+, standard library only. Design: docs/design-userland-supervisor.md.
Instances are `rvvm_ash --serve --port N --rootfs <dir>` cores, one rootfs
directory per instance (runtime/roots/<uuid>), so several cores live beside
each other, each behind its own rootfs lock. Discovery is the cores' own
registry (runtime/cores/<port>.core, key=value: pid= / shell= / endpoint=);
logs go through RVVM_LOG_FILE; commands run over the cores' ssh endpoint
(vpshhd -> tinysshnoneauthd, the vpssh link).

The database records DESIRED state and metadata only. Liveness truth is the
core registry plus the pid: on startup (and on every list) the two are
reconciled, so a daemon restart never loses or double-books an instance.
"""

import argparse
import base64
import ctypes
import hashlib
import hmac
import io
import json
import os
import re
import secrets
import shutil
import socket
import sqlite3
import stat
import subprocess
import sys
import tarfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DAEMON_VERSION = "0.3.0"
STARTING_GRACE_S = 25      # ceiling for a start, not the typical time: a core
                           # registers in ~2 s and its ssh answers right after
READY_FALLBACK_S = 8       # by then a TCP connect may stand in for the marker
                           # (a guest built before vpshhd wrote one)
STOP_GRACE_S = 10
EXEC_TIMEOUT_S = 60
FS_READ_LIMIT = 65536      # inline preview cap; use raw=1 for the whole file
FS_RAW_LIMIT = 8 * 1024 * 1024
FS_STREAM_LIMIT = 1024 * 1024   # cap for one cursor/stream read request
ARCHIVE_LIMIT = 256 * 1024 * 1024        # compressed upload cap for /fs/archive
ARCHIVE_MAX_MEMBERS = 65536              # member-count cap, same endpoint
ARCHIVE_MAX_EXTRACTED = 4 * 1024**3      # sum of uncompressed member sizes
TAIL_WINDOW = 64 * 1024         # first window when collecting the last N lines
TAIL_WINDOW_MAX = 16 * 1024 * 1024  # ceiling: a huge -n returns what fits
STREAM_MAX = 16                 # concurrent log streams per daemon
PORT_BASE = 7910           # 7900 is the dev/test port, instances start above it
TOKEN_ENV = "US_TOKEN"
STREAM_SLOTS = threading.BoundedSemaphore(STREAM_MAX)


# ---------------------------------------------------------------- utils


def log_line(msg):
    print(time.strftime("[%Y-%m-%d %H:%M:%S] ") + msg, flush=True)


def label_to_hostname(label):
    """A label as the guest's hostname: letters, digits, '.', '_' and '-', at
    most 63 characters; anything else becomes '-'. None means "keep the
    default" (rvvm-user), so an unlabelled instance looks like it always did."""
    if not label:
        return None
    out = "".join(c if (c.isalnum() or c in "._-") else "-" for c in label.strip())
    out = out.strip(".-")[:63]
    return out or None


NAME_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,62}")
# Default views carry identity and state only. A core's PID and its per-start
# rootfs directory are diagnostics: they change on every restart and must not
# be mistaken for identity by a client that caches an API response. They stay
# available through an explicit `inspect?fields=...` request.
STABLE_INSPECT_FIELDS = ("uuid", "name", "port", "actual", "stage", "desired",
                         "data", "log_path", "started_at", "stopped_at",
                         "tcp", "ssh_ready", "note")
EPHEMERAL_INSPECT_FIELDS = ("pid", "rootfs", "registry")
INSPECT_FIELDS = STABLE_INSPECT_FIELDS + EPHEMERAL_INSPECT_FIELDS


def valid_name(name):
    """A name is an identity (CLI target, guest hostname), not free-form text.
    Pure digits are refused so a port number can never be mistaken for one."""
    return isinstance(name, str) and NAME_RE.fullmatch(name) is not None and \
        name[-1] not in ".-" and not name.isdigit()


def require_name(name):
    if not valid_name(name):
        raise ApiError(400, "name must be 1-63 chars: [A-Za-z0-9]"
                            "[A-Za-z0-9._-]*, no leading/trailing . or -",
                       code="invalid_name",
                       hint="用字母或数字开头；纯数字会被当成端口，不能用做名字")
    return name


def now_iso():
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime())


VOLUMES_SUBDIR = "volumes"
CRED_SUBDIR = "supervisor"


def default_data_root():
    """Where durable guest data lives, outside every release tree.

    A release tree is a build artifact that gets replaced (design §4.1), and its
    runtime/ already goes with it - an instance's rootfs, run directory and
    database are all per-release. Data a guest must find again after its core is
    destroyed cannot live there, so it does not: it lives in the user's own data
    directory, where a second host account cannot read it either."""
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    else:
        base = os.environ.get("XDG_DATA_HOME") or os.path.join(
            os.path.expanduser("~"), ".local", "share")
    return os.path.join(base, "rvvm-supervisor")


def stable_db_path(data_root):
    """State lives beside the data volumes, not inside a replaceable release."""
    return os.path.join(data_root, "supervisor.db")


def stable_cred_dir(data_root):
    """Credentials live beside the DB and volumes for the same reason: a
    release tree is a replaceable build artifact, and a token or an ssh key
    tied to it changes the moment a new tree is published."""
    return os.path.join(data_root, CRED_SUBDIR)


def stable_token_path(data_root):
    return os.path.join(stable_cred_dir(data_root), "token")


def stable_key_paths(data_root):
    key = os.path.join(stable_cred_dir(data_root), "id_ed25519")
    return key, key + ".pub"


def console_creationflags():
    """Keep helper processes silent on Windows.

    start_service.py detaches the daemon, so the daemon has no console. A
    console child spawned from it (ssh, ssh-keygen, ...) would otherwise make
    Windows allocate a fresh console window - one OpenSSH window per web
    terminal. CREATE_NO_WINDOW is a host-side detail; it does not touch the
    guest or the auth path.
    """
    return 0x08000000 if os.name == "nt" else 0


def ensure_cred_dir(data_root):
    d = stable_cred_dir(data_root)
    os.makedirs(d, exist_ok=True)
    try:
        os.chmod(d, 0o700)
    except OSError:
        pass
    return d


def migrate_legacy_file(legacy, target, label):
    """Copy a credential from the daemon's old release-local home once.

    The value is preserved, not regenerated: clients may already hold the
    token, and live instances already have this ssh key's public half in their
    own auth.pub. The old file is left in place as a rollback path."""
    if os.path.exists(target) or not os.path.isfile(legacy):
        return False
    ensure_cred_dir(os.path.dirname(os.path.dirname(target)))
    shutil.copyfile(legacy, target)
    try:
        os.chmod(target, 0o600)
    except OSError:
        pass
    log_line("migrated %s to data-root: %s" % (label, target))
    return True


def ensure_stable_token(data_root, release, explicit=""):
    """Return (token, source). Explicit --token stays the caller's own and
    never writes a file the CLI might mistake for the daemon's token."""
    if explicit:
        return explicit, "set"
    target = stable_token_path(data_root)
    legacy = os.path.join(release, "runtime", "supervisor", "token")
    moved = migrate_legacy_file(legacy, target, "token")
    if not os.path.isfile(target):
        ensure_cred_dir(data_root)
        fd = os.open(target, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(secrets.token_urlsafe(32) + "\n")
        try:
            os.chmod(target, 0o600)
        except OSError:
            pass
        with open(target, "r", encoding="utf-8") as f:
            return f.read().strip(), "data-root token (generated)"
    with open(target, "r", encoding="utf-8") as f:
        token = f.read().strip()
    if not token:
        raise RuntimeError("empty token file: %s" % target)
    return token, "data-root token%s" % (" (migrated)" if moved else "")


def migrate_legacy_db(release, target):
    """One-time move of the old per-release DB into the stable data root."""
    legacy = os.path.join(release, "runtime", "supervisor", "supervisor.db")
    if os.path.abspath(legacy) == os.path.abspath(target) or \
            not os.path.isfile(legacy) or os.path.exists(target):
        return
    os.makedirs(os.path.dirname(target), exist_ok=True)
    source = sqlite3.connect(legacy)
    dest = sqlite3.connect(target)
    try:
        source.backup(dest)
    finally:
        dest.close()
        source.close()


def volume_slug(label):
    """The human half of a volume directory name, never the whole name.

    A label is reusable the moment its instance is stopped (design §6.1), so a
    directory named after the label alone would hand the next instance with that
    name the previous one's database. The uuid in new_data_dir() is what makes
    it a different directory; this is only the part a person reads."""
    out = "".join(c if (c.isalnum() or c in "._-") else "-"
                  for c in (label or "").strip())
    return out.strip(".-")[:40] or "inst"


def dir_size(path):
    """Bytes under @path, for reporting occupancy. Not a quota: hostfs offers no
    way to enforce one, so this is the number an operator gets instead of a
    lie in `df` (which reports a fixed guest budget)."""
    total = 0
    for root, _dirs, files in os.walk(path):
        for name in files:
            try:
                total += os.path.getsize(os.path.join(root, name))
            except OSError:
                pass
    return total


def remove_tree(path):
    """Delete a tree, returning the names a lock kept.

    `shutil.rmtree(..., ignore_errors=True)` turns one held file (a log a user
    tails, a scanner) into a silent no-op, which is how `us rm --purge` came to
    report success while the volume was still on disk. Collect the failed
    entries instead, relative to the tree, so the caller can say what to stop."""
    failures = []

    def on_error(_func, name, _exc):
        try:
            rel = os.path.relpath(name, path)
        except (TypeError, ValueError):
            rel = os.path.basename(name)
        if rel == ".":
            return  # the tree itself: the caller checks whether it survived
        if rel not in failures:
            failures.append(rel)

    try:
        shutil.rmtree(path, onerror=on_error)
    except OSError as e:
        rel = os.path.basename(path) or str(e)
        if rel not in failures:
            failures.append(rel)
    return failures


def valid_volume_name(name):
    """A volume is one directory directly under the data root's volumes/."""
    return (isinstance(name, str) and bool(name) and name not in (".", "..")
            and name == name.strip() and os.path.basename(name) == name
            and "\\" not in name and "/" not in name)


def file_identity(st):
    """Stable-enough id for cursor resets: dev:ino, or ctime when ino is 0.

    Clients send it back so a rotated/replaced file is detected instead of
    being read from a stale offset. ctime is the fallback for filesystems that
    report no inode (some network shares on Windows)."""
    if st.st_ino:
        return "%x-%x" % (st.st_dev, st.st_ino)
    return "t%x" % st.st_ctime_ns


BUNDLE_NEEDS = ("rootfs.tar.gz", "system.tar.gz", "apps.tar.gz")


def core_binary(release):
    """rvvm_ash inside a release tree, .exe spelling first."""
    exe = os.path.join(release, "rvvm_ash_x86_64.exe")
    return exe if os.path.isfile(exe) else os.path.join(release, "rvvm_ash")


def release_missing(release):
    """What keeps this tree from booting an instance: the core binary, or one of
    the bundle archives it unpacks at startup.

    A build tree - `make bin` into a scratch BUILDDIR, or a debug tree - has the
    binary but no bundle. Picking one used to look like a start that silently
    failed 25 seconds later ("no live core"), while the actual cause was a
    directory choice nobody could see. Now a tree either has all four pieces or
    it is skipped with the reason."""
    missing = []
    if not os.path.isfile(os.path.join(release, "rvvm_ash_x86_64.exe")) and \
            not os.path.isfile(os.path.join(release, "rvvm_ash")):
        missing.append("rvvm_ash")
    for name in BUNDLE_NEEDS:
        if not os.path.isfile(os.path.join(release, "bundle", name)):
            missing.append("bundle/" + name)
    return missing


def find_release_dir(explicit):
    """The release tree holding rvvm_ash / vp *and* the bundle an instance boots
    from. Explicit wins and is validated; otherwise every release.* directory is
    checked and the one with the newest core binary wins, so a freshly built
    tree is the one picked - never a half-built one that only looks usable."""
    if explicit:
        full = os.path.abspath(explicit)
        missing = release_missing(full)
        if missing:
            raise SystemExit("supervisor: %s cannot run instances: missing %s"
                             % (full, ", ".join(missing)))
        return full
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(os.path.dirname(here))
    usable, skipped = [], []
    for name in sorted(os.listdir(repo)):
        full = os.path.join(repo, name)
        if not (name.startswith("release.") and os.path.isdir(full)):
            continue
        missing = release_missing(full)
        if missing:
            skipped.append((name, missing))
            continue
        usable.append(full)
    if not usable:
        lines = ["supervisor: no release.* tree under %s can run instances" % repo]
        for name, missing in skipped:
            lines.append("  %s: missing %s" % (name, ", ".join(missing)))
        if not skipped:
            lines.append("  (no release.* directory at all - build one, or pass --release)")
        raise SystemExit("\n".join(lines))
    usable.sort(key=lambda p: -os.path.getmtime(core_binary(p)))
    chosen = usable[0]
    if len(usable) > 1:
        log_line("release trees: %s -> using %s (newest rvvm_ash; each tree keeps "
                 "its own runtime/ and database)"
                 % (", ".join(os.path.basename(p) for p in usable),
                    os.path.basename(chosen)))
    if skipped:
        log_line("release trees skipped: %s"
                 % "; ".join("%s (missing %s)" % (name, ", ".join(missing))
                             for name, missing in skipped))
    return chosen


def probe_daemon(host, port, timeout=2.0):
    """Who already answers on this bind address, or None.

    Two daemons on one port is not a modelling problem, it is a data problem:
    SO_REUSEADDR lets the second bind while the first is listening, requests
    land on either one, and each keeps its own database - so `stop` works half
    the time and two `list` calls disagree. Refusing to start is the cheap
    guard; the message names the daemon that holds the port."""
    url = "http://%s:%d/api/health" % (host, port)
    try:
        with urllib.request.urlopen(url, timeout=timeout) as r:
            info = json.loads(r.read().decode("utf-8", "replace"))
        return "daemon %s, release %s" % (info.get("version", "?"),
                                          info.get("release", "?"))
    except urllib.error.HTTPError as e:
        # Something answers, it just wants a token we do not have.
        return "HTTP %d (token required)" % e.code
    except Exception:
        return None


def exe_path(release, stem):
    """rvvm_ash / vp inside the release tree, .exe spelling first."""
    for name in (stem + "_x86_64.exe", stem + "_x86_64", stem + ".exe", stem):
        p = os.path.join(release, name)
        if os.path.isfile(p):
            return p
    raise SystemExit("supervisor: %s not found in %s" % (stem, release))


# ---------------------------------------------------------------- pid liveness

def pid_alive(pid):
    if not pid or pid <= 0:
        return False
    if os.name == "nt":
        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not h:
            return False
        try:
            code = ctypes.c_ulong()
            if not k32.GetExitCodeProcess(h, ctypes.byref(code)):
                return False
            return code.value == STILL_ACTIVE
        finally:
            k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True  # exists, owned by someone else


def pid_terminate(pid):
    """Ask once, then force. Returns when the pid is gone (or best effort)."""
    if os.name == "nt":
        PROCESS_TERMINATE = 0x0001
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(PROCESS_TERMINATE, False, pid)
        if h:
            k32.TerminateProcess(h, 1)
            k32.CloseHandle(h)
    else:
        import signal
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            return
        deadline = time.time() + 5
        while time.time() < deadline and pid_alive(pid):
            time.sleep(0.2)
        if pid_alive(pid):
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def core_exit_hint(rc):
    """What an exit code says about a core that never became ready.

    A core's own vocabulary is ASH_EXIT_* (64-70, src/virtpass/win32-host/
    ash_core.h); a small foreign code means it left before ash_serve() decided
    anything. On Windows an access-denied termination is the usual shape of a
    process a host-side guard ended right after CreateProcess - the core never
    ran a line, so its log is empty and the guest's rootfs was never touched."""
    if rc is None:
        return "用 us logs <name|uuid> 查看该实例的最近输出"
    if os.name == "nt" and rc == 5:
        return ("退出码 5 是 ERROR_ACCESS_DENIED：进程创建后被宿主侧（沙箱/"
                "安全软件）终止，core 自身没有执行到任何代码。确认 daemon 是在"
                "当前会话里启动的，或改用后台任务方式起 daemon")
    if os.name == "nt" and rc >= 0xC0000000:
        return ("退出码 0x%08X 是 Windows 异常终止；用 us logs <name|uuid> "
                "查看该实例的最近输出" % rc)
    return "用 us logs <name|uuid> 查看该实例的最近输出（退出码 %d）" % rc


def tcp_open(port, timeout=1.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        return s.connect_ex(("127.0.0.1", port)) == 0
    finally:
        s.close()


# ---------------------------------------------------------------- core registry

CORE_RE = re.compile(r"^\d+\.core$")


def cores_dir(release):
    return os.path.join(release, "runtime", "cores")


def read_core(path):
    """Parse the key=value registry file a core writes for itself."""
    out = {}
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if "=" in line:
                    k, v = line.rstrip("\r\n").split("=", 1)
                    out[k.strip()] = v.strip()
    except OSError:
        pass
    return out


def core_snapshot(release):
    """port -> {pid, shell, endpoint, alive} for every registry file."""
    snap = {}
    d = cores_dir(release)
    if not os.path.isdir(d):
        return snap
    for name in os.listdir(d):
        if not CORE_RE.match(name):
            continue
        port = int(name.split(".")[0])
        fields = read_core(os.path.join(d, name))
        try:
            pid = int(fields.get("pid", "0"))
        except ValueError:
            pid = 0
        snap[port] = {
            "pid": pid,
            "shell": fields.get("shell", ""),
            "endpoint": fields.get("endpoint", ""),
            "alive": pid_alive(pid),
        }
    return snap


def public_core(info):
    """What an API client may know about a core: no host endpoint path.

    The registry's endpoint is a host path (the socket/session endpoint), and
    the pid is host metadata. The API is the daemon's admin surface, but it is
    still reachable from the guest's loopback (the guest shares the host
    network stack), so the token and this projection are two layers, not one."""
    if not info:
        return None
    return {
        "pid": info.get("pid", 0),
        "shell": info.get("shell", ""),
        "alive": bool(info.get("alive")),
    }


# ---------------------------------------------------------------- token
#
# Token creation now lives with the other data-root credentials above: the
# release tree is a build artifact and must not decide which token a daemon
# uses. See ensure_stable_token().


# ---------------------------------------------------------------- database

class DB:
    def __init__(self, path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        self.conn = sqlite3.connect(path, check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        self.conn.execute("PRAGMA journal_mode=WAL")
        self.conn.execute("PRAGMA busy_timeout=5000")
        self.conn.executescript("""
        CREATE TABLE IF NOT EXISTS instances (
            port       INTEGER PRIMARY KEY,
            uuid       TEXT UNIQUE,
            label      TEXT,
            desired    TEXT NOT NULL,   -- running | stopped
            actual     TEXT NOT NULL,   -- starting | running | failed |
                                        -- stopped | crashed | orphan
            rootfs     TEXT,            -- per-instance rootfs directory
            data       TEXT,            -- this instance's /persist host directory
            pid        INTEGER,
            started_at TEXT,
            stopped_at TEXT,
            log_path   TEXT,
            note       TEXT,
            stage      TEXT            -- transient: preparing/core_started/
                                       -- waiting_ready/done/failed
        );
        CREATE TABLE IF NOT EXISTS events (
            id     INTEGER PRIMARY KEY AUTOINCREMENT,
            ts     TEXT NOT NULL,
            port   INTEGER,
            kind   TEXT NOT NULL,
            detail TEXT
        );
        CREATE TABLE IF NOT EXISTS meta (
            key   TEXT PRIMARY KEY,
            value TEXT
        );
        """)
        self._migrate()

    def _migrate(self):
        """Columns added after the first release. SQLite has no "add column if
        missing", so the table is asked first: a database written by an older
        daemon keeps every row and gains the column as NULL."""
        have = {row["name"] for row in
                self.conn.execute("PRAGMA table_info(instances)")}
        # SQLite cannot ALTER TABLE ... ADD COLUMN UNIQUE. A fresh table gets
        # the constraint inline; an old one gets a plain column, generated
        # values, then a unique index.
        for column, decl in (("data", "TEXT"), ("uuid", "TEXT"),
                             ("stage", "TEXT")):
            if column not in have:
                self.conn.execute("ALTER TABLE instances ADD COLUMN %s %s"
                                  % (column, decl))
        for row in self.conn.execute(
                "SELECT port FROM instances WHERE uuid IS NULL OR uuid=''"
                ).fetchall():
            self.conn.execute("UPDATE instances SET uuid=? WHERE port=?",
                              (uuid.uuid4().hex, row["port"]))
        try:
            self.conn.execute("CREATE UNIQUE INDEX IF NOT EXISTS instances_uuid "
                              "ON instances(uuid)")
        except sqlite3.IntegrityError:
            pass
        self.conn.commit()

    def event(self, port, kind, detail=""):
        self.conn.execute(
            "INSERT INTO events(ts, port, kind, detail) VALUES(?,?,?,?)",
            (now_iso(), port, kind, detail))
        self.conn.commit()
        log_line("event port=%s kind=%s %s" % (port, kind, detail))

    def instances(self):
        return self.conn.execute(
            "SELECT * FROM instances ORDER BY port").fetchall()

    def instance(self, port):
        return self.conn.execute(
            "SELECT * FROM instances WHERE port=?", (port,)).fetchone()

    def set(self, port, **kw):
        cols = ",".join(k + "=?" for k in kw)
        self.conn.execute("UPDATE instances SET " + cols + " WHERE port=?",
                          (*kw.values(), port))
        self.conn.commit()

    def insert(self, **kw):
        kw.setdefault("uuid", uuid.uuid4().hex)
        keys = ",".join(kw)
        marks = ",".join("?" for _ in kw)
        self.conn.execute("INSERT INTO instances(" + keys + ") VALUES(" +
                          marks + ")", tuple(kw.values()))
        self.conn.commit()

    def delete(self, port):
        self.conn.execute("DELETE FROM instances WHERE port=?", (port,))
        self.conn.commit()

    def meta_get(self, key, default=None):
        row = self.conn.execute("SELECT value FROM meta WHERE key=?",
                                (key,)).fetchone()
        return row["value"] if row else default

    def meta_set(self, key, value):
        self.conn.execute(
            "INSERT INTO meta(key, value) VALUES(?,?) "
            "ON CONFLICT(key) DO UPDATE SET value=excluded.value",
            (key, str(value)))
        self.conn.commit()


# ---------------------------------------------------------------- supervisor

class Supervisor:
    def __init__(self, release, db, grace=STARTING_GRACE_S, data_root=None):
        self.release = os.path.abspath(release)
        self.db = db
        self.grace = grace
        self.port_lock = threading.Lock()
        self.ash = exe_path(self.release, "rvvm_ash")
        self.sup_dir = os.path.join(self.release, "runtime", "supervisor")
        os.makedirs(self.sup_dir, exist_ok=True)
        # Durable data is deliberately NOT under the release tree: see
        # default_data_root(). An explicit --data-root overrides the location but
        # not the reason.
        self.data_root = os.path.abspath(data_root or default_data_root())
        self.volumes_dir = os.path.join(self.data_root, VOLUMES_SUBDIR)
        os.makedirs(self.volumes_dir, exist_ok=True)
        # Credentials are prepared only after the duplicate-daemon probe in
        # main(): a second start must not create or migrate files for a daemon
        # that is already serving. start()/ssh_args() require this to have run.
        self.ssh_key = ""
        self.ssh_pub = ""

    def ensure_ssh_key(self):
        """One daemon-owned ed25519 pair in the data root: the private key is
        what the daemon uses to reach instances. The public half is written
        into each instance's own run directory by start(), where vpshhd plants
        it for root and switches tinysshd to publickey auth. Without auth.pub
        the guest keeps the dev none-auth behaviour."""
        key, pub = stable_key_paths(self.data_root)
        ensure_cred_dir(self.data_root)
        legacy_key = os.path.join(self.sup_dir, "id_ed25519")
        legacy_pub = legacy_key + ".pub"
        migrate_legacy_file(legacy_key, key, "instance ssh key")
        if os.path.isfile(legacy_pub):
            migrate_legacy_file(legacy_pub, pub, "instance ssh public key")
        if not os.path.isfile(key):
            subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-q",
                            "-f", key], check=True,
                           creationflags=console_creationflags())
            log_line("generated instance ssh key %s" % key)
        if not os.path.isfile(pub):
            with open(key, "rb") as fin, open(pub, "wb") as fout:
                subprocess.run(["ssh-keygen", "-y", "-P", "", "-f", key],
                               check=True, stdout=fout,
                               stderr=subprocess.DEVNULL,
                               creationflags=console_creationflags())
            log_line("rebuilt instance ssh public key %s" % pub)
        for path in (key, pub):
            try:
                os.chmod(path, 0o600)
            except OSError:
                pass
        self.ssh_key, self.ssh_pub = key, pub
        return key, pub

    def run_dir(self, port):
        """<release>/runtime/run/<port>: this instance's /run/vpsessiond."""
        return os.path.join(self.release, "runtime", "run", str(port))

    def ensure_run_dir(self, port):
        d = self.run_dir(port)
        os.makedirs(d, exist_ok=True)
        return d

    def write_auth_pub(self, run_dir):
        """Drop the public half into the instance's run directory. The comment
        is stripped: tinysshd matches algorithm + base64 only."""
        with open(self.ssh_pub, "r", encoding="utf-8") as f:
            publine = f.read().strip().split()
        with open(os.path.join(run_dir, "auth.pub"), "w",
                  encoding="utf-8", newline="\n") as f:
            f.write("%s %s\n" % (publine[0], publine[1]))

    def ssh_args(self, port):
        """Common ssh spelling for reaching instance <port>: key auth,
        no host-key prompts, a pty for interactive sessions (-tt)."""
        known_hosts = "NUL" if os.name == "nt" else "/dev/null"
        return ["ssh", "-tt", "-i", self.ssh_key,
                "-o", "StrictHostKeyChecking=no",
                "-o", "UserKnownHostsFile=" + known_hosts,
                "-o", "BatchMode=yes",
                "-o", "ConnectTimeout=10",
                "-p", str(port), "root@127.0.0.1"]

    # -- reconcile ---------------------------------------------------------

    def reconcile(self):
        """Align DB rows with the core registry. Returns the instance list."""
        snap = core_snapshot(self.release)
        seen = set()
        for row in self.db.instances():
            port = row["port"]
            live = port in snap and snap[port]["alive"]
            if row["actual"] in ("starting", "running"):
                if live:
                    if row["actual"] == "starting" or row["pid"] != snap[port]["pid"]:
                        self.db.set(port, actual="running",
                                    pid=snap[port]["pid"], stage="done")
                    seen.add(port)
                else:
                    # Starting up? The grace window is the register's own
                    # convention: a core writes its file late on purpose.
                    fresh = row["started_at"] and \
                        row["actual"] == "starting" and \
                        self._starting_age_s(row) < self.grace
                    if fresh:
                        seen.add(port)
                        continue
                    self.db.set(port, actual="crashed", pid=None,
                                stopped_at=now_iso(), stage="failed")
                    self.db.event(port, "crashed",
                                  "core registry gone or pid dead")
                    self.drop_ready(port)
            elif row["actual"] in ("crashed", "stopped", "failed", "orphan"):
                if live:
                    # A stopped record with a live core means someone started
                    # it outside the daemon: report, do not kill.
                    self.db.set(port, actual="orphan",
                                pid=snap[port]["pid"], stage=None)
                    self.db.event(port, "orphan",
                                  "live core outside the daemon")
                    seen.add(port)
                elif port in snap:
                    # Stale registry file for a dead pid: reclaim it, the C
                    # side would do the same on its next --serve.
                    try:
                        os.remove(os.path.join(cores_dir(self.release),
                                               "%d.core" % port))
                    except OSError:
                        pass
        for port, info in snap.items():
            if port in seen:
                continue
            if not info["alive"]:
                try:
                    os.remove(os.path.join(cores_dir(self.release),
                                           "%d.core" % port))
                except OSError:
                    pass
                continue
            name = "orphan-%d" % port
            if any((r["label"] or "") == name for r in self.db.instances()):
                name = "orphan-%s" % uuid.uuid4().hex[:8]
            self.db.insert(port=port, label=name, desired="running",
                           actual="orphan", rootfs=None, pid=info["pid"],
                           started_at=now_iso(),
                           log_path=self.log_path(port), note=info["shell"])
            self.db.event(port, "orphan", "registered core without DB row")
        return self.listing()

    def _starting_age_s(self, row):
        try:
            t = time.mktime(time.strptime(row["started_at"],
                                          "%Y-%m-%dT%H:%M:%S"))
            return time.time() - t
        except (ValueError, TypeError):
            return 0

    def log_path(self, port):
        return os.path.join(self.sup_dir, "%d.log" % port)

    # -- readiness ---------------------------------------------------------

    def ready_path(self, port):
        """Where the guest's ssh listener says it is up. Each instance mounts
        its own run directory at /run/vpsessiond, so this is
        runtime/run/<port>/<port>.ready; vpshhd's marker is visible here the
        moment listen() succeeded - no TCP probe, no guessing from the registry
        (which appears before the guest has even booted)."""
        return os.path.join(self.run_dir(port), "%d.ready" % port)

    def legacy_ready_path(self, port):
        """The pre-per-instance shared marker, still checked for an instance
        started by an older daemon (and removed on the next start/stop)."""
        return os.path.join(self.release, "runtime", "run", "%d.ready" % port)

    def ready_present(self, port):
        return os.path.isfile(self.ready_path(port)) or \
            os.path.isfile(self.legacy_ready_path(port))

    def drop_ready(self, port):
        for path in (self.ready_path(port), self.legacy_ready_path(port)):
            try:
                os.remove(path)
            except OSError:
                pass

    def wait_ready(self, port, started_at, proc=None):
        """("ready"|"dead"|"timeout", pid, rc). The marker is the answer; a live
        core with no marker after READY_FALLBACK_S falls back to a TCP connect,
        logged, so an older guest still works instead of failing the start.

        Liveness is the spawned process's own exit status, not just its pid: a
        pid alone cannot tell "never ran" from "still booting", and it drops the
        one number that says why a start failed (see core_exit_hint)."""
        deadline = started_at + self.grace
        seen_pid = None
        while time.time() < deadline:
            time.sleep(0.25)
            rc = proc.poll() if proc is not None else None
            info = core_snapshot(self.release).get(port)
            if info and info["alive"]:
                seen_pid = info["pid"]
                if self.ready_present(port):
                    return "ready", seen_pid, None
                if time.time() - started_at >= READY_FALLBACK_S and tcp_open(port):
                    log_line("port %d: ssh answers but no readiness marker - "
                             "guest predates it? using the TCP probe" % port)
                    return "ready", seen_pid, None
            elif info is not None:
                # The registry is there and its pid is gone: the core died.
                return "dead", seen_pid, rc
            elif proc is not None and rc is not None and \
                    time.time() - started_at > 1.0:
                # Exited before it ever wrote a registry file.
                return "dead", seen_pid, rc
        return "timeout", seen_pid, (proc.poll() if proc is not None else None)

    # -- listing -----------------------------------------------------------

    def public_instance(self, item, diagnostic=False):
        """The API view of a row: no absolute host paths.

        rootfs/log_path are useful to the daemon, not to a client that could be
        the guest itself. The basenames keep diagnostics identifiable; the full
        paths stay in the database and the daemon's own log. PID and the
        per-start rootfs basename are hidden from default views because they
        change on every restart - explicit inspect fields still expose them."""
        item = dict(item)
        for key in ("rootfs", "log_path", "data"):
            if item.get(key):
                item[key] = os.path.basename(item[key])
        item["registry"] = public_core(item.get("registry"))
        note = item.get("note")
        if note:
            item["note"] = note.replace(self.release,
                                        os.path.basename(self.release))
        if not diagnostic:
            for key in EPHEMERAL_INSPECT_FIELDS:
                item.pop(key, None)
        return item

    def listing(self):
        snap = core_snapshot(self.release)
        out = []
        for row in self.db.instances():
            item = dict(row)
            item["tcp"] = tcp_open(row["port"]) if row["actual"] in (
                "starting", "running") else False
            item["ssh_ready"] = (row["actual"] == "running" and
                                 self.ready_present(row["port"]))
            item["registry"] = snap.get(row["port"])
            out.append(self.public_instance(item))
        return out

    def doctor(self):
        """Read-only checks with a next step for each problem.

        Safe to run while instances are live: no spawn/kill, no token value and
        no absolute host paths in the answer (a client may be the guest)."""
        checks = []

        def add(cid, title, status, detail, hint=""):
            checks.append({"id": cid, "title": title, "status": status,
                           "detail": detail, "hint": hint})

        missing = release_missing(self.release)
        add("release", "release 树",
            "fail" if missing else "ok",
            "缺 " + ", ".join(missing) if missing
            else os.path.basename(self.release) + " 可启动实例",
            "用 --release 指向完整树，或先构建 bundle" if missing else "")

        writable = os.access(self.volumes_dir, os.W_OK)
        vols = self.volumes()
        used = sum(v.get("bytes") or 0 for v in vols)
        add("data", "数据根",
            "ok" if writable else "fail",
            "%d 个卷，占 %.1f MiB（%s）" % (len(vols), used / 1048576.0,
                                          os.path.basename(self.data_root)),
            "" if writable else "检查数据根权限，或用 --data-root 指向可写目录")

        rows = self.reconcile()
        counts = {}
        for item in rows:
            counts[item["actual"]] = counts.get(item["actual"], 0) + 1
        unnamed = sum(1 for item in rows
                      if not valid_name(item.get("label") or ""))
        problems = ["%d %s" % (counts[k], k) for k in
                    ("failed", "crashed", "orphan") if counts.get(k)]
        if unnamed:
            problems.append("%d 未命名" % unnamed)
        add("instances", "实例",
            "warn" if problems else "ok",
            ", ".join(problems) if problems
            else "%d 个实例状态正常" % len(rows),
            "用 us list 查看；failed/crashed 先看日志，未命名先改名"
            if problems else "")

        return {"ok": all(c["status"] != "fail" for c in checks),
                "checks": checks,
                "summary": {"instances": len(rows), "volumes": len(vols),
                            "bytes": used}}

    # -- identity ----------------------------------------------------------

    def resolve(self, ref):
        """Turn a user-facing reference into a row. Ports are never selectors.
        uuid wins over name; a historical duplicate name requires the uuid."""
        if not isinstance(ref, str) or not ref.strip():
            raise ApiError(400, "name or uuid is required")
        ref = ref.strip()
        if ref.isdigit() and len(ref) <= 5:
            raise ApiError(400, "a port number is not an instance reference; "
                                "use its name or uuid")
        rows = self.db.instances()
        for row in rows:
            if row["uuid"] == ref:
                return row
        matches = [r for r in rows if r["label"] == ref]
        if not matches:
            raise ApiError(404, "no instance named or uuided %r" % ref)
        if len(matches) > 1:
            raise ApiError(409, "name %r matches %d instances; use a uuid"
                           % (ref, len(matches)))
        return matches[0]

    def inspect(self, ref, fields=None):
        row = self.resolve(ref)
        item = self.public_instance(dict(row), diagnostic=True)
        item["name"] = item.pop("label", None)
        item["tcp"] = tcp_open(row["port"]) if row["actual"] in (
            "starting", "running") else False
        item["ssh_ready"] = (row["actual"] == "running" and
                             self.ready_present(row["port"]))
        if fields:
            unknown = [f for f in fields if f not in INSPECT_FIELDS]
            if unknown:
                raise ApiError(400, "unknown field(s): %s (available: %s)"
                               % (", ".join(unknown), ", ".join(INSPECT_FIELDS)))
            return {f: item.get(f) for f in fields}
        return {f: item.get(f) for f in STABLE_INSPECT_FIELDS}

    # -- port allocation ---------------------------------------------------

    def alloc_port(self, wanted=None):
        """Serialized: concurrent starts must never reserve the same port."""
        with self.port_lock:
            return self._alloc_port_unlocked(wanted)

    def _alloc_port_unlocked(self, wanted=None):
        snap = core_snapshot(self.release)
        if wanted is not None:
            if wanted in snap and snap[wanted]["alive"]:
                raise ApiError(409, "port %d holds a live core" % wanted)
            if tcp_open(wanted):
                raise ApiError(409, "port %d is in use by another process"
                               % wanted)
            return wanted
        high = self.db.meta_get("next_port", PORT_BASE)
        try:
            high = int(high)
        except (TypeError, ValueError):
            high = PORT_BASE
        port = max(high, PORT_BASE)
        while True:
            if port not in snap and not tcp_open(port, 0.3):
                self.db.meta_set("next_port", port + 1)
                return port
            port += 1

    # -- durable data ------------------------------------------------------

    def new_data_dir(self, label):
        """<data-root>/volumes/<label>-<uuid8>: one directory per instance.

        The label is the part a person reads in a listing; the uuid is what makes
        it a *new* directory. A label becomes reusable as soon as its instance is
        stopped, so a directory named after the label alone would hand the next
        instance with that name the previous owner's database - which is exactly
        the confusion this naming avoids."""
        d = os.path.join(self.volumes_dir,
                         "%s-%s" % (volume_slug(label), uuid.uuid4().hex[:8]))
        os.makedirs(d, exist_ok=True)
        return d

    def claim_data_dir(self, data_dir):
        """Take the sidecar lock beside a durable directory.

        Two cores must never write one directory: SQLite's record locks are
        emulator-owned and do not travel between core processes
        (docs/fix-fcntl-record-locks.md), so a second writer would corrupt what
        the first is writing without either noticing. The lock lives beside the
        directory rather than inside it, where a guest could delete its own.

        The lock names the daemon, not the core: the daemon is what knows which
        instance holds the directory, and one daemon serves all instances. A
        lock left by a daemon that is gone is taken over."""
        lock = data_dir + ".lock"
        holder = 0
        try:
            with open(lock, "r", encoding="utf-8") as f:
                holder = int(f.read().strip() or 0)
        except (OSError, ValueError):
            holder = 0
        if holder and holder != os.getpid() and pid_alive(holder):
            raise ApiError(409, "data directory %s is in use by pid %d"
                           % (os.path.basename(data_dir), holder))
        with open(lock, "w", encoding="utf-8", newline="\n") as f:
            f.write(str(os.getpid()))
        return lock

    def release_data_dir(self, data_dir):
        if data_dir:
            try:
                os.remove(data_dir + ".lock")
            except OSError:
                pass

    def volumes(self):
        """Every directory under the data root: name, occupancy, and the port
        currently attached to it. Names only - a client may be the guest, and
        host paths are not its business."""
        owner = {}
        for row in self.db.instances():
            if row["data"]:
                owner[os.path.basename(row["data"])] = row["port"]
        try:
            names = sorted(os.listdir(self.volumes_dir))
        except OSError:
            names = []
        out = []
        for name in names:
            full = os.path.join(self.volumes_dir, name)
            if not os.path.isdir(full):
                continue
            out.append({"name": name,
                        "bytes": dir_size(full),
                        "port": owner.get(name),
                        "locked": os.path.isfile(full + ".lock")})
        return out

    def remove_volume(self, name, yes=False):
        """Delete one durable directory that no instance record owns.

        `rm --purge` can only reach a volume while its instance row exists. A
        row deleted earlier (or by another release tree's daemon) leaves the
        directory behind with no handle to it, and `prune` is all-or-nothing;
        this is the targeted handle. Guest data is what disappears, so the dry
        run is the default and an attached volume is refused, not guessed at."""
        full = self.volume_dir_by_name(name)
        for row in self.db.instances():
            if row["data"] and os.path.basename(row["data"]) == name:
                raise ApiError(409, "volume %r belongs to the instance on port "
                                    "%d; us rm <name> removes both"
                               % (name, row["port"]))
        holder = 0
        try:
            with open(full + ".lock", "r", encoding="utf-8") as f:
                holder = int(f.read().strip() or 0)
        except (OSError, ValueError):
            holder = 0
        if holder and holder != os.getpid() and pid_alive(holder):
            raise ApiError(409, "volume %r is held by daemon pid %d"
                           % (name, holder))
        size = dir_size(full)
        if not yes:
            return {"name": name, "bytes": size, "removed": False,
                    "dry_run": True}
        blocked = remove_tree(full)
        self.release_data_dir(full)
        removed = not os.path.exists(full)
        self.db.event(None, "volume-rm", "name=%s removed=%s%s"
                      % (name, removed,
                         "" if removed else " blocked=%d" % len(blocked)))
        return {"name": name, "bytes": size, "removed": removed,
                "dry_run": False, "blocked": blocked}

    # -- names and files ----------------------------------------------------

    def rename(self, port, name):
        """Change the identity of an instance. The volume keeps its old basename
        on purpose: a name change must not look like a change of data owner."""
        require_name(name)
        row = self.db.instance(port)
        if not row:
            raise ApiError(404, "instance %d not found" % port)
        for other in self.db.instances():
            if other["port"] != port and (other["label"] or "") == name and \
                    other["actual"] in ("starting", "running"):
                raise ApiError(409, "name %r is already used by port %d"
                               % (name, other["port"]))
        self.db.set(port, label=name)
        self.db.event(port, "rename", "label=%s" % name)
        return {"port": port, "name": name}

    def volume_dir(self, port):
        row = self.db.instance(port)
        if not row or not row["data"]:
            raise ApiError(404, "instance %d has no data volume" % port)
        return os.path.realpath(row["data"])

    @staticmethod
    def volume_path(base, rel):
        """Resolve a client path strictly inside one volume. Names only cross
        the API boundary; absolute paths, '..' and symlinks out of the volume
        are rejected so the browser cannot read the rest of the host."""
        if not isinstance(rel, str) or "\x00" in rel or "\\" in rel or \
                rel.startswith("/") or re.match(r"^[A-Za-z]:", rel):
            raise ApiError(400, "bad path")
        parts = [p for p in rel.split("/") if p]
        if any(p in (".", "..") for p in parts):
            raise ApiError(400, "bad path")
        target = os.path.realpath(os.path.join(base, *parts))
        if target != base and not target.startswith(base + os.sep):
            raise ApiError(400, "path escapes the volume")
        return target

    def fs_list(self, port, rel=""):
        return self.fs_list_at(self.volume_dir(port), rel)

    def fs_read(self, port, rel):
        return self.fs_read_at(self.volume_dir(port), rel)

    def fs_raw(self, port, rel):
        return self.fs_raw_at(self.volume_dir(port), rel)

    # The volume is the resource; the instance above is only today's mount.
    # These take a base directory so an orphan volume (no instance row) is
    # reachable through the same code.

    def volume_dir_by_name(self, name):
        if not valid_volume_name(name):
            raise ApiError(400, "bad volume name")
        full = os.path.join(self.volumes_dir, name)
        if os.path.realpath(os.path.dirname(full)) != \
                os.path.realpath(self.volumes_dir):
            raise ApiError(400, "bad volume name")
        if not os.path.isdir(full):
            raise ApiError(404, "no volume named %r" % name)
        return os.path.realpath(full)

    def fs_list_at(self, base, rel=""):
        target = self.volume_path(base, rel)
        if not os.path.isdir(target):
            raise ApiError(404, "not a directory")
        entries = []
        for name in sorted(os.listdir(target)):
            full = os.path.join(target, name)
            if os.path.islink(full):
                continue
            kind = "dir" if os.path.isdir(full) else "file"
            try:
                size = os.path.getsize(full) if kind == "file" else 0
            except OSError:
                size = 0
            entries.append({"name": name, "type": kind, "size": size,
                            "path": "/".join([p for p in rel.split("/") if p]
                                             + [name])})
        return {"path": rel, "entries": entries}

    def fs_stat_at(self, base, rel):
        target = self.volume_path(base, rel)
        try:
            if os.path.islink(target):
                raise ApiError(404, "not a file")
            st = os.stat(target)
        except OSError:
            raise ApiError(404, "not a file")
        if not stat.S_ISREG(st.st_mode) and not stat.S_ISDIR(st.st_mode):
            raise ApiError(404, "not a file")
        return {"path": rel,
                "type": "dir" if stat.S_ISDIR(st.st_mode) else "file",
                "size": st.st_size if stat.S_ISREG(st.st_mode) else 0,
                "mtime": int(st.st_mtime),
                "file_id": file_identity(st)}

    def read_chunk_at(self, base, rel, offset=0, limit=FS_READ_LIMIT,
                      file_id=None):
        """One cursor read; the handle never outlives the call.

        A long-lived read handle is what makes `rm --purge` fail on Windows,
        so stream readers reopen on every poll instead of holding the file."""
        target = self.volume_path(base, rel)
        if os.path.islink(target) or not os.path.isfile(target):
            raise ApiError(404, "not a file")
        try:
            st = os.stat(target)
            size = st.st_size
            ident = file_identity(st)
            reset = bool(file_id) and file_id != ident
            try:
                offset = int(offset)
                limit = FS_READ_LIMIT if limit in (None, "") else int(limit)
            except (TypeError, ValueError):
                raise ApiError(400, "bad offset or limit")
            limit = max(1, min(limit, FS_STREAM_LIMIT))
            if offset < 0:
                offset = max(0, size + offset)
            if offset > size:
                reset = True
            if reset:
                offset = 0
            with open(target, "rb") as f:
                f.seek(offset)
                blob = f.read(limit)
        except ApiError:
            raise
        except (OSError, ValueError):
            raise ApiError(404, "not a file")
        return {"path": rel, "offset": offset, "next": offset + len(blob),
                "size": size, "file_id": ident, "reset": reset,
                "text": blob.decode("utf-8", "replace"),
                "binary": b"\x00" in blob}

    def tail_lines_at(self, base, rel, n):
        """The last @n lines, with the offset to continue following.

        Grows a window from the tail instead of reading the whole file: logs
        are the one thing here that can be hundreds of megabytes."""
        target = self.volume_path(base, rel)
        if os.path.islink(target) or not os.path.isfile(target):
            raise ApiError(404, "not a file")
        try:
            st = os.stat(target)
            size = st.st_size
            ident = file_identity(st)
            n = max(0, int(n))
            window = min(size, TAIL_WINDOW)
            while True:
                start = size - window
                with open(target, "rb") as f:
                    f.seek(start)
                    blob = f.read(window)
                lines = blob.splitlines(keepends=True)
                if start > 0:
                    # The first element is the tail of a line we did not read
                    # from its beginning; drop it rather than print half of it.
                    lines = lines[1:]
                if len(lines) >= n or start == 0 or window >= TAIL_WINDOW_MAX:
                    break
                window = min(size, window * 4, TAIL_WINDOW_MAX)
        except (OSError, ValueError):
            raise ApiError(404, "not a file")
        selected = lines[-n:] if n else []
        text = b"".join(selected)
        offset = size - len(text)
        return {"path": rel, "offset": offset, "next": size, "size": size,
                "file_id": ident, "reset": False,
                "text": text.decode("utf-8", "replace"),
                "binary": b"\x00" in text}

    def fs_read_at(self, base, rel, offset=None, limit=None):
        """No offset keeps the old preview behaviour (first 64 KiB, strict
        decode); an offset is a cursor read with reset/file_id."""
        if offset is None:
            target = self.volume_path(base, rel)
            if os.path.islink(target) or not os.path.isfile(target):
                raise ApiError(404, "not a file")
            size = os.path.getsize(target)
            with open(target, "rb") as f:
                blob = f.read(FS_READ_LIMIT + 1)
            truncated = len(blob) > FS_READ_LIMIT
            try:
                text = blob[:FS_READ_LIMIT].decode("utf-8")
                binary = False
            except UnicodeDecodeError:
                text = ""
                binary = True
            return {"path": rel, "text": text, "binary": binary,
                    "truncated": truncated, "size": size}
        return self.read_chunk_at(base, rel, offset, limit or FS_READ_LIMIT)

    def fs_raw_at(self, base, rel):
        target = self.volume_path(base, rel)
        if os.path.islink(target) or not os.path.isfile(target):
            raise ApiError(404, "not a file")
        if os.path.getsize(target) > FS_RAW_LIMIT:
            raise ApiError(413, "file is larger than %d bytes" % FS_RAW_LIMIT)
        with open(target, "rb") as f:
            return os.path.basename(target), f.read()

    def fs_write_at(self, base, rel, blob):
        """Write blob at rel inside the volume, creating parents. This is the
        write half of the volume API: clients deploy files without ever
        learning the host path (which is also what a remote daemon needs -
        there is no shared filesystem to write through)."""
        target = self.volume_path(base, rel)
        if os.path.isdir(target):
            raise ApiError(400, "path is a directory")
        parent = os.path.dirname(target)
        os.makedirs(parent, exist_ok=True)
        tmp = target + ".tmp-%d" % os.getpid()
        with open(tmp, "wb") as f:
            f.write(blob)
        os.replace(tmp, target)
        return {"path": rel, "size": len(blob)}

    def fs_delete_at(self, base, rel):
        """Remove one file, symlink, or empty directory inside the volume.
        Deploy cleanup is the use case; whole-volume removal stays on
        DELETE /api/volumes/<name>."""
        target = self.volume_path(base, rel)
        if os.path.realpath(target) == os.path.realpath(base):
            raise ApiError(400, "refusing to remove the volume root")
        try:
            st = os.lstat(target)
        except OSError:
            raise ApiError(404, "not found")
        if stat.S_ISDIR(st.st_mode) and not stat.S_ISLNK(st.st_mode):
            try:
                os.rmdir(target)
            except OSError:
                raise ApiError(409, "directory is not empty")
        else:
            os.remove(target)
        return {"path": rel, "deleted": True}

    @staticmethod
    def _archive_dest(base, rel, name):
        """Map one archive member name to a host path inside the volume, or
        None for entries that carry no file ('.', './', dir markers). Member
        names are normalized first: archives written on Windows may use '\\',
        and every resulting path still goes through volume_path's checks."""
        name = name.replace("\\", "/")
        while name.startswith("./"):
            name = name[2:]
        name = name.rstrip("/")
        if not name:
            return None
        dest_rel = (rel + "/" + name) if rel else name
        target = Supervisor.volume_path(base, dest_rel)
        if os.path.realpath(target) == os.path.realpath(base):
            return None
        return target

    @staticmethod
    def _archive_write(target, src):
        parent = os.path.dirname(target)
        os.makedirs(parent, exist_ok=True)
        tmp = target + ".tmp-%d" % os.getpid()
        with open(tmp, "wb") as out:
            shutil.copyfileobj(src, out, 1024 * 1024)
        os.replace(tmp, target)

    def fs_unpack_at(self, base, rel, blob):
        """Extract a .tar[.gz|.bz2|.xz] or .zip upload into rel inside the
        volume - the batch half of the write API, so a client ships a whole
        deploy tree in one request instead of one PUT per file.

        Every member name is validated before the first write, so a hostile
        archive is rejected whole rather than half-applied. Only regular
        files land on disk; links and devices are skipped and counted."""
        dest = self.volume_path(base, rel)
        if os.path.isfile(dest) or os.path.islink(dest):
            raise ApiError(400, "archive target is a file")

        def guard(members_with_size):
            if len(members_with_size) > ARCHIVE_MAX_MEMBERS:
                raise ApiError(413, "archive has too many members")
            if sum(size for _, size in members_with_size) > \
                    ARCHIVE_MAX_EXTRACTED:
                raise ApiError(413, "archive expands past the size limit")

        try:
            tf = tarfile.open(fileobj=io.BytesIO(blob), mode="r:*")
        except tarfile.TarError:
            tf = None
        if tf is not None:
            with tf:
                all_members = tf.getmembers()
                files = [m for m in all_members if m.isfile()]
                skipped = len(all_members) - len(files)
                guard([(m.name, m.size) for m in files])
                targets = []
                for m in files:
                    t = self._archive_dest(base, rel, m.name)
                    if t:
                        targets.append((m, t))
                written = 0
                for m, t in targets:
                    src = tf.extractfile(m)
                    if src is None:
                        continue
                    with src:
                        self._archive_write(t, src)
                    written += m.size
            return {"path": rel, "files": len(targets), "bytes": written,
                    "skipped": skipped}

        try:
            zf = zipfile.ZipFile(io.BytesIO(blob))
        except zipfile.BadZipFile:
            raise ApiError(400, "not a tar or zip archive")
        with zf:
            # is_dir() covers "name/" entries; the mode check drops unix
            # symlinks stored inside zips.
            infos = [i for i in zf.infolist()
                     if not i.is_dir() and
                     (i.external_attr >> 16) & 0o170000 != 0o120000]
            guard([(i.filename, i.file_size) for i in infos])
            targets = []
            for i in infos:
                t = self._archive_dest(base, rel, i.filename)
                if t:
                    targets.append((i, t))
            written = 0
            for i, t in targets:
                try:
                    with zf.open(i) as src:
                        self._archive_write(t, src)
                except (RuntimeError, zipfile.BadZipFile) as e:
                    raise ApiError(400, "unreadable archive member: %s" % e)
                written += i.file_size
        return {"path": rel, "files": len(targets), "bytes": written,
                "skipped": len(zf.infolist()) - len(infos)}

    def prune(self, yes=False):
        """Remove what no instance record refers to.

        Three kinds accumulate on their own: a rootfs directory after a crash
        (the row may have been deleted, or the daemon restarted between the two
        steps), a run directory whose instance is gone, and a durable volume that
        `rm` deliberately kept. The first two are build/run debris and cost
        nothing to delete; the third is guest data, which is why `rm` keeps it in
        the first place - so `yes` is the caller saying it out loud, and the dry
        run is the default.

        Answers names, never host paths (same rule as everything else the API
        returns)."""
        rows = self.db.instances()
        live_ports = {row["port"] for row in rows}
        kept_volumes = {os.path.basename(row["data"]) for row in rows if row["data"]}

        stale_roots = []
        roots_dir = os.path.join(self.release, "runtime", "roots")
        try:
            for name in sorted(os.listdir(roots_dir)):
                full = os.path.join(roots_dir, name)
                if not os.path.isdir(full):
                    continue
                # "<port>-<uuid8>": the port half says which row it belonged to.
                try:
                    port = int(name.split("-", 1)[0])
                except ValueError:
                    continue
                if port not in live_ports:
                    stale_roots.append((name, full))
        except OSError:
            pass

        stale_runs = []
        run_root = os.path.join(self.release, "runtime", "run")
        try:
            for name in sorted(os.listdir(run_root)):
                full = os.path.join(run_root, name)
                if not os.path.isdir(full) or not name.isdigit():
                    continue
                if int(name) not in live_ports:
                    stale_runs.append((name, full))
        except OSError:
            pass

        stale_volumes = []
        try:
            for name in sorted(os.listdir(self.volumes_dir)):
                full = os.path.join(self.volumes_dir, name)
                if not os.path.isdir(full) or name in kept_volumes:
                    continue
                # A lock held by a live daemon means another release tree's
                # daemon is serving this directory (data root is per user, not
                # per release). Its row is not in this database, so this one has
                # no business deleting it.
                holder = 0
                try:
                    with open(full + ".lock", "r", encoding="utf-8") as f:
                        holder = int(f.read().strip() or 0)
                except (OSError, ValueError):
                    holder = 0
                if holder and holder != os.getpid() and pid_alive(holder):
                    continue
                stale_volumes.append((name, full))
        except OSError:
            pass

        result = {"roots": [n for n, _ in stale_roots],
                  "runs": [n for n, _ in stale_runs],
                  "volumes": [n for n, _ in stale_volumes],
                  "removed": False}
        if not yes:
            return result
        failed = []
        for name, full in stale_roots:
            blocked = remove_tree(full)
            for suffix in (".modes", ".lock"):
                try:
                    os.remove(full + suffix)
                except OSError:
                    pass
            if os.path.exists(full):
                failed.append({"kind": "rootfs", "name": name,
                               "blocked": blocked})
        for _name, full in stale_runs:
            remove_tree(full)
        for name, full in stale_volumes:
            blocked = remove_tree(full)
            self.release_data_dir(full)
            if os.path.exists(full):
                failed.append({"kind": "volume", "name": name,
                               "blocked": blocked})
        result["removed"] = True
        result["failed"] = failed
        self.db.event(None, "prune", "roots=%d runs=%d volumes=%d failed=%d"
                      % (len(stale_roots), len(stale_runs),
                         len(stale_volumes), len(failed)))
        return result

    # -- lifecycle ---------------------------------------------------------

    def new_rootfs_dir(self, port):
        """One rootfs directory per instance: the bundle materializes here and
        the core's rootfs lock lives inside it, so instances on distinct
        directories never contend. <release>/runtime/roots/<port>-<uuid>."""
        d = os.path.join(self.release, "runtime", "roots",
                         "%d-%s" % (port, uuid.uuid4().hex[:8]))
        os.makedirs(d, exist_ok=True)
        return d

    def start_result(self, port, actual, failure=None):
        """What a caller needs to confirm and address the new instance.

        No PID here: it is a per-start diagnostic, not an id. Use uuid/name
        for every later call, and `inspect?fields=pid` when debugging."""
        row = self.db.instance(port)
        out = {"port": port, "actual": actual,
               "name": row["label"] if row else None,
               "uuid": row["uuid"] if row else None,
               "data": os.path.basename(row["data"])
                       if row and row["data"] else None}
        if actual == "failed":
            out["failure"] = failure or {
                "code": "start_failed", "message": "instance did not start",
                "hint": "用 us logs <name|uuid> 查看该实例的日志"}
        return out

    def start(self, port, label=None, memfs=False, data=None):
        require_name(label)
        if memfs:
            raise ApiError(400, "memfs mode is broken (guest exits 1); "
                           "see issues/INDEX.md")
        missing = release_missing(self.release)
        if missing:
            # Say why, instead of starting a process that cannot boot and
            # leaving a "failed" row 25 seconds later. The release is named by
            # its basename: the API answer must not carry a host path.
            raise ApiError(500, "release %s cannot run instances: missing %s"
                           % (os.path.basename(self.release),
                              ", ".join(missing)),
                           code="release_incomplete",
                           hint="用 --release 指向含 rvvm_ash 与 "
                                "bundle/{rootfs,system,apps}.tar.gz 的完整树，或先构建 bundle")
        if label:
            # A label is how a client names an instance ("vm --label web"), so
            # it has to pick exactly one machine - live or stopped. A stopped
            # row with the same name used to be ignored, which quietly produced
            # a second row with that label and no data volume: `list` then shows
            # two identical names and `us stop web` picks one of them.
            for row in self.db.instances():
                if row["port"] == port or (row["label"] or "") != label:
                    continue
                if row["actual"] in ("starting", "running"):
                    raise ApiError(409, "label %r is already used by port %d"
                                   % (label, row["port"]),
                                   code="name_taken",
                                   hint="停掉旧实例后用 restart 复用，或换一个名字")
                raise ApiError(409, "label %r belongs to a stopped instance "
                                    "on port %d" % (label, row["port"]),
                               code="name_reused",
                               hint="用 us restart %s 复用原实例（同端口、同数据卷）；"
                                    "要一台全新的机器，先 us rm %s 或换一个名字"
                                    % (label, label))
        logp = self.log_path(port)
        rootfs = self.new_rootfs_dir(port)
        # The durable directory. A restart of this instance (same port, row
        # already there) keeps the directory its row names - that is what makes
        # stop/start a restart rather than a new machine. A new instance gets a
        # fresh <label>-<uuid>, so reusing a label is not reusing its data.
        previous = self.db.instance(port)
        data_dir = previous["data"] if previous and previous["data"] else None
        if not data_dir and data:
            data_dir = self.new_data_dir(data)
        if data_dir:
            self.claim_data_dir(data_dir)
        # One run directory per instance: auth.pub, the readiness marker and the
        # guest's vpshhd/tinysshd logs go here and are mounted at
        # /run/vpsessiond. A shared directory let one guest read or overwrite
        # another instance's state.
        try:
            run_dir = self.ensure_run_dir(port)
            self.write_auth_pub(run_dir)
        except OSError:
            raise ApiError(500, "could not prepare the instance run directory",
                           code="run_dir_unwritable",
                           hint="检查 release 树的 runtime/run/ 是否可写；"
                                "换一个有写权限的 release 树")
        # Whatever is in this instance's directory belongs to a previous run,
        # never to the one about to boot (the legacy shared marker too).
        self.drop_ready(port)
        env = dict(os.environ)
        env["RVVM_LOG_FILE"] = logp
        guest_name = label_to_hostname(label)
        if guest_name:
            # The guest calls itself what the user called the instance:
            # `us start web` boots a machine whose prompt and uname -n say "web".
            env["RVVM_HOSTNAME"] = guest_name
        argv = [self.ash, "--serve", "--port", str(port),
                "--rootfs", rootfs, "--run-dir", run_dir]
        if data_dir:
            # Mounted by the core at /persist; the guest's / is rebuilt from the
            # bundle every start, so this is the only path that survives it.
            argv += ["--data-dir", data_dir]
        flags = 0
        kwargs = {}
        if os.name == "nt":
            DETACHED_PROCESS = 0x00000008
            CREATE_NEW_PROCESS_GROUP = 0x00000200
            flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP
            kwargs["creationflags"] = flags
            kwargs["stdin"] = subprocess.DEVNULL
        else:
            kwargs["start_new_session"] = True
        # Every run gets a fresh log: this file is what `us logs` shows, and
        # appending means a restarted instance's output is buried under the
        # previous run's - the reader cannot tell which lines are current.
        # One previous run is kept beside it as <port>.log.prev.
        if os.path.exists(logp) and os.path.getsize(logp) > 0:
            try:
                os.replace(logp, logp + ".prev")
            except OSError:
                pass
        logf = open(logp, "wb")
        try:
            proc = subprocess.Popen(argv, cwd=self.release, env=env,
                                    stdout=logf, stderr=logf, **kwargs)
        except OSError as e:
            logf.close()
            # Nothing is running, so nothing holds the directory.
            self.release_data_dir(data_dir)
            raise ApiError(500, "could not spawn %s: %s"
                           % (os.path.basename(self.ash), e),
                           code="core_spawn_failed",
                           hint="确认 release 树完整且 rvvm_ash 可执行；"
                                "us doctor 可复查")
        try:
            if previous is None:
                self.db.insert(port=port, label=label, desired="running",
                               actual="starting", rootfs=rootfs, data=data_dir,
                               pid=None, started_at=now_iso(), log_path=logp,
                               stage="core_started")
            else:
                # A restart of a row that is already there: an INSERT would
                # collide on the primary key and the handler below would
                # terminate a core that had just started fine.
                self.db.set(port, label=label, desired="running",
                            actual="starting", rootfs=rootfs, data=data_dir,
                            pid=None, started_at=now_iso(), log_path=logp,
                            stopped_at=None, note=None,
                            stage="core_started")
        except Exception:
            # The core is already running; a bookkeeping failure must not
            # orphan it - it would hold the port and its rootfs lock with
            # nothing in the database to stop it.
            snap = core_snapshot(self.release)
            if snap.get(port, {}).get("alive"):
                pid_terminate(snap[port]["pid"])
            try:
                os.remove(os.path.join(cores_dir(self.release),
                                       "%d.core" % port))
            except OSError:
                pass
            logf.close()
            raise ApiError(500, "core started but could not be recorded; "
                           "it was terminated to avoid an orphan")
        self.db.event(port, "start", "rootfs=%s data=%s" % (
            os.path.basename(rootfs),
            os.path.basename(data_dir) if data_dir else "-"))
        self.db.set(port, stage="waiting_ready")
        started_at = time.time()
        outcome, pid, rc = self.wait_ready(port, started_at, proc)
        log_name = os.path.basename(logp)
        log_hint = "用 us logs <name|uuid> 查看 %s 的最近输出" % log_name
        if outcome == "ready":
            self.db.set(port, actual="running", pid=pid, stage="done")
            self.db.event(port, "running", "pid=%s, sshd ready" % pid)
            return self.start_result(port, "running")
        if outcome == "dead":
            message = "core exited before sshd was ready"
            if rc is not None:
                message += " (exit code %d)" % rc
            self.db.set(port, actual="failed", stopped_at=now_iso(),
                        note="%s - see %s" % (message, log_name),
                        stage="failed")
            self.db.event(port, "failed", message)
            self.release_data_dir(data_dir)
            return self.start_result(port, "failed", failure={
                "code": "core_exited", "message": message, "exit_code": rc,
                "hint": core_exit_hint(rc), "log": log_name})
        message = "sshd not ready within %ds" % self.grace
        self.db.set(port, actual="failed", stopped_at=now_iso(),
                    note="%s - see %s" % (message, log_name),
                    stage="failed")
        self.db.event(port, "failed", message)
        self.release_data_dir(data_dir)
        return self.start_result(port, "failed", failure={
            "code": "sshd_timeout", "message": message,
            "hint": log_hint, "log": log_name})

    def stop(self, port):
        row = self.db.instance(port)
        snap = core_snapshot(self.release)
        pid = snap.get(port, {}).get("pid") or (row["pid"] if row else None)
        if pid and pid_alive(pid):
            pid_terminate(pid)
        deadline = time.time() + STOP_GRACE_S
        gone = False
        while time.time() < deadline:
            current = core_snapshot(self.release).get(port)
            if current is None:
                gone = True
                break
            if not current["alive"]:
                # A killed core cannot remove its own registry file. Reclaim
                # the stale entry now instead of waiting out the whole grace:
                # this is the same check reconcile() applies to a dead pid.
                try:
                    os.remove(os.path.join(cores_dir(self.release),
                                           "%d.core" % port))
                except OSError:
                    pass
                gone = True
                break
            time.sleep(0.05)
        if not gone:
            # Still alive after the grace: a real error, not a stale file.
            raise ApiError(500, "core on port %d did not release its "
                           "registration in %ds" % (port, STOP_GRACE_S))
        if row:
            self.db.set(port, desired="stopped", actual="stopped", pid=None,
                        stopped_at=now_iso(), stage=None)
            # The directory stays; the claim on it does not. A stopped instance
            # must not look like a live writer to the next daemon.
            self.release_data_dir(row["data"])
        self.db.event(port, "stopped", "")
        self.drop_ready(port)

    # -- exec ---------------------------------------------------------------

    def exec_cmd(self, port, cmd):
        """One command through the instance's ssh endpoint, key-authenticated."""
        argv = self.ssh_args(port)
        argv.remove("-tt")  # one-shot command needs no pty
        argv.append(cmd)
        try:
            p = subprocess.run(argv, capture_output=True,
                               timeout=EXEC_TIMEOUT_S,
                               creationflags=console_creationflags())
        except subprocess.TimeoutExpired:
            raise ApiError(504, "exec timed out after %ds" % EXEC_TIMEOUT_S)
        except OSError as e:
            raise ApiError(500, "could not spawn ssh: %s" % e)
        return {
            "exit": p.returncode,
            "stdout": p.stdout.decode("utf-8", "replace"),
            "stderr": p.stderr.decode("utf-8", "replace"),
        }

    def tail_log(self, port, n=200):
        row = self.db.instance(port)
        path = row["log_path"] if row else self.log_path(port)
        if not os.path.isfile(path):
            return []
        with open(path, "rb") as f:
            lines = f.read().decode("utf-8", "replace").splitlines()
        return lines[-n:]


STATUS_CODES = {
    400: "bad_request", 401: "unauthorized", 404: "not_found",
    409: "conflict", 413: "too_large", 500: "internal_error",
    504: "timeout",
}


class ApiError(Exception):
    """An HTTP error with a machine-readable code and a human next step.

    `error` stays for old clients; code/hint are additive so the CLI and the
    web panel can tell the user what to do instead of just saying "failed"."""

    def __init__(self, status, message, code=None, hint=None):
        super().__init__(message)
        self.status = status
        self.message = message
        self.code = code or STATUS_CODES.get(status, "request_failed")
        self.hint = hint or ""

    def body(self):
        out = {"error": self.message, "code": self.code}
        if self.hint:
            out["hint"] = self.hint
        return out


def error_payload(status, message, code=None, hint=None):
    return ApiError(status, message, code, hint).body()


# ---------------------------------------------------------------- http

def make_handler(sup, token):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):  # route through our log
            log_line("http " + (fmt % args))

        def _authed(self):
            # Loopback is not an authentication boundary: a guest's sockets are
            # the host's sockets, so a guest reaches this API as 127.0.0.1.
            # The token is mandatory (main() always has one).
            return hmac.compare_digest(self.headers.get("Authorization", ""),
                                       "Bearer " + token)

        def _send(self, code, obj):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type",
                             "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def _body(self):
            n = int(self.headers.get("Content-Length") or 0)
            return json.loads(self.rfile.read(n) or b"{}")

        def _raw_body(self):
            n = int(self.headers.get("Content-Length") or 0)
            return self.rfile.read(n) if n else b""

        def _send_bytes(self, name, blob):
            safe = re.sub(r"[^A-Za-z0-9._-]", "_", name) or "file"
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Disposition",
                             'attachment; filename="%s"' % safe)
            self.send_header("Content-Length", str(len(blob)))
            self.end_headers()
            self.wfile.write(blob)

        def do_PATCH(self):
            if not self._authed():
                return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
            parts = urllib.parse.urlparse(self.path).path.strip("/").split("/")
            body = self._body()
            try:
                if parts[:2] == ["api", "instances"] and len(parts) == 3:
                    port = sup.resolve(parts[2])["port"]
                    return self._send(200, sup.rename(port, body.get("name")))
                return self._send(404, error_payload(
                404, "not found", hint="用 us list 查看可用的 name/uuid"))
            except (ValueError, IndexError):
                return self._send(400, error_payload(
                400, "bad request", hint="检查参数；us --help 查看用法"))
            except ApiError as e:
                return self._send(e.status, e.body())

        def _ws_terminal(self, port, qs):
            """The web terminal: ws handshake, then a byte pump between the
            browser and a key-authenticated ssh session on the instance.
            Runs on this request's thread until either side goes away."""
            key = self.headers.get("Sec-WebSocket-Key")
            if not key or (self.headers.get("Upgrade", "").lower()
                           != "websocket"):
                return self._send(400, error_payload(
                400, "websocket upgrade required",
                hint="终端由 supervisor 页面自动建立；脚本请用 us exec"))
            accept = base64.b64encode(hashlib.sha1(
                (key + WS_GUID).encode()).digest()).decode()
            self.connection.sendall(
                b"HTTP/1.1 101 Switching Protocols\r\n"
                b"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                b"Sec-WebSocket-Accept: " + accept.encode() + b"\r\n\r\n")

            cols = min(int(qs.get("cols", ["120"])[0]) or 120, 500)
            rows = min(int(qs.get("rows", ["32"])[0]) or 32, 200)
            argv = sup.ssh_args(port)
            argv.append("stty rows %d cols %d; exec /bin/sh -l" %
                        (rows, cols))
            try:
                p = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT,
                                     bufsize=0,
                                     creationflags=console_creationflags())
            except OSError as e:
                ws_send(self.connection, ("ssh: %s" % e).encode(), 0x1)
                return

            def pump_out():
                try:
                    while True:
                        chunk = p.stdout.read(4096)
                        if not chunk:
                            break
                        ws_send(self.connection, chunk, 0x2)
                except OSError:
                    pass
                finally:
                    try:
                        self.connection.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

            threading.Thread(target=pump_out, daemon=True).start()
            try:
                while True:
                    frame = ws_read_frame(self.rfile)
                    if frame is None:
                        break
                    op, payload = frame
                    if op == 0x8:  # close
                        break
                    if op == 0x9:  # ping -> pong
                        ws_send(self.connection, payload, 0xA)
                        continue
                    if op in (0x1, 0x2) and payload and p.poll() is None:
                        p.stdin.write(payload)
                        p.stdin.flush()
            except OSError:
                pass
            finally:
                if p.poll() is None:
                    p.kill()
                self.connection.close()
                log_line("ws terminal closed port=%d" % port)

        def _tail_stream(self, base, rel, qs):
            """One volume file as a cursor/stream.

            `follow=0` is a plain JSON chunk; `follow=1` is SSE. Every poll
            opens and closes the file, so a live stream never holds a handle
            and never stops the volume from being deleted."""
            follow = qs.get("follow", ["1"])[0].lower() not in (
                "0", "", "no", "false")
            tail_n = int(qs.get("tail", ["0"])[0] or 0)
            raw_offset = qs.get("offset", [None])[0]
            offset = None if raw_offset in (None, "") else int(raw_offset)
            limit = qs.get("limit", [str(FS_STREAM_LIMIT)])[0]
            file_id = qs.get("file_id", [None])[0]
            timeout = min(max(float(qs.get("timeout", ["20"])[0] or 20), 1), 30)

            if not follow:
                if tail_n > 0:
                    return self._send(200, sup.tail_lines_at(base, rel, tail_n))
                return self._send(200, sup.read_chunk_at(
                    base, rel, 0 if offset is None else offset, limit, file_id))

            if not STREAM_SLOTS.acquire(blocking=False):
                return self._send(429, error_payload(
                    429, "too many log streams",
                    hint="关掉一些 us volume tail -f 再试"))
            try:
                first = (sup.tail_lines_at(base, rel, tail_n) if tail_n > 0
                         else sup.read_chunk_at(
                             base, rel, 0 if offset is None else offset,
                             limit, file_id))
                self.send_response(200)
                self.send_header("Content-Type",
                                 "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("X-Accel-Buffering", "no")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True

                def emit(kind, payload):
                    self.wfile.write(
                        ("event: %s\nid: %d\ndata: %s\n\n"
                         % (kind, payload.get("next", 0),
                            json.dumps(payload, ensure_ascii=False)))
                        .encode("utf-8"))
                    self.wfile.flush()

                if first.get("reset"):
                    emit("reset", first)
                if first.get("text"):
                    emit("data", first)
                cursor = first["next"]
                ident = first.get("file_id")
                deadline = time.time() + timeout
                last_send = time.time()
                while time.time() < deadline:
                    try:
                        chunk = sup.read_chunk_at(base, rel, cursor, limit,
                                                 ident)
                    except ApiError as e:
                        if not os.path.isdir(base):
                            reason = "volume is gone"
                        elif e.status == 404:
                            reason = "file is gone: %s" % rel
                        else:
                            reason = e.message
                        emit("gone", {"reason": reason, "next": cursor})
                        break
                    ident = chunk.get("file_id") or ident
                    cursor = chunk["next"]
                    if chunk.get("reset"):
                        emit("reset", chunk)
                    if chunk.get("text"):
                        emit("data", chunk)
                        last_send = time.time()
                    else:
                        time.sleep(0.3)
                        if time.time() - last_send >= 10:
                            self.wfile.write(b": ping\n\n")
                            self.wfile.flush()
                            last_send = time.time()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                STREAM_SLOTS.release()

        def do_GET(self):
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path
            if path in ("/", "/index.html"):
                code, ctype, body = serve_index()
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
                return
            if path.lstrip("/") in WEB_ASSETS:
                code, ctype, body = serve_asset(path.lstrip("/"))
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)
                return
            if path.startswith("/vendor/"):
                code, ctype, body = serve_vendor(path[len("/vendor/"):])
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if path.startswith("/ws/"):
                # The browser cannot put a bearer header on a WebSocket, so
                # the token rides the query string. No loopback exemption: the
                # guest is loopback too.
                qs = urllib.parse.parse_qs(parsed.query)
                tok = qs.get("token", [""])[0]
                if not (tok and hmac.compare_digest(tok, token)):
                    return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
                try:
                    port = sup.resolve(urllib.parse.unquote(
                        path[len("/ws/"):]))["port"]
                except ApiError as e:
                    return self._send(e.status, e.body())
                return self._ws_terminal(port, qs)
            if not self._authed():
                return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
            qs = urllib.parse.parse_qs(parsed.query)
            parts = path.strip("/").split("/")
            try:
                if path == "/api/health":
                    return self._send(200, {
                        "version": DAEMON_VERSION,
                        "release": os.path.basename(sup.release),
                        "cores": {p: public_core(info) for p, info in
                                  core_snapshot(sup.release).items()},
                    })
                if path == "/api/doctor":
                    return self._send(200, sup.doctor())
                if path == "/api/instances":
                    return self._send(200, {"instances": sup.reconcile()})
                if path == "/api/volumes":
                    return self._send(200, {"volumes": sup.volumes()})
                if len(parts) in (4, 5) and parts[:2] == ["api", "volumes"]:
                    # A volume is the resource: reachable without an instance
                    # row, which is what an orphaned volume needs. Names only.
                    base = sup.volume_dir_by_name(
                        urllib.parse.unquote(parts[2]))
                    action = parts[3]
                    default = "run.log" if action == "tail" else ""
                    rel = qs.get("path", [default])[0]
                    if action == "tail":
                        return self._tail_stream(base, rel, qs)
                    if action == "stat":
                        return self._send(200, sup.fs_stat_at(base, rel))
                    if len(parts) == 4 and action == "fs":
                        return self._send(200, sup.fs_list_at(base, rel))
                    if len(parts) == 5 and action == "fs" and \
                            parts[4] in ("file", "raw"):
                        if parts[4] == "raw" or qs.get(
                                "raw", ["0"])[0].lower() in ("1", "true", "yes"):
                            name, blob = sup.fs_raw_at(base, rel)
                            return self._send_bytes(name, blob)
                        return self._send(200, sup.fs_read_at(
                            base, rel, qs.get("offset", [None])[0],
                            qs.get("limit", [None])[0]))
                if len(parts) == 4 and parts[:2] == ["api", "instances"] \
                        and parts[3] == "tail":
                    port = sup.resolve(parts[2])["port"]
                    rel = qs.get("path", ["run.log"])[0]
                    return self._tail_stream(sup.volume_dir(port), rel, qs)
                if len(parts) == 4 and parts[:2] == ["api", "instances"] \
                        and parts[3] == "inspect":
                    fields = qs.get("fields", [""])[0]
                    want = [f for f in fields.split(",") if f] if fields else None
                    return self._send(200, sup.inspect(parts[2], want))
                if len(parts) == 4 and parts[0] == "api" and \
                        parts[1] == "instances" and parts[3] == "log":
                    port = sup.resolve(parts[2])["port"]
                    n = int(qs.get("tail", ["200"])[0])
                    return self._send(200, {"log": sup.tail_log(port, n)})
                if len(parts) in (4, 5) and parts[:2] == ["api", "instances"] \
                        and parts[3] == "fs":
                    port = sup.resolve(parts[2])["port"]
                    rel = qs.get("path", [""])[0]
                    if len(parts) == 5 and parts[4] == "file":
                        if qs.get("raw", ["0"])[0].lower() in ("1", "true", "yes"):
                            name, blob = sup.fs_raw(port, rel)
                            return self._send_bytes(name, blob)
                        if qs.get("offset", [None])[0] is not None:
                            return self._send(200, sup.fs_read_at(
                                sup.volume_dir(port), rel,
                                qs["offset"][0], qs.get("limit", [None])[0]))
                        return self._send(200, sup.fs_read(port, rel))
                    if len(parts) == 4:
                        return self._send(200, sup.fs_list(port, rel))
                return self._send(404, error_payload(
                404, "not found", hint="用 us list 查看可用的 name/uuid"))
            except (ValueError, IndexError):
                return self._send(400, error_payload(
                400, "bad request", hint="检查参数；us --help 查看用法"))
            except ApiError as e:
                return self._send(e.status, e.body())

        def do_POST(self):
            if not self._authed():
                return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
            parts = urllib.parse.urlparse(self.path).path.strip("/").split("/")
            body = self._body()
            try:
                if parts[:2] == ["api", "prune"] and len(parts) == 2:
                    # Dry by default: the volumes it would remove are guest data
                    # that `rm` kept on purpose, so deleting them is an explicit
                    # "yes", never an accident of running a cleanup command.
                    return self._send(200, sup.prune(
                        yes=bool(body.get("yes", False))))
                if parts[:2] == ["api", "instances"] and len(parts) == 2:
                    # Ports are allocated internally; callers address the result
                    # by name or uuid, never by the number we picked.
                    if body.get("port") is not None:
                        raise ApiError(400, "port is allocated internally; "
                                            "do not pass it")
                    port = sup.alloc_port()
                    return self._send(200, sup.start(
                        port, label=body.get("name") or body.get("label"),
                        memfs=bool(body.get("memfs", False)),
                        data=body.get("data")))
                if parts[:2] == ["api", "instances"] and len(parts) == 4:
                    row = sup.resolve(parts[2])
                    port = row["port"]
                    if parts[3] == "start":
                        name = row["label"] if row else None
                        require_name(name)  # an unnamed row must be renamed first
                        if core_snapshot(sup.release).get(port, {}).get("alive"):
                            # Starting a live machine would only spawn a second
                            # core that loses the port race, then wait out the
                            # TCP fallback and report the old pid - "success"
                            # without restarting anything.
                            raise ApiError(
                                409, "instance %r is still running on port %d"
                                % (name, port), code="already_running",
                                hint="要重启先 us stop %s；us restart 只用于 "
                                     "stopped/crashed/failed 的实例" % name)
                        if row:
                            sup.db.set(port, desired="running")
                        # No `data` here on purpose: start() reuses the directory
                        # the row already names, which is what makes this a
                        # restart of the same instance rather than a new one
                        # under the same name.
                        return self._send(200, sup.start(port, label=name))
                    if parts[3] == "stop":
                        sup.stop(port)
                        return self._send(200, {"port": port,
                                                "name": row["label"],
                                                "uuid": row["uuid"],
                                                "actual": "stopped"})
                    if parts[3] == "exec":
                        cmd = body.get("cmd")
                        if not cmd:
                            raise ApiError(400, "cmd is required")
                        return self._send(200, sup.exec_cmd(port, cmd))
                return self._send(404, error_payload(
                404, "not found", hint="用 us list 查看可用的 name/uuid"))
            except (ValueError, IndexError):
                return self._send(400, error_payload(
                400, "bad request", hint="检查参数；us --help 查看用法"))
            except ApiError as e:
                return self._send(e.status, e.body())

        def do_DELETE(self):
            if not self._authed():
                return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
            parsed = urllib.parse.urlparse(self.path)
            parts = parsed.path.strip("/").split("/")
            qs = urllib.parse.parse_qs(parsed.query)
            purge = qs.get("purge", ["0"])[0].lower() not in ("0", "", "no", "false")
            try:
                if parts[:2] == ["api", "instances"] and len(parts) == 3:
                    row = sup.resolve(parts[2])
                    port = row["port"]
                    sup.stop(port)
                    row = sup.db.instance(port)
                    kept = None
                    blocked = []
                    purged = False
                    if row and row["rootfs"]:
                        # The rootfs, plus the sidecars that live beside it:
                        # <rootfs>.modes and <rootfs>.lock (host state, not
                        # guest-visible files inside the tree).
                        shutil.rmtree(row["rootfs"], ignore_errors=True)
                        for suffix in (".modes", ".lock"):
                            try:
                                os.remove(row["rootfs"] + suffix)
                            except OSError:
                                pass
                    if row and row["data"]:
                        # Deleting the instance is not deleting its data: the
                        # directory holds the guest's database, and a `rm` that
                        # took it away would be unrecoverable. --purge says it
                        # out loud.
                        if purge:
                            blocked = remove_tree(row["data"])
                            sup.release_data_dir(row["data"])
                            purged = not os.path.exists(row["data"])
                        if not purged:
                            kept = os.path.basename(row["data"])
                    shutil.rmtree(sup.run_dir(port), ignore_errors=True)
                    sup.db.delete(port)
                    sup.db.event(
                        port, "deleted",
                        "data=purged" if purged else
                        ("data=purge-failed name=%s blocked=%d"
                         % (kept, len(blocked)) if purge else
                         "data=kept: %s" % (kept or "-")))
                    return self._send(200, {"port": port, "deleted": True,
                                            "name": row["label"],
                                            "uuid": row["uuid"],
                                            "data": kept, "purged": purged,
                                            "blocked": blocked})
                if parts[:2] == ["api", "volumes"] and len(parts) == 5 \
                        and parts[3] == "fs" and parts[4] == "file":
                    base = sup.volume_dir_by_name(
                        urllib.parse.unquote(parts[2]))
                    rel = qs.get("path", [""])[0]
                    return self._send(200, sup.fs_delete_at(base, rel))
                if parts[:2] == ["api", "volumes"] and len(parts) == 3:
                    yes = qs.get("yes", ["0"])[0].lower() not in (
                        "0", "", "no", "false")
                    return self._send(200, sup.remove_volume(
                        urllib.parse.unquote(parts[2]), yes))
                return self._send(404, error_payload(
                404, "not found", hint="用 us list 查看可用的 name/uuid"))
            except (ValueError, IndexError):
                return self._send(400, error_payload(
                400, "bad request", hint="检查参数；us --help 查看用法"))
            except ApiError as e:
                return self._send(e.status, e.body())

        def do_PUT(self):
            if not self._authed():
                return self._send(401, error_payload(
                401, "unauthorized", hint="检查 --token/--token-file、US_TOKEN"))
            parsed = urllib.parse.urlparse(self.path)
            parts = parsed.path.strip("/").split("/")
            qs = urllib.parse.parse_qs(parsed.query)
            try:
                if len(parts) == 5 and parts[:2] == ["api", "volumes"] \
                        and parts[3] == "fs" and parts[4] == "file":
                    # Raw body, not JSON: the point of this endpoint is
                    # shipping binary payloads (deploy a built binary, a web
                    # dist tree) without the client ever naming a host path.
                    base = sup.volume_dir_by_name(
                        urllib.parse.unquote(parts[2]))
                    rel = qs.get("path", [""])[0]
                    return self._send(200, sup.fs_write_at(
                        base, rel, self._raw_body()))
                if len(parts) == 5 and parts[:2] == ["api", "volumes"] \
                        and parts[3] == "fs" and parts[4] == "archive":
                    # Same contract as /fs/file, one level up: a tar/zip
                    # bundle lands whole under ?path= so batch deploys are a
                    # single request.
                    base = sup.volume_dir_by_name(
                        urllib.parse.unquote(parts[2]))
                    rel = qs.get("path", [""])[0]
                    n = int(self.headers.get("Content-Length") or 0)
                    if n > ARCHIVE_LIMIT:
                        return self._send(413, error_payload(
                            413, "archive too large",
                            hint="limit is %d bytes" % ARCHIVE_LIMIT))
                    return self._send(200, sup.fs_unpack_at(
                        base, rel, self._raw_body()))
                return self._send(404, error_payload(
                404, "not found", hint="PUT /api/volumes/<name>/fs/file?path=... "
                                      "or /fs/archive?path=..."))
            except (ValueError, IndexError):
                return self._send(400, error_payload(
                400, "bad request", hint="检查参数；us --help 查看用法"))
            except ApiError as e:
                return self._send(e.status, e.body())

    return Handler


WEB_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "web")
VENDOR_FILES = {
    "xterm.js": "application/javascript",
    "xterm.css": "text/css",
    "addon-fit.js": "application/javascript",
}
WEB_ASSETS = {
    "style.css": "text/css; charset=utf-8",
    "app.js": "application/javascript; charset=utf-8",
    "SKILL.md": "text/markdown; charset=utf-8",
}

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def serve_index():
    """The one static page of the preview web UI. Same-origin as the API, so
    the token question is unchanged: loopback or bearer, nothing else."""
    path = os.path.join(WEB_DIR, "index.html")
    with open(path, "rb") as f:
        body = f.read()
    return 200, "text/html; charset=utf-8", body


def serve_vendor(name):
    """Vendored frontend terminal bits (xterm.js). Whitelist only."""
    if name not in VENDOR_FILES:
        return 404, "text/plain", b"not found"
    path = os.path.join(WEB_DIR, "vendor", name)
    with open(path, "rb") as f:
        return 200, VENDOR_FILES[name], f.read()


def serve_asset(name):
    """Our own css/js. Whitelist only, same reason as the vendor directory."""
    if name not in WEB_ASSETS:
        return 404, "text/plain", b"not found"
    with open(os.path.join(WEB_DIR, name), "rb") as f:
        return 200, WEB_ASSETS[name], f.read()


# ------------------------------------------------------------ websocket (RFC6455
# The terminal bridge needs exactly one dialect of it: a single client whose
# frames are small binary blobs in both directions. Handshake, masked client
# frames, unmasked server frames, close and ping - nothing else.

def ws_send(conn, payload, opcode=0x2):
    header = bytes([0x80 | opcode])
    n = len(payload)
    if n < 126:
        header += bytes([n])
    elif n < 65536:
        header += bytes([126]) + n.to_bytes(2, "big")
    else:
        header += bytes([127]) + n.to_bytes(8, "big")
    conn.sendall(header + payload)


def ws_read_frame(rfile):
    """One client frame, unmasked. Returns (opcode, payload) or None on EOF."""
    hdr = rfile.read(2)
    if len(hdr) < 2:
        return None
    opcode = hdr[0] & 0x0F
    masked = hdr[1] & 0x80
    ln = hdr[1] & 0x7F
    if ln == 126:
        ln = int.from_bytes(rfile.read(2), "big")
    elif ln == 127:
        ln = int.from_bytes(rfile.read(8), "big")
    mask = rfile.read(4) if masked else None
    payload = rfile.read(ln) if ln else b""
    if mask:
        payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    return opcode, payload  # data, continuation, ping, close - caller sorts


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--release", default=None,
                    help="release tree holding rvvm_ash/vp")
    ap.add_argument("--db", default=None,
                    help="sqlite path (default <data-root>/supervisor.db; "
                         "the old per-release DB is migrated once)")
    ap.add_argument("--bind", default="127.0.0.1:7911",
                    help="daemon listen address (default 127.0.0.1:7911)")
    ap.add_argument("--token", default=os.environ.get(TOKEN_ENV, ""),
                    help="API bearer token (or %s)" % TOKEN_ENV)
    ap.add_argument("--data-root", default=None,
                    help="where durable guest data lives "
                         "(default %s)" % default_data_root())
    args = ap.parse_args()

    release = find_release_dir(args.release)
    data_root = os.path.abspath(args.data_root or default_data_root())
    if args.db:
        db_path = args.db
    else:
        db_path = stable_db_path(data_root)
        migrate_legacy_db(release, db_path)
    db = DB(db_path)
    sup = Supervisor(release, db, data_root=data_root)
    sup.reconcile()

    host, _, port = args.bind.rpartition(":")
    host = host or "127.0.0.1"
    probe_host = "127.0.0.1" if host in ("0.0.0.0", "::", "") else host
    holder = probe_daemon(probe_host, int(port))
    if holder:
        # Not an error: the daemon the user is asking for is already there.
        # Exiting 0 keeps a tray entry from piling up "failed" runs when its
        # instance got orphaned (a host restart drops the tray's job table but
        # not the detached daemon) and the user presses start again.
        print("supervisor: already running at http://%s:%s/ (%s)"
              % (host, port, holder))
        return
    # Credentials are created/migrated after the duplicate-daemon probe: a
    # second start must not rewrite anything for the daemon already serving.
    token, token_src = ensure_stable_token(data_root, release, args.token)
    sup.ensure_ssh_key()
    httpd = ThreadingHTTPServer((host, int(port)),
                                make_handler(sup, token))
    log_line("supervisor %s: release=%s db=%s bind=%s token=%s data=%s"
             % (DAEMON_VERSION, os.path.basename(release),
                os.path.basename(db_path), args.bind, token_src,
                sup.data_root))
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
