"""Unified binary ISA purity verifier for x86_64 (SSE2..AVX-512) and AArch64 (NEON/dotprod).

Works with both GNU objdump and LLVM objdump (llvm-objdump).
Decodes raw instruction bytes (legacy / VEX 0xC4-0xC5 / EVEX 0x62) to distinguish
AVX-512F/VL, AVX-512BW, AVX-512DQ, VEX vs EVEX VNNI, FMA, BMI1/BMI2, SSE3..SSE4.2,
legacy SSE inside AVX TUs, and vzeroupper hygiene.
"""

from __future__ import annotations

import fnmatch
import hashlib
import pathlib
import re
import subprocess
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Any, Iterable, Mapping, Sequence

try:
    import tomllib  # Python 3.11+
except ImportError:  # pragma: no cover - Python 3.10 fallback
    tomllib = None  # type: ignore[assignment]


# Matches GNU ("obj.o: file format ...") and LLVM ("lib.a(obj.o): file format ...")
OBJECT_HEADER_RE = re.compile(
    r"^(?:[^\s:(]+\()?([^\s:()]+\.(?:o|obj))\)?:\s+file format\s+(\S+.*)$"
)

# Matches function symbol headers in GNU & LLVM objdump (mangled or demangled):
#   "0000000000000000 <fn_name>:"
#   "0000000000000000 <void ns::fn<int>(int)>:"
SYMBOL_HEADER_RE = re.compile(r"^[0-9a-fA-F]+\s+<(.+)>:\s*$")

# Matches x86_64 disassembly lines with raw hex bytes.
# Requires a mnemonic token so wrapped GNU continuation lines ("  7c6:\t62 08 ") are ignored.
RAW_INSN_LINE_RE = re.compile(
    r"^\s*[0-9a-fA-F]+:\s+((?:[0-9a-fA-F]{2}\s+)+)\s*"
    r"(?:(\{(?:vex|vex2|vex3|evex|rex|rex2)\})\s+)?"
    r"(?:lock\s+)?"
    r"(\(bad\)|<unknown>|\.byte|[a-zA-Z][a-zA-Z0-9_.]*)(?:\s+(.*))?$"
)

# Matches AArch64 disassembly lines with 32-bit hex instruction words (GNU & LLVM):
#   "  12a:  4e22cc20   fmla v0.4s, v1.4s, v2.4s"
#   "  12a:  20 cc 22 4e   fmla v0.4s, v1.4s, v2.4s"
AARCH64_INSN_LINE_RE = re.compile(
    r"^\s*[0-9a-fA-F]+:\s+((?:[0-9a-fA-F]{2}\s*){4})\s+"
    r"(\(bad\)|<unknown>|\.inst|[a-zA-Z][a-zA-Z0-9_.]*)(?:\s+(.*))?$"
)

XMM_RE = re.compile(r"\bxmm\d+\b")
YMM_RE = re.compile(r"\bymm\d+\b")
ZMM_RE = re.compile(r"\bzmm\d+\b")
EVEX_OP_RE = re.compile(
    r"(?:\{k[1-7]\}|\{z\}|\{1to\d+\}|\{r[nduz]-sae\}|\{sae\}|%k[0-7]\b|\bk[0-7]\b)"
)
COMMENT_RE = re.compile(r"\s*#.*$")
HEX_ADDR_RE = re.compile(r"\b0[xX][0-9a-fA-F]+\b")
AARCH64_NEON_OP_RE = re.compile(r"\bv\d+\.(?:16b|8b|8h|4h|4s|2s|2d)\b")
AARCH64_UNDECODED = frozenset({"(bad)", "<unknown>", ".inst"})

LEGACY_PREFIX_BYTES = frozenset({
    0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0, 0xF2, 0xF3,
})

VNNI_MNEMONICS = frozenset({
    "vpdpbusd", "vpdpbusds", "vpdpwssd", "vpdpwssds",
    "vpdpbssd", "vpdpbssds", "vpdpbsud", "vpdpbsuds",
    "vpdpbuud", "vpdpbuuds",
})

AVX512_ONLY_PREFIXES = (
    "kmov", "kand", "kor", "kxor", "kxnor", "knot", "kshift", "kortest",
    "ktest", "kadd", "kunpck", "vpternlog", "vpermt2", "vpermi2", "vcompress",
    "vexpand", "vscatter", "vpmovm2", "vpmovb2m", "vpmovw2m", "vpmovd2m",
    "vpmovq2m", "vrcp14", "vrsqrt14", "vscalef", "vrndscale", "valign",
    "vdbpsadbw", "vmovdqu8", "vmovdqu16", "vmovdqu32", "vmovdqu64",
    "vmovdqa32", "vmovdqa64", "vfpclass", "vrange", "vreduce",
)

# Byte/word SIMD mnemonics that require AVX-512BW when EVEX-encoded.
AVX512BW_MNEMONICS = frozenset({
    "vpshufb", "vpalignr", "vpmaddubsw", "vpmulhrsw",
    "vpabsb", "vpabsw",
    "vpacksswb", "vpackssdw", "vpackuswb", "vpackusdw",
    "vpaddb", "vpaddw", "vpaddsb", "vpaddsw", "vpaddusb", "vpaddusw",
    "vpsubb", "vpsubw", "vpsubsb", "vpsubsw", "vpsubusb", "vpsubusw",
    "vpavgb", "vpavgw",
    "vpcmpeqb", "vpcmpeqw", "vpcmpgtb", "vpcmpgtw",
    "vpcmpb", "vpcmpub", "vpcmpw", "vpcmpuw",
    "vpmaxsb", "vpmaxsw", "vpmaxub", "vpmaxuw",
    "vpminsb", "vpminsw", "vpminub", "vpminuw",
    "vpmulhuw", "vpmulhw", "vpmullw", "vpmaddwd",
    "vpsadbw", "vdbpsadbw",
    "vpmovsxbw", "vpmovzxbw", "vpmovwb", "vpmovswb", "vpmovuswb",
    "vpunpckhbw", "vpunpckhwd", "vpunpcklbw", "vpunpcklwd",
    "vpsllw", "vpsllvw", "vpsrlw", "vpsrlvw", "vpsraw", "vpsravw",
    "vpslldq", "vpsrldq",
    "vpshufhw", "vpshuflw", "vpermw", "vpermi2w", "vpermt2w",
    "vpbroadcastb", "vpbroadcastw",
    "vmovdqu8", "vmovdqu16",
    "vpblendmb", "vpblendmw",
    "vptestmb", "vptestmw", "vptestnmb", "vptestnmw",
    "vpmovm2b", "vpmovm2w", "vpmovb2m", "vpmovw2m",
})

# 32-bit and 64-bit opmask operations require AVX-512BW (AVX-512F only defines 16-bit k*w).
AVX512BW_OPMASK_MNEMONICS = frozenset({
    "kmovd", "kmovq", "kaddd", "kaddq", "kandd", "kandq", "kandnd", "kandnq",
    "knotd", "knotq", "kord", "korq", "kortestd", "kortestq",
    "kshiftld", "kshiftlq", "kshiftrd", "kshiftrq", "ktestd", "ktestq",
    "kunpckwd", "kunpckdq", "kxnord", "kxnorq", "kxord", "kxorq",
})

# EVEX-encoded doubleword/quadword instructions that require AVX-512DQ.
AVX512DQ_MNEMONICS = frozenset({
    "vpmullq",
    "vandps", "vandpd", "vandnps", "vandnpd",
    "vorps", "vorpd", "vxorps", "vxorpd",
    "vcvtqq2ps", "vcvtqq2pd", "vcvtuqq2ps", "vcvtuqq2pd",
    "vcvtps2qq", "vcvtpd2qq", "vcvtps2uqq", "vcvtpd2uqq",
    "vcvttps2qq", "vcvttpd2qq", "vcvttps2uqq", "vcvttpd2uqq",
    "vextractf32x8", "vextracti32x8", "vinsertf32x8", "vinserti32x8",
    "vextractf64x2", "vextracti64x2", "vinsertf64x2", "vinserti64x2",
    "vbroadcastf32x2", "vbroadcastf32x8", "vbroadcastf64x2", "vbroadcastf64x4",
    "vbroadcasti32x2", "vbroadcasti32x8", "vbroadcasti64x2",
    "vfpclassps", "vfpclasspd", "vfpclassss", "vfpclasssd",
    "vrangeps", "vrangepd", "vrangess", "vrangesd",
    "vreduceps", "vreducepd", "vreducess", "vreducesd",
    "vpmovm2d", "vpmovm2q", "vpmovd2m", "vpmovq2m",
})

# 8-bit opmask operations (plus kaddw/ktestw) require AVX-512DQ.
AVX512DQ_OPMASK_MNEMONICS = frozenset({
    "kmovb", "kaddb", "kaddw", "kandb", "kandnb", "knotb", "korb",
    "kortestb", "kshiftlb", "kshiftrb", "ktestb", "ktestw", "kxnorb", "kxorb",
})

SSE3_MNEMONICS = frozenset({
    "addsubpd", "addsubps",
    "haddpd", "haddps", "hsubpd", "hsubps",
    "lddqu", "movddup", "movshdup", "movsldup",
    "fisttp", "fisttpl", "fisttpq",
})

SSSE3_MNEMONICS = frozenset({
    "pabsb", "pabsd", "pabsw",
    "palignr",
    "phaddd", "phaddsw", "phaddw",
    "phsubd", "phsubsw", "phsubw",
    "pmaddubsw", "pmulhrsw",
    "pshufb",
    "psignb", "psignd", "psignw",
})

SSE41_MNEMONICS = frozenset({
    "blendpd", "blendps", "blendvpd", "blendvps",
    "dppd", "dpps",
    "extractps", "insertps",
    "movntdqa", "mpsadbw",
    "packusdw", "pblendvb", "pblendw", "pcmpeqq",
    "pextrb", "pextrd", "pextrq", "phminposuw",
    "pinsrb", "pinsrd", "pinsrq",
    "pmaxsb", "pmaxsd", "pmaxud", "pmaxuw",
    "pminsb", "pminsd", "pminud", "pminuw",
    "pmovsxbd", "pmovsxbq", "pmovsxbw", "pmovsxdq", "pmovsxwd", "pmovsxwq",
    "pmovzxbd", "pmovzxbq", "pmovzxbw", "pmovzxdq", "pmovzxwd", "pmovzxwq",
    "pmuldq", "pmulld", "ptest",
    "roundpd", "roundps", "roundsd", "roundss",
})

SSE42_MNEMONICS = frozenset({
    "crc32", "crc32b", "crc32w", "crc32l", "crc32q",
    "pcmpestri", "pcmpestrm", "pcmpistri", "pcmpistrm", "pcmpgtq",
    "popcnt", "popcntw", "popcntl", "popcntq",
})

AES_PCLMUL_MNEMONICS = frozenset({
    "aesenc", "aesenclast", "aesdec", "aesdeclast", "aesimc", "aeskeygenassist",
    "pclmulqdq", "vaesenc", "vaesenclast", "vaesdec", "vaesdeclast", "vpclmulqdq",
})

BMI_MNEMONICS = frozenset({
    "andn", "andnl", "andnq",
    "bextr", "bextrl", "bextrq",
    "blsi", "blsil", "blsiq",
    "blsmsk", "blsmskl", "blsmskq",
    "blsr", "blsrl", "blsrq",
    "tzcnt", "tzcntw", "tzcntl", "tzcntq",
    "lzcnt", "lzcntw", "lzcntl", "lzcntq",
    "bzhi", "bzhil", "bzhiq",
    "mulx", "mulxl", "mulxq",
    "pdep", "pdepl", "pdepq",
    "pext", "pextl", "pextq",
    "rorx", "rorxl", "rorxq",
    "sarx", "sarxl", "sarxq",
    "shlx", "shlxl", "shlxq",
    "shrx", "shrxl", "shrxq",
})

F16C_MNEMONICS = frozenset({"vcvtph2ps", "vcvtps2ph"})

FAST_MATH_APPROX_MNEMONICS = frozenset({
    "rcpps", "rcpss", "rsqrtps", "rsqrtss",
    "vrcpps", "vrcpss", "vrsqrtps", "vrsqrtss",
})

MISC_EXT_MNEMONICS = frozenset({
    "cmpxchg16b", "movbe", "movbew", "movbel", "movbeq",
    "adcx", "adox", "rdrand", "rdseed",
    "sha1rnds4", "sha1nexte", "sha1msg1", "sha1msg2",
    "sha256rnds2", "sha256msg1", "sha256msg2",
})

X86_CATEGORIES = (
    "bad",
    "sse3",
    "ssse3",
    "sse41",
    "sse42",
    "post_sse2",
    "aes",
    "bmi",
    "f16c",
    "misc_ext",
    "vex",
    "evex",
    "avx",
    "avx2",
    "fma",
    "vnni_vex",
    "vnni_evex",
    "avx512f_vl",
    "avx512bw",
    "avx512dq",
    "avx512",
    "legacy_sse",
    "vzeroupper",
    "gather",
    "fast_math_approx",
)

AARCH64_CATEGORIES = ("bad", "neon", "dotprod", "i8mm", "fp_contract")

BASELINE_FORBIDDEN_X86 = (
    "bad", "sse3", "ssse3", "sse41", "sse42", "aes", "bmi", "f16c", "misc_ext",
    "avx", "fma", "vnni_vex", "vnni_evex", "avx512f_vl",
    "avx512bw", "avx512dq", "avx512", "vzeroupper",
)


class PolicyError(RuntimeError):
    """Raised when an ISA policy check or objdump invocation fails."""


def decode_encoding_prefix(raw_bytes: Sequence[int]) -> str:
    """Return ('evex'|'vex'|'legacy') from raw x86_64 instruction bytes."""
    i = 0
    n = len(raw_bytes)
    while i < n and raw_bytes[i] in LEGACY_PREFIX_BYTES:
        i += 1
    if i >= n:
        return "legacy"
    b = raw_bytes[i]
    if b == 0x62:
        return "evex"
    if b in (0xC4, 0xC5):
        return "vex"
    return "legacy"


def _evex_raw_subext(raw_bytes: Sequence[int]) -> tuple[bool, bool]:
    """Decode raw EVEX (0x62 P0 P1 P2 opcode) bytes for AVX-512BW / AVX-512DQ."""
    i = 0
    n = len(raw_bytes)
    while i < n and raw_bytes[i] in LEGACY_PREFIX_BYTES:
        i += 1
    if i + 4 >= n or raw_bytes[i] != 0x62:
        return False, False
    p0 = raw_bytes[i + 1]
    p1 = raw_bytes[i + 2]
    opcode = raw_bytes[i + 4]
    mm = p0 & 0x03
    pp = p1 & 0x03
    w = (p1 >> 7) & 1

    raw_dq = False
    raw_bw = False
    # EVEX 0F 54/55/56/57 -> vandps/vandnps/vorps/vxorps (/pd) (AVX-512DQ)
    if mm == 1 and opcode in (0x54, 0x55, 0x56, 0x57):
        raw_dq = True
    # EVEX 0F38 40 W=1 -> vpmullq (AVX-512DQ)
    if mm == 2 and opcode == 0x40 and w == 1:
        raw_dq = True
    # EVEX byte/word arithmetic & pack/shuffle opcodes (AVX-512BW)
    if mm == 1 and opcode in (0xED, 0xF5, 0x6B, 0x63, 0x67, 0xE5, 0xD5):
        raw_bw = True
    if mm == 2 and opcode in (0x00, 0x04):
        raw_bw = True
    # EVEX.F2.0F.W0/W1 6F/7F -> vmovdqu8/vmovdqu16 (pp == 3 is F2 -> AVX-512BW)
    # (pp == 2 is F3 -> vmovdqu32/vmovdqu64 which is AVX-512F)
    if mm == 1 and opcode in (0x6F, 0x7F) and pp == 3:
        raw_bw = True
    return raw_bw, raw_dq


def is_compat_bsf_tzcnt(raw_bytes: Sequence[int]) -> bool:
    """F3 [REX] 0F BC executes as BSF on pre-BMI1 CPUs (valid on baseline x86-64)."""
    if len(raw_bytes) >= 3 and raw_bytes[0] == 0xF3:
        if raw_bytes[1] == 0x0F and raw_bytes[2] == 0xBC:
            return True
        if (
            len(raw_bytes) >= 4
            and 0x40 <= raw_bytes[1] <= 0x4F
            and raw_bytes[2] == 0x0F
            and raw_bytes[3] == 0xBC
        ):
            return True
    return False


def _has_bytes(raw_bytes: Sequence[int], pattern: Sequence[int]) -> bool:
    plen = len(pattern)
    if plen == 0 or len(raw_bytes) < plen:
        return False
    for idx in range(len(raw_bytes) - plen + 1):
        if all(raw_bytes[idx + j] == pattern[j] for j in range(plen)):
            return True
    return False


def classify_x86(
    raw_bytes: Sequence[int],
    mnemonic: str,
    operands: str = "",
    prefix: str = "",
) -> dict[str, bool]:
    """Classify an x86_64 instruction from raw bytes + disassembler mnemonic/operands."""
    mn = mnemonic.lower()
    ops = operands.lower()
    pfx = prefix.lower()
    enc = decode_encoding_prefix(raw_bytes)

    is_bad = mn in ("(bad)", "<unknown>", ".byte", "")
    raw_bw, raw_dq = _evex_raw_subext(raw_bytes) if enc == "evex" else (False, False)

    is_evex = (
        enc == "evex"
        or pfx == "{evex}"
        or bool(ZMM_RE.search(ops))
        or bool(EVEX_OP_RE.search(ops))
        or mn.startswith(AVX512_ONLY_PREFIXES)
    )
    is_vex = enc == "vex"
    is_vnni = mn in VNNI_MNEMONICS
    is_vnni_vex = is_vnni and is_vex and not is_evex
    is_vnni_evex = is_vnni and is_evex

    is_avx512bw = (
        raw_bw
        or (is_evex and mn in AVX512BW_MNEMONICS)
        or (mn in AVX512BW_OPMASK_MNEMONICS)
    )
    is_avx512dq = (
        raw_dq
        or (is_evex and mn in AVX512DQ_MNEMONICS)
        or (mn in AVX512DQ_OPMASK_MNEMONICS)
    )
    is_avx512f_vl = is_evex and not is_vnni_evex and not is_avx512bw and not is_avx512dq
    is_avx512 = is_evex or is_avx512bw or is_avx512dq

    is_fma = mn.startswith(("vfmadd", "vfnmadd", "vfmsub", "vfnmsub"))
    is_f16c = mn in F16C_MNEMONICS
    is_misc_ext = mn in MISC_EXT_MNEMONICS or mn.startswith("vpmadd52")
    is_bmi = (mn in BMI_MNEMONICS) and not is_compat_bsf_tzcnt(raw_bytes)
    is_avx = (not is_bmi) and (is_vex or is_avx512 or bool(YMM_RE.search(ops)))
    is_avx2 = is_avx and not is_avx512 and (
        bool(YMM_RE.search(ops))
        or mn.startswith(("vp", "vperm", "vpbroadcast", "vextracti128", "vinserti128"))
    )
    is_legacy_sse = (enc == "legacy") and (not is_avx) and bool(XMM_RE.search(ops))
    is_vzeroupper = mn in ("vzeroupper", "vzeroall")
    is_gather = mn.startswith(("vpgather", "vgather"))
    is_fast_math = mn in FAST_MATH_APPROX_MNEMONICS

    # PEXTRW has an SSE2 register encoding (0F C5) and an SSE4.1 memory/imm encoding (0F 3A 15).
    is_sse41_pextrw = (not is_avx) and (mn == "pextrw") and _has_bytes(raw_bytes, (0x0F, 0x3A, 0x15))
    is_sse3 = (not is_avx) and (mn in SSE3_MNEMONICS)
    is_ssse3 = (not is_avx) and (mn in SSSE3_MNEMONICS)
    is_sse41 = (not is_avx) and ((mn in SSE41_MNEMONICS) or is_sse41_pextrw)
    is_sse42 = (not is_avx) and (mn in SSE42_MNEMONICS)
    is_post_sse2 = is_sse3 or is_ssse3 or is_sse41 or is_sse42
    is_aes = mn in AES_PCLMUL_MNEMONICS

    return {
        "bad": is_bad,
        "sse3": is_sse3,
        "ssse3": is_ssse3,
        "sse41": is_sse41,
        "sse42": is_sse42,
        "post_sse2": is_post_sse2,
        "aes": is_aes,
        "bmi": is_bmi,
        "f16c": is_f16c,
        "misc_ext": is_misc_ext,
        "vex": is_vex,
        "evex": is_evex,
        "avx": is_avx,
        "avx2": is_avx2,
        "fma": is_fma,
        "vnni_vex": is_vnni_vex,
        "vnni_evex": is_vnni_evex,
        "avx512f_vl": is_avx512f_vl,
        "avx512bw": is_avx512bw,
        "avx512dq": is_avx512dq,
        "avx512": is_avx512,
        "legacy_sse": is_legacy_sse,
        "vzeroupper": is_vzeroupper,
        "gather": is_gather,
        "fast_math_approx": is_fast_math,
    }


def classify_aarch64(mnemonic: str, operands: str = "") -> dict[str, bool]:
    """Classify an AArch64 instruction from disassembler mnemonic/operands."""
    mn = mnemonic.lower()
    ops = operands.lower()
    # Apple objdump attaches vector shapes to mnemonics (e.g. sdot.4s); GNU puts them in operands.
    base_op = mn.split(".", 1)[0]
    is_bad = mn in AARCH64_UNDECODED or mn == ""
    is_dotprod = base_op in ("sdot", "udot")
    is_i8mm = base_op in ("usdot", "sudot", "smmla", "ummla", "usmmla")
    is_fp_contract = base_op in ("fmadd", "fmsub", "fnmadd", "fnmsub", "fmla", "fmls")
    is_neon = bool(AARCH64_NEON_OP_RE.search(ops)) or "." in mn or base_op in (
        "ld1", "ld2", "ld3", "ld4", "st1", "st2", "st3", "st4", "tbl", "tbx",
    )
    return {
        "bad": is_bad,
        "neon": is_neon,
        "dotprod": is_dotprod,
        "i8mm": is_i8mm,
        "fp_contract": is_fp_contract,
    }


def normalize_insn_for_sig(mnemonic: str, operands: str) -> str:
    """Normalize an instruction for deterministic ASM SHA-256 fingerprinting."""
    clean_ops = COMMENT_RE.sub("", operands).strip()
    clean_ops = HEX_ADDR_RE.sub("0x?", clean_ops)
    return f"{mnemonic.lower()} {clean_ops}".strip()


def run_decoder_self_test() -> list[str]:
    """Run built-in raw-byte decoder self-test. Returns a list of errors (empty on PASS)."""
    cases: list[tuple[str, list[int], str, str, str, dict[str, bool]]] = [
        ("evex_vnni_ymm", [0x62, 0xF2, 0x75, 0x28, 0x51, 0x01], "vpdpbusds", "(%rcx),%ymm1,%ymm0", "",
         {"vnni_evex": True, "avx512": True, "avx512f_vl": False, "avx512bw": False, "avx512dq": False,
          "vnni_vex": False, "avx": True, "legacy_sse": False}),
        ("evex_vnni_zmm", [0x62, 0xF2, 0x75, 0x48, 0x51, 0x01], "vpdpbusds", "(%rcx),%zmm1,%zmm0", "",
         {"vnni_evex": True, "avx512": True, "avx512f_vl": False, "avx512bw": False, "avx512dq": False,
          "vnni_vex": False, "avx": True, "legacy_sse": False}),
        ("vex_vnni_ymm", [0xC4, 0xE2, 0x75, 0x51, 0x01], "vpdpbusds", "(%rcx),%ymm1,%ymm0", "{vex}",
         {"vnni_vex": True, "vnni_evex": False, "avx512": False, "avx512f_vl": False,
          "avx512bw": False, "avx512dq": False, "avx": True, "legacy_sse": False}),
        ("avx512bw_vpshufb_zmm", [0x62, 0xF2, 0x75, 0x48, 0x00, 0xC2], "vpshufb", "%zmm2,%zmm1,%zmm0", "",
         {"avx512bw": True, "avx512": True, "avx512dq": False, "avx512f_vl": False, "vnni_evex": False}),
        ("avx512bw_vmovdqu8_raw", [0x62, 0xF1, 0x7F, 0x48, 0x6F, 0x07], "vmovdqu8", "(%rdi),%zmm0", "",
         {"avx512bw": True, "avx512": True, "avx512dq": False}),
        ("avx512f_vmovdqu32_raw", [0x62, 0xF1, 0x7E, 0x48, 0x6F, 0x07], "vmovdqu32", "(%rdi),%zmm0", "",
         {"avx512f_vl": True, "avx512": True, "avx512bw": False, "avx512dq": False}),
        ("avx512bw_kmovd", [0xC5, 0xFB, 0x92, 0xC0], "kmovd", "%eax,%k0", "",
         {"avx512bw": True, "avx512": True, "avx512dq": False}),
        ("avx512dq_vpmullq_zmm", [0x62, 0xF2, 0xF5, 0x48, 0x40, 0xC2], "vpmullq", "%zmm2,%zmm1,%zmm0", "",
         {"avx512dq": True, "avx512": True, "avx512bw": False, "avx512f_vl": False, "vnni_evex": False}),
        ("avx512dq_vandps_zmm", [0x62, 0xF1, 0x74, 0x48, 0x54, 0xC2], "vandps", "%zmm2,%zmm1,%zmm0", "",
         {"avx512dq": True, "avx512": True, "avx512bw": False, "avx512f_vl": False}),
        ("avx512dq_vextracti32x8", [0x62, 0xF3, 0x7D, 0x48, 0x3B, 0xC1, 0x01], "vextracti32x8", "$0x1,%zmm0,%ymm1", "",
         {"avx512dq": True, "avx512": True, "avx512bw": False}),
        ("avx512dq_kmovb", [0xC5, 0xF9, 0x92, 0xC0], "kmovb", "%eax,%k0", "",
         {"avx512dq": True, "avx512": True, "avx512bw": False}),
        ("avx512f_vpmovusdb", [0x62, 0xF2, 0x7E, 0x48, 0x11, 0x07], "vpmovusdb", "%zmm0,(%rdi)", "",
         {"avx512f_vl": True, "avx512": True, "avx512bw": False, "avx512dq": False, "vnni_evex": False}),
        ("vex_vpshufb_ymm", [0xC4, 0xE2, 0x75, 0x00, 0xC2], "vpshufb", "%ymm2,%ymm1,%ymm0", "",
         {"avx": True, "avx2": True, "avx512": False, "avx512bw": False, "avx512dq": False}),
        ("vex_vandps_ymm", [0xC5, 0xF4, 0x54, 0xC2], "vandps", "%ymm2,%ymm1,%ymm0", "",
         {"avx": True, "avx512": False, "avx512dq": False, "avx512bw": False}),
        ("avx2_fma", [0xC4, 0xE2, 0x7D, 0xB8, 0xC1], "vfmadd231ps", "%ymm1,%ymm0,%ymm0", "",
         {"avx": True, "fma": True, "avx512": False, "legacy_sse": False}),
        ("vzeroupper", [0xC5, 0xF8, 0x77], "vzeroupper", "", "",
         {"vzeroupper": True, "avx": True, "legacy_sse": False}),
        ("legacy_sse2", [0x0F, 0x58, 0xC1], "addps", "%xmm1,%xmm0", "",
         {"legacy_sse": True, "avx": False, "ssse3": False, "sse41": False, "post_sse2": False}),
        ("ssse3_pmaddubsw", [0x66, 0x0F, 0x38, 0x04, 0xC1], "pmaddubsw", "%xmm1,%xmm0", "",
         {"ssse3": True, "post_sse2": True, "legacy_sse": True, "avx": False}),
        ("sse41_roundps", [0x66, 0x0F, 0x3A, 0x08, 0xC0, 0x01], "roundps", "$0x1,%xmm0,%xmm0", "",
         {"sse41": True, "post_sse2": True, "legacy_sse": True, "avx": False}),
        ("sse2_pextrw_reg", [0x66, 0x0F, 0xC5, 0xC0, 0x01], "pextrw", "$0x1,%xmm0,%eax", "",
         {"sse41": False, "post_sse2": False, "legacy_sse": True}),
        ("sse41_pextrw_mem", [0x66, 0x0F, 0x3A, 0x15, 0x07, 0x01], "pextrw", "$0x1,%xmm0,(%rdi)", "",
         {"sse41": True, "post_sse2": True, "legacy_sse": True}),
        ("sse42_popcnt", [0xF3, 0x0F, 0xB8, 0xC0], "popcnt", "%eax,%eax", "",
         {"sse42": True, "post_sse2": True, "avx": False}),
        ("bmi2_shrx", [0xC4, 0xE2, 0x7B, 0xF7, 0xC1], "shrx", "%eax,%ecx,%eax", "",
         {"bmi": True, "avx": False}),
        ("compat_bsf_tzcnt", [0xF3, 0x0F, 0xBC, 0xC1], "tzcnt", "%ecx,%eax", "",
         {"bmi": False, "avx": False}),
        ("bad_insn", [0xFF, 0xFF], "(bad)", "", "",
         {"bad": True}),
    ]
    errors: list[str] = []
    for name, raw_bytes, mn, ops, pfx, expected in cases:
        got = classify_x86(raw_bytes, mn, ops, pfx)
        for key, exp_val in expected.items():
            if got[key] != exp_val:
                errors.append(
                    f"decoder self-test '{name}': expected {key}={exp_val}, got {got[key]}"
                )
    # Wrapped GNU objdump continuation line must NOT match as an instruction.
    if RAW_INSN_LINE_RE.match("  7c6:\t62 08 ") is not None:
        errors.append("decoder self-test 'wrapped_continuation': line matched RAW_INSN_LINE_RE")
    # AArch64 sanity
    a64 = classify_aarch64("sdot", "v0.4s, v1.16b, v2.16b")
    if not (a64["neon"] and a64["dotprod"] and not a64["i8mm"]):
        errors.append(f"decoder self-test 'aarch64_sdot': unexpected {a64}")
    return errors


@dataclass
class FunctionReport:
    """Disassembly and ISA classification summary for a single function."""

    name: str
    total: int = 0
    uses_ymm: bool = False
    counts: dict[str, int] = field(default_factory=dict)
    samples: dict[str, list[str]] = field(default_factory=dict)


@dataclass
class ObjectReport:
    """Disassembly and ISA classification summary for a single object file."""

    name: str
    file_format: str = ""
    arch: str = "x86_64"
    total: int = 0
    khash: str = ""
    counts: dict[str, int] = field(default_factory=dict)
    samples: dict[str, list[str]] = field(default_factory=dict)
    symbols: set[str] = field(default_factory=set)
    mnemonics: set[str] = field(default_factory=set)
    asm_lines: list[str] = field(default_factory=list)
    functions: dict[str, FunctionReport] = field(default_factory=dict)


@dataclass
class AuditResult:
    """Result of auditing an archive or set of object files."""

    arch: str
    khash: str
    objects: dict[str, ObjectReport]
    errors: list[str] = field(default_factory=list)
    cache_hit: bool = False

    @property
    def ok(self) -> bool:
        return not self.errors


def run_objdump(objdump: str, target: str | pathlib.Path, extra_flags: Sequence[str] = ()) -> str:
    """Invoke GNU or LLVM objdump -d on an archive or object file."""
    is_llvm = "llvm" in pathlib.Path(objdump).name.lower()
    cmd = [objdump, "-d"]
    if not is_llvm and "-dw" not in extra_flags and "-dC" not in extra_flags:
        cmd = [objdump, "-dw"]
    if extra_flags:
        cmd = [objdump, *extra_flags]
    cmd.append(str(target))
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        env={"LC_ALL": "C", **dict(__import__("os").environ)},
    )
    if proc.returncode != 0:
        raise PolicyError(f"{objdump} exited with {proc.returncode}: {proc.stderr.strip()}")
    return proc.stdout


def parse_disassembly(
    disasm: str,
    arch: str = "auto",
    *,
    keep_asm_lines: bool = False,
) -> tuple[str, dict[str, ObjectReport], str]:
    """Parse objdump -d output into ObjectReports and a normalized archive K-hash.

    Returns (archive_khash, objects_by_name, resolved_arch).
    """
    lines = disasm.splitlines()
    resolved_arch = arch
    if resolved_arch == "auto":
        for line in lines:
            m_obj = OBJECT_HEADER_RE.match(line)
            if m_obj:
                fmt = m_obj.group(2).lower()
                if "aarch64" in fmt or "arm64" in fmt:
                    resolved_arch = "aarch64"
                else:
                    resolved_arch = "x86_64"
                break
        if resolved_arch == "auto":
            resolved_arch = "x86_64"

    cats = AARCH64_CATEGORIES if resolved_arch == "aarch64" else X86_CATEGORIES
    insn_re = AARCH64_INSN_LINE_RE if resolved_arch == "aarch64" else RAW_INSN_LINE_RE

    objects: dict[str, ObjectReport] = {}
    hashers: dict[str, Any] = {}
    seen_names: dict[str, int] = {}
    current: ObjectReport | None = None
    current_fn: FunctionReport | None = None

    for line in lines:
        m_obj = OBJECT_HEADER_RE.match(line)
        if m_obj:
            base_name = pathlib.Path(m_obj.group(1)).name
            seen_names[base_name] = seen_names.get(base_name, 0) + 1
            obj_name = base_name if seen_names[base_name] == 1 else f"{base_name}#{seen_names[base_name]}"
            fmt = m_obj.group(2).strip()
            objects[obj_name] = ObjectReport(
                name=obj_name,
                file_format=fmt,
                arch=resolved_arch,
                counts={k: 0 for k in cats},
                samples={k: [] for k in cats},
            )
            hashers[obj_name] = hashlib.sha256()
            current = objects[obj_name]
            current_fn = None
            continue

        if current is None:
            continue

        if keep_asm_lines:
            current.asm_lines.append(line)

        m_sym = SYMBOL_HEADER_RE.match(line)
        if m_sym:
            sym = m_sym.group(1)
            current.symbols.add(sym)
            if sym not in current.functions:
                current.functions[sym] = FunctionReport(
                    name=sym,
                    counts={k: 0 for k in cats},
                    samples={k: [] for k in cats},
                )
            current_fn = current.functions[sym]
            hashers[current.name].update(f"@{sym}\n".encode("ascii", "replace"))
            continue

        m_insn = insn_re.match(line)
        if not m_insn:
            continue

        if resolved_arch == "aarch64":
            mn = m_insn.group(2)
            ops = (m_insn.group(3) or "").strip()
            cls = classify_aarch64(mn, ops)
            display = f"{mn} {ops}".strip()
            uses_ymm = False
        else:
            raw_bytes = [int(b, 16) for b in m_insn.group(1).strip().split()]
            pfx = m_insn.group(2) or ""
            mn = m_insn.group(3)
            ops = (m_insn.group(4) or "").strip()
            cls = classify_x86(raw_bytes, mn, ops, pfx)
            display = f"{pfx} {mn} {ops}".strip()
            uses_ymm = bool(YMM_RE.search(ops.lower()))

        current.total += 1
        current.mnemonics.add(mn.lower())
        hashers[current.name].update(
            (normalize_insn_for_sig(mn, ops) + "\n").encode("ascii", "replace")
        )
        if current_fn is not None:
            current_fn.total += 1
            if uses_ymm:
                current_fn.uses_ymm = True
        for k, present in cls.items():
            if present:
                current.counts[k] += 1
                if len(current.samples[k]) < 5:
                    current.samples[k].append(display)
                if current_fn is not None:
                    current_fn.counts[k] += 1
                    if len(current_fn.samples[k]) < 5:
                        current_fn.samples[k].append(display)

    archive_h = hashlib.sha256()
    for name in sorted(objects.keys()):
        sig = hashers[name].hexdigest()
        objects[name].khash = sig
        archive_h.update(f"{name}:{sig}\n".encode("ascii", "replace"))

    return archive_h.hexdigest(), objects, resolved_arch


def disassemble_and_khash(
    objdump: str,
    archive: str | pathlib.Path,
    arch: str = "x86_64",
) -> tuple[str, dict[str, str], list[str]]:
    """Backward-compatible helper returning (archive_khash, object_sigs, lines)."""
    disasm = run_objdump(objdump, archive)
    khash, objects, _ = parse_disassembly(disasm, arch=arch)
    return khash, {name: obj.khash for name, obj in sorted(objects.items())}, disasm.splitlines()


def compute_archive_khash(
    objdump: str,
    archive: str | pathlib.Path,
    arch: str = "x86_64",
) -> tuple[str, dict[str, str]]:
    """Return (archive_khash, {object_name: sha256})."""
    khash, sigs, _ = disassemble_and_khash(objdump, archive, arch=arch)
    return khash, sigs


def check_dispatch_contract(
    source_text: str,
    *,
    required_patterns: Sequence[tuple[str, str]],
    function_name: str | None = None,
) -> list[str]:
    """Audit C/C++ RTCD source code for required CPUID/XCR0 guard patterns."""
    scope = source_text
    if function_name:
        m = re.search(rf"\b{re.escape(function_name)}\s*\([^)]*\)[^{{]*\{{", source_text)
        if not m:
            return [f"dispatch contract: missing function '{function_name}'"]
        start = m.end() - 1
        depth = 0
        end = None
        for i in range(start, len(source_text)):
            ch = source_text[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end = i + 1
                    break
        if end is None:
            return [f"dispatch contract: unterminated function '{function_name}'"]
        scope = source_text[start:end]

    errors: list[str] = []
    for label, pattern in required_patterns:
        if re.search(pattern, scope) is None:
            errors.append(f"dispatch contract missing: {label}")
    return errors


def load_policy_toml(path: str | pathlib.Path) -> dict[str, Any]:
    """Load a declarative verify.toml policy file."""
    if tomllib is None:  # pragma: no cover
        raise PolicyError("Python 3.11+ tomllib is required to parse verify.toml")
    return tomllib.loads(pathlib.Path(path).read_text(encoding="utf-8"))


def _match_tu_rule(obj_name: str, rule: Mapping[str, Any]) -> bool:
    if rule.get("default"):
        return False
    pattern = rule.get("match", "")
    if not pattern:
        return False
    if rule.get("regex"):
        return re.search(pattern, obj_name) is not None
    if any(ch in pattern for ch in "*?["):
        return fnmatch.fnmatch(obj_name, pattern)
    return pattern in obj_name


def audit_archive(
    archive: str | pathlib.Path,
    *,
    policy: Mapping[str, Any],
    objdump: str = "objdump",
    arch: str = "auto",
    active_flags: Iterable[str] = (),
    cache_dir: str | pathlib.Path | None = None,
    cache_prefix: str = "isa",
    extra_cache_parts: Sequence[str] = (),
    run_self_test: bool = True,
) -> AuditResult:
    """Audit an archive or object file against a declarative policy dictionary."""
    from .cache import load_cache_entry, make_cache_key, save_cache_entry
    from . import __version__

    if run_self_test:
        st_errors = run_decoder_self_test()
        if st_errors:
            return AuditResult(arch=arch, khash="", objects={}, errors=st_errors)

    disasm = run_objdump(objdump, archive)
    khash, objects, resolved_arch = parse_disassembly(disasm, arch=arch, keep_asm_lines=True)
    if not objects:
        return AuditResult(
            arch=resolved_arch,
            khash=khash,
            objects={},
            errors=[f"no object files found in {archive}"],
        )

    flags_set = set(active_flags)
    policy_fingerprint = hashlib.sha256(repr(policy).encode("utf-8")).hexdigest()[:16]
    cache_key = make_cache_key(
        f"simd_verify:{__version__}:{cache_prefix}:{resolved_arch}",
        policy_fingerprint,
        ",".join(sorted(flags_set)),
        khash,
        *extra_cache_parts,
    )
    if cache_dir:
        cached = load_cache_entry(cache_dir, cache_prefix, cache_key)
        if cached is not None:
            return AuditResult(
                arch=resolved_arch,
                khash=khash,
                objects=objects,
                errors=[],
                cache_hit=True,
            )

    arch_section = policy.get(resolved_arch, policy)
    rules: list[Mapping[str, Any]] = list(arch_section.get("tu", []))
    default_rule: Mapping[str, Any] | None = next((r for r in rules if r.get("default")), None)
    specific_rules = [r for r in rules if not r.get("default")]

    errors: list[str] = []
    matched_rules: set[int] = set()

    for obj_name in sorted(objects.keys()):
        obj = objects[obj_name]
        rule: Mapping[str, Any] | None = None
        for idx, cand in enumerate(specific_rules):
            when_flag = cand.get("when_flag")
            if when_flag and when_flag not in flags_set:
                continue
            if _match_tu_rule(obj_name, cand):
                rule = cand
                matched_rules.add(idx)
                break
        if rule is None:
            rule = default_rule
        if rule is None:
            continue

        if obj.counts.get("bad", 0) > 0:
            errors.append(f"{obj_name}: undecodable instructions: {obj.samples['bad']}")

        for cat in rule.get("forbid", ()):
            if obj.counts.get(cat, 0) > 0:
                errors.append(
                    f"{obj_name}: forbidden {cat} ({obj.counts[cat]} ops): {obj.samples.get(cat, [])}"
                )
        for cat in rule.get("require", ()):
            if obj.counts.get(cat, 0) == 0:
                errors.append(f"{obj_name}: missing required {cat} instructions")
        if rule.get("require_vzeroupper_if_ymm"):
            for fn in obj.functions.values():
                if fn.uses_ymm and fn.counts.get("vzeroupper", 0) == 0:
                    errors.append(f"{obj_name}: {fn.name}: YMM usage without vzeroupper")
        for sym in rule.get("require_symbols", ()):
            if not any(sym in s for s in obj.symbols):
                errors.append(f"{obj_name}: missing required symbol '{sym}'")
        asm_text = "\n".join(obj.asm_lines)
        for pat in rule.get("require_asm_regex", ()):
            if re.search(pat, asm_text) is None:
                errors.append(f"{obj_name}: missing expected assembly pattern /{pat}/")
        for mn in rule.get("require_mnemonics", ()):
            if mn.lower() not in obj.mnemonics:
                errors.append(f"{obj_name}: missing required mnemonic '{mn}'")

    for idx, cand in enumerate(specific_rules):
        when_flag = cand.get("when_flag")
        if when_flag and when_flag not in flags_set:
            continue
        if cand.get("required", False) and idx not in matched_rules:
            errors.append(f"missing required object matching '{cand.get('match')}'")

    if not errors and cache_dir:
        save_cache_entry(
            cache_dir,
            cache_prefix,
            cache_key,
            {
                "arch": resolved_arch,
                "khash": khash,
                "objects": {k: v.khash for k, v in sorted(objects.items())},
                "version": __version__,
            },
        )

    return AuditResult(arch=resolved_arch, khash=khash, objects=objects, errors=errors)
