"""Command line interface. Run via tools/b3tool.py <command> ..."""
from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import time

from . import hactool, keys, manifest, npdm, nso
from .pfs0 import hash_file, read_entry, read_pfs0, stream_entry

GiB = 1024 ** 3


class Progress:
    def __init__(self, label: str):
        self.label = label
        self.start = time.monotonic()
        self.last = 0.0

    def __call__(self, done: int, total: int) -> None:
        now = time.monotonic()
        if now - self.last < 0.5 and done != total:
            return
        self.last = now
        rate = done / max(now - self.start, 1e-6) / (1024 ** 2)
        pct = 100.0 * done / total if total else 100.0
        sys.stderr.write(f"\r  {self.label}: {pct:5.1f}%  {done / GiB:6.2f}/{total / GiB:.2f} GiB  {rate:6.0f} MiB/s")
        if done == total:
            sys.stderr.write("\n")
        sys.stderr.flush()


def _fail(msg: str) -> int:
    print(f"error: {msg}", file=sys.stderr)
    return 1


# ---------------------------------------------------------------- inspect
def cmd_inspect(a) -> int:
    entries = read_pfs0(a.nsp)
    print(f"{a.nsp}\n  {len(entries)} entries:")
    for e in entries:
        print(f"    {e.name:<44} {e.size:>14,} bytes")

    for e in entries:
        if e.name.lower().endswith(".cnmt.xml"):
            meta = manifest.parse_cnmt_xml(read_entry(a.nsp, e))
            print(f"\n  cnmt.xml: {meta['type']} {meta['id']} version {meta['version']} "
                  f"(key generation {meta['key_generation_min']})")
            for c in meta["contents"]:
                print(f"    {c['type']:<18} {c['id']}  keygen {c['key_generation']}")

    has_ticket = any(e.name.lower().endswith(".tik") for e in entries)
    print(f"\n  ticket present: {'yes (titlekey crypto)' if has_ticket else 'no (standard crypto: prod.keys is enough)'}")

    m = manifest.match_manifest(entries)
    if m:
        print(f"  known build: {m['title']} [{m['title_id']}] v{m['version']}  ({os.path.basename(m['_path'])})")
        print("  run `verify` to check the hashes.")
    else:
        print("  known build: NO MATCH. This dump is not a build the project supports.")
    return 0


# ---------------------------------------------------------------- verify
def _verify_contents(nsp: str, m: dict, entries, only_program: bool = False) -> bool:
    ok = True
    for c in m["contents"]:
        if only_program and c["type"] != "Program":
            continue
        _, e = manifest.find_content(m, entries, c["type"])
        if e is None:
            print(f"  {c['type']:<18} MISSING")
            ok = False
            continue
        if not c.get("sha256"):
            print(f"  {c['type']:<18} present (not pinned)")
            continue
        digest = stream_entry(nsp, e, progress=Progress(c["type"]) if e.size > 64 * 1024 ** 2 else None)
        if digest == c["sha256"] and e.size == c["size"]:
            print(f"  {c['type']:<18} OK")
        else:
            # Converted (XCI->NSP) dumps rewrite NCA headers, so a whole-file mismatch alone
            # is not conclusive. Content identity is checked after decryption by `extract`.
            print(f"  {c['type']:<18} differs from official hash (normal for converted dumps; "
                  f"`extract` verifies the decrypted content)")
            ok = False
    return ok


def cmd_verify(a) -> int:
    entries = read_pfs0(a.nsp)
    m = manifest.match_manifest(entries)
    if not m:
        return _fail("this NSP does not match any known build in manifests/")
    print(f"Verifying against {os.path.basename(m['_path'])}")
    if _verify_contents(a.nsp, m, entries):
        print("All pinned contents match.")
        return 0
    return _fail("verification failed: this dump is modified, damaged, or a different build")


# ---------------------------------------------------------------- extract
def cmd_extract(a) -> int:
    entries = read_pfs0(a.nsp)
    m = manifest.match_manifest(entries)
    if not m:
        return _fail("this NSP does not match any known build in manifests/")
    prog, prog_entry = manifest.find_content(m, entries, "Program")
    if prog_entry is None:
        return _fail("Program NCA not found in the NSP")

    keys_path = a.keys or keys.default_keys_path()
    if not os.path.isfile(keys_path):
        return _fail(f"key file not found: {keys_path} (dump prod.keys from your own console)")
    missing = keys.missing_keys(keys_path, m.get("key_generation", 0))
    if missing:
        return _fail(f"{keys_path} is missing: {', '.join(missing)}")

    tool = hactool.find_tool(a.hactool)
    if not tool:
        return _fail("hactoolnet/hactool not found. Pass --hactool PATH or set B3_HACTOOL")

    out = os.path.abspath(a.out)
    nca_dir = os.path.join(out, "nca")
    exefs_dir = os.path.join(out, "exefs")
    romfs_dir = os.path.join(out, "romfs") if a.romfs else None
    analysis_dir = os.path.join(out, "analysis")
    os.makedirs(nca_dir, exist_ok=True)

    nca_path = os.path.join(nca_dir, f"{prog['id']}.nca")
    already = os.path.isfile(nca_path) and os.path.getsize(nca_path) == prog["size"]
    romfs_image = os.path.join(out, "romfs.bin") if a.romfs_image else None
    need = (0 if already else prog["size"]) + (prog["size"] if (a.romfs or a.romfs_image) else 0) + 2 * GiB
    free = shutil.disk_usage(out).free
    if free < need:
        return _fail(f"not enough free space in {out}: need ~{need / GiB:.1f} GiB, have {free / GiB:.1f} GiB")

    print("[1/3] Copying and verifying the Program NCA")
    if already:
        digest = hash_file(nca_path, Progress("verify"))
    else:
        digest = stream_entry(a.nsp, prog_entry, nca_path, Progress("copy+hash"))
    if digest == prog["sha256"]:
        print("  NCA hash matches the official content hash")
    elif a.strict:
        os.remove(nca_path)
        return _fail("Program NCA hash mismatch (--strict); refusing to continue")
    else:
        print("  WARNING: NCA hash differs from the official content hash. This is normal for\n"
              "  XCI->NSP conversions, which rewrite the NCA header. Identity is checked on the\n"
              "  decrypted ExeFS instead (NSO segment hashes and the pinned ExeFS manifest).")

    print("[2/3] Decrypting ExeFS" + (" and RomFS" if (a.romfs or romfs_image) else ""))
    try:
        hactool.extract_nca(tool, keys_path, nca_path, exefs_dir, romfs_dir, a.titlekeys, romfs_image)
    finally:
        if not a.keep_nca and os.path.isfile(nca_path):
            os.remove(nca_path)

    print("[3/3] Analysing ExeFS")
    report = analyse_exefs(exefs_dir, analysis_dir)
    report["title_id"] = m["title_id"]
    report["version"] = m["version"]
    report["program_nca_sha256"] = digest
    report["program_nca_official_hash_match"] = digest == prog["sha256"]
    bad_segments = [k for k, v in report["exefs"].items() if v.get("segment_hash_failures")]
    if bad_segments:
        return _fail(f"NSO segment hashes failed in: {', '.join(bad_segments)}; the dump is damaged or modified")
    with open(os.path.join(out, "extract_report.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(report, f, indent=2)
        f.write("\n")

    if not m.get("exefs"):
        m["exefs"] = {k: {"sha256": v["sha256"], "build_id": v.get("build_id")} for k, v in report["exefs"].items()}
        manifest.save_manifest(m)
        print(f"  pinned ExeFS hashes and build IDs into {os.path.basename(m['_path'])}")
    else:
        bad = [k for k, v in m["exefs"].items() if report["exefs"].get(k, {}).get("sha256") != v["sha256"]]
        if bad:
            return _fail(f"ExeFS files differ from the pinned manifest: {', '.join(bad)}")
        print("  ExeFS matches the pinned manifest")

    print(f"\nDone. Output in {out}")
    return 0


def analyse_exefs(exefs_dir: str, analysis_dir: str) -> dict:
    os.makedirs(analysis_dir, exist_ok=True)
    report: dict = {"exefs": {}}
    for name in sorted(os.listdir(exefs_dir)):
        path = os.path.join(exefs_dir, name)
        if not os.path.isfile(path):
            continue
        rec: dict = {"size": os.path.getsize(path), "sha256": hash_file(path)}
        if name.endswith(".npdm"):
            with open(path, "rb") as f:
                info = npdm.parse_npdm(f.read())
            with open(os.path.join(analysis_dir, f"{name}.json"), "w", encoding="utf-8", newline="\n") as f:
                json.dump(info, f, indent=2)
                f.write("\n")
            rec["kind"] = "npdm"
            print(f"  {name:<10} npdm: {len(info['syscalls'])} syscalls, {len(info['services']['access'])} services")
        elif nso.is_nso(path):
            t = time.monotonic()
            info = nso.dump_nso(path, analysis_dir)
            bad_hash = [s["name"] for s in info["segments"] if s["hash_ok"] is False]
            rec.update(kind="nso", build_id=info["build_id"], image_size=info["image_size"],
                       segment_hash_failures=bad_hash)
            print(f"  {name:<10} nso: image {info['image_size'] / 1024 ** 2:7.1f} MiB, "
                  f"{info['symbols']['exported']} exports / {info['symbols']['imported']} imports"
                  f"{'  SEGMENT HASH MISMATCH: ' + ','.join(bad_hash) if bad_hash else ''}"
                  f"  ({time.monotonic() - t:.1f}s)")
        else:
            rec["kind"] = "other"
        report["exefs"][name] = rec
    return report


def cmd_analyse(a) -> int:
    report = analyse_exefs(a.exefs, a.out)
    print(json.dumps({k: v.get("build_id") for k, v in report["exefs"].items() if v.get("build_id")}, indent=2))
    return 0


def cmd_code(a) -> int:
    from .code import analyse_all

    print(f"Analysing code in {a.analysis}")
    analyse_all(a.analysis, a.modules)
    return 0


# ---------------------------------------------------------------- main
def main(argv=None) -> int:
    p = argparse.ArgumentParser(prog="b3tool", description="Phase 1: verify, extract and analyse your own dump.")
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("inspect", help="list NSP contents and match against known builds (fast)")
    s.add_argument("nsp")
    s.set_defaults(func=cmd_inspect)

    s = sub.add_parser("verify", help="SHA-256 every pinned NCA against the manifest")
    s.add_argument("nsp")
    s.set_defaults(func=cmd_verify)

    s = sub.add_parser("extract", help="verify, decrypt ExeFS (and optionally RomFS), analyse")
    s.add_argument("nsp")
    s.add_argument("--keys", help="prod.keys from your own console (default ~/.switch/prod.keys)")
    s.add_argument("--titlekeys", help="title.keys (only needed for titlekey-encrypted dumps)")
    s.add_argument("--hactool", help="path to hactoolnet or hactool (default: search PATH, $B3_HACTOOL)")
    s.add_argument("--out", default="work", help="output directory (default: ./work)")
    s.add_argument("--romfs", action="store_true", help="also extract RomFS as files (~14 GiB more)")
    s.add_argument("--romfs-image", action="store_true",
                   help="also write the decrypted RomFS image to <out>/romfs.bin (~14 GiB; needed by the port)")
    s.add_argument("--keep-nca", action="store_true", help="keep the decrypted-from copy of the Program NCA")
    s.add_argument("--strict", action="store_true",
                   help="fail if the NCA's whole-file hash differs from the official one (breaks on converted dumps)")
    s.set_defaults(func=cmd_extract)

    s = sub.add_parser("analyse", help="re-run NSO/NPDM analysis on an extracted ExeFS directory")
    s.add_argument("exefs")
    s.add_argument("--out", default=os.path.join("work", "analysis"))
    s.set_defaults(func=cmd_analyse)

    s = sub.add_parser("code", help="Phase 2: function map, call graph, imports, syscalls")
    s.add_argument("modules", nargs="*", help="modules to analyse (default: all in the analysis dir)")
    s.add_argument("--analysis", default=os.path.join("work", "analysis"))
    s.set_defaults(func=cmd_code)

    a = p.parse_args(argv)
    try:
        return a.func(a)
    except (ValueError, OSError, RuntimeError) as e:
        return _fail(str(e))
    except KeyboardInterrupt:
        return _fail("interrupted")
