"""Load an analysed NSO (image.bin + json from Phase 1) with its dynamic symbols and relocations.

All addresses are offsets from the module's load base (the image is mapped at 0).
"""
from __future__ import annotations

import json
import os
import struct
from dataclasses import dataclass
from typing import Dict, List, Tuple

R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025
R_AARCH64_JUMP_SLOT = 1026
R_AARCH64_RELATIVE = 1027

STT_FUNC = 2


@dataclass
class Sym:
    index: int
    name: str
    value: int
    size: int
    type: int
    bind: int
    shndx: int

    @property
    def defined(self) -> bool:
        return self.shndx != 0


@dataclass
class Reloc:
    offset: int
    type: int
    sym: int
    addend: int


class Module:
    def __init__(self, analysis_dir: str, name: str):
        self.name = name
        with open(os.path.join(analysis_dir, f"{name}.json"), "r", encoding="utf-8") as f:
            self.info = json.load(f)
        with open(os.path.join(analysis_dir, f"{name}.image.bin"), "rb") as f:
            self.image = f.read()

        segs = {s["name"]: s for s in self.info["segments"]}
        self.segments: Dict[str, Tuple[int, int]] = {
            n: (s["mem_offset"], s["mem_offset"] + s["size"]) for n, s in segs.items()
        }
        self.text = self.segments["text"]
        self.dynamic: Dict[str, List[int]] = {
            k: [int(v, 16) for v in vs] for k, vs in (self.info.get("dynamic") or {}).items()
        }
        self.symbols = self._read_symtab()
        self.relocs = self._read_relocs("RELA", "RELASZ") + self._read_relocs("JMPREL", "PLTRELSZ")

    def dyn(self, key: str, default: int = 0) -> int:
        return self.dynamic.get(key, [default])[0]

    def in_text(self, addr: int) -> bool:
        return self.text[0] <= addr < self.text[1]

    def segment_of(self, addr: int) -> str:
        for n, (a, b) in self.segments.items():
            if a <= addr < b:
                return n
        return "bss" if addr < len(self.image) else "outside"

    def _read_symtab(self) -> List[Sym]:
        ro = self.segments["rodata"][0]
        r = self.info["rodata_relative"]
        sym_off, count = ro + r["dynsym"]["offset"], r["dynsym"]["size"] // 24
        str_off = ro + r["dynstr"]["offset"]
        strtab = self.image[str_off : str_off + r["dynstr"]["size"]]
        out = []
        for i in range(count):
            name_off, st_info, _other, shndx, value, size = struct.unpack_from("<IBBHQQ", self.image, sym_off + 24 * i)
            end = strtab.find(b"\0", name_off)
            name = strtab[name_off : end if end >= 0 else len(strtab)].decode("utf-8", "replace")
            out.append(Sym(i, name, value, size, st_info & 0xF, st_info >> 4, shndx))
        return out

    def _read_relocs(self, off_key: str, size_key: str) -> List[Reloc]:
        off, size = self.dyn(off_key), self.dyn(size_key)
        if not off or not size:
            return []
        out = []
        for i in range(size // 24):
            r_offset, r_info, addend = struct.unpack_from("<QQq", self.image, off + 24 * i)
            out.append(Reloc(r_offset, r_info & 0xFFFFFFFF, r_info >> 32, addend))
        return out
