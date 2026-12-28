"""Command-line interface for simd-verify."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Sequence

from . import __version__
from .isa import (
    PolicyError,
    audit_archive,
    compute_archive_khash,
    load_policy_toml,
    run_decoder_self_test,
)
from .smt import bitwuzla_available
from .vendor import check_vendored, vendor_to


def _cmd_self_test(_args: argparse.Namespace) -> int:
    errors = run_decoder_self_test()
    if errors:
        for err in errors:
            sys.stderr.write(f"[FAIL] {err}\n")
        return 1
    print(f"[PASS] simd-verify v{__version__}: raw-byte x86_64/AArch64 decoder self-test passed.")
    return 0


def _cmd_info(_args: argparse.Namespace) -> int:
    try:
        import z3

        z3_ver = z3.get_version_string()
    except ImportError:
        z3_ver = None
    payload = {
        "version": __version__,
        "python": sys.version.split()[0],
        "z3": z3_ver,
        "bitwuzla": bitwuzla_available(),
    }
    print(json.dumps(payload, indent=2, sort_keys=True))
    return 0


def _cmd_khash(args: argparse.Namespace) -> int:
    try:
        khash, sigs = compute_archive_khash(args.objdump, args.archive, arch=args.arch)
    except PolicyError as exc:
        sys.stderr.write(f"[FAIL] {exc}\n")
        return 1
    if args.json:
        print(json.dumps({"khash": khash, "objects": sigs}, indent=2, sort_keys=True))
    else:
        print(khash)
        for obj, sig in sorted(sigs.items()):
            print(f"  {sig[:16]}  {obj}")
    return 0


def _cmd_isa(args: argparse.Namespace) -> int:
    try:
        policy = load_policy_toml(args.policy)
        res = audit_archive(
            args.archive,
            policy=policy,
            objdump=args.objdump,
            arch=args.arch,
            active_flags=args.flag,
            cache_dir=args.cache_dir,
            cache_prefix=args.cache_prefix,
        )
    except (OSError, ValueError, PolicyError) as exc:
        sys.stderr.write(f"[FAIL] {exc}\n")
        return 1

    if res.cache_hit:
        print(f"[CACHE HIT] simd-verify isa (arch={res.arch}, K-hash={res.khash[:16]})")
        return 0

    if args.verbose:
        for name, obj in sorted(res.objects.items()):
            summary = " ".join(f"{k}={v}" for k, v in sorted(obj.counts.items()) if v)
            print(f"  {name:<30} total={obj.total:>5}  khash={obj.khash[:12]}  {summary}")

    if not res.ok:
        sys.stderr.write(f"[FAIL] ISA purity audit failed for {args.archive}:\n")
        for err in res.errors:
            sys.stderr.write(f"  - {err}\n")
        return 1

    print(
        f"[PASS] simd-verify isa ({len(res.objects)} objects, arch={res.arch}, K-hash={res.khash[:16]})"
    )
    return 0


def _cmd_vendor(args: argparse.Namespace) -> int:
    if args.check:
        all_errors: list[str] = []
        for dest in args.dest:
            errs = check_vendored(dest)
            if errs:
                all_errors.extend(errs)
            else:
                print(f"[PASS] vendored copy up to date: {dest}")
        if all_errors:
            for err in all_errors:
                sys.stderr.write(f"[FAIL] {err}\n")
            return 1
        return 0

    for dest in args.dest:
        digests = vendor_to(dest)
        print(f"[OK] vendored simd-verify v{__version__} ({len(digests)} files) -> {dest}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="simd-verify",
        description="Unified binary ISA purity, K-hash caching, and formal SMT verification CLI.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_st = sub.add_parser("self-test", help="Run built-in raw-byte ISA decoder self-tests")
    p_st.set_defaults(func=_cmd_self_test)

    p_info = sub.add_parser("info", help="Print version and available SMT solvers")
    p_info.set_defaults(func=_cmd_info)

    p_kh = sub.add_parser("khash", help="Compute normalized ASM K-hash for an archive/object")
    p_kh.add_argument("archive", type=Path)
    p_kh.add_argument("--objdump", default="objdump")
    p_kh.add_argument("--arch", choices=("auto", "x86_64", "aarch64"), default="auto")
    p_kh.add_argument("--json", action="store_true")
    p_kh.set_defaults(func=_cmd_khash)

    p_isa = sub.add_parser("isa", help="Audit an archive/object against a verify.toml ISA policy")
    p_isa.add_argument("archive", type=Path)
    p_isa.add_argument("--policy", required=True, type=Path)
    p_isa.add_argument("--objdump", default="objdump")
    p_isa.add_argument("--arch", choices=("auto", "x86_64", "aarch64"), default="auto")
    p_isa.add_argument("--flag", action="append", default=[], help="Enable conditional TU rule flag")
    p_isa.add_argument("--cache-dir", default="")
    p_isa.add_argument("--cache-prefix", default="isa")
    p_isa.add_argument("-v", "--verbose", action="store_true")
    p_isa.set_defaults(func=_cmd_isa)

    p_v = sub.add_parser("vendor", help="Sync or drift-check zero-dependency vendored copies")
    p_v.add_argument("dest", nargs="+", type=Path, help="Target vendored simd_verify directories")
    p_v.add_argument("--check", action="store_true", help="Fail if any vendored copy drifted")
    p_v.set_defaults(func=_cmd_vendor)

    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
