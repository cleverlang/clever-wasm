#!/usr/bin/env python3
"""High-register-pressure random Wasm programs for tests/conformance/run_jit_stress.py.

`module(rng, opts)` returns (wat, exports): a module whose exported functions keep 20..40 locals of
i32 / i64 / f32 / f64 (and v128 with opts.simd) live across 1..4 nested counted loops, and mix into
them: swap and rotate cycles through the operand stack (parallel moves on the back-edges), diamonds,
br_table switches, multi-value blocks and calls, direct / indirect / tail calls, loads and stores of
every width at masked addresses, memory.fill / memory.copy / memory.grow / memory.size and globals.
Every loop is counted, helpers only call lower-numbered helpers, so every call terminates; division
and conversion guard their operands, so most calls run to the end. Each export folds all its locals
into the results and stores them to memory, so a value that a clobbered register corrupts is seen.
"""
import random

TYPES = ["i32", "i64", "f32", "f64"]
I32_EDGE = [0, 1, 2, 3, 7, 31, 32, 63, 255, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, -0x80000000, -1, -2, 0x55555555]
I64_EDGE = [0, 1, 31, 32, 63, 64, 0xFFFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF, -0x8000000000000000, -1, 0x123456789ABCDEF]
F_EDGE = ["0", "-0", "1", "-1", "0.5", "1.5", "2.5", "-2.5", "inf", "-inf", "nan", "3.4e38", "1e-40", "4294967296",
          "2147483648", "-2147483649", "0x1p-126", "123.456"]
PAGE = 65536
MEM_PAGES, MEM_MAX = 1, 3


class Fn:
    def __init__(self, name, params, results, nlocals, rng, opts):
        self.name, self.params, self.results = name, params, results
        tys = TYPES + (["v128"] if opts.simd else [])
        weights = [5, 4, 2, 2] + ([1] if opts.simd else [])
        if opts.pure:
            tys, weights = ["i32", "i64"], [3, 2]
        self.locals = [rng.choices(tys, weights)[0] for _ in range(nlocals)]
        self.counters = []  # local indices of loop counters (read-only for random statements)
        self.all = list(params) + self.locals

    def of(self, t, writable=False):
        return [i for i, x in enumerate(self.all) if x == t and not (writable and i in self.counters)]

    def new_counter(self):
        self.all.append("i32")
        self.locals.append("i32")
        self.counters.append(len(self.all) - 1)
        return self.counters[-1]


class Gen:
    def __init__(self, rng, opts):
        self.r, self.o = rng, opts
        self.helpers = []  # (name, params, results, tail)
        self.sigs = {}  # (params, results) -> type name
        self.table = []  # function names in table order
        self.indirect = {}  # type name -> (first table index, count)
        self.globals = []
        self.label = 0
        self.lstack = []  # (counter local, limit) of each enclosing loop

    # ---------------------------------------------------------------- values
    def const(self, t):
        r = self.r
        if t == "i32":
            v = r.choice(I32_EDGE) if r.random() < 0.6 else r.randrange(-1 << 31, 1 << 31)
            return f"(i32.const {v})"
        if t == "i64":
            v = r.choice(I64_EDGE) if r.random() < 0.6 else r.randrange(-1 << 63, 1 << 63)
            return f"(i64.const {v})"
        if t == "v128":
            return "(v128.const i32x4 " + " ".join(str(r.randrange(1 << 32)) for _ in range(4)) + ")"
        v = r.choice(F_EDGE) if r.random() < 0.6 else repr(r.uniform(-1e6, 1e6))
        return f"({t}.const {v})"

    def get(self, f, t):
        c = f.of(t)
        return f"(local.get {self.r.choice(c)})" if c else self.const(t)

    def addr(self, f, size):
        # in bounds of the first page: (x & mask) + offset <= PAGE - size
        mask = self.r.choice([0xFF, 0xFFF, 0x3FF8, 0x7FFF])
        off = self.r.choice([0, 0, 1, 8, 13, 256, 4096])
        if off + mask + size > PAGE:
            off = 0
        return f"(i32.and {self.get(f, 'i32')} (i32.const {mask}))", off

    def expr(self, f, t, d):
        r = self.r
        if d <= 0 or r.random() < 0.18:
            return self.get(f, t) if r.random() < 0.85 else self.const(t)
        k = r.random()
        if t == "v128":
            return self.vexpr(f, d)
        if self.o.pure:
            k = 0.11 + k * 0.89 if k < 0.11 else k
            if 0.19 <= k < 0.27:  # no calls, no float conversions
                k = 0.3
        if k < 0.06:
            return self.load(f, t)
        if k < 0.1 and self.globals:
            g = [i for i, (gt, _) in enumerate(self.globals) if gt == t]
            if g:
                return f"(global.get {r.choice(g)})"
        if k < 0.15:
            return f"(select {self.expr(f, t, d - 1)} {self.expr(f, t, d - 1)} {self.cond(f, d - 1)})"
        if k < 0.19 and d >= 2:
            return f"(if (result {t}) {self.cond(f, d - 1)} (then {self.expr(f, t, d - 1)}) (else {self.expr(f, t, d - 1)}))"
        if k < 0.23 and self.helpers and d >= 2:
            call = self.call_expr(f, t, d - 1)
            if call:
                return call
        if k < 0.27:
            return self.convert(f, t, d - 1)
        if t in ("i32", "i64"):
            return self.iexpr(f, t, d)
        return self.fexpr(f, t, d)

    def cond(self, f, d):
        r = self.r
        t = r.choice(["i32", "i64"] if self.o.pure else TYPES)
        if t in ("i32", "i64") and r.random() < 0.5:
            op = r.choice(["eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"])
        elif t in ("i32", "i64"):
            return f"({t}.eqz {self.expr(f, t, d)})" if t == "i64" or r.random() < 0.5 else self.expr(f, "i32", d)
        else:
            op = r.choice(["eq", "ne", "lt", "gt", "le", "ge"])
        return f"({t}.{op} {self.expr(f, t, d)} {self.expr(f, t, d)})"

    def iexpr(self, f, t, d):
        r = self.r
        k = r.random()
        if k < 0.12:
            op = r.choice(["clz", "ctz", "popcnt", "extend8_s", "extend16_s"] + (["extend32_s"] if t == "i64" else []))
            return f"({t}.{op} {self.expr(f, t, d - 1)})"
        if k < 0.2:
            return f"({t}.extend_i32_{r.choice('su')} {self.expr(f, 'i32', d - 1)})" if t == "i64" else \
                f"(i32.wrap_i64 {self.expr(f, 'i64', d - 1)})"
        if k < 0.3:
            return self.cond(f, d - 1) if t == "i32" else f"(i64.extend_i32_u {self.cond(f, d - 1)})"
        if k < 0.36:
            # guarded division: divisor | 1, and the signed forms never see MIN / -1
            op = r.choice(["div_u", "rem_u", "rem_s", "div_s"])
            a, b = self.expr(f, t, d - 1), self.expr(f, t, d - 1)
            if op == "div_s":
                return f"({t}.div_s {a} ({t}.or ({t}.and {b} ({t}.const 0x7FFF)) ({t}.const 1)))"
            return f"({t}.{op} {a} ({t}.or {b} ({t}.const 1)))"
        op = r.choice(["add", "sub", "mul", "and", "or", "xor", "shl", "shr_s", "shr_u", "rotl", "rotr", "add", "sub", "xor"])
        a = self.expr(f, t, d - 1)
        b = self.expr(f, t, d - 1) if r.random() < 0.7 else self.const(t)
        return f"({t}.{op} {a} {b})"

    def fexpr(self, f, t, d):
        r = self.r
        if r.random() < 0.25:
            op = r.choice(["abs", "neg", "sqrt", "ceil", "floor", "trunc", "nearest"])
            return f"({t}.{op} {self.expr(f, t, d - 1)})"
        op = r.choice(["add", "sub", "mul", "div", "min", "max", "copysign", "add", "mul"])
        return f"({t}.{op} {self.expr(f, t, d - 1)} {self.expr(f, t, d - 1)})"

    def vexpr(self, f, d):
        r = self.r
        k = r.random()
        if k < 0.2:
            t = r.choice(TYPES)
            shape = {"i32": "i32x4", "i64": "i64x2", "f32": "f32x4", "f64": "f64x2"}[t]
            return f"({shape}.splat {self.expr(f, t, d - 1)})"
        if k < 0.3:
            return f"(v128.load offset={self.addr(f, 16)[1]} {self.addr(f, 16)[0]})"
        op = r.choice(["i32x4.add", "i32x4.sub", "i32x4.mul", "i64x2.add", "v128.xor", "v128.and", "v128.or",
                       "i16x8.add_sat_s", "i8x16.min_u", "f32x4.add", "f64x2.mul", "f32x4.min", "i32x4.shl"])
        if op == "i32x4.shl":
            return f"(i32x4.shl {self.expr(f, 'v128', d - 1)} {self.expr(f, 'i32', d - 1)})"
        return f"({op} {self.expr(f, 'v128', d - 1)} {self.expr(f, 'v128', d - 1)})"

    def convert(self, f, t, d):
        r = self.r
        if t == "i32":
            s = r.choice(["f32", "f64"])
            if r.random() < 0.3 and s == "f32":
                return f"(i32.reinterpret_f32 {self.expr(f, 'f32', d)})"
            return f"(i32.trunc_sat_{s}_{r.choice('su')} {self.expr(f, s, d)})"
        if t == "i64":
            s = r.choice(["f32", "f64"])
            if r.random() < 0.3 and s == "f64":
                return f"(i64.reinterpret_f64 {self.expr(f, 'f64', d)})"
            return f"(i64.trunc_sat_{s}_{r.choice('su')} {self.expr(f, s, d)})"
        if t == "v128":
            return self.vexpr(f, d)
        other = {"f32": "f64", "f64": "f32"}[t]
        k = r.random()
        if k < 0.3:
            return f"({t}.{'demote' if t == 'f32' else 'promote'}_{other} {self.expr(f, other, d)})"
        if k < 0.45:
            it = "i32" if t == "f32" else "i64"
            return f"({t}.reinterpret_{it} {self.expr(f, it, d)})"
        s = r.choice(["i32", "i64"])
        return f"({t}.convert_{s}_{r.choice('su')} {self.expr(f, s, d)})"

    def load(self, f, t):
        r = self.r
        forms = {"i32": [("i32.load", 4), ("i32.load8_s", 1), ("i32.load8_u", 1), ("i32.load16_s", 2), ("i32.load16_u", 2)],
                 "i64": [("i64.load", 8), ("i64.load8_s", 1), ("i64.load8_u", 1), ("i64.load16_s", 2), ("i64.load16_u", 2),
                         ("i64.load32_s", 4), ("i64.load32_u", 4)],
                 "f32": [("f32.load", 4)], "f64": [("f64.load", 8)], "v128": [("v128.load", 16)]}[t]
        op, size = r.choice(forms)
        a, off = self.addr(f, size)
        return f"({op} offset={off} {a})"

    def call_expr(self, f, t, d):
        r = self.r
        cands = [h for h in self.helpers if len(h[2]) == 1 and h[2][0] == t and h[0] != f.name]
        if not cands:
            return None
        name, params, results, _ = r.choice(cands)
        args = " ".join(self.expr(f, p, d) for p in params)
        sig = self.sigs.get((tuple(params), tuple(results)))
        if sig in self.indirect and r.random() < 0.35:
            base, n = self.indirect[sig]
            return f"(call_indirect (type {sig}) {args} (i32.add (i32.const {base}) (i32.and {self.get(f, 'i32')} (i32.const {n - 1}))))"
        return f"(call {name} {args})"

    # ---------------------------------------------------------------- statements
    def set_results(self, f, results):
        """Pop `results` (last on top) into random writable locals of matching type."""
        out = []
        for t in reversed(results):
            c = f.of(t, writable=True)
            out.append(f"(local.set {self.r.choice(c)})" if c else "(drop)")
        return " ".join(out)

    def stmt(self, f, d, loops):
        r = self.r
        k = r.random()
        if self.o.pure and 0.63 <= k < 0.85:  # no calls, memory or globals
            k = r.choice([0.1, 0.35, 0.5, 0.92])
        if k < 0.30 or d <= 0:
            t = r.choice([x for x in TYPES + (["v128"] if self.o.simd else []) if f.of(x, writable=True)] or ["i32"])
            c = f.of(t, writable=True)
            if not c:
                return "(nop)"
            e = self.expr(f, t, r.randint(1, 4))
            return f"(local.set {r.choice(c)} {e})" if r.random() < 0.8 else f"(drop (local.tee {r.choice(c)} {e}))"
        if k < 0.40:
            return self.swap(f)
        if k < 0.47:
            return f"(if {self.cond(f, 2)} (then {self.stmts(f, d - 1, loops, 1, 3)}) (else {self.stmts(f, d - 1, loops, 0, 3)}))"
        if k < 0.53:
            return self.switch(f, d, loops)
        if k < 0.58 and loops < self.o.max_loops:
            return self.loop(f, d - 1, loops)
        if k < 0.63:
            return self.multi_block(f)
        if k < 0.70 and self.helpers:
            return self.call_stmt(f)
        if k < 0.78:
            return self.store(f)
        if k < 0.82:
            return self.bulk(f)
        if k < 0.85 and self.globals:
            g = [i for i, (_, m) in enumerate(self.globals) if m]
            if g:
                i = r.choice(g)
                return f"(global.set {i} {self.expr(f, self.globals[i][0], 2)})"
        if k < 0.90 and loops:
            # an early exit from the innermost enclosing block, rarely taken
            return f"(br_if $exit{r.randrange(loops)} (i32.eq (i32.and {self.get(f, 'i32')} (i32.const 31)) (i32.const 7)))"
        if k < 0.96 and loops:
            return self.cont(f, loops)
        return self.swap(f)

    def guard(self, depths):
        """True while every loop in `depths` may still iterate (its counter is below its limit)."""
        g = None
        for j in depths:
            c, lim = self.lstack[j]
            t = f"(i32.lt_u (local.get {c}) (i32.const {lim}))"
            g = t if g is None else f"(i32.and {g} {t})"
        return g

    def cont(self, f, loops):
        """`continue` to the header of an enclosing loop, possibly an outer one from inside an inner
        loop: a back edge from the middle of the body. Counters step at the loop top, so this ends."""
        j = self.r.randrange(loops)
        return f"(br_if $l{j} (i32.and {self.cond(f, 1)} {self.guard([j])}))"

    def stmts(self, f, d, loops, lo, hi):
        n = self.r.randint(lo, hi)
        return " ".join(self.stmt(f, d, loops) for _ in range(n)) or "(nop)"

    def swap(self, f):
        """a, b = b, a or a rotation of 3..5 locals of one type, through the operand stack."""
        r = self.r
        types = [t for t in TYPES if len(f.of(t, writable=True)) >= 2]
        if not types:
            return "(nop)"
        t = r.choice(types)
        c = f.of(t, writable=True)
        n = min(len(c), r.choice([2, 2, 2, 3, 4, 5]))
        vs = r.sample(c, n)
        # push v0..vn-1, then pop into v1..vn-1, v0 reversed: vi <- v(i-1) (rotation)
        pushes = " ".join(f"(local.get {v})" for v in vs)
        pops = " ".join(f"(local.set {v})" for v in reversed(vs[1:] + vs[:1]))
        return f"{pushes} {pops}"

    def switch(self, f, d, loops):
        r = self.r
        n = r.randint(2, 6)
        lab = self.label
        self.label += 1
        sel = f"(i32.and {self.expr(f, 'i32', 2)} (i32.const 7))"
        labels = [f"$s{lab}_{r.randrange(n)}" for _ in range(r.randint(1, 8))]
        looped = []
        if loops and r.random() < 0.4:
            # some arms continue an enclosing loop; past its limit the selector picks the default
            for _ in range(r.randint(1, 3)):
                j = r.randrange(loops)
                labels[r.randrange(len(labels))] = f"$l{j}"
                looped.append(j)
        looped = sorted(set(x for x in looped if f"$l{x}" in labels))
        if looped:
            sel = f"(select {sel} (i32.const 255) {self.guard(looped)})"
        targets = " ".join(labels)
        inner = f"(br_table {targets} $s{lab}_{r.randrange(n)} {sel})"
        for i in reversed(range(n)):
            body = self.stmts(f, d - 1, loops, 0, 3)
            inner = f"(block $s{lab}_{i} {inner}) {body}"
        return f"(block $sw{lab} {inner})"

    def loop(self, f, d, loops):
        r = self.r
        c = f.new_counter()
        trips = r.choice([1, 2, 3, 4, 5, 7]) if loops < 2 else r.choice([1, 2, 3])
        step = r.choice([1, 1, 1, 2])
        lim = trips * step
        self.lstack[loops:] = [(c, lim)]
        inc = f"(local.set {c} (i32.add (local.get {c}) (i32.const {step})))"
        shape = r.random()
        if shape < 0.35:
            # do-while, counter stepped at the end: a continue would skip the step, so its guard
            # (counter < 0) is never true, though the back edge stays in the graph
            self.lstack[loops] = (c, 0)
            body = self.stmts(f, d, loops + 1, 2, self.o.loop_stmts)
            return (f"(local.set {c} (i32.const 0)) (block $exit{loops} (loop $l{loops} {body} {inc} "
                    f"(br_if $l{loops} (i32.lt_u (local.get {c}) (i32.const {lim})))))")
        body = self.stmts(f, d, loops + 1, 2, self.o.loop_stmts)
        if shape < 0.7:
            # counter stepped at the top; continues anywhere in the body
            return (f"(local.set {c} (i32.const 0)) (block $exit{loops} (loop $l{loops} {inc} {body} "
                    f"(br_if $l{loops} (i32.lt_u (local.get {c}) (i32.const {lim})))))")
        # while: the exit test at the top, an unconditional back edge at the bottom
        return (f"(local.set {c} (i32.const 0)) (block $exit{loops} (loop $l{loops} "
                f"(br_if $exit{loops} (i32.ge_u (local.get {c}) (i32.const {lim}))) {inc} {body} (br $l{loops})))")

    def multi_block(self, f):
        r = self.r
        results = [r.choice(["i32", "i64"] if self.o.pure else TYPES) for _ in range(r.randint(2, 6))]
        vals = " ".join(self.expr(f, t, 2) for t in results)
        if r.random() < 0.4:
            # the same values through a br out of a nested block
            inner = f"(br 0 {vals})"
            return f"(block (result {' '.join(results)}) {inner}) {self.set_results(f, results)}"
        return f"(block (result {' '.join(results)}) {vals}) {self.set_results(f, results)}"

    def call_stmt(self, f):
        r = self.r
        cands = [h for h in self.helpers if h[0] != f.name]
        if not cands:
            return "(nop)"
        name, params, results, _ = r.choice(cands)
        args = " ".join(self.expr(f, p, 2) for p in params)
        sig = self.sigs[(tuple(params), tuple(results))]
        if sig in self.indirect and r.random() < 0.35:
            base, n = self.indirect[sig]
            call = f"(call_indirect (type {sig}) {args} (i32.add (i32.const {base}) (i32.and {self.get(f, 'i32')} (i32.const {n - 1}))))"
        else:
            call = f"(call {name} {args})"
        return f"{call} {self.set_results(f, results)}"

    def store(self, f):
        r = self.r
        t = r.choice(TYPES + (["v128"] if self.o.simd else []))
        forms = {"i32": [("i32.store", 4), ("i32.store8", 1), ("i32.store16", 2)],
                 "i64": [("i64.store", 8), ("i64.store8", 1), ("i64.store16", 2), ("i64.store32", 4)],
                 "f32": [("f32.store", 4)], "f64": [("f64.store", 8)], "v128": [("v128.store", 16)]}[t]
        op, size = r.choice(forms)
        a, off = self.addr(f, size)
        return f"({op} offset={off} {a} {self.expr(f, t, 2)})"

    def bulk(self, f):
        r = self.r
        k = r.random()
        dst = f"(i32.and {self.get(f, 'i32')} (i32.const 0x7FFF))"
        n = f"(i32.and {self.get(f, 'i32')} (i32.const {r.choice([0, 7, 63, 255, 4095])}))"
        if k < 0.4:
            return f"(memory.fill {dst} {self.get(f, 'i32')} {n})"
        if k < 0.85:
            src = f"(i32.and {self.get(f, 'i32')} (i32.const 0x7FFF))"
            return f"(memory.copy {dst} {src} {n})"
        c = f.of("i32", writable=True)
        g = f"(memory.grow (i32.and {self.get(f, 'i32')} (i32.const 1)))"
        return f"(local.set {r.choice(c)} {g})" if c else f"(drop {g})"

    # ---------------------------------------------------------------- functions
    def sig(self, params, results):
        key = (tuple(params), tuple(results))
        if key not in self.sigs:
            self.sigs[key] = f"$t{len(self.sigs)}"
        return self.sigs[key]

    def function(self, name, params, results, nlocals, stores, tail_target=None, exported=None):
        exported = stores if exported is None else exported
        r = self.r
        f = Fn(name, params, results, nlocals, r, self.o)
        # every local starts from a value that depends on the parameters
        init = []
        for i in range(len(params), len(f.all)):
            if r.random() < 0.85:
                init.append(f"(local.set {i} {self.expr(f, f.all[i], 2)})")
        body = [*init, self.stmts(f, self.o.depth, 0, self.o.stmts // 2, self.o.stmts)]
        if stores:
            # store every scalar local, then fold them all into the results
            for i, t in enumerate(f.all):
                body.append(f"({t}.store offset={0x8000 + 16 * i} (i32.const 0) (local.get {i}))")
        folds = []
        for t in results:
            acc = self.get(f, t)
            same = f.of(t)
            for i in r.sample(same, min(len(same), 12)):
                acc = {"i32": f"(i32.xor (i32.rotl {acc} (i32.const 5)) (local.get {i}))",
                       "i64": f"(i64.xor (i64.rotl {acc} (i64.const 7)) (local.get {i}))",
                       "f32": f"(f32.add {acc} (local.get {i}))", "f64": f"(f64.add {acc} (local.get {i}))",
                       "v128": f"(v128.xor {acc} (local.get {i}))"}[t]
            if t == "i64" and not self.o.pure:
                for i in f.of("i32"):
                    acc = f"(i64.add (i64.rotl {acc} (i64.const 3)) (i64.extend_i32_u (local.get {i})))"
                for i in f.of("f64"):
                    acc = f"(i64.xor {acc} (i64.reinterpret_f64 (local.get {i})))"
                for i in f.of("f32"):
                    acc = f"(i64.add {acc} (i64.extend_i32_u (i32.reinterpret_f32 (local.get {i}))))"
            folds.append(acc)
        if tail_target and r.random() < 0.5:
            tn, tp, tr, _ = tail_target
            body.append(f"(return_call {tn} {' '.join(self.expr(f, p, 2) for p in tp)})")
        else:
            body.extend(folds)
        ps = " ".join(f"(param {p})" for p in params)
        rs = f"(result {' '.join(results)})" if results else ""
        ls = " ".join(f"(local {t})" for t in f.locals)
        ex = f'(export "{name[1:]}")' if exported else ""
        return f"(func {name} {ex} (type {self.sig(params, results)}) {ps} {rs} {ls}\n  " + "\n  ".join(body) + ")"

    def module(self):
        r, o = self.r, self.o
        self.globals = [(r.choice(TYPES), r.random() < 0.8) for _ in range(r.randint(0, 6))]
        funcs = []
        nh = r.randint(1, o.helpers)
        for h in range(nh):
            params = [r.choice(TYPES) for _ in range(r.randint(0, 9))]
            results = [r.choice(TYPES) for _ in range(r.choice([0, 1, 1, 1, 2, 3, 5, 8]))]
            name = f"$h{h}"
            tail = None
            if o.tail and self.helpers and r.random() < 0.25:
                cands = [x for x in self.helpers if x[2] == results]
                tail = r.choice(cands) if cands else None
            saved = o.max_loops
            o.max_loops = min(saved, 2)
            text = self.function(name, params, results, r.randint(4, 24), False, tail)
            o.max_loops = saved
            self.helpers.append((name, params, results, tail is not None))
            funcs.append(text)
            if r.random() < 0.5:
                self.table.append(name)
        # indirect ranges: 4 consecutive entries of one helper signature
        elems = []
        for name, params, results, _ in self.helpers:
            sig = self.sigs[(tuple(params), tuple(results))]
            if sig in self.indirect or r.random() < 0.4:
                continue
            same = [h[0] for h in self.helpers if self.sigs[(tuple(h[1]), tuple(h[2]))] == sig]
            self.indirect[sig] = (len(elems), 4)
            elems += [r.choice(same) for _ in range(4)]
        exports = []
        for e in range(r.randint(1, o.exports)):
            params = [r.choice(TYPES) for _ in range(r.randint(0, 6))]
            results = [r.choice(TYPES) for _ in range(r.randint(1, 8))]
            if "i64" not in results:
                results[0] = "i64"
            nl = r.randint(min(o.min_locals, o.max_locals), max(o.min_locals, o.max_locals))
            if o.pure:
                # pure leaves: at most four integer parameters, one integer result, few locals
                params = [r.choice(["i32", "i64"]) for _ in range(r.randint(0, 4))]
                results = [r.choice(["i32", "i64"])]
                nl = r.randint(1, 10)
            funcs.append(self.function(f"$e{e}", params, results, nl, not o.pure, exported=True))
            exports.append((f"e{e}", params, results))
        types = "\n".join(f"(type {n} (func (param {' '.join(p)}) (result {' '.join(q)})))" for (p, q), n in self.sigs.items())
        globs = "\n".join(f"(global (mut {t}) {self.const(t)})" if m else f"(global {t} {self.const(t)})"
                          for t, m in self.globals)
        data = "".join(f"\\{b:02x}" for b in r.randbytes(512))
        table = f"(table {max(1, len(elems))} funcref) (elem (i32.const 0) func {' '.join(elems)})" if elems else ""
        wat = (f"(module\n{types}\n(memory {MEM_PAGES} {MEM_MAX})\n{table}\n{globs}\n"
               f"(data (i32.const 0) \"{data}\")\n" + "\n".join(funcs) + "\n)\n")
        return wat, exports


class Options:
    def __init__(self, **kw):
        self.simd = False
        self.pure = False
        self.tail = False
        self.helpers = 6
        self.exports = 3
        self.min_locals, self.max_locals = 20, 40
        self.depth = 4
        self.max_loops = 4
        self.stmts = 14
        self.loop_stmts = 8
        self.__dict__.update(kw)


def module(rng, opts=None):
    return Gen(rng, opts or Options()).module()


if __name__ == "__main__":
    import sys
    print(module(random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 1))[0])
