"""Minimal AArch64 scanner: classifies every instruction and records the control-flow
and system-level events Phase 2 needs. It is not a full disassembler; the Phase 3
recompiler will need a complete decoder.
"""
from __future__ import annotations

import sys
from array import array
from collections import Counter
from dataclasses import dataclass, field
from typing import Dict, List, Tuple

SYSREG_NAMES = {
    "S3_3_C13_C0_2": "TPIDR_EL0", "S3_3_C13_C0_3": "TPIDRRO_EL0",
    "S3_3_C14_C0_0": "CNTFRQ_EL0", "S3_3_C14_C0_1": "CNTPCT_EL0", "S3_3_C14_C0_2": "CNTVCT_EL0",
    "S3_3_C4_C4_0": "FPCR", "S3_3_C4_C4_1": "FPSR", "S3_3_C4_C2_0": "NZCV",
    "S3_3_C0_C0_7": "DCZID_EL0", "S3_3_C0_C0_1": "CTR_EL0",
    "S3_0_C0_C0_0": "MIDR_EL1", "S3_0_C0_C0_5": "MPIDR_EL1",
}
SYS_OPS = {
    (3, 7, 4, 1): "DC ZVA", (3, 7, 14, 1): "DC CIVAC", (3, 7, 10, 1): "DC CVAC",
    (3, 7, 11, 1): "DC CVAU", (0, 7, 6, 1): "DC IVAC", (3, 7, 5, 1): "IC IVAU", (0, 7, 5, 0): "IC IALLU",
}


def _sext(v: int, bits: int) -> int:
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def sysreg_name(w: int) -> str:
    o0 = (w >> 19) & 1
    op1, crn, crm, op2 = (w >> 16) & 7, (w >> 12) & 0xF, (w >> 8) & 0xF, (w >> 5) & 7
    key = f"S{2 + o0}_{op1}_C{crn}_C{crm}_{op2}"
    return SYSREG_NAMES.get(key, key)


@dataclass
class ScanResult:
    count: int = 0
    classes: Counter = field(default_factory=Counter)
    calls: List[Tuple[int, int]] = field(default_factory=list)       # BL pc -> target
    jumps: List[Tuple[int, int]] = field(default_factory=list)       # B pc -> target
    blr: List[int] = field(default_factory=list)                     # indirect calls
    br: List[Tuple[int, int]] = field(default_factory=list)          # indirect jumps (pc, reg)
    svc: List[Tuple[int, int]] = field(default_factory=list)         # pc, imm
    code_refs: List[Tuple[int, int]] = field(default_factory=list)   # ADRP+ADD/ADR pointing into text
    mrs: Counter = field(default_factory=Counter)
    msr: Counter = field(default_factory=Counter)
    sys_ops: Counter = field(default_factory=Counter)
    words: array = None  # type: ignore


def scan(code: bytes, base: int, text_end: int) -> ScanResult:
    words = array("I")
    words.frombytes(code[: len(code) & ~3])
    if sys.byteorder != "little":
        words.byteswap()

    r = ScanResult(count=len(words), words=words)
    cls = r.classes
    calls, jumps, blr, br, svc, refs = r.calls, r.jumps, r.blr, r.br, r.svc, r.code_refs
    page: Dict[int, int] = {}

    pc = base - 4
    for w in words:
        pc += 4
        top = w >> 26
        if top == 0x25:  # BL
            calls.append((pc, pc + (_sext(w & 0x3FFFFFF, 26) << 2)))
            continue
        if top == 0x05:  # B
            jumps.append((pc, pc + (_sext(w & 0x3FFFFFF, 26) << 2)))
            continue

        op0 = (w >> 25) & 0xF
        if op0 in (8, 9):  # data processing, immediate
            if (w & 0x9F000000) == 0x90000000:  # ADRP
                imm = _sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21) << 12
                page[w & 31] = (pc & ~0xFFF) + imm
                cls["adrp"] += 1
            elif (w & 0xFF800000) == 0x91000000:  # ADD Xd, Xn, #imm (64-bit)
                rn = (w >> 5) & 31
                if rn in page:
                    imm = (w >> 10) & 0xFFF
                    if (w >> 22) & 1:
                        imm <<= 12
                    t = page.pop(rn) + imm
                    if base <= t < text_end:
                        refs.append((pc, t))
                cls["dp_imm"] += 1
            elif (w & 0x9F000000) == 0x10000000:  # ADR
                t = pc + _sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21)
                if base <= t < text_end:
                    refs.append((pc, t))
                cls["adr"] += 1
            else:
                cls["dp_imm"] += 1
        elif op0 in (10, 11):  # branches, exception generation, system
            if (w & 0xFF000010) == 0x54000000 or (w & 0x7C000000) == 0x34000000:
                cls["branch_cond"] += 1
            elif (w & 0xFFFFFC1F) == 0xD61F0000:
                br.append((pc, (w >> 5) & 31))
                cls["br"] += 1
            elif (w & 0xFFFFFC1F) == 0xD63F0000:
                blr.append(pc)
                cls["blr"] += 1
            elif (w & 0xFFFFFC1F) == 0xD65F0000:
                cls["ret"] += 1
            elif (w & 0xFFE0001F) == 0xD4000001:
                svc.append((pc, (w >> 5) & 0xFFFF))
                cls["svc"] += 1
            elif (w & 0xFFE0001F) == 0xD4200000:
                cls["brk"] += 1
            elif w == 0xE7FFDEFE:  # trap word emitted by the toolchain (llvm.trap)
                cls["trap"] += 1
            elif (w & 0xFFF00000) == 0xD5300000:
                r.mrs[sysreg_name(w)] += 1
                cls["mrs"] += 1
            elif (w & 0xFFF00000) == 0xD5100000:
                r.msr[sysreg_name(w)] += 1
                cls["msr"] += 1
            elif (w & 0xFFF80000) == 0xD5080000:
                k = ((w >> 16) & 7, (w >> 12) & 0xF, (w >> 8) & 0xF, (w >> 5) & 7)
                r.sys_ops[SYS_OPS.get(k, "SYS %d,C%d,C%d,%d" % k)] += 1
                cls["sys"] += 1
            elif (w & 0xFFFFF0FF) in (0xD50330BF, 0xD503309F, 0xD50330DF):
                cls["barrier"] += 1
            elif (w & 0xFFFFF01F) == 0xD503201F:
                cls["hint_nop"] += 1
            else:
                cls["branch_other"] += 1
        elif (op0 & 0b0101) == 0b0100:  # loads and stores
            if (w & 0x3F000000) == 0x08000000:
                if not (w >> 23) & 1:
                    cls["ldst_exclusive"] += 1  # LDXR/STXR/LDAXR/STLXR (+ pairs)
                elif not (w >> 21) & 1:
                    cls["ldst_acq_rel"] += 1    # LDAR/STLR
                else:
                    cls["lse_cas"] += 1         # ARMv8.1 CAS (not expected on Switch)
            elif (w & 0x3B200C00) == 0x38200000:
                cls["lse_atomic"] += 1          # ARMv8.1 LDADD etc. (not expected)
            elif (w >> 26) & 1:
                cls["ldst_simd"] += 1
            else:
                cls["ldst"] += 1
        elif (op0 & 0b0111) == 0b0101:  # data processing, register
            if (w & 0x7FE0F000) == 0x1AC04000:
                cls["crc32"] += 1
            else:
                cls["dp_reg"] += 1
        elif (op0 & 0b0111) == 0b0111:  # SIMD and floating point
            if (w & 0xFFFFCC00) == 0x4E284800:
                cls["crypto_aes"] += 1
            elif (w & 0xFF208C00) == 0x5E000000 or (w & 0xFF3E0C00) == 0x5E280800:
                cls["crypto_sha"] += 1
            elif ((w >> 24) & 0x5F) == 0x1E:
                cls["fp_scalar"] += 1
            elif ((w >> 24) & 0x9F) == 0x0E:
                cls["simd_vector"] += 1
            elif ((w >> 24) & 0xDF) == 0x5E:
                cls["simd_scalar"] += 1
            else:
                cls["simd_other"] += 1
        else:
            cls["unallocated_or_data"] += 1
    cls["bl"] = len(calls)
    cls["b"] = len(jumps)
    return r


def find_plt_stubs(words: array, base: int) -> List[Tuple[int, int]]:
    """Find `ADRP x16; LDR x17,[x16,#o]; ADD x16,x16,#o; BR x17` stubs -> (stub_addr, got_slot)."""
    out = []
    for i in range(3, len(words)):
        if words[i] != 0xD61F0220:  # BR x17
            continue
        adrp, ldr, add = words[i - 3], words[i - 2], words[i - 1]
        if (adrp & 0x9F00001F) != 0x90000010 or (ldr & 0xFFC003FF) != 0xF9400211 or (add & 0xFFC003FF) != 0x91000210:
            continue
        pc = base + 4 * (i - 3)
        pg = (pc & ~0xFFF) + (_sext((((adrp >> 5) & 0x7FFFF) << 2) | ((adrp >> 29) & 3), 21) << 12)
        out.append((pc, pg + ((ldr >> 10) & 0xFFF) * 8))
    return out
