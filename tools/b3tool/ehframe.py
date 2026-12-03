"""Function boundaries from .eh_frame_hdr / .eh_frame (C++ unwind tables).

Every function the compiler emitted unwind info for has an FDE giving its exact
[start, start + range). For a stripped C++ binary this is the most reliable
source of function boundaries available.
"""
from __future__ import annotations

import struct
from typing import Dict, List, Tuple

DW_EH_PE_omit = 0xFF


def _uleb(buf: bytes, pos: int) -> Tuple[int, int]:
    result = shift = 0
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return result, pos


def _sleb(buf: bytes, pos: int) -> Tuple[int, int]:
    result = shift = 0
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            if b & 0x40:
                result -= 1 << shift
            return result, pos


_FIXED = {0x00: "<Q", 0x02: "<H", 0x03: "<I", 0x04: "<Q", 0x0A: "<h", 0x0B: "<i", 0x0C: "<q"}


def read_encoded(buf: bytes, pos: int, enc: int, datarel_base: int = 0, apply: bool = True) -> Tuple[int, int]:
    """Read a DW_EH_PE-encoded value. The indirect bit (0x80) is ignored."""
    start = pos
    fmt, app = enc & 0x0F, enc & 0x70
    if fmt == 0x01:
        v, pos = _uleb(buf, pos)
    elif fmt == 0x09:
        v, pos = _sleb(buf, pos)
    elif fmt in _FIXED:
        f = _FIXED[fmt]
        (v,) = struct.unpack_from(f, buf, pos)
        pos += struct.calcsize(f)
    else:
        raise ValueError(f"unsupported pointer encoding 0x{enc:02X}")
    if apply:
        if app == 0x10:  # pcrel
            v += start
        elif app == 0x30:  # datarel
            v += datarel_base
        elif app != 0:
            raise ValueError(f"unsupported pointer application 0x{app:02X}")
    return v & 0xFFFFFFFFFFFFFFFF, pos


def _parse_cie(buf: bytes, addr: int) -> int:
    """Return the FDE pointer encoding declared by the CIE at `addr`."""
    (length,) = struct.unpack_from("<I", buf, addr)
    pos = addr + 4
    if length == 0xFFFFFFFF:
        pos += 8
    pos += 4  # CIE id
    version = buf[pos]
    pos += 1
    end = buf.index(b"\0", pos)
    aug = buf[pos:end].decode("ascii", "replace")
    pos = end + 1
    if "eh" in aug:
        pos += 8
    _, pos = _uleb(buf, pos)  # code alignment
    _, pos = _sleb(buf, pos)  # data alignment
    if version == 1:
        pos += 1
    else:
        _, pos = _uleb(buf, pos)
    enc = 0x00  # absptr
    if aug.startswith("z"):
        _, pos = _uleb(buf, pos)
        for ch in aug[1:]:
            if ch == "R":
                enc = buf[pos]
                pos += 1
            elif ch == "L":
                pos += 1
            elif ch == "P":
                penc = buf[pos]
                pos += 1
                _, pos = read_encoded(buf, pos, penc & 0x7F)
            elif ch in "SB":
                continue
            else:
                break
    return enc


def _parse_fde(buf: bytes, addr: int, cies: Dict[int, int]) -> Tuple[int, int]:
    (length,) = struct.unpack_from("<I", buf, addr)
    pos = addr + 4
    if length == 0xFFFFFFFF:
        pos += 8
    cie_ptr_pos = pos
    (cie_off,) = struct.unpack_from("<I", buf, pos)
    pos += 4
    cie_addr = cie_ptr_pos - cie_off
    if cie_addr not in cies:
        cies[cie_addr] = _parse_cie(buf, cie_addr)
    enc = cies[cie_addr]
    begin, pos = read_encoded(buf, pos, enc)
    rng, pos = read_encoded(buf, pos, enc & 0x0F, apply=False)
    return begin, rng


def functions_from_eh_frame_hdr(image: bytes, hdr_start: int) -> List[Tuple[int, int]]:
    """Return sorted (start, end) for every FDE listed in .eh_frame_hdr."""
    version, ptr_enc, cnt_enc, tbl_enc = image[hdr_start : hdr_start + 4]
    if version != 1:
        raise ValueError(f"unexpected .eh_frame_hdr version {version}")
    pos = hdr_start + 4
    _, pos = read_encoded(image, pos, ptr_enc, hdr_start)
    if cnt_enc == DW_EH_PE_omit or tbl_enc == DW_EH_PE_omit:
        raise ValueError(".eh_frame_hdr has no search table")
    count, pos = read_encoded(image, pos, cnt_enc, hdr_start)

    cies: Dict[int, int] = {}
    out = []
    for _ in range(count):
        loc, pos = read_encoded(image, pos, tbl_enc, hdr_start)
        fde, pos = read_encoded(image, pos, tbl_enc, hdr_start)
        begin, rng = _parse_fde(image, fde, cies)
        if begin != loc:
            raise ValueError(f"FDE at 0x{fde:X} disagrees with search table (0x{begin:X} vs 0x{loc:X})")
        out.append((begin, begin + rng))
    out.sort()
    return out
