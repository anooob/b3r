"""Pre-flight checks on the user's own key file. Key values are never printed or copied."""
from __future__ import annotations

import os
from typing import List, Set


def default_keys_path() -> str:
    return os.path.join(os.path.expanduser("~"), ".switch", "prod.keys")


def key_names(path: str) -> Set[str]:
    names = set()
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith(("#", ";")) or "=" not in line:
                continue
            name, value = line.split("=", 1)
            if value.strip():
                names.add(name.strip().lower())
    return names


def missing_keys(path: str, key_generation: int) -> List[str]:
    """Key names needed to decrypt a standard-crypto NCA of this key generation."""
    names = key_names(path)
    gen = f"{max(key_generation - 1, 0):02x}"  # keygen 11 -> master key index 0a
    missing = []
    if "header_key" not in names:
        missing.append("header_key")
    if f"key_area_key_application_{gen}" not in names and f"master_key_{gen}" not in names:
        missing.append(f"master_key_{gen} (or key_area_key_application_{gen})")
    return missing
