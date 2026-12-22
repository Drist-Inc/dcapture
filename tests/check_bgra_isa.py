"""Inspect the actual row objects in a Release archive (GNU or LLVM objdump)."""
import re
import subprocess
import sys

assembly = subprocess.check_output([sys.argv[1], "-d", sys.argv[2]], text=True)
objects = {}
architecture = ""
current = None
for line in assembly.splitlines():
    if "file format" in line:
        match = re.search(r"\b(bgra(?:_avx2)?)\.cpp\.o(?:bj)?\)?:", line)
        current = objects.setdefault(match[1], []) if match else None
        if match and match[1] == "bgra":
            architecture = line.split("file format", 1)[1]
    elif current is not None:
        current.append(line)


def require(condition, message):
    if not condition:
        raise SystemExit(message)


base = "\n".join(objects.get("bgra", []))
require("baseline_bgra_row" in base and re.search(r"(?<![a-zA-Z_])bgra_row", base), "missing BGRA dispatch object")
if "aarch64" in architecture or "arm64" in architecture:
    require(re.search(r"\btbl\s+v\d+\.16b", base), "missing NEON byte shuffle")
else:
    avx = "\n".join(objects.get("bgra_avx2", []))
    require(re.search(r"\bvpshufb\b.*ymm", avx), "missing AVX2 byte shuffle")
    require("vzeroupper" in avx, "AVX2 row lacks vzeroupper")
    # In 64-bit mode C4/C5 are VEX prefixes and 62 is EVEX.
    require(not re.search(r"^\s*[0-9a-f]+:\s+(?:c4|c5|62)\s", base, re.M), "AVX leaked into baseline")
    require(not re.search(r"\b(?:pshufb|pblendw|pblendvb|palignr|pinsrb|pextrb)\b", base),
            "post-SSE2 shuffle in baseline")
    require(not re.search(r"^\s*[0-9a-f]+:\s+62\s", avx, re.M), "EVEX in AVX2 kernel")
print("BGRA instruction checks passed")
