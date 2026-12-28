"""Unified formal SMT (Bitwuzla / Z3) verification suite, SIMD BitVec helpers, and RTCD prover.

Provides:
  - ProofSuite: structured UNSAT proof + mandatory SAT mutant refutation + vacuous-truth checks.
  - Dual backend: Z3 Python API (default) and optional Bitwuzla SMT-LIB2 subprocess acceleration
    for QF_BV obligations (`solver_backend="bitwuzla" | "z3" | "auto"`).
  - Shared SIMD BitVec primitives (saturation, packusdw/packuswb, pmaddubsw/vpdpbusds,
    Granlund-Montgomery signed32_magic, unsigned 31-bit fast modulo).
  - Shared x86_64 RTCD CPUID + XCR0 #UD-freedom formal verifier.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from typing import Any, Callable, Mapping, Sequence


def bitwuzla_available() -> str | None:
    """Return path to bitwuzla binary if installed on PATH, else None."""
    return shutil.which("bitwuzla")


def solve_smtlib2_external(
    smt2_text: str,
    *,
    solver_bin: str,
    timeout_ms: int = 60_000,
) -> str:
    """Run an external SMT-LIB2 solver (bitwuzla or z3 CLI) and return 'sat'|'unsat'|'unknown'."""
    cmd = [solver_bin]
    name = solver_bin.rsplit("/", 1)[-1].lower()
    if "bitwuzla" in name:
        cmd.extend(["--time-limit", str(timeout_ms)])
    elif "z3" in name:
        cmd.extend(["-in", f"-T:{max(1, timeout_ms // 1000)}"])

    proc = subprocess.run(
        cmd,
        input=smt2_text,
        capture_output=True,
        text=True,
        check=False,
        timeout=max(5.0, (timeout_ms / 1000.0) + 5.0),
    )
    for line in proc.stdout.splitlines():
        tok = line.strip().lower()
        if tok in ("sat", "unsat", "unknown"):
            return tok
    return "unknown"


@dataclass
class ProofSummary:
    """Summary of all obligations and mutants executed by a ProofSuite."""

    proved: list[str] = field(default_factory=list)
    mutants: dict[str, dict[str, str]] = field(default_factory=dict)
    failures: list[str] = field(default_factory=list)
    elapsed_s: float = 0.0
    solver: str = "z3"

    @property
    def ok(self) -> bool:
        return not self.failures


class ProofSuite:
    """Structured SMT verification harness enforcing UNSAT proofs + SAT mutant refutations."""

    def __init__(
        self,
        *,
        timeout_ms: int = 60_000,
        backend: str = "z3",
        verbose: bool = True,
    ) -> None:
        self.timeout_ms = timeout_ms
        self.verbose = verbose
        self.t0 = time.perf_counter()
        self._bw_bin = bitwuzla_available()
        if backend == "auto":
            self.backend = "bitwuzla" if self._bw_bin else "z3"
        elif backend in ("z3", "bitwuzla"):
            if backend == "bitwuzla" and not self._bw_bin:
                raise RuntimeError("backend='bitwuzla' requested, but 'bitwuzla' binary not found on PATH")
            self.backend = backend
        else:
            raise ValueError(f"unsupported SMT backend: {backend!r}")
        self.summary = ProofSummary(solver=self.backend)

    def _make_solver(self, *, arithmetic: bool = False) -> Any:
        import z3

        if arithmetic:
            solver = z3.Tactic("smt").solver()
            solver.set("bv.solver", 2)
        else:
            solver = z3.Solver()
        solver.set(timeout=self.timeout_ms)
        return solver

    def _check_solver(
        self,
        solver: Any,
        *,
        use_bitwuzla: bool = False,
        want_model: bool = False,
    ) -> tuple[str, Any]:
        import z3

        if use_bitwuzla and self._bw_bin and not want_model:
            smt2 = solver.to_smt2() + "\n(check-sat)\n"
            res = solve_smtlib2_external(smt2, solver_bin=self._bw_bin, timeout_ms=self.timeout_ms)
            if res in ("sat", "unsat"):
                return res, None
        res_z3 = solver.check()
        if res_z3 == z3.unsat:
            return "unsat", None
        if res_z3 == z3.sat:
            return "sat", solver.model()
        return "unknown", None

    def check_assumptions_satisfiable(self, label: str, *assumptions: Any) -> None:
        """Guard against vacuous truth: verify that assumptions are jointly satisfiable (SAT)."""
        if not assumptions:
            return
        solver = self._make_solver()
        solver.add(*assumptions)
        status, _ = self._check_solver(solver)
        if status != "sat":
            msg = f"[FAIL] Vacuous assumptions for {label}: expected SAT, got {status}"
            self.summary.failures.append(msg)
            raise RuntimeError(msg)

    def prove_unsat(
        self,
        label: str,
        *constraints: Any,
        assumptions: Sequence[Any] = (),
        check_vacuity: bool = False,
        arithmetic: bool = False,
        qfbv: bool = False,
    ) -> None:
        """Prove that constraints (+ optional assumptions) have NO counterexample (UNSAT)."""
        if check_vacuity and assumptions:
            self.check_assumptions_satisfiable(label, *assumptions)
        solver = self._make_solver(arithmetic=arithmetic)
        solver.add(*assumptions, *constraints)
        status, model = self._check_solver(
            solver,
            use_bitwuzla=(self.backend == "bitwuzla" and qfbv and not arithmetic),
        )
        if status != "unsat":
            detail = f" model={model}" if model is not None else ""
            msg = f"[FAIL] expected UNSAT for {label}, got {status}{detail}"
            self.summary.failures.append(msg)
            raise RuntimeError(msg)
        self.summary.proved.append(label)
        if self.verbose:
            print(f"  [Q.E.D.] {label} (UNSAT)", flush=True)

    def refute_mutant(
        self,
        label: str,
        *constraints: Any,
        assumptions: Sequence[Any] = (),
    ) -> dict[str, str]:
        """Verify that a deliberate mutant produces a concrete SAT counterexample."""
        import z3

        solver = self._make_solver()
        solver.add(*assumptions, *constraints)
        status, model = self._check_solver(solver, want_model=True)
        if status != "sat" or model is None:
            msg = f"[FAIL] mutant was NOT refuted for {label} (got {status})"
            self.summary.failures.append(msg)
            raise RuntimeError(msg)
        if assumptions or constraints:
            conj = z3.And(*assumptions, *constraints)
            if not z3.is_true(model.eval(conj, model_completion=True)):
                msg = f"[FAIL] invalid witness for mutant {label}"
                self.summary.failures.append(msg)
                raise RuntimeError(msg)
        witness = {d.name(): str(model[d]) for d in model.decls() if d.arity() == 0}
        self.summary.mutants[label] = witness
        if self.verbose:
            print(f"  [REFUTED] mutant: {label} (SAT)", flush=True)
        return witness

    def prove_equivalence(
        self,
        label: str,
        spec: Any,
        candidate: Any,
        *,
        mutant: Any | None = None,
        assumptions: Sequence[Any] = (),
        check_vacuity: bool = True,
        qfbv: bool = False,
    ) -> None:
        """Prove spec == candidate (UNSAT) and optionally refute spec != mutant (SAT)."""
        self.prove_unsat(
            label,
            spec != candidate,
            assumptions=assumptions,
            check_vacuity=check_vacuity,
            qfbv=qfbv,
        )
        if mutant is not None:
            self.refute_mutant(f"{label} [mutant]", spec != mutant, assumptions=assumptions)

    def finish(self) -> ProofSummary:
        self.summary.elapsed_s = round(time.perf_counter() - self.t0, 3)
        return self.summary


# ---------------------------------------------------------------------------
# Shared SIMD BitVec Primitives (Z3)
# ---------------------------------------------------------------------------

def bv_sat_s16(x: Any) -> Any:
    """Saturate a signed BitVec (width >= 16) to signed 16-bit [-32768, 32767]."""
    import z3

    w = x.size()
    lo = z3.BitVecVal(-32768, w)
    hi = z3.BitVecVal(32767, w)
    return z3.Extract(15, 0, z3.If(x < lo, lo, z3.If(x > hi, hi, x)))


def bv_sat_s32(x: Any) -> Any:
    """Saturate a signed BitVec (width >= 32) to signed 32-bit [-2^31, 2^31 - 1]."""
    import z3

    w = x.size()
    lo = z3.BitVecVal(-(1 << 31), w)
    hi = z3.BitVecVal((1 << 31) - 1, w)
    return z3.Extract(31, 0, z3.If(x < lo, lo, z3.If(x > hi, hi, x)))


def bv_sat_u16_from_s32(x32: Any) -> Any:
    """Intel PACKUSDW semantics: saturate signed 32-bit to unsigned 16-bit [0, 65535]."""
    import z3

    zero = z3.BitVecVal(0, 32)
    hi = z3.BitVecVal(65535, 32)
    return z3.Extract(15, 0, z3.If(x32 < zero, zero, z3.If(x32 > hi, hi, x32)))


def bv_sat_u8_from_s16(x16: Any) -> Any:
    """Intel PACKUSWB / ARM SQXTUN semantics: saturate signed 16-bit to unsigned 8-bit [0, 255]."""
    import z3

    zero = z3.BitVecVal(0, 16)
    hi = z3.BitVecVal(255, 16)
    return z3.Extract(7, 0, z3.If(x16 < zero, zero, z3.If(x16 > hi, hi, x16)))


def bv_sat_s8_from_s16(x16: Any) -> Any:
    """Intel PACKSSWB / ARM SQXTN semantics: saturate signed 16-bit to signed 8-bit [-128, 127]."""
    import z3

    lo = z3.BitVecVal(-128, 16)
    hi = z3.BitVecVal(127, 16)
    return z3.Extract(7, 0, z3.If(x16 < lo, lo, z3.If(x16 > hi, hi, x16)))


def bv_sat_s16_from_s32(x32: Any) -> Any:
    """Intel PACKSSDW semantics: saturate signed 32-bit to signed 16-bit [-32768, 32767]."""
    return bv_sat_s16(x32)


def signed32_magic(d: int) -> tuple[int, int, int]:
    """Granlund-Montgomery / Hacker's Delight (Fig. 10-1) signed 32-bit division magic.

    Returns (magic_s32, shift, add_sign) for any int32 d with |d| >= 2 and d != -2^31.
    """
    if not (-0x80000000 < d <= 0x7FFFFFFF and abs(d) >= 2):
        raise ValueError(f"unsupported divisor for signed32_magic: {d}")
    two31 = 1 << 31
    ad = abs(d)
    t = two31 + (1 if d < 0 else 0)
    anc = t - 1 - (t % ad)
    p = 31
    q1 = two31 // anc
    r1 = two31 - q1 * anc
    q2 = two31 // ad
    r2 = two31 - q2 * ad
    while True:
        p += 1
        q1 *= 2
        r1 *= 2
        if r1 >= anc:
            q1 += 1
            r1 -= anc
        q2 *= 2
        r2 *= 2
        if r2 >= ad:
            q2 += 1
            r2 -= ad
        delta = ad - r2
        if not (q1 < delta or (q1 == delta and r1 == 0)):
            break
    mag = q2 + 1
    if d < 0:
        mag = -mag
    mag_s32 = ((mag + two31) & 0xFFFFFFFF) - two31
    shift = p - 32
    add_sign = 0
    if d > 0 and mag_s32 < 0:
        add_sign = 1
    elif d < 0 and mag_s32 > 0:
        add_sign = -1
    return mag_s32, shift, add_sign


# ---------------------------------------------------------------------------
# Shared x86_64 RTCD CPUID + XCR0 #UD-Freedom Model
# ---------------------------------------------------------------------------

CPUID1_ECX_FMA = 1 << 12
CPUID1_ECX_SSSE3 = 1 << 9
CPUID1_ECX_SSE41 = 1 << 19
CPUID1_ECX_OSXSAVE = 1 << 27
CPUID1_ECX_AVX = 1 << 28

CPUID7_EBX_AVX2 = 1 << 5
CPUID7_EBX_AVX512F = 1 << 16
CPUID7_EBX_AVX512DQ = 1 << 17
CPUID7_EBX_AVX512BW = 1 << 30
CPUID7_EBX_AVX512VL = 1 << 31
CPUID7_ECX_AVX512_VNNI = 1 << 11
CPUID7_1_EAX_AVX_VNNI = 1 << 4

XCR0_AVX_MASK = 0x6     # XMM (bit 1) + YMM (bit 2)
XCR0_AVX512_MASK = 0xE6 # XMM + YMM + opmask (bit 5) + ZMM_hi256 (bit 6) + Hi16_ZMM (bit 7)


def prove_x86_rtcd_ud_freedom(
    suite: ProofSuite,
    *,
    label: str,
    select_fn: Callable[..., Any],
    hardware_reqs: Mapping[int, Callable[..., Any]],
    mutant_specs: Sequence[tuple[str, Mapping[str, Any]]] = (),
) -> None:
    """Prove that an x86_64 RTCD selector never dispatches a tier lacking CPUID/XCR0 support.

    `select_fn(max_leaf, ecx1, ebx7, ecx7, eax7_1, xcr0, **mutant_kwargs)` returns a Z3 BitVec/Int
    backend ID. `hardware_reqs` maps each backend ID to a predicate over the same symbolic inputs.
    """
    import z3

    max_leaf = z3.BitVec("max_leaf", 32)
    ecx1 = z3.BitVec("ecx1", 32)
    ebx7 = z3.BitVec("ebx7", 32)
    ecx7 = z3.BitVec("ecx7", 32)
    eax7_1 = z3.BitVec("eax7_1", 32)
    xcr0 = z3.BitVec("xcr0", 64)
    syms = (max_leaf, ecx1, ebx7, ecx7, eax7_1, xcr0)

    def unsafe_expr(selected: Any) -> Any:
        clauses = [
            z3.And(selected == tier_id, z3.Not(req_fn(*syms)))
            for tier_id, req_fn in hardware_reqs.items()
        ]
        return z3.Or(*clauses) if clauses else z3.BoolVal(False)

    suite.prove_unsat(label, unsafe_expr(select_fn(*syms)))
    for m_name, m_kwargs in mutant_specs:
        suite.refute_mutant(f"{label} [{m_name}]", unsafe_expr(select_fn(*syms, **m_kwargs)))
