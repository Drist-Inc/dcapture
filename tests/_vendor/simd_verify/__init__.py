"""Unified binary ISA purity, K-hash caching, and formal SMT verification toolkit."""

__version__ = "0.1.0"

from .cache import (
    ProofCache,
    compute_sources_khash,
    file_sha256,
    load_cache_entry,
    save_cache_entry,
)
from .isa import (
    AuditResult,
    ObjectReport,
    PolicyError,
    audit_archive,
    check_dispatch_contract,
    classify_aarch64,
    classify_x86,
    compute_archive_khash,
    decode_encoding_prefix,
    disassemble_and_khash,
    is_compat_bsf_tzcnt,
    load_policy_toml,
    normalize_insn_for_sig,
    run_decoder_self_test,
)

__all__ = [
    "__version__",
    "AuditResult",
    "ObjectReport",
    "PolicyError",
    "ProofCache",
    "audit_archive",
    "check_dispatch_contract",
    "classify_aarch64",
    "classify_x86",
    "compute_archive_khash",
    "compute_sources_khash",
    "decode_encoding_prefix",
    "disassemble_and_khash",
    "file_sha256",
    "is_compat_bsf_tzcnt",
    "load_cache_entry",
    "load_policy_toml",
    "normalize_insn_for_sig",
    "run_decoder_self_test",
    "save_cache_entry",
]
