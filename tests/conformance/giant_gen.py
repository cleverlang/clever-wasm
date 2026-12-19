#!/usr/bin/env python3
"""Functions past every table of the JIT's whole-function graph (docs/NO_INTERP_LARGE_FUNCTIONS.md).

    tests/conformance/giant_gen.py OUT_DIR [--scale 1.0] [--seed S] [--kinds a,b]

Writes one WAT module per kind. Each exports `run : [i32] -> [i64]`, a checksum that depends on every
value the function computes, and puts one giant function behind it:

  dispatch   an interpreter: a loop around a br_table of 3200 cases with diamonds and inner loops
             over 40 locals (over 1 MB of bytecode)
  nested     the same work behind a decision tree of br_if, the shape of an instruction decoder
  locals     3000 locals of the four scalar types, shuffled in nested loops
  vectors    700 v128 locals (1400 slots) in counted loops
  stack      3000 operands live at once, folded in two orders, across blocks with results
  table      one br_table of 9000 entries over 3500 labels, with operands on its edges
  straight   600k instructions without a branch
  calls      calls of every arity, call_indirect and memory operations from a 40k-instruction body
  wide       functions of up to 700 parameters and 600 results, called directly, indirectly and inside
             try_table regions, and branches that carry 300 operands
  export     the host calls a function with 30 results, which calls one with 90 parameters
  eh         try_table regions with typed, _ref and catch_all clauses around calls and throws
  tail       ten large functions with 3 to 131 parameters and 1 or 12 results that tail call each other in every way
  refs       call_ref, call_indirect through typed, second and 64-bit tables, table operations
  memories   three memories, one 64-bit: loads, stores, atomics, bulk operations across them
  gc         structures, arrays and casts, with constructors of up to 150 operands
  cont       continuations resumed at hundreds of places, with clauses that carry 70 values
  trap       as dispatch, but cases congruent to the seed modulo 97 divide by zero, read out of bounds or are unreachable
"""
import argparse
import pathlib
import random

T = ["i32", "i64", "f32", "f64"]


class W:
    """A function body in flat WAT over typed locals."""

    def __init__(self, rng, types, first=1):
        self.r, self.types, self.first, self.out, self.labels = rng, types, first, [], 0

    def e(self, *lines):
        self.out.extend(lines)

    def pick(self, t):
        return self.first + self.r.choice([i for i, x in enumerate(self.types) if x == t])

    def label(self):
        self.labels += 1
        return f"$l{self.labels}"

    def const(self, t):
        r = self.r
        if t == "i32":
            return f"i32.const {r.choice([0, 1, -1, 7, 255, 0x7FFFFFFF, -0x80000000, r.randrange(1 << 31)])}"
        if t == "i64":
            return f"i64.const {r.choice([0, 1, -1, 1 << 40, r.randrange(1 << 62)])}"
        return f"{t}.const {r.choice(['0', '-0', '1.5', '-3.25', '1e9', '0x1p-20'])}"

    def value(self, t, d):
        """Push one value of type t."""
        r = self.r
        if d == 0 or r.random() < 0.2:
            self.e(f"local.get {self.pick(t)}" if r.random() < 0.8 else self.const(t))
            return
        k = r.random()
        if t in ("i32", "i64"):
            if k < 0.65:
                self.value(t, d - 1)
                self.value(t, d - 1)
                self.e(f"{t}." + r.choice(["add", "sub", "mul", "and", "or", "xor", "shl", "shr_u", "shr_s", "rotl"]))
            elif k < 0.75:
                o = "i64" if t == "i32" else "i32"
                self.value(o, d - 1)
                self.e("i32.wrap_i64" if t == "i32" else r.choice(["i64.extend_i32_u", "i64.extend_i32_s"]))
            elif k < 0.85:
                self.value("i32", d - 1)
                self.e("i32.const 0x3ff8", "i32.and", f"{t}.load offset={r.choice([0, 4, 64])}")
            elif t == "i32":
                o = r.choice(T)
                self.value(o, d - 1)
                self.value(o, d - 1)
                self.e(f"{o}." + r.choice(["eq", "ne"] + (["lt_s", "lt_u", "ge_s", "gt_u"] if o[0] == "i" else ["lt", "ge"])))
            else:
                self.value("f64", d - 1)
                self.e("i64.reinterpret_f64")
        elif k < 0.7:
            self.value(t, d - 1)
            self.value(t, d - 1)
            self.e(f"{t}." + r.choice(["add", "sub", "mul", "min", "max"]))
        elif k < 0.85:
            o = r.choice(["i32", "i64"])
            self.value(o, d - 1)
            self.e(f"{t}.convert_{o}_{r.choice('su')}")
        else:
            o = "f64" if t == "f32" else "f32"
            self.value(o, d - 1)
            self.e("f32.demote_f64" if t == "f32" else "f64.promote_f32")

    def assign(self, d=2):
        t = self.r.choice(T)
        self.value(t, d)
        self.e(f"local.set {self.pick(t)}")

    def store(self):
        t = self.r.choice(T)
        self.value("i32", 1)
        self.e("i32.const 0x3ff8", "i32.and")
        self.value(t, 1)
        self.e(f"{t}.store offset={self.r.choice([0, 8, 128])}")

    def stmts(self, n, depth, counter=None):
        r = self.r
        for _ in range(n):
            k = r.random()
            if k < 0.62 or depth == 0:
                self.assign()
            elif k < 0.72:
                self.store()
            elif k < 0.92:
                self.value("i32", 1)
                self.e("if")
                self.stmts(r.randint(1, 3), depth - 1, counter)
                if r.random() < 0.6:
                    self.e("else")
                    self.stmts(r.randint(1, 3), depth - 1, counter)
                self.e("end")
            elif counter is not None:
                top, cnt = self.label(), counter
                self.e(f"i32.const {r.randint(2, 6)}", f"local.set {cnt}", f"loop {top}")
                self.stmts(r.randint(1, 3), depth - 1, None)
                self.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", f"br_if {top}", "end")

    def seed(self):
        for i, t in enumerate(self.types):
            self.e("local.get 0", f"i32.const {i * 2654435761 % (1 << 31)}", "i32.xor")
            if t == "i64":
                self.e("i64.extend_i32_u")
            elif t != "i32":
                self.e(f"{t}.convert_i32_s")
            self.e(f"local.set {self.first + i}")

    def checksum(self, acc):
        """Fold every local into the i64 local acc. Canonicalize NaNs: their bits are not deterministic."""
        for i, t in enumerate(self.types):
            x = self.first + i
            self.e(f"local.get {acc}", "i64.const 1099511628211", "i64.mul", f"local.get {x}")
            if t == "i32":
                self.e("i64.extend_i32_u")
            elif t != "i64":
                self.e(f"{t}.const 1", f"local.get {x}", f"local.get {x}", f"{t}.eq", "select",
                       "i32.reinterpret_f32" if t == "f32" else "i64.reinterpret_f64")
                if t == "f32":
                    self.e("i64.extend_i32_u")
            self.e("i64.xor", f"local.set {acc}")


def func(w, extra, body_locals=None):
    """Assemble: param 0, the typed locals, then `extra` ones."""
    types = list(w.types) + extra
    return ("(func (export \"run\") (param i32) (result i64)\n  (local " + " ".join(types) + ")\n  " +
            "\n  ".join(w.out) + ")")


def wrap(*parts):
    return "(module\n(memory (export \"memory\") 2)\n" + "\n".join(parts) + "\n)\n"


def mixed(rng, n):
    return [rng.choice(T) for _ in range(n - 4)] + T


def cases(rng, scale, nested=False, trap=False):
    n = max(8, int(3200 * scale))
    w = W(rng, mixed(rng, 40))
    pc, steps, cnt, acc = (1 + len(w.types) + k for k in range(4))
    w.seed()
    w.e(f"local.get 0\nlocal.set {pc}", f"i32.const {max(400, 2 * n)}", f"local.set {steps}")
    w.e("block $done", "loop $next", f"local.get {steps}", "i32.eqz", "br_if $done",
        f"local.get {steps}", "i32.const 1", "i32.sub", f"local.set {steps}")

    def advance():
        w.e(f"local.get {pc}", f"i32.const {rng.randrange(1, 1 << 20) * 2 + 1}", "i32.add", f"i32.const {rng.randrange(1 << 31)}",
            "i32.mul", f"local.get {w.pick('i32')}", "i32.const 7", "i32.and", "i32.add", "i32.const 13", "i32.rotl", f"local.set {pc}")

    def body(i):
        if trap:
            w.e("local.get 0", f"i32.const {i % 97}", "i32.eq", f"local.get {steps}", f"i32.const {n}", "i32.lt_u", "i32.and", "if")
            w.e(*rng.choice([["unreachable"], ["i32.const 1", "i32.const 0", "i32.div_s", "drop"],
                             ["i32.const -1", "i64.load offset=8", "drop"],
                             ["f64.const 1e300", "i32.trunc_f64_s", "drop"]]))
            w.e("end")
        w.stmts(rng.randint(3, 14), 3, cnt)
        advance()

    if nested:
        def tree(lo, hi):
            if hi - lo == 1:
                body(lo)
                w.e("br $next")
                return
            mid = (lo + hi) // 2
            w.e(f"local.get {pc}", f"i32.const {n}", "i32.rem_u", f"i32.const {mid}", "i32.lt_u", "if")
            tree(lo, mid)
            w.e("else")
            tree(mid, hi)
            w.e("end")
        tree(0, n)
    else:
        w.e("block $default", *[f"block $c{i}" for i in reversed(range(n))])
        w.e(f"local.get {pc}", f"i32.const {n + 1}", "i32.rem_u", "br_table " + " ".join(f"$c{i}" for i in range(n)) + " $default")
        for i in range(n):
            w.e("end")
            body(i)
            w.e("br $next")
        w.e("end")
        advance()
        w.e("br $next")
    w.e("end", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i32", "i32", "i32", "i64"]))


def many_locals(rng, scale):
    w = W(rng, mixed(rng, max(500, int(3000 * scale))))
    i, j, cnt, acc = (1 + len(w.types) + k for k in range(4))
    w.seed()
    w.e("i32.const 5", f"local.set {i}", "loop $outer")
    w.stmts(int(1500 * scale) + 20, 3, cnt)
    w.e("i32.const 20", f"local.set {j}", "loop $inner")
    w.stmts(int(400 * scale) + 10, 2, cnt)
    w.e(f"local.get {j}", "i32.const 1", "i32.sub", f"local.tee {j}", "br_if $inner", "end")
    w.e(f"local.get {i}", "i32.const 1", "i32.sub", f"local.tee {i}", "br_if $outer", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i32", "i32", "i32", "i64"]))


def vectors(rng, scale):
    n = max(300, int(700 * scale))
    w = W(rng, ["v128"] * n)
    i, acc = 1 + n, 2 + n
    for k in range(n):
        w.e("local.get 0", f"i32.const {k * 40503 + 1}", "i32.mul", f"{rng.choice(['i32x4', 'i8x16', 'i16x8'])}.splat", f"local.set {1 + k}")
    ops = ["i32x4.add", "i32x4.sub", "i32x4.mul", "i16x8.add", "i8x16.sub", "v128.xor", "v128.and", "v128.or", "i64x2.add",
           "i32x4.min_s", "i16x8.max_u", "i8x16.eq", "i16x8.mul", "i8x16.swizzle", "i32x4.dot_i16x8_s"]

    def stmt():
        a, b, d = (rng.randint(1, n) for _ in range(3))
        k = rng.random()
        if k < 0.75:
            w.e(f"local.get {a}", f"local.get {b}", rng.choice(ops), f"local.set {d}")
        elif k < 0.85:
            w.e(f"local.get {a}", f"local.get {a}", f"i32x4.extract_lane {rng.randrange(4)}", f"i32x4.shl", f"local.set {d}")
        elif k < 0.93:
            w.e(f"i32.const {rng.randrange(0, 4096, 4)}", f"local.get {a}", "v128.store", f"i32.const {rng.randrange(0, 4096, 4)}", "v128.load", f"local.set {d}")
        else:
            w.e(f"local.get {a}", "v128.any_true", "if", f"local.get {b}", f"local.set {d}", "else", f"local.get {a}", f"local.set {d}", "end")
    w.e("i32.const 12", f"local.set {i}", "loop $l")
    for _ in range(int(8000 * scale) + 100):
        stmt()
    w.e(f"local.get {i}", "i32.const 1", "i32.sub", f"local.tee {i}", "br_if $l", "end")
    for k in range(n):
        w.e(f"local.get {acc}", "i64.const 1099511628211", "i64.mul", f"local.get {1 + k}", "i64x2.extract_lane 0", "i64.xor",
            f"local.get {1 + k}", "i64x2.extract_lane 1", "i64.add", f"local.set {acc}")
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i32", "i64"]))


def deep_stack(rng, scale):
    n = max(300, int(3000 * scale))
    w = W(rng, mixed(rng, 24))
    i, acc = 1 + len(w.types), 2 + len(w.types)
    w.seed()
    w.e("i32.const 3", f"local.set {i}", "loop $l")
    tys = [rng.choice(T) for _ in range(n)]
    for k, t in enumerate(tys):
        w.value(t, 1)
        if k % 97 == 0:  # control flow under a deep stack
            w.value("i32", 1)
            w.e("if (result i32)")
            w.value("i32", 2)
            w.e("else")
            w.value("i32", 1)
            w.e("end", f"local.set {w.pick('i32')}")
    for k, t in reversed(list(enumerate(tys))):
        w.e(f"local.set {w.pick(t)}")
        if k % 5 == 0:
            w.e(f"local.get {acc}", "i64.const 31", "i64.mul", f"local.get {w.pick('i64')}", "i64.add", f"local.set {acc}")
        if k % 31 == 0:
            w.assign(1)
    w.e(f"local.get {i}", "i32.const 1", "i32.sub", f"local.tee {i}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i32", "i64"]))


def table(rng, scale):
    labels, n = max(16, int(3500 * scale)), max(64, int(9000 * scale))
    w = W(rng, mixed(rng, 12))
    i, x, acc = (1 + len(w.types) + k for k in range(3))
    w.seed()
    w.e(f"local.get 0\nlocal.set {x}", f"i32.const {3 * n}", f"local.set {i}", "loop $next", "block $out (result i64)")
    w.e("i64.const 5", "i32.const 9", "i64.const 77")  # dead operands below the label's result
    w.e(*[f"block $c{k} (param i64) (result i64)" for k in reversed(range(labels))])
    w.e(f"local.get {x}", f"i32.const {n + 3}", "i32.rem_u",
        "br_table " + " ".join(rng.choices([f"$c{k}" for k in range(labels)] + ["$out"], k=n)) + " $out")
    for k in range(labels):
        w.e("end", f"i64.const {rng.randrange(1 << 40)}", "i64.add")
        if k % 3 == 0:
            w.assign(1)
        if k % 2:
            w.e("br $out")
    w.e("br $out", "end")
    w.e(f"local.get {acc}", "i64.const 31", "i64.mul", "i64.add", f"local.set {acc}",
        f"local.get {x}", "i32.const 1103515245", "i32.mul", "i32.const 12345", "i32.add", "i32.const 7", "i32.rotl", f"local.set {x}",
        f"local.get {i}", "i32.const 1", "i32.sub", f"local.tee {i}", "br_if $next", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i32", "i32", "i64"]))


def straight(rng, scale):
    w = W(rng, mixed(rng, 60))
    acc = 1 + len(w.types)
    w.seed()
    while len(w.out) < 600000 * scale:
        w.assign(3) if rng.random() < 0.9 else w.store()
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(func(w, ["i64"]))


def calls(rng, scale):
    parts, sigs = [], []
    for k in range(24):
        ps = [rng.choice(T) for _ in range(rng.choice([0, 1, 2, 5, 8, 11, 20, 40]))]
        rs = [rng.choice(T) for _ in range(rng.choice([1, 1, 2, 4, 8]))]
        sigs.append((ps, rs))
        body = []
        for q, t in enumerate(rs):
            mine = [i for i, x in enumerate(ps) if x == t]
            body.append(f"{t}.const {q + 1}")
            for i in mine:
                body += [f"local.get {i}", f"{t}.add"]
        parts.append(f"(type $s{k} (func {' '.join(f'(param {t})' for t in ps)} {' '.join(f'(result {t})' for t in rs)}))")
        parts.append(f"(func $f{k} (type $s{k}) " + " ".join(body) + ")")
    parts.append("(table 24 24 funcref)\n(elem (i32.const 0) " + " ".join(f"$f{k}" for k in range(24)) + ")\n(global $g (mut i64) (i64.const 1))")
    w = W(rng, mixed(rng, 80))
    cnt, acc = 1 + len(w.types), 2 + len(w.types)
    w.seed()
    w.e("i32.const 4", f"local.set {cnt}", "loop $l")
    while len(w.out) < 40000 * scale + 400:
        k = rng.randrange(24)
        ps, rs = sigs[k]
        if rng.random() < 0.5:
            w.stmts(2, 2)
        if rng.random() < 0.15:
            w.e("global.get $g", f"local.get {w.pick('i64')}", "i64.add", "global.set $g")
        for t in ps:
            w.value(t, rng.choice([0, 0, 1]))
        w.e(*([f"i32.const {k}", f"call_indirect (type $s{k})"] if rng.random() < 0.4 else [f"call $f{k}"]))
        for t in reversed(rs):
            w.e(f"local.set {w.pick(t)}")
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}", "global.get $g", "i64.add")
    return wrap(*parts, func(w, ["i32", "i64"]))


def exceptions(rng, scale):
    parts = ["(tag $a (param i32))", "(tag $b (param i64 i32))", "(tag $c)",
             "(func $maybe (param i32 i64) (result i32)\n  (if (i32.eqz (i32.and (local.get 0) (i32.const 3))) (then (throw $a (local.get 0))))"
             "\n  (if (i32.eq (i32.and (local.get 0) (i32.const 7)) (i32.const 5)) (then (throw $b (local.get 1) (local.get 0))))"
             "\n  (if (i32.eq (i32.and (local.get 0) (i32.const 15)) (i32.const 9)) (then (throw $c)))\n  (i32.mul (local.get 0) (i32.const 31)))"]
    w = W(rng, mixed(rng, 30))
    cnt, ex, acc = (1 + len(w.types) + k for k in range(3))
    w.seed()
    w.e("i32.const 3", f"local.set {cnt}", "loop $l")
    for k in range(int(700 * scale) + 20):
        w.stmts(rng.randint(1, 3), 2)
        a, b, c, d = (f"${x}{k}" for x in "pqrs")
        ref = rng.random() < 0.3
        w.e(f"block {d}", f"block {c} (result exnref)" if ref else f"block {c}", f"block {b} (result i64 i32)", f"block {a} (result i32)")
        w.e(f"try_table (catch $a {a}) (catch $b {b}) " + (f"(catch_all_ref {c})" if ref else f"(catch_all {c})"))
        for _ in range(rng.randint(1, 3)):
            w.value("i32", 1)
            w.value("i64", 1)
            w.e("call $maybe", f"local.set {w.pick('i32')}")
            w.stmts(1, 1)
        if rng.random() < 0.3:
            w.value("i32", 1)
            w.e("if")
            w.value("i64", 0)
            w.value("i32", 0)
            w.e("throw $b", "end")
        w.e("end", f"br {d}", "end", f"local.set {w.pick('i32')}", f"br {d}", "end", f"local.set {w.pick('i32')}",
            f"local.set {w.pick('i64')}", f"br {d}", "end")
        if ref:
            w.e(f"local.set {ex}")
        w.e(f"local.get {acc}", f"i64.const {k + 3}", "i64.mul", "i64.const 1", "i64.add", f"local.set {acc}", "end")
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(*parts, func(w, ["i32", "exnref", "i64"]))


def wide(rng, scale):
    """Signatures past the register ABI (64 parameter slots, 8 results), and wide branches."""
    parts, sigs = ["(tag $t (param i32))"], []
    shapes = [(0, 9), (65, 1), (3, 20), (90, 40), (64, 8), (200, 0), (700, 600), (5, 300)]
    for k, (np, nr) in enumerate(shapes):
        ps, rs = [rng.choice(T + ["v128"] * (k % 2)) for _ in range(np)], [rng.choice(T) for _ in range(nr)]
        sigs.append((ps, rs))
        body = []
        for i, t in enumerate(ps):
            x = f"(local.get {i})"
            v = {"i32": f"(i64.extend_i32_u {x})", "i64": x, "f32": f"(i64.trunc_sat_f32_s {x})", "f64": f"(i64.trunc_sat_f64_s {x})",
                 "v128": f"(i64x2.extract_lane 0 {x})"}[t]
            body.append(f"(local.set $s (i64.add (i64.rotl (local.get $s) (i64.const 5)) {v}))")
        if k in (3, 6):
            body.append(f"(if (i32.eqz (i32.and (local.get {ps.index('i32')}) (i32.const 3))) (then (throw $t (i32.const {k}))))")
        out = []
        for i, t in enumerate(rs):
            v = f"(i64.mul (local.get $s) (i64.const {2 * i + 1}))"
            out.append({"i32": f"(i32.wrap_i64 {v})", "i64": v, "f32": f"(f32.convert_i64_s {v})", "f64": f"(f64.convert_i64_s {v})"}[t])
        sig = " ".join(f"(param {t})" for t in ps) + " " + " ".join(f"(result {t})" for t in rs)
        parts += [f"(type $w{k} (func {sig}))", f"(func $g{k} (type $w{k}) (local $s i64)\n" + "\n".join(body + out) + ")"]
    parts.append(f"(table {len(shapes)} funcref)\n(elem (i32.const 0) " + " ".join(f"$g{k}" for k in range(len(shapes))) + ")")
    w = W(rng, mixed(rng, 40) + ["v128"] * 3)
    cnt, acc = 1 + len(w.types), 2 + len(w.types)
    w.types = w.types[:-3]
    w.seed()
    vec = 1 + len(w.types)

    def push(ts):
        for t in ts:
            w.e(f"local.get {vec + rng.randrange(3)}" if t == "v128" else f"local.get {w.pick(t)}")

    def drop(ts):
        for t in reversed(ts):
            w.e(f"local.set {w.pick(t)}")
    for v in range(3):
        w.e("local.get 0", "i32x4.splat", f"local.set {vec + v}")
    many = [[rng.choice(T) for _ in range(300)] for _ in range(2)]
    w.e("i32.const 4", f"local.set {cnt}", "loop $l")
    for _ in range(int(40 * scale) + 6):
        w.stmts(2, 2)
        k = rng.randrange(len(shapes))
        ps, rs = sigs[k]
        call = [f"i32.const {k}", f"call_indirect (type $w{k})"] if rng.random() < 0.4 else [f"call $g{k}"]
        w.e("i32.const 7", "i64.const 9")  # operands below the call
        if k in (3, 6) or rng.random() < 0.2:
            out = " ".join(f"(result {t})" for t in rs)
            w.e("block $caught (result i32)", f"block $ok {out}", "try_table (catch $t $caught)")
            push(ps)
            w.e(*call, "br $ok", "end", "unreachable", "end")
            drop(rs)
            w.e("i32.const 0", "end", f"local.set {w.pick('i32')}")
        else:
            push(ps)
            w.e(*call)
            drop(rs)
        w.e(f"local.set {w.pick('i64')}", f"local.set {w.pick('i32')}")
        if rng.random() < 0.5:  # a branch with many operands over junk
            ts = rng.choice(many)
            out = " ".join(f"(result {t})" for t in ts)
            w.e(f"block $b {out}", "i64.const 1", "f32.const 2")
            push(ts)
            w.value("i32", 1)
            w.e(*rng.choice([["br_if $b"], ["i32.const 1", "i32.and", "br_table $b $b"]]))
            if w.out[-1] == "br_if $b":
                w.e("br $b")
            w.e("end")
            drop(ts)
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    w.types = w.types + ["v128"] * 3
    return wrap(*parts, func(w, ["i32", "i64"]))


def export(rng, scale):
    n, m = 90, 30
    inner = "(func $sum " + "(param i64) " * n + "(result i64) " + "(i64.const 1) " + " ".join(
        f"(i64.const {2 * i + 3}) i64.mul (local.get {i}) i64.add" for i in range(n)) + ")"
    tys = [rng.choice(["i32", "i64"]) for _ in range(m)]
    body = ["(local.set $x (call $sum " + " ".join(f"(i64.add (i64.extend_i32_u (local.get 0)) (i64.const {i}))" for i in range(n)) + "))"]
    for i, t in enumerate(tys):
        v = f"(i64.rotl (local.get $x) (i64.const {i}))"
        body.append(v if t == "i64" else f"(i32.wrap_i64 {v})")
    return wrap(inner, f'(func (export "run") (param i32) (result {" ".join(tys)}) (local $x i64)\n' + "\n".join(body) + ")")


FOLD = ["i64.const 1099511628211", "i64.mul", "i64.xor"]


def tails(rng, scale):
    """Interpreters in tail-call style: every handler is a large function that tail calls the next one."""
    parts = ["(tag $x (param i64))"]
    groups = []
    for g, nr in enumerate((1, 12)):
        rs = ["i64"] + [rng.choice(T) for _ in range(nr - 1)]
        shapes = [["i32"] + [rng.choice(T) for _ in range(np)] for np in (2, 9, 40, 64, 130)]
        groups.append((rs, shapes))
        for k, ps in enumerate(shapes):
            parts.append(f"(type $t{g}_{k} (func " + " ".join(f"(param {t})" for t in ps) + " " + " ".join(f"(result {t})" for t in rs) + "))")
    names = [f"$t{g}_{k}" for g in range(2) for k in range(5)]
    parts += ["(table $t 10 funcref)\n(elem (table $t) (i32.const 0) func " + " ".join(n.replace("$t", "$f") for n in names) + ")",
              "(table $o 10 funcref)\n(elem (table $o) (i32.const 0) func " + " ".join(n.replace("$t", "$f") for n in names) + ")"]
    for g, (rs, shapes) in enumerate(groups):
        for k, ps in enumerate(shapes):
            w = W(rng, ps[1:] + T * 2)
            cnt, acc = 1 + len(w.types), 2 + len(w.types)
            for i, t in enumerate(T * 2):
                w.e("local.get 0", f"i32.const {i * 77773}", "i32.xor", *({"i32": [], "i64": ["i64.extend_i32_u"]}.get(t, [f"{t}.convert_i32_s"])),
                    f"local.set {len(ps) + i}")
            while len(w.out) < (30000 if k == 1 else 2500) * scale:
                w.stmts(4, 3, cnt)
            w.e("local.get 0", "i32.eqz", "if")
            w.checksum(acc)
            if g:
                w.e(f"local.get {w.pick('i32')}", "i32.const 3", "i32.and", "i32.eqz", "if", f"local.get {acc}", "throw $x", "end")
            for i, t in enumerate(rs):
                w.e(f"local.get {acc}", f"i64.const {2 * i + 1}", "i64.mul", *({"i64": [], "i32": ["i32.wrap_i64"]}.get(t, [f"{t}.convert_i64_s"])))
            w.e("return", "end")
            for j in rng.sample(range(5), 5) + [k]:
                last = j == k and w.out[-1] == "end" and w.out.count("return") > 5
                if not last:
                    w.e("local.get 0", f"local.get {w.pick('i32')}", "i32.add", "i32.const 5", "i32.rem_u", f"i32.const {j}", "i32.eq", "if")
                guarded = rng.random() < 0.3
                if guarded:
                    w.e("block $no", "try_table (catch_all $no)")
                w.e("i64.const 3", "local.get 0", "i32.const 1", "i32.sub")
                for t in shapes[j][1:]:
                    w.value(t, rng.choice([0, 0, 1]))
                n = 5 * g + j
                w.e(*rng.choice([[f"return_call $f{g}_{j}"], [f"i32.const {n}", f"return_call_indirect $t (type $t{g}_{j})"],
                                 [f"i32.const {n}", f"return_call_indirect $o (type $t{g}_{j})"], [f"ref.func $f{g}_{j}", f"return_call_ref $t{g}_{j}"]]))
                if guarded:
                    w.e("end", "end", "unreachable")
                if not last:
                    w.e("end")
            w.e("unreachable")
            parts.append(f"(func $f{g}_{k} (type $t{g}_{k}) (local " + " ".join(T * 2 + ["i32", "i64"]) + ")\n  " + "\n  ".join(w.out) + ")")
    body = []
    for g, (rs, shapes) in enumerate(groups):
        for k, ps in enumerate(shapes):
            out = " ".join(f"(result {t})" for t in rs)
            body += ["block $next", "block $caught (result i64)", f"block $ok {out}", "try_table (catch $x $caught)", f"i32.const {40 + k}"]
            for i, t in enumerate(ps[1:]):
                body += ["local.get 0", f"i32.const {i * 31 + k}", "i32.add", *({"i32": [], "i64": ["i64.extend_i32_s"]}.get(t, [f"{t}.convert_i32_s"]))]
            body += [f"call $f{g}_{k}", "br $ok", "end", "unreachable", "end"]
            for t in reversed(rs):
                body += [*({"i64": [], "i32": ["i64.extend_i32_u"]}.get(t, [f"i64.trunc_sat_{t}_s"])), "local.get 1", *FOLD, "local.set 1"]
            body += ["br $next", "end", "local.get 1", *FOLD, "local.set 1", "end"]
    parts.append('(func (export "run") (param i32) (result i64) (local i64)\n  ' + "\n  ".join(body) + "\n  local.get 1)")
    return wrap(*parts)


def refs(rng, scale):
    """Calls through references and through typed, second and 64-bit tables, inside and outside try_table, and table operations."""
    parts, sigs = ["(tag $x (param i32))"], []
    for k in range(10):
        ps = ["i32"] + [rng.choice(T) for _ in range([0, 1, 3, 7, 9, 20, 63, 80, 2, 100][k])]
        rs = [rng.choice(T) for _ in range([1, 2, 1, 8, 1, 3, 1, 1, 12, 30][k])]
        sigs.append((ps, rs))
        parts.append(f"(type $s{k} (func {' '.join(f'(param {t})' for t in ps)} {' '.join(f'(result {t})' for t in rs)}))")
        for v in range(3):
            body = ["(if (i32.eq (i32.and (local.get 0) (i32.const 31)) (i32.const %d)) (then (throw $x (local.get 0))))" % (v + 3)]
            for q, t in enumerate(rs):
                body.append(f"{t}.const {q + v + 1}")
                for i in (i for i, x in enumerate(ps) if x == t):
                    body += [f"local.get {i}", f"{t}.add"]
            parts.append(f"(func $f{k}_{v} (type $s{k}) " + " ".join(body) + ")")
        parts.append(f"(table $u{k} 3 8 (ref null $s{k}))\n(elem (table $u{k}) (i32.const 0) (ref null $s{k}) " +
                     " ".join(f"(ref.func $f{k}_{v})" for v in range(3)) + ")")
    every = " ".join(f"$f{k}_{v}" for k in range(10) for v in range(3))
    parts += [f"(table $p 40 64 funcref)\n(table $q i64 40 64 funcref)\n(elem $all func {every})\n(elem (table $p) (i32.const 0) func {every})",
              f"(elem (table $q) (offset (i64.const 0)) func {every})"]
    w = W(rng, mixed(rng, 60))
    cnt, acc = 1 + len(w.types), 2 + len(w.types)
    w.seed()
    w.e("i32.const 3", f"local.set {cnt}", "loop $l")
    while len(w.out) < 50000 * scale + 600:
        k = rng.randrange(10)
        ps, rs = sigs[k]
        if rng.random() < 0.5:
            w.stmts(2, 2)
        guarded = rng.random() < 0.6
        out = " ".join(f"(result {t})" for t in rs)
        if guarded:
            w.e("block $no (result i32)", f"block $ok {out}", "try_table (catch $x $no)")
        for i, t in enumerate(ps):
            w.value(t, rng.choice([0, 0, 1]))
            if i == 0 and not guarded:
                w.e("i32.const -32", "i32.and")
        v = rng.randrange(3)
        w.e(*rng.choice([[f"ref.func $f{k}_{v}", f"call_ref $s{k}"], [f"i32.const {v}", f"table.get $u{k}", f"call_ref $s{k}"],
                         [f"i32.const {v}", f"table.get $u{k}", "ref.as_non_null", f"call_ref $s{k}"],
                         [f"i32.const {v}", f"call_indirect $u{k} (type $s{k})"], [f"i32.const {3 * k + v}", f"call_indirect $p (type $s{k})"],
                         [f"i64.const {3 * k + v}", f"call_indirect $q (type $s{k})"]]))
        if guarded:
            w.e("br $ok", "end", "unreachable", "end")
        for t in reversed(rs):
            w.e(f"local.set {w.pick(t)}")
        if guarded:
            w.e("i32.const 1", "end", f"local.set {w.pick('i32')}")
        if rng.random() < 0.3:
            x, y, n = rng.randrange(30), rng.randrange(30), rng.randrange(1, 10)
            w.e(*rng.choice([[f"i32.const {x}", f"i32.const {x}", f"i32.const {n % (31 - x)}", "table.init $p $all"],
                             [f"i64.const {x}", f"i32.const {x}", f"i32.const {n % (31 - x)}", "table.copy $q $p"],
                             [f"i32.const {30 + y % 10}", f"ref.func $f{k}_{v}", "table.set $p"],
                             [f"i64.const {30 + y % 10}", f"ref.func $f{k}_{v}", "i64.const 1", "table.fill $q"],
                             ["table.size $p", f"local.set {w.pick('i32')}"], ["table.size $q", f"local.set {w.pick('i64')}"],
                             ["ref.null func", "i32.const 1", "table.grow $p", f"local.set {w.pick('i32')}"],
                             [f"i32.const {30 + y % 10}", "table.get $p", "ref.is_null", f"local.set {w.pick('i32')}"],
                             ["block $null", f"i32.const {v}", f"table.get $u{k}", "br_on_null $null", "drop", f"i32.const {x}", f"local.set {w.pick('i32')}", "end"]]))
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(*parts, func(w, ["i32", "i64"]))


def memories(rng, scale):
    """Three memories, one of them 64-bit: every access width, atomics, bulk operations across memories, size and grow."""
    parts = ["(memory $n i64 2 20)\n(memory $o 1 9)\n(data $d \"" + "".join(f"\\{rng.randrange(256):02x}" for _ in range(200)) + "\")"]
    w = W(rng, mixed(rng, 50))
    cnt, acc = 1 + len(w.types), 2 + len(w.types)
    w.seed()
    mems = [("", "i32"), (" $n", "i64"), (" $o", "i32")]

    def addr(a, mask=0x7FF8):
        w.value(a, 1)
        w.e(f"{a}.const {mask}", f"{a}.and")
    loads = {"i32": ["load", "load8_s", "load8_u", "load16_s", "load16_u"], "f32": ["load"], "f64": ["load"],
             "i64": ["load", "load8_s", "load8_u", "load16_s", "load16_u", "load32_s", "load32_u"]}
    stores = {"i32": ["store", "store8", "store16"], "i64": ["store", "store8", "store16", "store32"], "f32": ["store"], "f64": ["store"]}
    w.e("i32.const 3", f"local.set {cnt}", "loop $l")
    while len(w.out) < 120000 * scale + 600:
        (m, a), k = rng.choice(mems), rng.random()
        off = f" offset={rng.choice([0, 3, 16, 4096])}"
        if k < 0.3:
            t = rng.choice(T)
            addr(a)
            w.e(f"{t}.{rng.choice(loads[t])}{m}{off}", f"local.set {w.pick(t)}")
        elif k < 0.55:
            t = rng.choice(T)
            addr(a)
            w.value(t, 1)
            w.e(f"{t}.{rng.choice(stores[t])}{m}{off}")
        elif k < 0.75:
            t = rng.choice(["i32", "i64"])
            width = rng.choice(["", "8", "16"] + (["32"] if t == "i64" else []))
            op = rng.choice(["add", "sub", "and", "or", "xor", "xchg", "cmpxchg", "load", "store"])
            addr(a)
            if op != "load":
                w.value(t, 1)
            if op == "cmpxchg":
                w.value(t, 1)
            u = "_u" if width else ""
            w.e(f"{t}.atomic.{op}{width}{u if op == 'load' else ''}{m}" if op in ("load", "store") else f"{t}.atomic.rmw{width}.{op}{u}{m}")
            if op != "store":
                w.e(f"local.set {w.pick(t)}")
        elif k < 0.83:
            n, b = rng.choice(mems)
            addr(a)
            addr(b)
            small = "i32" if "i32" in (a, b) else "i64"
            w.e(f"{small}.const {rng.randrange(300)}", f"memory.copy{m or ' 0'}{n or ' 0'}")
        elif k < 0.88:
            addr(a)
            w.value("i32", 0)
            w.e(f"{a}.const {rng.randrange(200)}", f"memory.fill{m}")
        elif k < 0.92:
            addr(a)
            w.e("i32.const 7", f"i32.const {rng.randrange(190)}", f"memory.init{m or ' 0'} $d")
        elif k < 0.95:
            w.e(f"memory.size{m}", f"local.set {w.pick(a)}")
        elif k < 0.96 and m:
            w.e(f"{a}.const 1", f"memory.grow{m}", f"local.set {w.pick(a)}")
        else:
            w.stmts(1, 2)
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    for m, a in mems:
        w.e(f"{a}.const 32760", f"local.set {cnt if a == 'i32' else acc + 1}", "loop $s")
        x = cnt if a == "i32" else acc + 1
        w.e(f"local.get {acc}", "i64.const 31", "i64.mul", f"local.get {x}", f"i64.load{m}", "i64.add", f"local.set {acc}",
            f"local.get {x}", f"{a}.const 8", f"{a}.sub", f"local.tee {x}", f"{a}.const 0", f"{a}.ne", "br_if $s", "end")
    w.e(f"local.get {acc}")
    return wrap(*parts, func(w, ["i32", "i64", "i64"]))


def objects(rng, scale):
    """Structures, arrays, i31 and casts, allocated until the collector runs many times, with constructors of up to 150 operands."""
    big = [rng.choice(T + ["i8", "i16"]) for _ in range(100)]
    parts = ["(rec (type $p (sub (struct (field (mut i32)) (field (mut i64)) (field (mut f64)) (field (mut (ref null $p))))))\n"
             "(type $q (sub $p (struct (field (mut i32)) (field (mut i64)) (field (mut f64)) (field (mut (ref null $p))) (field (mut i8)) (field (mut f32))))))",
             "(type $b (array (mut i8)))\n(type $l (array (mut i64)))\n(type $r (array (mut (ref null $p))))",
             "(type $big (struct " + " ".join(f"(field (mut {t}))" for t in big) + "))",
             "(func $len (param (ref null $p)) (result i32) (local i32)\n  (block $z (loop $n (br_if $z (ref.is_null (local.get 0)))"
             " (local.set 1 (i32.add (i32.mul (local.get 1) (i32.const 31)) (struct.get $p 0 (local.get 0)))) (local.set 0 (struct.get $p 3 (local.get 0))) (br $n)))\n"
             "  (local.get 1))"]
    w = W(rng, mixed(rng, 40))
    cnt, acc = 1 + len(w.types), 2 + len(w.types)
    P, Bs, L, R, G = (acc + 1 + 4 * i for i in range(5))
    w.seed()

    def make(kind, depth=1):
        for t in ("i32", "i64", "f64"):
            w.value(t, depth)
        w.e("ref.null $p")
        if kind == "q":
            w.value("i32", 0)
            w.value("f32", 0)
        w.e(f"struct.new ${kind}")
    for i in range(4):
        make(rng.choice("pq"))
        w.e(f"local.set {P + i}", "i32.const 9", "i32.const 64", "array.new $b", f"local.set {Bs + i}", "i64.const 5", "i32.const 64", "array.new $l", f"local.set {L + i}")
        w.e("ref.null $p", "i32.const 64", "array.new $r", f"local.set {R + i}")
        for t in big:
            w.value("i32" if t[1:] in ("8", "16") else t, 0)
        w.e("struct.new $big", f"local.set {G + i}")
    w.e("i32.const 12", f"local.set {cnt}", "loop $l")

    def index():
        w.value("i32", 1)
        w.e("i32.const 63", "i32.and")
    while len(w.out) < 60000 * scale + 1200:
        i, j, k = rng.randrange(4), rng.randrange(4), rng.random()
        if k < 0.16:
            make(rng.choice("pq"))
            w.e(f"local.set {P + i}")
            if rng.random() < 0.5:
                w.e(f"local.get {R + j}")
                index()
                w.e(f"local.get {P + i}", "array.set $r")
        elif k < 0.24:  # a list through the third field, cut so that the live data stays small
            w.e(f"local.get {P + i}", f"local.get {P + j}", "ref.eq", "i32.eqz", "if", f"local.get {P + j}", "ref.null $p", "struct.set $p 3",
                f"local.get {P + i}", f"local.get {P + j}", "struct.set $p 3", "end")
        elif k < 0.38:
            q = rng.randrange(3)
            t = ("i32", "i64", "f64")[q]
            w.e(f"local.get {P + i}")
            w.value(t, 1)
            w.e(f"struct.set $p {q}", f"local.get {P + j}", f"struct.get $p {q}", f"local.set {w.pick(t)}")
        elif k < 0.46:
            w.e("block $not (result (ref null $p))", f"local.get {P + i}", "br_on_cast_fail $not (ref null $p) (ref $q)",
                f"struct.get_{rng.choice('su')} $q 4", f"local.set {w.pick('i32')}", "ref.null $p", "end", "drop")
        elif k < 0.52:
            w.e(f"local.get {P + i}", "ref.test (ref $q)", f"local.set {w.pick('i32')}")
        elif k < 0.60:
            w.e(f"local.get {Bs + i}")
            index()
            w.value("i32", 1)
            w.e("array.set $b", f"local.get {Bs + j}")
            index()
            w.e(f"array.get_{rng.choice('su')} $b", f"local.set {w.pick('i32')}")
        elif k < 0.68:
            w.e(f"local.get {L + i}")
            index()
            w.value("i64", 1)
            w.e("array.set $l", f"local.get {L + j}")
            index()
            w.e("array.get $l", f"local.set {w.pick('i64')}")
        elif k < 0.72:
            n = rng.choice([64, 65, 100, 150])
            for _ in range(n):
                w.value("i64", 0)
            w.e(f"array.new_fixed $l {n}", f"local.set {L + i}")
        elif k < 0.76:
            for t in big:
                w.value("i32" if t[1:] in ("8", "16") else t, 0)
            w.e("struct.new $big", f"local.set {G + i}")
        elif k < 0.80:
            q = rng.randrange(100)
            t = big[q]
            small = t in ("i8", "i16")
            w.e(f"local.get {G + i}", f"struct.get{'_' + rng.choice('su') if small else ''} $big {q}", f"local.set {w.pick('i32' if small else t)}")
        elif k < 0.84:
            w.e(f"local.get {R + i}")
            index()
            w.e("array.get $r", "call $len", f"local.set {w.pick('i32')}")
        elif k < 0.87:
            w.e(f"local.get {Bs + i}", "i32.const 3", f"local.get {Bs + j}", "i32.const 9", "i32.const 40", "array.copy $b $b")
        elif k < 0.90:
            w.value("i32", 1)
            w.e("ref.i31", "i31.get_s", f"local.set {w.pick('i32')}")
        elif k < 0.92:
            w.e("i64.const 3", "i32.const 2000", "array.new $l", "array.len", f"local.set {w.pick('i32')}")
        else:
            w.stmts(1, 2)
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    for i in range(4):
        w.e(f"local.get {P + i}", "ref.null $p", "struct.set $p 3")
        w.e(f"local.get {P + i}", "call $len", "i64.extend_i32_u", f"local.get {acc}", *FOLD, f"local.set {acc}")
        w.e(f"local.get {L + i}", "i32.const 17", "array.get $l", f"local.get {acc}", *FOLD, f"local.set {acc}")
    w.e(f"local.get {acc}")
    refs = [f"(ref null ${t})" for t in ("p", "b", "l", "r", "big") for _ in range(4)]
    return wrap(*parts, func(w, ["i32", "i64", *refs]))


def switches(rng, scale):
    """Continuations: hundreds of generators resumed from one function, with exceptions out of them, and clauses that carry 70 values."""
    many, back = 70, 66
    parts = ["(type $f (func (param i32) (result i64)))\n(type $c (cont $f))", "(tag $y (param i64) (result i32))\n(tag $x (param i64))",
             f"(type $fw (func {'(param i32) ' * back}(result i64)))\n(type $cw (cont $fw))",
             f"(tag $w {'(param i64) ' * many}{'(result i32) ' * back})", "(elem declare func $gen $genw)",
             "(func $gen (type $f) (local $n i32) (local $s i64)\n  (local.set $n (i32.const 3))\n  (loop $l\n"
             "    (local.set $s (i64.add (i64.mul (local.get $s) (i64.const 31)) (i64.extend_i32_u (local.get 0))))\n"
             "    (if (i32.eq (i32.and (local.get 0) (i32.const 15)) (i32.const 5)) (then (throw $x (local.get $s))))\n"
             "    (local.set 0 (suspend $y (local.get $s)))\n"
             "    (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))\n  (local.get $s))",
             "(func $genw (type $fw) (local $n i32) (local $s i64)\n  (local.set $n (i32.const 2))\n  (loop $l\n    " +
             "\n    ".join(f"(local.set $s (i64.add (i64.rotl (local.get $s) (i64.const 5)) (i64.extend_i32_u (local.get {i}))))" for i in range(back)) + "\n    " +
             "(suspend $w " + " ".join(f"(i64.add (local.get $s) (i64.const {i}))" for i in range(many)) + ")\n    " +
             " ".join(f"local.set {i}" for i in reversed(range(back))) +
             "\n    (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))\n  (local.get $s))"]
    w = W(rng, mixed(rng, 40))
    cnt, acc, C, CW = (1 + len(w.types) + k for k in range(4))
    w.seed()
    fold = [f"local.get {acc}", *FOLD, f"local.set {acc}"]
    w.e("i32.const 3", f"local.set {cnt}", "loop $l")
    while len(w.out) < 45000 * scale + 600:
        w.stmts(2, 2)
        big, guarded = rng.random() < 0.2, rng.random() < 0.6
        con, t, tag, n, r = (CW, "$cw", "$w", many, back) if big else (C, "$c", "$y", 1, 1)
        w.e(f"ref.func {'$genw' if big else '$gen'}", f"cont.new {t}", f"local.set {con}")
        w.e("block $all", "block $no (result i64)", "block $done (result i64)", "loop $again", f"block $on {'(result i64) ' * n}(result (ref null {t}))")
        if guarded:
            w.e("try_table (catch $x $no)")
        for _ in range(r):
            w.value("i32", rng.choice([0, 0, 1]))
            if not guarded and not big:
                w.e("i32.const -2", "i32.and")
        w.e(f"local.get {con}", f"resume {t} (on {tag} $on)", "br $done")
        if guarded:
            w.e("end", "unreachable")
        w.e("end", f"local.set {con}")
        for _ in range(n):
            w.e(*fold)
        w.e(f"local.get {acc}", "i32.wrap_i64", f"local.set {w.pick('i32')}", "br $again", "end", "unreachable", "end", *fold, "br $all", "end",
            "i64.const 77", "i64.add", *fold, "end")
    w.e(f"local.get {cnt}", "i32.const 1", "i32.sub", f"local.tee {cnt}", "br_if $l", "end")
    w.checksum(acc)
    w.e(f"local.get {acc}")
    return wrap(*parts, func(w, ["i32", "i64", "(ref null $c)", "(ref null $cw)"]))


KINDS = {"dispatch": cases, "nested": lambda r, s: cases(r, s, nested=True), "trap": lambda r, s: cases(r, s, trap=True),
         "locals": many_locals, "vectors": vectors, "stack": deep_stack, "table": table, "straight": straight,
         "calls": calls, "wide": wide, "export": export, "eh": exceptions,
         "tail": tails, "refs": refs, "memories": memories, "gc": objects, "cont": switches}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out")
    ap.add_argument("--scale", type=float, default=1.0)
    ap.add_argument("--seed", default="giant")
    ap.add_argument("--kinds", default=",".join(KINDS))
    o = ap.parse_args()
    d = pathlib.Path(o.out)
    d.mkdir(parents=True, exist_ok=True)
    for k in o.kinds.split(","):
        (d / f"{k}.wat").write_text(KINDS[k](random.Random(f"{o.seed}/{k}"), o.scale))


if __name__ == "__main__":
    main()
