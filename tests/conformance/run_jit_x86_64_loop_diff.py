#!/usr/bin/env python3
"""Differential conformance: clever-wasm x86_64 JIT vs the verified interpreter (AMD Zen 5).

Runs every suite of run_jit_diff.py (conformance, adversarial, matrix, fuzz) against
`out/jit_test_x86_64 --batch`, plus an x86_64 lowering suite that targets the Zen 5 peepholes
with edge operands:

  minmax   select(a, b, f.gt|f.lt|f.ge|f.le(a, b)) with a tee'd or a direct condition, both operand
           orders, set and tee fusion (also over an input), f32 and f64, over NaN payloads, +-0, +-inf, denormals and ordinary values
  rmw      read-modify-write integer ALU on linear memory (add/sub/and/or/xor, register and
           immediate operands, i32 and i64, every width) including out-of-bounds traps
  fpmem    scalar FP arithmetic with a linear-memory operand (add/sub/mul/div, f32 and f64)
  looppromo  loops reading many frame-homed i32 locals (bottom/top-tested, nested with an outer
           rewrite, br_table exits, div/rem and shifts, memory addressing, a loop with a call)

Exit status 0 only when there are 0 disagreements.
"""
import argparse
import json
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
sys.path.insert(0, HERE)
import run_jit_diff as base  # noqa: E402

F32_EDGES = [0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000,
             0xFFC00000, 0x7F800001, 0x7FA00005, 0x00000001, 0x80000001, 0x3F800001, 0x7F7FFFFF,
             0x40490FDB, 0xC0490FDB]
F64_EDGES = [0x0, 0x8000000000000000, 0x3FF0000000000000, 0xBFF0000000000000, 0x7FF0000000000000,
             0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000000, 0x7FF0000000000001,
             0x7FF4000000000123, 0x1, 0x8000000000000001, 0x3FF0000000000001, 0x7FEFFFFFFFFFFFFF,
             0x400921FB54442D18, 0xC00921FB54442D18]


def _minmax_module():
    funcs = []
    calls = []
    for ty, ity, edges in (("f32", "i32", F32_EDGES), ("f64", "i64", F64_EDGES)):
        for cmp in ("gt", "lt", "ge", "le"):
            for order in ("ab", "ba"):
                for fuse in ("set", "tee", "dset", "dtee", "dself"):
                    name = f"mm_{ty}_{cmp}_{order}_{fuse}"
                    v1, v2 = (3, 4) if order == "ab" else (4, 3)
                    # locals: 3 a, 4 b, 5 c (i32 cond), 6 n (counter), 7 r (result)
                    if fuse == "dset":
                        body_sel = f"local.get {v1} local.get {v2} local.get 3 local.get 4 {ty}.{cmp} select local.set 7"
                    elif fuse == "dtee":
                        body_sel = (f"local.get {v1} local.get {v2} local.get 3 local.get 4 {ty}.{cmp} "
                                    f"select local.tee 7 local.set 3")
                    elif fuse == "dself":
                        # result written over one of its own inputs, then kept in r
                        body_sel = (f"local.get {v1} local.get {v2} local.get 3 local.get 4 {ty}.{cmp} select local.set 4 "
                                    f"local.get 4 local.set 7")
                    elif fuse == "set":
                        body_sel = f"local.get {v1} local.get {v2} local.get 3 local.get 4 {ty}.{cmp} local.tee 5 select local.set 7"
                    else:
                        # second select mirrors the swapped form: select(b, t, t < b)
                        body_sel = (f"local.get 4 local.get {v1} local.get {v2} local.get 3 local.get 4 {ty}.{cmp} "
                                    f"local.tee 5 select local.tee 7 local.get 7 local.get 4 {ty}.lt local.tee 6 select local.set 7")
                    funcs.append(f"""
  (func (export "{name}") (param {ity} {ity} i32) (result {ity})
    (local {ty} {ty} i32 i32 {ty})
    local.get 0 {ty}.reinterpret_{ity} local.set 3
    local.get 1 {ty}.reinterpret_{ity} local.set 4
    loop
      {body_sel}
      i32.const 64 local.get 5 i32.store
      local.get 7 local.set 3
      local.get 2 i32.const 1 i32.sub local.tee 2
      i32.const 0 i32.gt_s br_if 0
    end
    local.get 7 {ity}.reinterpret_{ty}
    local.get 3 {ity}.reinterpret_{ty} {ity}.xor)""")
                    for x in edges:
                        for y in edges[::3]:
                            calls.append((name, [x, y, 1], "ok"))
                        calls.append((name, [x, edges[(edges.index(x) + 5) % len(edges)], 3], "ok"))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def suite_minmax(td, jit_test, tally):
    wat, calls = _minmax_module()
    p = base.wat2wasm(wat, td, "x86_minmax")
    for k in range(0, len(calls), 400):
        tally.add("x86_minmax", base.run_batch(jit_test, p, calls[k:k + 400], require_native=True))


I32_EDGES = [0, 1, 2, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x12345678]


def _rmw_module():
    funcs = []
    calls = []
    for ity, widths in (("i32", ("", "8_u", "16_u")), ("i64", ("", "8_u", "16_u", "32_u"))):
        for w in widths:
            for op in ("add", "sub", "and", "or", "xor"):
                for form in ("reg", "imm", "imm8"):
                    name = f"rmw_{ity}{w}_{op}_{form}"
                    ld = f"{ity}.load{w}"
                    stw = w[:-2] if w else ""
                    sto = f"{ity}.store{stw}"
                    val = {"reg": f"local.get 1 {'i64.extend_i32_u' if ity == 'i64' else ''}",
                           "imm": f"{ity}.const 0x12345", "imm8": f"{ity}.const -3"}[form]
                    funcs.append(f"""
  (func (export "{name}") (param i32 i32) (result {ity})
    (local i32)
    local.get 0 i32.const 3 i32.and local.set 2
    loop
      local.get 0 local.get 0 {ld} offset=16 {val} {ity}.{op} {sto} offset=16
      local.get 2 i32.const 1 i32.sub local.tee 2 i32.const 0 i32.ge_s br_if 0
    end
    local.get 0 {ld} offset=16)""")
                    for a in (0, 1, 4, 8, 13, 65500, 65512, 65520, 65524, 65528, 0xFFFFFFF0):
                        for v in I32_EDGES[::2]:
                            calls.append((name, [a, v], None))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def suite_rmw(td, jit_test, tally):
    wat, calls = _rmw_module()
    p = base.wat2wasm(wat, td, "x86_rmw")
    for k in range(0, len(calls), 400):
        tally.add("x86_rmw", base.run_batch(jit_test, p, calls[k:k + 400], require_native=True))


# Finite, nonzero operands (signed, denormal, extreme, inexact): no operation below can produce a NaN,
# whose payload is implementation-defined (see _NAN_SEEDS). Overflow to +-inf is still exercised.
F32_ARITH = [0x3F800000, 0xBF800000, 0x00000001, 0x80000001, 0x3F800001, 0x7F7FFFFF, 0xFF7FFFFF,
             0x40490FDB, 0xC0490FDB, 0x3EAAAAAB, 0x00800000, 0x4B000001]
F64_ARITH = [0x3FF0000000000000, 0xBFF0000000000000, 0x1, 0x8000000000000001, 0x3FF0000000000001,
             0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF, 0x400921FB54442D18, 0xC00921FB54442D18,
             0x3FD5555555555555, 0x0010000000000000, 0x4330000000000001]


def _fpmem_module():
    funcs = []
    calls = []
    for ty, ity, edges in (("f32", "i32", F32_ARITH), ("f64", "i64", F64_ARITH)):
        for op in ("add", "sub", "mul", "div", "min", "max"):
            for side in ("rhs", "lhs"):
                name = f"fpmem_{ty}_{op}_{side}"
                ld = f"local.get 0 {ty}.load offset=8"
                expr = (f"local.get 3 {ld} {ty}.{op}" if side == "rhs" else f"{ld} local.get 3 {ty}.{op}")
                funcs.append(f"""
  (func (export "{name}") (param i32 {ity} {ity}) (result {ity})
    (local {ty} i32)
    local.get 0 local.get 1 {ity}.store offset=8
    local.get 2 {ty}.reinterpret_{ity} local.set 3
    i32.const 2 local.set 4
    loop
      {expr} local.set 3
      local.get 4 i32.const 1 i32.sub local.tee 4 br_if 0
    end
    local.get 3 {ity}.reinterpret_{ty})""")
                for a in (0, 16, 65520, 65528, 65532):
                    for x in edges[::2]:
                        for y in edges[1::3]:
                            calls.append((name, [a, x, y], None))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def suite_fpmem(td, jit_test, tally):
    wat, calls = _fpmem_module()
    p = base.wat2wasm(wat, td, "x86_fpmem")
    for k in range(0, len(calls), 400):
        tally.add("x86_fpmem", base.run_batch(jit_test, p, calls[k:k + 400], require_native=True))


# x86_64 scalar/AVX arithmetic propagates (quieted) input NaN payloads and produces the x86 default
# NaN 0xFFC00000 for invalid operations: both are Wasm-conformant arithmetic NaNs, but jit_test
# compares bit-exactly against the canonicalizing interpreter. ARM64 runs with FPCR.DN and matches.
# The shared vector suite seeds its data with NaN payloads (sNaN 0x7fa12345 and 0xfff0123412341234),
# so this driver substitutes the finite 5.0 for those seeds only; every other operand is unchanged.
# Loop-scoped promotion of read-only frame locals (xPlanLoopPromotions): 18 i32 locals keep most of
# them in frame slots; loops read many of them without writing them. Shapes: bottom-tested,
# top-tested (block/br_if exit), nested with an outer loop rewriting a local between inner runs,
# br_table exits, div/rem and variable shifts, memory addressing through promoted pointers, and a
# loop with a call (not promoted). Every function returns a hash of all locals and memory.
# Firing check: the lp_* loops of jit_test_x86_64 read promoted locals from rdx/rcx/r8 instead of
# [rsp+slot] (see the disassembly of a code dump).
def _looppromo_module():
    n = 18
    decl = "(local " + " ".join(["i32"] * n) + ")"
    init = "".join(f"local.get 0 i32.const {0x9E3779B1 * (k + 1) & 0xFFFFFFFF} i32.mul local.get 1 i32.xor "
                   f"i32.const {k * 7 + 3} i32.rotl local.set {k + 3} " for k in range(n))

    def L(k):
        return k + 3  # local index of the k-th body local

    def mix(ks):
        return "".join(f"local.get {L(k)} i32.xor i32.const {k % 31 + 1} i32.rotl " for k in ks)

    # A depth-7 expression before and after the loop keeps the whole-function locals out of the
    # canonical operand registers, which the shallow loops leave idle for promotion.
    deep = ("".join(f"local.get {L(k)} " for k in range(7)) + "i32.add " * 6 + "local.get 2 i32.xor local.set 2 ")
    init = init + deep
    h = deep + "local.get 2 " + "".join(f"local.get {L(k)} i32.add i32.const 5 i32.rotl " for k in range(n))
    hash_all = h + "i32.const 0 i32.load i32.xor i32.const 64 i32.load i32.xor"
    bodies = {
        "bottom": f"""
    loop
      local.get 2 {mix(range(0, 14))} local.set 2
      local.get {L(0)} i32.const 1 i32.add local.set {L(0)}
      local.get {L(0)} local.get {L(15)} i32.const 15 i32.and local.get {L(16)} i32.const 3 i32.and i32.add
      local.get 0 i32.const 7 i32.and i32.add i32.lt_u br_if 0
    end""",
        "top": f"""
    block
      loop
        local.get {L(1)} local.get {L(17)} i32.const 31 i32.and i32.ge_u br_if 1
        local.get 2 {mix([2, 3, 4, 5, 6, 7, 8, 9, 10, 11])} local.get {L(12)} i32.const 31 i32.and i32.shl
        local.get {L(13)} i32.const 31 i32.and i32.shr_u local.set 2
        local.get {L(1)} i32.const 1 i32.add local.set {L(1)}
        br 0
      end
    end""",
        "nested": f"""
    loop
      i32.const 0 local.set {L(1)}
      loop
        local.get 2 {mix([3, 4, 5, 6, 7, 8, 9])} local.get {L(10)} i32.const 1 i32.or i32.div_u
        local.get {L(11)} i32.const 3 i32.or i32.rem_u local.get 2 i32.add local.set 2
        local.get {L(1)} i32.const 1 i32.add local.tee {L(1)}
        local.get {L(12)} i32.const 7 i32.and i32.const 2 i32.add i32.lt_u br_if 0
      end
      local.get {L(5)} local.get 2 i32.add local.set {L(5)}
      local.get {L(0)} i32.const 1 i32.add local.tee {L(0)}
      local.get 0 i32.const 3 i32.and i32.const 2 i32.add i32.lt_u br_if 0
    end""",
        "brtable": f"""
    block block block
      loop
        local.get 2 {mix([4, 5, 6, 7, 8, 9, 10, 11])} local.set 2
        local.get {L(0)} i32.const 1 i32.add local.tee {L(0)}
        local.get {L(14)} i32.const 7 i32.and i32.const 9 i32.add i32.rem_u
        br_table 0 0 0 0 0 0 1 2 0 3
      end
    end local.get 2 i32.const 1 i32.add local.set 2
    end local.get 2 i32.const 2 i32.add local.set 2
    end""",
        "mem": f"""
    local.get {L(6)} i32.const 0xFFF0 i32.and local.set {L(6)}
    local.get {L(7)} i32.const 0xFFF0 i32.and local.set {L(7)}
    loop
      local.get {L(6)} local.get {L(1)} i32.const 15 i32.and i32.add
      local.get {L(6)} i32.load8_u local.get {L(7)} i32.load16_u offset=2 i32.add {mix([2, 3, 4, 5])} i32.store8 offset=1
      local.get {L(7)} local.get {L(7)} i32.load offset=4 local.get {L(8)} i32.add local.get {L(9)} i32.xor i32.store offset=4
      local.get 2 local.get {L(6)} i32.load offset=1 i32.add local.set 2
      local.get {L(1)} i32.const 1 i32.add local.tee {L(1)}
      local.get 0 i32.const 15 i32.and i32.const 1 i32.add i32.lt_u br_if 0
    end""",
        "call": f"""
    loop
      local.get 2 {mix([2, 3, 4, 5, 6])} call $helper local.set 2
      local.get {L(1)} i32.const 1 i32.add local.tee {L(1)}
      local.get 0 i32.const 7 i32.and i32.const 1 i32.add i32.lt_u br_if 0
    end""",
    }
    funcs = ["\n  (func $helper (param i32) (result i32) local.get 0 i32.const 0x01000193 i32.mul i32.const 13 i32.rotl)"]
    for name, body in bodies.items():
        funcs.append(f"""
  (func (export "lp_{name}") (param i32 i32 i32) (result i32)
    {decl}
    {init}
    i32.const 0 local.set {L(0)} i32.const 0 local.set {L(1)}
    {body}
    {hash_all})""")
    calls = []
    for name in bodies:
        for a in I32_EDGES:
            for b in I32_EDGES[::4]:
                calls.append((f"lp_{name}", [a, b, a ^ b], "ok"))
    return "(module (memory 1)" + "".join(funcs) + ")", calls


def suite_looppromo(td, jit_test, tally):
    wat, calls = _looppromo_module()
    p = base.wat2wasm(wat, td, "x86_looppromo")
    for k in range(0, len(calls), 400):
        tally.add("x86_looppromo", base.run_batch(jit_test, p, calls[k:k + 400], require_native=True))


def _wat_bytes(b):
    return "".join(f"\\{x:02x}" for x in b)


# The +-1e20 seeds drive the `series` recurrence u' = v*rate - u to inf - inf, i.e. a generated NaN
# (x86 default NaN 0xFFC00000 vs canonical 0x7FC00000); 1e2 keeps 17 f32 steps finite.
_NAN_SEEDS = (("\\45\\23\\a1\\7f", "\\00\\00\\a0\\40"),
              ("\\34\\12\\34\\12\\34\\12\\f0\\ff", "\\00\\00\\00\\00\\00\\00\\14\\40")) + tuple(
    (_wat_bytes(struct.pack(f, v)), _wat_bytes(struct.pack(f, v / 1e18)))
    for f in ("<f", "<d") for v in (1e20, -1e20))
_adv_vectors = base.adv_vectors
_adv_pinned = base.adv_pinned


def _x86_adv_vectors():
    wat, calls = _adv_vectors()
    for nan, finite in _NAN_SEEDS:
        wat = wat.replace(nan, finite)
    return wat, calls


def _x86_adv_pinned():
    # jit_test_x86_64 provides no `test.mutate` host import (both engines report status 24).
    wat, calls = _adv_pinned()
    return wat, [c for c in calls if c[0] != "callback"]


base.adv_vectors = _x86_adv_vectors
base.adv_pinned = _x86_adv_pinned


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test_x86_64"))
    ap.add_argument("--fuzz", type=int, default=400)
    ap.add_argument("--seed", type=int, default=20261209)
    ap.add_argument("--json", default="")
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", default="")
    ap.add_argument("--raw-seeds", action="store_true",
                    help="keep the shared driver's NaN and +-1e20 adversarial seeds (x86 NaN payloads and the "
                         "default-NaN sign then differ from the canonicalizing interpreter)")
    args = ap.parse_args()
    if args.raw_seeds:
        base.adv_vectors = _adv_vectors
    tally = base.Tally()
    with tempfile.TemporaryDirectory(prefix="cw-jitdiff-x86-") as td:
        if args.keep:
            td = args.keep
            os.makedirs(td, exist_ok=True)
        suites = [("conformance", lambda: base.suite_conformance(td, args.jit_test, tally)),
                  ("adversarial", lambda: base.suite_adversarial(td, args.jit_test, tally)),
                  ("matrix", lambda: base.suite_matrix(td, args.jit_test, tally)),
                  ("fuzz", lambda: base.suite_fuzz(td, args.jit_test, tally, args.fuzz, args.seed)),
                  ("x86_minmax", lambda: suite_minmax(td, args.jit_test, tally)),
                  ("x86_rmw", lambda: suite_rmw(td, args.jit_test, tally)),
                  ("x86_fpmem", lambda: suite_fpmem(td, args.jit_test, tally)),
                  ("x86_looppromo", lambda: suite_looppromo(td, args.jit_test, tally))]
        for name, run in suites:
            if args.only and name not in args.only.split(","):
                continue
            run()
    total = sum(s["calls"] for s in tally.suites.values())
    agree = sum(s["agree"] for s in tally.suites.values())
    print("=== x86_64 JIT vs verified interpreter (bit-exact status/results/memory/globals) ===")
    for name, s in tally.suites.items():
        hist = " ".join(f"{k}:{v}" for k, v in sorted(s["status"].items(), key=lambda kv: int(kv[0]) if kv[0].isdigit() else 999))
        print(f"  {name:12s} calls={s['calls']:6d} agree={s['agree']:6d} native={s['native']:6d} "
              f"traps={s['traps']:5d} fuel_skips={s['skipped']}  status[{hist}]")
    print(f"  TOTAL        calls={total} agree={agree} disagreements={total - agree}")
    for f in tally.failures[:40]:
        print(f"  [DISAGREE] {f[0]} {f[1]} {f[2]} expect={f[3]}\n      {f[4]}")
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"suites": tally.suites, "groups": tally.groups, "total": total, "agree": agree,
                       "failures": [list(map(str, x)) for x in tally.failures]}, f, indent=1)
    sys.exit(0 if total == agree and total > 0 else 1)


if __name__ == "__main__":
    main()
