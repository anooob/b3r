"""NSO executable parsing.

Turns an NSO (main, rtld, sdk, subsdk*) into:
  <name>.image.bin  flat memory image at base 0 (text | rodata | data | zeroed bss),
                    unrelocated, exactly as the loader would map it before relocation
  <name>.json       segments, build id, MOD0 / dynamic info, relocation counts
  <name>.symbols.tsv  dynamic symbol table (imports and exports between modules)

These are the inputs the Phase 2 analysis and Phase 3 recompiler work from.
"""
from __future__ import annotations

import hashlib
import json
import os
import struct
from typing import Dict, List

from .lz4 import decompress_block

PAGE = 0x1000

DT_NAMES = {
    0: "NULL", 1: "NEEDED", 2: "PLTRELSZ", 3: "PLTGOT", 4: "HASH", 5: "STRTAB",
    6: "SYMTAB", 7: "RELA", 8: "RELASZ", 9: "RELAENT", 10: "STRSZ", 11: "SYMENT",
    12: "INIT", 13: "FINI", 14: "SONAME", 20: "PLTREL", 23: "JMPREL", 24: "BIND_NOW",
    25: "INIT_ARRAY", 26: "FINI_ARRAY", 27: "INIT_ARRAYSZ", 28: "FINI_ARRAYSZ",
    30: "FLAGS", 0x6FFFFEF5: "GNU_HASH", 0x6FFFFFF9: "RELACOUNT", 0x6FFFFFFB: "FLAGS_1",
}
SYM_TYPES = {0: "NOTYPE", 1: "OBJECT", 2: "FUNC", 3: "SECTION", 4: "FILE", 6: "TLS"}
SYM_BINDS = {0: "LOCAL", 1: "GLOBAL", 2: "WEAK"}


def _align(x: int, a: int = PAGE) -> int:
    return (x + a - 1) & ~(a - 1)


def _cstr(buf: bytes, off: int) -> str:
    end = buf.find(b"\0", off)
    if end < 0:
        end = len(buf)
    return buf[off:end].decode("utf-8", "replace")


def is_nso(path: str) -> bool:
    with open(path, "rb") as f:
        return f.read(4) == b"NSO0"


def parse_nso(data: bytes) -> dict:
    if data[:4] != b"NSO0":
        raise ValueError("not an NSO file")
    version, _, flags = struct.unpack_from("<III", data, 4)

    segments = []
    layout = (("text", 0x10, 0x60), ("rodata", 0x20, 0x64), ("data", 0x30, 0x68))
    for idx, (name, hdr_off, csize_off) in enumerate(layout):
        file_off, mem_off, size = struct.unpack_from("<III", data, hdr_off)
        (csize,) = struct.unpack_from("<I", data, csize_off)
        compressed = bool(flags & (1 << idx))
        check_hash = bool(flags & (8 << idx))
        stored = csize if compressed else size
        raw = data[file_off : file_off + stored]
        if len(raw) != stored:
            raise ValueError(f"{name}: segment extends past end of file")
        content = decompress_block(raw, size) if compressed else raw
        expected = data[0xA0 + 0x20 * idx : 0xC0 + 0x20 * idx]
        actual = hashlib.sha256(content).digest()
        segments.append({
            "name": name,
            "mem_offset": mem_off,
            "size": size,
            "compressed": compressed,
            "hash_checked": check_hash,
            "hash_ok": (actual == expected) if check_hash else None,
            "sha256": actual.hex(),
            "_content": content,
        })

    (bss_size,) = struct.unpack_from("<I", data, 0x3C)
    build_id = data[0x40:0x60]
    api_info, dynstr, dynsym = (struct.unpack_from("<II", data, o) for o in (0x88, 0x90, 0x98))

    data_seg = segments[2]
    bss_start = data_seg["mem_offset"] + data_seg["size"]
    image_size = _align(bss_start + bss_size)
    image = bytearray(image_size)
    for s in segments:
        if s["mem_offset"] + s["size"] > image_size:
            raise ValueError(f"{s['name']}: segment overlaps or exceeds image")
        image[s["mem_offset"] : s["mem_offset"] + s["size"]] = s["_content"]
    for s in segments:
        del s["_content"]

    info = {
        "format_version": version,
        "flags": flags,
        "build_id": build_id.hex().upper(),
        "image_size": image_size,
        "segments": segments,
        "bss": {"mem_offset": bss_start, "size": bss_size},
        "rodata_relative": {
            "api_info": {"offset": api_info[0], "size": api_info[1]},
            "dynstr": {"offset": dynstr[0], "size": dynstr[1]},
            "dynsym": {"offset": dynsym[0], "size": dynsym[1]},
        },
    }
    info.update(_parse_mod0(bytes(image)))
    return {"info": info, "image": bytes(image)}


def _parse_mod0(image: bytes) -> dict:
    (mod0_off,) = struct.unpack_from("<I", image, 4)
    if mod0_off + 0x1C > len(image) or image[mod0_off : mod0_off + 4] != b"MOD0":
        return {"mod0": None}
    rel = struct.unpack_from("<6i", image, mod0_off + 4)
    keys = ("dynamic", "bss_start", "bss_end", "eh_frame_hdr_start", "eh_frame_hdr_end", "module_object")
    mod0 = {"offset": mod0_off}
    mod0.update({k: mod0_off + v for k, v in zip(keys, rel)})

    dynamic: Dict[str, List[int]] = {}
    pos = mod0["dynamic"]
    while 0 <= pos and pos + 16 <= len(image):
        tag, val = struct.unpack_from("<qQ", image, pos)
        if tag == 0:
            break
        dynamic.setdefault(DT_NAMES.get(tag, f"0x{tag:X}"), []).append(val)
        pos += 16

    def first(name: str) -> int:
        return dynamic.get(name, [0])[0]

    return {
        "mod0": mod0,
        "dynamic": {k: [f"0x{v:X}" for v in vs] for k, vs in dynamic.items()},
        "relocations": {
            "rela_count": first("RELASZ") // 24,
            "relative_count": first("RELACOUNT"),
            "plt_count": first("PLTRELSZ") // 24,
        },
    }


def read_symbols(info: dict, image: bytes) -> List[dict]:
    ro = info["segments"][1]["mem_offset"]
    r = info["rodata_relative"]
    sym_off, sym_size = ro + r["dynsym"]["offset"], r["dynsym"]["size"]
    str_off, str_size = ro + r["dynstr"]["offset"], r["dynstr"]["size"]
    strtab = image[str_off : str_off + str_size]
    syms = []
    for i in range(sym_size // 24):
        name_off, st_info, _other, shndx, value, size = struct.unpack_from("<IBBHQQ", image, sym_off + 24 * i)
        name = _cstr(strtab, name_off)
        if not name:
            continue
        syms.append({
            "name": name,
            "value": value,
            "size": size,
            "type": SYM_TYPES.get(st_info & 0xF, str(st_info & 0xF)),
            "bind": SYM_BINDS.get(st_info >> 4, str(st_info >> 4)),
            "defined": shndx != 0,
        })
    return syms


def dump_nso(path: str, out_dir: str) -> dict:
    name = os.path.basename(path)
    with open(path, "rb") as f:
        data = f.read()
    parsed = parse_nso(data)
    info, image = parsed["info"], parsed["image"]
    info["file_sha256"] = hashlib.sha256(data).hexdigest()

    syms = read_symbols(info, image)
    info["symbols"] = {
        "exported": sum(1 for s in syms if s["defined"]),
        "imported": sum(1 for s in syms if not s["defined"]),
    }

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, f"{name}.image.bin"), "wb") as f:
        f.write(image)
    with open(os.path.join(out_dir, f"{name}.json"), "w", encoding="utf-8", newline="\n") as f:
        json.dump(info, f, indent=2)
        f.write("\n")
    with open(os.path.join(out_dir, f"{name}.symbols.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("value\tsize\ttype\tbind\tdefined\tname\n")
        for s in sorted(syms, key=lambda s: (not s["defined"], s["value"], s["name"])):
            f.write(f"0x{s['value']:X}\t{s['size']}\t{s['type']}\t{s['bind']}\t{int(s['defined'])}\t{s['name']}\n")
    return info
