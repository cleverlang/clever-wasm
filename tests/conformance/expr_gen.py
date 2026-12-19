#!/usr/bin/env python3
"""Random expression trees for tests/conformance/run_jit_stress.py (generator `expr`).

`module(rng)` returns WAT with 40..120 small exported functions. Each is one expression tree, dense in
the shapes instruction selection folds: sign and zero extension idioms `(x << k) >> k`, bit fields, a
shifted operand of a compare, add or logic operation, 0/1 conditions used as integers, wrap / extend
pairs and selects. MVP compilers (-mcpu=mvp) write every narrow signed value as such a shift pair, and
a fold that absorbs only half of the tree reads a register nobody wrote.

A third of the functions is floating point, with NaN constants of both signs, quiet and signaling, and
a payload: results and stored values expose which NaN an operation returned and in which operand order.
"""
SHIFTS = [1, 2, 3, 7, 8, 15, 16, 24, 31, 32, 33, 48, 56, 63]
INTS = [0, 1, -1, 2, 3, 7, 8, 15, 16, 24, 31, 255, 256, 65535, 65536, 0x7FFFFFFF, -0x80000000, 0xFF00, 0x00FF00FF, -2,
        127, 128, -128, 32767, -32768, 1000003]
BIN = ["add", "sub", "mul", "and", "or", "xor", "shl", "shr_s", "shr_u", "rotl", "rotr"]
CMP = ["eq", "ne", "lt_s", "lt_u", "gt_s", "gt_u", "le_s", "le_u", "ge_s", "ge_u"]
FBIN = ["add", "sub", "mul", "div", "min", "max", "add", "mul", "copysign"]
FUN = ["abs", "neg", "sqrt", "ceil", "floor", "trunc", "nearest"]
FCMP = ["eq", "ne", "lt", "gt", "le", "ge"]
FCONST = {"f32": ["nan", "-nan", "nan:0x200000", "-nan:0x212345", "nan:0x400123", "-nan:0x7fffff", "inf", "-inf", "0", "-0",
                  "1", "-1.5", "0x1p-149", "0x1.fffffep127", "3.25"],
          "f64": ["nan", "-nan", "nan:0x4000000000000", "-nan:0x4000020000001", "nan:0x8000000000123",
                  "-nan:0xfffffffffffff", "inf", "-inf", "0", "-0", "1", "-1.5", "0x1p-1074", "0x1.fffffffffffffp1023", "3.25"]}
LOCALS = {"i32": ["$a", "$b", "$c"], "i64": ["$x", "$y"], "f32": ["$f", "$g"], "f64": ["$p", "$q"]}
PARAMS = "(param $a i32) (param $b i32) (param $c i32) (param $x i64) (param $y i64)"
FPARAMS = "(param $f f32) (param $g f32) (param $p f64) (param $q f64)"


def cond(r, d, fp):
    """An i32 that is mostly a compare."""
    if r.random() < 0.15:
        return gen(r, "i32", d, fp)
    if fp and r.random() < 0.5:
        t = r.choice(["f32", "f64"])
        return f"({t}.{r.choice(FCMP)} {gen(r, t, d, fp)} {gen(r, t, d, fp)})"
    t = r.choice(["i32", "i32", "i64"])
    return f"({t}.{r.choice(CMP)} {gen(r, t, d, fp)} {gen(r, t, d, fp)})"


def extension(r, ty, d, fp):
    c = r.choice([8, 16, 24] if ty == "i32" else [8, 16, 24, 32, 48, 56])
    k = r.choice([c, c, c, c, c + 1, c - 1, c + 8])
    return f"({ty}.{r.choice(['shr_s', 'shr_s', 'shr_u'])} ({ty}.shl {gen(r, ty, d, fp)} ({ty}.const {c})) ({ty}.const {k}))"


def leaf(r, ty, fp):
    k = r.random()
    if k < 0.65 or (ty[0] == "f" and k < 0.75):
        return f"(local.get {r.choice(LOCALS[ty])})"
    if ty[0] == "f":
        if k < 0.85:
            return f"({ty}.load (i32.and (local.get $c) (i32.const 1016)))"
        return f"({ty}.const {r.choice(FCONST[ty])})"
    if k < 0.82:
        op = r.choice(["load8_u", "load8_s", "load16_u", "load16_s", "load"] + (["load32_u", "load32_s"] if ty == "i64" else []))
        return f"({ty}.{op} (i32.and (local.get $c) (i32.const 1016)))"
    v = r.choice(INTS) if r.random() < 0.8 else r.getrandbits(32 if ty == "i32" else 63)
    return f"({ty}.const {v})"


def gen(r, ty, d, fp):
    if (fp and ty[0] == "i" and ty == "i64" and d <= 0) or d <= 0 or r.random() < 0.1:
        return leaf(r, ty, fp)
    k = r.random()
    if k < 0.1:
        return f"(select {gen(r, ty, d - 1, fp)} {gen(r, ty, d - 1, fp)} {cond(r, d - 1, fp)})"
    if k < 0.15:
        return f"(if (result {ty}) {cond(r, d - 1, fp)} (then {gen(r, ty, d - 1, fp)}) (else {gen(r, ty, d - 1, fp)}))"
    if ty[0] == "f":
        other = "f64" if ty == "f32" else "f32"
        if k < 0.62:
            return f"({ty}.{r.choice(FBIN)} {gen(r, ty, d - 1, fp)} {gen(r, ty, d - 1, fp)})"
        if k < 0.84:
            return f"({ty}.{r.choice(FUN)} {gen(r, ty, d - 1, fp)})"
        if k < 0.94:
            return f"({ty}.{'demote_f64' if ty == 'f32' else 'promote_f32'} {gen(r, other, d - 1, fp)})"
        i = "i32" if ty == "f32" else "i64"
        return f"({ty}.reinterpret_{i} {gen(r, i, d - 1, fp)})"
    if fp and k < 0.35:
        return f"({ty}.reinterpret_{'f32' if ty == 'i32' else 'f64'} {gen(r, 'f32' if ty == 'i32' else 'f64', d - 1, fp)})"
    if k < 0.5:
        op = r.choice(BIN)
        shift = op in ("shl", "shr_s", "shr_u", "rotl", "rotr")
        rhs = (f"({ty}.const {r.choice(SHIFTS)})" if shift and r.random() < 0.85 else
               f"({ty}.const {r.choice(INTS)})" if r.random() < 0.3 else gen(r, ty, d - 1, fp))
        return f"({ty}.{op} {gen(r, ty, d - 1, fp)} {rhs})"
    if k < 0.65:
        c = cond(r, d - 1, fp)
        return c if ty == "i32" else f"(i64.extend_i32_{r.choice('su')} {c})"
    if k < 0.83:
        return extension(r, ty, d - 1, fp)
    if k < 0.94:
        if ty == "i32":
            op, t = r.choice([("i32.wrap_i64", "i64"), ("i32.eqz", "i32"), ("i64.eqz", "i64"), ("i32.clz", "i32"),
                              ("i32.ctz", "i32"), ("i32.popcnt", "i32")])
        else:
            op, t = r.choice([("i64.extend_i32_s", "i32"), ("i64.extend_i32_u", "i32"), ("i64.clz", "i64"), ("i64.popcnt", "i64")])
        return f"({op} {gen(r, t, d - 1, fp)})"
    return f"({ty}.{r.choice(['div_s', 'div_u', 'rem_s', 'rem_u'])} {gen(r, ty, d - 1, fp)} ({ty}.const {r.choice([3, 7, 10, 255, 1000, -5, 16])}))"


def module(r):
    fs = []
    for i in range(r.choice([40, 80, 120])):
        fp = r.random() < 1 / 3
        ty = r.choice(["f32", "f64", "f32", "f64", "i32", "i64"] if fp else ["i32", "i32", "i64"])
        body = gen(r, ty, r.choice([2, 3, 3, 4, 5]), fp)
        extra = ""
        if r.random() < 0.25:  # a second root, stored before the first is returned
            t = r.choice(["f32", "f64"]) if fp else r.choice(["i32", "i64"])
            extra = f"({t}.store offset=2048 (i32.and (local.get $c) (i32.const 1016)) {gen(r, t, 3, fp)}) "
        fs.append(f'(func (export "f{i}") {PARAMS}{" " + FPARAMS if fp else ""} (result {ty}) {extra}{body})')
    data = "".join(f"\\{r.getrandbits(8):02x}" for _ in range(1100))
    return f'(module (memory 1) (data (i32.const 0) "{data}")\n' + "\n".join(fs) + "\n)\n"


if __name__ == "__main__":
    import random
    import sys
    print(module(random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 0)), end="")
