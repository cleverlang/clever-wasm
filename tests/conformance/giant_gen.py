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


KINDS = {"dispatch": cases, "nested": lambda r, s: cases(r, s, nested=True), "trap": lambda r, s: cases(r, s, trap=True),
         "locals": many_locals, "vectors": vectors, "stack": deep_stack, "table": table, "straight": straight,
         "calls": calls, "wide": wide, "export": export, "eh": exceptions}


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
