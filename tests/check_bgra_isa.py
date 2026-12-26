#!/usr/bin/env python3
"""Layer 3: Binary ISA purity, strict EVEX AVX-512BW/DQ decoding, and K-hash checker for dcapture BGRA."""
import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile

AVX512BW_MNEMONICS = {
    "vpshufb", "vpalignr", "vpmaddubsw", "vpmulhrsw",
    "vpaddb", "vpaddw", "vpsubb", "vpsubw", "vpmullw", "vpmaddwd",
    "vmovdqu8", "vmovdqu16", "vpblendmb", "vpblendmw",
}
AVX512BW_OPMASK_MNEMONICS = {
    "kmovd", "kmovq", "kaddd", "kaddq", "kandd", "kandq", "kord", "korq",
}
AVX512DQ_MNEMONICS = {
    "vpmullq", "vandps", "vandpd", "vandnps", "vandnpd",
    "vorps", "vorpd", "vxorps", "vxorpd",
    "vextractf32x8", "vextracti32x8", "vinsertf32x8", "vinserti32x8",
    "vextractf64x2", "vextracti64x2", "vinsertf64x2", "vinserti64x2",
    "vbroadcastf32x2", "vbroadcastf64x2", "vbroadcasti32x2", "vbroadcasti64x2",
    "vpmovm2d", "vpmovm2q", "vpmovd2m", "vpmovq2m",
}
AVX512DQ_OPMASK_MNEMONICS = {
    "kmovb", "kaddb", "kaddw", "kandb", "kandnb", "knotb", "korb",
    "kortestb", "kshiftlb", "kshiftrb", "ktestb", "ktestw", "kxnorb", "kxorb",
}
BMI_MNEMONICS = {
    "andn", "bextr", "blsi", "blsmsk", "blsr", "tzcnt",
    "bzhi", "mulx", "pdep", "pext", "rorx", "sarx", "shlx", "shrx",
}
POST_SSE2_MNEMONICS = {
    "pshufb", "pblendw", "pblendvb", "palignr", "pinsrb", "pextrb",
    "packusdw", "pmaxsd", "pminsd", "pmuldq",
}
COMMENT_RE = re.compile(r"#.*$")
HEX_ADDR_RE = re.compile(r"0[xX][0-9a-fA-F]+")
INSN_LINE_RE = re.compile(r"^\s*[0-9a-fA-F]+:\s+((?:[0-9a-fA-F]{2}\s+)+)\s*([a-zA-Z].*)$")


def classify_insn(raw_bytes: list[int], mn: str) -> dict[str, bool]:
    is_vex = bool(raw_bytes) and raw_bytes[0] in (0xC4, 0xC5)
    is_evex = bool(raw_bytes) and raw_bytes[0] == 0x62
    return {
        "vex": is_vex,
        "evex": is_evex,
        "avx512bw": (is_evex and mn in AVX512BW_MNEMONICS) or (mn in AVX512BW_OPMASK_MNEMONICS),
        "avx512dq": (is_evex and mn in AVX512DQ_MNEMONICS) or (mn in AVX512DQ_OPMASK_MNEMONICS),
        "bmi": mn in BMI_MNEMONICS,
        "post_sse2": (not is_vex and not is_evex) and (mn in POST_SSE2_MNEMONICS),
        "vzeroupper": mn == "vzeroupper",
    }


def decoder_self_test() -> None:
    assert classify_insn([0x62, 0xF2, 0x7D, 0x48, 0x00, 0xC1], "vpshufb")["avx512bw"]
    assert classify_insn([0x62, 0xF1, 0x7C, 0x48, 0x56, 0xC1], "vorps")["avx512dq"]
    assert classify_insn([0x62, 0xF3, 0x7D, 0x48, 0x3B, 0xC1, 0x01], "vextracti32x8")["avx512dq"]
    assert classify_insn([0x62, 0xF3, 0x7D, 0x48, 0x3A, 0xC1, 0x01], "vinserti32x8")["avx512dq"]
    assert classify_insn([0xC4, 0xE2, 0x78, 0xF7, 0xC1], "shlx")["bmi"]
    assert INSN_LINE_RE.match("  7c6:\t62 08 ") is None


def analyze_tu(lines: list[str]) -> tuple[dict[str, int], str]:
    counts = {"vex": 0, "evex": 0, "avx512bw": 0, "avx512dq": 0, "bmi": 0, "post_sse2": 0, "vzeroupper": 0}
    for line in lines:
        m = INSN_LINE_RE.match(line)
        if not m:
            continue
        raw_bytes = [int(tok, 16) for tok in m[1].split()]
        insn = m[2].strip().split()
        if not insn:
            continue
        flags = classify_insn(raw_bytes, insn[0].lower())
        for k, v in flags.items():
            if v:
                counts[k] += 1
    return counts, "\n".join(lines)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"BGRA ISA PURITY FAILURE: {message}")


def write_cache_atomic(cache_path: pathlib.Path, payload: dict) -> None:
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(cache_path.parent), prefix=".tmp_isa_")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(payload, f, sort_keys=True)
        os.replace(tmp_name, cache_path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("objdump")
    parser.add_argument("archive")
    parser.add_argument("--cache-dir", default="")
    args = parser.parse_args()

    decoder_self_test()
    cmd = [args.objdump, "-d", args.archive]
    if "llvm" not in pathlib.Path(args.objdump).name.lower():
        cmd = [args.objdump, "-dw", args.archive]
    assembly = subprocess.check_output(cmd, text=True)
    objects: dict[str, list[str]] = {}
    architecture = ""
    current = None
    khasher = hashlib.sha256()
    khasher.update(pathlib.Path(__file__).read_bytes())
    khasher.update(b"\x00")

    for line in assembly.splitlines():
        if "file format" in line:
            match = re.search(r"\b(bgra(?:_sse41|_avx2|_avx512)?)\.cpp\.o(?:bj)?\)?:", line)
            current = objects.setdefault(match[1], []) if match else None
            if match and match[1] == "bgra":
                architecture = line.split("file format", 1)[1]
            if match:
                khasher.update(f"==={match[1]}===\n".encode())
        elif current is not None:
            current.append(line)
            if m := INSN_LINE_RE.match(line):
                raw_hex = " ".join(m[1].split())
                insn = HEX_ADDR_RE.sub("0x?", COMMENT_RE.sub("", m[2]).strip())
                khasher.update(f"{raw_hex}|{insn.lower()}\n".encode())

    khash = khasher.hexdigest()
    cache_dir = args.cache_dir or os.environ.get("DCAPTURE_PROOF_CACHE", "")
    cache_path = pathlib.Path(cache_dir) / f"isa_{khash}.json" if cache_dir else None
    if cache_path and cache_path.is_file():
        try:
            cached = json.loads(cache_path.read_text(encoding="utf-8"))
            if cached.get("status") == "PASS" and cached.get("khash") == khash:
                print(f"[CACHE HIT] K-hash={khash[:16]} (dcapture bgra_isa)")
                return
        except (OSError, json.JSONDecodeError):
            pass

    base_c, base = analyze_tu(objects.get("bgra", []))
    require("baseline_bgra_row" in base and re.search(r"(?<![a-zA-Z_])bgra_row", base) is not None,
            "missing BGRA dispatch object")
    if "aarch64" in architecture or "arm64" in architecture:
        require(re.search(r"\btbl\s+v\d+\.16b", base) is not None, "missing NEON byte shuffle")
        print(f"BGRA ARM64 instruction checks passed (K-hash={khash[:16]})")
        return

    sse41_c, sse41 = analyze_tu(objects.get("bgra_sse41", []))
    avx2_c, avx2 = analyze_tu(objects.get("bgra_avx2", []))
    avx512_c, avx512 = analyze_tu(objects.get("bgra_avx512", []))

    require(base_c["vex"] == 0 and base_c["evex"] == 0 and base_c["post_sse2"] == 0 and base_c["bmi"] == 0,
            "post-SSE2/VEX/EVEX/BMI leaked into baseline bgra")
    require(sse41_c["vex"] == 0 and sse41_c["evex"] == 0 and sse41_c["bmi"] == 0,
            "VEX/EVEX/BMI leaked into bgra_sse41")
    require(re.search(r"\bpshufb\b", sse41) is not None, "missing SSE4.1 pshufb")

    require(avx2_c["evex"] == 0 and avx2_c["avx512bw"] == 0 and avx2_c["avx512dq"] == 0 and avx2_c["bmi"] == 0,
            "EVEX/AVX-512/BMI leaked into bgra_avx2")
    require(re.search(r"\bvpshufb\b.*ymm", avx2) is not None, "missing AVX2 vpshufb")
    require(avx2_c["vzeroupper"] > 0, "bgra_avx2 lacks vzeroupper")

    require(avx512_c["evex"] > 0 and avx512_c["avx512bw"] > 0, "missing AVX-512BW EVEX in bgra_avx512")
    require(avx512_c["avx512dq"] == 0, f"ungated AVX-512DQ leaked into bgra_avx512 ({avx512_c['avx512dq']})")
    require(avx512_c["bmi"] == 0, "BMI leaked into bgra_avx512")
    require(re.search(r"\bvpshufb\b.*zmm", avx512) is not None, "missing AVX-512 ZMM vpshufb")
    require(avx512_c["vzeroupper"] > 0, "bgra_avx512 lacks vzeroupper")

    if cache_path:
        write_cache_atomic(cache_path, {"status": "PASS", "tool": "check_bgra_isa", "khash": khash})
    print(f"BGRA 4-TU strict EVEX BW/DQ instruction checks passed (K-hash={khash[:16]})")


if __name__ == "__main__":
    main()
