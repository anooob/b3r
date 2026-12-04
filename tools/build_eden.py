#!/usr/bin/env python3
"""Build Eden's GPU emulation into b3gpu (runtime/eden).

1. Check that third_party/eden is at EDEN_COMMIT, the version the port is tested with.
2. Build glslangValidator from Khronos' source (Eden compiles its host shaders with it).
3. Configure runtime/eden with clang-cl + Ninja and build the b3gpu target (Eden's common,
   shader_recompiler and video_core, its nvdrv and nvnflinger services, and our glue).

Output: work/eden-build (git-ignored).
"""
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


def check_eden(git):
    eden = os.path.join(ROOT, "third_party", "eden")
    if not os.path.isdir(os.path.join(eden, "src", "video_core")):
        sys.exit("Eden's source is missing. From the repository root:\n"
                 f"  git clone {EDEN_URL} third_party/eden\n"
                 f"  git -C third_party/eden checkout {EDEN_COMMIT}")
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


def main():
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

    # 3. Eden libraries
    # Some Eden CMake files reference ${CMAKE_SOURCE_DIR}/externals: link it to Eden's externals.
    link = os.path.join(ROOT, "runtime", "eden", "externals")
    if not os.path.exists(link):
        target = os.path.join(ROOT, "third_party", "eden", "externals")
        if os.name == "nt":
            run(["cmd", "/c", "mklink", "/J", link, target])
        else:
            os.symlink(target, link)
    bld = os.path.join(WORK, "eden-build")
    if not os.path.isfile(os.path.join(bld, "build.ninja")):  # (re)configure until it succeeds once
        run([cmake, "-S", os.path.join(ROOT, "runtime", "eden"), "-B", bld] + gen + [f"-DGLSLANGVALIDATOR={fwd(tool)}"], env=env)
    run([cmake, "--build", bld, "--target", "b3gpu"], env=env)
    print(f"\nbuilt Eden libraries in {bld}")


if __name__ == "__main__":
    main()
