#!/usr/bin/env python3
"""Differential conformance: clever-wasm x86_64 JIT vs the verified interpreter.

Runs every suite of run_jit_diff.py against `out/jit_test_x86_64`, plus:

  slp   four-lane DAG SLP loops (src/x86_64_avx2.clvr, xTryDagSlpLoop): straight-line
        do-while bodies over i32 / i64 locals built from lane templates. Each phase
        applies one template to four disjoint lanes, with a per-row lane rotation
        (ChaCha-style diagonals), so the body is lane-symmetric and the vectorizer
        fires. Statements are nested expressions or tee chains, lanes are interleaved
        at random, temporaries are reused irregularly, some rows are loop-invariant and
        some are plain copies of other rows. Near-miss variants break the symmetry in one
        lane (a different rotate, constant or operation) and must take the scalar path.
        Every call compares status, results, linear memory and globals bit-for-bit.

--known FILE lists disagreements that predate this suite (one `suite export [args]` per
line, as printed). They are reported separately and do not fail the run; any other
disagreement does.
"""
import argparse
import json
import os
import random
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "../.."))
sys.path.insert(0, HERE)
import run_jit_diff as base  # noqa: E402

M32 = (1 << 32) - 1
M64 = (1 << 64) - 1

BIN = ["add", "sub", "xor", "or", "and", "mul"]
SHIFT = ["rotl", "rotr", "shl", "shr_u", "shr_s"]


def arithmetic_outputs(name, args):
    """Typed arithmetic outputs (lane bytes, address, count) for the raw NaN fixtures.
    A zero count marks a reinterpreted scalar result. Raw literals, integer
    streams, sign operations on raw inputs and untouched lanes stay exact.
    """
    if name.startswith("vlf"):
        return base.vloop_arithmetic_outputs(name, args)
    if name == "observe":
        return [(4, 0, 0)]
    if name.startswith("reduce"):
        return [(int(name[6:8]) // 8, 0, int(name[-1]))]
    if name == "caller":
        # Only the two output streams of butterfly32. The saved caller
        # locals at [0,80) must retain even the original signaling bits.
        return [(4, args[0], 34), (4, 2208, 34)]
    if name == "cells":
        return [(8, addr, 1) for addr in (64, args[1], args[2])]
    if name in ("lits32", "lits64"):
        w = int(name[-2:]) // 8
        return [(w, i*w, 1) for i in ((6, 7, 8) if w == 4 else (5, 6, 7, 8))]
    if not name.startswith(("butterfly", "fixed", "tail_", "radix", "series")):
        return []
    w = int(name[-2:]) // 8
    if name.startswith("series"):
        return [(w, 0, 1), (w, 8, 1), (w, args[1], args[2])] if args[2] else []
    streams = 4 if name.startswith("radix") else 2
    n = args[streams]
    if not n:
        return []
    spans = [(w, addr, 2*n) for addr in args[:streams]]
    if name.startswith("tail_live") or (name.startswith("tail_cond") and not args[3]):
        # u,v always come from arithmetic. When b leads a by exactly
        # one complex element, the last ar,ai were also computed by
        # the previous iteration. Otherwise they are raw input bits.
        forwarded = n > 1 and args[1] == args[0] + 2*w
        spans.append((w, 0, 4 if forwarded else 2))
    return spans


def render(expr, t, local):
    """expr: ('row', r) | ('const', c) | (op, a, b) | (shift, a, k). Returns wasm text."""
    k = expr[0]
    if k == "row":
        return f"local.get {local(expr[1])}"
    if k == "const":
        return f"{t}.const {expr[1]}"
    if k in SHIFT:
        return f"{render(expr[1], t, local)} {t}.const {expr[2]} {t}.{k}"
    return f"{render(expr[1], t, local)} {render(expr[2], t, local)} {t}.{k}"


def rand_expr(rng, rows, wide, depth, consts):
    if depth == 0 or rng.random() < 0.25:
        if rng.random() < 0.12:
            return ("const", rng.choice(consts))
        return ("row", rng.randrange(rows))
    if rng.random() < 0.4:
        bits = 64 if wide else 32
        return (rng.choice(SHIFT), rand_expr(rng, rows, wide, depth - 1, consts), rng.randrange(0, bits + 3))
    op = rng.choice(BIN[:-1] if wide else BIN)
    return (op, rand_expr(rng, rows, wide, depth - 1, consts), rand_expr(rng, rows, wide, depth - 1, consts))


def mutate(rng, expr, wide):
    """Change one rotate count, constant or binary operation (near-miss lane)."""
    k = expr[0]
    if k == "row":
        return expr
    if k == "const":
        return ("const", expr[1] ^ 0x10)
    if k in SHIFT:
        if rng.random() < 0.5:
            return (k, expr[1], (expr[2] + 1) % (64 if wide else 32))
        return (k, mutate(rng, expr[1], wide), expr[2])
    if rng.random() < 0.4:
        return ("xor" if k != "xor" else "add", expr[1], expr[2])
    return (k, mutate(rng, expr[1], wide), expr[2]) if rng.random() < 0.5 else (k, expr[1], mutate(rng, expr[2], wide))


def gen_slp(rng, idx, chacha=False):
    wide = rng.random() < 0.35
    t = "i64" if wide else "i32"
    w = 8 if wide else 4
    rows = 4 if chacha else rng.choice([2, 3, 4])
    consts = [rng.randrange(1, 1 << 16) for _ in range(3)] + [M32 if not wide else M64]
    if chacha:
        rots = [16, 12, 8, 7] if not wide else [32, 24, 16, 63]
        quarter = []
        for k, (a, b, d) in enumerate([(0, 1, 3), (2, 3, 1), (0, 1, 3), (2, 3, 1)]):
            quarter.append((a, ("add", ("row", a), ("row", b))))
            quarter.append((d, ("rotl", ("xor", ("row", d), ("row", a)), rots[k])))
        phases = [(quarter, [0, 0, 0, 0]), (quarter, [0, 1, 2, 3])]
    else:
        phases = []
        # One in three bodies is wide and shallow (many independent statements): the
        # throughput-bound shape the cost model vectorizes in release builds.
        shallow = rng.random() < 0.34
        for p in range(rng.choice([1, 2, 3])):
            stmts = [(rng.randrange(rows), rand_expr(rng, rows, wide, 1 if shallow else rng.choice([1, 2, 3]), consts))
                     for _ in range(rng.randint(8, 14) if shallow else rng.randint(2, 6))]
            if rng.random() < 0.2:
                stmts.append((rng.randrange(rows), ("row", rng.randrange(rows))))  # plain copy
            shift = [0] + [rng.randrange(4) for _ in range(rows - 1)] if p else [0] * rows
            phases.append((stmts, shift))
    near_miss = not chacha and rng.random() < 0.25
    # Local layout: params p, n; then 4*rows state locals in a random order; temps; counter.
    order = list(range(4 * rows))
    rng.shuffle(order)
    first = 2
    state = {i: first + order[i] for i in range(4 * rows)}
    ntemp = rng.randint(0, 6)
    temp0 = first + 4 * rows
    counter = temp0 + ntemp
    body = []
    for pi, (stmts, shift) in enumerate(phases):
        lanes = []
        bad = rng.randrange(4) if near_miss and pi == 0 else -1
        for lane in range(4):
            loc = lambda r, lane=lane, shift=shift: state[r * 4 + (lane + shift[r]) % 4]
            snippets = []
            for si, (dst, expr) in enumerate(stmts):
                e = mutate(rng, expr, wide) if lane == bad and si == 0 else expr
                code = render(e, t, loc)
                if ntemp and rng.random() < 0.35:
                    tmp = temp0 + rng.randrange(ntemp)
                    code += f" local.tee {tmp} local.set {loc(dst)}" if rng.random() < 0.5 else \
                        f" local.set {tmp} local.get {tmp} local.set {loc(dst)}"
                else:
                    code += f" local.set {loc(dst)}"
                snippets.append(code)
            lanes.append(snippets)
        # Random interleaving that keeps each lane's statement order.
        pos = [0] * 4
        while any(pos[l] < len(lanes[l]) for l in range(4)):
            l = rng.choice([l for l in range(4) if pos[l] < len(lanes[l])])
            body.append(lanes[l][pos[l]])
            pos[l] += 1
    sub = rng.random() < 0.5
    latch = (f"local.get {counter} i32.const 1 i32.sub" if sub else
             f"local.get {counter} i32.const -1 i32.add") + f" local.tee {counter} br_if 0"
    loads = " ".join(f"local.get 0 {t}.load offset={k * w} local.set {state[k]}" for k in range(4 * rows))
    stores = " ".join(f"local.get 0 local.get {state[k]} {t}.store offset={k * w}" for k in range(4 * rows))
    tinit = " ".join(f"{t}.const {rng.randrange(1, 99)} local.set {temp0 + k}" for k in range(ntemp))
    tfold = " ".join(f"local.get {temp0 + k} i64.extend_i32_u i64.xor" if not wide else
                     f"local.get {temp0 + k} i64.xor" for k in range(ntemp))
    locals_ = " ".join([t] * (4 * rows + ntemp)) + " i32"
    func = f"""(func (export "slp{idx}") (param i32 i32) (result i64) (local {locals_})
      {loads} {tinit}
      local.get 1 local.set {counter}
      loop {' '.join(body)} {latch} end
      {stores}
      i64.const 0 {tfold})"""
    calls = [(f"slp{idx}", [p, n], 0) for p in (0, 64, 4096) for n in (1, 2, 3, 7)]
    return func, calls


def adv_slp_fixed():
    """Hand-written edge cases: ChaCha double round, i64 diagonal, counter in memory pressure,
    temporary read after the loop, rotation by copies, same-class subtraction."""
    funcs, calls = [], []
    qr = []
    for a, b, c, d in [(0, 4, 8, 12), (1, 5, 9, 13), (2, 6, 10, 14), (3, 7, 11, 15),
                       (0, 5, 10, 15), (1, 6, 11, 12), (2, 7, 8, 13), (3, 4, 9, 14)]:
        for x, y, z, r in [(a, b, d, 16), (c, d, b, 12), (a, b, d, 8), (c, d, b, 7)]:
            qr.append(f"local.get {x+2} local.get {y+2} i32.add local.set {x+2} "
                      f"local.get {z+2} local.get {x+2} i32.xor i32.const {r} i32.rotl local.set {z+2}")
    loads = " ".join(f"local.get 0 i32.load offset={4*k} local.set {k+2}" for k in range(16))
    stores = " ".join(f"local.get 0 local.get {k+2} i32.store offset={4*k}" for k in range(16))
    funcs.append(f"""(func (export "chacha") (param i32 i32) (local {' '.join(['i32'] * 17)})
      {loads} local.get 1 local.set 18
      loop {' '.join(qr)} local.get 18 i32.const 1 i32.sub local.tee 18 br_if 0 end {stores})""")
    calls += [("chacha", [p, n], 0) for p in (0, 256) for n in (1, 2, 10)]
    # Rotation: row 1 <- row 0, row 0 <- row 0 + row 1 (input class as carry source).
    funcs.append("""(func (export "rot") (param i32 i32) (result i32)
      (local i32 i32 i32 i32 i32 i32 i32 i32 i32 i32)
      local.get 0 i32.load local.set 2 local.get 0 i32.load offset=4 local.set 3
      local.get 0 i32.load offset=8 local.set 4 local.get 0 i32.load offset=12 local.set 5
      local.get 0 i32.load offset=16 local.set 6 local.get 0 i32.load offset=20 local.set 7
      local.get 0 i32.load offset=24 local.set 8 local.get 0 i32.load offset=28 local.set 9
      local.get 1 local.set 11
      loop
        local.get 2 local.get 6 i32.add i32.const 3 i32.rotl local.get 6 local.set 6 local.set 10
        local.get 2 local.set 6 local.get 10 local.set 2
        local.get 3 local.get 7 i32.add i32.const 3 i32.rotl local.get 3 local.set 7 local.set 3
        local.get 4 local.get 8 i32.add i32.const 3 i32.rotl local.get 4 local.set 8 local.set 4
        local.get 5 local.get 9 i32.add i32.const 3 i32.rotl local.get 5 local.set 9 local.set 5
        local.get 11 i32.const -1 i32.add local.tee 11 br_if 0 end
      local.get 0 local.get 2 i32.store local.get 0 local.get 3 i32.store offset=4
      local.get 0 local.get 4 i32.store offset=8 local.get 0 local.get 5 i32.store offset=12
      local.get 0 local.get 6 i32.store offset=16 local.get 0 local.get 7 i32.store offset=20
      local.get 0 local.get 8 i32.store offset=24 local.get 0 local.get 9 i32.store offset=28
      local.get 10)""")
    calls += [("rot", [p, n], 0) for p in (0, 512) for n in (1, 4, 9)]
    # Same-class subtraction across lanes and an i64 shift mix.
    funcs.append("""(func (export "lanesub") (param i32 i32) (local i64 i64 i64 i64 i32)
      local.get 0 i64.load local.set 2 local.get 0 i64.load offset=8 local.set 3
      local.get 0 i64.load offset=16 local.set 4 local.get 0 i64.load offset=24 local.set 5
      local.get 1 local.set 6
      loop
        local.get 2 local.get 3 i64.sub i64.const 7 i64.shr_s local.get 3 i64.const 13 i64.shl i64.xor local.set 2
        local.get 3 local.get 4 i64.sub i64.const 7 i64.shr_s local.get 4 i64.const 13 i64.shl i64.xor local.set 3
        local.get 4 local.get 5 i64.sub i64.const 7 i64.shr_s local.get 5 i64.const 13 i64.shl i64.xor local.set 4
        local.get 5 local.get 2 i64.sub i64.const 7 i64.shr_s local.get 2 i64.const 13 i64.shl i64.xor local.set 5
        local.get 6 i32.const 1 i32.sub local.tee 6 br_if 0 end
      local.get 0 local.get 2 i64.store local.get 0 local.get 3 i64.store offset=8
      local.get 0 local.get 4 i64.store offset=16 local.get 0 local.get 5 i64.store offset=24)""")
    calls += [("lanesub", [p, n], 0) for p in (0, 1024) for n in (1, 3, 6)]
    data = '(data (i32.const 0) "' + "".join(f"\\{b:02x}" for b in bytes(range(7, 255, 3))) + '")'
    return "(module (memory 1) " + data + " " + " ".join(funcs) + ")", calls


def adv_spill_through():
    """Loop counters beyond the x86 register pool make header phis spill.
    Join phis that pass a counter through may share its slot; the old value
    is read after the join, from a body exit and after the loop. Several
    counter counts cover functions both tiers accept. A store in each
    branch keeps the joins from becoming selects."""
    funcs, calls = [], []
    for m in (6, 8, 10, 12, 14, 16):
        locs = " ".join(f"(local $c{k} i32)" for k in range(m))
        bump = " ".join(f"(if (i32.eq (i32.and (local.get $x) (i32.const 15)) (i32.const {k})) "
                        f"(then (i32.store8 (i32.const {128 + k}) (local.get $x)) "
                        f"(local.set $c{k} (i32.add (local.get $c{k}) (i32.const {k + 1})))))" for k in range(m))
        fold = " ".join(f"(local.get $c{k}) (i32.const {2*k+1}) (i32.mul) (i32.xor)" for k in range(m))
        funcs.append(f"""(func (export "pass{m}") (param $n i32) (param $stop i32) (result i32) (local $i i32) (local $x i32) (local $old i32) {locs}
        (block $out (loop $l
          (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $x (i32.add (i32.load8_u (i32.and (local.get $i) (i32.const 15))) (local.get $i)))
          (local.set $old (local.get $c3))
          {bump}
          ;; The pre-join value of c3 stays live past the join.
          (local.set $c0 (i32.add (local.get $c0) (local.get $old)))
          ;; A body exit returns a counter before the latch.
          (if (i32.eq (local.get $i) (local.get $stop)) (then (return (i32.add (local.get $c5) (i32.mul (local.get $c1) (i32.const 3))))))
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.const 0) {fold})""")
        funcs.append(f"""(func (export "plain{m}") (param $n i32) (result i32) (local $i i32) (local $x i32) {locs}
        (block $out (loop $l
          (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $x (i32.add (i32.load8_u (i32.and (local.get $i) (i32.const 15))) (local.get $i)))
          {bump}
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.const 0) {fold})""")
        funcs.append(f"""(func (export "callpass{m}") (param $n i32) (result i32) (local $i i32) (local $x i32) {locs}
        (block $out (loop $l
          (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $x (call $mix (local.get $i)))
          {bump}
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.const 0) {fold})""")
        # Integer selects whose arms are spilled counters, with the result
        # written back to one of them or to a third counter.
        sel = " ".join(f"(local.set $c{(k + 2) % m} (select (local.get $c{k}) (local.get $c{(k + 1) % m}) "
                       f"(i32.lt_u (local.get $c{(k + 3) % m}) (local.get $x))))" for k in range(0, m, 2))
        funcs.append(f"""(func (export "sel{m}") (param $n i32) (result i32) (local $i i32) (local $x i32) {locs}
        {" ".join(f"(local.set $c{k} (i32.mul (local.get $n) (i32.const {k * 7 + 3})))" for k in range(m))}
        (block $out (loop $l
          (br_if $out (i32.ge_u (local.get $i) (local.get $n)))
          (local.set $x (i32.add (i32.load8_u (i32.and (local.get $i) (i32.const 15))) (i32.mul (local.get $i) (i32.const 5))))
          {bump}
          {sel}
          (local.set $i (i32.add (local.get $i) (i32.const 1)))
          (br $l)))
        (i32.const 0) {fold})""")
        for n in (0, 2, 31, 300):
            calls.append((f"sel{m}", [n], None))
        for n, stop in ((0, 0), (1, 5), (17, 100), (64, 63), (200, 1000), (333, 77)):
            calls.append((f"pass{m}", [n, stop], None))
        for n in (0, 3, 50, 257):
            calls.append((f"plain{m}", [n], None))
            calls.append((f"callpass{m}", [n], None))
    wat = """(module (memory 1)
      (data (i32.const 0) "\\03\\0b\\05\\0e\\07\\01\\0f\\08\\02\\0a\\04\\0d\\06\\09\\0c\\00")
      (func $mix (param i32) (result i32)
        (i32.store (i32.const 64) (local.get 0))
        (i32.xor (i32.mul (local.get 0) (i32.const 2654435761)) (i32.shr_u (local.get 0) (i32.const 7))))
      """ + " ".join(funcs) + ")"
    return wat, calls


def suite_spill_through(td, jit_test, tally):
    wat, calls = adv_spill_through()
    p = base.wat2wasm(wat, td, "spill_through")
    tally.add("spill_through", base.run_batch(jit_test, p, calls, require_native=True), group="fixed")


def suite_slp(td, jit_test, tally, n, seed):
    wat, calls = adv_slp_fixed()
    p = base.wat2wasm(wat, td, "slp_fixed")
    tally.add("slp", base.run_batch(jit_test, p, calls, require_native=True), group="fixed")
    rng = random.Random(seed)
    for m in range(n):
        funcs, calls = [], []
        for k in range(6):
            f, c = gen_slp(rng, k, chacha=(k == 0 and m % 4 == 0))
            funcs.append(f)
            calls += c
        data = '(data (i32.const 0) "' + "".join(f"\\{rng.randrange(256):02x}" for _ in range(256)) + '")'
        data += ' (data (i32.const 4096) "' + "".join(f"\\{rng.randrange(256):02x}" for _ in range(256)) + '")'
        wat = "(module (memory 1) " + data + " " + " ".join(funcs) + ")"
        p = base.wat2wasm(wat, td, f"slp_{m}")
        tally.add("slp", base.run_batch(jit_test, p, calls, require_native=True), group="generated")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jit-test", default=os.path.join(REPO, "out", "jit_test_x86_64"))
    ap.add_argument("--fuzz", type=int, default=400)
    ap.add_argument("--slp", type=int, default=150, help="generated SLP modules (6 loops each)")
    ap.add_argument("--seed", type=int, default=20261209)
    ap.add_argument("--json", default="")
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", default="")
    ap.add_argument("--known", default="", help="file of pre-existing disagreements")
    args = ap.parse_args()
    tally = base.Tally()
    with tempfile.TemporaryDirectory(prefix="cw-jitdiff-x86-") as td:
        if args.keep:
            td = args.keep
            os.makedirs(td, exist_ok=True)
        suites = [("conformance", lambda: base.suite_conformance(td, args.jit_test, tally)),
                  ("adversarial", lambda: base.suite_adversarial(td, args.jit_test, tally, arithmetic_outputs=arithmetic_outputs)),
                  ("matrix", lambda: base.suite_matrix(td, args.jit_test, tally)),
                  ("fuzz", lambda: base.suite_fuzz(td, args.jit_test, tally, args.fuzz, args.seed)),
                  ("slp", lambda: suite_slp(td, args.jit_test, tally, args.slp, args.seed)),
                  ("spill_through", lambda: suite_spill_through(td, args.jit_test, tally))]
        for name, run in suites:
            if args.only and name not in args.only.split(","):
                continue
            run()
    known = set()
    if args.known:
        with open(args.known) as f:
            known = {l.strip() for l in f if l.strip() and not l.startswith("#")}
    key = lambda f: f"{f[0]} {f[1]} {list(f[2])}"
    new = [f for f in tally.failures if key(f) not in known]
    total = sum(s["calls"] for s in tally.suites.values())
    agree = sum(s["agree"] for s in tally.suites.values())
    print("=== x86_64 JIT vs verified interpreter (bit-exact status/results/memory/globals) ===")
    for name, s in list(tally.suites.items()) + list(tally.groups.items()):
        hist = " ".join(f"{k}:{v}" for k, v in sorted(s["status"].items(), key=lambda kv: int(kv[0]) if kv[0].isdigit() else 999))
        print(f"  {name:16s} calls={s['calls']:6d} agree={s['agree']:6d} native={s['native']:6d} "
              f"traps={s['traps']:5d}  status[{hist}]")
    print(f"  TOTAL        calls={total} agree={agree} disagreements={total - agree} "
          f"(known pre-existing={total - agree - len(new)}, new={len(new)})")
    for f in new[:40]:
        print(f"  [DISAGREE] {f[0]} {f[1]} {f[2]} expect={f[3]}\n      {f[4]}")
    if args.json:
        with open(args.json, "w") as f:
            json.dump({"suites": tally.suites, "groups": tally.groups, "total": total, "agree": agree,
                       "new": [list(map(str, x)) for x in new],
                       "failures": [list(map(str, x)) for x in tally.failures]}, f, indent=1)
    sys.exit(0 if not new and total > 0 else 1)


if __name__ == "__main__":
    main()
