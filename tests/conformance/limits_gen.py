#!/usr/bin/env python3
"""Modules past the former engine limits, for run_regressions.py: limits_gen.py WASM_TOOLS

Writes limits_caps.wasm (types, globals, exports, locals, operands and br_table targets) and
limits_depth.wasm (recursion in every frame shape the compiled code treats differently) to
tests/conformance/regressions. Re-record the expected values from V8 with run_regressions.py --update.
"""
import pathlib
import subprocess
import sys

OUT = pathlib.Path(__file__).resolve().parent / "regressions"
TYPES = ("i32", "i64", "f32", "f64")


def bits(t, e):
    return e if t[0] == "i" else f"(i{t[1:]}.reinterpret_{t} {e})"


def caps():
    """2000 types, 2600 globals, 1500 exports, 12000 locals, 9000 operands, 3000 br_table targets."""
    o = ["(module"]
    o += ["(type (func (param %s) (result i32)))" % " ".join(TYPES[i >> 2 * j & 3] for j in range(6)) for i in range(2000)]
    o += [f"(global $g{i} (mut {TYPES[i % 4]}) ({TYPES[i % 4]}.const {i}))" for i in range(2600)]
    # both sides of the reach of a 64-bit and of a 32-bit ARM64 load: words 512, 1024, 2048
    at = [*range(4), *range(1020, 1028), *range(1850, 1928), *range(2044, 2052), *range(2596, 2600)]
    for i in at:
        t = TYPES[i % 4]
        o.append(f'(func (export "g{i}") (param i32) (result i{t[1:]}) (loop (global.set $g{i} ({t}.add (global.get $g{i}) ({t}.const 3)))'
                 f"(br_if 0 (local.tee 0 (i32.sub (local.get 0) (i32.const 1))))) {bits(t, f'(global.get $g{i})')})")
    o.append("(func $last (type 1999) (i32.const 77))")
    o.append("(table 1 funcref) (elem (i32.const 0) $last)")
    p = " ".join(f"({TYPES[1999 >> 2 * j & 3]}.const {j})" for j in range(6))
    o.append(f'(func (export "typed") (result i32) (call_indirect (type 1999) {p} (i32.const 0)))')
    o.append(f'(func (export "mistyped") (result i32) (call_indirect (type 975) '
             f'{" ".join(f"({TYPES[975 >> 2 * j & 3]}.const {j})" for j in range(6))} (i32.const 0)))')
    o.append(f'(func $many (export "locals") (param i32) (result i32) (local {"i32 " * 12000})'
             "(local.set 11999 (i32.mul (local.get 0) (i32.const 7))) (local.set 4100 (i32.const 5))"
             "(i32.add (local.get 12000) (i32.sub (local.get 11999) (local.get 4100))))")
    o.append('(func (export "operands") (param i32) (result i32) ' + "local.get 0 " * 9000 + "i32.add " * 8999 + ")")
    o.append('(func (export "targets") (param i32) (result i32) (block (block (block (br_table '
             + " ".join(str(i % 3) for i in range(3000)) + " 2 (local.get 0))) (return (i32.const 11))) (return (i32.const 22))) (i32.const 33))")
    o += [f'(export "x{i}" (func $last))' for i in range(1500)]
    calls = [[f"g{i}", [5]] for i in at] + [["typed", []], ["mistyped", []], ["locals", [6]], ["operands", [3]]]
    return "\n".join(o) + ")", calls + [["targets", [i]] for i in (0, 1, 2, 2997, 2998, 2999, 3000, 4294967295)] + [["x1499", [1, 2, 3, 4, 5, 6]]]


def depth():
    """Depths that fit in V8's stack and need more than the former 1024 frames or 16384 values."""
    o, calls = ["(module (memory 1) (table 2 funcref) (type $t (func (param i32) (result i32)))"], []
    for n, deep in ((0, 10000), (4, 8000), (16, 4000), (64, 800)):
        body = "".join(f"(local.set {k} (i64.mul (i64.extend_i32_u (local.get 0)) (i64.const {2 * k + 1})))" for k in range(1, n + 1))
        rest = "(i64.extend_i32_u (local.get 0))"
        for k in range(1, n + 1):
            rest = f"(i64.xor (local.get {k}) {rest})"
        o.append(f'(func $f{n} (export "live{n}") (param i32) (result i64) (local {"i64 " * n})'
                 f"(if (i32.eqz (local.get 0)) (then (return (i64.const 1)))) {body}"
                 f"(i64.add (call $f{n} (i32.sub (local.get 0) (i32.const 1))) {rest}))")
        calls += [[f"live{n}", [d]] for d in (0, 1, 250, deep, 4000000000, deep)]
    o.append('(func $sum (export "fp") (param f64) (result f64) (if (result f64) (f64.lt (local.get 0) (f64.const 1)) (then (f64.const 0))'
             "(else (f64.add (f64.sqrt (local.get 0)) (call $sum (f64.sub (local.get 0) (f64.const 1)))))))")
    o.append('(func (export "fpbits") (param i32) (result i64) (i64.reinterpret_f64 (call $sum (f64.convert_i32_u (local.get 0)))))')
    o.append('(func $even (export "even") (param i32) (result i32) (if (result i32) (local.get 0) (then (call $odd (i32.sub (local.get 0) (i32.const 1)))) (else (i32.const 1))))')
    o.append('(func $odd (param i32) (result i32) (if (result i32) (local.get 0) (then (i32.xor (i32.const 2) (i32.xor (i32.const 2) (call $even (i32.sub (local.get 0) (i32.const 1)))))) (else (i32.const 0))))')
    o.append('(func $ind (export "indirect") (type $t) (if (result i32) (local.get 0) (then (i32.add (i32.const 3) (call_indirect (type $t)'
             "(i32.sub (local.get 0) (i32.const 1)) (i32.and (local.get 0) (i32.const 1))))) (else (i32.const 0)))) (elem (i32.const 0) $ind $ind)")
    # a tree: many returns at different depths, with memory to show the order of effects
    o.append('(func $tree (export "tree") (param i32 i32) (result i32) (local i32)'
             "(i32.store (i32.const 0) (i32.add (i32.mul (i32.load (i32.const 0)) (i32.const 31)) (local.get 0)))"
             "(if (i32.eqz (local.get 0)) (then (return (i32.const 1))))"
             "(if (i32.eqz (i32.rem_u (local.get 0) (local.get 1))) (then (local.set 2 (call $tree (i32.const 3) (i32.const 4)))))"
             "(i32.add (local.get 2) (call $tree (i32.sub (local.get 0) (i32.const 1)) (local.get 1))))")
    o.append('(func (export "mem") (result i32) (i32.load (i32.const 0)))')
    o.append('(func $frame (param i32) (result i32) (local %s) (if (i32.eqz (local.get 0)) (then (return (local.get 900))))'
             "(local.set 900 (i32.mul (local.get 0) (i32.const 3))) (i32.add (local.get 900) (call $frame (i32.sub (local.get 0) (i32.const 1)))))" % ("i32 " * 900))
    o.append('(func (export "frames") (param i32) (result i32) (call $frame (local.get 0)))')
    calls += [["fpbits", [n]] for n in (0, 1023, 1025, 7000)] + [["even", [n]] for n in (1023, 1024, 1025, 9000, 9001, 4294967295, 9000)]
    calls += [["indirect", [n]] for n in (1023, 1024, 6000, 4294967295)] + [["tree", [n, 7]] for n in (1, 1030, 6000)] + [["mem", []]]
    return "\n".join(o) + ")", calls + [["frames", [n]] for n in (17, 18, 100, 4000000000, 100)]


if __name__ == "__main__":
    import json
    cases = json.loads((OUT / "cases.json").read_text())
    for name, (wat, calls), about in (
            ("limits_caps.wasm", caps(), "more types, globals, exports, locals, operands and br_table targets than the first limits allowed"),
            ("limits_depth.wasm", depth(), "recursion deeper than the first limits of 1024 frames and 16384 values, and endless recursion")):
        subprocess.run([sys.argv[1], "parse", "-", "-o", str(OUT / name)], input=wat, text=True, check=True)
        cases = [c for c in cases if c["module"] != name] + [{"module": name, "about": about, "calls": [[*c, None] for c in calls]}]
    (OUT / "cases.json").write_text(json.dumps(cases))
