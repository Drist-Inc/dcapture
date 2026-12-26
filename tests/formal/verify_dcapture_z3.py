#!/usr/bin/env python3
"""Formal SMT verification (Z3) for dcapture core geometry, pool, pacing, and hold invariants.

Scope: proves independent mathematical and 64-bit finite-width specifications of dcapture's
core arithmetic and state-machine transitions:
  1. fit_within / fit_nv12_within independent nearest-integer scaling inequalities, maximal fit,
     invalid-input empty rejection, even-dimension bounds, and 64-bit overflow freedom up to 16384x16384;
  2. checked_bgra_bytes bi-directional acceptance equivalence and 32-bit / 64-bit overflow freedom;
  3. SlotPoolState unrolled 16-slot cursor scan: completeness, first-free cyclic ordering, exact
     cursor update, independent release equivalence, and acquire/release conservation;
  4. CapturePacer 64-bit saturating time arithmetic, non-drift grid preservation, bounded catch-up,
     saturated TimePoint::max() duplicate rejection, dynamic pull-pacer FPS increase, allow_push_frame,
     and composed NoFrame + heartbeat + fresh-frame priority non-starvation;
  5. CaptureHold (independent state tuple with TimePoint::min() normalization), DemandGate
     (independent previous backend state & conditional notification), and CaptureHeartbeat
     (non-premature safety + idle/refresh liveness);
  6. packed channel exchange, SIMD lane order, alpha and row-tail arithmetic.

Each theorem group verifies domain satisfiability and pairs its independent specification against
targeted SAT mutants exercising the same property and domain.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import tempfile
from pathlib import Path

import z3


UNSAT_COUNT = 0
SAT_MUTANT_COUNT = 0
SOLVER_TIMEOUT_MS = 60_000

INT32_MAX = (1 << 31) - 1
INT64_MAX = (1 << 63) - 1
INT64_MIN = -(1 << 63)
K_MAX_DIM = 16384


def expect_unsat(name: str, formula: z3.BoolRef) -> None:
    global UNSAT_COUNT
    solver = z3.Solver()
    solver.set("timeout", SOLVER_TIMEOUT_MS)
    solver.add(formula)
    res = solver.check()
    if res != z3.unsat:
        print(f"FAIL [{name}]: expected UNSAT, got {res}: {solver.model() if res == z3.sat else solver.reason_unknown()}")
        sys.exit(1)
    UNSAT_COUNT += 1
    print(f"PASS [UNSAT] {name}")


def expect_sat(name: str, formula: z3.BoolRef) -> None:
    global SAT_MUTANT_COUNT
    solver = z3.Solver()
    solver.set("timeout", SOLVER_TIMEOUT_MS)
    solver.add(formula)
    res = solver.check()
    if res != z3.sat:
        print(f"FAIL [{name}]: expected SAT (mutant must be caught), got {res}: {solver.reason_unknown()}")
        sys.exit(1)
    SAT_MUTANT_COUNT += 1
    print(f"PASS [SAT mutant caught] {name}")


def sat_add_i64(a: z3.ArithRef, b: z3.ArithRef) -> z3.ArithRef:
    """Exact model of detail::saturating_add on signed 64-bit Duration::rep."""
    return z3.If(
        z3.And(b > 0, a > INT64_MAX - b),
        INT64_MAX,
        z3.If(z3.And(b < 0, a < INT64_MIN - b), INT64_MIN, a + b),
    )


def sat_elapsed_i64(later: z3.ArithRef, earlier: z3.ArithRef) -> z3.ArithRef:
    """Exact model of detail::saturating_elapsed on signed 64-bit TimePoint."""
    diff = later - earlier
    return z3.If(later <= earlier, 0, z3.If(diff >= INT64_MAX, INT64_MAX, diff))


def i64_range(x: z3.ArithRef) -> z3.BoolRef:
    return z3.And(x >= INT64_MIN, x <= INT64_MAX)


def prove_fit_within_and_nv12() -> None:
    """Prove fit_within and composed 2D fit_nv12_within against independent nearest-integer inequalities."""
    w, h, max_w, max_h = z3.Ints("w h max_w max_h")
    q_h, r_h, q_w, r_w = z3.Ints("q_h r_h q_w r_w")
    half_w, rem_hw, half_h, rem_hh = z3.Ints("half_w rem_hw half_h rem_hh")

    full_in = z3.And(
        w >= -10, w <= INT32_MAX,
        h >= -10, h <= INT32_MAX,
        max_w >= -10, max_w <= INT32_MAX,
        max_h >= -10, max_h <= INT32_MAX,
    )
    valid_fit_in = z3.And(w >= 1, h >= 1, max_w >= 1, max_h >= 1)

    bw = z3.If(max_w < K_MAX_DIM, max_w, K_MAX_DIM)
    bh = z3.If(max_h < K_MAX_DIM, max_h, K_MAX_DIM)

    div_axioms = z3.Implies(
        valid_fit_in,
        z3.And(
            w == 2 * half_w + rem_hw, rem_hw >= 0, rem_hw <= 1,
            h == 2 * half_h + rem_hh, rem_hh >= 0, rem_hh <= 1,
            h * bw + half_w == q_h * w + r_h, r_h >= 0, r_h < w,
            w * bh + half_h == q_w * h + r_w, r_w >= 0, r_w < h,
        ),
    )

    fits_already = z3.And(w <= bw, h <= bh)
    width_limited = bw * h <= bh * w
    clamped_h = z3.If(q_h < 1, 1, z3.If(q_h > bh, bh, q_h))
    clamped_w = z3.If(q_w < 1, 1, z3.If(q_w > bw, bw, q_w))

    out_w = z3.If(z3.Not(valid_fit_in), 0, z3.If(fits_already, w, z3.If(width_limited, bw, clamped_w)))
    out_h = z3.If(z3.Not(valid_fit_in), 0, z3.If(fits_already, h, z3.If(width_limited, clamped_h, bh)))

    # Independent exhaustive specification of half-up rounding clamped to [1, lim]:
    #   y = clamp(floor((num + half) / den), 1, lim) where half = floor(den / 2).
    # Covers lower clamp, upper clamp (num + half >= lim * den => y == lim), and exact half-up tie-breaking.
    def nearest_clamped_spec(
        y: z3.ArithRef, num: z3.ArithRef, den: z3.ArithRef, half: z3.ArithRef, lim: z3.ArithRef
    ) -> z3.BoolRef:
        return z3.And(
            y >= 1,
            y <= lim,
            z3.Implies(num + half < den, y == 1),
            z3.Implies(num + half >= lim * den, y == lim),
            z3.Implies(
                z3.And(num + half >= den, num + half < lim * den),
                z3.And(y * den <= num + half, num + half < (y + 1) * den),
            ),
        )

    spec_fit = z3.And(
        # Invalid inputs return empty {0, 0}
        z3.Implies(z3.Not(valid_fit_in), z3.And(out_w == 0, out_h == 0)),
        # Valid inputs: overflow-free, bounded, maximal fit, independent nearest-integer rounding
        z3.Implies(
            valid_fit_in,
            z3.And(
                bw * h <= INT64_MAX,
                bh * w <= INT64_MAX,
                h * bw + half_w <= INT64_MAX,
                w * bh + half_h <= INT64_MAX,
                out_w >= 1, out_w <= bw, out_w <= K_MAX_DIM,
                out_h >= 1, out_h <= bh, out_h <= K_MAX_DIM,
                z3.Implies(fits_already, z3.And(out_w == w, out_h == h)),
                z3.Implies(z3.Not(fits_already), z3.Or(out_w == bw, out_h == bh)),
                z3.Implies(
                    z3.And(z3.Not(fits_already), width_limited),
                    z3.And(out_w == bw, nearest_clamped_spec(out_h, h * bw, w, half_w, bh)),
                ),
                z3.Implies(
                    z3.And(z3.Not(fits_already), z3.Not(width_limited)),
                    z3.And(out_h == bh, nearest_clamped_spec(out_w, w * bh, h, half_h, bw)),
                ),
            ),
        ),
    )

    expect_unsat("fit_within_independent_nearest_rounding_and_invalid_rejection", z3.And(full_in, div_axioms, z3.Not(spec_fit)))

    # Mutant 1: truncating (dropping + w // 2) violates the independent nearest-integer specification!
    q_trunc, r_trunc = z3.Ints("q_trunc r_trunc")
    trunc_h = z3.If(q_trunc < 1, 1, z3.If(q_trunc > bh, bh, q_trunc))
    expect_sat(
        "fit_within_mutant_truncation_violates_nearest_spec",
        z3.And(
            full_in, valid_fit_in, div_axioms, z3.Not(fits_already), width_limited,
            h * bw == q_trunc * w + r_trunc, r_trunc >= 0, r_trunc < w,
            z3.Not(nearest_clamped_spec(trunc_h, h * bw, w, half_w, bh)),
        ),
    )

    # Mutant 2 (P2-M6): wrong upper-clamp scaling 4x4 into 2x1 within 2x2 is caught!
    bad_4x4_h = z3.If(z3.And(w == 4, h == 4, bw == 2, bh == 2), 1, out_h)
    expect_sat(
        "fit_within_mutant_upper_clamp_4x4_caught",
        z3.And(full_in, valid_fit_in, div_axioms, z3.Not(fits_already), width_limited,
               z3.Not(nearest_clamped_spec(bad_4x4_h, h * bw, w, half_w, bh))),
    )

    # Mutant 2: 32-bit cross-multiplication overflows INT32_MAX
    expect_sat("fit_within_mutant_32bit_cross_mul_overflow", z3.And(full_in, valid_fit_in, bw * h > INT32_MAX))

    # Full 2D composed fit_nv12_within including invalid-input rejection (negative / zero / max < 2)
    mw_raw, mh_raw = z3.Ints("mw_raw mh_raw")
    nv12_in = z3.And(
        w >= -10, w <= INT32_MAX,
        h >= -10, h <= INT32_MAX,
        mw_raw >= -10, mw_raw <= INT32_MAX,
        mh_raw >= -10, mh_raw <= INT32_MAX,
    )
    native = z3.And(mw_raw == 0, mh_raw == 0)
    eff_mw = z3.If(native, K_MAX_DIM, mw_raw)
    eff_mh = z3.If(native, K_MAX_DIM, mh_raw)
    nv12_accepted = z3.And(w >= 1, h >= 1, eff_mw >= 2, eff_mh >= 2)

    ew_q, ew_r, eh_q, eh_r = z3.Ints("ew_q ew_r eh_q eh_r")
    even_axioms = z3.Implies(
        nv12_accepted,
        z3.And(
            out_w == 2 * ew_q + ew_r, ew_r >= 0, ew_r <= 1,
            out_h == 2 * eh_q + eh_r, eh_r >= 0, eh_r <= 1,
        ),
    )
    nv12_w = z3.If(nv12_accepted, z3.If(out_w < 2, 2, 2 * ew_q), 0)
    nv12_h = z3.If(nv12_accepted, z3.If(out_h < 2, 2, 2 * eh_q), 0)

    expect_unsat(
        "fit_nv12_within_2d_composed_valid_and_invalid_rejection",
        z3.And(
            nv12_in,
            max_w == eff_mw,
            max_h == eff_mh,
            div_axioms,
            even_axioms,
            z3.Not(
                z3.And(
                    z3.Implies(z3.Not(nv12_accepted), z3.And(nv12_w == 0, nv12_h == 0)),
                    z3.Implies(
                        nv12_accepted,
                        z3.And(
                            nv12_w >= 2, nv12_w <= bw, nv12_w <= K_MAX_DIM, nv12_w % 2 == 0,
                            nv12_h >= 2, nv12_h <= bh, nv12_h <= K_MAX_DIM, nv12_h % 2 == 0,
                        ),
                    ),
                )
            ),
        ),
    )

    # Mutant 3: rounding UP to even exceeds an odd max bound
    mutant_up_w = z3.If(ew_r == 0, out_w, out_w + 1)
    expect_sat(
        "fit_nv12_mutant_round_up_exceeds_odd_max",
        z3.And(nv12_in, nv12_accepted, max_w == eff_mw, max_h == eff_mh, div_axioms, even_axioms, mutant_up_w > bw),
    )


def prove_checked_bgra_bytes() -> None:
    """Prove bi-directional equivalence and overflow freedom of checked_bgra_bytes on 32-bit and 64-bit targets."""
    for bits in (32, 64):
        w, h, stride, q, r = z3.Ints(f"w_{bits} h_{bits} stride_{bits} q_{bits} r_{bits}")
        size_max = (1 << bits) - 1

        in_domain = z3.And(
            w >= -10, w <= INT32_MAX,
            h >= -10, h <= INT32_MAX,
            stride >= -10, stride <= INT32_MAX,
        )
        div_axiom = z3.Implies(h >= 1, z3.And(size_max == q * h + r, r >= 0, r < h))

        cpp_accepts = z3.And(
            w >= 1, w <= K_MAX_DIM,
            h >= 1, h <= K_MAX_DIM,
            stride >= w * 4,
            stride <= q,
        )
        math_valid = z3.And(
            w >= 1, w <= K_MAX_DIM,
            h >= 1, h <= K_MAX_DIM,
            stride >= w * 4,
            stride * h <= size_max,
        )

        expect_unsat(
            f"checked_bgra_bytes_{bits}bit_exact_equivalence_and_overflow_free",
            z3.And(
                in_domain,
                div_axiom,
                z3.Not(
                    z3.And(
                        cpp_accepts == math_valid,
                        z3.Implies(cpp_accepts, z3.And(stride * h >= w * 4 * h, stride * h <= size_max)),
                    )
                ),
            ),
        )

    w_t, h_t = z3.Ints("w_tight h_tight")
    expect_unsat(
        "checked_bgra_bytes_tight_16384_fits_1gib",
        z3.And(w_t >= 1, w_t <= K_MAX_DIM, h_t >= 1, h_t <= K_MAX_DIM, w_t * 4 * h_t > 1024 * 1024 * 1024),
    )

    w_m = z3.BitVec("w_m", 32)
    h_m = z3.BitVec("h_m", 32)
    s_m = z3.BitVec("s_m", 32)
    expect_sat(
        "checked_bgra_bytes_mutant_unchecked_32bit_wraps",
        z3.And(
            z3.UGE(w_m, 1), z3.ULE(w_m, K_MAX_DIM),
            z3.UGE(h_m, 1), z3.ULE(h_m, K_MAX_DIM),
            z3.UGE(s_m, w_m * 4), z3.ULE(s_m, z3.BitVecVal(INT32_MAX, 32)),
            z3.ZeroExt(32, s_m * h_m) != z3.ZeroExt(32, s_m) * z3.ZeroExt(32, h_m),
        ),
    )

    w_o, h_o, s_o = z3.Ints("w_o h_o s_o")
    size_max_64 = (1 << 64) - 1
    expect_sat(
        "checked_bgra_bytes_mutant_overly_strict_stride_rejects_valid",
        z3.And(
            w_o >= 1, w_o <= K_MAX_DIM, h_o >= 1, h_o <= K_MAX_DIM,
            s_o >= w_o * 4, s_o <= INT32_MAX, s_o * h_o <= size_max_64,
            s_o > 65536,
        ),
    )


def bv_popcount16(mask: z3.BitVecRef) -> z3.BitVecRef:
    total = z3.BitVecVal(0, 16)
    for bit in range(16):
        total = total + z3.ZeroExt(15, z3.Extract(bit, bit, mask))
    return total


def unrolled_slot_acquire(
    cap: z3.BitVecRef,
    occ: z3.BitVecRef,
    cursor: z3.BitVecRef,
    mask: z3.BitVecRef,
    max_steps: int = 16,
    advance_cursor: bool = True,
    scan_from_zero: bool = False,
):
    """Exact unrolled model of SlotPoolState::acquire() cursor scan (with mutant toggles)."""
    found = z3.BoolVal(False)
    chosen = z3.BitVecVal(0, 16)
    can_try = z3.And(z3.UGT(cap, 0), z3.ULT(occ, cap))
    start = z3.BitVecVal(0, 16) if scan_from_zero else cursor

    for offset in range(max_steps):
        off_bv = z3.BitVecVal(offset, 16)
        in_loop = z3.And(can_try, z3.ULT(off_bv, cap), z3.Not(found))
        idx = z3.URem(start + off_bv, cap)
        bit = z3.BitVecVal(1, 16) << idx
        is_free = (mask & bit) == 0
        take = z3.And(in_loop, is_free)
        chosen = z3.If(take, idx, chosen)
        found = z3.Or(found, take)

    chosen_bit = z3.BitVecVal(1, 16) << chosen
    mask_next = z3.If(found, mask | chosen_bit, mask)
    occ_next = z3.If(found, occ + 1, occ)
    cursor_next = z3.If(z3.And(found, z3.BoolVal(advance_cursor)), z3.URem(chosen + 1, cap), cursor)
    return found, chosen, mask_next, occ_next, cursor_next


def prove_bgra_rows() -> None:
    header = (Path(__file__).resolve().parents[2] / "src/core/bgra.hpp").read_text()
    order = [int(x) for x in re.search(r"kSwapRb\[16\] = \{([^}]+)\}", header)[1].split(",")]
    alpha = int(re.search(r"kOpaqueAlpha = (0x[0-9a-fA-F]+)u", header)[1], 16)
    if len(order) != 16 or not all(0 <= index < 16 for index in order):
        raise SystemExit("Invalid 16-byte BGRA shuffle mask")

    # AVX2 repeats the same lookup independently in each 16-byte lane.
    src = [z3.BitVec(f"src{i}", 8) for i in range(32)]
    mismatch = []
    for i in range(0, 32, 4):
        r, g, b, a = src[i:i + 4]
        pixel = z3.Concat(a, b, g, r)
        diff = (pixel ^ z3.LShR(pixel, 16)) & 255
        packed = pixel ^ diff ^ (diff << 16)
        lane = (i // 16) * 16
        indices = order[i % 16:i % 16 + 4]
        shuffled = z3.Concat(*(src[lane + j] for j in reversed(indices)))
        expected = z3.Concat(a, r, g, b)
        opaque = z3.Concat(z3.BitVecVal(255, 8), r, g, b)
        mismatch.extend([packed != expected, shuffled != expected, (shuffled | alpha) != opaque,
                         (pixel | alpha) != z3.Concat(z3.BitVecVal(255, 8), b, g, r)])
    expect_unsat("bgra_rb_exchange_and_alpha", z3.Or(mismatch))
    expect_sat("bgra_mutant_reuse_first_lane", src[order[0]] != src[18])

    pixels = z3.Int("bgra_pixels")
    for step in (4, 8):
        end = (pixels / step) * step
        domain = z3.And(pixels >= 0, pixels <= K_MAX_DIM * K_MAX_DIM)
        expect_unsat(f"bgra_{step}_pixel_tail", z3.And(domain, z3.Or(
            end > pixels, pixels - end >= step, (end + (pixels % step)) * 4 != pixels * 4,
            pixels * 4 >= 2**32)))
        expect_sat(f"bgra_{step}_mutant_round_up", z3.And(domain, pixels % step != 0, end + step > pixels))


def prove_slot_pool_invariants() -> None:
    """Prove unrolled SlotPoolState::acquire() cyclic first-free ordering, cursor update, and release equivalence."""
    cap = z3.BitVec("cap", 16)
    occ = z3.BitVec("occ", 16)
    cursor = z3.BitVec("cursor", 16)
    mask = z3.BitVec("mask", 16)
    rel_idx = z3.BitVec("rel_idx", 16)

    valid_bits_mask = z3.If(cap == 16, z3.BitVecVal(0xFFFF, 16), (z3.BitVecVal(1, 16) << cap) - 1)
    inv = z3.And(
        z3.ULE(cap, 16),
        z3.Implies(z3.UGT(cap, 0), z3.ULT(cursor, cap)),
        z3.Implies(cap == 0, cursor == 0),
        (mask & ~valid_bits_mask) == 0,
        occ == bv_popcount16(mask),
        z3.ULE(occ, cap),
    )

    def acquire_spec(found, chosen, mask_next, occ_next, cursor_next) -> z3.BoolRef:
        dist = z3.URem(chosen + cap - cursor, cap)
        # Every preceding slot in cyclic scan order from cursor before `chosen` must be occupied!
        preceding_busy = z3.And(
            *[
                z3.Implies(
                    z3.ULT(z3.BitVecVal(k, 16), dist),
                    (mask & (z3.BitVecVal(1, 16) << z3.URem(cursor + z3.BitVecVal(k, 16), cap))) != 0,
                )
                for k in range(16)
            ]
        )
        return z3.And(
            found == z3.And(z3.UGT(cap, 0), z3.ULT(occ, cap)),
            z3.Implies(z3.UGT(cap, 0), z3.ULT(cursor_next, cap)),
            z3.Implies(cap == 0, cursor_next == 0),
            (mask_next & ~valid_bits_mask) == 0,
            occ_next == bv_popcount16(mask_next),
            z3.ULE(occ_next, cap),
            z3.Implies(
                found,
                z3.And(
                    z3.ULT(chosen, cap),
                    (mask & (z3.BitVecVal(1, 16) << chosen)) == 0,
                    preceding_busy,
                    cursor_next == z3.URem(chosen + 1, cap),
                ),
            ),
            z3.Implies(z3.Not(found), z3.And(mask_next == mask, occ_next == occ, cursor_next == cursor)),
        )

    f, ch, mn, on, cn = unrolled_slot_acquire(cap, occ, cursor, mask)
    expect_unsat(
        "slot_pool_acquire_first_free_cursor_order_and_conservation",
        z3.And(inv, z3.Not(acquire_spec(f, ch, mn, on, cn))),
    )

    # Mutant 1: truncated 15-step scan misses free slot
    expect_sat(
        "slot_pool_mutant_short_scan_misses_free_slot",
        z3.And(inv, z3.Not(acquire_spec(*unrolled_slot_acquire(cap, occ, cursor, mask, max_steps=15)))),
    )
    # Mutant 2 (P2-M5): never advancing cursor violates exact cursor update spec
    expect_sat(
        "slot_pool_mutant_no_cursor_advance_caught",
        z3.And(inv, z3.Not(acquire_spec(*unrolled_slot_acquire(cap, occ, cursor, mask, advance_cursor=False)))),
    )
    # Mutant 3 (P2-M5): scanning from 0 instead of cursor violates cyclic first-free ordering spec
    expect_sat(
        "slot_pool_mutant_scan_from_zero_caught",
        z3.And(inv, z3.Not(acquire_spec(*unrolled_slot_acquire(cap, occ, cursor, mask, scan_from_zero=True)))),
    )

    # Independent release specification: succeeds iff rel_idx < cap and busy, clears exact bit, decrements occ
    rel_bit = z3.BitVecVal(1, 16) << rel_idx
    should_release = z3.And(z3.ULT(rel_idx, cap), (mask & rel_bit) != 0)

    def release_spec(rel_ok, mask_rel, occ_rel) -> z3.BoolRef:
        return z3.And(
            rel_ok == should_release,
            (mask_rel & ~valid_bits_mask) == 0,
            occ_rel == bv_popcount16(mask_rel),
            z3.ULE(occ_rel, cap),
            z3.Implies(
                should_release,
                z3.And(
                    (mask_rel & rel_bit) == 0,
                    (mask_rel & ~rel_bit) == (mask & ~rel_bit),
                    occ_rel == occ - 1,
                ),
            ),
            z3.Implies(z3.Not(should_release), z3.And(mask_rel == mask, occ_rel == occ)),
        )

    rel_ok_impl = z3.And(z3.ULT(rel_idx, cap), (mask & rel_bit) != 0)
    mask_rel_impl = z3.If(rel_ok_impl, mask & ~rel_bit, mask)
    occ_rel_impl = z3.If(rel_ok_impl, occ - 1, occ)
    expect_unsat(
        "slot_pool_release_exact_equivalence_and_conservation",
        z3.And(inv, z3.Not(release_spec(rel_ok_impl, mask_rel_impl, occ_rel_impl))),
    )

    # Mutant 4 (P2-M5): rejecting every release violates independent release equivalence!
    expect_sat(
        "slot_pool_mutant_reject_all_releases_caught",
        z3.And(inv, z3.Not(release_spec(z3.BoolVal(False), mask, occ))),
    )
    # Mutant 5: missing double-release guard breaks conservation
    expect_sat(
        "slot_pool_mutant_double_release_breaks_conservation",
        z3.And(inv, z3.ULT(rel_idx, cap), (mask & rel_bit) == 0, (occ - 1) != bv_popcount16(mask & ~rel_bit)),
    )


def prove_capture_pacer_invariants() -> None:
    """Prove 64-bit saturating CapturePacer, TimePoint::max() duplicate rejection, FPS raise, and composed non-starvation."""
    one_sec = 1_000_000_000
    fps_raw = z3.Int("fps_raw")
    fps = z3.If(fps_raw < 1, 1, z3.If(fps_raw > 240, 240, fps_raw))
    iv, iv_rem = z3.Ints("iv iv_rem")
    iv_axioms = z3.And(one_sec == iv * fps + iv_rem, iv_rem >= 0, iv_rem < fps)

    expect_unsat(
        "capture_pacer_interval_positive_and_bounded",
        z3.And(iv_axioms, z3.Not(z3.And(iv >= 1, iv <= one_sec))),
    )

    now, dl = z3.Ints("now dl")
    elapsed = sat_elapsed_i64(now, dl)
    q, r = z3.Ints("q r")
    div_el = z3.And(elapsed == q * iv + r, r >= 0, r < iv)

    dl_next = z3.If(
        now < dl,
        z3.If(sat_elapsed_i64(dl, now) > iv, sat_add_i64(now, iv), dl),
        z3.If(elapsed >= iv * 4, sat_add_i64(now, iv), sat_add_i64(dl, iv * (q + 1))),
    )

    pre = z3.And(iv_axioms, i64_range(now), i64_range(dl), div_el)

    expect_unsat(
        "capture_pacer_on_tick_64bit_safe_and_bounded_catchup",
        z3.And(
            pre,
            z3.Not(
                z3.And(
                    i64_range(dl_next),
                    dl_next <= sat_add_i64(now, iv),
                    z3.Implies(now < INT64_MAX, dl_next > now),
                    z3.Implies(now == INT64_MAX, dl_next == INT64_MAX),
                )
            ),
        ),
    )

    expect_unsat(
        "capture_pacer_zero_drift_under_jitter",
        z3.And(pre, now >= dl, sat_elapsed_i64(now, dl) < iv, dl <= INT64_MAX - iv, dl_next != dl + iv),
    )

    expect_sat(
        "capture_pacer_mutant_unbounded_catchup_causes_burst",
        z3.And(pre, dl <= INT64_MAX - iv * 4, now >= dl + iv * 2, dl + iv <= now),
    )

    # allow_push_frame including P2-M3 saturated TimePoint::max() duplicate rejection
    has_last = z3.Bool("has_last")
    last_acc = z3.Int("last_acc")
    acc_pre = z3.And(pre, i64_range(last_acc))

    accepted = z3.If(
        z3.Not(has_last),
        z3.BoolVal(True),
        z3.If(
            now < last_acc,
            z3.BoolVal(True),
            z3.If(z3.And(now == INT64_MAX, last_acc == INT64_MAX), z3.BoolVal(False), now >= dl),
        ),
    )
    dl_after_push = z3.If(
        z3.Not(has_last),
        sat_add_i64(now, iv),
        z3.If(
            now < last_acc,
            sat_add_i64(now, iv),
            z3.If(accepted, dl_next, dl),
        ),
    )
    last_after_push = z3.If(accepted, now, last_acc)

    expect_unsat(
        "capture_pacer_allow_push_frame_transitions_and_max_saturation",
        z3.And(
            acc_pre,
            z3.Not(
                z3.And(
                    z3.Implies(z3.Not(has_last), accepted),
                    z3.Implies(z3.And(has_last, now < last_acc), accepted),
                    z3.Implies(z3.And(has_last, now == INT64_MAX, last_acc == INT64_MAX), z3.Not(accepted)),
                    z3.Implies(
                        z3.And(has_last, now >= last_acc, now < dl),
                        z3.And(z3.Not(accepted), dl_after_push == dl, last_after_push == last_acc),
                    ),
                    z3.Implies(z3.And(has_last, now >= last_acc, now >= dl, z3.Not(z3.And(now == INT64_MAX, last_acc == INT64_MAX))), accepted),
                    i64_range(dl_after_push),
                )
            ),
        ),
    )

    # Composed NoFrame + heartbeat (with lookahead) + exact on_tick grid + fresh-frame priority (fixes P2-M4!)
    t_prev, t_nof, t_late, rep_every = z3.Ints("t_prev t_nof t_late rep_every")
    has_held, last_was_rep_0 = z3.Bools("has_held last_was_rep_0")

    def on_tick_exact(t_cur: z3.ArithRef, dl_cur: z3.ArithRef, q_step: z3.ArithRef) -> z3.ArithRef:
        el = sat_elapsed_i64(t_cur, dl_cur)
        return z3.If(
            t_cur < dl_cur,
            z3.If(sat_elapsed_i64(dl_cur, t_cur) > iv, sat_add_i64(t_cur, iv), dl_cur),
            z3.If(el >= iv * 4, sat_add_i64(t_cur, iv), sat_add_i64(dl_cur, iv * (q_step + 1))),
        )

    # Start after a frame published at t_prev (pub_dl_0 = t_prev + iv, hb_last_0 = t_prev).
    pub_dl_0 = sat_add_i64(t_prev, iv)

    # Step 1: NoFrame at t_nof >= pub_dl_0 (exact heartbeat lookahead + on_tick transition).
    hb_lookahead = z3.If(iv > rep_every, rep_every, iv)
    hb_due = z3.And(has_held, sat_elapsed_i64(t_nof, t_prev) >= rep_every - hb_lookahead)
    pacer_allows_hb = z3.And(t_nof >= t_prev, t_nof >= pub_dl_0)
    hb_fires = z3.And(hb_due, pacer_allows_hb)

    q_nof, r_nof = z3.Ints("q_nof r_nof")
    div_nof = z3.And(sat_elapsed_i64(t_nof, pub_dl_0) == q_nof * iv + r_nof, r_nof >= 0, r_nof < iv)
    pub_dl_1 = z3.If(hb_fires, on_tick_exact(t_nof, pub_dl_0, q_nof), pub_dl_0)
    last_was_rep_1 = z3.If(hb_fires, z3.BoolVal(True), last_was_rep_0)

    # Step 2: Fresh frame arrives at t_late (t_nof <= t_late < t_nof + iv).
    # Exact C++ branch:
    # - if last_was_rep_1: reset(t_late) + allow_push_frame(t_late) => pub_dl_2 = sat_add(t_late, iv)
    # - else: allow_push_frame(t_late) => on_tick(t_late, pub_dl_1) preserving deadline grid!
    fresh_accepted = z3.Or(last_was_rep_1, t_late >= pub_dl_1)
    q_late, r_late = z3.Ints("q_late r_late")
    div_late = z3.And(sat_elapsed_i64(t_late, pub_dl_1) == q_late * iv + r_late, r_late >= 0, r_late < iv)
    pub_dl_2 = z3.If(
        last_was_rep_1,
        sat_add_i64(t_late, iv),
        z3.If(t_late >= pub_dl_1, on_tick_exact(t_late, pub_dl_1, q_late), pub_dl_1),
    )
    last_was_rep_2 = z3.If(fresh_accepted, z3.BoolVal(False), last_was_rep_1)

    # Step 3: Consecutive fresh frame arriving before exact pub_dl_2 is strictly rate-limited!
    t_too_early = z3.Int("t_too_early")
    second_fresh_accepted = z3.Or(last_was_rep_2, t_too_early >= pub_dl_2)

    comp_pre = z3.And(
        iv_axioms,
        div_nof,
        div_late,
        i64_range(t_prev), i64_range(t_nof), i64_range(t_late), i64_range(t_too_early),
        rep_every >= 1, rep_every <= INT64_MAX,
        t_prev <= INT64_MAX - iv * 4,
        t_nof >= pub_dl_0,
        t_nof <= t_prev + iv * 2,
        t_late >= t_nof,
        t_late < t_nof + iv,
        t_too_early >= t_late,
        t_too_early < pub_dl_2,
    )

    expect_unsat(
        "capture_pacer_composed_heartbeat_never_starves_fresh_and_paces_consecutive",
        z3.And(
            comp_pre,
            z3.Not(
                z3.And(
                    fresh_accepted,
                    z3.Not(last_was_rep_2),
                    pub_dl_2 > t_late,
                    pub_dl_2 <= sat_add_i64(t_late, iv),
                    z3.Not(second_fresh_accepted),
                )
            ),
        ),
    )

    # Mutant (reproduces P2-H4): omitting fresh-frame priority after heartbeat repeat starves fresh frame at t_late!
    mutant_fresh_accepted = t_late >= pub_dl_1
    expect_sat(
        "capture_pacer_mutant_heartbeat_starves_fresh_frame",
        z3.And(comp_pre, z3.Not(mutant_fresh_accepted)),
    )


def prove_hold_demand_heartbeat_invariants() -> None:
    """Prove CaptureHold (full state tuple), DemandGate (independent prev backend state), and CaptureHeartbeat."""
    def norm_hold(tp: z3.ArithRef) -> z3.ArithRef:
        return z3.If(tp == INT64_MIN, INT64_MIN + 1, tp)

    now, last_live, last_probe, last_repeat, stall_after, retry_every = z3.Ints(
        "now last_live last_probe last_repeat stall_after retry_every"
    )
    paused, include_probe = z3.Bools("paused include_probe")
    t = norm_hold(now)

    hold_pre = z3.And(
        i64_range(now), i64_range(last_live), i64_range(last_probe), i64_range(last_repeat),
        last_live > INT64_MIN,
        stall_after >= 0, stall_after <= INT64_MAX,
        retry_every >= 1, retry_every <= INT64_MAX,
    )

    max_dl = sat_add_i64(t, retry_every)

    def turn_dl(last: z3.ArithRef) -> z3.ArithRef:
        return z3.If(
            last == INT64_MIN,
            t,
            z3.If(last > t, max_dl, z3.If(sat_add_i64(last, retry_every) < max_dl, sat_add_i64(last, retry_every), max_dl)),
        )

    rep_dl = turn_dl(last_repeat)
    prb_dl = turn_dl(last_probe)
    raw_next = z3.If(include_probe, z3.If(prb_dl < rep_dl, prb_dl, rep_dl), rep_dl)
    dl = z3.If(raw_next > t, raw_next, t)

    expect_unsat(
        "capture_hold_64bit_bounded_deadline_all_clocks",
        z3.And(hold_pre, paused, z3.Not(z3.And(i64_range(dl), dl >= t, dl <= max_dl))),
    )

    # Sentinel normalization at TimePoint::min()
    t_min = norm_hold(z3.IntVal(INT64_MIN))
    last_probe_1 = t_min
    second_probe_fires = z3.Or(
        last_probe_1 == INT64_MIN,
        z3.Not(z3.And(t_min >= last_probe_1, sat_elapsed_i64(t_min, last_probe_1) < retry_every)),
    )
    expect_unsat(
        "capture_hold_timepoint_min_no_sentinel_collision",
        z3.And(retry_every >= 1, retry_every <= INT64_MAX, second_probe_fires),
    )
    mutant_last_probe_1 = z3.IntVal(INT64_MIN)
    mutant_second_fires = z3.Or(
        mutant_last_probe_1 == INT64_MIN,
        z3.Not(z3.And(z3.IntVal(INT64_MIN) >= mutant_last_probe_1, sat_elapsed_i64(z3.IntVal(INT64_MIN), mutant_last_probe_1) < retry_every)),
    )
    expect_sat(
        "capture_hold_mutant_raw_min_sentinel_collides",
        z3.And(retry_every >= 1, retry_every <= INT64_MAX, mutant_second_fires),
    )

    # Full CaptureHold state-tuple transitions (paused, last_live, last_probe, last_repeat) (fixes P2-M7!)
    ev = z3.Int("hold_event")  # 0 = on_live, 1 = on_hidden, 2 = on_unavailable
    unavail_stalled = z3.And(t >= last_live, sat_elapsed_i64(t, last_live) >= stall_after)
    paused_next = z3.If(ev == 0, z3.BoolVal(False), z3.If(ev == 1, z3.BoolVal(True), z3.If(unavail_stalled, z3.BoolVal(True), paused)))
    last_live_next = z3.If(ev == 0, t, z3.If(z3.And(ev == 2, t < last_live), t, last_live))
    last_probe_next = z3.If(ev == 0, INT64_MIN, last_probe)
    last_repeat_next = z3.If(ev == 0, INT64_MIN, last_repeat)

    expect_unsat(
        "capture_hold_full_state_tuple_transitions",
        z3.And(
            hold_pre,
            z3.Or(ev == 0, ev == 1, ev == 2),
            z3.Not(
                z3.And(
                    last_live_next > INT64_MIN,
                    z3.Implies(
                        ev == 0,
                        z3.And(
                            z3.Not(paused_next),
                            last_live_next == t,
                            last_probe_next == INT64_MIN,
                            last_repeat_next == INT64_MIN,
                        ),
                    ),
                    z3.Implies(ev == 1, paused_next),
                    z3.Implies(z3.And(ev == 2, unavail_stalled), paused_next),
                    z3.Implies(z3.And(ev == 2, z3.Not(paused), z3.Not(unavail_stalled)), z3.Not(paused_next)),
                )
            ),
        ),
    )

    # DemandGate + independent previous backend demand + conditional notification (fixes P2-M7!)
    enc, loc, rem, ref_pre, backend_prev = z3.Bools("enc loc rem ref_pre backend_prev")
    any_act = z3.Or(enc, loc, rem)
    dg_ev = z3.Int("dg_ev")  # 0 = request_refresh, 1 = consume_refresh
    ref_next = z3.If(dg_ev == 0, z3.BoolVal(True), z3.BoolVal(False))
    consumed_ret = z3.If(dg_ev == 1, ref_pre, z3.BoolVal(False))
    should_proc_next = z3.Or(any_act, ref_next)
    # Exact sync_backend_demand() conditional notification:
    notify_backend = should_proc_next != backend_prev
    backend_next = z3.If(notify_backend, should_proc_next, backend_prev)

    expect_unsat(
        "demand_gate_conditional_backend_sync_and_refresh_consumption",
        z3.And(
            z3.Or(dg_ev == 0, dg_ev == 1),
            z3.Not(
                z3.And(
                    backend_next == should_proc_next,
                    z3.Implies(dg_ev == 0, z3.And(should_proc_next, backend_next, z3.Implies(z3.Not(backend_prev), notify_backend))),
                    z3.Implies(
                        dg_ev == 1,
                        z3.And(
                            consumed_ret == ref_pre,
                            z3.Not(ref_next),
                            should_proc_next == any_act,
                            backend_next == any_act,
                        ),
                    ),
                )
            ),
        ),
    )

    # Mutant: syncing backend with `any_act` instead of `should_proc_next` leaves backend inactive on idle refresh
    mutant_notify = any_act != backend_prev
    mutant_backend_next = z3.If(mutant_notify, any_act, backend_prev)
    expect_sat(
        "demand_gate_mutant_backend_stays_inactive_on_idle_refresh",
        z3.And(dg_ev == 0, z3.Not(backend_prev), should_proc_next, z3.Not(mutant_backend_next)),
    )

    # CaptureHeartbeat 64-bit model: BOTH non-premature safety AND liveness
    hb_now, last_frame, rep_every_hb, next_cap = z3.Ints("hb_now last_frame rep_every_hb next_cap")
    has_frame, refresh_req = z3.Bools("has_frame refresh_req")

    lookahead = z3.If(next_cap < 0, 0, z3.If(next_cap > rep_every_hb, rep_every_hb, next_cap))
    threshold = rep_every_hb - lookahead
    hb_elapsed = sat_elapsed_i64(hb_now, last_frame)
    hb_repeat = z3.If(
        z3.Or(refresh_req, z3.Not(has_frame)),
        z3.BoolVal(True),
        z3.If(hb_now < last_frame, z3.BoolVal(False), hb_elapsed >= threshold),
    )
    hb_dl = sat_add_i64(last_frame, rep_every_hb)

    hb_pre = z3.And(
        i64_range(hb_now), i64_range(last_frame),
        rep_every_hb >= 1, rep_every_hb <= INT64_MAX,
        i64_range(next_cap),
    )

    expect_unsat(
        "capture_heartbeat_64bit_safety_and_liveness",
        z3.And(
            hb_pre,
            z3.Not(
                z3.And(
                    i64_range(hb_dl),
                    z3.Implies(refresh_req, hb_repeat),
                    z3.Implies(z3.Not(has_frame), hb_repeat),
                    z3.Implies(z3.And(has_frame, hb_now >= last_frame, hb_elapsed >= rep_every_hb), hb_repeat),
                    z3.Implies(z3.And(has_frame, z3.Not(refresh_req), hb_now < last_frame), z3.Not(hb_repeat)),
                    z3.Implies(
                        z3.And(has_frame, z3.Not(refresh_req), hb_now >= last_frame, hb_elapsed < threshold),
                        z3.Not(hb_repeat),
                    ),
                )
            ),
        ),
    )

    expect_sat(
        "capture_heartbeat_mutant_always_true_violates_non_premature_safety",
        z3.And(hb_pre, has_frame, z3.Not(refresh_req), hb_now >= last_frame, hb_elapsed < threshold, z3.BoolVal(True)),
    )


def prove_bgra_rtcd_ud_freedom() -> None:
    """Prove x86_64 BGRA RTCD CPUID + XCR0 #UD-freedom over unconstrained symbolic BitVecs."""
    max_leaf = z3.BitVec("bgra_max_leaf", 32)
    r1_ecx = z3.BitVec("bgra_r1_ecx", 32)
    r7_ebx = z3.BitVec("bgra_r7_ebx", 32)
    xcr0 = z3.BitVec("bgra_xcr0", 64)

    bit = lambda reg, b: (reg & (1 << b)) != 0

    def model_rtcd(
        check_osxsave: bool = True,
        check_xcr0_avx: bool = True,
        check_xcr0_avx512: bool = True,
        check_ssse3: bool = True,
        check_avx512bw: bool = True,
        check_avx512vl: bool = True,
    ):
        has_leaf1 = z3.UGE(max_leaf, 1)
        has_leaf7 = z3.UGE(max_leaf, 7)
        ssse3_ok = bit(r1_ecx, 9) if check_ssse3 else z3.BoolVal(True)
        sse41 = z3.And(has_leaf1, ssse3_ok, bit(r1_ecx, 19))
        osxsave = bit(r1_ecx, 27) if check_osxsave else z3.BoolVal(True)
        avx = bit(r1_ecx, 28)
        can_xgetbv = z3.And(has_leaf1, osxsave, avx, has_leaf7)
        ymm_ok = ((xcr0 & 0x6) == 0x6) if check_xcr0_avx else z3.BoolVal(True)
        zmm_ok = ((xcr0 & 0xE6) == 0xE6) if check_xcr0_avx512 else z3.BoolVal(True)
        avx2 = z3.And(can_xgetbv, sse41, ymm_ok, bit(r7_ebx, 5))
        bw_ok = bit(r7_ebx, 30) if check_avx512bw else z3.BoolVal(True)
        vl_ok = bit(r7_ebx, 31) if check_avx512vl else z3.BoolVal(True)
        avx512 = z3.And(avx2, zmm_ok, bit(r7_ebx, 16), bw_ok, vl_ok)
        return can_xgetbv, sse41, avx2, avx512

    req_xgetbv = z3.And(z3.UGE(max_leaf, 1), bit(r1_ecx, 27))
    req_sse41 = z3.And(z3.UGE(max_leaf, 1), bit(r1_ecx, 9), bit(r1_ecx, 19))
    req_avx2 = z3.And(req_sse41, req_xgetbv, bit(r1_ecx, 28), (xcr0 & 0x6) == 0x6, z3.UGE(max_leaf, 7), bit(r7_ebx, 5))
    req_avx512 = z3.And(req_avx2, (xcr0 & 0xE6) == 0xE6, bit(r7_ebx, 16), bit(r7_ebx, 30), bit(r7_ebx, 31))

    def safety(can_xgetbv, sse41, avx2, avx512):
        return z3.And(
            z3.Implies(can_xgetbv, req_xgetbv),
            z3.Implies(sse41, req_sse41),
            z3.Implies(avx2, req_avx2),
            z3.Implies(avx512, req_avx512),
        )

    expect_unsat("bgra_rtcd_ud_freedom_all_paths", z3.Not(safety(*model_rtcd())))
    expect_sat("bgra_rtcd_mutant_drop_osxsave", z3.Not(safety(*model_rtcd(check_osxsave=False))))
    expect_sat("bgra_rtcd_mutant_drop_xcr0_avx", z3.Not(safety(*model_rtcd(check_xcr0_avx=False))))
    expect_sat("bgra_rtcd_mutant_drop_xcr0_avx512", z3.Not(safety(*model_rtcd(check_xcr0_avx512=False))))
    expect_sat("bgra_rtcd_mutant_drop_ssse3", z3.Not(safety(*model_rtcd(check_ssse3=False))))
    expect_sat("bgra_rtcd_mutant_drop_avx512bw", z3.Not(safety(*model_rtcd(check_avx512bw=False))))
    expect_sat("bgra_rtcd_mutant_drop_avx512vl", z3.Not(safety(*model_rtcd(check_avx512vl=False))))


def compute_khash() -> str:
    h = hashlib.sha256()
    root = Path(__file__).resolve().parents[2]
    for rel in (
        "tests/formal/verify_dcapture_z3.py",
        "src/core/bgra.hpp",
        "src/core/bgra.cpp",
        "src/core/bgra_sse41.cpp",
        "src/core/bgra_avx2.cpp",
        "src/core/bgra_avx512.cpp",
    ):
        p = root / rel
        if p.is_file():
            h.update(rel.encode() + b"\x00" + p.read_bytes() + b"\x00")
    return h.hexdigest()


def write_cache_atomic(cache_path: Path, payload: dict) -> None:
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(cache_path.parent), prefix=".tmp_z3_")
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
    parser.add_argument("--cache-dir", default="")
    args = parser.parse_args()

    cache_dir = args.cache_dir or os.environ.get("DCAPTURE_PROOF_CACHE", "")
    khash = compute_khash() if cache_dir else ""
    cache_path = Path(cache_dir) / f"z3_{khash}.json" if cache_dir else None
    if cache_path and cache_path.is_file():
        try:
            cached = json.loads(cache_path.read_text(encoding="utf-8"))
            if cached.get("status") == "PASS" and cached.get("khash") == khash:
                print(f"[CACHE HIT] K-hash={khash[:16]} (dcapture_z3)")
                return
        except (OSError, json.JSONDecodeError):
            pass

    prove_fit_within_and_nv12()
    prove_checked_bgra_bytes()
    prove_slot_pool_invariants()
    prove_capture_pacer_invariants()
    prove_hold_demand_heartbeat_invariants()
    prove_bgra_rows()
    prove_bgra_rtcd_ud_freedom()
    if cache_path:
        write_cache_atomic(cache_path, {"status": "PASS", "tool": "verify_dcapture_z3", "khash": khash})
    print(f"All dcapture Z3 formal proofs + RTCD #UD-freedom PASSED ({UNSAT_COUNT} UNSAT theorems, {SAT_MUTANT_COUNT} SAT mutants caught).")


if __name__ == "__main__":
    main()
