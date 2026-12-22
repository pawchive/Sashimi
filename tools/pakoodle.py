#!/usr/bin/env python3
"""Extract Oodle-compressed files from the WASABI pak using the oozle helper.

Usage:
  pakoodle.py <pak> list [substr]
  pakoodle.py <pak> extract <out_dir> <substr> [...]
  pakoodle.py <pak> read <substr>        # print first readable file matching

Requires work/oozle/target/x86_64-apple-darwin/release/oozle_block (built from
the ymelois/oozle Oodle clean-room decompressor; run under Rosetta on arm64).
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
OOZLE = os.path.join(HERE, "..", "work", "oozle", "target", "x86_64-apple-darwin", "release", "oozle_block")
BLOCK_UNCOMPRESSED = 0x40000  # -compressionblocksize=256KB


class Pak:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.f.seek(0, 2)
        n = self.f.tell()
        self.f.seek(n - 0xcc)
        t = self.f.read()
        _, ver, ioff, isz = struct.unpack_from("<IiqQ", t, 0)
        self.comp = [t[44 + i * 32:76 + i * 32].rstrip(b"\0").decode() for i in range(5)]
        self.f.seek(ioff)
        ix = self.f.read(isz)
        p = 0

        def u32():
            nonlocal p
            v = struct.unpack_from("<I", ix, p)[0]
            p += 4
            return v

        def i64():
            nonlocal p
            v = struct.unpack_from("<q", ix, p)[0]
            p += 8
            return v

        def fstr(b, q):
            l = struct.unpack_from("<i", b, q)[0]
            q += 4
            if l < 0:
                s = b[q:q - 2 * l].decode("utf-16le")[:-1]
                q += -2 * l
            else:
                s = b[q:q + l][:-1].decode()
                q += l
            return s, q

        mount, p = fstr(ix, p)
        u32()
        i64()
        if u32():
            p += 8 + 8 + 20
        assert u32()
        self.fdo = i64()
        self.fds = i64()
        p += 20
        el = u32()
        self.enc = ix[p:p + el]
        self.f.seek(self.fdo)
        fd = self.f.read(self.fds)
        q = 0

        def r32(b, qq):
            return struct.unpack_from("<i", b, qq)[0], qq + 4

        nd, q = r32(fd, q)
        self.files = []
        for _ in range(nd):
            d, q = fstr(fd, q)
            nf, q = r32(fd, q)
            for _ in range(nf):
                nm, q = fstr(fd, q)
                eo, q = r32(fd, q)
                self.files.append((d + nm, eo))

    def decode(self, o):
        enc = self.enc
        v = struct.unpack_from("<I", enc, o)[0]
        o += 4
        if (v & 0x3f) == 0x3f:
            o += 4
        cm = (v >> 23) & 0x3f
        if v >> 31:
            off = struct.unpack_from("<I", enc, o)[0]
            o += 4
        else:
            off = struct.unpack_from("<Q", enc, o)[0]
            o += 8
        if v & (1 << 30):
            us = struct.unpack_from("<I", enc, o)[0]
            o += 4
        else:
            us = struct.unpack_from("<Q", enc, o)[0]
            o += 8
        if cm:
            if v & (1 << 29):
                sz = struct.unpack_from("<I", enc, o)[0]
                o += 4
            else:
                sz = struct.unpack_from("<Q", enc, o)[0]
                o += 8
        else:
            sz = us
        encr = (v >> 22) & 1
        bc = (v >> 6) & 0xffff
        hdr = 53 + ((4 + 16 * bc) if cm else 0)
        blocks = []
        if cm and bc:
            if bc == 1 and not encr:
                blocks = [(hdr, hdr + sz)]
            else:
                s = hdr
                for _ in range(bc):
                    b = struct.unpack_from("<I", enc, o)[0]
                    o += 4
                    blocks.append((s, s + b))
                    s += b + ((16 - b % 16) % 16 if encr else 0)
        return off, us, sz, cm, encr, blocks

    def find(self, substr):
        return [(nm, eo) for nm, eo in self.files if substr in nm]

    def extract(self, nm, eo):
        off, us, sz, cm, encr, blocks = self.decode(eo)
        if encr:
            raise Exception("encrypted")
        if not cm:
            self.f.seek(off + 53)
            return self.f.read(us)
        codec = self.comp[cm - 1].lower()
        out = bytearray()
        remaining = us
        with tempfile.TemporaryDirectory() as td:
            for idx, (a, b) in enumerate(blocks):
                self.f.seek(off + a)
                data = self.f.read(b - a)
                if codec == "zlib":
                    import zlib
                    out += zlib.decompress(data)
                    continue
                if codec != "oodle":
                    raise Exception("codec " + codec)
                want = min(BLOCK_UNCOMPRESSED, remaining)
                inp = os.path.join(td, "blk")
                outp = os.path.join(td, "out")
                open(inp, "wb").write(data)
                r = subprocess.run(["arch", "-x86_64", OOZLE, inp, str(want), outp],
                                   capture_output=True, text=True)
                if r.returncode != 0:
                    raise Exception(f"oodle block {idx} failed: {r.stderr.strip()}")
                chunk = open(outp, "rb").read()
                out += chunk
                remaining -= want
        return bytes(out)


def main():
    pak = Pak(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == "list":
        sub = sys.argv[3] if len(sys.argv) > 3 else ""
        for nm, eo in pak.files:
            if sub in nm:
                off, us, sz, cm, encr, blocks = pak.decode(eo)
                print(f"{us:9d} cm={cm} encr={encr} blocks={len(blocks)} {nm}")
    elif cmd == "extract":
        outdir = sys.argv[3]
        subs = sys.argv[4:]
        for nm, eo in pak.files:
            if any(s in nm for s in subs):
                try:
                    data = pak.extract(nm, eo)
                    safe = nm.replace("../../..", "").lstrip("/")
                    p = os.path.join(outdir, safe)
                    os.makedirs(os.path.dirname(p), exist_ok=True)
                    open(p, "wb").write(data)
                    print(f"OK  {len(data):9d} {nm}")
                except Exception as e:
                    print(f"ERR {nm}: {e}")
    elif cmd == "read":
        sub = sys.argv[3]
        hits = pak.find(sub)
        if not hits:
            sys.exit("no match")
        nm, eo = hits[0]
        sys.stdout.buffer.write(pak.extract(nm, eo))


if __name__ == "__main__":
    main()
