"""Phase 2 code analysis: function map, call graph statistics, imports, syscalls.

For each module it writes into the analysis directory:
  <mod>.functions.tsv        every function: bounds, how it was found, name, call stats
  <mod>.code.json            instruction-class histogram, system registers, syscall sites,
                             import usage, indirect-branch statistics, coverage gaps
  <mod>.ghidra_symbols.txt   for Ghidra's ImportSymbolsScript.py (load <mod>.image.bin
                             as raw AARCH64 little-endian at base 0)
and PHASE2_SUMMARY.md across all modules.
"""
from __future__ import annotations

import bisect
import json
import os
import time
from collections import Counter, defaultdict
from typing import Dict, List, Optional, Set, Tuple

from . import a64
from .ehframe import functions_from_eh_frame_hdr
from .module import (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE,
                     STT_FUNC, Module)
from .npdm import SVC_NAMES

SOURCE_ORDER = ("eh", "sym", "plt", "bl", "ptr", "addr")


def short_demangle(name: str) -> str:
    """Readable `a::b::c` for common Itanium nested names; falls back to the raw name."""
    if not name.startswith("_Z"):
        return name
    s, i, parts = name, 2, []
    nested = s.startswith("_ZN")
    if nested:
        i = 3
        while i < len(s) and s[i] in "KVrRO":
            i += 1
    while i < len(s):
        c = s[i]
        if c.isdigit():
            j = i
            while j < len(s) and s[j].isdigit():
                j += 1
            n = int(s[i:j])
            parts.append(s[j : j + n])
            i = j + n
            if not nested:
                break
        elif nested and s.startswith("St", i):
            parts.append("std")
            i += 2
        elif nested and c in "CD" and i + 1 < len(s) and s[i + 1].isdigit() and parts:
            parts.append(("~" if c == "D" else "") + parts[-1].split("<")[0])
            i += 2
        elif nested and c == "I" and parts:
            parts[-1] += "<...>"
            depth = 0
            while i < len(s):  # skip the template argument list
                if s[i] == "I":
                    depth += 1
                elif s[i] == "E":
                    depth -= 1
                    if depth == 0:
                        i += 1
                        break
                i += 1
        elif nested and c == "E":
            break
        else:
            return name
    return "::".join(parts) if parts else name


class FunctionMap:
    def __init__(self):
        self.sources: Dict[int, Set[str]] = defaultdict(set)
        self.ends: Dict[int, int] = {}
        self.names: Dict[int, str] = {}
        self.starts: List[int] = []
        self.bounds: List[int] = []

    def add(self, addr: int, source: str, end: Optional[int] = None, name: Optional[str] = None):
        self.sources[addr].add(source)
        if end is not None and addr not in self.ends:
            self.ends[addr] = end
        if name and addr not in self.names:
            self.names[addr] = name

    def finalise(self, text_end: int):
        self.starts = sorted(self.sources)
        self.bounds = []
        for i, a in enumerate(self.starts):
            nxt = self.starts[i + 1] if i + 1 < len(self.starts) else text_end
            self.bounds.append(self.ends.get(a) or nxt)

    def containing(self, pc: int) -> int:
        """Index of the function containing pc, or -1."""
        i = bisect.bisect_right(self.starts, pc) - 1
        if i >= 0 and pc < self.bounds[i]:
            return i
        return -1


def _range_lookup(ranges: List[Tuple[int, int]], starts: List[int], pc: int) -> int:
    i = bisect.bisect_right(starts, pc) - 1
    return i if i >= 0 and pc < ranges[i][1] else -1


def analyse_module(analysis_dir: str, name: str, exports_by_module: Dict[str, Dict[str, int]]) -> dict:
    t_start = time.monotonic()
    m = Module(analysis_dir, name)
    t0, t1 = m.text
    fm = FunctionMap()

    # 1. Unwind tables
    eh: List[Tuple[int, int]] = []
    mod0 = m.info.get("mod0")
    if mod0 and mod0["eh_frame_hdr_end"] > mod0["eh_frame_hdr_start"]:
        eh = functions_from_eh_frame_hdr(m.image, mod0["eh_frame_hdr_start"])
    for a, b in eh:
        fm.add(a, "eh", end=b)
    eh_starts = [a for a, _ in eh]

    # 2. Exported / defined function symbols
    for s in m.symbols:
        if s.defined and s.name and m.in_text(s.value) and (s.type == STT_FUNC or s.type == 0):
            fm.add(s.value, "sym", end=(s.value + s.size) if s.size else None, name=s.name)

    # 2b. Module entry: an executable module may start with `b start` (rtld does). Neither the
    # stub nor its target has unwind info, so add both explicitly.
    w0 = int.from_bytes(m.image[t0:t0 + 4], "little")
    if (w0 & 0xFC000000) == 0x14000000:
        tgt = t0 + (a64._sext(w0 & 0x3FFFFFF, 26) << 2)
        fm.add(t0, "sym", end=t0 + 4, name="__module_entry")
        if t0 < tgt < t1 and _range_lookup(eh, eh_starts, tgt) < 0:
            fm.add(tgt, "sym", name="__module_start")

    # 3. Instruction scan
    sr = a64.scan(m.image[t0:t1], t0, t1)

    # 4. PLT stubs -> imported names
    got_names = {r.offset: m.symbols[r.sym].name for r in m.relocs if r.type == R_AARCH64_JUMP_SLOT}
    plt: Dict[int, str] = {}
    for stub, slot in a64.find_plt_stubs(sr.words, t0):
        if slot in got_names:
            plt[stub] = got_names[slot]
            fm.add(stub, "plt", end=stub + 16, name=got_names[slot])
    # PLT0 (lazy-binding header): stp x16, x30, [sp, #-16]! ; adrp x16 ; ldr x17 ; add x16 ; br x17
    words = sr.words
    for i in range(len(words) - 4):
        if words[i] == 0xA9BF7BF0 and (words[i + 1] & 0x9F00001F) == 0x90000010 and words[i + 4] == 0xD61F0220:
            fm.add(t0 + 4 * i, "plt", end=t0 + 4 * i + 0x20, name="__plt0")
    got_imports = sorted({m.symbols[r.sym].name for r in m.relocs
                          if r.type in (R_AARCH64_GLOB_DAT, R_AARCH64_ABS64) and r.sym
                          and not m.symbols[r.sym].defined})

    # 5. Code pointers stored in data (vtables, callback tables)
    ptr_targets: Set[int] = set()
    for r in m.relocs:
        if r.type == R_AARCH64_RELATIVE and m.in_text(r.addend):
            ptr_targets.add(r.addend)
        elif r.type in (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT) and r.sym and m.symbols[r.sym].defined:
            v = m.symbols[r.sym].value + r.addend
            if m.in_text(v):
                ptr_targets.add(v)

    # 6. New function starts from BL targets and data pointers that fall outside unwind ranges
    interior_calls = Counter()
    interior_ptrs = 0
    bl_targets = Counter(t for _, t in sr.calls)
    for t, n in bl_targets.items():
        if not m.in_text(t):
            continue
        if t in fm.sources:
            fm.sources[t].add("bl")
        elif _range_lookup(eh, eh_starts, t) >= 0:
            interior_calls[t] += n
        else:
            fm.add(t, "bl")
    for t in ptr_targets:
        if t in fm.sources:
            fm.sources[t].add("ptr")
        elif _range_lookup(eh, eh_starts, t) >= 0:
            interior_ptrs += 1
        else:
            fm.add(t, "ptr")
    # Hand-written code without unwind info (e.g. svc wrappers `svc #n; ret`): whatever follows
    # a RET is a new function, unless it is padding or a direct branch crosses that point
    # (code after a RET that is still reached from earlier in the same routine).
    padding = {0, 0xD503201F, 0xE7FFDEFE}

    def branch_target(i):
        w, pc = words[i], t0 + 4 * i
        if (w & 0xFC000000) == 0x14000000:                                   # B
            return pc + (a64._sext(w & 0x3FFFFFF, 26) << 2)
        if (w & 0xFF000010) == 0x54000000 or (w & 0x7E000000) == 0x34000000:  # B.cond, CBZ/CBNZ
            return pc + (a64._sext((w >> 5) & 0x7FFFF, 19) << 2)
        if (w & 0x7E000000) == 0x36000000:                                   # TBZ/TBNZ
            return pc + (a64._sext((w >> 5) & 0x3FFF, 14) << 2)
        return None

    known = sorted(set(fm.sources) | set(eh_starts))
    for i in range(len(words) - 1):
        if (words[i] & 0xFFFFFC1F) != 0xD65F0000:
            continue
        s = t0 + 4 * (i + 1)
        if words[i + 1] in padding or s in fm.sources:
            continue
        if _range_lookup(eh, eh_starts, s - 4) >= 0 or _range_lookup(eh, eh_starts, s) >= 0:
            continue
        k = bisect.bisect_left(known, s)
        lo = known[k - 1] if k > 0 else t0
        hi = known[k] if k < len(known) else t1
        crossing = False
        for j in range((lo - t0) // 4, (hi - t0) // 4):
            t = branch_target(j)
            pc = t0 + 4 * j
            if t is not None and lo <= t < hi and ((pc < s <= t) or (t < s <= pc)):
                crossing = True
                break
        if not crossing:
            fm.add(s, "addr")
    for _, t in sr.code_refs:
        if t in fm.sources:
            fm.sources[t].add("addr")
        elif not (t & 3) and _range_lookup(eh, eh_starts, t) < 0:
            # Address computed in code (ADR / ADRP+ADD) outside any unwind-table function:
            # a callback or hand-written entry point (e.g. rtld's callbacks into itself).
            fm.add(t, "addr")
    fm.finalise(t1)
    n = len(fm.starts)

    # 7. Per-function statistics
    calls_out, callers, blr_n, br_n, svc_n, tail_n = ([0] * n for _ in range(6))
    caller_sets: Dict[int, Set[int]] = defaultdict(set)
    import_calls = Counter()
    for pc, t in sr.calls:
        i = fm.containing(pc)
        if i >= 0:
            calls_out[i] += 1
        if t in plt:
            import_calls[plt[t]] += 1
        j = fm.containing(t)
        if j >= 0 and fm.starts[j] == t:
            caller_sets[j].add(i)
    for j, s in caller_sets.items():
        callers[j] = len(s)
    cross_jumps = 0
    for pc, t in sr.jumps:
        i = fm.containing(pc)
        if i >= 0 and fm.starts[i] <= t < fm.bounds[i]:
            continue
        j = fm.containing(t)
        if j >= 0 and fm.starts[j] == t:
            if i >= 0:
                tail_n[i] += 1
            if t in plt:
                import_calls[plt[t]] += 1
        else:
            cross_jumps += 1
    for pc in sr.blr:
        i = fm.containing(pc)
        if i >= 0:
            blr_n[i] += 1
    plt_br = 0
    for pc, reg in sr.br:
        i = fm.containing(pc)
        if i >= 0 and fm.starts[i] in plt:
            plt_br += 1
        elif i >= 0:
            br_n[i] += 1
    svc_sites: Dict[str, List[str]] = defaultdict(list)
    for pc, imm in sr.svc:
        i = fm.containing(pc)
        if i >= 0:
            svc_n[i] += 1
        fname = fm.names.get(fm.starts[i], f"fn_{fm.starts[i]:X}") if i >= 0 else f"?@{pc:X}"
        svc_sites[f"0x{imm:02X} {SVC_NAMES.get(imm, '?')}"].append(short_demangle(fname))

    # 8. Coverage gaps (code not inside any known function)
    gaps = []
    cursor = t0
    for a, b in sorted(zip(fm.starts, fm.bounds)):
        if a > cursor:
            gaps.append((cursor, a))
        cursor = max(cursor, b)
    if cursor < t1:
        gaps.append((cursor, t1))
    real_gaps = []
    for a, b in gaps:
        chunk = m.image[a:b]
        ws = [int.from_bytes(chunk[k:k + 4], "little") for k in range(0, len(chunk) - 3, 4)]
        if any(w not in (0, 0xD503201F) for w in ws):  # not just zero/NOP padding
            real_gaps.append((a, b))

    # 9. Import resolution against other modules' exports
    imported = sorted({s.name for s in m.symbols if s.name and not s.defined})
    provider = {}
    for sym in imported:
        provider[sym] = next((mod for mod, ex in exports_by_module.items() if mod != name and sym in ex), None)

    by_source = Counter()
    for a in fm.starts:
        for s in fm.sources[a]:
            by_source[s] += 1
    only = Counter("+".join(sorted(fm.sources[a], key=SOURCE_ORDER.index)) for a in fm.starts
                   if "eh" not in fm.sources[a])

    # ---- write outputs
    with open(os.path.join(analysis_dir, f"{name}.functions.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("start\tend\tsize\tsources\tcalls_out\tcallers\ttail_calls\tblr\tbr\tsvc\tname\tshort_name\n")
        for i, a in enumerate(fm.starts):
            nm = fm.names.get(a, "")
            src = ",".join(sorted(fm.sources[a], key=SOURCE_ORDER.index))
            f.write(f"0x{a:X}\t0x{fm.bounds[i]:X}\t{fm.bounds[i] - a}\t{src}\t{calls_out[i]}\t{callers[i]}\t"
                    f"{tail_n[i]}\t{blr_n[i]}\t{br_n[i]}\t{svc_n[i]}\t{nm}\t{short_demangle(nm) if nm else ''}\n")

    with open(os.path.join(analysis_dir, f"{name}.ghidra_symbols.txt"), "w", encoding="utf-8", newline="\n") as f:
        for a in fm.starts:
            nm = fm.names.get(a) or f"fn_{a:08X}"
            f.write(f"{nm} 0x{a:X} f\n")

    def top(items, k=25):
        return [{"name": short_demangle(nm), "mangled": nm, "count": c} for nm, c in items.most_common(k)]

    report = {
        "module": name,
        "text_bytes": t1 - t0,
        "instructions": sr.count,
        "functions": {
            "total": n,
            "found_by": dict(by_source),
            "without_unwind_info": dict(only),
            "named": sum(1 for a in fm.starts if a in fm.names),
            "address_taken_in_data": sum(1 for a in fm.starts if "ptr" in fm.sources[a]),
            "interior_call_targets": len(interior_calls),
            "interior_data_pointers": interior_ptrs,
        },
        "coverage": {
            "unwind_ranges": len(eh),
            "gap_count": len(real_gaps),
            "gap_bytes": sum(b - a for a, b in real_gaps),
            "first_gaps": [f"0x{a:X}-0x{b:X}" for a, b in real_gaps[:20]],
        },
        "control_flow": {
            "direct_calls": len(sr.calls),
            "indirect_calls_blr": len(sr.blr),
            "indirect_jumps_br": len(sr.br) - plt_br,
            "functions_with_indirect_jumps": sum(1 for x in br_n if x),
            "tail_calls": sum(tail_n),
            "jumps_into_other_function_bodies": cross_jumps,
            "plt_stubs": len(plt),
        },
        "instruction_classes": dict(sr.classes.most_common()),
        "system_registers_read": dict(sr.mrs.most_common()),
        "system_registers_written": dict(sr.msr.most_common()),
        "cache_and_system_ops": dict(sr.sys_ops.most_common()),
        "syscall_sites": {k: sorted(set(v)) for k, v in sorted(svc_sites.items())},
        "imports": {
            "count": len(imported),
            "by_provider": dict(Counter(provider.get(s) or "unresolved" for s in imported)),
            "unresolved": [s for s in imported if not provider.get(s)][:50],
            "most_called": top(import_calls, 60),
            "referenced_via_got": [short_demangle(s) for s in got_imports][:100],
        },
        "most_called_functions": [
            {"address": f"0x{fm.starts[i]:X}", "name": short_demangle(fm.names.get(fm.starts[i], "")), "callers": callers[i]}
            for i in sorted(range(n), key=lambda i: -callers[i])[:25]
        ],
        "most_indirect_jumps": [
            {"address": f"0x{fm.starts[i]:X}", "name": short_demangle(fm.names.get(fm.starts[i], "")), "br": br_n[i],
             "size": fm.bounds[i] - fm.starts[i]}
            for i in sorted(range(n), key=lambda i: -br_n[i])[:15] if br_n[i]
        ],
        "seconds": round(time.monotonic() - t_start, 1),
    }
    with open(os.path.join(analysis_dir, f"{name}.code.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(report, f, indent=2)
        f.write("\n")
    return report


def module_exports(analysis_dir: str, name: str) -> Dict[str, int]:
    m = Module(analysis_dir, name)
    return {s.name: s.value for s in m.symbols if s.defined and s.name}


def write_summary(analysis_dir: str, reports: List[dict]) -> str:
    L = ["# Phase 2 code analysis summary", ""]
    L.append("| Module | Code | Instructions | Functions | Named | No unwind info | Gaps (bytes) | BLR | BR |")
    L.append("|---|---|---|---|---|---|---|---|---|")
    for r in reports:
        fn, cf, cov = r["functions"], r["control_flow"], r["coverage"]
        L.append(f"| {r['module']} | {r['text_bytes'] / 2**20:.1f} MiB | {r['instructions']:,} | {fn['total']:,} | "
                 f"{fn['named']:,} | {sum(fn['without_unwind_info'].values()):,} | {cov['gap_bytes']:,} | "
                 f"{cf['indirect_calls_blr']:,} | {cf['indirect_jumps_br']:,} |")
    for r in reports:
        L += ["", f"## {r['module']}", ""]
        L.append("Instruction classes: " + ", ".join(f"{k} {v:,}" for k, v in r["instruction_classes"].items()))
        if r["system_registers_read"]:
            L.append("")
            L.append("System registers read: " + ", ".join(f"{k} {v}" for k, v in r["system_registers_read"].items()))
        if r["system_registers_written"]:
            L.append("System registers written: " + ", ".join(f"{k} {v}" for k, v in r["system_registers_written"].items()))
        if r["cache_and_system_ops"]:
            L.append("Cache/system ops: " + ", ".join(f"{k} {v}" for k, v in r["cache_and_system_ops"].items()))
        if r["syscall_sites"]:
            L += ["", "Syscall sites:", ""]
            for k, v in r["syscall_sites"].items():
                L.append(f"- `{k}` in {', '.join(v[:4])}{' ...' if len(v) > 4 else ''}")
        imp = r["imports"]
        if imp["count"]:
            L += ["", f"Imports: {imp['count']} ({', '.join(f'{k}: {v}' for k, v in imp['by_provider'].items())})", ""]
            for e in imp["most_called"][:30]:
                L.append(f"- {e['count']:>5}× `{e['name']}`")
    path = os.path.join(analysis_dir, "PHASE2_SUMMARY.md")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(L) + "\n")
    return path


def analyse_all(analysis_dir: str, modules: Optional[List[str]] = None) -> List[dict]:
    if not modules:
        modules = sorted(f[: -len(".image.bin")] for f in os.listdir(analysis_dir) if f.endswith(".image.bin"))
    exports = {mod: module_exports(analysis_dir, mod) for mod in modules}
    reports = []
    for mod in modules:
        r = analyse_module(analysis_dir, mod, exports)
        fn = r["functions"]
        print(f"  {mod:<10} {fn['total']:>6,} functions ({fn['named']:,} named), "
              f"{r['coverage']['gap_bytes']:,} uncovered bytes, "
              f"{r['control_flow']['indirect_calls_blr']:,} BLR / {r['control_flow']['indirect_jumps_br']:,} BR  "
              f"({r['seconds']}s)")
        reports.append(r)
    print(f"  summary: {write_summary(analysis_dir, reports)}")
    return reports
