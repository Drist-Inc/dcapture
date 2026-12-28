"""Content-addressed K-hash computation and atomic proof certificate caching."""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import tempfile
from typing import Any, Iterable, Sequence


def file_sha256(path: str | pathlib.Path) -> str:
    """Return the hex SHA-256 digest of a file."""
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


def compute_sources_khash(
    root: str | pathlib.Path,
    rel_paths: Sequence[str],
    extra: Iterable[bytes] = (),
) -> str:
    """Compute a deterministic SHA-256 K-hash over a set of project source files."""
    base = pathlib.Path(root)
    h = hashlib.sha256()
    for rel in rel_paths:
        p = base / rel
        if p.is_file():
            h.update(f"{rel}:{file_sha256(p)}\n".encode("ascii", "replace"))
        else:
            h.update(f"{rel}:MISSING\n".encode("ascii", "replace"))
    for chunk in extra:
        h.update(b"\x00")
        h.update(chunk)
    return h.hexdigest()


def make_cache_key(namespace: str, *parts: str) -> str:
    """Build a deterministic SHA-256 cache key from string components."""
    h = hashlib.sha256()
    h.update(namespace.encode("utf-8"))
    for part in parts:
        h.update(b"\x1f")
        h.update(part.encode("utf-8"))
    return h.hexdigest()


def load_cache_entry(
    cache_dir: str | pathlib.Path | None,
    prefix: str,
    cache_key: str,
) -> dict[str, Any] | None:
    """Load a verified PASS certificate from cache_dir, or None on miss/corruption."""
    if not cache_dir:
        return None
    entry_path = pathlib.Path(cache_dir) / f"{prefix}_{cache_key[:32]}.json"
    if not entry_path.is_file():
        return None
    try:
        data = json.loads(entry_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict):
        return None
    if data.get("cache_key") != cache_key or data.get("status") != "PASS":
        return None
    return data


def save_cache_entry(
    cache_dir: str | pathlib.Path | None,
    prefix: str,
    cache_key: str,
    payload: dict[str, Any],
) -> pathlib.Path | None:
    """Atomically write a PASS proof certificate JSON file."""
    if not cache_dir:
        return None
    cdir = pathlib.Path(cache_dir)
    cdir.mkdir(parents=True, exist_ok=True)
    entry_path = cdir / f"{prefix}_{cache_key[:32]}.json"
    data = dict(payload)
    data["cache_key"] = cache_key
    data["status"] = "PASS"

    fd, tmp_name = tempfile.mkstemp(dir=str(cdir), prefix=f".tmp_{prefix}_")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(data, f, sort_keys=True, indent=2)
            f.write("\n")
        os.replace(tmp_name, entry_path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise
    return entry_path


class ProofCache:
    """Convenience wrapper around atomic K-hash proof certificates."""

    def __init__(self, cache_dir: str | pathlib.Path | None, prefix: str) -> None:
        self.cache_dir = str(cache_dir) if cache_dir else ""
        self.prefix = prefix

    @property
    def enabled(self) -> bool:
        return bool(self.cache_dir)

    def load(self, cache_key: str) -> dict[str, Any] | None:
        return load_cache_entry(self.cache_dir, self.prefix, cache_key)

    def save(self, cache_key: str, payload: dict[str, Any]) -> pathlib.Path | None:
        return save_cache_entry(self.cache_dir, self.prefix, cache_key, payload)
