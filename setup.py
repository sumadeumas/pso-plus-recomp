#!/usr/bin/env python3
"""Get everything the build needs, in one go.  Safe to run again: finished steps are skipped.

  python setup.py --disc "<your game image>.iso" --modules "<folder with the two .sprx files>"
  python setup.py --disc "<your game image>.iso" --windows     (the Windows version only)

What it does, in order:
  1. checks the programs it needs are installed (Git; for the PS4 also 7-Zip and .NET; for Windows,
     Visual Studio's C++ tools)
  2. fetches the function list from pso-decomp (just text: names and sizes of the game's functions)
  3. PS4: downloads the two compilers into toolchain/ (LLVM 18.1.8 and the OpenOrbis PS4 toolchain v0.5.4)
  4. unpacks your game image into disc/ and checks it is the right version
  5. PS4: copies your two Sony graphics modules into ps4_modules/ and checks they are the right builds
  6. translates the game's code into C (gen/)

Then: python build_ps4.py  ->  build/ps4/pkg/IV0000-PSOR00001_00-PSORECOMP0000000.pkg
  or: python build.py      ->  build/host/psorecomp.exe   (Windows)

README.md, "Building", has the long version.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request

ROOT = os.path.dirname(os.path.abspath(__file__))
TOOLCHAIN = os.path.join(ROOT, "toolchain")
DL = os.path.join(TOOLCHAIN, "dl")

DECOMP_URL = "https://github.com/zeroz41/pso-decomp"
DECOMP_COMMIT = "b8f292728aaa83d3614d84c5db0976170ad93e8e"
LLVM = ("https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8/LLVM-18.1.8-win64.exe",
        "llvm.exe", "94af030060d88cc17e9f00ef1663ebdc1126b35e16bebdfa1e807984b70abd8f")
OPENORBIS = ("https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/download/v0.5.4/toolchain-llvm-18.tar.gz",
             "oo.tar.gz", "3c7cd5bb593ca74fa1c13fd59f3938dc0fc07985167f7275063019e63abe4526")
# PSO Episode I & II Plus, USA (GPOE8P), the revision pso-decomp matches
DOL_SHA1 = "0d85744b51d7379efb025a943d0cd5aaae2191a3"
# the 4.74 devkit builds (the ones RetroArch for PS4 ships); the runtime's patches are for exactly these
MODULES = {
    "libScePigletv2VSH.sprx": "69d6b3adc85b6edf5208b7f18fad3b2638ae7c4648f78880877bae3aa4202efd",
    "libSceShaccVSH.sprx": "0a64982b0d7e33701745ab5180a1d314c11980215e418d14e868c75de3ca1e12",
}


def step(n, text):
    print("\n[%d/6] %s" % (n, text), flush=True)


def fail(text):
    print("\nSTOPPED: " + text)
    sys.exit(1)


def file_hash(path, algo):
    h = hashlib.new(algo)
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def find_7zip():
    for p in (shutil.which("7z"), r"C:\Program Files\7-Zip\7z.exe", r"C:\Program Files (x86)\7-Zip\7z.exe"):
        if p and os.path.exists(p):
            return p
    return None


def check_programs(windows):
    step(1, "Checking the programs it needs")
    missing = []
    if not shutil.which("git"):
        missing.append("Git:     winget install --id Git.Git")
    if windows:
        sys.path.insert(0, ROOT)
        import build
        if not build.find_vcvars(required=False):
            missing.append("Visual Studio's C++ tools (README.md has the command)")
        if missing:
            fail("install these, open a new terminal, and run setup.py again:\n    " + "\n    ".join(missing))
        print("  all there")
        return
    if not find_7zip():
        missing.append("7-Zip:   winget install --id 7zip.7zip")
    try:
        runtimes = subprocess.run(["dotnet", "--list-runtimes"], capture_output=True, text=True).stdout
    except OSError:
        runtimes = ""
    if "Microsoft.NETCore.App" not in runtimes:  # the package maker (PkgTool) runs on .NET
        missing.append(".NET:    winget install --id Microsoft.DotNet.Runtime.8")
    if missing:
        fail("install these, open a new terminal, and run setup.py again:\n    " + "\n    ".join(missing))
    print("  all there")


def get_decomp():
    step(2, "Fetching the function list from pso-decomp")
    dst = os.path.join(ROOT, "pso-decomp")
    syms = os.path.join(dst, "config", "GPOE8P", "psov3", "symbols.txt")
    if os.path.exists(syms):
        head = subprocess.run(["git", "-C", dst, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        if head == DECOMP_COMMIT:
            print("  already there")
            return
        print("  pso-decomp/ is at a different commit (%s); the build was made against %s" % (head[:10], DECOMP_COMMIT[:10]))
        print("  leaving it as it is; delete pso-decomp/ and run setup.py again to use the tested one")
        return
    os.makedirs(dst, exist_ok=True)
    for cmd in (["git", "init", "-q"], ["git", "remote", "add", "origin", DECOMP_URL],
                ["git", "fetch", "-q", "--depth", "1", "origin", DECOMP_COMMIT], ["git", "checkout", "-q", "FETCH_HEAD"]):
        if subprocess.run(cmd, cwd=dst).returncode:
            fail("git could not fetch %s (is the internet connection up?)" % DECOMP_URL)
    if not os.path.exists(syms):
        fail("pso-decomp was fetched but has no symbols.txt")
    print("  done")


def download(url, name, sha256):
    path = os.path.join(DL, name)
    if os.path.exists(path) and file_hash(path, "sha256") == sha256:
        return path
    os.makedirs(DL, exist_ok=True)
    print("  downloading %s" % url)
    tmp = path + ".part"
    with urllib.request.urlopen(url) as r, open(tmp, "wb") as f:
        total = int(r.headers.get("Content-Length") or 0)
        got = 0
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            got += len(chunk)
            if total:
                print("\r  %d / %d MiB" % (got >> 20, total >> 20), end="", flush=True)
    print()
    if file_hash(tmp, "sha256") != sha256:
        os.remove(tmp)
        fail("%s did not download correctly (checksum differs); run setup.py again" % name)
    os.replace(tmp, path)
    return path


def get_toolchains():
    step(3, "Getting the compilers (about 530 MB to download)")
    llvm_dir = os.path.join(TOOLCHAIN, "llvm")
    if os.path.exists(os.path.join(llvm_dir, "bin", "clang.exe")):
        print("  LLVM: already there")
    else:
        exe = download(*LLVM)
        print("  unpacking LLVM")
        # the installer is a self-extracting archive: 7-Zip unpacks it without installing anything
        if subprocess.run([find_7zip(), "x", "-y", "-o" + llvm_dir, exe], stdout=subprocess.DEVNULL).returncode:
            fail("7-Zip could not unpack %s" % exe)
    oo_dir = os.path.join(TOOLCHAIN, "OpenOrbis", "PS4Toolchain")
    if os.path.exists(os.path.join(oo_dir, "link.x")):
        print("  OpenOrbis: already there")
    else:
        tgz = download(*OPENORBIS)
        print("  unpacking OpenOrbis")
        with tarfile.open(tgz) as t:  # holds OpenOrbis/PS4Toolchain/...
            t.extractall(TOOLCHAIN, filter="data") if sys.version_info >= (3, 12) else t.extractall(TOOLCHAIN)
        if not os.path.exists(os.path.join(oo_dir, "link.x")):
            fail("OpenOrbis unpacked, but not where expected (%s)" % oo_dir)
    print("  done")


def get_disc(image):
    step(4, "Unpacking your game")
    dol = os.path.join(ROOT, "disc", "files", "PsoV3.dol")
    if not os.path.exists(dol):
        if not image:
            fail('give your game image: python setup.py --disc "D:\\path\\to\\game.iso"\n'
                 "    (an .iso, .gcm or .ciso of Phantasy Star Online Episode I & II Plus, USA)")
        if not os.path.exists(image):
            fail("there is no file %s" % image)
        if subprocess.run([sys.executable, os.path.join(ROOT, "tools", "extract_disc.py"), image,
                           os.path.join(ROOT, "disc")]).returncode:
            fail("the image could not be unpacked")
    if not os.path.exists(dol):
        fail("disc/files/PsoV3.dol is missing: is that the right game?")
    if file_hash(dol, "sha1") != DOL_SHA1:
        fail("this is a different version of the game (PsoV3.dol SHA-1 %s); it must be\n"
             "    Phantasy Star Online Episode I & II Plus, USA (GPOE8P). Delete disc/ and try another image."
             % file_hash(dol, "sha1"))
    print("  right version")


def get_modules(src_dir):
    step(5, "Checking your Sony graphics modules")
    dst = os.path.join(ROOT, "ps4_modules")
    os.makedirs(dst, exist_ok=True)
    for name, digest in MODULES.items():
        path = os.path.join(dst, name)
        if not os.path.exists(path) and src_dir:
            src = os.path.join(src_dir, name)
            if os.path.exists(src):
                shutil.copyfile(src, path)
        if not os.path.exists(path):
            fail("%s is missing. Put both .sprx files in one folder and run\n"
                 '    python setup.py --modules "<that folder>"   (README.md says where they come from)' % name)
        if file_hash(path, "sha256") != digest:
            os.remove(path)
            fail("%s is not the 4.74 devkit build this needs (checksum differs); removed it" % name)
    print("  both right")


def generate():
    step(6, "Translating the game's code into C (a few minutes the first time)")
    sys.path.insert(0, ROOT)
    import build
    build.regen(False)
    print("  done")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--disc", help="your game image (.iso, .gcm or .ciso)")
    ap.add_argument("--modules", help="folder holding libScePigletv2VSH.sprx and libSceShaccVSH.sprx")
    ap.add_argument("--windows", action="store_true", help="only what the Windows version needs")
    args = ap.parse_args()
    if sys.platform != "win32":
        fail("the build scripts are written for Windows")
    check_programs(args.windows)
    get_decomp()
    if args.windows:
        step(3, "Compilers: Visual Studio's (already checked)")
    else:
        get_toolchains()
    get_disc(args.disc)
    if args.windows:
        step(5, "Sony graphics modules: not needed on Windows")
    else:
        get_modules(args.modules)
    generate()
    if args.windows:
        print("\nAll set. Now build it:\n    python build.py\nand play:\n    build\\host\\psorecomp.exe disc\n")
    else:
        print("\nAll set. Now build the package:\n    python build_ps4.py\n")


if __name__ == "__main__":
    main()
