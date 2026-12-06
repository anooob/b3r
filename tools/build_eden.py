#!/usr/bin/env python3
"""Build Eden's GPU emulation into b3gpu (runtime/eden).

1. Fetch Eden at EDEN_COMMIT, the version the port is tested with, into third_party/eden (only
   that commit, shallow), or check that an existing checkout is at it.
2. Build glslangValidator from Khronos' source (Eden compiles its host shaders with it), and on
   Windows the small FFmpeg for cutscene video (tools/build_ffmpeg.py, needs MSYS2) when
   work/ffmpeg/vp9 is missing.
3. Configure runtime/eden with clang-cl + Ninja and build the b3gpu target (Eden's common,
   shader_recompiler and video_core, its nvdrv and nvnflinger services, and our glue).
4. With --package DIR: copy b3gpu and the DLLs it needs into DIR with b3gpu.txt (interface ID,
   Eden commit, file hashes) and FFmpeg's license and source information (FFMPEG-*). b3port is built against such a package (B3_GPU_DIR) and ships it,
   so neither users nor runtime builds need Eden's source.

Output: work/eden-build (git-ignored), or --build DIR.
"""
import argparse
import hashlib
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = os.path.join(ROOT, "work")
EXE = ".exe" if os.name == "nt" else ""
GLSLANG_TAG = "16.0.0"
# Eden version the port is built and tested with. runtime/eden patches some of its files at build
# time, so another version may not build; set B3_EDEN_ANY=1 to try one anyway.
EDEN_URL = "https://git.eden-emu.dev/eden-emu/eden.git"
EDEN_COMMIT = "33bd5c78d6f4d97e7c7d6167096e798b82da2c54"


def find(name, dirs=()):
    for d in dirs:
        p = os.path.join(d, name + EXE)
        if os.path.isfile(p):
            return p
    p = shutil.which(name)
    if not p:
        sys.exit(f"{name} not found")
    return p


def run(args, **kw):
    print("+", " ".join(args[:6]), "..." if len(args) > 6 else "", flush=True)
    r = subprocess.run(args, **kw)
    if r.returncode:
        sys.exit(f"failed: {args[0]} ({r.returncode})")


def fetch_eden(git, eden):
    """Shallow fetch of just EDEN_COMMIT into an empty third_party/eden."""
    print(f"Fetching Eden {EDEN_COMMIT[:12]} into {eden}", flush=True)
    os.makedirs(eden, exist_ok=True)
    run([git, "-C", eden, "init", "-q"])
    if subprocess.run([git, "-C", eden, "remote", "get-url", "origin"], capture_output=True).returncode:
        run([git, "-C", eden, "remote", "add", "origin", EDEN_URL])
    run([git, "-C", eden, "fetch", "--depth", "1", "origin", EDEN_COMMIT])
    run([git, "-C", eden, "checkout", "-q", "--detach", "FETCH_HEAD"])


def check_eden(git):
    eden = os.path.join(ROOT, "third_party", "eden")
    if not os.path.isdir(os.path.join(eden, "src", "video_core")):
        if os.path.isdir(eden) and os.listdir(eden) and not os.path.isdir(os.path.join(eden, ".git")):
            sys.exit(f"{eden} exists but is not an Eden checkout; move it away and run this again")
        fetch_eden(git, eden)
    r = subprocess.run([git, "-C", eden, "rev-parse", "HEAD"], capture_output=True, text=True)
    head = r.stdout.strip()
    if head == EDEN_COMMIT:
        return
    msg = f"third_party/eden is at {head or 'an unknown version'}, the port is tested with {EDEN_COMMIT}."
    if os.environ.get("B3_EDEN_ANY") == "1":
        print(f"warning: {msg} Building anyway (B3_EDEN_ANY=1).", flush=True)
        return
    sys.exit(f"{msg}\nSwitch to the tested version:\n"
             f"  git -C third_party/eden fetch origin {EDEN_COMMIT}\n"
             f"  git -C third_party/eden checkout {EDEN_COMMIT}\n"
             "or set B3_EDEN_ANY=1 to build this version anyway.")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def package(bld, out, allow_no_ffmpeg):
    """b3gpu package: what b3port links against and ships, plus b3gpu.txt."""
    with open(os.path.join(bld, "b3gpu.txt"), encoding="utf-8") as f:
        info = f.read()
    if "ffmpeg ON" not in info and not allow_no_ffmpeg:
        sys.exit("b3gpu was built without FFmpeg, so cutscenes would stay black: build FFmpeg (tools/build_ffmpeg.py) "
                 "and run this again, or pass --no-ffmpeg to package it anyway")
    names = ["b3gpu.dll", "b3gpu.lib"] if os.name == "nt" else ["libb3gpu.so"]
    names += sorted(n for n in os.listdir(bld) if (n.endswith(".dll") or n.startswith("FFMPEG-")) and n not in names)
    for n in names:
        if not os.path.isfile(os.path.join(bld, n)):
            sys.exit(f"{n} is missing in {bld}")
    os.makedirs(out, exist_ok=True)
    for n in os.listdir(out):  # an old package's files would be shipped too
        if n.endswith((".dll", ".lib", ".so", ".txt")) or n.startswith("FFMPEG-"):
            os.remove(os.path.join(out, n))
    for n in names:
        shutil.copy2(os.path.join(bld, n), os.path.join(out, n))
    info += "".join(f"file {n} {sha256(os.path.join(out, n))}\n" for n in names)
    with open(os.path.join(out, "b3gpu.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(info)
    total = sum(os.path.getsize(os.path.join(out, n)) for n in names)
    print(f"b3gpu package in {out}: {len(names)} files, {total / 1048576:.1f} MiB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", default=os.path.join(WORK, "eden-build"), help="build directory (default work/eden-build)")
    ap.add_argument("--package", metavar="DIR", help="also write a b3gpu package to DIR")
    ap.add_argument("--no-ffmpeg", action="store_true", help="build without FFmpeg (cutscenes stay black)")
    a = ap.parse_args()
    llvm = [r"C:\Program Files\LLVM\bin"]
    cmake = find("cmake", [r"C:\Program Files\CMake\bin"])
    git = find("git", [r"C:\Program Files\Git\cmd"])
    ninja = find("ninja", [os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet", "Packages",
                                         "Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe")])
    cc = find("clang-cl", llvm) if os.name == "nt" else find("clang", llvm)
    cxx = cc if os.name == "nt" else find("clang++", llvm)
    check_eden(git)
    env = dict(os.environ)
    env["PATH"] = os.pathsep.join([os.path.dirname(git), os.path.dirname(ninja), os.path.dirname(cmake), env["PATH"]])
    fwd = lambda p: p.replace("\\", "/")  # CMake treats backslashes as escapes in generated files
    gen = ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={fwd(ninja)}", f"-DCMAKE_C_COMPILER={fwd(cc)}",
           f"-DCMAKE_CXX_COMPILER={fwd(cxx)}", "-DCMAKE_BUILD_TYPE=Release"]
    if os.name == "nt":  # clang-cl links through the MSVC toolchain: use LLVM's resource compiler
        gen.append(f"-DCMAKE_RC_COMPILER={fwd(find('llvm-rc', llvm))}")

    # 2. glslangValidator (host tool)
    tools = os.path.join(WORK, "tools")
    glslang_bin = os.path.join(tools, "glslang", "bin", "glslang" + EXE)
    validator = os.path.join(tools, "glslang", "bin", "glslangValidator" + EXE)
    if not os.path.isfile(validator) and not os.path.isfile(glslang_bin):
        src = os.path.join(tools, "glslang-src")
        if not os.path.isdir(src):
            run([git, "clone", "--depth", "1", "--branch", GLSLANG_TAG, "https://github.com/KhronosGroup/glslang.git", src], env=env)
        bld = os.path.join(tools, "glslang-build")
        run([cmake, "-S", src, "-B", bld] + gen + ["-DENABLE_OPT=OFF", "-DGLSLANG_TESTS=OFF", "-DBUILD_TESTING=OFF",
                                                  f"-DCMAKE_INSTALL_PREFIX={fwd(os.path.join(tools, 'glslang'))}"], env=env)
        run([cmake, "--build", bld, "--target", "install"], env=env)
    tool = validator if os.path.isfile(validator) else glslang_bin

    # FFmpeg (VP9 decoder only), for cutscene video
    ffmpeg = os.path.join(WORK, "ffmpeg", "vp9")
    have_ffmpeg = lambda: os.path.isfile(os.path.join(ffmpeg, "include", "libavcodec", "avcodec.h"))
    if not a.no_ffmpeg and not have_ffmpeg() and os.name == "nt":
        if subprocess.run([sys.executable, os.path.join(ROOT, "tools", "build_ffmpeg.py")]).returncode:
            print("warning: FFmpeg was not built (see above); b3gpu gets a stub decoder and cutscenes stay black", flush=True)
    ffmpeg_dir = fwd(ffmpeg) if have_ffmpeg() and not a.no_ffmpeg else ""

    # 3. Eden libraries
    # Some Eden CMake files reference ${CMAKE_SOURCE_DIR}/externals: link it to Eden's externals.
    link = os.path.join(ROOT, "runtime", "eden", "externals")
    if not os.path.exists(link):
        target = os.path.join(ROOT, "third_party", "eden", "externals")
        if os.name == "nt":
            run(["cmd", "/c", "mklink", "/J", link, target])
        else:
            os.symlink(target, link)
    bld = os.path.abspath(a.build)
    cached = ""
    if os.path.isfile(os.path.join(bld, "CMakeCache.txt")):
        with open(os.path.join(bld, "CMakeCache.txt"), encoding="utf-8", errors="replace") as f:
            cached = next((l.split("=", 1)[1].strip() for l in f if l.startswith("B3_FFMPEG_DIR:")), "")
    # (re)configure until it succeeds once, and when the FFmpeg to use changes
    if not os.path.isfile(os.path.join(bld, "build.ninja")) or cached != ffmpeg_dir:
        run([cmake, "-S", os.path.join(ROOT, "runtime", "eden"), "-B", bld] + gen +
            [f"-DGLSLANGVALIDATOR={fwd(tool)}", f"-DB3_FFMPEG_DIR={ffmpeg_dir}"], env=env)
    run([cmake, "--build", bld, "--target", "b3gpu"], env=env)
    print(f"\nbuilt Eden libraries in {bld}")
    if a.package:
        package(bld, os.path.abspath(a.package), a.no_ffmpeg)


if __name__ == "__main__":
    main()
