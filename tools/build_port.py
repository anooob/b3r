#!/usr/bin/env python3
"""Build the native port from the user's own extracted dump (developer workflow).

1. Build the recompiler (b3recomp) and the runtime (b3port, b3launcher, b3setup) with CMake/Ninja.
   Neither contains game code.
2. `b3setup layout`: lay out the modules (rtld, main, subsdk*, sdk) in guest memory and write
   layout.txt and gen/modules.c.
3. `b3recomp gen`: recompile each module at its load address.
4. `b3recomp build`: build the game library (b3game.dll / libb3game.so) with only clang and lld.

An end user's setup does steps 2-4 (and the extraction) with `b3setup install`.
Everything game-derived goes to work/port/ (git-ignored).
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = ".exe" if os.name == "nt" else ""


def find_tool(name, extra_dirs=()):
    for d in extra_dirs:
        p = os.path.join(d, name + EXE)
        if os.path.isfile(p):
            return p
    p = shutil.which(name)
    if not p:
        sys.exit(f"{name} not found")
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--analysis", default=os.path.join(ROOT, "work", "analysis"))
    ap.add_argument("--out", default=os.path.join(ROOT, "work", "port"))
    ap.add_argument("--skip-gen", action="store_true", help="reuse generated code, only rebuild")
    ap.add_argument("--opt", choices=["0", "1", "2", "3"], default="2",
                    help="optimisation level of the recompiled game code (1 builds only 4-8%% faster and "
                         "the game then needs about 40%% more CPU; see README)")
    ap.add_argument("--gpu", metavar="DIR", help="b3gpu: a package (build_eden.py --package) or Eden build directory; "
                    "default work/eden-build, or what the build is already configured with")
    ap.add_argument("--check-calls", action="store_true",
                    help="debugging build in work/port-check that verifies callee-saved registers after every call")
    a = ap.parse_args()
    if a.check_calls and a.out == ap.get_default("out"):
        a.out += "-check"

    llvm = [os.environ.get("B3_LLVM_BIN", ""), r"C:\Program Files\LLVM\bin"]
    cmake = find_tool("cmake", [r"C:\Program Files\CMake\bin"])
    recomp = os.path.join(ROOT, "recomp", "build", "b3recomp" + EXE)
    if not os.path.isfile(os.path.join(ROOT, "recomp", "build", "CMakeCache.txt")):
        sys.exit("configure the recompiler first (see README, Phase 3)")
    # Bring the recompiler up to date: the runtime is built with the recompiler's build ID and
    # accepts only a game library from a recompiler with the same ID.
    if subprocess.run([cmake, "--build", os.path.join(ROOT, "recomp", "build")], stdout=subprocess.DEVNULL).returncode:
        sys.exit("recompiler build failed")

    gpu = os.path.abspath(a.gpu) if a.gpu else os.path.join(ROOT, "work", "eden-build")
    if (a.gpu or not os.path.isfile(os.path.join(a.out, "build", "CMakeCache.txt"))) and \
            not os.path.isfile(os.path.join(gpu, "b3gpu.lib" if os.name == "nt" else "libb3gpu.so")):
        sys.exit(f"no b3gpu in {gpu}: build it (python tools/build_eden.py) or pass --gpu with a b3gpu package")

    # 1. Runtime (b3port, b3launcher, b3setup): no game code in it.
    build = os.path.join(a.out, "build")
    if a.gpu and os.path.isfile(os.path.join(build, "CMakeCache.txt")):
        if subprocess.run([cmake, "-S", os.path.join(ROOT, "runtime"), "-B", build, f"-DB3_GPU_DIR={gpu.replace(os.sep, '/')}"]).returncode:
            sys.exit("cmake configure failed")
    if not os.path.isfile(os.path.join(build, "CMakeCache.txt")):
        clang = find_tool("clang", llvm)
        clangxx = find_tool("clang++", llvm)
        ninja_dirs = [os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet", "Packages",
                                   "Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe")]
        ninja = find_tool("ninja", ninja_dirs)
        r = subprocess.run([cmake, "-S", os.path.join(ROOT, "runtime"), "-B", build, "-G", "Ninja",
                            f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_C_COMPILER={clang}", f"-DCMAKE_CXX_COMPILER={clangxx}",
                            "-DCMAKE_BUILD_TYPE=Release", f"-DB3_GPU_DIR={gpu.replace(os.sep, '/')}"]
                           + ([f"-DCMAKE_RC_COMPILER={find_tool('llvm-rc', llvm).replace(os.sep, '/')}"] if os.name == "nt" else []))
        if r.returncode:
            sys.exit("cmake configure failed")
    print("[build] runtime", flush=True)
    r = subprocess.run([cmake, "--build", build])
    if r.returncode:
        sys.exit("runtime build failed")

    # 2. Layout (layout.txt, gen/modules.c) from the analysis, by b3setup like an end user's setup.
    setup = os.path.join(build, "b3setup" + EXE)
    if subprocess.run([setup, "layout", "--analysis", a.analysis, "--port", a.out]).returncode:
        sys.exit("b3setup layout failed")
    gen_root = os.path.join(a.out, "gen")
    mods = []
    with open(os.path.join(a.out, "layout.txt"), encoding="utf-8") as f:
        for line in f:
            if line.startswith("module "):
                _, name, base, image = line.rstrip("\n").split(" ", 3)
                mods.append((name, int(base, 16), image))

    # 3. Recompile each module at its load address (skipped when its gen.stamp is current).
    if not a.skip_gen:
        for name, base, image in mods:
            print(f"[gen] {name} at 0x{base:X}", flush=True)
            extra = ["--all-entries"] if name == "rtld" else []  # rtld computes entry points at run time
            if a.check_calls:
                extra = extra + ["--check-calls"]
            r = subprocess.run([recomp, "gen", image, os.path.join(a.analysis, f"{name}.functions.tsv"),
                                os.path.join(gen_root, name), "--base", hex(base), "--module", name] + extra)
            if r.returncode:
                sys.exit("recompilation failed")

    # The game library needs only clang and lld (b3recomp finds them like this script does).
    print("[build] game library (a full build takes about 3 minutes on 16 cores)", flush=True)
    if os.name == "nt":
        lib, runtime_lib = os.path.join(build, "b3game.dll"), os.path.join(build, "b3port.lib")
    else:
        lib, runtime_lib = os.path.join(build, "libb3game.so"), os.path.join(build, "b3port")
    r = subprocess.run([recomp, "build", gen_root, lib, "--runtime-lib", runtime_lib, "--opt", a.opt,
                        "--obj-dir", os.path.join(a.out, "game-obj")])
    if r.returncode:
        sys.exit("game library build failed")
    print(f"\nbuilt {os.path.join(build, 'b3port' + EXE)} and {lib}\n"
          f"play: {os.path.join(build, 'b3launcher' + EXE)}\n"
          f"or:   b3port {os.path.join(a.out, 'layout.txt')}")


if __name__ == "__main__":
    main()
