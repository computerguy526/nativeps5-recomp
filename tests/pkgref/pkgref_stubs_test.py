#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Test of tools/pkgref_stubs.py against the fake helper (tests/pkgref/fake_pkgfsd.py): synthetic data only.
import io
import json
import os
import subprocess
import sys
import tempfile
import contextlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import pkgref_stubs  # noqa: E402

FAKE = os.path.join(HERE, "fake_pkgfsd.py")
fails = 0


def check(c, what):
    global fails
    if not c:
        print("FAIL", what)
        fails += 1


def run(args):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        rc = pkgref_stubs.main(args)
    return rc, out.getvalue()


def tree(root):
    res = []
    for d, _, fs in os.walk(root):
        for f in fs:
            res.append(os.path.relpath(os.path.join(d, f), root))
    return sorted(res)


def synth_pkg(path, entries):
    """A synthetic PS5-style package: FIH header (outer PFS at 0x1000, 0x1000 bytes), then a CNT container at 0x3000
    whose table holds a name table (id 0x200) and the given (id, name, data, flags) entries."""
    import struct
    names = b"\0" + b"".join(n.encode() + b"\0" for _, n, _, _ in entries)
    rows, blobs, noff = [], [], 1
    ents = [(0x200, None, names, 0)] + list(entries)
    off = 0x20 + 0x20 * len(ents)
    for eid, n, data, flags in ents:
        no = 0 if n is None else noff
        if n is not None:
            noff += len(n) + 1
        rows.append(struct.pack(">IIIIII", eid, no, flags, 0, off, len(data)) + bytes(8))
        blobs.append(data)
        off += len(data)
    cnt = b"\x7fCNT" + bytes(12) + struct.pack(">I", len(ents)) + bytes(4) + struct.pack(">I", 0x20) + bytes(4)
    cnt += b"".join(rows) + b"".join(blobs)
    head = b"\x7fFIH" + bytes(12) + struct.pack("<QQ", 0x1000, 0x1000)
    with open(path, "wb") as f:
        f.write(head + bytes(0x3000 - len(head)) + cnt)


def check_sce_sys(t):
    png = b"\x89PNG\r\n\x1a\n" + bytes(range(40))
    pj = json.dumps({"titleId": "TEST00001", "contentVersion": "01.000.000"}).encode() + b"\0\0"
    pkg = os.path.join(t, "synth.pkg")
    synth_pkg(pkg, [(0x2000, "param.json", pj, 0x8000000), (0x1200, "icon0.png", png, 0x8000000),
                    (0x1220, "pic0.png", png, 0x80000000), (0x1240, "snd0.at9", b"RIFF" + bytes(8), 0),
                    (0x1006, "pic1.png", b"notapng", 0)])
    app = os.path.join(t, "appsce")
    os.makedirs(app)
    rc, out = run(["unused-helper", pkg, app, "--sce-sys-only", "--dry-run"])
    check(rc == 0 and "sce_sys: copied=2 present=0 skipped=2" in out and tree(app) == [], "sce_sys dry-run: " + out)
    rc, out = run(["unused-helper", pkg, app, "--sce-sys-only"])
    check(rc == 0 and "copied=2 present=0 skipped=2" in out, "sce_sys copy: " + out)
    check(tree(app) == ["sce_sys/icon0.png", "sce_sys/param.json"], "sce_sys tree: %r" % tree(app))
    check(open(os.path.join(app, "sce_sys", "icon0.png"), "rb").read() == png, "icon bytes")
    check(json.load(open(os.path.join(app, "sce_sys", "param.json")))["titleId"] == "TEST00001", "param.json (NULs cut)")
    rc, out = run(["unused-helper", pkg, app, "--sce-sys-only"])
    check("copied=0 present=2 skipped=2" in out, "sce_sys never overwrites: " + out)
    notpkg = os.path.join(t, "notpkg.bin")
    with open(notpkg, "wb") as f:
        f.write(b"\x7fELF" + bytes(64))
    rc, out = run(["unused-helper", notpkg, app, "--sce-sys-only"])
    check(rc == 4 and "no CNT container" in out, "not a package: " + out)


def main():
    selfmagic = bytes([0x54, 0x14, 0xF5, 0xEE])
    with tempfile.TemporaryDirectory() as t:
        app0 = os.path.join(t, "app0")
        os.makedirs(os.path.join(app0, "d"))
        with open(os.path.join(app0, "d", "have.bin"), "wb") as f:
            f.write(b"REAL")
        # fake package: seed pattern files; a SELF-looking one is made by the seed pattern below
        os.environ["FAKE_FILES"] = ",".join([
            "d/have.bin:500:1", "d/big.bin:9000000:2", "d/small.bin:100:3", "x y/sé.txt:4000:4",
            "../evil.bin:10:5", "/abs.bin:10:6", "sce_sys/about/right.sprx:50:7", "tiny.bin:3:8", "empty.bin:0:9",
        ])
        os.environ["FAKE_MAX_READ"] = "65536"
        before = open(os.path.join(app0, "d", "have.bin"), "rb").read()
        rc, out = run([FAKE, "pkg", app0, "--dry-run"])
        check(rc == 0 and "files=9 existing=1 refused=2 below_min=0" in out, "dry-run counts: " + out)
        check("stubs=6 " in out and "logical_bytes=9004153" in out, "dry-run stubs: " + out)
        check(tree(app0) == ["d/have.bin"], "dry-run wrote nothing")
        check("big.bin" not in out and "sé" not in out, "names not printed")
        rc, out = run([FAKE, "pkg", app0, "--min-size", "10"])
        check(rc == 0 and "below_min=2" in out and "stubs=4 " in out, "min-size: " + out)
        m = os.path.join(app0, "d", "big.bin.nps5seg", "manifest.json")
        j = json.load(open(m))
        check(j == {"format": "nps5pkgref/1", "total_size": 9000000, "pkg_path": "d/big.bin"}, "manifest content")
        j = json.load(open(os.path.join(app0, "x y", "sé.txt.nps5seg", "manifest.json")))
        check(j["pkg_path"] == "x y/sé.txt", "utf-8 path round trip")
        check(open(os.path.join(app0, "d", "have.bin"), "rb").read() == before, "real file untouched")
        check(not os.path.exists(os.path.join(t, "evil.bin.nps5seg")) and not os.path.exists("/abs.bin.nps5seg"),
              "no escape")
        rc, out = run([FAKE, "pkg", app0, "--min-size", "10"])  # a second run changes nothing
        check("stubs=0 (already present 4)" in out, "idempotent: " + out)
        # extraction: small files become real files with the helper's bytes; right.sprx never
        app1 = os.path.join(t, "app1")
        os.makedirs(app1)
        rc, out = run([FAKE, "pkg", app1, "--extract-small", "4000", "--keep-free", "0"])
        check(rc == 0 and "extracted=5 bytes=4603" in out, "extract: " + out)
        p = os.path.join(app1, "d", "small.bin")
        exp = bytes((((i * 2654435761) >> 13) ^ 3 ^ (i >> 9)) & 255 for i in range(100))
        check(open(p, "rb").read() == exp, "extracted bytes")
        check(os.path.exists(os.path.join(app1, "sce_sys", "about", "right.sprx.nps5seg", "manifest.json")),
              "right.sprx is a stub")
        check(not os.path.exists(os.path.join(app1, "sce_sys", "about", "right.sprx")), "right.sprx not extracted")
        check(os.path.exists(os.path.join(app1, "d", "big.bin.nps5seg")), "big file is a stub")
        # cap and free-disk limits fall back to stubs
        app2 = os.path.join(t, "app2")
        os.makedirs(app2)
        rc, out = run([FAKE, "pkg", app2, "--extract-small", "4000", "--extract-cap", "200", "--keep-free", "0"])
        check("extracted=3 bytes=103" in out and "extract_limited=2" in out, "cap: " + out)
        app3 = os.path.join(t, "app3")
        os.makedirs(app3)
        rc, out = run([FAKE, "pkg", app3, "--extract-small", "4000", "--keep-free", str(1 << 60)])
        check("extracted=0" in out and "extract_limited=5" in out, "free-disk limit: " + out)
        check(not any(f.endswith(".part") for f in tree(t)), "no partial files left")
        # SELF magic is never extracted: a fake whose file starts with the magic
        fake2 = os.path.join(t, "fake2.py")
        src = open(FAKE).read().replace("def pattern(seed, a, b):\n    return bytes(",
                                        "def pattern(seed, a, b):\n    if seed == 99 and a == 0:\n"
                                        "        return bytes([0x54, 0x14, 0xF5, 0xEE]) + bytes(b - a - 4)\n    return bytes(")
        open(fake2, "w").write(src)
        os.chmod(fake2, 0o755)
        os.environ["FAKE_FILES"] = "m.self:64:99,plain.bin:64:3"
        app4 = os.path.join(t, "app4")
        os.makedirs(app4)
        rc, out = run([fake2, "pkg", app4, "--extract-small", "1000", "--keep-free", "0"])
        check("extracted=1 " in out and "self_skipped=1" in out and not os.path.exists(os.path.join(app4, "m.self")),
              "SELF skipped: " + out)
        # --image: the stubs name their own image (content add-on), no CNT sce_sys step, an existing stub is rewritten
        os.environ["FAKE_FILES"] = "sce_sys/param.json:50:1,Media/a.bundle:300:2"
        app5 = os.path.join(t, "app5")
        os.makedirs(app5)
        rc, out = run([FAKE, os.path.join(t, "img.ffpkg"), app5, "--image"])
        j = json.load(open(os.path.join(app5, "Media", "a.bundle.nps5seg", "manifest.json")))
        check(rc == 0 and j == {"format": "nps5pkgref/1", "total_size": 300, "pkg_path": "Media/a.bundle",
                                "pkg": os.path.join(t, "img.ffpkg")} and "sce_sys:" not in out, "image stubs: " + out)
        check(os.path.exists(os.path.join(app5, "sce_sys", "param.json.nps5seg", "manifest.json")), "sce_sys stubbed")
        # a helper that cannot start
        rc, _ = run(["/nonexistent/helper", "pkg", app4])
        check(rc == 3, "helper start failure")
        # sce_sys from the outer CNT container of a synthetic package (no game data)
        check_sce_sys(t)
    print("pkgref_stubs_test: %s" % ("all passed" if not fails else "%d FAILURES" % fails))
    return 1 if fails else 0


sys.exit(main())
