"""Convert a statically linked AArch64 ELF into the recompiler's input format:
flat image (from PT_LOAD segments), functions.tsv (from FUNC symbols) and a
symbols.h with the guest address of every function and object symbol.
Used by the recompiler's differential tests.
"""
from __future__ import annotations

import re
import struct
from typing import Tuple


def convert(elf_path: str, image_out: str, tsv_out: str, header_out: str) -> Tuple[int, int]:
    with open(elf_path, "rb") as f:
        elf = f.read()
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 1:
        raise ValueError("expected a little-endian ELF64 file")
    phoff, shoff = struct.unpack_from("<QQ", elf, 0x20)
    phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHH", elf, 0x36)

    loads = []
    for i in range(phnum):
        p_type, _flags, off, vaddr, _paddr, filesz, memsz = struct.unpack_from("<IIQQQQQ", elf, phoff + i * phentsize)
        if p_type == 1 and memsz:
            loads.append((off, vaddr, filesz, memsz))
    base = min(v for _, v, _, _ in loads) & ~0xFFF
    end = max(v + m for _, v, _, m in loads)
    image = bytearray(end - base)
    for off, vaddr, filesz, _ in loads:
        image[vaddr - base : vaddr - base + filesz] = elf[off : off + filesz]

    funcs, syms = [], {}
    for i in range(shnum):
        sh = struct.unpack_from("<IIQQQQIIQQ", elf, shoff + i * shentsize)
        if sh[1] != 2:  # SHT_SYMTAB
            continue
        off, size, link, entsize = sh[4], sh[5], sh[6], sh[9]
        stroff = struct.unpack_from("<IIQQQQIIQQ", elf, shoff + link * shentsize)[4]
        for k in range(size // entsize):
            name_off, info, _other, shndx, value, ssize = struct.unpack_from("<IBBHQQ", elf, off + k * entsize)
            end_name = elf.index(b"\0", stroff + name_off)
            name = elf[stroff + name_off : end_name].decode()
            typ = info & 0xF
            if not name or shndx == 0:
                continue
            if typ == 2 and ssize:
                funcs.append((value - base, value - base + ssize, name))
            if typ in (1, 2) and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                syms[name] = value

    funcs.sort()
    with open(image_out, "wb") as f:
        f.write(image)
    with open(tsv_out, "w", newline="\n") as f:
        f.write("start\tend\tname\n")
        for a, b, n in funcs:
            f.write(f"0x{a:X}\t0x{b:X}\t{n}\n")
    with open(header_out, "w", newline="\n") as f:
        f.write("#pragma once\n")
        f.write(f"#define B3_IMAGE_BASE 0x{base:X}ull\n")
        for n, v in sorted(syms.items()):
            f.write(f"#define SYM_{n} 0x{v:X}ull\n")
    return base, len(funcs)
