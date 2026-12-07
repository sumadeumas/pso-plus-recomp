#!/usr/bin/env python3
"""Build the recompiled game for PS4 with the OpenOrbis toolchain.

  python build_ps4.py          compile changed files, link, make eboot.bin and the .pkg

Toolchains are expected in toolchain/llvm (LLVM 18) and
toolchain/OpenOrbis/PS4Toolchain; setup.py puts them there.
Output: build/ps4/pkg/IV0000-PSOR00001_00-PSORECOMP0000000.pkg
"""
import concurrent.futures as cf
import glob
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "tools"))
from gp4 import write_gp4  # noqa: E402

ROOT = os.path.dirname(os.path.abspath(__file__))
GEN = os.path.join(ROOT, "gen")
RT = os.path.join(ROOT, "runtime")
OUT = os.path.join(ROOT, "build", "ps4")
PKG = os.path.join(OUT, "pkg")
LLVM = os.path.join(ROOT, "toolchain", "llvm", "bin")
OO = os.path.join(ROOT, "toolchain", "OpenOrbis", "PS4Toolchain")
OOBIN = os.path.join(OO, "bin", "windows")
SAMPLE = os.path.join(OO, "samples", "hello_world")

TITLE = "PSO Episode I & II Plus"
TITLE_ID = "PSOR00001"
CONTENT_ID = "IV0000-%s_00-PSORECOMP0000000" % TITLE_ID
VERSION = "1.00"
# Piglet is a system-shell library: it only opens a display for a process signed with system-level
# authorisation (same values as the OpenOrbis piglet sample), in a package of category "gde".
SYS_AUTHINFO = ("000000000000000000000000001C004000FF000000000080000000000000000000000000000000000000008000400040"
                "000000000000008000000000000000080040FFFF000000F0000000000000000000000000000000000000000000000000"
                "00000000000000000000000000000000000000000000000000000000000000000000000000000000")

CFLAGS = ["--target=x86_64-pc-freebsd12-elf", "-fPIC", "-funwind-tables", "-c", "-O2", "-gline-tables-only", "-ffp-contract=off", "-D__PS4__", "-fvisibility=hidden",
          "-march=btver2",  # the PS4's Jaguar cores: SSE4.2, AVX, BMI1 (no AVX2, no FMA)
          "-Wno-unused-label", "-Wno-unused-value", "-Wno-parentheses-equality",
          "-isysroot", OO, "-isystem", os.path.join(OO, "include"), "-I" + RT, "-I" + GEN]
EXTRA_DEFS = []
CFLAGS += EXTRA_DEFS


def newer(src, dst, extra=()):
    if not os.path.exists(dst):
        return True
    t = os.path.getmtime(dst)
    return any(os.path.getmtime(p) > t for p in (src, *extra))


def run(cmd, **kw):
    p = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if p.returncode:
        print(" ".join(cmd[:3]), "...\n", p.stdout, p.stderr)
        sys.exit(1)
    return p.stdout


def write_icon(out):
    """The home screen icon: the game's own memory card icon for character saves (vms_icon2.tp,
    32x32 RGB5A3 in 4x4 tiles), from the user's disc, scaled to 512x512 without smoothing."""
    import struct
    import zlib
    raw = open(os.path.join(ROOT, "disc", "files", "vms_icon2.tp"), "rb").read()
    px = [[(0, 0, 0)] * 32 for _ in range(32)]
    i = 0
    for ty in range(0, 32, 4):
        for tx in range(0, 32, 4):
            for y in range(4):
                for x in range(4):
                    v = raw[i] << 8 | raw[i + 1]
                    i += 2
                    if v & 0x8000:
                        r, g, b, a = (v >> 10 & 31) * 255 // 31, (v >> 5 & 31) * 255 // 31, (v & 31) * 255 // 31, 255
                    else:
                        r, g, b, a = (v >> 8 & 15) * 17, (v >> 4 & 15) * 17, (v & 15) * 17, (v >> 12 & 7) * 255 // 7
                    px[ty + y][tx + x] = (r * a // 255, g * a // 255, b * a // 255)  # over black
    rows = b"".join(b"\0" + b"".join(bytes(px[y // 16][x // 16]) for x in range(512)) for y in range(512))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    with open(out, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 512, 512, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))


def main():
    import build  # the generated C (gen/), made again if the game code or the runtime's hooks changed
    build.regen(False)
    os.makedirs(OUT, exist_ok=True)
    jobs = []
    for src in sorted(glob.glob(os.path.join(GEN, "*.c"))):
        obj = os.path.join(OUT, os.path.basename(src)[:-2] + ".o")
        if newer(src, obj, [os.path.join(RT, "ppc.h")]):
            jobs.append((src, obj))
    for src in sorted(glob.glob(os.path.join(RT, "*.c"))):
        obj = os.path.join(OUT, "rt_" + os.path.basename(src)[:-2] + ".o")
        if newer(src, obj, glob.glob(os.path.join(RT, "*.h")) + [os.path.join(GEN, "ppc_symbols.h")]):
            jobs.append((src, obj))

    wanted = {os.path.basename(src)[:-2] + ".o" for src in glob.glob(os.path.join(GEN, "*.c"))}
    wanted |= {"rt_" + os.path.basename(src)[:-2] + ".o" for src in glob.glob(os.path.join(RT, "*.c"))}
    for obj in glob.glob(os.path.join(OUT, "*.o")):
        if os.path.basename(obj) not in wanted:
            os.remove(obj)

    def compile_one(job):
        src, obj = job
        p = subprocess.run([os.path.join(LLVM, "clang.exe")] + CFLAGS + ["-o", obj, src],
                           capture_output=True, text=True)
        return src, p.returncode, p.stdout + p.stderr

    failed = False
    with cf.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
        for n, (src, rc, out) in enumerate(ex.map(compile_one, jobs), 1):
            print("[%d/%d] %s%s" % (n, len(jobs), os.path.basename(src), "  FAILED" if rc else ""), flush=True)
            if out.strip():
                print("\n".join(out.splitlines()[:30]))
            failed |= rc != 0
    if failed:
        sys.exit(1)

    # The game is a module (psorecomp.prx); eboot.bin is a small launcher that loads it.
    env = dict(os.environ, OO_PS4_TOOLCHAIN=OO, DOTNET_ROLL_FORWARD="Major")  # PkgTool targets .NET Core 3.0
    os.makedirs(os.path.join(PKG, "sce_sys", "about"), exist_ok=True)
    os.makedirs(os.path.join(PKG, "sce_module"), exist_ok=True)
    lld = [os.path.join(LLVM, "ld.lld.exe"), "-m", "elf_x86_64", "-pie", "--script", os.path.join(OO, "link.x"),
           "--eh-frame-hdr", "-L" + os.path.join(OO, "lib")]
    fself = os.path.join(OOBIN, "create-fself.exe")

    elf = os.path.join(OUT, "psorecomp.elf")
    rsp = os.path.join(OUT, "link.rsp")
    objs = glob.glob(os.path.join(OUT, "*.o"))
    open(rsp, "w").write("\n".join('"%s"' % o.replace("\\", "/") for o in objs))
    run(lld + ["@" + rsp, "-o", elf, "--export-dynamic-symbol=game_main", "-lc", "-lkernel", "-lSceNet", "-lSceSysmodule",
               "-lSceSystemService", "-lSceUserService", "-lScePad", "-lSceAudioOut", os.path.join(OO, "lib", "crtlib.o")])
    # psorecomp.elf keeps the line tables; the module on the console is made from a copy without them.
    stripped = os.path.join(OUT, "psorecomp.stripped.elf")
    run([os.path.join(LLVM, "llvm-objcopy.exe"), "--strip-debug", elf, stripped])
    run([fself, "-in=" + stripped, "-out=" + os.path.join(OUT, "psorecomp.oelf"),
         "--lib", os.path.join(PKG, "psorecomp.prx"), "--paid", "0x3800000000000011"], env=env)

    ldir = os.path.join(OUT, "loader")
    os.makedirs(ldir, exist_ok=True)
    lobj = os.path.join(ldir, "loader.obj")
    run([os.path.join(LLVM, "clang.exe"), "--target=x86_64-pc-freebsd12-elf", "-fPIC", "-funwind-tables", "-c", "-O2",
         "-isysroot", OO, "-isystem", os.path.join(OO, "include"), *EXTRA_DEFS, "-o", lobj,
         os.path.join(ROOT, "ps4_loader", "loader.c")])
    lelf = os.path.join(ldir, "loader.elf")
    run(lld + [lobj, "-o", lelf, "-lc", "-lkernel", os.path.join(OO, "lib", "crt1.o")])
    run([fself, "-in=" + lelf, "-out=" + os.path.join(ldir, "loader.oelf"),
         "--eboot", os.path.join(PKG, "eboot.bin"), "--paid", "0x3800000000000035", "--authinfo", SYS_AUTHINFO], env=env)

    # the graphics modules must be the builds the runtime's patch offsets belong to
    import hashlib
    for name, digest in (("libScePigletv2VSH.sprx", "69d6b3adc85b6edf5208b7f18fad3b2638ae7c4648f78880877bae3aa4202efd"),
                         ("libSceShaccVSH.sprx", "0a64982b0d7e33701745ab5180a1d314c11980215e418d14e868c75de3ca1e12")):
        mp = os.path.join(ROOT, "ps4_modules", name)
        if not os.path.exists(mp) or hashlib.sha256(open(mp, "rb").read()).hexdigest() != digest:
            sys.exit("ps4_modules/%s is missing or is not the 4.74 devkit build" % name)

    shutil.copy(os.path.join(SAMPLE, "sce_sys", "about", "right.sprx"), os.path.join(PKG, "sce_sys", "about"))
    write_icon(os.path.join(PKG, "sce_sys", "icon0.png"))
    for m in glob.glob(os.path.join(SAMPLE, "sce_module", "*.prx")):
        shutil.copy(m, os.path.join(PKG, "sce_module"))

    pkgtool = os.path.join(OOBIN, "PkgTool.Core.exe")
    sfo = os.path.join(PKG, "sce_sys", "param.sfo")
    run([pkgtool, "sfo_new", sfo], env=env)
    for key, typ, size, val in [
            ("APP_TYPE", "Integer", 4, "1"), ("APP_VER", "Utf8", 8, VERSION), ("ATTRIBUTE", "Integer", 4, "0"),
            ("CATEGORY", "Utf8", 4, "gde"), ("FORMAT", "Utf8", 4, "obs"), ("CONTENT_ID", "Utf8", 48, CONTENT_ID),
            ("DOWNLOAD_DATA_SIZE", "Integer", 4, "0"), ("SYSTEM_VER", "Integer", 4, "0"),
            ("TITLE", "Utf8", 128, TITLE), ("TITLE_ID", "Utf8", 12, TITLE_ID), ("VERSION", "Utf8", 8, VERSION)]:
        run([pkgtool, "sfo_setentry", sfo, key, "--type", typ, "--maxsize", str(size), "--value", val], env=env)

    # Everything in one package: the executable, the two graphics modules (ps4_modules/, the user's own
    # copies) and the game data (disc/), referenced in place rather than copied.
    files = [(n, n) for n in ["eboot.bin", "psorecomp.prx", "sce_sys/about/right.sprx", "sce_sys/param.sfo", "sce_sys/icon0.png"]]
    files += [("sce_module/" + os.path.basename(m),) * 2 for m in glob.glob(os.path.join(PKG, "sce_module", "*.prx"))]
    for m in sorted(glob.glob(os.path.join(ROOT, "ps4_modules", "*.sprx"))):
        files.append(("sce_module/" + os.path.basename(m), m))
    open(os.path.join(OUT, "psorecomp.cfg"), "w", newline="\n").write("aspect=wide\n")
    files.append(("psorecomp.cfg", os.path.join(OUT, "psorecomp.cfg")))
    # PlayStation button art (tools/make_ps_buttons.py; made from the game's own texture)
    for t in sorted(glob.glob(os.path.join(ROOT, "textures", "ps", "*.tga"))):
        files.append(("textures/ps/" + os.path.basename(t), t))
    if "--no-data" not in sys.argv:
        for base in ("sys", "files"):
            for dp, _, names in os.walk(os.path.join(ROOT, "disc", base)):
                for n in sorted(names):
                    src = os.path.join(dp, n)
                    files.append(("disc/" + os.path.relpath(src, os.path.join(ROOT, "disc")).replace("\\", "/"), src))
    write_gp4(os.path.join(PKG, "pkg.gp4"), CONTENT_ID, files)
    print("packaging %d files, %d MB" % (len(files), sum(
        os.path.getsize(s if os.path.isabs(s) else os.path.join(PKG, s)) for _, s in files) >> 20), flush=True)
    print(run([pkgtool, "pkg_build", "pkg.gp4", "."], cwd=PKG, env=env).strip()[-400:])
    for p in glob.glob(os.path.join(PKG, "*.pkg")):
        print("built", p, os.path.getsize(p), "bytes")


if __name__ == "__main__":
    main()
