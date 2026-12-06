#!/usr/bin/env python3
"""Build the native port from the user's own extracted dump.

1. Lay out the modules (rtld, main, subsdk*, sdk) contiguously in guest memory.
2. Recompile each module at its load address (b3recomp gen --base --module).
3. Write the module registry (modules.c) and the runtime layout file (layout.txt).
4. Build the runtime (b3port, b3launcher) with CMake/Ninja. It contains no game code.
5. Build the game library (b3game.dll / libb3game.so) from the generated code with
   `b3recomp build`, which needs only clang and lld (incremental).

Everything game-derived goes to work/port/ (git-ignored).
"""
import argparse
import json
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = ".exe" if os.name == "nt" else ""
PAGE = 0x1000

# Horizon memory state types reported by svcQueryMemory
STATE_CODE, STATE_CODE_DATA = 0x03, 0x04
PERM_R, PERM_RW, PERM_RX = 1, 3, 5


def find_tool(name, extra_dirs=()):
    for d in extra_dirs:
        p = os.path.join(d, name + EXE)
        if os.path.isfile(p):
            return p
    p = shutil.which(name)
    if not p:
        sys.exit(f"{name} not found")
    return p


def module_order(names):
    subs = sorted(n for n in names if n.startswith("subsdk"))
    order = [n for n in ("rtld", "main") if n in names] + subs + [n for n in ("sdk",) if n in names]
    return order


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--analysis", default=os.path.join(ROOT, "work", "analysis"))
    ap.add_argument("--out", default=os.path.join(ROOT, "work", "port"))
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0x80000000)
    ap.add_argument("--skip-gen", action="store_true", help="reuse generated code, only rebuild")
    ap.add_argument("--opt", choices=["0", "1", "2", "3"], default="2",
                    help="optimisation level of the recompiled game code (1 builds about a third faster; "
                         "run-time effect not measured)")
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

    if not os.path.isfile(os.path.join(ROOT, "work", "eden-build", "b3gpu.lib" if os.name == "nt" else "libb3gpu.so")):
        sys.exit("build the GPU library first: python tools/build_eden.py")

    names = [f[: -len(".image.bin")] for f in os.listdir(a.analysis) if f.endswith(".image.bin")]
    order = module_order(names)
    npdm = json.load(open(os.path.join(a.analysis, "main.npdm.json")))
    gen_root = os.path.join(a.out, "gen")
    os.makedirs(gen_root, exist_ok=True)

    layout = [f"process 0x{npdm['main_thread_stack_size']:X} {npdm['main_thread_priority']} "
              f"{npdm['main_thread_core']} 0x{npdm['program_id']}"]
    registry = []
    cur = a.base
    for name in order:
        info = json.load(open(os.path.join(a.analysis, f"{name}.json")))
        base = cur
        image = os.path.abspath(os.path.join(a.analysis, f"{name}.image.bin"))
        layout.append(f"module {name} 0x{base:X} {image}")
        segs = {s["name"]: s for s in info["segments"]}
        text, ro, data = segs["text"], segs["rodata"], segs["data"]
        layout.append(f"segment {name} 0x{text['mem_offset']:X} 0x{ro['mem_offset'] - text['mem_offset']:X} {PERM_RX} {STATE_CODE}")
        layout.append(f"segment {name} 0x{ro['mem_offset']:X} 0x{data['mem_offset'] - ro['mem_offset']:X} {PERM_R} {STATE_CODE}")
        layout.append(f"segment {name} 0x{data['mem_offset']:X} 0x{info['image_size'] - data['mem_offset']:X} {PERM_RW} {STATE_CODE_DATA}")
        cur = (base + info["image_size"] + PAGE - 1) & ~(PAGE - 1)
        registry.append((name, base))

        if not a.skip_gen:
            print(f"[gen] {name} at 0x{base:X}", flush=True)
            extra = ["--all-entries"] if name == "rtld" else []  # rtld computes entry points at run time
            if a.check_calls:
                extra = extra + ["--check-calls"]
            r = subprocess.run([recomp, "gen", image, os.path.join(a.analysis, f"{name}.functions.tsv"),
                                os.path.join(gen_root, name), "--base", hex(base), "--module", name] + extra)
            if r.returncode:
                sys.exit("recompilation failed")

    work = os.path.dirname(os.path.abspath(a.analysis))
    layout.append(f"romfs {os.path.join(work, 'romfs.bin')}")
    layout.append(f"data {os.path.join(work, 'userdata')}")
    with open(os.path.join(a.out, "layout.txt"), "w", newline="\n") as f:
        f.write("\n".join(layout) + "\n")
    # Module table of the game library; the runtime gets it through b3_game_modules().
    mods = ['#include "b3cpu.h"']
    for name, _ in registry:
        mods.append(f"extern const uint64_t b3_fn_addrs_{name}[]; extern b3_fn const b3_fn_ptrs_{name}[]; extern const uint64_t b3_fn_count_{name};")
    mods.append("static const B3Module modules[] = {")
    for name, base in registry:
        mods.append(f'    {{"{name}", 0x{base:X}ull, b3_fn_addrs_{name}, b3_fn_ptrs_{name}, &b3_fn_count_{name}}},')
    mods.append("};")
    mods += ["B3_GAME_API const B3Module* b3_game_modules(int* count, int* abi_version) {",
             f"    *count = {len(registry)};",
             "    *abi_version = B3_ABI_VERSION;",
             "    return modules;",
             "}"]
    content = "\n".join(mods) + "\n"
    mpath = os.path.join(gen_root, "modules.c")
    if not os.path.isfile(mpath) or open(mpath).read() != content:
        with open(mpath, "w", newline="\n") as f:
            f.write(content)

    build = os.path.join(a.out, "build")
    if not os.path.isfile(os.path.join(build, "CMakeCache.txt")):
        clang = find_tool("clang", llvm)
        clangxx = find_tool("clang++", llvm)
        ninja_dirs = [os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet", "Packages",
                                   "Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe")]
        ninja = find_tool("ninja", ninja_dirs)
        r = subprocess.run([cmake, "-S", os.path.join(ROOT, "runtime"), "-B", build, "-G", "Ninja",
                            f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_C_COMPILER={clang}", f"-DCMAKE_CXX_COMPILER={clangxx}",
                            "-DCMAKE_BUILD_TYPE=Release"]
                           + ([f"-DCMAKE_RC_COMPILER={find_tool('llvm-rc', llvm).replace(os.sep, '/')}"] if os.name == "nt" else []))
        if r.returncode:
            sys.exit("cmake configure failed")
    print("[build] runtime", flush=True)
    r = subprocess.run([cmake, "--build", build])
    if r.returncode:
        sys.exit("runtime build failed")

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
