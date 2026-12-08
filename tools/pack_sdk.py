#!/usr/bin/env python3
"""pack_sdk.py - build a cross-compile sysroot for guest programs.

The runtime layer (`system.tar.gz`) carries the distribution's own binaries, but
not the headers a guest program is compiled against. Guest ELFs are cross-
compiled on the host with `zig cc -target riscv64-linux-musl` (project.mk),
which ships musl's headers and nothing else - so `#include <curl/curl.h>` fails
unless those headers are laid out somewhere the compiler can see them.

This writes that directory: headers, pkg-config files and the *linker* names
(`libcurl.so`, not `libcurl.so.4`) from the same Alpine repository the bundle
came from. The linker stubs are copies of the `.so` files already in the bundle,
not a second download: the SONAME recorded at link time has to be the one the
guest loads at run time, and taking both from one place is what keeps them
matched.

The output is a host directory, never part of the bundle: dev files in a
runtime image would add megabytes to every instance and suggest that the guest
can compile, which it cannot (no compiler, no make).

Usage:
    pack_sdk.py --out release.test.windows.x86_64/guest-sdk
    pack_sdk.py --out <dir> --pkgs "curl-dev sqlite-dev"
    pack_sdk.py --out <dir> --libs-from <release>/bundle/system.tar.gz
    pack_sdk.py --check --out <dir> --libs-from <release>/bundle/system.tar.gz
"""

import argparse
import hashlib
import io
import os
import sys
import tarfile
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import pack_system as ps  # noqa: E402  (same directory, shared apk machinery)

DEFAULT_PKGS = "curl-dev sqlite-dev"

# Packages whose files must never land in the sysroot. musl-dev would shadow the
# musl headers zig already ships, and pkgconf is a host tool, not a guest one.
SKIP = set(ps.ALREADY_IN_ROOTFS) | {"musl-dev", "pkgconfig", "pkgconf"}

# A member is taken when it is something a compiler or pkg-config reads.
WANT_DIRS = ("usr/include/", "usr/lib/pkgconfig/", "usr/share/aclocal/")


def die(msg):
    sys.stderr.write("pack_sdk: %s\n" % msg)
    return 1


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch_apk(url, cache):
    """Bytes at @url, or None when the mirror no longer has that version.

    A repository keeps only the current version of a package, so a version the
    bundle pinned can be gone by the time a sysroot is built. That is not an
    error - it is a header version to report (see the drift lines)."""
    if cache and os.path.isfile(cache):
        with open(cache, "rb") as fh:
            return fh.read()
    try:
        with urllib.request.urlopen(url, timeout=120) as resp:
            blob = resp.read()
    except urllib.error.HTTPError as exc:
        if exc.code == 404:
            return None
        raise SystemExit("pack_sdk: fetch %s: %s" % (url, exc))
    except (urllib.error.URLError, OSError) as exc:
        raise SystemExit("pack_sdk: fetch %s: %s" % (url, exc))
    if cache:
        os.makedirs(os.path.dirname(cache), exist_ok=True)
        with open(cache, "wb") as fh:
            fh.write(blob)
    return blob


def load_bundle_libs(path):
    """{basename: bytes} for every regular file under usr/lib in the bundle.

    The dev packages ship symlinks (`libcurl.so -> libcurl.so.4.8.0`); the file
    they point at lives in the runtime package, and the bundle is the copy the
    guest will actually load. Reading it here is what makes link-time and
    run-time agree."""
    libs = {}
    with tarfile.open(path, "r:gz") as tar:
        for member in tar.getmembers():
            if not member.isfile():
                continue
            name = member.name.lstrip("./")
            if name.startswith("usr/lib/") and "/" not in name[8:]:
                libs[os.path.basename(name)] = tar.extractfile(member).read()
    return libs


def resolve_stub(target, apk, members, bundle):
    """Bytes for a linker name, plus where they came from.

    @target is the symlink's target (`libcurl.so.4.8.0`). Same-package files
    win (a dev package may ship the real object), then the bundle's exact name,
    then the bundle's longest file sharing the `<stem>.so.` prefix - the last
    one covers a dev symlink naming a version the bundle spells differently."""
    base = os.path.basename(target)
    for cand in (target, "usr/lib/" + target):
        member = members.get(cand) or members.get("./" + cand)
        if member is not None and member.isfile():
            return apk.extractfile(member).read(), "apk:" + os.path.basename(cand)
    if base in bundle:
        return bundle[base], "bundle:" + base
    stem = base.split(".so")[0] + ".so"
    cands = [n for n in bundle if n.startswith(stem + ".")]
    if cands:
        pick = max(cands, key=len)
        return bundle[pick], "bundle:" + pick
    return None, ""


def write_file(path, data, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(data)
    try:
        os.chmod(path, mode)
    except OSError:
        pass


def pack_one(blob, out, bundle):
    """Lay one .apk's headers/pkg-config/linker names into @out.

    Returns (written, libs, missing); @libs is [(sdk path, source label, size)]."""
    written = 0
    libs = []
    missing = []
    with tarfile.open(fileobj=io.BytesIO(blob), mode="r:gz") as apk:
        members = {}
        for member in apk.getmembers():
            name = member.name[2:] if member.name.startswith("./") else member.name
            if not name or name.startswith(".SIGN") or name.startswith(".PKGINFO"):
                continue
            members[name] = member
        for name in sorted(members):
            member = members[name]
            if member.isdir():
                continue
            if member.isfile():
                data = apk.extractfile(member).read()
                stub = name.startswith("usr/lib/") and "/" not in name[8:] \
                    and name.endswith(".so")
                if name.startswith(WANT_DIRS) or stub or (
                        name.startswith("usr/bin/")
                        and "/" not in name[8:] and name.endswith("-config")):
                    write_file(os.path.join(out, name), data, member.mode or 0o644)
                    if stub:
                        libs.append((name, "apk:" + os.path.basename(name),
                                     len(data)))
                    written += 1
                continue
            # A linker name: usr/lib/<name>.so, symlink or hardlink.
            if name.startswith("usr/lib/") and "/" not in name[8:] \
                    and name.endswith(".so"):
                data, src = resolve_stub(member.linkname.lstrip("./"),
                                         apk, members, bundle)
                if data is None:
                    missing.append(name)
                    continue
                write_file(os.path.join(out, name), data)
                libs.append((name, src, len(data)))
                written += 1
    return written, libs, missing


def write_stamp(out, opts, index_hashes, chosen, libs, drift):
    lines = [
        "# generated by tools/pack_sdk.py - do not edit",
        "mirror=%s" % opts.mirror,
        "branch=%s" % opts.branch,
        "arch=%s" % opts.arch,
        "libs-from=%s" % os.path.abspath(opts.libs_from),
        "libs-from-sha256=%s" % sha256_file(opts.libs_from),
    ]
    for repo in sorted(index_hashes):
        lines.append("index-%s=%s" % (repo, index_hashes[repo]))
    for pkg in sorted(chosen):
        lines.append("pkg %s=%s" % (pkg, chosen[pkg]["V"][0]))
    for pkg, have, want in drift:
        lines.append("drift %s=%s bundle=%s" % (pkg, have, want))
    for name, src, size in libs:
        lines.append("lib %s <- %s size=%d" % (name, src.split(":", 1)[1], size))
    write_file(os.path.join(out, "sdk.stamp"),
               ("\n".join(lines) + "\n").encode("utf-8"))


def read_stamp(out):
    fields = {}
    libs = []
    path = os.path.join(out, "sdk.stamp")
    if not os.path.isfile(path):
        return None
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("lib "):
                libs.append(line)
            elif "=" in line:
                k, v = line.split("=", 1)
                fields[k] = v
    fields["_libs"] = libs
    return fields


def do_check(out, libs_from):
    stamp = read_stamp(out)
    if stamp is None:
        return die("%s has no sdk.stamp - regenerate it" % out)
    fails = 0
    if libs_from:
        want = sha256_file(libs_from)
        if stamp.get("libs-from-sha256") != want:
            sys.stderr.write("pack_sdk: bundle changed since the sysroot was built"
                             " (%s != %s)\n" % (stamp.get("libs-from-sha256"), want))
            fails += 1
    for line in stamp["_libs"]:
        parts = line.split()
        name = parts[1]
        size = int(parts[-1].split("=", 1)[1])
        path = os.path.join(out, name)
        if not os.path.isfile(path):
            sys.stderr.write("pack_sdk: %s is missing\n" % name)
            fails += 1
        elif os.path.getsize(path) != size:
            sys.stderr.write("pack_sdk: %s changed size (%d != %d)\n"
                             % (name, os.path.getsize(path), size))
            fails += 1
    headers = {"curl": os.path.join("usr", "include", "curl", "curl.h"),
               "sqlite3": os.path.join("usr", "include", "sqlite3.h")}
    for pkg, rel in headers.items():
        path = os.path.join(out, rel)
        if not os.path.isfile(path):
            sys.stderr.write("pack_sdk: %s is missing\n" % path)
            fails += 1
    print("sdk    %s: %s" % (out, "OK" if fails == 0 else "%d problem(s)" % fails))
    return 0 if fails == 0 else 1


def main():
    ap = argparse.ArgumentParser(description="Build a guest cross-compile sysroot")
    ap.add_argument("--out", required=True,
                    help="output directory, e.g. <release>/guest-sdk")
    ap.add_argument("--pkgs", default=DEFAULT_PKGS,
                    help="space separated Alpine -dev packages (default: %r)"
                         % DEFAULT_PKGS)
    ap.add_argument("--libs-from", default=None,
                    help="the bundle's system.tar.gz the linker stubs are copied"
                         " from (default: <out>/../bundle/system.tar.gz)")
    ap.add_argument("--mirror", default=ps.DEFAULT_MIRROR)
    ap.add_argument("--branch", default=ps.DEFAULT_BRANCH)
    ap.add_argument("--arch", default=ps.DEFAULT_ARCH)
    ap.add_argument("--cache", default=None,
                    help="directory to keep downloaded apk/APKINDEX in, so a"
                         " rebuild does not need the network")
    ap.add_argument("--check", action="store_true",
                    help="verify an existing --out sysroot against the bundle and stop")
    opts = ap.parse_args()

    out = os.path.abspath(opts.out)
    opts.libs_from = opts.libs_from or os.path.join(
        os.path.dirname(out), "bundle", "system.tar.gz")

    if opts.check:
        return do_check(out, opts.libs_from if os.path.isfile(opts.libs_from) else None)

    if not os.path.isfile(opts.libs_from):
        return die("no bundle to copy the linker stubs from: %s"
                   " (pass --libs-from)" % opts.libs_from)
    wanted = [p for p in opts.pkgs.replace(",", " ").split() if p]
    if not wanted:
        return die("--pkgs is empty")
    requested = {ps.dep_name(t) for t in wanted if ps.dep_name(t)}

    bundle = load_bundle_libs(opts.libs_from)
    if not bundle:
        return die("%s has no usr/lib" % opts.libs_from)

    indexes = [ps.load_index(opts.mirror, opts.branch, opts.arch, repo, opts.cache)
               for repo in ("main", "community")]
    chosen, missing = ps.resolve_packages(wanted, indexes, SKIP)
    for token in wanted:
        name = ps.dep_name(token)
        if name and name not in chosen:
            return die("package %r is not in the %s/%s index"
                       % (name, opts.branch, opts.arch))
    if missing:
        print("pack_sdk: not in the index (assumed to be in the rootfs): %s"
              % ", ".join(sorted(set(missing))))

    index_hashes = {}
    for repo in ("main", "community"):
        path = os.path.join(opts.cache, "APKINDEX-%s.tar.gz" % repo) \
            if opts.cache else None
        index_hashes[repo] = sha256_file(path) if path and os.path.isfile(path) \
            else "unknown"

    total = 0
    all_libs = []
    drift = []
    live_index = {}

    def live_record(pkg, repo):
        """The repository's current version of @pkg, when the pinned one is gone."""
        if repo not in live_index:
            live_cache = os.path.join(opts.cache, "live") if opts.cache else None
            live_index[repo] = ps.load_index(opts.mirror, opts.branch, opts.arch,
                                             repo, live_cache)[0]
        return live_index[repo].get(pkg)

    for pkg in sorted(chosen):
        record = chosen[pkg]
        repo = record["repo"][0]
        filename = "%s-%s.apk" % (pkg, record["V"][0])
        cache = os.path.join(opts.cache, filename) if opts.cache else None
        url = "%s/%s/%s/%s/%s" % (opts.mirror, opts.branch, repo, opts.arch, filename)
        blob = fetch_apk(url, cache)
        if blob is None:
            live = live_record(pkg, repo)
            if not live:
                if pkg in requested:
                    return die("%s is not on the mirror at all" % pkg)
                print("pack_sdk: %s: %s is gone and has no replacement (skipped)"
                      % (pkg, filename))
                continue
            filename = "%s-%s.apk" % (pkg, live["V"][0])
            cache = os.path.join(opts.cache, filename) if opts.cache else None
            url = "%s/%s/%s/%s/%s" % (opts.mirror, opts.branch, repo, opts.arch,
                                      filename)
            blob = fetch_apk(url, cache)
            if blob is None:
                if pkg in requested:
                    return die("%s cannot be downloaded" % filename)
                print("pack_sdk: %s: cannot be downloaded (skipped)" % filename)
                continue
            drift.append((pkg, live["V"][0], record["V"][0]))
            print("drift  %-40s headers %s, bundle %s"
                  % (pkg, live["V"][0], record["V"][0]))
        written, libs, lacked = pack_one(blob, out, bundle)
        if lacked and pkg in requested:
            return die("%s needs %s, which %s does not ship"
                       % (pkg, ", ".join(lacked), os.path.basename(opts.libs_from)))
        for name in lacked:
            print("pack_sdk: %s: no linker stub for %s (skipped)" % (pkg, name))
        for name, src, size in libs:
            print("lib    %-28s <- %s" % (name, src))
        all_libs.extend(libs)
        total += written
        print("pkg    %-40s %d file(s)" % (filename, written))

    if not all_libs:
        return die("no linker stubs were written - nothing to link against")

    write_stamp(out, opts, index_hashes, chosen, all_libs, drift)
    print("wrote %s: %d package(s), %d file(s)" % (out, len(chosen), total))
    print("use: zig cc -target riscv64-linux-musl -I%s/usr/include"
          " -L%s/usr/lib ... -lcurl" % (out, out))
    print("     pkg-config: PKG_CONFIG_SYSROOT_DIR=%s"
          " PKG_CONFIG_LIBDIR=%s/usr/lib/pkgconfig" % (out, out))
    print("     (LIBDIR, not PATH: PATH would also pick up the host's .pc files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
