"""LZ4 block decompression (NSO segments are raw LZ4 blocks, no frame header).

Uses the `lz4` package when installed; otherwise a pure-Python fallback
(slower, roughly tens of seconds for a large `main`, but needs no dependency).
"""
from __future__ import annotations


def decompress_block(src: bytes, out_size: int) -> bytes:
    try:
        import lz4.block  # type: ignore

        return lz4.block.decompress(src, uncompressed_size=out_size)
    except ImportError:
        pass
    try:
        out = _decompress_py(src)
    except IndexError:
        raise ValueError("LZ4: truncated input") from None
    if len(out) != out_size:
        raise ValueError(f"LZ4: expected {out_size} bytes, got {len(out)}")
    return out


def _decompress_py(src: bytes) -> bytes:
    dst = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1

        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        if lit:
            dst += src[i : i + lit]
            i += lit
        if i >= n:  # the last sequence carries literals only
            break

        off = src[i] | (src[i + 1] << 8)
        i += 2
        if off == 0:
            raise ValueError("LZ4: zero match offset")

        ml = token & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4

        start = len(dst) - off
        if start < 0:
            raise ValueError("LZ4: match offset before start of output")
        if off >= ml:
            dst += dst[start : start + ml]
        else:  # overlapping copy: repeat the last `off` bytes
            pattern = bytes(dst[start:])
            reps, rem = divmod(ml, off)
            dst += pattern * reps + pattern[:rem]
    return bytes(dst)
