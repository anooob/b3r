#!/usr/bin/env python3
"""Build the release bundle: everything a player needs except the game, which they bring.

  python tools/make_release.py [--version V] [--gpu DIR] [--out DIR] [--allow-dirty] [--no-zip] [--no-source]

The bundle (OUT/b3port-<version>/, zipped to OUT/b3port-<version>-win64.zip):

  b3launcher.exe        the program the player starts: setup, settings, Play
  README.txt            the player's guide (PLAYING.md)
  bin/                  b3port (+ b3port.lib, which the game library links against), b3setup,
                        b3recomp, b3gpu.dll and FFmpeg's DLLs; setup writes b3game.dll here
  include/              the headers the game code is compiled against (b3recomp: <bin>/../include)
  toolchain/            clang, lld-link and clang's headers from the installed LLVM, unmodified
  manifests/            what the supported game build looks like (hashes, no game content)
  LICENSE.txt, THIRD_PARTY_NOTICES.md, SOURCE.md, licenses/   (tools/release_legal.py)
  b3bundle.txt          version, commits, build IDs and the SHA-256 of every file
  data/                 not in the bundle: setup creates it (layout, analysis, settings, logs, saves)

The recompiler and the runtime are built from scratch in OUT/build, never taken from a developer
build folder, and b3gpu comes from `build_eden.py --package` (or --gpu). Before zipping, the
bundle is checked: only the files listed above, no file that looks game-derived (b3game, layout,
keys, ExeFS/RomFS, generated code ...), no file identical to one of the game-derived files in work/,
and no path of this PC's user folder inside any file.

The corresponding source (release_legal.py source) goes to OUT/b3port-<version>-source/, to be
published next to the zip. A release has to match a commit, so uncommitted changes are refused
(--allow-dirty for a test build).
"""
import argparse
import fnmatch
import hashlib
import os
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = os.path.join(ROOT, "work")
TOOLS = os.path.join(ROOT, "tools")
LLVM_DIRS = [os.environ.get("B3_LLVM_BIN", ""), r"C:\Program Files\LLVM\bin"]

# Programs from the runtime build that go to bin/ (b3launcher goes on top).
RUNTIME_BIN = ["b3port.exe", "b3port.lib", "b3setup.exe"]
GPU_BIN = ["b3gpu.dll", "avcodec-62.dll", "avutil-60.dll"]

# Names that only game-derived files have. Nothing in the bundle may match.
FORBIDDEN = ["b3game.*", "libb3game*", "layout.txt", "settings.ini", "*.keys", "*.nsp", "*.xci", "*.nca", "*.nso",
             "*.npdm", "romfs*", "*.log", "main", "sdk", "rtld", "subsdk*", "extract_report.json",
             "*.functions.tsv", "gen.stamp", "modules.c"]
FORBIDDEN_DIRS = ["data", "gen", "game-obj", "analysis", "exefs", "userdata", "nca", "work"]
# Folders in work/ that hold only tools built from source (no game data): bundle files may come
# from these. Everything else in work/ counts as game-derived for the check.
WORK_TOOL_DIRS = ["release", "eden-build", "ffmpeg", "b3gpu-package", "tools"]


def run(args, **kw):
    print("  $ " + " ".join(os.path.basename(args[0]) if i == 0 else a for i, a in enumerate(args)), flush=True)
    r = subprocess.run(args, **kw)
    if r.returncode:
        sys.exit(f"failed: {args[0]} (exit code {r.returncode})")
    return r


def out(args, cwd=None):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, check=True).stdout.strip()


def find_tool(name, dirs=()):
    for d in dirs:
        if d and os.path.isfile(os.path.join(d, name + ".exe")):
            return os.path.join(d, name + ".exe")
    p = shutil.which(name)
    if not p:
        sys.exit(f"{name} not found")
    return p


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def files_under(d):
    for root, _, names in os.walk(d):
        for n in names:
            yield os.path.join(root, n)


def build(a, build_dir):
    """Recompiler and runtime from scratch, against the b3gpu package."""
    cmake = find_tool("cmake", [r"C:\Program Files\CMake\bin"])
    ninja = find_tool("ninja", [os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet", "Packages",
                                             "Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe")])
    clang, clangxx, rc = (find_tool(n, LLVM_DIRS).replace(os.sep, "/") for n in ("clang", "clang++", "llvm-rc"))
    common = ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_C_COMPILER={clang}",
              f"-DCMAKE_CXX_COMPILER={clangxx}", f"-DCMAKE_RC_COMPILER={rc}", "-DCMAKE_BUILD_TYPE=Release"]

    gpu = os.path.abspath(a.gpu) if a.gpu else os.path.join(build_dir, "b3gpu")
    if not a.gpu:
        print("[release] b3gpu package (build_eden.py; builds Eden first if needed)", flush=True)
        run([sys.executable, os.path.join(TOOLS, "build_eden.py"), "--package", gpu])
    for f in GPU_BIN + ["b3gpu.lib", "b3gpu.txt"]:
        if not os.path.isfile(os.path.join(gpu, f)):
            sys.exit(f"the b3gpu package in {gpu} has no {f}")

    print("[release] recompiler", flush=True)
    recomp = os.path.join(build_dir, "recomp")
    run([cmake, "-S", os.path.join(ROOT, "recomp"), "-B", recomp] + common, stdout=subprocess.DEVNULL)
    run([cmake, "--build", recomp])
    print("[release] runtime", flush=True)
    runtime = os.path.join(build_dir, "runtime")
    run([cmake, "-S", os.path.join(ROOT, "runtime"), "-B", runtime] + common +
        [f"-DB3_GPU_DIR={gpu.replace(os.sep, '/')}"], stdout=subprocess.DEVNULL)
    run([cmake, "--build", runtime, "--target", "b3port", "b3launcher", "b3setup"])
    return recomp, runtime, gpu, clang


def assemble(root, recomp, runtime, gpu, clang):
    if os.path.isdir(root):
        shutil.rmtree(root)
    binp = os.path.join(root, "bin")
    os.makedirs(binp)
    shutil.copy2(os.path.join(runtime, "b3launcher.exe"), root)
    shutil.copy2(os.path.join(ROOT, "PLAYING.md"), os.path.join(root, "README.txt"))
    for f in RUNTIME_BIN:
        shutil.copy2(os.path.join(runtime, f), binp)
    shutil.copy2(os.path.join(recomp, "b3recomp.exe"), binp)
    for f in GPU_BIN:
        shutil.copy2(os.path.join(gpu, f), binp)
    shutil.copytree(os.path.join(ROOT, "recomp", "include"), os.path.join(root, "include"))
    shutil.copytree(os.path.join(ROOT, "manifests"), os.path.join(root, "manifests"))

    # clang and lld-link from the LLVM install, with clang's own headers where clang looks for them
    # (<bin>/../lib/clang/<major>/include). The game library links with /nodefaultlib, so nothing
    # else of LLVM is needed.
    llvm_bin = os.path.dirname(os.path.normpath(clang))
    tc = os.path.join(root, "toolchain")
    os.makedirs(os.path.join(tc, "bin"))
    for t in ("clang.exe", "lld-link.exe"):
        shutil.copy2(os.path.join(llvm_bin, t), os.path.join(tc, "bin"))
    resource = out([clang, "-print-resource-dir"])
    rel = os.path.relpath(resource, os.path.dirname(llvm_bin))  # lib\clang\23
    shutil.copytree(os.path.join(resource, "include"), os.path.join(tc, rel, "include"))
    with open(os.path.join(tc, "VERSION.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(out([clang, "--version"]).splitlines()[0] + "\n" +
                "Unmodified clang.exe and lld-link.exe of the LLVM release above, with clang's headers.\n")

    print("[release] license notices", flush=True)
    run([sys.executable, os.path.join(TOOLS, "release_legal.py"), "notices", "--out", root, "--llvm"],
        stdout=subprocess.DEVNULL)


def write_bundle_info(root, version, recomp, gpu, files):
    commit = out(["git", "rev-parse", "HEAD"], cwd=ROOT)
    gpu_info = dict(l.split(" ", 1) for l in open(os.path.join(gpu, "b3gpu.txt"), encoding="utf-8").read().splitlines()
                    if l and not l.startswith("file "))
    lines = [f"b3port {version}", f"commit {commit}",
             out([os.path.join(recomp, "b3recomp.exe"), "--version"]).replace("b3recomp ", "recomp "),
             f"gpu-interface {gpu_info.get('interface', '?')}", f"eden {gpu_info.get('eden', '?')}",
             f"ffmpeg {gpu_info.get('ffmpeg', '?')}",
             "llvm " + open(os.path.join(root, "toolchain", "VERSION.txt"), encoding="utf-8").readline().strip(), ""]
    for f in sorted(files):
        lines.append(f"file {os.path.relpath(f, root).replace(os.sep, '/')} {sha256(f)}")
    with open(os.path.join(root, "b3bundle.txt"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines) + "\n")


def check(root):
    """Nothing game-derived, nothing unexpected, nothing that names this PC's user."""
    problems = []
    files = list(files_under(root))
    top = {"b3launcher.exe", "README.txt", "b3bundle.txt", "LICENSE.txt", "THIRD_PARTY_NOTICES.md", "SOURCE.md"}
    top_dirs = {"bin", "include", "toolchain", "manifests", "licenses"}
    binp = set(RUNTIME_BIN + GPU_BIN + ["b3recomp.exe"])
    for f in files:
        rel = os.path.relpath(f, root)
        parts = rel.split(os.sep)
        name = parts[-1]
        if len(parts) == 1 and name not in top:
            problems.append(f"unexpected file on top: {rel}")
        if len(parts) > 1 and parts[0] not in top_dirs:
            problems.append(f"unexpected folder: {rel}")
        if parts[0] == "bin" and (len(parts) != 2 or name not in binp):
            problems.append(f"unexpected file in bin/: {rel}")
        if any(fnmatch.fnmatch(name.lower(), p) for p in FORBIDDEN):
            problems.append(f"game-derived name: {rel}")
        if any(p.lower() in FORBIDDEN_DIRS for p in parts[:-1]):
            problems.append(f"game-derived folder: {rel}")

    # No file identical to a game-derived file in work/ (compared by size, then SHA-256).
    by_size = {}
    for f in files:
        by_size.setdefault(os.path.getsize(f), []).append(f)
    compared = 0
    if os.path.isdir(WORK):
        for entry in os.listdir(WORK):
            if entry in WORK_TOOL_DIRS:
                continue
            for w in files_under(os.path.join(WORK, entry)) if os.path.isdir(os.path.join(WORK, entry)) else [
                    os.path.join(WORK, entry)]:
                # The runtime's own build folders hold the same kind of programs as bin/; only the
                # game library there is game-derived.
                rel = os.path.relpath(w, WORK).split(os.sep)
                if len(rel) == 3 and rel[0].startswith("port") and rel[1] == "build" and not rel[2].startswith("b3game"):
                    continue
                if len(rel) > 3 and rel[0].startswith("port") and rel[1] == "build":
                    continue
                try:
                    size = os.path.getsize(w)
                except OSError:
                    continue
                if size in by_size:
                    compared += 1
                    hw = sha256(w)
                    for f in by_size[size]:
                        if sha256(f) == hw:
                            problems.append(f"identical to work/{os.path.relpath(w, WORK)}: {os.path.relpath(f, root)}")

    # No path of this PC's user folder (would name the user, and would mean a file from this PC
    # got in instead of a build product); searched as UTF-8 and UTF-16 in every file.
    home = os.path.expanduser("~")
    needles = set()
    for h in (home, home.replace("\\", "/")):
        needles.add(h.lower().encode("utf-8"))
        needles.add(h.lower().encode("utf-16-le"))
    for f in files:
        with open(f, "rb") as fh:
            data = fh.read().lower()
        if any(n in data for n in needles):
            problems.append(f"contains the path of this PC's user folder: {os.path.relpath(f, root)}")
    return problems, len(files), compared


def make_zip(root, zip_path):
    base = os.path.basename(root)
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for f in sorted(files_under(root)):
            z.write(f, os.path.join(base, os.path.relpath(f, root)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--version", help="release name (default: git describe)")
    ap.add_argument("--gpu", metavar="DIR", help="an existing b3gpu package (default: build_eden.py --package)")
    ap.add_argument("--out", default=os.path.join(WORK, "release"), help="default work/release")
    ap.add_argument("--allow-dirty", action="store_true", help="build with uncommitted changes (testing only)")
    ap.add_argument("--no-zip", action="store_true")
    ap.add_argument("--no-source", action="store_true", help="skip the corresponding-source archives")
    a = ap.parse_args()
    if os.name != "nt":
        sys.exit("the release bundle is Windows-only for now")

    dirty = bool(out(["git", "status", "--porcelain", "--untracked-files=no"], cwd=ROOT))
    if dirty and not a.allow_dirty:
        sys.exit("uncommitted changes: a release has to match a commit (commit them, or --allow-dirty for a test)")
    version = a.version or out(["git", "describe", "--always", "--dirty"], cwd=ROOT)
    outdir = os.path.abspath(a.out)
    root = os.path.join(outdir, f"b3port-{version}")

    recomp, runtime, gpu, clang = build(a, os.path.join(outdir, "build"))
    print(f"[release] assembling {root}", flush=True)
    assemble(root, recomp, runtime, gpu, clang)
    write_bundle_info(root, version, recomp, gpu, list(files_under(root)))

    print("[release] checking the bundle", flush=True)
    problems, n, compared = check(root)
    if problems:
        sys.exit("the bundle failed the check:\n  " + "\n  ".join(problems))
    size = sum(os.path.getsize(f) for f in files_under(root))
    print(f"  ok: {n} files, {size / 1048576:.0f} MiB; {compared} same-size files in work/ compared, none identical")

    if not a.no_zip:
        zip_path = root + "-win64.zip"
        print(f"[release] {zip_path}", flush=True)
        make_zip(root, zip_path)
        print(f"  {os.path.getsize(zip_path) / 1048576:.0f} MiB")
    if not a.no_source:
        print("[release] corresponding source", flush=True)
        run([sys.executable, os.path.join(TOOLS, "release_legal.py"), "source", "--out", root + "-source"]
            + (["--allow-dirty"] if a.allow_dirty else []))
    print(f"\nrelease {version}: {root}")


if __name__ == "__main__":
    main()
