"""Known-build manifests (hashes only, no game data) stored in ../../manifests."""
from __future__ import annotations

import json
import os
import xml.etree.ElementTree as ET
from typing import List, Optional

from .pfs0 import Pfs0Entry

MANIFEST_DIR = os.path.normpath(os.path.join(os.path.dirname(__file__), "..", "..", "manifests"))


def load_manifests() -> List[dict]:
    out = []
    if not os.path.isdir(MANIFEST_DIR):
        return out
    for name in sorted(os.listdir(MANIFEST_DIR)):
        if name.endswith(".json"):
            p = os.path.join(MANIFEST_DIR, name)
            with open(p, "r", encoding="utf-8") as f:
                m = json.load(f)
            m["_path"] = p
            out.append(m)
    return out


def save_manifest(m: dict) -> None:
    data = {k: v for k, v in m.items() if not k.startswith("_")}
    with open(m["_path"], "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, indent=2)
        f.write("\n")


def nca_id(entry_name: str) -> Optional[str]:
    """'abcd...ef.nca' / 'abcd...ef.cnmt.nca' -> 'abcd...ef'."""
    base = entry_name.lower()
    for suffix in (".cnmt.nca", ".nca", ".ncz"):
        if base.endswith(suffix):
            return base[: -len(suffix)]
    return None


def match_manifest(entries: List[Pfs0Entry]) -> Optional[dict]:
    """Return the manifest whose Program NCA is present (by content id and size)."""
    present = {nca_id(e.name): e for e in entries if nca_id(e.name)}
    for m in load_manifests():
        for c in m["contents"]:
            if c["type"] == "Program":
                e = present.get(c["id"])
                if e is not None and e.size == c["size"]:
                    return m
    return None


def find_content(m: dict, entries: List[Pfs0Entry], ctype: str):
    """Return (manifest content record, matching PFS0 entry) for a content type."""
    for c in m["contents"]:
        if c["type"] == ctype:
            for e in entries:
                if nca_id(e.name) == c["id"]:
                    return c, e
            return c, None
    return None, None


def parse_cnmt_xml(data: bytes) -> dict:
    """Parse the optional plaintext .cnmt.xml that some NSP tools include."""
    root = ET.fromstring(data)

    def text(node, tag):
        n = node.find(tag)
        return n.text if n is not None else None

    return {
        "type": text(root, "Type"),
        "id": text(root, "Id"),
        "version": text(root, "Version"),
        "key_generation_min": text(root, "KeyGenerationMin"),
        "contents": [
            {
                "type": text(c, "Type"),
                "id": text(c, "Id"),
                "size": int(text(c, "Size") or 0),
                "sha256": text(c, "Hash"),
                "key_generation": text(c, "KeyGeneration"),
            }
            for c in root.findall("Content")
        ],
    }
