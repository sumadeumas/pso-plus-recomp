#!/usr/bin/env python3
"""Build the recompiled game for the Windows development host (MSVC).

  python build.py            regenerate C if needed, compile changed files, link
  python build.py --regen    force regeneration of the recompiled C
  python build.py --gen      only regenerate the C (all the PS4 build needs; no Visual Studio)

Needs Visual Studio 2019 or later with the C++ build tools (found with vswhere).

Output: build/host/psorecomp.exe
"""
import concurrent.futures as cf
import glob
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
GEN = os.path.join(ROOT, "gen")
RT = os.path.join(ROOT, "runtime")
WATCH = "--watch" in sys.argv
# --clang: compile with the PS4's compiler (clang) for the PS4's CPU type, into build/host_clang,
# so speed measured on Windows reflects what the PS4 build gets.
CLANG = "--clang" in sys.argv
OUT = os.path.join(ROOT, "build", "host_watch" if WATCH else "host_clang" if CLANG else "host")
DOL = os.path.join(ROOT, "disc", "files", "PsoV3.dol")
SYMS = os.path.join(ROOT, "pso-decomp", "config", "GPOE8P", "psov3", "symbols.txt")
# SDK libraries that talk to hardware: replaced natively, never recompiled.
STUB_UNITS = r"^(ai|amcstubs|ar|card|db|dsp|dvd|exi|gba|gx|odemuexi2|odenotstub|pad|si|vi|TRK_MINNOW_DOLPHIN)/"


def find_vcvars(required=True):
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    if os.path.exists(vswhere):
        out = subprocess.run([vswhere, "-latest", "-products", "*", "-requires",
                              "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
                             capture_output=True, text=True).stdout.strip()
        if out:
            path = os.path.join(out.splitlines()[0], "VC", "Auxiliary", "Build", "vcvars64.bat")
            if os.path.exists(path):
                return path
    if not required:
        return None
    sys.exit("Visual Studio's C++ build tools were not found (needed for the Windows build only)")


def msvc_env():
    out = subprocess.check_output('"%s" >nul && set' % find_vcvars(), shell=True, text=True)
    env = dict(l.split("=", 1) for l in out.splitlines() if "=" in l)
    path = next(v for k, v in env.items() if k.upper() == "PATH")
    global CL, LINK
    CL = shutil.which("cl", path=path)
    LINK = os.path.join(os.path.dirname(CL), "link.exe")
    return env


def newer(src, dst, extra=()):
    if not os.path.exists(dst):
        return True
    t = os.path.getmtime(dst)
    return any(os.path.getmtime(p) > t for p in (src, *extra))


def regen(force):
    stamp = os.path.join(GEN, ".stamp")
    deps = [DOL, SYMS, os.path.join(ROOT, "tools", "recomp.py"), os.path.join(ROOT, "disc", "files", "movie.rel")] + glob.glob(os.path.join(RT, "*.c"))
    if not force and os.path.exists(stamp) and all(os.path.getmtime(p) <= os.path.getmtime(stamp) for p in deps):
        return
    # Regenerate into a scratch dir and only replace files whose content
    # changed, so unchanged translation units are not recompiled.
    tmp = os.path.join(ROOT, "build", "gen.tmp")
    os.makedirs(tmp, exist_ok=True)
    subprocess.check_call([sys.executable, os.path.join(ROOT, "tools", "recomp.py"), "--dol", DOL,
                           "--symbols", SYMS, "--out", tmp, "--hle-dir", RT,
                           "--splits", os.path.join(os.path.dirname(SYMS), "splits.txt"),
                           "--stub-units", STUB_UNITS,
                           "--rel", "rel_movie=" + os.path.join(ROOT, "disc", "files", "movie.rel")])
    os.makedirs(GEN, exist_ok=True)
    fresh = set(os.listdir(tmp))
    for name in os.listdir(GEN):
        if name not in fresh and name != ".stamp":
            os.remove(os.path.join(GEN, name))
    changed = 0
    for name in fresh:
        new = open(os.path.join(tmp, name), "rb").read()
        dst = os.path.join(GEN, name)
        if not os.path.exists(dst) or open(dst, "rb").read() != new:
            open(dst, "wb").write(new)
            changed += 1
        os.remove(os.path.join(tmp, name))
    open(stamp, "w").close()
    print("regen: %d generated files changed" % changed)


def main():
    regen("--regen" in sys.argv)
    if "--gen" in sys.argv:
        return
    env = msvc_env()
    os.makedirs(OUT, exist_ok=True)
    opt = "/Od" if "--debug" in sys.argv else "/O2"
    defs = ["/DPPC_WATCH"] if WATCH else []
    headers_rt = glob.glob(os.path.join(RT, "*.h"))
    # ppc_funcs.h / ppc_symbols.h only change when function boundaries or
    # symbols change; runtime sources depend on them, generated code only on ppc.h.
    jobs = []
    for src in sorted(glob.glob(os.path.join(GEN, "*.c"))):
        obj = os.path.join(OUT, os.path.basename(src)[:-2] + ".obj")
        if newer(src, obj, [os.path.join(RT, "ppc.h")]):
            jobs.append((src, obj))
    for src in sorted(glob.glob(os.path.join(RT, "*.c"))):
        obj = os.path.join(OUT, "rt_" + os.path.basename(src)[:-2] + ".obj")
        if newer(src, obj, headers_rt + [os.path.join(GEN, "ppc_symbols.h")]):
            jobs.append((src, obj))

    # Drop objects whose source file no longer exists.
    wanted = {os.path.basename(o) for _, o in jobs}
    wanted |= {os.path.basename(src)[:-2] + ".obj" for src in glob.glob(os.path.join(GEN, "*.c"))}
    wanted |= {"rt_" + os.path.basename(src)[:-2] + ".obj" for src in glob.glob(os.path.join(RT, "*.c"))}
    for obj in glob.glob(os.path.join(OUT, "*.obj")):
        if os.path.basename(obj) not in wanted:
            os.remove(obj)

    def compile_one(job):
        src, obj = job
        cmd = [CL, "/nologo", "/c", opt, "/GS-", "/Gy-", "/W3", "/D_CRT_SECURE_NO_WARNINGS", *defs,
               "/I" + RT, "/I" + GEN, "/Fo" + obj, src]
        if CLANG:
            cmd = [os.path.join(ROOT, "toolchain", "llvm", "bin", "clang-cl.exe")] + cmd[1:] + [
                "/clang:-march=btver2", "/clang:-ffp-contract=off", "-Wno-everything"]
        p = subprocess.run(cmd, env=env, capture_output=True, text=True)
        return src, p.returncode, (p.stdout + p.stderr)

    failed = False
    with cf.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
        for n, (src, rc, out) in enumerate(ex.map(compile_one, jobs), 1):
            lines = [l for l in out.splitlines() if l.strip() and l.strip() != os.path.basename(src)]
            print("[%d/%d] %s%s" % (n, len(jobs), os.path.basename(src), "  FAILED" if rc else ""), flush=True)
            if lines:
                print("\n".join(lines[:40]))
            failed |= rc != 0
    if failed:
        sys.exit(1)

    exe = os.path.join(OUT, "psorecomp.exe")
    objs = glob.glob(os.path.join(OUT, "*.obj"))
    if jobs or not os.path.exists(exe):
        rsp = os.path.join(OUT, "link.rsp")
        open(rsp, "w").write("\n".join('"%s"' % o for o in objs))
        subprocess.check_call([LINK, "/nologo", "/OUT:" + exe, "/STACK:268435456", "/DEBUG:NONE", "/MAP:" + exe[:-4] + ".map",
                               "/INCREMENTAL:NO", "@" + rsp], env=env)
    print("built", exe)


if __name__ == "__main__":
    main()
