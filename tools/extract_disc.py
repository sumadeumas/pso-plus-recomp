#!/usr/bin/env python3
"""Extract a GameCube disc image (ISO/GCM or CISO) into a directory.

Usage: extract_disc.py <image> <outdir>

Writes <outdir>/sys/{boot.bin,bi2.bin,apploader.img,main.dol,fst.bin} and
<outdir>/files/... and prints SHA-1 of files/PsoV3.dol if present.
"""
import hashlib
import os
import struct
import sys


class Disc:
    """Random-access reader that hides the CISO block map."""

    def __init__(self, path):
        self.f = open(path, "rb")
        head = self.f.read(0x8000)
        if head[:4] == b"CISO":
            self.block = struct.unpack("<I", head[4:8])[0]
            self.map = []
            n = 0
            for present in head[8:]:
                self.map.append(n if present else -1)
                n += present
            self.base = 0x8000
        else:
            self.block = None

    def read(self, off, size):
        if self.block is None:
            self.f.seek(off)
            return self.f.read(size)
        out = bytearray()
        while size:
            bi, bo = divmod(off, self.block)
            n = min(size, self.block - bo)
            phys = self.map[bi] if bi < len(self.map) else -1
            if phys < 0:
                out += bytes(n)
            else:
                self.f.seek(self.base + phys * self.block + bo)
                chunk = self.f.read(n)
                out += chunk + bytes(n - len(chunk))
            off += n
            size -= n
        return bytes(out)


def dol_size(hdr):
    offs = struct.unpack(">18I", hdr[0x00:0x48])
    sizes = struct.unpack(">18I", hdr[0x90:0xD8])
    return max(o + s for o, s in zip(offs, sizes))


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def main():
    image, out = sys.argv[1], sys.argv[2]
    d = Disc(image)
    boot = d.read(0, 0x440)
    print("Game ID:", boot[:6].decode(), "rev", boot[7])
    dol_off, fst_off, fst_size = struct.unpack(">3I", boot[0x420:0x42C])
    write(os.path.join(out, "sys", "boot.bin"), boot)
    write(os.path.join(out, "sys", "bi2.bin"), d.read(0x440, 0x2000))
    ah = d.read(0x2440, 0x20)
    asz = 0x20 + struct.unpack(">I", ah[0x14:0x18])[0] + struct.unpack(">I", ah[0x18:0x1C])[0]
    write(os.path.join(out, "sys", "apploader.img"), d.read(0x2440, asz))
    write(os.path.join(out, "sys", "main.dol"), d.read(dol_off, dol_size(d.read(dol_off, 0x100))))
    fst = d.read(fst_off, fst_size)
    write(os.path.join(out, "sys", "fst.bin"), fst)

    count = struct.unpack(">I", fst[8:12])[0]
    strtab = count * 12

    def name(i):
        o = strtab + (struct.unpack(">I", fst[i * 12:i * 12 + 4])[0] & 0xFFFFFF)
        return fst[o:fst.index(b"\0", o)].decode("shift-jis")

    nfiles = 0
    stack = [(count, os.path.join(out, "files"))]  # (end index, path)
    i = 1
    while i < count:
        while i >= stack[-1][0]:
            stack.pop()
        flags = fst[i * 12]
        a, b = struct.unpack(">II", fst[i * 12 + 4:i * 12 + 12])
        p = os.path.join(stack[-1][1], name(i))
        if flags & 1:
            os.makedirs(p, exist_ok=True)
            stack.append((b, p))
        else:
            write(p, d.read(a, b))
            nfiles += 1
        i += 1
    print("Extracted", nfiles, "files")
    game = os.path.join(out, "files", "PsoV3.dol")
    if os.path.exists(game):
        print("PsoV3.dol SHA-1:", hashlib.sha1(open(game, "rb").read()).hexdigest())


if __name__ == "__main__":
    main()
