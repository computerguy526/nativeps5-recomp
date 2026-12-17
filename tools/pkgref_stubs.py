#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Builds the app0 view of a PS5 debug package for the runtime's package-backed files (pkg/runtime/kernel/vfs/
# nps5_pkgref.h): for every file inside the package that is not already a real file under <app0 dir>, writes a tiny stub
# <app0>/<path>.nps5seg/manifest.json {"format": "nps5pkgref/1", "total_size", "pkg_path"}; the runtime then reads the
# bytes through the separate helper program nps5-pkgfsd (GPL-3.0, its own repository, only spoken to over a pipe).
# --image: the stubs also carry "pkg": <absolute path of the package or .ffpkg>, so the runtime reads them from THAT image
# (a content add-on served at /addcont<N>) and needs only NPS5_PKGFSD, not NPS5_PKG; sce_sys is then stubbed from the image like
# every other file (no CNT copy). Works for a debug package or a decrypted UFS2 .ffpkg (the helper detects it by its magic bytes).
# Small files can be extracted as real files instead (--extract-small). Real files are never overwritten.
#
#   pkgref_stubs.py <pkgfsd binary> <pkg> <app0 dir> [--cache-dir D] [--min-size BYTES] [--dry-run] [--verbose]
#                   [--extract-small BYTES] [--extract-cap BYTES] [--keep-free BYTES] [--no-sce-sys] [--sce-sys-only]
#
# sce_sys of the package: the app's param.json and its pictures (icon0.png, pic0-2.png) are not in the package's file
# tree but in its outer CNT container, a plain table of named entries. Those few entries are copied to <app0>/sce_sys/
# as real files (the .app bundler reads icon0.png and param.json), plain entries only: an entry marked encrypted is
# skipped, nothing is decrypted. Real files are never overwritten. --sce-sys-only does only this (no helper needed).
#
# Prints counts and logical byte totals only; file names appear only with --verbose. SELF-wrapped executables (magic
# 54 14 F5 EE) are never extracted (the eboot and the modules already exist unwrapped), and neither is
# sce_sys/about/right.sprx; such files get a stub when they are not there yet.
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys

SELF_MAGIC = bytes([0x54, 0x14, 0xF5, 0xEE])
FIH_MAGIC = b"\x7fFIH"
CNT_MAGIC = b"\x7fCNT"
CNT_SCAN = 64 << 20          # the CNT container starts on a 4 KiB boundary within this distance after the outer PFS
CNT_NAME_TABLE = 0x200       # entry id of the name table
CNT_ENCRYPTED = 0x80000000   # entry flag: encrypted (skipped)
SCE_SYS_NAMES = ("param.json", "icon0.png", "pic0.png", "pic1.png", "pic2.png")
SCE_SYS_MAX = 64 << 20
PNG_MAGIC = b"\x89PNG\r\n\x1a\n"
NEVER_EXTRACT = {"sce_sys/about/right.sprx"}
CHUNK = 1 << 20


class HelperError(Exception):
    pass


class Helper:
    def __init__(self, binary, pkg, cache_dir=None):
        cmd = [binary, "serve", pkg]
        if cache_dir:
            cmd += ["--cache-dir", cache_dir]
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE)  # stderr: ours
        r = self.call("hello")
        if not r.startswith("ok ") or "proto=1" not in r:
            raise HelperError("helper hello: " + r[:200])
        self.max_read = 65536
        for tok in r.split():
            if tok.startswith("max_read="):
                self.max_read = max(1, min(int(tok[9:]), 4 << 20))

    def send(self, line):
        try:
            self.p.stdin.write(line.encode("utf-8") + b"\n")
            self.p.stdin.flush()
        except (BrokenPipeError, OSError):
            raise HelperError("helper went away")

    def readline(self):
        raw = self.p.stdout.readline()
        if not raw:
            raise HelperError("helper went away")
        return raw.rstrip(b"\n").decode("utf-8", "replace")

    def call(self, line):
        self.send(line)
        return self.readline()

    def list(self):
        r = self.call("list")
        if not r.startswith("ok "):
            raise HelperError("list: " + r[:200])
        out = []
        for _ in range(int(r[3:])):
            fid, size, path = self.readline().split(" ", 2)
            out.append((int(fid), int(size), path))
        return out

    def read(self, fid, off, n):
        r = self.call("read %d %d %d" % (fid, off, min(n, self.max_read)))
        if not r.startswith("ok "):
            raise HelperError("read: " + r[:200])
        got = int(r[3:])
        if got > n:
            raise HelperError("helper returned more than asked")
        data = self.p.stdout.read(got)
        if len(data) != got:
            raise HelperError("short payload")
        return data

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=10)
        except Exception:
            self.p.kill()
            self.p.wait()


def safe_rel(path):
    """The path as a relative POSIX path, or None when it must be refused."""
    if not path or "\x00" in path or path.startswith("/") or "\\" in path:
        return None
    if any(ord(c) < 0x20 or ord(c) == 0x7F for c in path):
        return None
    parts = path.split("/")
    if any(p in ("", ".", "..") for p in parts):
        return None
    return path


def write_stub(app0, rel, size, image=None):
    sd = os.path.join(app0, rel + ".nps5seg")
    os.makedirs(sd, exist_ok=True)
    mp = os.path.join(sd, "manifest.json")
    d = {"format": "nps5pkgref/1", "total_size": size, "pkg_path": rel}
    if image:
        d["pkg"] = image
    body = json.dumps(d, indent=2) + "\n"
    if os.path.exists(mp):
        with open(mp) as f:
            if f.read() == body:
                return False
    tmp = mp + ".part"
    with open(tmp, "w") as f:
        f.write(body)
    os.replace(tmp, mp)
    return True


def extract(h, fid, size, dest):
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    tmp = dest + ".part"
    with open(tmp, "wb") as f:
        off = 0
        while off < size:
            d = h.read(fid, off, size - off)
            if not d:
                raise HelperError("unexpected end of file")
            f.write(d)
            off += len(d)
    os.replace(tmp, dest)


def cnt_entries(pkg):
    """The named entries of the outer CNT container of a PS5 package: [(name, offset, size, encrypted)], or None."""
    try:
        f = open(pkg, "rb")
    except OSError:
        return None
    with f:
        size = os.fstat(f.fileno()).st_size
        h = f.read(0x20)
        if len(h) < 0x20 or h[:4] != FIH_MAGIC:
            return None
        pfs_off, pfs_size = struct.unpack_from("<QQ", h, 0x10)
        start = (pfs_off + pfs_size + 0xFFF) & ~0xFFF
        base = None
        for pos in range(start, min(size, start + CNT_SCAN), 0x1000):
            f.seek(pos)
            if f.read(4) == CNT_MAGIC:
                base = pos
                break
        if base is None:
            return None
        f.seek(base)
        hc = f.read(0x20)
        if len(hc) < 0x20:
            return None
        n, tab = struct.unpack_from(">I", hc, 16)[0], struct.unpack_from(">I", hc, 24)[0]
        if n == 0 or n > 4096:
            return None
        f.seek(base + tab)
        t = f.read(n * 0x20)
        if len(t) < n * 0x20:
            return None
        raw = [struct.unpack_from(">IIIIII", t, i * 0x20) for i in range(n)]
        names = b""
        for eid, _, flags, _, off, sz in raw:
            if eid == CNT_NAME_TABLE and not flags & CNT_ENCRYPTED and sz <= 1 << 20:
                f.seek(base + off)
                names = f.read(sz)
        out = []
        for eid, noff, flags, _, off, sz in raw:
            if not noff or noff >= len(names):
                continue
            end = names.find(b"\0", noff)
            name = names[noff:end if end >= 0 else len(names)].decode("ascii", "replace")
            if base + off + sz > size:
                continue
            out.append((name, base + off, sz, bool(flags & CNT_ENCRYPTED)))
        return out


def sce_sys_files(pkg, app0, dry_run=False, verbose=False):
    """Copies the plain SCE_SYS_NAMES entries of the CNT container to <app0>/sce_sys/. -> (copied, present, skipped)
    or None when the package has no CNT container."""
    ents = cnt_entries(pkg)
    if ents is None:
        return None
    copied = present = skipped = 0
    with open(pkg, "rb") as f:
        for name, off, sz, enc in ents:
            if name not in SCE_SYS_NAMES:
                continue
            dest = os.path.join(app0, "sce_sys", name)
            if os.path.lexists(dest):
                present += 1
                continue
            if enc or sz == 0 or sz > SCE_SYS_MAX:
                skipped += 1
                continue
            f.seek(off)
            data = f.read(sz)
            ok = data.startswith(PNG_MAGIC) if name.endswith(".png") else data.lstrip()[:1] == b"{"
            if not ok:
                skipped += 1
                continue
            if not dry_run:
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                with open(dest + ".part", "wb") as o:
                    o.write(data.rstrip(b"\0") if name.endswith(".json") else data)
                os.replace(dest + ".part", dest)
            copied += 1
            if verbose:
                print("sce_sys", name)
    return copied, present, skipped


def print_sce_sys(r):
    if r is None:
        print("sce_sys: no CNT container (not a PS5 package file)")
    else:
        print("sce_sys: copied=%d present=%d skipped=%d" % r)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[2] if __doc__ else None)
    ap.add_argument("pkgfsd")
    ap.add_argument("pkg")
    ap.add_argument("app0")
    ap.add_argument("--cache-dir")
    ap.add_argument("--min-size", type=int, default=0)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--extract-small", type=int, default=0)
    ap.add_argument("--extract-cap", type=int, default=1 << 30)
    ap.add_argument("--keep-free", type=int, default=8 << 30, help="free disk to keep when extracting")
    ap.add_argument("--no-sce-sys", action="store_true", help="do not copy param.json/icon0.png/pic*.png from the CNT")
    ap.add_argument("--image", action="store_true", help="stubs name their own image (\"pkg\": absolute path): content add-on; no CNT sce_sys copy")
    ap.add_argument("--sce-sys-only", action="store_true", help="only copy the sce_sys entries (no helper)")
    a = ap.parse_args(argv)
    if not os.path.isdir(a.app0):
        print("error: app0 dir does not exist", file=sys.stderr)
        return 2
    app0 = os.path.abspath(a.app0)
    if a.sce_sys_only:
        r = sce_sys_files(a.pkg, app0, a.dry_run, a.verbose)
        print_sce_sys(r)
        return 0 if r is not None else 4
    c = dict(files=0, refused=0, existing=0, below_min=0, stubs=0, stubs_present=0, extracted=0, self_skipped=0,
             extract_limited=0)
    b = dict(listed=0, stub=0, extracted=0)
    try:
        h = Helper(a.pkgfsd, a.pkg, a.cache_dir)
    except (HelperError, OSError) as e:
        print("error: cannot start the helper: %s" % e, file=sys.stderr)
        return 3
    try:
        files = h.list()
        extracted_total = 0
        for fid, size, path in files:
            c["files"] += 1
            b["listed"] += size
            rel = safe_rel(path)
            if rel is None:
                c["refused"] += 1
                continue
            dest = os.path.join(app0, rel)
            if os.path.lexists(dest):  # a real file (or directory) is never replaced
                c["existing"] += 1
                continue
            if size < a.min_size:
                c["below_min"] += 1
                continue
            if a.extract_small and size <= a.extract_small and rel not in NEVER_EXTRACT:
                if size >= 4 and h.read(fid, 0, 4) == SELF_MAGIC:
                    c["self_skipped"] += 1
                elif extracted_total + size > a.extract_cap or (
                    shutil.disk_usage(app0).free - (extracted_total if a.dry_run else 0) - size < a.keep_free
                ):
                    c["extract_limited"] += 1
                else:
                    if not a.dry_run:
                        extract(h, fid, size, dest)
                    extracted_total += size
                    c["extracted"] += 1
                    b["extracted"] += size
                    if a.verbose:
                        print("extract", rel)
                    continue
            if a.dry_run:
                c["stubs"] += 1
            elif write_stub(app0, rel, size, os.path.abspath(a.pkg) if a.image else None):
                c["stubs"] += 1
            else:
                c["stubs_present"] += 1
                continue
            b["stub"] += size
            if a.verbose:
                print("stub", rel)
    except HelperError as e:
        print("error: %s" % e, file=sys.stderr)
        return 3
    finally:
        h.close()
    print("%s: files=%d existing=%d refused=%d below_min=%d" % ("dry-run" if a.dry_run else "done", c["files"],
                                                              c["existing"], c["refused"], c["below_min"]))
    print("stubs=%d (already present %d) logical_bytes=%d" % (c["stubs"], c["stubs_present"], b["stub"]))
    print("extracted=%d bytes=%d self_skipped=%d extract_limited=%d" % (c["extracted"], b["extracted"],
                                                                       c["self_skipped"], c["extract_limited"]))
    print("package_logical_bytes=%d" % b["listed"])
    if not a.no_sce_sys and not a.image:
        print_sce_sys(sce_sys_files(a.pkg, app0, a.dry_run, a.verbose))
    return 0


if __name__ == "__main__":
    sys.exit(main())
