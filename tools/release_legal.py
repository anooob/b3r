#!/usr/bin/env python3
"""License notices and corresponding source for a release.

The port is GPL-3.0 (LICENSE) and b3gpu.dll contains Eden (GPL-3.0-or-later), so a binary release
must come with the license texts of everything in it and with the complete corresponding source.

  python tools/release_legal.py notices --out DIR [--llvm]
      DIR/LICENSE.txt               the port's license (GPL-3.0)
      DIR/THIRD_PARTY_NOTICES.md    every component: version, license, which binaries, upstream
      DIR/SOURCE.md                 where the corresponding source is (the source archives)
      DIR/licenses/<component>/     each component's license files, as its authors ship them
      --llvm: the release bundles clang and lld for building the game code

  python tools/release_legal.py source --out DIR
      One archive per component, at exactly the version this checkout builds, plus SOURCES.txt
      with upstream URLs and SHA-256: this repository at HEAD (refuses uncommitted changes, so the
      archive matches the binaries), Eden at EDEN_COMMIT, and every library compiled into a shipped
      binary. Publish them next to the binaries (GPL-3.0 section 6: same place, no extra charge).

Run after build_eden.py and the runtime build, which fetch the sources it reads.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = os.path.join(ROOT, "work")
DEPS = os.path.join(WORK, "eden-build", "_deps")
EDEN = os.path.join(ROOT, "third_party", "eden")
GPU = "b3gpu.dll"
LAUNCH = "b3launcher.exe"
PORT = "b3port.exe"

sys.path.insert(0, os.path.join(ROOT, "tools"))
from build_eden import EDEN_COMMIT, EDEN_URL  # noqa: E402
from build_ffmpeg import FFMPEG_TAG, FFMPEG_URL  # noqa: E402


class C:
    """A component of the release."""

    def __init__(self, slug, name, spdx, url, src, licenses, used, note="", version=None, archive="git"):
        self.slug, self.name, self.spdx, self.url, self.src = slug, name, spdx, url, src
        self.licenses, self.used, self.note, self._version, self.archive = licenses, used, note, version, archive

    def version(self):
        if self._version:
            return self._version
        if os.path.isdir(os.path.join(self.src, ".git")) or self.src == ROOT:
            r = subprocess.run(["git", "-C", self.src, "describe", "--tags", "--always", "--abbrev=12"],
                               capture_output=True, text=True)
            if r.returncode == 0:
                return r.stdout.strip()
        return "unknown"


def boost_tarball():
    d = os.path.join(DEPS, "boost-subbuild", "boost-populate-prefix", "src")
    return next((os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith(".tar.xz")), None) if os.path.isdir(d) else None


def components(llvm):
    ext = os.path.join(EDEN, "externals")
    boost = boost_tarball()
    boost_version = re.search(r"boost-([0-9.]+)", os.path.basename(boost)).group(1) if boost else "unknown"
    cs = [
        C("b3", "b3 (this port)", "GPL-3.0", "this release's source archive", ROOT, ["LICENSE"],
          "everything", "The recompiler, runtime, setup tool, launcher and b3gpu's glue (runtime/eden)."),
        C("eden", "Eden", "GPL-3.0-or-later", EDEN_URL, EDEN, ["LICENSE.txt", "LICENSES/*"], GPU,
          "GPU emulation (common, shader_recompiler, video_core) and the nvdrv and nvnflinger services. Files keep "
          "their own SPDX headers; LICENSES/ has every license they name.", version=EDEN_COMMIT),
        C("bc_decoder", "bc_decoder (Skyline, in Eden's externals)", "MPL-2.0", EDEN_URL, EDEN,
          ["LICENSES/MPL-2.0.txt"], GPU, "Source: externals/bc_decoder in Eden's source archive.",
          version=f"Eden {EDEN_COMMIT[:12]}", archive=None),
        C("stb", "stb_dxt (in Eden's externals)", "MIT", "https://github.com/nothings/stb", os.path.join(ext, "stb"),
          ["stb_dxt.h"], GPU, "Its copyright and license notice are in the header, which is shipped as is. Source: "
          "externals/stb in Eden's source archive.", version=f"Eden {EDEN_COMMIT[:12]}", archive=None),
        C("demangle", "LLVM Itanium demangler (in Eden's externals)", "Apache-2.0 WITH LLVM-exception",
          "https://github.com/llvm/llvm-project", EDEN, ["LICENSES/Apache-2.0.txt", "LICENSES/LLVM-exception.txt"], GPU,
          "Source: externals/demangle in Eden's source archive.", version=f"Eden {EDEN_COMMIT[:12]}", archive=None),
        C("fidelityfx-fsr", "AMD FidelityFX Super Resolution 1 (in Eden's externals)", "MIT",
          "https://github.com/GPUOpen-Effects/FidelityFX-FSR", os.path.join(ext, "FidelityFX-FSR"), ["license.txt"], GPU,
          "Shader code compiled into b3gpu. Source: externals/FidelityFX-FSR in Eden's source archive.",
          version=f"Eden {EDEN_COMMIT[:12]}", archive=None),
        C("boost", "Boost", "BSL-1.0", "https://www.boost.org/", os.path.join(DEPS, "boost-src"), ["LICENSE_1_0.txt"],
          GPU, "Headers, filesystem and context.", version=boost_version, archive="file"),
        C("lz4", "LZ4 library", "BSD-2-Clause", "https://github.com/lz4/lz4", os.path.join(DEPS, "lz4-src"),
          ["lib/LICENSE"], GPU),
        C("zstd", "Zstandard", "BSD-3-Clause OR GPL-2.0-only", "https://github.com/facebook/zstd",
          os.path.join(DEPS, "zstd-src"), ["LICENSE", "COPYING"], GPU, "Used under the BSD license."),
        C("xbyak", "Xbyak", "BSD-3-Clause", "https://github.com/herumi/xbyak", os.path.join(DEPS, "xbyak-src"),
          ["COPYRIGHT"], GPU),
        C("sirit", "sirit (Eden's fork)", "BSD-3-Clause; repository also ships GPL-3.0 and AGPL-3.0 texts",
          "https://github.com/eden-emulator/sirit", os.path.join(DEPS, "sirit-src"), ["LICENSE", "LICENSE.txt"], GPU,
          "Its source files carry 3-Clause BSD headers; the repository's LICENSE (AGPL-3.0) and LICENSE.txt (GPL-3.0) "
          "were added in one 2026 commit. Each is compatible with this GPL-3.0 release, whose source is published."),
        C("spirv-headers", "SPIR-V Headers", "MIT", "https://github.com/KhronosGroup/SPIRV-Headers",
          os.path.join(DEPS, "spirv-headers-src"), ["LICENSE"], GPU),
        C("vulkan-headers", "Vulkan-Headers", "Apache-2.0 OR MIT", "https://github.com/KhronosGroup/Vulkan-Headers",
          os.path.join(DEPS, "vulkanheaders-src"), ["LICENSE.md", "LICENSES/*"], GPU),
        C("vulkan-utility-libraries", "Vulkan-Utility-Libraries", "Apache-2.0",
          "https://github.com/KhronosGroup/Vulkan-Utility-Libraries", os.path.join(DEPS, "vulkanutilitylibraries-src"),
          ["LICENSE.md", "LICENSES/*"], GPU),
        C("vulkan-memory-allocator", "Vulkan Memory Allocator", "MIT",
          "https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator",
          os.path.join(DEPS, "vulkanmemoryallocator-src"), ["LICENSE.txt"], GPU),
        C("zbic", "zbic", "GPL-2.0", "https://github.com/kinnay/zbic", os.path.join(DEPS, "zbic-src"), ["LICENSE"],
          "none (build only)", "Fetched so Eden's common library configures; nothing in b3gpu calls it, so its code is "
          "not linked into any shipped binary. Its source is in the source archives all the same."),
        C("ffmpeg", "FFmpeg (libavcodec, libavutil)", "LGPL-2.1-or-later", FFMPEG_URL,
          os.path.join(WORK, "ffmpeg", "src"), ["LICENSE.md", "COPYING.LGPLv2.1", "COPYING.LGPLv3"],
          "avcodec-62.dll, avutil-60.dll", "Unmodified, VP9 decoder only; tools/build_ffmpeg.py has the configure "
          "options. Replaceable: b3gpu.dll loads these DLLs by name.", version=FFMPEG_TAG),
        C("sdl", "SDL 3", "Zlib", "https://github.com/libsdl-org/SDL", os.path.join(ROOT, "third_party", "SDL"),
          ["LICENSE.txt"], f"{PORT}, {LAUNCH}"),
        C("imgui", "Dear ImGui", "MIT", "https://github.com/ocornut/imgui", os.path.join(ROOT, "third_party", "imgui"),
          ["LICENSE.txt"], LAUNCH),
        C("compiler-rt", "LLVM compiler-rt builtins", "Apache-2.0 WITH LLVM-exception",
          "https://github.com/llvm/llvm-project", EDEN, ["LICENSES/Apache-2.0.txt", "LICENSES/LLVM-exception.txt"], GPU,
          "128-bit division helpers (clang_rt.builtins) linked into b3gpu; no notice required for binaries under the "
          "LLVM exception, listed for completeness.", version="as installed with clang", archive=None),
    ]
    if llvm:
        cs.append(C("llvm", "LLVM (clang, lld, clang's headers)", "Apache-2.0 WITH LLVM-exception",
                    "https://github.com/llvm/llvm-project", EDEN, ["LICENSES/Apache-2.0.txt", "LICENSES/LLVM-exception.txt"],
                    "toolchain/", "Unmodified release binaries, used to build the game code on the user's machine.",
                    version="see toolchain/", archive=None))
    return cs


def license_files(c):
    out = []
    for pat in c.licenses:
        if pat.endswith("/*"):
            d = os.path.join(c.src, pat[:-2])
            if os.path.isdir(d):
                out += [os.path.join(d, f) for f in sorted(os.listdir(d)) if os.path.isfile(os.path.join(d, f))]
        elif os.path.isfile(os.path.join(c.src, pat)):
            out.append(os.path.join(c.src, pat))
    return out


def cmd_notices(a):
    out = os.path.abspath(a.out)
    lic = os.path.join(out, "licenses")
    if os.path.isdir(lic):
        shutil.rmtree(lic)
    os.makedirs(lic)
    shutil.copy2(os.path.join(ROOT, "LICENSE"), os.path.join(out, "LICENSE.txt"))
    rows, missing = [], []
    for c in components(a.llvm):
        files = license_files(c)
        if not files:
            missing.append(f"{c.name}: no license file in {c.src} (fetch/build it first)")
            continue
        d = os.path.join(lic, c.slug)
        os.makedirs(d, exist_ok=True)
        for f in files:
            shutil.copy2(f, os.path.join(d, os.path.relpath(f, c.src).replace(os.sep, "_").replace("/", "_")))
        rows.append(c)
    if missing:
        sys.exit("missing license files:\n  " + "\n  ".join(missing))
    md = ["# Third-party notices", "",
          "This release of b3 is licensed under the GNU General Public License version 3 (LICENSE.txt). It contains the "
          "components below. Each one's license files, exactly as its authors ship them, are in `licenses/<name>/`. "
          "The complete corresponding source of the release, including every component, is described in SOURCE.md.", "",
          "| Component | Version | License | In | Upstream |", "|---|---|---|---|---|"]
    for c in rows:
        md.append(f"| {c.name} | `{c.version()}` | {c.spdx} | {c.used} | {c.url} |")
    md += ["", "## Notes", ""]
    md += [f"- **{c.name}** (`licenses/{c.slug}/`): {c.note}" for c in rows if c.note]
    md += ["", "Not included: the game. The game code library (b3game.dll) is built on the user's machine from "
           "their own dump and is never distributed. The Visual C++ runtime is linked statically under the Visual "
           "Studio license terms; the Universal C Runtime is part of Windows.", ""]
    with open(os.path.join(out, "THIRD_PARTY_NOTICES.md"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(md))
    commit = git_out(ROOT, "rev-parse", "HEAD")
    src = ["# Source code", "",
           "b3 is free software under the GNU General Public License version 3 (LICENSE.txt), and b3gpu.dll contains "
           "Eden (GPL-3.0-or-later). The complete corresponding source of this release is published in the same place "
           "as the release itself, as the archives listed in SOURCES.txt there:", "",
           f"- `b3-{commit[:12]}-source.tar.gz`: this port at commit `{commit}`: the recompiler, runtime, setup tool, "
           "launcher, b3gpu's glue and patches to Eden (runtime/eden), and the build scripts (tools/) that fetch and "
           "build everything else at pinned versions.",
           f"- `eden-{EDEN_COMMIT[:12]}-source.tar.gz`: Eden at commit `{EDEN_COMMIT}` ({EDEN_URL}), unmodified "
           "(runtime/eden patches some files at build time; the patches are in the port's archive).",
           "- One archive per library compiled into the binaries (Boost, LZ4, Zstandard, Xbyak, sirit, SPIR-V Headers, "
           "Vulkan-Headers, Vulkan-Utility-Libraries, Vulkan Memory Allocator, SDL, Dear ImGui, FFmpeg) and zbic, "
           "which the build fetches.", "",
           "To build: see README.md in the port's archive (tools/build_eden.py, tools/build_ffmpeg.py, "
           "tools/build_port.py). If the archives are not available where you got this release, ask whoever "
           "distributed it to you: under GPL-3.0 they must provide them.", ""]
    with open(os.path.join(out, "SOURCE.md"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(src))
    n = sum(len(os.listdir(os.path.join(lic, d))) for d in os.listdir(lic))
    print(f"notices in {out}: {len(rows)} components, {n} license files")


def git_out(d, *args):
    r = subprocess.run(["git", "-C", d] + list(args), capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"git {' '.join(args)} failed in {d}: {r.stderr.strip()}")
    return r.stdout.strip()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def cmd_source(a):
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    dirty = git_out(ROOT, "status", "--porcelain", "--untracked-files=no")
    if dirty and not a.allow_dirty:
        sys.exit("the working tree has uncommitted changes, so HEAD is not what was built: commit them first "
                 "(or pass --allow-dirty for a test)")
    if git_out(EDEN, "rev-parse", "HEAD") != EDEN_COMMIT:
        sys.exit(f"third_party/eden is not at {EDEN_COMMIT}")
    lines = []
    for c in components(False):
        if c.archive is None:
            continue
        if c.archive == "file":  # the exact upstream tarball the build downloaded
            tar = boost_tarball()
            if not tar:
                sys.exit(f"{c.name}: the downloaded archive is missing; run build_eden.py")
            name = os.path.basename(tar)
            shutil.copy2(tar, os.path.join(out, name))
        else:
            if not os.path.isdir(os.path.join(c.src, ".git")):
                sys.exit(f"{c.name}: {c.src} is not a git checkout; run the build that fetches it")
            commit = git_out(c.src, "rev-parse", "HEAD")
            name = f"{c.slug}-{commit[:12]}-source.tar.gz"
            target = os.path.join(out, name)
            if not os.path.isfile(target):
                print(f"  {name}", flush=True)
                r = subprocess.run(["git", "-C", c.src, "archive", "--format=tar.gz", f"--prefix={c.slug}/", "-o", target,
                                    "HEAD"])
                if r.returncode:
                    sys.exit(f"git archive failed for {c.name}")
        lines.append(f"{name}  {sha256(os.path.join(out, name))}  {c.name} {c.version()}  ({c.spdx})  {c.url}")
    with open(os.path.join(out, "SOURCES.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("Corresponding source of this b3 release. Each line: archive, SHA-256, component and version, "
                "license, upstream.\n\n" + "\n".join(lines) + "\n")
    size = sum(os.path.getsize(os.path.join(out, l.split()[0])) for l in lines)
    print(f"source archives in {out}: {len(lines)} archives, {size / 1048576:.0f} MiB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    n = sub.add_parser("notices", help="license files and notices for a release folder")
    n.add_argument("--out", required=True)
    n.add_argument("--llvm", action="store_true", help="the release bundles clang and lld")
    s = sub.add_parser("source", help="corresponding-source archives")
    s.add_argument("--out", required=True)
    s.add_argument("--allow-dirty", action="store_true", help="archive HEAD even with uncommitted changes (testing)")
    a = ap.parse_args()
    cmd_notices(a) if a.cmd == "notices" else cmd_source(a)


if __name__ == "__main__":
    main()
