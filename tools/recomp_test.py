#!/usr/bin/env python3
"""Differential test of the recompiler.

1. Build recomp/tests/cases.c for AArch64 (clang + lld, freestanding, static).
2. Convert the ELF to image + functions.tsv, recompile it to C with b3recomp.
3. Build a harness containing the recompiled code AND cases.c compiled natively.
4. Run it: every case is evaluated both ways on the same inputs and compared.
"""
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from b3tool.elfimg import convert  # noqa: E402

TESTS = os.path.join(ROOT, "recomp", "tests")
OUT = os.path.join(ROOT, "recomp", "build", "tests")
EXE = ".exe" if os.name == "nt" else ""


def tool(name):
    for d in (os.environ.get("B3_LLVM_BIN"), r"C:\Program Files\LLVM\bin"):
        if d and os.path.isfile(os.path.join(d, name + EXE)):
            return os.path.join(d, name + EXE)
    found = shutil.which(name)
    if not found:
        sys.exit(f"{name} not found")
    return found


def run(args, **kw):
    r = subprocess.run(args, **kw)
    if r.returncode != 0:
        sys.exit(f"command failed ({r.returncode}): {' '.join(args[:3])} ...")
    return r


def main():
    clang = tool("clang")
    recomp = os.path.join(ROOT, "recomp", "build", "b3recomp" + EXE)
    if not os.path.isfile(recomp):
        sys.exit("build the recompiler first (cmake --build recomp/build)")
    shutil.rmtree(OUT, ignore_errors=True)
    gen = os.path.join(OUT, "gen")
    os.makedirs(gen)

    print("[1/4] building AArch64 test binary")
    elf = os.path.join(OUT, "cases.elf")
    a64 = [clang, "--target=aarch64-none-elf", "-march=armv8-a", "-O2", "-ffreestanding", "-fno-pic",
           "-mno-outline-atomics", "-fno-math-errno", "-ffp-contract=off", "-fno-stack-protector", "-c"]
    scalar_only = ["-fno-vectorize", "-fno-slp-vectorize"]
    a64_objs = []
    for src, extra in (("cases.c", scalar_only), ("cases_simd.c", []), ("libmin.c", scalar_only)):
        obj = os.path.join(OUT, src + ".a64.o")
        run(a64 + extra + [os.path.join(TESTS, src), "-o", obj])
        a64_objs.append(obj)
    run([clang, "--target=aarch64-none-elf", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,-e,t_add"] + a64_objs + ["-o", elf])

    print("[2/4] recompiling")
    image = os.path.join(OUT, "cases.image.bin")
    tsv = os.path.join(OUT, "cases.functions.tsv")
    base, nfuncs = convert(elf, image, tsv, os.path.join(OUT, "symbols.h"))
    run([recomp, "gen", image, tsv, gen, "--base", hex(base)])

    # declarations of the native test functions for the C++ harness
    decls = []
    for line in open(os.path.join(TESTS, "cases.c")):
        m = re.match(r"T\s+(.+?\))\s*\{", line)
        if m:
            decls.append(m.group(1) + ";")
    simd = []
    for line in open(os.path.join(TESTS, "cases_simd.c")):
        m = re.match(r"T\s+uint64_t\s+(s_\w+)\(uint64_t \w+\)", line)
        if m:
            simd.append(m.group(1))
            decls.append(f"uint64_t {m.group(1)}(uint64_t);")
    with open(os.path.join(OUT, "cases_decl.h"), "w", newline="\n") as f:
        f.write("#include <stdint.h>\n" + "\n".join(decls) + "\n")
    with open(os.path.join(OUT, "simd_list.h"), "w", newline="\n") as f:
        f.write("".join(f"S({n})\n" for n in simd))

    print("[3/4] building harness")
    inc = ["-I", os.path.join(ROOT, "recomp", "include"), "-I", gen, "-I", OUT]
    objs = []
    cflags = ["-O1", "-mcx16", "-w"] + inc
    for src in sorted(glob.glob(os.path.join(gen, "*.c"))) + [os.path.join(TESTS, "runtime_test.c")]:
        obj = os.path.join(OUT, os.path.basename(src) + ".o")
        run([clang, "-c", src, "-o", obj] + cflags)
        objs.append(obj)
    natives = []
    for src in ("cases.c", "cases_simd.c"):
        obj = os.path.join(OUT, src + ".native.o")
        run([clang, "-c", os.path.join(TESTS, src), "-O2", "-ffp-contract=off", "-fno-math-errno", "-o", obj])
        natives.append(obj)
    exe = os.path.join(OUT, "harness" + EXE)
    run([tool("clang++"), "-std=c++20", "-O1", "-mcx16", "-w"] + inc +
        [os.path.join(TESTS, "harness.cpp")] + objs + natives + ["-o", exe])

    print("[4/4] running")
    r = subprocess.run([exe, image])
    sys.exit(r.returncode)


if __name__ == "__main__":
    main()
