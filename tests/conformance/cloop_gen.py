#!/usr/bin/env python3
"""Random C loop kernels for tests/conformance/run_jit_stress.py (generator `cloop`).

`program(rng)` returns C source with one export, `uint32_t run(uint32_t seed, int32_t n)`, that fills a
set of global arrays from `seed`, runs 3..8 random kernels whose trip counts depend on `n`, and returns
a hash of every array and kernel result. Compiled to Wasm 1.0 by clang / zig at -O1..-O3 / -Os, the
kernels give the loop shapes of real C programs: unit / strided / reverse / pointer-walk maps,
reductions (integer and order-sensitive float), memcpy / memset idioms with overlapping source and
destination, recurrences, stencils, 2-D nests, early-exit searches, switch dispatch in loop bodies,
noinline calls in loops, array-of-struct fields, unaligned loads, and ARX rounds that keep 8..24
scalars live across the loop (crypto-style register pressure). Every index stays in bounds for any
n; signed overflow is avoided by computing in unsigned types; divisors are forced nonzero.
"""
import random

ITYPES = ["uint8_t", "int8_t", "uint16_t", "int16_t", "uint32_t", "int32_t", "uint64_t", "int64_t"]
FTYPES = ["float", "double"]
UNSIGNED = {"uint8_t": "uint32_t", "int8_t": "uint32_t", "uint16_t": "uint32_t", "int16_t": "uint32_t",
            "uint32_t": "uint32_t", "int32_t": "uint32_t", "uint64_t": "uint64_t", "int64_t": "uint64_t"}
HEADER = """typedef unsigned char uint8_t; typedef signed char int8_t; typedef unsigned short uint16_t;
typedef short int16_t; typedef unsigned int uint32_t; typedef int int32_t;
typedef unsigned long long uint64_t; typedef long long int64_t;
#ifndef NOINLINE
#define NOINLINE static __attribute__((noinline))
#endif
static uint32_t rs;
static uint32_t rnd(void) { rs = rs * 1103515245u + 12345u; return (rs >> 7) ^ (rs << 13); }
static uint32_t hash32(uint32_t h, uint32_t v) { h ^= v; h *= 16777619u; return h ^ (h >> 15); }
static uint32_t hash_bytes(uint32_t h, const void *p, uint32_t n) {
  const uint8_t *b = (const uint8_t *)p;
  for (uint32_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
  return h;
}
static void *cw_memcpy(void *d, const void *s, uint32_t n) { uint8_t *x = d; const uint8_t *y = s; while (n--) *x++ = *y++; return d; }
"""


class Arr:
    def __init__(self, name, ty, n):
        self.name, self.ty, self.n = name, ty, n

    @property
    def fp(self):
        return self.ty in FTYPES


class Gen:
    def __init__(self, r):
        self.r = r
        self.arrays = []
        self.helpers = []
        self.kernels = []
        self.k = 0

    def ty(self):
        return self.r.choice(ITYPES + ITYPES + FTYPES)

    def lit(self, ty):
        r = self.r
        if ty in FTYPES:
            v = r.choice(["0.5", "1.25", "-3.0", "0.001", "1e10", "-0.0", "7.0", "0.3333"])
            return v + ("f" if ty == "float" else "")
        u = UNSIGNED[ty]
        v = r.choice([0, 1, 2, 3, 5, 7, 31, 255, 0x7FFF, 0x9E3779B9, 0xFFFFFFFF, r.getrandbits(32)])
        if u == "uint64_t":
            v = r.choice([v, r.getrandbits(64), 0x9E3779B97F4A7C15])
            return f"{v}ull"
        return f"{v & 0xFFFFFFFF}u"

    def iexpr(self, ty, terms, d):
        """An expression of unsigned type UNSIGNED[ty] over `terms` (already converted)."""
        r = self.r
        u = UNSIGNED[ty]
        if d <= 0 or r.random() < 0.25:
            return r.choice(terms) if r.random() < 0.8 else f"(({u}){self.lit(ty)})"
        a, b = self.iexpr(ty, terms, d - 1), self.iexpr(ty, terms, d - 1)
        bits = 64 if u == "uint64_t" else 32
        k = r.random()
        if k < 0.1:
            s = r.randrange(1, bits)
            return f"(({a} << {s}) | ({a} >> {bits - s}))"
        if k < 0.18:
            return f"({a} >> ({b} & {bits - 1}))"
        if k < 0.24:
            return f"({a} << ({b} & {bits - 1}))"
        if k < 0.3:
            return f"({a} / ({b} | 1u))" if r.random() < 0.5 else f"({a} % ({b} | 1u))"
        if k < 0.38:
            return f"({a} > {b} ? {a} : {b})" if r.random() < 0.5 else f"(({a} & 1u) ? {a} : {b})"
        if k < 0.42:
            return f"(({u})(({'int64_t' if bits == 64 else 'int32_t'}){a} >> {r.randrange(1, bits)}))"
        if k < 0.5:  # a narrow signed value is a shift pair in Wasm 1.0
            x = f"(({u})({r.choice(['int8_t', 'int16_t', 'int32_t'])}){a})"
            s = "int64_t" if bits == 64 else "int32_t"
            return x if r.random() < 0.4 else f"(({s}){x} {r.choice(['<', '>', '<=', '>='])} ({s}){b} ? {a} : {b})"
        op = r.choice(["+", "-", "*", "^", "&", "|", "+", "^"])
        return f"({a} {op} {b})"

    def fexpr(self, ty, terms, d):
        r = self.r
        if d <= 0 or r.random() < 0.3:
            return r.choice(terms) if r.random() < 0.8 else self.lit(ty)
        a, b = self.fexpr(ty, terms, d - 1), self.fexpr(ty, terms, d - 1)
        k = r.random()
        if k < 0.1:
            return f"({a} < {b} ? {a} : {b})"
        if k < 0.15:
            return f"({ty})(int32_t)({a} > 1e9 || {a} < -1e9 || {a} != {a} ? 0 : {a})"
        op = r.choice(["+", "-", "*", "/", "+", "*"])
        return f"({a} {op} {b})"

    def expr(self, ty, terms, d=3):
        if ty in FTYPES:
            return self.fexpr(ty, terms, d)
        return self.iexpr(ty, terms, d)

    def term(self, src, idx, ty):
        """Read src[idx] as a value of the computation type of `ty`."""
        u = ty if ty in FTYPES else UNSIGNED[ty]
        return f"(({u}){src.name}[{idx}])"

    def array(self):
        r = self.r
        if self.arrays and r.random() < 0.35:
            return r.choice(self.arrays)
        a = Arr(f"g{len(self.arrays)}", self.ty(), r.choice([64, 128, 256, 1000, 1024, 4096]))
        self.arrays.append(a)
        return a

    # ---------------------------------------------------------------- kernels
    def kernel(self):
        r = self.r
        kinds = [self.k_map, self.k_reduce, self.k_copy, self.k_fill, self.k_recur, self.k_stencil, self.k_nest,
                 self.k_search, self.k_switch, self.k_ptr, self.k_arx, self.k_arx, self.k_struct, self.k_unaligned,
                 self.k_call, self.k_bits, self.k_vm]
        name = f"k{self.k}"
        self.k += 1
        body, ret = r.choice(kinds)()
        self.kernels.append(f"NOINLINE uint64_t {name}(int32_t n, uint32_t s) {{\n{body}\n  return {ret};\n}}")
        return name

    def bound(self, arr, stride, off):
        """A trip count no larger than n with off + (lim - 1) * stride < arr.n."""
        cap = max(0, (arr.n - 1 - off) // stride + 1) if off < arr.n else 0
        return f"(n < {cap} ? (n < 0 ? 0 : n) : {cap})"

    def k_map(self):
        r = self.r
        d, a, b = self.array(), self.array(), self.array()
        sd, sa, sb = r.choice([1, 1, 1, 2, 3]), r.choice([1, 1, 2]), r.choice([1, 1, 4])
        od, oa, ob = r.choice([0, 0, 1, 3]), r.choice([0, 1, 2]), r.choice([0, 0, 5])
        lim = min(self.cap(d, sd, od), self.cap(a, sa, oa), self.cap(b, sb, ob))
        ct = d.ty
        terms = [self.term(a, f"i*{sa}+{oa}", ct), self.term(b, f"i*{sb}+{ob}", ct), self.cv("i", ct), self.cv("s", ct)]
        e = self.expr(ct, terms)
        rev = r.random() < 0.3
        loop = (f"for (int32_t i = lim - 1; i >= 0; i--)" if rev else f"for (int32_t i = 0; i < lim; i++)")
        cond = ""
        if r.random() < 0.3:
            cond = f"if ({terms[0]} > {terms[1]}) "
        return (f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  {loop} {cond}{d.name}[i*{sd}+{od}] = ({d.ty})({e});"), "lim"

    def cap(self, arr, stride, off):
        return max(0, (arr.n - 1 - off) // stride + 1) if off < arr.n else 0

    def cv(self, v, ty):
        return f"(({ty if ty in FTYPES else UNSIGNED[ty]}){v})"

    def k_reduce(self):
        r = self.r
        a, b = self.array(), self.array()
        ct = r.choice([a.ty, "uint32_t", "uint64_t", "double", "float"])
        lim = min(self.cap(a, 1, 0), self.cap(b, 1, 0))
        terms = [self.term(a, "i", ct), self.term(b, "i", ct), self.cv("i", ct)]
        acc_t = ct if ct in FTYPES else UNSIGNED[ct]
        op = r.choice(["+=", "^=", "|=", "*=", "max", "min", "+="]) if ct not in FTYPES else r.choice(["+=", "*=", "max", "+="])
        e = self.expr(ct, terms, 2)
        nacc = r.choice([1, 1, 2, 4])
        accs = [f"acc{j}" for j in range(nacc)]
        decl = " ".join(f"{acc_t} {x} = ({acc_t}){j + 1};" for j, x in enumerate(accs))
        upd = []
        for j, x in enumerate(accs):
            ej = e.replace("[i]", f"[i]") if j == 0 else self.expr(ct, terms, 2)
            if op == "max":
                upd.append(f"{{ {acc_t} t = {ej}; {x} = t > {x} ? t : {x}; }}")
            elif op == "min":
                upd.append(f"{{ {acc_t} t = {ej}; {x} = t < {x} ? t : {x}; }}")
            else:
                upd.append(f"{x} {op} {ej};")
        fold = " ^ ".join(self.bits(x, acc_t) for x in accs)
        return (f"  {decl}\n  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ {' '.join(upd)} }}"), f"({fold})"

    def bits(self, x, t):
        if t == "double":
            return f"(__builtin_bit_cast(uint64_t, {x}))"
        if t == "float":
            return f"((uint64_t)__builtin_bit_cast(uint32_t, {x}))"
        return f"((uint64_t){x})"

    def k_copy(self):
        """memmove-style: same type, possibly the same array (forward / backward overlap)."""
        r = self.r
        d = self.array()
        s = d if r.random() < 0.5 else next((x for x in self.arrays if x.ty == d.ty and x is not d), d)
        od, os_ = r.choice([0, 1, 2, 7, 16]), r.choice([0, 1, 3, 8])
        lim = min(self.cap(d, 1, od), self.cap(s, 1, os_))
        if r.random() < 0.5:
            loop = f"for (int32_t i = 0; i < lim; i++) {d.name}[i + {od}] = {s.name}[i + {os_}];"
        else:
            loop = f"for (int32_t i = lim - 1; i >= 0; i--) {d.name}[i + {od}] = {s.name}[i + {os_}];"
        if r.random() < 0.3:
            loop = f"{{ {d.ty} *p = &{d.name}[{od}]; const {s.ty} *q = &{s.name}[{os_}]; for (int32_t i = 0; i < lim; i++) *p++ = *q++; }}"
        return f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  {loop}", "lim"

    def k_fill(self):
        r = self.r
        d = self.array()
        od = r.choice([0, 1, 5])
        lim = self.cap(d, 1, od)
        v = self.lit(d.ty) if r.random() < 0.5 else f"({d.ty})s"
        return f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  for (int32_t i = 0; i < lim; i++) {d.name}[i + {od}] = {v};", "lim"

    def k_recur(self):
        r = self.r
        d, a = self.array(), self.array()
        lim = min(self.cap(d, 1, 0), self.cap(a, 1, 0))
        ct = d.ty
        terms = [self.term(d, "i - 1", ct), self.term(a, "i", ct), self.cv("s", ct)]
        e = self.expr(ct, terms, 3)
        return f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  for (int32_t i = 1; i < lim; i++) {d.name}[i] = ({d.ty})({e});", "lim"

    def k_stencil(self):
        r = self.r
        d, a = self.array(), self.array()
        lim = min(self.cap(d, 1, 0), self.cap(a, 1, 2))
        ct = d.ty
        terms = [self.term(a, "i", ct), self.term(a, "i + 1", ct), self.term(a, "i + 2", ct)]
        e = self.expr(ct, terms, 3)
        return f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  for (int32_t i = 0; i < lim; i++) {d.name}[i] = ({d.ty})({e});", "lim"

    def k_nest(self):
        r = self.r
        d, a, b = self.array(), self.array(), self.array()
        w = r.choice([4, 8, 16, 31])
        rows = max(1, min(d.n, a.n, b.n) // w)
        ct = r.choice([d.ty, "uint32_t", "double"])
        acc_t = ct if ct in FTYPES else UNSIGNED[ct]
        terms = [self.term(a, f"i*{w}+k", ct), self.term(b, f"k*{w}+j", ct) if rows >= w else self.term(b, f"k", ct), "acc"]
        e = self.expr(ct, terms, 2)
        kl = min(w, rows)
        return (f"  int32_t m = n < {rows} ? (n < 0 ? 0 : n) : {rows};\n"
                f"  for (int32_t i = 0; i < m; i++)\n    for (int32_t j = 0; j < {w}; j++) {{\n"
                f"      {acc_t} acc = ({acc_t}){d.name}[i*{w}+j];\n"
                f"      for (int32_t k = 0; k < {kl}; k++) acc = {e};\n"
                f"      {d.name}[i*{w}+j] = ({d.ty})acc;\n    }}"), "m"

    def k_search(self):
        r = self.r
        a = self.array()
        lim = self.cap(a, 1, 0)
        ct = a.ty
        t = self.term(a, "i", ct)
        if a.fp:
            c = f"{t} > ({a.ty})(s & 255)"
        else:
            c = r.choice([f"({t} & 15u) == (s & 15u)", f"{t} == 0u", f"{t} > s"])
        return (f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  int32_t i = 0;\n"
                f"  while (i < lim && !({c})) i++;"), "(uint64_t)i"

    def k_switch(self):
        r = self.r
        d, a = self.array(), self.array()
        lim = min(self.cap(d, 1, 0), self.cap(a, 1, 0))
        ct = d.ty
        terms = [self.term(a, "i", ct), self.term(d, "i", ct), "st"]
        st_t = ct if ct in FTYPES else UNSIGNED[ct]
        cases = []
        for c in range(r.randint(3, 9)):
            act = f"st = ({st_t})({self.expr(ct, terms, 2)});"
            if r.random() < 0.3:
                act += f" {d.name}[i] = ({d.ty})st;"
            cases.append(f"case {c}: {act} {'break;' if r.random() < 0.8 else ''}")
        sel = f"((uint32_t){a.name}[i] ^ i) % {r.randint(3, 11)}u" if not a.fp else f"((uint32_t)(int32_t){a.name}[i] ^ (uint32_t)i) % 7u"
        return (f"  {st_t} st = ({st_t})s; int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ switch ({sel}) {{ {' '.join(cases)} default: st = st + 1; }} }}"), \
            self.bits("st", st_t)

    def k_ptr(self):
        r = self.r
        a = self.array()
        lim = self.cap(a, 1, 0)
        ct = a.ty
        terms = [f"(({ct if a.fp else UNSIGNED[ct]})*p)", self.cv("s", ct), self.cv("(p - b)", ct)]
        e = self.expr(ct, terms, 3)
        return (f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n  {a.ty} *b = {a.name}, *p = b, *e = b + lim;\n"
                f"  while (p < e) {{ *p = ({a.ty})({e}); p++; }}"), "lim"

    def k_arx(self):
        """A crypto-style round function: 8..24 32/64-bit state words live across every round."""
        r = self.r
        nv = r.choice([8, 12, 16, 16, 20, 24])
        t = r.choice(["uint32_t", "uint32_t", "uint64_t"])
        bits = 64 if t == "uint64_t" else 32
        a = self.array()
        decl = " ".join(f"{t} v{j} = ({t})(s * {2 * j + 1}u + {r.getrandbits(16)}u);" for j in range(nv))
        rounds = []
        for _ in range(r.randint(4, 12)):
            x, y, z = r.sample(range(nv), 3)
            k = r.randrange(1, bits)
            op = r.random()
            if op < 0.4:
                rounds.append(f"v{x} += v{y}; v{z} ^= v{x}; v{z} = (v{z} << {k}) | (v{z} >> {bits - k});")
            elif op < 0.6:
                rounds.append(f"v{x} = (v{x} ^ v{y}) + (v{z} & ~v{y});")
            elif op < 0.8:
                rounds.append(f"v{x} += ({t}){a.name}[(i * {r.randint(1, 7)} + {r.randrange(16)}) & {self.pow2(a) - 1}];")
            else:
                rounds.append(f"{{ {t} tmp = v{x}; v{x} = v{y}; v{y} = v{z}; v{z} = tmp; }}")
        fold = " ^ ".join(f"((uint64_t)v{j} << {j % 7})" for j in range(nv))
        store = f" {a.name}[i & {self.pow2(a) - 1}] = ({a.ty})(v0 ^ v{nv - 1});" if r.random() < 0.5 else ""
        trips = r.choice(["n", "(n & 63)", "((n & 15) + 1)"])
        return (f"  {decl}\n  for (int32_t i = 0; i < {trips}; i++) {{ {' '.join(rounds)}{store} }}"), f"({fold})"

    def pow2(self, a):
        p = 1
        while p * 2 <= a.n:
            p *= 2
        return p

    def k_struct(self):
        r = self.r
        sn = r.choice([16, 64, 100])
        fields = [(self.ty(), f"f{j}") for j in range(r.randint(2, 5))]
        sname = f"S{self.k}"
        self.helpers.append(f"struct {sname} {{ {' '.join(f'{t} {n};' for t, n in fields)} }};\n"
                            f"static struct {sname} st{self.k}[{sn}];")
        arr = f"st{self.k}"
        (ta, na), (tb, nb) = r.sample(fields, 2)
        ct = ta
        terms = [f"(({ct if ct in FTYPES else UNSIGNED[ct]}){arr}[i].{nb})", f"(({ct if ct in FTYPES else UNSIGNED[ct]}){arr}[i].{na})",
                 self.cv("s", ct), self.cv("i", ct)]
        e = self.expr(ct, terms, 3)
        init = " ".join(f"{arr}[i].{n} = ({t})rnd();" for t, n in fields)
        return (f"  for (int32_t i = 0; i < {sn}; i++) {{ {init} }}\n"
                f"  int32_t lim = n < {sn} ? (n < 0 ? 0 : n) : {sn};\n  uint32_t h = 0;\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ {arr}[i].{na} = ({ta})({e}); }}\n"
                f"  h = hash_bytes(h, {arr}, sizeof {arr});"), "h"

    def k_unaligned(self):
        r = self.r
        a = self.array()
        nbytes = a.n * {"uint8_t": 1, "int8_t": 1, "uint16_t": 2, "int16_t": 2, "uint32_t": 4, "int32_t": 4,
                        "uint64_t": 8, "int64_t": 8, "float": 4, "double": 8}[a.ty]
        t = r.choice(["uint32_t", "uint64_t", "uint16_t"])
        size = {"uint32_t": 4, "uint64_t": 8, "uint16_t": 2}[t]
        lim = max(0, (nbytes - size - 3) // 3)
        return (f"  const uint8_t *b = (const uint8_t *){a.name}; uint64_t h = s;\n"
                f"  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ {t} x; cw_memcpy(&x, b + i * 3 + 1, {size}); h = h * 31u + x; }}"), "h"

    def k_call(self):
        r = self.r
        hn = f"h{len(self.helpers)}"
        nparams = r.randint(1, 8)
        pts = [r.choice(["uint32_t", "uint64_t", "double", "float"]) for _ in range(nparams)]
        rt = r.choice(["uint32_t", "uint64_t", "double"])
        ps = ", ".join(f"{t} p{j}" for j, t in enumerate(pts))
        terms = [f"(({rt})p{j})" for j in range(nparams)]
        e = self.expr(rt if rt != "uint64_t" else "uint64_t", terms, 3) if rt not in FTYPES else self.fexpr(rt, terms, 3)
        self.helpers.append(f"NOINLINE {rt} {hn}({ps}) {{ return ({rt})({e}); }}")
        a = self.array()
        lim = self.cap(a, 1, 0)
        live = r.randint(2, 10)
        decl = " ".join(f"uint64_t l{j} = (uint64_t)s * {j + 3}u;" for j in range(live))
        args = ", ".join(f"({t})(l{j % live} + ({t}){a.name}[i])" for j, t in enumerate(pts))
        upd = " ".join(f"l{j} = l{j} * 6364136223846793005ull + (uint64_t){'r' if j == 0 else f'l{(j + 1) % live}'};"
                       for j in range(live))
        fold = " ^ ".join(f"l{j}" for j in range(live))
        rb = self.bits("rv", rt)
        return (f"  {decl}\n  int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ {rt} rv = {hn}({args}); uint64_t r = {rb}; {upd} }}"), f"({fold})"

    def k_bits(self):
        """Bit-serial loops: CRC, popcount, bit reverse, with data-dependent branches."""
        r = self.r
        a = self.array()
        lim = self.cap(a, 1, 0)
        poly = r.choice(["0xEDB88320u", "0x82F63B78u", "0x04C11DB7u"])
        return (f"  uint32_t c = ~s; int32_t lim = n < {lim} ? (n < 0 ? 0 : n) : {lim};\n"
                f"  for (int32_t i = 0; i < lim; i++) {{ c ^= (uint32_t){a.name}[i];\n"
                f"    for (int k = 0; k < {r.choice([4, 8])}; k++) c = (c & 1u) ? (c >> 1) ^ {poly} : c >> 1; }}"), "c"

    def k_vm(self):
        """A bytecode interpreter: a dispatch switch in a loop over a random program, with a register
        file, an accumulator, a stack, data-dependent jumps and many values live across the switch."""
        r = self.r
        a = self.array()
        m = self.pow2(a) - 1
        nops = r.randint(8, 40)
        cases = []
        for op in range(nops):
            x, y = r.randrange(8), r.randrange(8)
            k = r.random()
            if k < 0.15:
                act = f"if ((acc & 3u) == {r.randrange(4)}u && fuel > 4) pc = (pc + (uint32_t)code[pc + 1]) % LEN;"
            elif k < 0.3:
                act = f"stk[sp & 15] = reg[{x}] + acc; sp++;"
            elif k < 0.4:
                act = f"sp--; acc ^= stk[sp & 15] * {r.choice([3, 5, 7, 11])}u;"
            elif k < 0.55:
                act = f"reg[{x}] = (uint32_t){a.name}[(reg[{y}] + acc) & {m}];"
            elif k < 0.65:
                act = f"{a.name}[(reg[{x}] ^ pc) & {m}] = ({a.ty})(acc + reg[{y}]);"
            else:
                act = f"acc = {self.iexpr('uint32_t', [f'reg[{x}]', f'reg[{y}]', 'acc', 'pc', 't0', 't1'], 2)}; t{r.randrange(2)} += acc;"
            cases.append(f"case {op}: {act} break;")
        return (f"  enum {{ LEN = 64 }}; uint8_t code[LEN + 2]; uint32_t reg[8], stk[16], sp = 0, acc = s, pc = 0, t0 = 1, t1 = 2;\n"
                f"  for (int i = 0; i < LEN + 2; i++) code[i] = (uint8_t)(rnd() % {nops}u);\n"
                f"  for (int i = 0; i < 8; i++) reg[i] = rnd(); for (int i = 0; i < 16; i++) stk[i] = 0;\n"
                f"  int32_t fuel = n < 2000 ? (n < 0 ? 0 : n) : 2000;\n"
                f"  while (fuel-- > 0) {{ uint32_t op = code[pc]; pc = (pc + 1) % LEN;\n"
                f"    switch (op) {{ {' '.join(cases)} default: acc++; }} }}\n"
                f"  uint64_t h = acc ^ ((uint64_t)t0 << 32) ^ t1 ^ sp; for (int i = 0; i < 8; i++) h = h * 31u + reg[i];"), "h"

    def program(self):
        r = self.r
        ks = [self.kernel() for _ in range(r.randint(3, 8))]
        decls = "\n".join(f"static {a.ty} {a.name}[{a.n}];" for a in self.arrays)
        init = "\n".join(f"  for (uint32_t i = 0; i < {a.n}; i++) {a.name}[i] = ({a.ty})"
                         + (f"((int32_t)(rnd() % 4001u) - 2000) / 16.0;" if a.fp else "rnd();") for a in self.arrays)
        calls = "\n".join(f"  h = hash32(h, (uint32_t){k}(n, seed)); h = hash32(h, (uint32_t)({k}(n ^ 1, seed + 1) >> 32));"
                          for k in ks)
        sums = "\n".join(f"  h = hash_bytes(h, {a.name}, sizeof {a.name});" for a in self.arrays)
        # half of the programs inline every kernel and helper: one large function with many loops
        pre = "#define NOINLINE static inline __attribute__((always_inline))\n" if r.random() < 0.5 else ""
        return (pre + HEADER.replace("NOINLINE static", "NOINLINE") + decls + "\n" + "\n".join(self.helpers) + "\n" + "\n".join(self.kernels) +
                f"\n__attribute__((export_name(\"run\"))) uint32_t run(uint32_t seed, int32_t n) {{\n"
                f"  rs = seed; uint32_t h = 2166136261u;\n{init}\n{calls}\n{sums}\n  return h;\n}}\n")


def program(rng):
    return Gen(rng).program()


if __name__ == "__main__":
    import sys
    print(program(random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 1)))
