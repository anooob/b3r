"""PFS0 (PartitionFS) reader: the container format of .nsp files and of ExeFS."""
from __future__ import annotations

import hashlib
import os
import struct
from dataclasses import dataclass
from typing import Callable, List, Optional

CHUNK = 8 * 1024 * 1024


@dataclass
class Pfs0Entry:
    name: str
    offset: int  # absolute offset inside the container file
    size: int


def read_pfs0(path: str) -> List[Pfs0Entry]:
    file_size = os.path.getsize(path)
    with open(path, "rb") as f:
        hdr = f.read(0x10)
        if len(hdr) < 0x10 or hdr[:4] != b"PFS0":
            raise ValueError(f"{path}: not a PFS0/NSP file")
        count, strtab_size = struct.unpack_from("<II", hdr, 4)
        if count > 0x10000 or strtab_size > 0x100000:
            raise ValueError(f"{path}: implausible PFS0 header ({count} files)")
        table = f.read(0x18 * count)
        strtab = f.read(strtab_size)
    if len(table) != 0x18 * count or len(strtab) != strtab_size:
        raise ValueError(f"{path}: truncated PFS0 header")

    data_start = 0x10 + 0x18 * count + strtab_size
    entries = []
    for i in range(count):
        off, size, name_off, _ = struct.unpack_from("<QQII", table, 0x18 * i)
        end = strtab.find(b"\0", name_off)
        if end < 0:
            end = len(strtab)
        name = strtab[name_off:end].decode("utf-8", "replace")
        e = Pfs0Entry(name, data_start + off, size)
        if e.offset + e.size > file_size:
            raise ValueError(f"{path}: entry {name} extends past end of file")
        entries.append(e)
    return entries


def read_entry(path: str, entry: Pfs0Entry, limit: int = 16 * 1024 * 1024) -> bytes:
    """Read a small entry fully into memory."""
    if entry.size > limit:
        raise ValueError(f"{entry.name} is too large to read into memory ({entry.size} bytes)")
    with open(path, "rb") as f:
        f.seek(entry.offset)
        return f.read(entry.size)


def stream_entry(
    path: str,
    entry: Pfs0Entry,
    dest: Optional[str] = None,
    progress: Optional[Callable[[int, int], None]] = None,
) -> str:
    """Hash an entry with SHA-256, optionally copying it to `dest` at the same time.

    Returns the hex digest. If a copy was requested and the caller rejects the
    hash, the caller is responsible for deleting `dest`.
    """
    h = hashlib.sha256()
    done = 0
    out = open(dest, "wb") if dest else None
    try:
        with open(path, "rb") as f:
            f.seek(entry.offset)
            remaining = entry.size
            while remaining:
                buf = f.read(min(CHUNK, remaining))
                if not buf:
                    raise IOError(f"unexpected end of file while reading {entry.name}")
                h.update(buf)
                if out:
                    out.write(buf)
                remaining -= len(buf)
                done += len(buf)
                if progress:
                    progress(done, entry.size)
    finally:
        if out:
            out.close()
    return h.hexdigest()


def hash_file(path: str, progress: Optional[Callable[[int, int], None]] = None) -> str:
    size = os.path.getsize(path)
    return stream_entry(path, Pfs0Entry(os.path.basename(path), 0, size), None, progress)
