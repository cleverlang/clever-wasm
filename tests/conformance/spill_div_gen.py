#!/usr/bin/env python3
"""Write regressions/spill_div.wasm: division and remainder by constants whose result has no register.

    spill_div_gen.py [--cases]     --cases also adds its calls to regressions/cases.json (then run_regressions.py --update)

The x86_64 JIT computed `x % 2^k` (i64, unsigned, k >= 32) in the register that held the mask when the
result was spilled, and returned x. Each function divides by one constant, keeps 16 other values alive that
are used more often, so that the result goes to the stack there, and returns the result xor those."""
import json
import pathlib
import subprocess
import sys

DIR = pathlib.Path(__file__).resolve().parent / "regressions"
LIVE = 16
ABOUT = "x % 2^k whose result has no register returned x (x86_64 JIT)"


def divisors(bits, signed):
    """Every power of two, negated too if signed, and some neighbours of them."""
    pow2 = [1 << k for k in range(bits)]
    ds = {*pow2, *(p + x for p in pow2[2::9] for x in (-1, 1))}
    return sorted({d % (1 << bits) for d in ds | ({-d for d in ds} if signed else set())})


def functions():
    for bits in (32, 64):
        for op in ("div_u", "rem_u", "div_s", "rem_s"):
            for d in divisors(bits, op[-1] == "s"):
                yield f"i{bits}.{op}.{d:x}", bits, op, d


def function(name, bits, op, d):
    t = f"i{bits}"
    wide = "(local.get 0)" if bits == 64 else "(i64.extend_i32_u (local.get 0))"
    r = f"({t}.{op} (local.get 0) ({t}.const {d}))"
    live = "".join(f"(local.set {k} (i64.mul (local.get $w) (i64.load offset={8 * k} (i32.const 0))))" for k in range(3, 3 + LIVE))
    use = "".join(f"(local.set $h (i64.{o} (local.get $h) (local.get {k})))" for o in ("add", "xor", "sub") for k in range(3, 3 + LIVE))
    back = "(local.get $h)" if bits == 64 else "(i32.wrap_i64 (local.get $h))"
    return (f'(func (export "{name}") (param {t}) (result {t}) (local $r {t}) (local $w i64) {"(local i64) " * LIVE}(local $h i64)'
            f"(local.set $r {r}) (local.set $w {wide}) {live}{use}({t}.xor (local.get $r) {back}))\n")


def main():
    data = "".join(f"\\{(37 * i * i + 11 * i + 5) % 256:02x}" for i in range(8 * (LIVE + 3)))
    wat = DIR / "spill_div.tmp.wat"
    wat.write_text(f'(module (memory 1) (data (i32.const 0) "{data}")\n' + "".join(function(*f) for f in functions()) + ")\n")
    try:
        subprocess.run(["wat2wasm", str(wat), "-o", str(DIR / "spill_div.wasm")], check=True)
    finally:
        wat.unlink()
    if "--cases" in sys.argv:
        path = DIR / "cases.json"
        cases = [c for c in json.loads(path.read_text()) if c["module"] != "spill_div.wasm"]
        calls = [[name, [str(x % (1 << bits))]] for name, bits, _, _ in functions()
                 for x in (0xFEDCBA9876543210, 0x80000000 if bits == 32 else 1 << 63)]
        path.write_text(json.dumps(cases + [{"module": "spill_div.wasm", "about": ABOUT, "calls": calls}]))


if __name__ == "__main__":
    main()
