#!/usr/bin/env python3
"""The NaN module of tests/conformance/regressions: every float operation, its operands passed as raw bits.

usage: nan_gen.py OUT.wat     write the module (assemble it with wat2wasm --enable-all)

calls() lists (export, args) for every pair of interesting operands, as used by run_regressions.py --update-nan.
The result of each call is an i64 with the bits of the result; vectors return one lane, or the XOR of both
halves after a rotation, so every lane counts.
"""
import itertools
import sys

BIN = ["add", "sub", "mul", "div", "min", "max", "copysign"]
UN = ["sqrt", "ceil", "floor", "trunc", "nearest", "abs", "neg"]
V = {"f32": [0x7FC00000, 0xFFC00000, 0x7FC01234, 0xFFE54321, 0x7F800001, 0xFFA12345, 0x3FC00000, 0x7F800000],
     "f64": [0x7FF8000000000000, 0xFFF8000000000000, 0x7FF8000000001234, 0xFFFC56789ABCDEF1, 0x7FF0000000000001,
             0xFFF4123450000000, 0x3FF8000000000000, 0x7FF0000000000000]}
GEN = {"f32": [(0, 0), (0x7F800000, 0xFF800000), (0xBF800000, 0)], "f64": [(0, 0), (0x7FF << 52, 0xFFF << 52), (0xBFF << 52, 0)]}


def module():
    out = ["(module"]
    for t, i in (("f32", "i32"), ("f64", "i64")):
        ext = "i64.extend_i32_u" if t == "f32" else ""
        shape = "f32x4" if t == "f32" else "f64x2"
        ret = f"({ext} ({i}.reinterpret_{t} %s))" if ext else f"({i}.reinterpret_{t} %s)"
        a, b = (f"({t}.reinterpret_{i} (local.get {k}))" for k in (0, 1))
        sa, sb = (f"({i}x{4 if t == 'f32' else 2}.splat (local.get {k}))" for k in (0, 1))
        # (a, b, a, b) and (b, a, b, a): each order in one vector
        va = f"({i}x{4 if t == 'f32' else 2}.replace_lane 1 {sa} (local.get 1))"
        vb = f"({i}x{4 if t == 'f32' else 2}.replace_lane 1 {sb} (local.get 0))"
        fold = "(local $v v128) (local.set $v %s) (i64.xor (i64x2.extract_lane 0 (local.get $v)) (i64.rotl (i64x2.extract_lane 1 (local.get $v)) (i64.const 7)))"
        head = f"(param {i} {i}) (result i64)"
        for op in BIN:
            out.append(f' (func (export "{t}.{op}") {head} {ret % f"({t}.{op} {a} {b})"})')
            if op != "copysign":
                out.append(f' (func (export "{shape}.{op}") {head} {fold % f"({shape}.{op} {va} {vb})"})')
        for op in UN:
            out.append(f' (func (export "{t}.{op}") {head} {ret % f"({t}.{op} {a})"})')
            out.append(f' (func (export "{shape}.{op}") {head} {fold % f"({shape}.{op} {va})"})')
        for op in ("pmin", "pmax"):
            out.append(f' (func (export "{shape}.{op}") {head} {fold % f"({shape}.{op} {va} {vb})"})')
        # a chain and a loop: values stay in registers, and a reduction may be vectorised
        out.append(f' (func (export "{t}.chain") {head} {ret % f"({t}.add ({t}.mul {a} ({t}.const 2)) ({t}.sub {b} ({t}.neg {a})))"})')
    out += [' (func (export "f64.promote") (param i32 i32) (result i64) (i64.reinterpret_f64 (f64.promote_f32 (f32.reinterpret_i32 (local.get 0)))))',
            ' (func (export "f32.demote") (param i64 i64) (result i64) (i64.extend_i32_u (i32.reinterpret_f32 (f32.demote_f64 (f64.reinterpret_i64 (local.get 0))))))',
            ' (func (export "f64x2.promote") (param i32 i32) (result i64) (i64x2.extract_lane 1 (f64x2.promote_low_f32x4 (i32x4.splat (local.get 0)))))',
            ' (func (export "f32x4.demote") (param i64 i64) (result i64) (i64x2.extract_lane 0 (f32x4.demote_f64x2_zero (i64x2.splat (local.get 0)))))']
    return "\n".join(out + [")"]) + "\n"


def calls():
    """One operand of every pair is a NaN, or the operation creates one."""
    out = []
    for t in ("f32", "f64"):
        shape = "f32x4" if t == "f32" else "f64x2"
        nan = V[t][:6]
        pairs = [p for p in itertools.product(V[t], V[t]) if p[0] in nan or p[1] in nan]
        for op in BIN[:6] + ["pmin", "pmax"]:
            for n in ([f"{t}.{op}"] if op[0] != "p" else []) + [f"{shape}.{op}"]:
                out += [(n, p) for p in pairs]
        out += [(f"{t}.chain", p) for p in pairs] + [(f"{t}.copysign", p) for p in pairs[:8]]
        out += [(f"{t}.div", GEN[t][0]), (f"{t}.add", GEN[t][1]), (f"{t}.sqrt", GEN[t][2]), (f"{shape}.div", GEN[t][0]),
                (f"{shape}.add", GEN[t][1]), (f"{shape}.sqrt", GEN[t][2])]
        out += [(n, (x, y)) for op in UN for n in (f"{t}.{op}", f"{shape}.{op}") for x, y in zip(nan, nan[1:] + nan[:1])]
        out += [(n, (x, 0)) for n in (("f64.promote", "f64x2.promote") if t == "f32" else ("f32.demote", "f32x4.demote")) for x in nan]
    return [[n, [str(x) for x in p]] for n, p in out]


if __name__ == "__main__":
    open(sys.argv[1], "w").write(module())
