"""Thin wrapper around hactoolnet (LibHac) or hactool for NCA decryption.

Both tools accept the same flags for what we need:
    -k <keys> -t nca --exefsdir <dir> [--romfsdir <dir>] <file.nca>
"""
from __future__ import annotations

import os
import shutil
import subprocess
from typing import List, Optional

CANDIDATES = ("hactoolnet", "hactool")
REPO_BIN = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "bin"))


def find_tool(explicit: Optional[str]) -> Optional[str]:
    """Search order: --hactool, $B3_HACTOOL, <repo>/bin, then PATH."""
    for c in (explicit, os.environ.get("B3_HACTOOL")):
        if c:
            if os.path.isfile(c):
                return os.path.abspath(c)
            found = shutil.which(c)
            if found:
                return found
            if explicit:
                return None
    for name in CANDIDATES:
        for fname in (name + ".exe", name):
            p = os.path.join(REPO_BIN, fname)
            if os.path.isfile(p):
                return p
    for name in CANDIDATES:
        found = shutil.which(name)
        if found:
            return found
    return None


def extract_nca(
    tool: str,
    keys: str,
    nca: str,
    exefs_dir: str,
    romfs_dir: Optional[str] = None,
    titlekeys: Optional[str] = None,
    romfs_image: Optional[str] = None,
) -> None:
    args: List[str] = [tool, "-k", keys]
    if titlekeys:
        args += ["--titlekeys", titlekeys]
    args += ["-t", "nca", "--exefsdir", exefs_dir]
    if romfs_dir:
        args += ["--romfsdir", romfs_dir]
    if romfs_image:
        args.append(f"--romfs={romfs_image}")
    args.append(nca)
    os.makedirs(exefs_dir, exist_ok=True)
    if romfs_dir:
        os.makedirs(romfs_dir, exist_ok=True)
    print("running:", " ".join(f'"{a}"' if " " in a else a for a in args), flush=True)
    # hactool prints the full *value* of every key it does not recognise. Never let
    # those lines reach the console or logs.
    suppressed = 0
    proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace")
    assert proc.stdout is not None
    for line in proc.stdout:
        if "Failed to match key" in line or "(value " in line or "(Decrypted):" in line:
            suppressed += 1
            continue
        print("  " + line.rstrip(), flush=True)
    rc = proc.wait()
    if suppressed:
        print(f"  ({suppressed} unknown-key warnings from {os.path.basename(tool)} hidden: they contain key values)")
    if rc != 0:
        raise RuntimeError(f"{os.path.basename(tool)} exited with code {rc}")
    if not os.listdir(exefs_dir):
        raise RuntimeError(
            f"{os.path.basename(tool)} produced no ExeFS files; check that your keys "
            "include the right master key for this game"
        )
