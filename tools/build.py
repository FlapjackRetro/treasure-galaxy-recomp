#!/usr/bin/env python3
"""
build.py - lift your TGX.EXE to C and build the recomp. Linux and Windows (MSYS2).

    python3 tools/build.py [--game DIR] [--headless] [--debug] [--jobs N]

Steps:
  1. find TGX.EXE (--game, else this folder's parent, else this folder)
  2. fetch pcrecomp into .pcrecomp/ if PCRECOMP_HOME is not set (pinned commit)
  3. lift to C (tools/lift_full.py) -> gen/
  4. cmake configure + build -> build/tgx (build/tgx.exe on Windows)

Nothing from the game is stored in git: gen/ is generated from your own copy
on your own machine.
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PCRECOMP_URL = "https://github.com/sp00nznet/pcrecomp.git"
PCRECOMP_REV = "2adc02fec0702933325801aa7b29a7646321857f"   # the revision this project was brought up on


def run(cmd, **kw):
    print("+ " + " ".join(cmd), flush=True)
    subprocess.check_call(cmd, **kw)


def find_exe(game):
    cands = [game] if game else [os.path.dirname(ROOT), ROOT, os.getcwd()]
    for d in cands:
        if d and os.path.isdir(d):
            for n in os.listdir(d):
                if n.upper() == "TGX.EXE":
                    return os.path.join(d, n)
    sys.exit("TGX.EXE not found; pass --game <folder with TGX.EXE and TG001.DAT..TG003.DAT>")


# The copy this project was lifted from (title screen: "V1.0 Copyright (c) 1994 The Learning Company").
KNOWN = {
    "TGX.EXE": "34b71a66d8d22f0cebfcb5be3b6e498c3c2790d1a000926c389f570b4270de4a",
    "TG001.DAT": "2f11f00955c37483ca9bb6bb10fb0b6e5e371b419835f66312ad3c6a21fc3b87",
    "TG002.DAT": "86560223610eb5c75da25f97f61207db53571453230a8325454b6a2ba41ca232",
    "TG003.DAT": "7eb27b94c408db5fe5bdd675475c0b4d52f44731b302eb7f5e206f134f228d07",
}


def check_versions(game_dir):
    import hashlib
    bad = []
    for name, want in KNOWN.items():
        path = next((os.path.join(game_dir, n) for n in os.listdir(game_dir) if n.upper() == name), None)
        if not path:
            bad.append(f"{name}: missing")
            continue
        got = hashlib.sha256(open(path, "rb").read()).hexdigest()
        if got != want:
            bad.append(f"{name}: sha256 {got}\n      expected {want}")
    if bad:
        print("WARNING: this is not the Treasure Galaxy! v1.0 the recomp was made from:")
        for b in bad:
            print("  " + b)
        print("The build continues, but expect crashes or wrong behaviour.")
    else:
        print("game files: Treasure Galaxy! v1.0 (TGX.EXE and TG001..TG003.DAT match)")


def pcrecomp_home():
    env = os.environ.get("PCRECOMP_HOME") or os.environ.get("PCRECOMP")
    if env and os.path.isdir(os.path.join(env, "tools", "lift")):
        return os.path.abspath(env)
    home = os.path.join(ROOT, ".pcrecomp")
    if not os.path.isdir(os.path.join(home, "tools", "lift")):
        run(["git", "clone", "-q", PCRECOMP_URL, home])
        run(["git", "-C", home, "checkout", "-q", PCRECOMP_REV])
    return home


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--game", help="folder holding TGX.EXE (default: parent of this repo)")
    ap.add_argument("--headless", action="store_true", help="build without SDL2 (scripted/testing only)")
    ap.add_argument("--debug", action="store_true", help="debug build in build-dbg/")
    ap.add_argument("--trace", action="store_true",
                    help="record the functions entered and print them on a dispatch miss (slower; build-trace/)")
    ap.add_argument("--jobs", type=int, default=0)
    ap.add_argument("--build-dir", default=None)
    a = ap.parse_args()

    exe = find_exe(a.game)
    print(f"game: {exe}")
    check_versions(os.path.dirname(exe))
    pc = pcrecomp_home()
    os.environ["PCRECOMP_HOME"] = pc

    os.makedirs(os.path.join(ROOT, "work"), exist_ok=True)
    run([sys.executable, os.path.join(ROOT, "tools", "lift_full.py"), exe])

    bdir = a.build_dir or os.path.join(ROOT, "build-dbg" if a.debug else "build-trace" if a.trace else "build")
    cfg = ["cmake", "-S", ROOT, "-B", bdir, f"-DCMAKE_BUILD_TYPE={'Debug' if a.debug else 'Release'}"]
    if shutil.which("ninja") and not os.path.exists(os.path.join(bdir, "CMakeCache.txt")):
        cfg += ["-G", "Ninja"]
    if a.headless:
        cfg += ["-DTGX_SDL=OFF"]
    cfg += ["-DTGX_TRACE=ON" if a.trace else "-DTGX_TRACE=OFF"]
    run(cfg)
    b = ["cmake", "--build", bdir]
    if a.jobs:
        b += ["-j", str(a.jobs)]
    run(b)
    out = os.path.join(bdir, "tgx.exe" if os.name == "nt" or sys.platform == "msys" else "tgx")
    print(f"\nbuilt: {out}\nrun:   {out} \"{os.path.dirname(exe)}\"")


if __name__ == "__main__":
    main()
