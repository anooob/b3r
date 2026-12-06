#!/usr/bin/env python3
"""Build the small FFmpeg the port ships: libavcodec and libavutil with only the VP9 decoder.

Eden decodes the game's cutscenes (VP9) on the CPU with FFmpeg and uses nothing but avcodec and
avutil, so everything else is left out: no other codecs, formats, filters, programs, network,
hardware decoders or external libraries. LGPL only (no --enable-gpl), shared libraries, with
FFmpeg's SIMD assembly (NASM) and Windows threads, so decoding stays fast.

Needs MSYS2 (for FFmpeg's configure and make; `pacman -S make nasm diffutils pkgconf`) and the MSVC
build tools. Steps:
1. Fetch FFmpeg FFMPEG_TAG (only that tag, shallow) into work/ffmpeg/src.
2. configure + make in work/ffmpeg/build with MSVC (--toolchain=msvc).
3. Install into work/ffmpeg/vp9 (include/, lib/, bin/) with FFmpeg's license files and
   FFMPEG-SOURCE.txt (where the source is and how it was configured), which the b3gpu package
   ships next to the DLLs.

build_eden.py uses work/ffmpeg/vp9 and runs this script when it is missing.
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = os.path.join(ROOT, "work", "ffmpeg")
OUT = os.path.join(WORK, "vp9")
FFMPEG_URL = "https://git.ffmpeg.org/ffmpeg.git"
FFMPEG_TAG = "n8.1.4"
CONFIGURE = [
    "--toolchain=msvc", "--arch=x86_64", "--target-os=win64",
    "--enable-shared", "--disable-static", "--disable-debug",
    "--disable-everything", "--disable-autodetect", "--disable-programs", "--disable-doc",
    "--disable-network", "--disable-avdevice", "--disable-avformat", "--disable-avfilter",
    "--disable-swscale", "--disable-swresample",
    "--enable-w32threads", "--enable-x86asm",
    "--enable-decoder=vp9",
]


def msys2():
    for d in [os.environ.get("B3_MSYS2", ""), r"C:\msys64"]:
        if d and os.path.isfile(os.path.join(d, "usr", "bin", "bash.exe")):
            return d
    return None


def missing_tools(msys):
    return [t for t in ("make", "nasm") if not os.path.isfile(os.path.join(msys, "usr", "bin", t + ".exe"))]


def msvc_env():
    """The environment of vcvars64.bat (cl, link, lib, INCLUDE, LIB)."""
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"), "Microsoft Visual Studio",
                           "Installer", "vswhere.exe")
    if not os.path.isfile(vswhere):
        sys.exit("Visual Studio (Build Tools) not found: install the MSVC build tools")
    vs = subprocess.run([vswhere, "-products", "*", "-latest", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                         "-property", "installationPath"], capture_output=True, text=True).stdout.strip()
    vcvars = os.path.join(vs, "VC", "Auxiliary", "Build", "vcvars64.bat")
    if not os.path.isfile(vcvars):
        sys.exit("vcvars64.bat not found: install the MSVC x64 build tools")
    out = subprocess.run(f'cmd /d /s /c ""{vcvars}" >nul && set"', capture_output=True, text=True, shell=True).stdout
    env = {}
    for line in out.splitlines():
        k, sep, v = line.partition("=")
        if sep and k:
            env[k] = v
    if "INCLUDE" not in env:
        sys.exit("vcvars64.bat failed")
    return env


def run(args, **kw):
    print("+", " ".join(args[:4]), "..." if len(args) > 4 else "", flush=True)
    r = subprocess.run(args, **kw)
    if r.returncode:
        sys.exit(f"failed: {args[0]} ({r.returncode})")


def sh_quote(s):
    return "'" + s.replace("'", "'\\''") + "'"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    if os.name != "nt":
        sys.exit("build_ffmpeg.py builds the Windows DLLs; on Linux use the system's FFmpeg (B3_FFMPEG_DIR)")
    msys = msys2()
    if not msys:
        sys.exit("MSYS2 not found (C:\\msys64, or set B3_MSYS2). Install it (winget install MSYS2.MSYS2), then in it:\n"
                 "  pacman -S --needed make nasm diffutils pkgconf")
    if miss := missing_tools(msys):
        sys.exit(f"MSYS2 lacks {', '.join(miss)}: in MSYS2 run  pacman -S --needed make nasm diffutils pkgconf")
    git = shutil.which("git") or sys.exit("git not found")

    # 1. Source
    src = os.path.join(WORK, "src")
    if not os.path.isfile(os.path.join(src, "configure")):
        os.makedirs(WORK, exist_ok=True)
        run([git, "-c", "advice.detachedHead=false", "clone", "-q", "--depth", "1", "--branch", FFMPEG_TAG, FFMPEG_URL, src])
    tag = subprocess.run([git, "-C", src, "describe", "--tags", "--exact-match"], capture_output=True, text=True).stdout.strip()
    if tag != FFMPEG_TAG:
        sys.exit(f"{src} is at {tag or 'an unknown version'}, not {FFMPEG_TAG}: delete it and run this again")

    # 2. configure + make, in MSYS2's shell with MSVC's environment
    env = msvc_env()
    env.update(MSYSTEM="MSYS", MSYS2_PATH_TYPE="inherit", CHERE_INVOKING="1")
    bld = os.path.join(WORK, "build")
    if os.path.isdir(OUT):
        shutil.rmtree(OUT)
    os.makedirs(bld, exist_ok=True)
    configure = " ".join(CONFIGURE)
    script = (f"set -e; cd \"$(cygpath -u {sh_quote(bld)})\"; "
              f"src=\"$(cygpath -u {sh_quote(src)})\"; out=\"$(cygpath -m {sh_quote(OUT)})\"; "
              f"\"$src/configure\" --prefix=\"$out\" {configure} > configure.log 2>&1 || {{ tail -30 configure.log; tail -30 ffbuild/config.log; exit 1; }}; "
              f"make -j{a.jobs} > make.log 2>&1 || {{ tail -40 make.log; exit 1; }}; "
              "make install > install.log 2>&1 || { tail -20 install.log; exit 1; }")
    print(f"Building FFmpeg {FFMPEG_TAG} (VP9 decoder only) in {bld}", flush=True)
    run([os.path.join(msys, "usr", "bin", "bash.exe"), "-lc", script], env=env)

    # With MSVC, FFmpeg installs the import libraries into bin/; they belong in lib/.
    for n in os.listdir(os.path.join(OUT, "bin")):
        if n.endswith(".lib"):
            os.replace(os.path.join(OUT, "bin", n), os.path.join(OUT, "lib", n))

    # Eden's vic.cpp includes libswscale/swscale.h but calls nothing in it: the headers only.
    sws = os.path.join(OUT, "include", "libswscale")
    os.makedirs(sws, exist_ok=True)
    for f in ("swscale.h", "version.h", "version_major.h"):
        shutil.copy2(os.path.join(src, "libswscale", f), os.path.join(sws, f))

    # 3. License and source information next to the DLLs
    share = os.path.join(OUT, "share", "b3")
    os.makedirs(share, exist_ok=True)
    for f in ("LICENSE.md", "COPYING.LGPLv2.1", "COPYING.LGPLv3"):
        if os.path.isfile(os.path.join(src, f)):
            shutil.copy2(os.path.join(src, f), os.path.join(share, "FFMPEG-" + f))
    with open(os.path.join(share, "FFMPEG-SOURCE.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("FFmpeg (libavcodec, libavutil), licensed under the GNU LGPL version 2.1 or later.\n"
                f"Source: {FFMPEG_URL}, tag {FFMPEG_TAG} (https://github.com/FFmpeg/FFmpeg/tree/{FFMPEG_TAG}),\n"
                "unmodified. Built by tools/build_ffmpeg.py of this port with:\n"
                f"  configure {configure}\n")
    dlls = sorted(n for n in os.listdir(os.path.join(OUT, "bin")) if n.endswith(".dll"))
    size = sum(os.path.getsize(os.path.join(OUT, "bin", n)) for n in dlls)
    print(f"FFmpeg in {OUT}: {', '.join(dlls)} ({size / 1048576:.1f} MiB)")


if __name__ == "__main__":
    main()
