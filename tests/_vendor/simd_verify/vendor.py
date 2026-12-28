"""Zero-dependency vendoring and drift-check engine for simd-verify.

Copies the canonical `simd_verify` package into a target repository (e.g. `tests/_vendor/simd_verify`)
together with a SHA-256 `VENDOR_MANIFEST.json`, so public repositories remain 100% standalone
without requiring an external pip install while staying byte-for-byte synchronized.
"""

from __future__ import annotations

import hashlib
import json
import pathlib
import shutil
from typing import Sequence

from . import __version__

VENDOR_MODULES: tuple[str, ...] = (
    "__init__.py",
    "__main__.py",
    "cache.py",
    "isa.py",
    "smt.py",
    "vendor.py",
    "cli.py",
)

MANIFEST_NAME = "VENDOR_MANIFEST.json"


def _pkg_dir() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parent


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def vendor_to(dest_dir: str | pathlib.Path, *, modules: Sequence[str] = VENDOR_MODULES) -> dict[str, str]:
    """Copy canonical simd_verify modules into `dest_dir` and write VENDOR_MANIFEST.json."""
    src_dir = _pkg_dir()
    dest = pathlib.Path(dest_dir)
    dest.mkdir(parents=True, exist_ok=True)

    # Clean stale .py files that are not part of the canonical module set.
    allowed = set(modules) | {MANIFEST_NAME}
    for existing in list(dest.iterdir()):
        if existing.name == "__pycache__":
            shutil.rmtree(existing, ignore_errors=True)
        elif existing.is_file() and existing.name not in allowed:
            existing.unlink()

    digests: dict[str, str] = {}
    for mod in modules:
        src_file = src_dir / mod
        data = src_file.read_bytes()
        (dest / mod).write_bytes(data)
        digests[mod] = _sha256_bytes(data)

    manifest = {
        "package": "simd-verify",
        "version": __version__,
        "files": digests,
    }
    (dest / MANIFEST_NAME).write_text(
        json.dumps(manifest, sort_keys=True, indent=2) + "\n",
        encoding="utf-8",
    )
    return digests


def check_vendored(dest_dir: str | pathlib.Path, *, modules: Sequence[str] = VENDOR_MODULES) -> list[str]:
    """Verify that `dest_dir` matches the canonical simd_verify source byte-for-byte."""
    src_dir = _pkg_dir()
    dest = pathlib.Path(dest_dir)
    errors: list[str] = []

    if not dest.is_dir():
        return [f"vendored directory does not exist: {dest}"]

    manifest_path = dest / MANIFEST_NAME
    if not manifest_path.is_file():
        errors.append(f"missing {MANIFEST_NAME} in {dest}")
    else:
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            errors.append(f"invalid {MANIFEST_NAME} in {dest}: {exc}")
            manifest = {}
        if manifest.get("version") != __version__:
            errors.append(
                f"version drift in {dest}: vendored={manifest.get('version')!r}, canonical={__version__!r}"
            )

    for mod in modules:
        src_file = src_dir / mod
        dst_file = dest / mod
        if not dst_file.is_file():
            errors.append(f"missing vendored file: {dst_file}")
            continue
        if _sha256_bytes(src_file.read_bytes()) != _sha256_bytes(dst_file.read_bytes()):
            errors.append(f"drift detected in vendored file: {dst_file}")

    return errors
