#!/usr/bin/env python3
"""Layer 3: Binary ISA purity, strict EVEX AVX-512BW/DQ decoding, and K-hash checker for dcapture BGRA.

Thin project adapter over the unified `simd_verify` package (auto-falls back to
`tests/_vendor/simd-verify/src/simd_verify`).
"""

from __future__ import annotations

import argparse
import os
import pathlib
import sys

TESTS_DIR = pathlib.Path(__file__).resolve().parent
VENDOR_DIR = TESTS_DIR / "_vendor" / "simd-verify" / "src"
if str(VENDOR_DIR) not in sys.path:
    sys.path.append(str(VENDOR_DIR))

from simd_verify.cache import file_sha256  # noqa: E402
from simd_verify.isa import PolicyError, audit_archive, load_policy_toml  # noqa: E402

POLICY_PATH = TESTS_DIR / "verify.toml"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("objdump")
    parser.add_argument("archive")
    parser.add_argument("--cache-dir", default="")
    args = parser.parse_args()

    cache_dir = args.cache_dir or os.environ.get("DCAPTURE_PROOF_CACHE", "")
    try:
        policy = load_policy_toml(POLICY_PATH)
        res = audit_archive(
            args.archive,
            policy=policy,
            objdump=args.objdump,
            arch="auto",
            cache_dir=cache_dir,
            cache_prefix="dcapture_bgra_isa",
            extra_cache_parts=(file_sha256(POLICY_PATH),),
        )
    except (OSError, ValueError, PolicyError) as exc:
        raise SystemExit(f"BGRA ISA PURITY FAILURE: {exc}") from exc

    if res.cache_hit:
        print(f"[CACHE HIT] K-hash={res.khash[:16]} (dcapture bgra_isa)")
        return

    if not res.ok:
        raise SystemExit("BGRA ISA PURITY FAILURE:\n  - " + "\n  - ".join(res.errors))

    if res.arch == "aarch64":
        print(f"BGRA ARM64 instruction checks passed (K-hash={res.khash[:16]})")
    else:
        print(f"BGRA 4-TU strict EVEX BW/DQ instruction checks passed (K-hash={res.khash[:16]})")


if __name__ == "__main__":
    main()
